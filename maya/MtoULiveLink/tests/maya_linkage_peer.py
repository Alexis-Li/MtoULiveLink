# ruff: noqa: E402
"""Opt-in linkage peer for the Unreal linkage acceptance test.

Runs in `mayapy` with a disposable synthetic character, connects to the Unreal
listener from the fixture, enters the linkage mode, follows the camera/time
targets Unreal evaluates, answers with complete pose groups, records the actual
application evidence, then returns to realtime and verifies that the scene was
restored. It never opens or saves a production scene.

    <mayapy> maya_linkage_peer.py --fixture fixture.json --result result.json

Set MTOU_MAYA_SCRIPTS to the packaged scripts directory when testing a release.

Fixture keys: `port`, optional `object_id` (default `character`), `targets`
(last planned evaluation serial), `timeout_seconds` (per phase), `fps`,
optional `delay_seconds` (pause before leaving), `synthetic_bones`.
Result keys: `ok`, `phase`, `targets`, `groups`, `applied`, `converged`,
`final_eval_serial`, `final_eval_id`, `restore`, `errors`, `time_before`,
`time_after`, `camera_after`.
"""

import argparse
import importlib.util
import json
import os
import sys
import time
import traceback
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPTS = Path(os.environ.get("MTOU_MAYA_SCRIPTS", HERE.parent / "scripts")).resolve()
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from mtou_livelink import mayaapi as mtou_mayaapi  # noqa: E402
from mtou_livelink import config as mtou_config  # noqa: E402
from mtou_livelink import link_host as mtou_link_host  # noqa: E402
from mtou_livelink import linkage as mtou_linkage  # noqa: E402
from mtou_livelink import scene as mtou_scene  # noqa: E402
from mtou_livelink import session as mtou_session  # noqa: E402
from mtou_livelink import space as mtou_space  # noqa: E402


