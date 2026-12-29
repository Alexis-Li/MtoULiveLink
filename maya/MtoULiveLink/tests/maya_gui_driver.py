# ruff: noqa: E402
"""Opt-in Maya GUI driver for the Unreal GUI acceptance tests.

Runs inside an interactive Maya session started by the Unreal test:

    maya.exe -command "python(\"import runpy; runpy.run_path(r'<this file>')\")"

with ``MTOU_GUI_DRIVER_FIXTURE`` naming the fixture. The driver opens the
supplied rig without saving it, keys disposable test motion on the controls
that drive the listed joints, starts the tool through its public ``run()``
entry, sets the role and connects through the panel's own Qt controls,
and then follows the commands Unreal writes to the command file. Everything
runs on Maya's main thread from a Qt timer, so the panel's own timers,
scriptJobs and deferred callbacks run exactly as they do for an artist.

Fixture keys: ``scene``, ``root``, ``scripts`` (the tool's ``scripts``
directory), ``command``, ``result``, ``evidence``, ``oracle_joints`` (short
names), ``keyed_joints`` (short names whose orient-constraint driver gets test
keys), ``key_range`` ``[start, end]``, ``key_step``, ``key_degrees``,
optional ``keyed_morphs`` (blendShape aliases keyed between the two weights of
``morph_range``, default ``[0.15, 0.85]``), ``morph_namespace`` (report every
weight of the blendShapes in that namespace whose value is at least 0.05, so a
scene's own animation supplies the Morph oracle without test keys) and
``allow_scene_load_warnings`` and ``start_frame`` (Maya's time before the
first connect). Joint names match without namespaces.

For the reconnect workflow, ``legacy_display`` names the existing Display node
and ``legacy_enum`` its clothing attribute. The driver captures its legacy label
before removing the Display naming and enum-label conventions in memory.
``secondary_root`` names the alternate role in a subject exit. The value
``new_joint`` creates a disposable skinned root in the open scene.

Optional ``secondary`` sets the second object before the first connect, from
the same selection the Connection page reads: ``root``, optional ``display``,
``oracle_joints``, ``keyed_joints`` and ``morph_namespace`` with the meanings
above. Snapshots then carry ``objects`` with ``character`` and ``secondary``
rows of ``joints`` and ``morphs``.

Commands include ``sequence_start``, ``sequence_stop``, ``camera_update``,
``imported_view`` (project the cut's ``world_cm`` points), ``play``, ``stop``,
``connect``, ``disconnect``, ``workflow`` and ``mode`` (``realtime`` or ``cached``),
``capture`` (``range`` ``[start, end]``), ``time`` (``frame``), ``snapshot``,
``motion_start`` (``name``, half-open ``frames`` range and ``timeout_seconds``),
``motion_stop`` (returns the complete evaluated frame trace in ``motion``),
``fatal_protocol`` (send a malformed frame over this test session),
``panel_shot`` (with ``name``, reads the visible 诊断详情 text into
``panel_diagnostics`` under the shot name), ``stage`` (with ``name``: every dialog is
recorded with the latest stage, so the test can tell which ones a scenario
expects), ``sample_plugins`` (with ``name``), ``set_secondary``,
``remove_secondary`` (the Connection page's **设为副对象** and **只看主角色**),
``secondary_is_primary`` (tests the Controller's guard against replacing the
second object with the primary root), ``secondary_page`` (``target``
``connection``/``camera``),
``resources`` (the census in ``resources`` includes
live OpenMaya callbacks counted at their registration, the tool's scriptJobs,
Python threads, open sockets, ``MtoU_*`` nodes and MtoU windows),
``close_panel`` (the panel window closes), ``open_panel`` (``run()`` again,
then set the role and connect), ``new_scene``, ``reopen_scene`` (the fixture
scene again, then connect), and ``quit``. Panel commands exercise the matching
control. Reconnect commands include ``blendshapes`` (``enabled``),
``set_attrs`` (``edits``, each with ``plug`` and ``value``), ``undo``, ``redo``,
and ``set_role`` (``target`` ``primary``/``alternate``).
The result file includes the session identity, worker attempts, panel state
history, captured mesh paths and revision, current sequence and camera
status, object set, workflow, mode and enabled actions. ``ack`` identifies
the last finished command.

``prefs`` describes the preferences this Maya started with, read before Maya
can save them again: the ``pluginPrefs.mel`` in this Maya's own preference
folder (``internalVar(userPrefDir=True)``), that file's SHA-256 and the
plug-ins it loads automatically. ``plugin_samples`` keeps, under each
``sample_plugins`` name, the plug-ins loaded when that command ran, its stage
and the seconds since the driver started; a later command never replaces it.
``plugins`` lists the plug-ins loaded at the latest ``stage`` or ``snapshot``.
"""

import hashlib
import json
import math
import os
import struct
import sys
import threading
import time
import traceback
from pathlib import Path
from unittest.mock import patch

import maya.api.OpenMaya as om
import maya.api.OpenMayaAnim as oma
import maya.cmds as cmds
import maya.utils

FIXTURE = json.loads(Path(os.environ["MTOU_GUI_DRIVER_FIXTURE"]).read_text(
    encoding="utf-8-sig"))
SCRIPTS = Path(FIXTURE["scripts"])
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))
TESTS = str(Path(__file__).resolve().parent)
if TESTS not in sys.path:
    sys.path.insert(0, TESTS)

import maya_gui_controls as gui
import maya_prefs_template
from mtou_livelink.qt_compat import QtCore, QtWidgets

RESULT = {"phase": "starting", "ok": True, "ack": -1, "dialogs": [], "errors": [],
          "events": [], "shots": [], "maya_version": cmds.about(version=True),
          "pid": os.getpid(),
          "prefs": maya_prefs_template.describe(cmds.internalVar(userPrefDir=True),
                                                os.environ.get("MAYA_APP_DIR", ""))}
STARTED = time.time()
ATTEMPTS = []
ATTEMPT_LOCK = threading.Lock()
POSE_LOCK = threading.Lock()
POSE_WIRE = {}
POSE_READY = {}
POSE_DELIVERY = {"sent": 0}
POSE_SEND_DELAY = 0.0
# A production rig can settle differently on the first visit and after a
# return jump. Match all writes, including the first, to that specific stop.
SWAP_STOP = 0
SWAP_SENDS = {}
SWAP_EXPECTED = {}


def pose_content_sha256(identity, rows):
    """Identify the deduplicated pose independently of its clock and envelope."""
    digest = hashlib.sha256(struct.pack("<III", *identity))
    for row in rows:
        digest.update(struct.pack("<IIII", row.slot, row.snapshot_revision,
                                  row.bone_count, row.curve_count))
        digest.update(row.matrix_bytes)
        digest.update(row.curve_bytes)
    return digest.hexdigest()


def install_pose_wire_recorder():
    """Observe payloads after successful writes by the ordinary sender."""
    from mtou_livelink import pose_wire
    from mtou_livelink.session import SenderWorker

    send_packet = SenderWorker._send_packet
    read_reply = SenderWorker._read_handshake_reply

    def record_reply(worker, socket, expected):
        reply = read_reply(worker, socket, expected)
        if expected == "ready" and reply is not None:
            with POSE_LOCK:
                POSE_READY[reply["object_id"]] = reply
        return reply

    SenderWorker._read_handshake_reply = record_reply

    def record(worker, socket, packet, deadline, *args, **kwargs):
        global POSE_DELIVERY, POSE_SEND_DELAY
        payload = packet[8:]
        binary = payload[:4] == b"M2UP"
        kind = payload[5] if binary else None
        if kind == pose_wire.REALTIME:
            with POSE_LOCK:
                delay, POSE_SEND_DELAY = POSE_SEND_DELAY, 0.0
            if delay:
                started = time.monotonic()
                time.sleep(delay)
                deadline += time.monotonic() - started
        sent = send_packet(worker, socket, packet, deadline, *args, **kwargs)
        if not sent:
            return sent
        if int.from_bytes(packet[:8], "big") != len(payload):
            raise RuntimeError("the sent payload has an inconsistent TCP length")
        with POSE_LOCK:
            if kind == pose_wire.REALTIME:
                pose = pose_wire.decode_pose_payload(payload)
                digest = pose_content_sha256(pose[1:4], pose.objects)
                if FIXTURE.get("morph_evidence"):
                    SWAP_SENDS.setdefault((SWAP_STOP, *pose[1:4], pose.maya_frame), []).append(digest)
                POSE_WIRE["frame"] = payload
                POSE_DELIVERY = {"sent": POSE_DELIVERY["sent"] + 1, "sha256": digest,
                                 "payload_sha256": hashlib.sha256(payload).hexdigest(),
                                 "mode_revision": pose.metadata.get("mode_revision", 0),
                                 "frame": pose.maya_frame, "seconds": time.perf_counter()}
            elif kind == pose_wire.CACHE:
                cache = POSE_WIRE["cache"]
                index = len(cache["payload_sizes"])
                if struct.unpack_from("<II", payload, 40) != (cache["begin"]["upload_id"], index):
                    raise RuntimeError("the sent cache pose disagrees with its declaration or index")
                cache["payload_sizes"].append(len(payload))
                last = cache["begin"]["frame_count"] - 1
                if index in (0, last // 2, last):
                    cache["samples"][str(index)] = payload
            elif not binary:
                message = json.loads(payload)
                name = message["type"]
                if name == "hello":
                    POSE_WIRE.clear()
                    POSE_READY.clear()
                    POSE_DELIVERY = {"sent": 0}
                    POSE_SEND_DELAY = 0.0
                elif name in ("init", "model_init"):
                    POSE_WIRE["init_" + message.get("object_id", "character")] = message
                elif name == "cache_begin":
                    POSE_WIRE["cache"] = {"begin": message, "payload_sizes": [], "samples": {}, "end": False}
                elif name == "cache_end":
                    POSE_WIRE["cache"]["end"] = True
        return sent

    SenderWorker._send_packet = record


def same_frame_morph_edit():
    """Key an already test-owned expression without changing the Maya time."""
    name = RESULT["keyed_morphs"][0]
    plugs = morph_plugs(name)
    now = cmds.currentTime(query=True)
    before = cmds.getAttr(plugs[0], time=now)
    value = 0.01 if before > 0.5 else 0.99
    for plug in plugs:
        cmds.setKeyframe(plug, time=now, value=value)
    cmds.currentTime(now, update=True)
    RESULT["end_pose_edit"] = {"curve": name, "time": now, "value": value, "before": before}


def request_realtime_pose(command):
    """Sample one fully evaluated stop and identify its expected pose bytes."""
    global POSE_SEND_DELAY
    from mtou_livelink.pose_wire import PoseObject

    started = time.perf_counter()
    session = CONTROLLER._session
    with patch.object(session, "_sample_and_submit", lambda *args, **kwargs: None):
        cmds.currentTime(float(command["frame"]), update=True)
    with POSE_LOCK:
        before = POSE_DELIVERY
        POSE_SEND_DELAY = command.get("send_delay", 0.0)
    session._sample_and_submit(immediate=True)
    rows = tuple(PoseObject.from_sample(slot, sample) for slot, sample in enumerate(session._last_frames)
                 if sample is not None)
    if not rows:
        raise RuntimeError("the realtime request did not sample a pose")
    digest = pose_content_sha256(session.pose_identity, rows)
    reuse = digest == before.get("sha256")
    if reuse:
        with POSE_LOCK:
            POSE_SEND_DELAY = 0.0
    RESULT["realtime_pose"] = {"label": command["name"], "frame": cmds.currentTime(query=True),
                               "sha256": digest, "sent_before": before["sent"],
                               "reuse": reuse, "seconds": started}


def save_binary_pose(label, payload):
    from mtou_livelink.pose_wire import decode_pose_payload, pose_values

    packet = decode_pose_payload(payload)
    filename = "maya-" + label + ".m2up"
    target = Path(FIXTURE["result"]).parent / filename
    with target.open("xb") as handle:
        handle.write(payload)
    objects = []
    for row in packet.objects:
        matrices, curves = pose_values(row)
        objects.append({"slot": row.slot, "snapshot_revision": row.snapshot_revision,
                        "world_matrices": matrices, "curves": curves})
    return {"file": filename, "kind": packet.kind, "session_id": packet.session_id,
            "set_revision": packet.set_revision, "space_revision": packet.space_revision,
            "maya_frame": packet.maya_frame, "scene_fps": packet.scene_fps,
            "content_sha256": pose_content_sha256(packet[1:4], packet.objects),
            "payload_sha256": hashlib.sha256(payload).hexdigest(), "payload_bytes": len(payload),
            "metadata": packet.metadata, "objects": objects}


def legacy_transform(matrix):
    """Project raw Maya data through the archived preview's ten-value conversion."""
    transform = om.MTransformationMatrix(matrix)
    tx, ty, tz = transform.translation(om.MSpace.kTransform)
    qx, qy, qz, qw = transform.rotation(asQuaternion=True)
    sx, sy, sz = transform.scale(om.MSpace.kTransform)
    length = math.sqrt(qx * qx + qy * qy + qz * qz + qw * qw)
    return [tx, tz, ty, -qx / length, -qz / length, -qy / length, qw / length, sx, sz, sy]


def legacy_bind_projection(inputs, bones):
    resolved_world = []
    transforms = []
    for index, (world, capture_parent) in enumerate(inputs):
        parent = bones[index]["parent"]
        matrix = om.MMatrix(world)
        parent_bind = None if parent < 0 else resolved_world[parent]
        if capture_parent is None:
            local = matrix if parent_bind is None else matrix * parent_bind.inverse()
        else:
            local = matrix if parent_bind is None else matrix * om.MMatrix(capture_parent).inverse()
            matrix = local if parent_bind is None else local * parent_bind
        resolved_world.append(matrix)
        transforms.append(legacy_transform(local))
    return transforms


def write_pose_evidence(label):
    from mtou_livelink.pose_wire import PoseObject, pose_values
    from mtou_livelink.space import frames_per_second

    unit = cmds.currentUnit(query=True, time=True)
    with POSE_LOCK:
        wire, delivery = POSE_WIRE.copy(), POSE_DELIVERY
    record = {"frame": cmds.currentTime(query=True), "fps": frames_per_second(unit),
              "time_unit": unit, "scene": cmds.file(query=True, sceneName=True),
              "playback_range": [cmds.playbackOptions(query=True, minTime=True),
                                 cmds.playbackOptions(query=True, maxTime=True)],
              "animation_range": [cmds.playbackOptions(query=True, animationStartTime=True),
                                  cmds.playbackOptions(query=True, animationEndTime=True)],
              "maya_version": cmds.about(installedVersion=True), "objects": {},
              "diagnostic": CONTROLLER.snapshot().get("diagnostic"),
              "wire": {name: save_binary_pose(label + "-" + name, value) if isinstance(value, bytes) else value
                       for name, value in wire.items() if name != "cache"}}
    request = RESULT.get("realtime_pose", {})
    if request.get("label") == label:
        record["realtime_pose"] = request
        record["realtime_delivery"] = delivery
        sent = record["wire"]["frame"]
        if (sent["payload_sha256"] != delivery["payload_sha256"]
                or sent["content_sha256"] != request["sha256"]
                or delivery["sent"] != request["sent_before"] + (not request["reuse"])):
            raise RuntimeError("the requested pose did not match the payload that was sent")
    for slot, (name, scene) in enumerate((("character", CONTROLLER._scene),
                                         ("secondary", CONTROLLER._secondary_scene))):
        if scene is None:
            continue
        sample = scene.sample_world()
        snapshot = scene.snapshot()
        subject = scene._subject
        matrices, curves = pose_values(PoseObject.from_sample(slot, sample))
        # Keep the double input for comparison with the archived Maya path.
        plugs = om.MSelectionList()
        for curve in subject["curves"]:
            plugs.add(curve["plugs"][0])
        raw_curves = [plugs.getPlug(i).asDouble() for i in range(plugs.length())]
        record["objects"][name] = {
            "root": snapshot.root, "revision": snapshot.revision, "mesh_paths": snapshot.mesh_paths,
            "bones": [[bone["path"], bone["name"], bone["parent"]] for bone in subject["bones"]],
            "world_matrices": matrices, "bind_world_inputs": snapshot.bind_world_inputs,
            "legacy_bind_local": legacy_bind_projection(snapshot.bind_world_inputs, subject["bones"]),
            "curve_names": snapshot.curve_names, "curves": raw_curves, "sampled_curves_f32": curves,
        }
    write_evidence_file(label, record)


def write_evidence_file(label, record):
    target = Path(FIXTURE["result"]).parent / ("maya-" + label + ".json")
    with target.open("x", encoding="utf-8") as handle:
        json.dump(record, handle, allow_nan=False, separators=(",", ":"))


def write_cache_evidence(label):
    cache = CONTROLLER._cached_playback._cache
    with POSE_LOCK:
        captured = POSE_WIRE["cache"]
        wire = dict(captured, payload_sizes=list(captured["payload_sizes"]), samples=dict(captured["samples"]))
    if not cache.completed or not wire["end"] or len(wire["payload_sizes"]) != cache.frame_count:
        raise RuntimeError("cache capture or transmitted range is incomplete")
    files = {}
    for name, filename in (("metadata", cache.metadata_path), ("frames", cache.frames_path)):
        path = Path(filename)
        digest = hashlib.sha256()
        with path.open("rb") as handle:
            for chunk in iter(lambda: handle.read(1024 * 1024), b""):
                digest.update(chunk)
        files[name] = {"bytes": path.stat().st_size, "sha256": digest.hexdigest()}
    if sum(wire["payload_sizes"]) != wire["begin"]["payload_size"]:
        raise RuntimeError("actual cache payload bytes disagree with the upload declaration")
    bones = CONTROLLER._scene.snapshot().bones
    for index, payload in wire["samples"].items():
        sample = save_binary_pose(label + "-" + index, payload)
        row, = sample["objects"]
        matrices = list(map(om.MMatrix, row["world_matrices"]))
        inverses = {}
        projection = []
        for matrix, (_, parent) in zip(matrices, bones):
            if parent >= 0:
                if parent not in inverses:
                    inverses[parent] = matrices[parent].inverse()
                matrix = matrix * inverses[parent]
            projection.append(legacy_transform(matrix))
        sample["legacy_local"] = projection
        wire["samples"][index] = sample
    write_evidence_file(label, {"cache": cache.metadata, "files": files, "wire": wire})


def install_session_census():
    """Count every transport worker, including failed and automatic starts."""
    from mtou_livelink.session import SenderWorker
    run_worker = SenderWorker.run

    def run(worker):
        with ATTEMPT_LOCK:
            ATTEMPTS.append({"seconds": time.perf_counter(),
                             "stage": RESULT.get("stage", "startup")})
        return run_worker(worker)

    SenderWorker.run = run


def attach_panel_census():
    """Record transient reconnecting states even between driver ticks."""
    CONTROLLER.subscribe(record_connection)
    record_connection()


def panel_status():
    return gui.control(PANEL, "connectionStatus").text() if gui.windows(gui.MAIN) else None


def record_connection(snapshot=None):
    snapshot = snapshot if snapshot is not None else CONTROLLER.snapshot()
    session = CONTROLLER._session
    reconnecting = snapshot["connection"] == "reconnecting"
    # Setting a new role or opening a new scene updates the latest operation.
    # Connection acceptance measures why the old session actually stopped.
    stopped = (CONTROLLER._connection_stop_diagnostic
               if session is None and not reconnecting else None)
    diagnostic = stopped or snapshot.get("diagnostic") or {}
    record = {
        "stage": RESULT.get("stage", "startup"),
        "ready": CONTROLLER._session_ready() if session is not None else False,
        "open": session is not None,
        "session_id": CONTROLLER._session_id_of(session),
        "reconnecting": reconnecting,
        "code": diagnostic.get("code"),
        "status": (stopped or {}).get("summary") or snapshot["status"],
    }
    history = RESULT.setdefault("connections", [])
    if not history or any(history[-1][key] != value for key, value in record.items()):
        history.append(dict(record, seconds=time.perf_counter()))
    with ATTEMPT_LOCK:
        RESULT["connection_attempts"] = list(ATTEMPTS)


def capture_record():
    from mtou_livelink.scene import CharacterSceneError
    scene = CONTROLLER._scene
    if scene is None:
        return None
    try:
        captured = scene.snapshot()
    except CharacterSceneError:
        return None
    return {"root": captured.root, "display": scene._display_path,
            "outfit": captured.outfit, "mesh_paths": captured.mesh_paths,
            "revision": captured.revision, "curves": captured.curve_names}


def write_result():
    data = json.dumps(RESULT, ensure_ascii=False, default=str)
    path = Path(FIXTURE["result"])
    for attempt in range(50):
        try:
            path.write_text(data, encoding="utf-8")
            return
        except PermissionError:
            if attempt == 49:
                raise
            time.sleep(0.02)


def fail(message):
    RESULT["ok"] = False
    RESULT["errors"].append(message)
    write_result()


def record_dialog(dialog):
    code = dialog.property("diagnosticCode")
    diagnostic = CONTROLLER.snapshot().get("diagnostic") if code and CONTROLLER else None
    if code and (not diagnostic or diagnostic.get("code") != code):
        diagnostic = {"code": code}
    message = dialog.text() if isinstance(dialog, QtWidgets.QMessageBox) else "\n".join(
        label.text() for label in dialog.findChildren(QtWidgets.QLabel) if label.isVisible())
    RESULT["dialogs"].append({
        "title": dialog.windowTitle(), "message": message,
        "diagnostic": diagnostic, "stage": RESULT.get("stage", "startup")})
    write_result()


def open_scene():
    """Load the fixture and recreate its disposable animation keys on each open."""
    load_start = time.time()
    try:
        cmds.file(FIXTURE["scene"], open=True, force=True, prompt=False,
                  executeScriptNodes=False, ignoreVersion=True)
    except RuntimeError as exc:
        if not FIXTURE.get("allow_scene_load_warnings") or not cmds.objExists(FIXTURE["root"]):
            raise
        RESULT["scene_load_warning"] = str(exc)[:400]
    RESULT.setdefault("load_seconds", round(time.time() - load_start, 1))
    key_test_motion()
    key_test_morphs()


def joint_path(short, root=None):
    joints = cmds.listRelatives(root or FIXTURE["root"], allDescendents=True, type="joint",
                                fullPath=True) or []
    for path in joints:
        if path.split("|")[-1].split(":")[-1] == short:
            return path
    return None


def object_specs():
    """``(object_id, root, oracle joints, morph namespace)`` of every fixture object."""
    specs = [("character", FIXTURE["root"], FIXTURE.get("oracle_joints", []),
              FIXTURE.get("morph_namespace"))]
    secondary = FIXTURE.get("secondary")
    if secondary:
        specs.append(("secondary", secondary["root"], secondary.get("oracle_joints", []),
                      secondary.get("morph_namespace")))
    return specs


def key_test_motion():
    """Key a slow alternating rotation directly on the listed deform joints.

    Production rigs drive deform joints through constraint chains whose
    controls are themselves driven, so the joint's own rotate input is
    detached and keyed instead. Only this disposable, unsaved process changes.

    The keys change joint rotations only. In a rig whose joints are each
    point-constrained to their controls, such as the C01 production rig, no
    joint position moves, so the oracle's world and screen positions are the
    same at every oracle frame and cannot show which frame a pose came from.
    The oracle joints' world rotations and the keyed Morph weights do differ
    between oracle frames, and the oracle compares both. The keys alternate
    every ``key_step`` frames, so the oracle frames' poses must differ: their
    Maya times must not lie a whole number of ``2 * key_step`` apart, nor
    symmetrically about a key. Those conditions are necessary, not sufficient;
    the Unreal test fails when any two oracle frames' poses are too close.
    """
    start, end = FIXTURE.get("key_range", [0, 2500])
    step = float(FIXTURE.get("key_step", 42))
    degrees = float(FIXTURE.get("key_degrees", 25))
    keyed = []
    listed = [(FIXTURE["root"], short) for short in FIXTURE.get("keyed_joints", [])]
    secondary = FIXTURE.get("secondary") or {}
    listed += [(secondary["root"], short) for short in secondary.get("keyed_joints", [])]
    for index, (root, short) in enumerate(listed):
        path = joint_path(short, root)
        if not path:
            RESULT["errors"].append("no joint named " + short)
            continue
        axis = "XYZ"[index % 3]
        for channel in ("rotate", "rotateX", "rotateY", "rotateZ"):
            plug = "{0}.{1}".format(path, channel)
            for source in cmds.listConnections(plug, source=True, destination=False,
                                               plugs=True) or []:
                cmds.disconnectAttr(source, plug)
        plug = "{0}.rotate{1}".format(path, axis)
        cmds.setAttr(plug, lock=False)
        base = cmds.getAttr(plug)
        frame = float(start)
        sign = 1.0
        while frame <= float(end):
            cmds.setKeyframe(plug, time=frame, value=base + sign * degrees)
            sign = -sign
            frame += step
        keyed.append(short + "." + "rotate" + axis)
    RESULT["keyed"] = keyed


def morph_plugs(name):
    """Every blendShape weight plug whose alias is ``name``."""
    plugs = []
    for deformer in cmds.ls(type="blendShape") or []:
        aliases = cmds.aliasAttr(deformer, query=True) or []
        for alias, attribute in zip(aliases[0::2], aliases[1::2]):
            if alias == name:
                plugs.append(deformer + "." + attribute)
    return plugs


def key_test_morphs():
    """Key every listed Morph between two non-zero weights.

    The rig drives its blendShape weights, so each weight's input is detached
    in this disposable process and keyed instead; the weights alternate out of
    phase so no oracle frame sees them all at one value.
    """
    start, end = FIXTURE.get("key_range", [0, 2500])
    step = float(FIXTURE.get("key_step", 42))
    low, high = FIXTURE.get("morph_range", [0.15, 0.85])
    keyed = []
    for index, name in enumerate(FIXTURE.get("keyed_morphs", [])):
        plugs = morph_plugs(name)
        if not plugs:
            RESULT["errors"].append("no blendShape weight named " + name)
            continue
        for plug in plugs:
            for source in cmds.listConnections(plug, source=True, destination=False,
                                               plugs=True) or []:
                cmds.disconnectAttr(source, plug)
            frame = float(start) + index * step / 3.0
            high_next = index % 2 == 0
            while frame <= float(end):
                cmds.setKeyframe(plug, time=frame, value=high if high_next else low)
                high_next = not high_next
                frame += step
        keyed.append(name)
    RESULT["keyed_morphs"] = keyed


def panel_camera():
    for panel in cmds.getPanel(type="modelPanel") or []:
        if cmds.modelPanel(panel, query=True, exists=True):
            return cmds.modelPanel(panel, query=True, camera=True)
    return None


def world_axes(matrix):
    """The world X, Y and Z axes of a row-major world matrix as unit vectors, flattened."""
    axes = []
    for row in range(3):
        axis = matrix[row * 4:row * 4 + 3]
        length = math.sqrt(sum(c * c for c in axis))
        axes.extend(c / length for c in axis)
    return axes


def remember_swap_pose(now, required):
    """Capture this stop before leaving it, including the initial pose on a fresh connection."""
    from mtou_livelink.pose_wire import PoseObject

    identity = CONTROLLER._session.pose_identity
    key = (SWAP_STOP, *identity, now)
    if key in SWAP_EXPECTED:
        return
    with POSE_LOCK:
        if not required and key not in SWAP_SENDS:
            return
    scenes = (CONTROLLER._scene, CONTROLLER._secondary_scene)
    rows = [PoseObject.from_sample(slot, scene.sample_world()) for slot, scene in enumerate(scenes)]
    SWAP_EXPECTED[key] = pose_content_sha256(identity, rows)


def observing_swap():
    return FIXTURE.get("morph_evidence") and RESULT.get("stage") in (
        "composition_swaps", "composition_reconnect", "arms")


def snapshot():
    # The joints and weights are evaluated at the current time itself, so the
    # oracle does not depend on whether Maya re-evaluated the scene after the
    # time change: xform and a plain getAttr return the last evaluated values.
    now = cmds.currentTime(query=True)
    objects = {}
    for object_id, root, oracle_joints, namespace in object_specs():
        joints = {}
        for short in oracle_joints:
            path = joint_path(short, root)
            if not path:
                continue
            matrix = cmds.getAttr(path + ".worldMatrix[0]", time=now)
            world = list(matrix[12:15])
            joints[short] = {"world": world, "axes": world_axes(matrix)}
        morphs = {}
        if object_id == "character" and not FIXTURE.get("component_morphs"):
            for name in RESULT.get("keyed_morphs", []):
                plugs = morph_plugs(name)
                if plugs:
                    morphs[name] = cmds.getAttr(plugs[0], time=now)
        if namespace:
            morphs.update(animated_morphs(namespace, now))
        objects[object_id] = {"joints": joints, "morphs": morphs}
        if (FIXTURE.get("morph_evidence") or
                (FIXTURE.get("pose_evidence") and RESULT.get("stage") == "pose_reference_sequence")):
            scene = CONTROLLER._scene if object_id == "character" else CONTROLLER._secondary_scene
            objects[object_id]["morph_agreement"] = negotiated_morph_snapshot(object_id, scene, now)
    if FIXTURE.get("component_morphs"):
        scene = CONTROLLER._scene
        agreement = negotiated_morph_snapshot("character", scene, now, components=True)
        objects["character"]["morph_agreement"] = agreement
        # Preserve the raw nonzero oracle for BS-off. A keyed but hidden
        # garment does not belong to this session's input.
        objects["character"]["morphs"] = {
            name: agreement["weights"][name] for name in RESULT["keyed_morphs"]
            if name in agreement["weights"]}
    if observing_swap():
        remember_swap_pose(now, required=True)
    status = CONTROLLER.snapshot()["sequence"]
    return {"time": now, "joints": objects["character"]["joints"],
            "morphs": objects["character"]["morphs"], "objects": objects, "status": status}


def negotiated_morph_snapshot(object_id, scene, now, components=False):
    """Read raw Maya weights at this exact time for all negotiated curve names."""
    with POSE_LOCK:
        init = POSE_WIRE["init_" + object_id]
        ready = POSE_READY[object_id]
    if isinstance(init, bytes):
        init = json.loads(init)
    manifest = init["curves"]
    session = CONTROLLER._session_id_of(CONTROLLER._session)
    if ((not components and init["workflow"] != "animation")
            or (components and (ready["workflow"] != init["workflow"] or ready["session_id"] != session))
            or ready["revision"] != init["revision"]
            or tuple(manifest) != tuple(scene.snapshot().curve_names)):
        raise RuntimeError(f"The configured Maya curves differ from the negotiated {object_id} manifest")
    missing = set(ready.get("missing_in_unreal", ready.get("missing_curves", ())))
    accepted = [name for name in manifest if name not in missing]
    if components and init["workflow"] == "model" and not init["blendshapes_enabled"]:
        accepted = []
    if len(accepted) != ready["accepted_morph_count"] or missing.difference(manifest):
        raise RuntimeError(f"Unreal Ready reported inconsistent Morph coverage for {object_id}")
    plugs = {curve["name"]: curve["plugs"][0] for curve in scene._subject["curves"]}
    names = manifest if components else accepted
    weights = {name: cmds.getAttr(plugs[name], time=now) for name in names}
    if any(not math.isfinite(weight) for weight in weights.values()):
        raise RuntimeError(f"Maya returned a nonfinite Morph weight for {object_id}")
    result = {"manifest": manifest, "accepted": accepted, "weights": weights,
              "revision": init["revision"], "session": session}
    if components:
        result.update(ready=ready, blendshapes_enabled=init["blendshapes_enabled"],
                      mesh_paths=scene.snapshot().mesh_paths)
    return result


def world_snapshot():
    """Read raw physical-centimetre joint matrices and the binding sent by Maya."""
    root = FIXTURE["root"]
    paths = [root] + (cmds.listRelatives(root, allDescendents=True, type="joint", fullPath=True) or [])
    joints = {}
    for short in FIXTURE["oracle_joints"]:
        matches = [path for path in paths if path.rsplit(":", 1)[-1].rsplit("|", 1)[-1] == short]
        if len(matches) != 1:
            raise RuntimeError(f"Expected one Maya joint named {short}, found {len(matches)}")
        selection = om.MSelectionList()
        selection.add(matches[0])
        path = selection.getDagPath(0)
        matrix = list(path.inclusiveMatrix())
        joints[short] = {"path": path.fullPathName(), "world": matrix[12:15],
                         "axes": world_axes(matrix), "world_matrix_cm": matrix}

    captured = CONTROLLER._scene.snapshot()
    return {"time": cmds.currentTime(query=True), "unit": cmds.currentUnit(query=True, linear=True),
            "root": root, "wire_bind_root": captured.bind_world_inputs[0][0], "joints": joints}


def animated_morphs(namespace, now):
    """Every weight of the namespace's blendShapes at ``now`` that is at least 0.05."""
    weights = {}
    for deformer in cmds.ls(namespace + ":*", type="blendShape") or []:
        aliases = cmds.aliasAttr(deformer, query=True) or []
        for alias in aliases[0::2]:
            value = cmds.getAttr(deformer + "." + alias, time=now)
            if abs(value) >= 0.05:
                weights[alias] = value
    return weights


def grab_windows(name):
    """Save the visible panel and diagnostics window as PNGs."""
    saved = []
    for name_id in (gui.MAIN, gui.DIAGNOSTICS):
        for widget in gui.windows(name_id):
            path = Path(FIXTURE["evidence"]) / f"{name}-{name_id}.png"
            saved.append(gui.save_image(widget, path))
    RESULT["shots"].extend(saved)
    return saved


PANEL = None
CONTROLLER = None
CALLBACKS = None
DIALOG_OBSERVER = None
LAST_ID = [-1]
TIMER = [None]
MOTION_TIMER = [None]
# Pace the controlled input at a target 10 Hz. The evidence measures the
# actual rate and slow evaluations never skip frames or trigger catch-up bursts.
MOTION_INTERVAL_MS = 100


def record_plugins():
    RESULT["plugins"] = {"stage": RESULT.get("stage", "startup"),
                         "loaded": sorted(cmds.pluginInfo(query=True, listPlugins=True) or [])}


# Every scriptJob ID a panel of this process registered, including closed panels.
TOOL_SCRIPT_JOBS = set()


def census():
    """What the tool holds in this Maya right now."""
    import gc
    import socket
    import threading
    families = {}
    for family in CALLBACKS.live.values():
        families[family] = families.get(family, 0) + 1
    # Only the jobs a panel registered: Maya's own come and go on their own.
    if CONTROLLER is not None:
        TOOL_SCRIPT_JOBS.update(CONTROLLER._script_jobs)
    jobs = [job for job in TOOL_SCRIPT_JOBS if cmds.scriptJob(exists=job)]
    sockets = 0
    for item in gc.get_objects():
        try:
            if isinstance(item, socket.socket) and item.fileno() != -1:
                sockets += 1
        except Exception:
            continue
    windows = [name for name in (gui.MAIN, gui.DIAGNOSTICS) if gui.windows(name)]
    return {"callbacks": len(CALLBACKS.live), "callback_families": families,
            "script_jobs": len(jobs),
            "threads": sorted(thread.name for thread in threading.enumerate()
                              if thread is not threading.main_thread()),
            "sockets": sockets,
            "nodes": sorted(cmds.ls("MtoU_*") or []),
            "windows": windows,
            "session_open": CONTROLLER is not None and CONTROLLER._session is not None}


def scene_state():
    """Observe the current scene without navigating, selecting or undoing."""
    panels = [name for name in cmds.getPanel(type="modelPanel") or []
              if cmds.modelPanel(name, query=True, exists=True)]
    cameras = {}
    for shape in sorted(cmds.ls(type="camera", long=True) or []):
        cameras[shape] = {
            "id": cmds.ls(shape, uuid=True)[0],
            "film": bool(cmds.getAttr(shape + ".displayFilmGate")),
            "resolution": bool(cmds.getAttr(shape + ".displayResolution")),
        }
    return {
        "time": cmds.currentTime(query=True),
        "playing": bool(cmds.play(query=True, state=True)),
        "range": [cmds.playbackOptions(query=True, **{flag: True})
                  for flag in ("minTime", "maxTime", "animationStartTime",
                               "animationEndTime", "loop", "by", "playbackSpeed")],
        "gate": {field: cmds.getAttr("defaultResolution." + field)
                 for field in ("width", "height", "pixelAspect", "deviceAspectRatio")},
        "panels": {panel: cmds.modelPanel(panel, query=True, camera=True) for panel in panels},
        "cameras": cameras,
        "undo": {key: cmds.undoInfo(query=True, **{key: True})
                 for key in ("state", "undoName", "redoName", "undoQueueEmpty", "redoQueueEmpty")},
    }


def imported_view(command):
    """Project the live UE cut's world points through Maya's actual master."""
    from mtou_livelink import camera, camera_import, shot_package

    state = camera_import.read_imported_camera_state()
    master = "|MtoU_Cameras|" + shot_package.MASTER_CAMERA
    shape, = cmds.listRelatives(master, shapes=True, fullPath=True, type="camera")
    width, height, pixel_aspect = (cmds.getAttr("defaultResolution." + field)
                                   for field in ("width", "height", "pixelAspect"))
    points = [om.MPoint(*camera.ue_to_maya_point(*p, up_axis=cmds.upAxis(query=True, axis=True)))
              for p in command["world_cm"]]
    for short in command["joints"]:
        joint = joint_path(short)
        if not joint:
            raise RuntimeError(f"Cannot compare the projected Maya joint {short}")
        matrix = cmds.getAttr(joint + ".worldMatrix[0]", time=cmds.currentTime(query=True))
        points.append(om.MPoint(*matrix[12:15]))
    screen = list(camera_import._project_points(
        camera_import._dag_path(shape), width * pixel_aspect / height, points))
    if not screen or any(p is None or not all(math.isfinite(v) for v in p) for p in screen):
        raise RuntimeError("UE cut checkpoints are outside the imported master camera")
    RESULT["imported_view"] = {
        "camera_id": cmds.ls(master, uuid=True)[0], "shape_id": cmds.ls(shape, uuid=True)[0],
        "frame": cmds.currentTime(query=True), "projection": screen, "size": [width, height],
        "joints": command["joints"],
        "max_error_px": state["max_error_px"], "digest": state["shots_digest"],
        "sequence_path": state["sequence_path"], "camera_count": state["camera_count"],
    }


def launch_panel():
    global CONTROLLER, PANEL
    import MtoULiveLink

    if CONTROLLER is not None:
        TOOL_SCRIPT_JOBS.update(CONTROLLER._script_jobs)
    PANEL = MtoULiveLink.run()
    CONTROLLER = PANEL.controller
    TOOL_SCRIPT_JOBS.update(CONTROLLER._script_jobs)
    attach_panel_census()


def open_panel():
    """The public entry again, then the role and the connection."""
    launch_panel()
    connect_role()


def reopen_scene():
    """Open the fixture scene again, as an artist does, and connect."""
    open_scene()
    # No flush: whatever Maya still runs from the idle queue about the open
    # must leave the role set below alone, as it must for a quick artist.
    if "start_frame" in FIXTURE:
        cmds.currentTime(float(FIXTURE["start_frame"]), update=True)
    connect_role()


def prepare_root_only():
    """Keep the rig's outfit connections while removing legacy discovery conventions."""
    display = FIXTURE["legacy_display"]
    attribute = FIXTURE["legacy_enum"]
    if not cmds.objExists(display + "." + attribute):
        raise ValueError("missing legacy Display enum " + display + "." + attribute)
    connect_role(connect=False)
    RESULT["legacy_capture"] = capture_record()
    renamed = cmds.rename(display, "MtoU_ClothingContext")
    labels = cmds.attributeQuery(attribute, node=renamed, listEnum=True)[0].split(":")
    cmds.addAttr(renamed + "." + attribute, edit=True,
                 enumName=":".join("Option" + str(index) for index in range(len(labels))))


def edit_attrs(edits):
    """One Maya undoable edit, with fixture prerequisites checked before mutation."""
    for edit in edits:
        if not cmds.objExists(edit["plug"]) or not cmds.getAttr(edit["plug"], settable=True):
            raise ValueError("cannot edit fixture plug " + edit["plug"])
    cmds.undoInfo(openChunk=True, chunkName="MtoU GUI acceptance")
    try:
        for edit in edits:
            cmds.setAttr(edit["plug"], edit["value"])
    finally:
        cmds.undoInfo(closeChunk=True)


def alternate_root():
    root = FIXTURE["secondary_root"]
    if root != "new_joint":
        return root
    root = "|MtoU_AlternateRoot"
    if not cmds.objExists(root):
        cmds.select(clear=True)
        cmds.joint(name=root[1:])
        mesh = cmds.polyCube(name="MtoU_AlternateMesh")[0]
        cmds.skinCluster(root, mesh, toSelectedBones=True)
    return root


def connect_role(connect=True):
    cmds.select(FIXTURE["root"], replace=True)
    gui.page(PANEL, gui.CONNECTION)
    direct = connect and not CONTROLLER.settings.root and not FIXTURE.get("secondary")
    if not direct:
        gui.click(PANEL, "setRoleButton")
    if FIXTURE.get("secondary") and not CONTROLLER.objects_state()["requested"]:
        if CONTROLLER.settings.secondary_root == FIXTURE["secondary"]["root"]:
            gui.click(PANEL, "joinSecondaryButton")
        else:
            select_secondary()
            gui.click(PANEL, "setSecondaryButton")
    if connect:
        gui.click(PANEL, "connectButton")
        if direct:
            assert CONTROLLER.settings.root == cmds.ls(FIXTURE["root"], long=True)[0]
            RESULT["direct_connection"] = True


REALTIME_PLAYBACK_OPTIONS = {}


def probe_realtime_performance(command):
    operation = command["operation"]
    session = CONTROLLER._session
    metrics = session.realtime_metrics() if session is not None else None
    if metrics is None:
        raise RuntimeError("Real-time performance requires a working Maya streaming session")
    if operation == "start":
        first, last = command["range"]
        if not math.isfinite(first) or not math.isfinite(last) or first >= last:
            raise ValueError("Real-time performance requires an increasing Maya playback range")
        if cmds.play(query=True, state=True):
            raise RuntimeError("Stop Maya playback before starting the real-time performance run")
        options = {"minTime": first, "maxTime": last, "loop": "continuous", "by": 1.0,
                   "playbackSpeed": 1.0}
        REALTIME_PLAYBACK_OPTIONS.update(
            (name, cmds.playbackOptions(query=True, **{name: True})) for name in options)
        cmds.playbackOptions(**options)
        cmds.currentTime(first, update=True)
        cmds.play(forward=True)
    elif operation == "stop":
        cmds.play(state=False)
        cmds.playbackOptions(**REALTIME_PLAYBACK_OPTIONS)
        REALTIME_PLAYBACK_OPTIONS.clear()
    elif operation != "snapshot":
        raise ValueError("Unknown real-time performance operation: " + operation)
    RESULT["realtime_performance"] = {
        "seconds": time.perf_counter(),
        "playing": bool(cmds.play(query=True, state=True)),
        "time": cmds.currentTime(query=True),
        "maya_playback_fps": cmds.playbackOptions(query=True, framesPerSecond=True),
        "metrics": metrics,
    }


def start_motion(command):
    if MOTION_TIMER[0] is not None:
        raise RuntimeError("Maya producer motion is already running")
    timer = QtCore.QTimer()
    timer.setTimerType(QtCore.Qt.PreciseTimer)
    timer.setSingleShot(True)
    started = time.perf_counter()
    deadline = started + command["timeout_seconds"]
    RESULT["motion"] = {"stage": command["name"], "frames": command["frames"],
                        "started_seconds": started, "samples": []}
    timer.timeout.connect(lambda: step_motion(deadline))
    MOTION_TIMER[0] = timer
    timer.start(MOTION_INTERVAL_MS)


def step_motion(deadline):
    try:
        started = time.perf_counter()
        if started >= deadline:
            raise RuntimeError("Maya producer motion timed out waiting for motion_stop")
        motion = RESULT["motion"]
        samples = motion["samples"]
        first, end = motion["frames"]
        frame = first + len(samples) % (end - first)
        cmds.currentTime(frame, update=True)
        actual = cmds.currentTime(query=True)
        evaluated = time.perf_counter()
        samples.append({"frame": actual, "seconds": evaluated})
        # Return to Qt after each synchronous evaluation so Maya and the
        # product can service their usual callbacks, timers and display work.
        interval = max(1, math.ceil(MOTION_INTERVAL_MS - (evaluated - started) * 1000))
        MOTION_TIMER[0].start(interval)
    except Exception:
        stop_motion()
        fail(traceback.format_exc()[-1500:])


def stop_motion():
    if MOTION_TIMER[0] is None:
        return
    MOTION_TIMER[0].stop()
    MOTION_TIMER[0] = None
    RESULT["motion"]["stopped_seconds"] = time.perf_counter()


def cache_panel_state():
    return {"status": gui.control(PANEL, "cacheStatus").text(),
            "mode": CONTROLLER.snapshot()["mode"],
            "capture_enabled": gui.control(PANEL, "captureButton").isEnabled(),
            "time": cmds.currentTime(query=True)}


def observe_cache_ready(panel):
    """Only credit the upload started by this capture on this session."""
    from mtou_livelink.diagnostics import cache_summary_text
    from mtou_livelink.strings import text

    request = RESULT.get("cache_request")
    if not request or request["id"] != RESULT["ack"]:
        return
    cached = CONTROLLER._cached_playback
    view = CONTROLLER._cached_view
    if not cached or not view or view.state != "READY" or not view.cache_summary:
        return
    summary = view.cache_summary
    session = CONTROLLER._session_id_of(CONTROLLER._session)
    label = gui.control(PANEL, "cacheStatus")
    progress = gui.control(PANEL, "cacheProgress")
    panel.update(cache_status=label.text(), cache_progress=progress.value(),
                 cache_upload=cached._active_upload_id, cache_session=session,
                 cache_range=summary.capture_range)
    first, last = request["range"]
    if (session and session == request["session"] and panel["mode"] == "cached"
            and cached._active_upload_id == request["previous_upload"] + 1
            and summary.capture_range == (first, last)
            and view.current == view.total == summary.frame_count == last - first + 1
            and label.isVisible() and text("cache_ready") in label.text()
            and cache_summary_text(summary) in label.text() and "上次捕获" in label.text()
            and progress.isVisible() and progress.value() == progress.maximum()):
        panel["ready_request"] = request["id"]


def cancel_cache_at(stage, first):
    """Use actual Qt clicks on the first visible update of each short-lived phase."""
    from mtou_livelink.cache import CachedPlayback
    from mtou_livelink.strings import text

    gui.set_capture_range(PANEL, first, first + 2)
    original = cmds.currentTime(query=True)

    def at_stage(view):
        if not view:
            return False
        if stage == "upload":
            return view.state == CachedPlayback.UPLOADING
        return (view.state == CachedPlayback.CAPTURING and
                (view.waiting_clear if stage == "clear" else view.current == 1))

    def observe(snapshot):
        if not at_stage(snapshot["cache"]):
            return
        unsubscribe()
        # A real click runs outside the Maya timer publishing the first sample.
        QtCore.QTimer.singleShot(0, cancel)

    def cancel():
        try:
            current = CONTROLLER.snapshot()["cache"]
            if not at_stage(current):
                raise AssertionError(f"Missed cancellation phase: {stage}")
            if stage in RESULT.get("cancel_cache", {}):
                raise AssertionError(f"Repeated cancellation: {stage}")
            before = cache_panel_state()
            if before["capture_enabled"]:
                raise AssertionError("Another capture is available while busy")
            gui.click(PANEL, "cancelCaptureButton")
            after = cache_panel_state()
            expected = text("cache_clear_unconfirmed" if stage == "upload" else "cache_cancelling")
            if expected not in after["status"] or after["capture_enabled"]:
                raise AssertionError(f"Cancellation feedback missing: {after}")
            RESULT.setdefault("cancel_cache", {})[stage] = {
                "original": original,
                "before": before, "after": after, "state": current.state,
                "waiting_clear": current.waiting_clear, "current": current.current}
        except Exception:
            fail(traceback.format_exc()[-1500:])

    unsubscribe = CONTROLLER.subscribe(observe)
    gui.click(PANEL, "captureButton")


def capture_over_limit():
    from unittest.mock import patch
    from mtou_livelink.config import MAX_CACHE_FRAME_COUNT

    gui.set_capture_range(PANEL, 0, MAX_CACHE_FRAME_COUNT)
    probe = RESULT["capture_limit"] = {"before": cache_panel_state()}
    scene = CONTROLLER._scene
    with patch.object(scene, "sample_world", wraps=scene.sample_world) as sample:
        gui.click(PANEL, "captureButton")
        probe["samples"] = sample.call_count


def check_capture_recovery():
    from mtou_livelink.strings import text

    probe = RESULT["capture_limit"]
    probe["after"] = cache_panel_state()
    codes = [(item["diagnostic"] or {}).get("code") for item in RESULT["dialogs"]
             if item["stage"] == "cache-limit"]
    if (codes != ["CACHED_PLAYBACK_FRAME_LIMIT"] or PANEL._message_boxes
            or probe["samples"] or probe["after"] != probe["before"]
            or not probe["after"]["capture_enabled"]
            or text("cache_preparing") in probe["after"]["status"]):
        raise AssertionError(f"Over-limit cache did not recover: {codes}, {probe}")


def run_command(command):
    global SWAP_STOP
    action = command.get("action")
    if action in ("sequence_start", "sequence_stop", "camera_update", "camera_apply"):
        gui.page(PANEL, gui.CAMERA)
        gui.click(PANEL, {"sequence_start": "startSequenceButton",
                          "sequence_stop": "stopSequenceButton",
                          "camera_update": "updateCameraButton", "camera_apply": "applyCameraButton"}[action])
    elif action == "imported_view":
        imported_view(command)
    elif action == "play":
        # cmds.play(state=False) adds an undo entry even in a clean Maya
        # session. Drive native playback without inserting a test command.
        oma.MAnimControl.playForward()
    elif action == "stop":
        oma.MAnimControl.stop()
    elif action == "connect":
        if CONTROLLER._session is None and CONTROLLER.snapshot()["connection"] != "reconnecting":
            gui.click(PANEL, "connectButton")
    elif action == "stage":
        # Names the scenario the following dialogs belong to.
        RESULT["stage"] = command.get("name") or "startup"
        record_plugins()
    elif action == "motion_start":
        start_motion(command)
    elif action == "motion_stop":
        stop_motion()
    elif action == "realtime_performance":
        probe_realtime_performance(command)
    elif action == "snapshot":
        RESULT["snapshot"] = snapshot()
        record_plugins()
    elif action == "world_snapshot":
        RESULT["world_snapshot"] = world_snapshot()
    elif action == "pose_evidence":
        write_pose_evidence(command["name"])
    elif action == "pose_realtime":
        request_realtime_pose(command)
    elif action == "end_pose_edit":
        same_frame_morph_edit()
    elif action == "cache_evidence":
        write_cache_evidence(command["name"])
    elif action == "sample_plugins":
        maya_prefs_template.record_plugin_sample(
            RESULT, command.get("name") or "sample", RESULT.get("stage", "startup"),
            cmds.pluginInfo(query=True, listPlugins=True) or [], time.time() - STARTED)
    elif action == "panel_shot":
        name = command.get("name", "panel")
        was_open = bool(gui.windows(gui.DIAGNOSTICS))
        diagnostic_window = PANEL.show_diagnostics()
        details = gui.control(diagnostic_window, "diagnosticDetails").toPlainText()
        RESULT.setdefault("panel_diagnostics", {})[name] = details
        RESULT.setdefault("panel_latest_diagnostics", {})[name] = gui.control(
            PANEL, "diagnosticLatest").toPlainText()
        RESULT.setdefault("panel_capture_state", {})[name] = {
            "connection": gui.control(PANEL, "connectionStatus").text(),
            "authority": gui.control(PANEL, "timeAuthority").text(),
            "beam_animation": PANEL.beam.animation_active,
        }
        if name == "cache-ready" and RESULT.get("cache_request"):
            if "ready_request" not in RESULT["panel"]:
                raise AssertionError("Maya cache left Ready before the screenshot")
            RESULT["panel_capture_state"][name]["cache"] = RESULT["panel"]
        grab_windows(name)
        if not was_open:
            diagnostic_window.close()
    elif action == "time":
        if observing_swap():
            previous = cmds.currentTime(query=True)
            if previous != float(command["frame"]):
                remember_swap_pose(previous, required=False)
                with POSE_LOCK:
                    SWAP_STOP += 1
        preserve = command.get("preserve_undo") and cmds.undoInfo(query=True, state=True)
        if preserve:
            cmds.undoInfo(stateWithoutFlush=False)
        try:
            cmds.currentTime(float(command["frame"]), update=True)
        finally:
            if preserve:
                cmds.undoInfo(stateWithoutFlush=True)
        RESULT["time_evaluated"] = {"frame": cmds.currentTime(query=True),
                                    "seconds": time.perf_counter()}
    elif action == "disconnect":
        if CONTROLLER._session is not None or CONTROLLER.snapshot()["connection"] == "reconnecting":
            gui.click(PANEL, "connectButton")
    elif action == "fatal_protocol":
        # A real malformed packet on the existing session exercises the fatal
        # protocol end path. The product's serializer and sender stay in use.
        CONTROLLER._session._worker.submit_control(
            {"type": "invalid_pose_probe"})
    elif action == "workflow":
        gui.page(PANEL, gui.CONNECTION)
        target = command["target"]
        gui.click(PANEL, "workflowModel" if target == "model" else "workflowAnimation")
    elif action == "blendshapes":
        gui.page(PANEL, gui.CONNECTION)
        gui.set_checked(PANEL, "blendshapesCheck", command["enabled"])
    elif action == "set_attrs":
        edit_attrs(command["edits"])
    elif action in ("undo", "redo"):
        name = cmds.undoInfo(query=True, **{action + "Name": True})
        if name != "MtoU GUI acceptance":
            raise RuntimeError("next Maya %s is not the test edit: %s" % (action, name))
        {"undo": cmds.undo, "redo": cmds.redo}[action]()
    elif action == "set_role":
        root = alternate_root() if command["target"] == "alternate" else FIXTURE["root"]
        cmds.select(root, replace=True)
        gui.page(PANEL, gui.CONNECTION)
        gui.click(PANEL, "setRoleButton")
    elif action == "mode":
        gui.page(PANEL, gui.PREVIEW)
        target = command["target"]
        gui.click(PANEL, "cachedMode" if target == "cached" else "realtimeMode")
    elif action == "cancel_cache":
        cancel_cache_at(command["stage_name"], command["first"])
    elif action == "retry_cache":
        if "上次捕获" not in gui.control(PANEL, "cacheStatus").text():
            raise AssertionError("The completed capture is no longer identified")
        gui.click(PANEL, "uploadButton")
    elif action == "capture_over_limit":
        capture_over_limit()
    elif action == "check_capture_recovery":
        check_capture_recovery()
    elif action == "capture":
        start, end = command["range"]
        gui.set_capture_range(PANEL, start, end)
        if command.get("check_ready_panel"):
            RESULT["cache_request"] = {
                "id": command["id"], "range": [start, end],
                "session": CONTROLLER._session_id_of(CONTROLLER._session),
                "previous_upload": CONTROLLER._cached_playback._upload_id}
        gui.click(PANEL, "captureButton")
    elif action == "set_secondary":
        select_secondary()
        gui.page(PANEL, gui.CONNECTION)
        gui.click(PANEL, "setSecondaryButton")
    elif action == "join_secondary":
        gui.page(PANEL, gui.CONNECTION)
        expected = cmds.ls(FIXTURE["secondary"]["root"], long=True)[0]
        assert CONTROLLER.settings.secondary_root == expected
        assert not CONTROLLER.objects_state()["requested"]
        gui.click(PANEL, "joinSecondaryButton")
        assert CONTROLLER.objects_state()["requested"]
    elif action == "secondary_is_primary":
        # With a second object already set, the page only offers its removal.
        # Exercise the replacement guard directly so the old set must survive.
        cmds.select(FIXTURE["root"], replace=True)
        CONTROLLER.set_secondary_object()
    elif action == "remove_secondary":
        gui.page(PANEL, gui.CONNECTION)
        gui.click(PANEL, "removeSecondaryButton")
    elif action == "secondary_page":
        target = gui.CAMERA if command["target"] == "camera" else gui.CONNECTION
        gui.page(PANEL, target)
        root_label = gui.control(PANEL, "secondaryRoot")
        root = CONTROLLER.objects_state()["secondary"]
        label_matches = root in (root_label.text(), root_label.toolTip())
        RESULT["secondary_page"] = {
            "connection_page": target == gui.CONNECTION,
            "secondary_visible": bool(root and root_label.isVisible() and label_matches
                                      and gui.control(PANEL, "removeSecondaryButton").isVisible()),
        }
    elif action == "resources":
        RESULT["resources"] = census()
    elif action == "scene_state":
        RESULT["scene_state"] = scene_state()
    elif action == "close_panel":
        # The panel window's own close, as its title bar does.
        PANEL.close()
    elif action == "open_panel":
        open_panel()
    elif action == "new_scene":
        cmds.file(new=True, force=True)
    elif action == "reopen_scene":
        reopen_scene()
    elif action == "quit":
        quit_maya()
        return
    else:
        RESULT["errors"].append("unknown command " + str(action))


def select_secondary():
    secondary = FIXTURE["secondary"]
    selection = [secondary["root"]]
    if secondary.get("display"):
        selection.append(secondary["display"])
    cmds.select(selection, replace=True)


PANEL_CONTROLS = (("sequence_start", "startSequenceButton"), ("sequence_stop", "stopSequenceButton"),
                  ("camera_update", "updateCameraButton"), ("camera_apply", "applyCameraButton"),
                  ("realtime", "realtimeMode"),
                  ("cached", "cachedMode"), ("capture", "captureButton"))


def control_states():
    """Enabled controls, including those on other tabs; None with the panel closed."""
    return {name: gui.control(PANEL, control).isEnabled() if gui.windows(gui.MAIN) else None
            for name, control in PANEL_CONTROLS}


def poll_command():
    try:
        command = json.loads(Path(FIXTURE["command"]).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        return False
    if command.get("id", -1) <= LAST_ID[0]:
        return False
    LAST_ID[0] = command["id"]
    run_command(command)
    if command["action"] == "reopen_scene":
        # Keep the immediate reconnect. Observe undo history only after
        # Maya's own SceneOpened selection-mask job has reached idle.
        cmds.evalDeferred(lambda: RESULT.update(ack=command["id"]), lowestPriority=True)
    else:
        RESULT["ack"] = command["id"]
    return True


def tick():
    try:
        if MOTION_TIMER[0] is not None:
            # Dialog and connection observers stay subscribed. Pause the test
            # census and its result writes while the local timer drives motion.
            if poll_command():
                write_result()
            return
        ui_state = CONTROLLER.snapshot()
        RESULT["status"] = ui_state["sequence"]
        RESULT["objects"] = CONTROLLER.objects_state()
        RESULT["playing"] = bool(cmds.play(query=True, state=True))
        camera_state = ui_state["camera_import"]
        RESULT["camera"] = {key: camera_state.get(key) for key in (
            "sequence_path", "shots_digest", "output_resolution", "max_error_px", "camera_count")}
        RESULT["connected"] = CONTROLLER._session is not None and CONTROLLER._session_ready()
        if FIXTURE.get("pose_evidence") is True:
            # The sender can be ready before the panel reports its negotiation
            # warning. Keep that dialog with the startup that produced it.
            RESULT["connected"] = (RESULT["connected"] and ui_state["connection"] == "connected"
                                   and not PANEL._message_boxes)
        # 连接 does nothing while an ending session is still being torn down.
        RESULT["session_open"] = CONTROLLER._session is not None
        record_connection()
        if FIXTURE.get("legacy_display"):
            RESULT["capture"] = capture_record()
        RESULT["maya_time"] = cmds.currentTime(query=True)
        if ui_state["mode"] == "realtime":
            for stage, probe in RESULT.get("cancel_cache", {}).items():
                if "restored" not in probe:
                    probe["restored"] = RESULT["maya_time"]
                    if probe["restored"] != probe["original"]:
                        fail(f"Wrong frame after cancelling {stage}: {probe}")
        if FIXTURE.get("pose_evidence") is True:
            RESULT["pose_delivery"] = POSE_DELIVERY
        RESULT["panel_camera"] = panel_camera()
        view = CONTROLLER._cached_view
        RESULT["panel"] = {
            "workflow": CONTROLLER.settings.workflow, "mode": ui_state["mode"],
            "cached_state": getattr(view, "state", None) if view else None,
            "status": panel_status(),
            "controls": control_states()}
        observe_cache_ready(RESULT["panel"])
        poll_command()
        write_result()
    except Exception:
        RESULT["errors"].append(traceback.format_exc()[-1500:])
        write_result()


def quit_maya():
    TIMER[0].stop()
    stop_motion()
    RESULT["phase"] = "quitting"
    try:
        if gui.windows(gui.MAIN):
            PANEL.close()
        if "cancel_cache" in RESULT:
            resources = RESULT["cancel_cleanup"] = census()
            if any(resources[key] for key in ("callbacks", "script_jobs", "windows", "session_open")):
                fail(f"Cache workflow did not close cleanly: {resources}")
    except Exception:
        RESULT["errors"].append("close: " + traceback.format_exc()[-800:])
    if SWAP_EXPECTED:
        # Closing the panel has joined the sender. Compare every completed
        # write, including any that raced with the main thread's snapshot.
        RESULT["swap_packets"] = []
        for key, expected in SWAP_EXPECTED.items():
            observed = SWAP_SENDS.get(key, [])
            RESULT["swap_packets"].append({"stop": key[0], "identity_frame": key[1:],
                                           "expected": expected, "sent": observed})
            if not observed or any(value != expected for value in observed):
                RESULT["errors"].append(f"Sent poses do not match evaluated Maya joints and weights at {key}")
    # The supplied rig is never saved; the keyed copy only lived in memory.
    cmds.file(modified=False)
    RESULT["phase"] = "quit"
    write_result()
    cmds.quit(force=True)


def start():
    global CALLBACKS, DIALOG_OBSERVER
    try:
        DIALOG_OBSERVER = gui.observe_dialogs(record_dialog)
        RESULT["phase"] = "loading"
        write_result()
        open_scene()
        CALLBACKS = gui.CallbackCensus.install()
        install_session_census()
        if any(FIXTURE.get(key) for key in ("pose_evidence", "morph_evidence", "component_morphs")):
            install_pose_wire_recorder()
        launch_panel()
        if FIXTURE.get("legacy_display"):
            prepare_root_only()
        if FIXTURE.get("initial_edits"):
            edit_attrs(FIXTURE["initial_edits"])
        RESULT["phase"] = "panel"
        write_result()
        if "start_frame" in FIXTURE:
            cmds.currentTime(float(FIXTURE["start_frame"]), update=True)
        connect_role(connect=not FIXTURE.get("start_disconnected", False))
        RESULT["phase"] = "running"
        write_result()
        TIMER[0] = QtCore.QTimer()
        TIMER[0].timeout.connect(tick)
        # Connect immediately, but take the first undo snapshot only after
        # SceneOpened jobs have run, just as we do when reopening a scene.
        cmds.evalDeferred(lambda: TIMER[0].start(50), lowestPriority=True)
    except Exception:
        fail(traceback.format_exc()[-2000:])


maya.utils.executeDeferred(start)