def read_json(path):
    try:
        return json.loads(Path(path).read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        return None


def write_json(path, value):
    data = json.dumps(value, ensure_ascii=True)
    for attempt in range(50):
        try:
            Path(path).write_text(data, encoding="utf-8")
            return
        except PermissionError:
            if attempt == 49:
                raise
            time.sleep(0.02)


def create_character(cmds, bones=None):
    """Disposable character: one chain, one skinned mesh, one BlendShape."""
    bones = bones or [
        ["root", -1, [0, 0, 0, 0, 0, 0, 1, 1, 1, 1]],
        ["spine", 0, [0, 5, 0, 0, 0, 0, 1, 1, 1, 1]],
        ["tip", 1, [0, 5, 0, 0, 0, 0, 1, 1, 1, 1]],
    ]
    cmds.file(new=True, force=True)
    cmds.currentUnit(linear="cm", time="ntsc")
    group = cmds.createNode("transform", name="Group")
    motion = cmds.createNode("transform", name="MotionSystem", parent=group)
    add = cmds.createNode("transform", name="Add_Ctrl_grp", parent=motion)
    display_group = cmds.createNode("transform", name="Display_ctrl_grp", parent=add)
    display = cmds.createNode("transform", name="Display_ctrl", parent=display_group)
    cmds.addAttr(display, longName="clothes", attributeType="enum",
                 enumName="Clothes01")
    import maya.api.OpenMaya as om
    joints = []
    for name, parent, transform in bones:
        joint = cmds.createNode(
            "joint", name=name, parent=group if parent < 0 else joints[parent])
        matrix = om.MTransformationMatrix()
        matrix.setTranslation(
            om.MVector(transform[0], transform[2], transform[1]), om.MSpace.kTransform)
        matrix.setRotation(
            om.MQuaternion(-transform[3], -transform[5], -transform[4], transform[6]))
        matrix.setScale((transform[7], transform[9], transform[8]),
                        om.MSpace.kTransform)
        cmds.xform(joint, objectSpace=True, matrix=list(matrix.asMatrix()))
        joints.append(joint)
    mesh = cmds.polyCube(name="SM_Clothes01")[0]
    cmds.parent(mesh, group)
    target = cmds.duplicate(mesh, name="ShapeTarget")[0]
    cmds.move(0.2, 0, 0, target + ".vtx[*]", relative=True)
    blend = cmds.blendShape(target, mesh)[0]
    cmds.aliasAttr("Smile", blend + ".weight[0]")
    cmds.delete(target)
    # The Unreal fixture decides the skeleton, so skin whatever chain it gave
    # us instead of assuming a fixed joint count.
    deformers = joints[1:] or joints
    cmds.skinCluster(*(deformers + [mesh]), toSelectedBones=True)
    tip = bones[-1][0]
    cmds.setKeyframe(tip + ".translateY", time=1, value=0)
    cmds.setKeyframe(tip + ".translateY", time=24, value=8)
    # The alias names the plug; keying goes through the node attribute.
    cmds.setKeyframe(blend + ".weight[0]", time=1, value=0.0)
    cmds.setKeyframe(blend + ".weight[0]", time=24, value=0.75)
    cmds.currentTime(1)
    return group, joints[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--result", required=True)
    args = parser.parse_args()
    fixture = read_json(args.fixture) or {}
    result = {"ok": False, "phase": "loading", "targets": 0, "groups": 0,
              "applied": [], "converged": False, "restore": [], "errors": []}
    write_json(args.result, result)

    import maya.standalone
    maya.standalone.initialize(name="python")
    try:
        import maya.cmds as cmds

        entry = SCRIPTS / "MtoULiveLink.py"
        spec = importlib.util.spec_from_file_location("MtoULinkagePeer", str(entry))
        entry_module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(entry_module)
        mtou_config.PORT = int(fixture["port"])

        unused_group, root = create_character(cmds, fixture.get("synthetic_bones"))
        fps = float(fixture.get("fps", 24.0))
        cmds.playbackOptions(minTime=1.0, maxTime=24.0)
        cmds.currentTime(1.0)
        scene = mtou_scene.CharacterScene.capture(root)
        object_id = str(fixture.get("object_id", mtou_config.CHARACTER_OBJECT_ID))
        linear_unit = cmds.currentUnit(query=True, linear=True)
        result["phase"] = "connecting"
        write_json(args.result, result)

        events = []
        session_events = []
        peer = {}
        status = {"targets": 0, "applied": [], "groups": 0, "errors": []}
        final_eval_serial = max(1, int(fixture.get("targets", 5)))
        timeout = float(fixture.get("timeout_seconds", 60.0))
        exit_revision = 2

        def follow_mode_state(link, reply):
            try:
                link.note_mode_state(reply)
                if (reply.get("mode") == mtou_config.REALTIME_MODE
                        and reply.get("mode_revision") == exit_revision):
                    status["exit_reply"] = dict(reply)
            except Exception as exc:
                status["errors"].append("{0}: {1}".format(type(exc).__name__, exc))

        def dispatch(reply):
            # Statements reach it from the session; targets and receipts from
            # the linkage lease. Nothing reaches the link before it exists.
            link = peer.get("link")
            reply_type = reply.get("type")
            if link is None and reply_type != "error":
                return None
            try:
                if reply_type == "camera_time":
                    status["targets"] += 1
                    link.offer_target(reply)
                    if reply.get("eval_serial") == final_eval_serial:
                        status["final_eval_id"] = reply["eval_id"]
                elif reply_type == "applied":
                    link.note_applied(reply)
                    status["applied"].append({
                        "eval_id": reply.get("eval_id"),
                        "applied": bool(reply.get("applied")),
                        "sample_serial": reply.get("sample_serial"),
                        "lag_seconds": reply.get("lag_seconds"),
                        "reason": reply.get("reason"),
                    })
                elif reply_type == "mode_state":
                    # Like the panel, apply mode statements on Maya's main
                    # thread. Ending can restore and sample the real scene.
                    mtou_mayaapi.run_deferred(
                        lambda: follow_mode_state(link, reply), cmds.evalDeferred)
                elif reply_type == "error":
                    status["errors"].append(
                        "{0}: {1}".format(reply.get("code"), reply.get("message")))
            except Exception as exc:  # a refusal must never kill the worker
                status["errors"].append("{0}: {1}".format(type(exc).__name__, exc))

        session = mtou_session.StreamingSession.start(
            scene, fps, on_event=session_events.append, object_id=object_id,
            scene_units=(linear_unit, mtou_space.centimeters_per_unit(linear_unit)),
            maya_version=cmds.about(version=True), on_statement=dispatch)
        connect_deadline = time.monotonic() + timeout
        while not session.is_ready and time.monotonic() < connect_deadline:
            if any(event.kind == "failed" for event in session_events):
                break
            mtou_mayaapi.drain_deferred()  # mayapy has no idle loop
            time.sleep(0.05)
        if not session.is_ready:
            result["errors"].append("streaming session did not become ready")
            result["phase"] = "not-ready"
            return finish(args.result, result, scene, session, cmds)

        # The greeting is recorded once the handshake completed, not when the
        # worker was merely started.
        result["hello_reply"] = session.hello_reply
        result["session_id"] = (session.hello_reply or {}).get("session_id")
        time_before = float(cmds.currentTime(query=True))
        result["time_before"] = time_before
        host = mtou_link_host.MayaLinkageHost(scene, [object_id])

        class RecordingLinkage(mtou_linkage.LinkageSession):
            def receive(self, reply):
                dispatch(reply)

        link = RecordingLinkage(
            host, session, on_event=events.append, object_id=object_id,
            space_revision=session.space_revision)
        peer["link"] = link
        link.set_session_id((session.hello_reply or {}).get("session_id"))
        link.enter(1)
        result["phase"] = "linkage"
        write_json(args.result, result)

        linkage_deadline = time.monotonic() + timeout
        while time.monotonic() < linkage_deadline:
            status["groups"] += link.pump()
            view = link.status()
            # Unreal can coalesce intermediate targets while Maya is busy.
            if view.converged and view.applied_eval_id == status.get("final_eval_id"):
                break
            if status["errors"] and not status["applied"]:
                break
            mtou_mayaapi.drain_deferred()  # mayapy has no idle loop
            time.sleep(0.005)
        delay = float(fixture.get("delay_seconds", 0.0))
        if delay:
            time.sleep(delay)
            status["groups"] += link.pump()

        view = link.status()
        final_eval_id = status.get("final_eval_id")
        converged = view.converged and view.applied_eval_id == final_eval_id
        if not converged:
            status["errors"].append("Linkage did not converge on evaluation serial {0}.".format(
                final_eval_serial))
        result.update(targets=status["targets"], groups=status["groups"],
                      applied=status["applied"], errors=status["errors"],
                      converged=converged, final_eval_serial=final_eval_serial,
                      final_eval_id=final_eval_id, linkage_status=view.detail,
                      recovery=list(link.recovery_records()),
                      events=[{"kind": event.kind, "detail": event.detail,
                               "diagnostic": event.diagnostic}
                              for event in events[-12:]],
                      pending=session.ordered_pending())
        result["phase"] = "leaving"
        write_json(args.result, result)
        # 返回实时 keeps Unreal's takeover; 结束预览 hands the writers back.
        # The fixture picks which exit this run proves.
        exit_target = str(fixture.get("exit", "realtime"))
        if exit_target not in ("realtime", "end"):
            raise ValueError("fixture exit must be 'realtime' or 'end'")
        result["exit"] = exit_target
        result["restore"] = list(link.leave(exit_target, exit_revision))
        exit_deadline = time.monotonic() + timeout
        while (time.monotonic() < exit_deadline and not status["errors"]
               and "exit_reply" not in status):
            mtou_mayaapi.drain_deferred()
            time.sleep(0.005)
        exit_reply = status.get("exit_reply")
        result["exit_reply"] = exit_reply
        if exit_reply is None:
            result["errors"].append("Unreal did not confirm exit revision {0}.".format(exit_revision))
        elif (exit_reply.get("session_id") != result["session_id"]
              or (session.supports_linkage_end_ack()
                  and exit_reply.get("leave_target") != exit_target)):
            result["errors"].append("Unreal confirmed a different linkage exit.")
        # Allow Unreal to consume the acknowledgment while this peer is still
        # connected; the Unreal side observes that its realtime gate opens.
        time.sleep(0.2)
        mtou_mayaapi.drain_deferred()
        result["time_after"] = float(cmds.currentTime(query=True))
        result["camera_after"] = bool(cmds.objExists(mtou_config.LINK_CAMERA_NAME))
        result["ok"] = (not result["errors"] and result["groups"] > 0
                        and result["applied"] and not result["restore"]
                        and abs(result["time_after"] - time_before) < 1.0e-6
                        and not result["camera_after"])
        result["phase"] = "done"
        return finish(args.result, result, scene, session, cmds)
    except Exception as exc:
        result["errors"].append(str(exc))
        result["traceback"] = traceback.format_exc()[-2000:]
        result["phase"] = "failed"
        write_json(args.result, result)
        maya.standalone.uninitialize()
        return 1


def finish(result_path, result, scene, session, cmds):
    try:
        if session is not None:
            session.stop()
    except Exception as exc:
        result["errors"].append("stop: {0}".format(exc))
    try:
        if scene is not None:
            scene.close()
    except Exception as exc:
        result["errors"].append("close: {0}".format(exc))
    write_json(result_path, result)
    import maya.standalone
    maya.standalone.uninitialize()
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
