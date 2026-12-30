# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Opt-in Maya 2024 peer for the Unreal Sequence test.

    <mayapy> maya_sequence_peer.py --fixture fixture.json --result result.json

Use MTOU_MAYA_SCRIPTS to exercise packaged scripts. The fixture provides a
dedicated port, synthetic_bones, object_id, fps, frames and timeout_seconds.
Only a disposable in-memory scene is used. The root translates in X by the
current Maya frame in cm for verification on the receiving side.
"""

import argparse
import json
import os
import sys
import time
import traceback
from contextlib import ExitStack, contextmanager, nullcontext
from pathlib import Path
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
SCRIPTS = Path(os.environ.get("MTOU_MAYA_SCRIPTS", HERE.parent / "scripts")).resolve()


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


def create_character(cmds, frames, time_unit, bones=None):
    """Disposable character: one chain, one skinned mesh, one BlendShape."""
    bones = bones or [
        ["root", -1, [0, 0, 0, 0, 0, 0, 1, 1, 1, 1]],
        ["spine", 0, [0, 5, 0, 0, 0, 0, 1, 1, 1, 1]],
        ["tip", 1, [0, 5, 0, 0, 0, 0, 1, 1, 1, 1]],
    ]
    cmds.file(new=True, force=True)
    cmds.currentUnit(linear="cm", time=time_unit)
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
    base_x = bones[0][2][0]
    first, last = min(frames), max(frames)
    for frame in (first, max(first + 1, last)):
        cmds.setKeyframe(joints[0] + ".translateX", time=frame, value=base_x + frame,
                         inTangentType="linear", outTangentType="linear")
    cmds.playbackOptions(minTime=first, maxTime=max(first + 1, last))
    cmds.currentTime(frames[0])
    return joints[0]


def scene_state(cmds):
    return {
        "range": [cmds.playbackOptions(query=True, minTime=True),
                  cmds.playbackOptions(query=True, maxTime=True)],
        "cameras": sorted(cmds.ls(type="camera", long=True)),
        "selection": cmds.ls(selection=True, long=True),
        "playing": cmds.play(query=True, state=True),
        "undo_enabled": cmds.undoInfo(query=True, state=True),
        "undo": cmds.undoInfo(query=True, undoName=True),
        "time_unit": cmds.currentUnit(query=True, time=True),
    }


def mark_follow_samples(stack, session, tip, result):
    """Distinguish a new start from a cached or realtime pose at the very same frame."""
    import maya.api.OpenMaya as om
    import maya.cmds as cmds

    node = om.MSelectionList().add(tip).getDependNode(0)
    offset = om.MFnDependencyNode(node).findPlug("translateX", False)
    original = offset.asDouble()
    smile = cmds.ls(type="blendShape")[0] + ".weight[0]"
    starts = result["first_poses"] = []
    publish = session.set_sequence_revision

    def mark(revision):
        # API edits on the disposable joint leave the user's undo queue untouched.
        offset.setDouble(original + (revision or 0))
        if revision:
            starts.append(dict(revision=revision, frame=cmds.currentTime(query=True),
                               tip_y=cmds.getAttr(tip + ".translateY"), smile=cmds.getAttr(smile)))
        publish(revision)

    stack.callback(offset.setDouble, original)
    stack.enter_context(patch.object(session, "set_sequence_revision", mark))


@contextmanager
def observe_switch(controller, result, inject=False):
    import maya.cmds as cmds

    cache = controller._cached_playback
    session = controller._session
    assert session.hello_reply["session_id"] == result["session_id"]
    trace = result.setdefault("switches", {})[result["phase"]] = []
    fault = "injected cache exit observer failure"
    observations = []

    def observer(snapshot):
        if snapshot["cache"].state == cache.REALTIME and not observations:
            observations.append(snapshot["sequence"]["switching"])
            if inject:
                raise RuntimeError(fault)

    def record(target, name):
        original = getattr(target, name)

        def traced(*args):
            row = args[-1]
            if isinstance(row, dict) and row["type"] in (
                    "extension", "cache_clear", "cache_cleared", "sequence_control", "sequence_state"):
                trace.append(row)
            return original(*args)

        return patch.object(target, name, traced)

    with ExitStack() as stack:
        stack.callback(controller.subscribe(observer))
        warning = stack.enter_context(patch.object(cmds, "warning", wraps=cmds.warning))
        for target, name in ((session, "submit_sequence"), (session, "submit_cached"),
                             (controller, "_receive_sequence"), (cache, "_route_outcome")):
            stack.enter_context(record(target, name))
        try:
            yield trace
        finally:
            notices = [str(call) for call in warning.call_args_list if fault in str(call)]
            result.setdefault("observer_warnings", []).extend(notices)
    assert observations == [True] and len(notices) == int(inject)
    if result["phase"] == "starting" and result.get("diagnostic_retry"):
        return  # Report this failure after exercising the second exit in the same session.
    events = [row.get("payload", {}).get("event", row["type"]) for row in trace]
    expected = ["intent"] if result["phase"] == "pause_switch" else []
    assert events == expected + ["check", "result", "accept", "confirmed", "cache_clear",
                                 "cache_cleared", "sequence_control", "sequence_state"], events


def exercise(fixture, result, result_path):
    import maya.cmds as cmds
    from mtou_livelink import config, mayaapi
    from mtou_livelink.controller import Controller

    config.PORT = int(fixture["port"])
    if fixture.get("object_id", "character") != config.CHARACTER_OBJECT_ID:
        raise ValueError("expected the primary character")
    frames = [float(number) for number in fixture.get("frames", [1, 5, 5.5, 24, 3])]
    fps = float(fixture.get("fps", 30))
    unit = {24: "film", 25: "pal", 30: "ntsc", 48: "show", 50: "palf", 60: "ntscf"}.get(
        fps, f"{fps:g}fps")
    root = create_character(cmds, frames, unit, fixture.get("synthetic_bones"))
    timeout = float(fixture.get("timeout_seconds", 45))
    controller = Controller()
    probes = ExitStack()

    switches = fixture.get("cache_switches", False)

    def phase(name):
        result["phase"] = name
        write_json(result_path, result)

    def wait(condition, delay=0.0, allowed=()):
        started = time.monotonic()
        while True:
            # Standalone Maya has no event loop to run the panel's timer.
            mayaapi.drain_deferred()
            session = controller._session
            if session is None:
                raise RuntimeError(str(controller.snapshot()["diagnostic"]))
            cached = controller._cached_playback
            if cached and session.time_control.cache_holds_connection():
                if cached.view.state == cached.CAPTURING:
                    cached._capture_step()
                # Hold only the cache poller while the socket receives the new selection.
                hold_clear = (result["phase"] == "change_target"
                              and controller._sequence.scene["selection_revision"] == result["before_change"])
                hold_cancel = result["phase"] == "cancel_clear" and controller._sequence.switch is not None
                if cached.view.state != cached.CLEARING or not (hold_clear or hold_cancel):
                    cached._poll()
            else:
                session._sample_and_submit()
            state = controller.snapshot()["sequence"]
            if state["code"] and state["code"] not in allowed:
                raise RuntimeError(f'{state["code"]}: {state["message"]}')
            elapsed = time.monotonic() - started
            if elapsed >= delay and condition(state):
                return state
            if elapsed > timeout:
                raise TimeoutError(f'Timed out in {result["phase"]}: {state}')
            time.sleep(0.01)

    try:
        controller.start()
        controller._capture_scene(root)
        result["phase"] = "connecting"
        controller.connect()
        wait(lambda state: state["selection_revision"] and state["cache_follow_supported"]
             if switches else state["sequence_path"])
        result["session_id"] = controller._session.hello_reply["session_id"]
        baseline = scene_state(cmds)
        if switches:
            from mtou_livelink.strings import text

            cached = controller._cached_playback
            controller.set_mode(config.CACHED_MODE)
            cached.capture(capture_range=(-2, 10))
            wait(lambda state: cached.view.state == cached.READY)
            phase("closed_ready")
            wait(lambda state: cached.view.state == cached.SEEKED and cached.view.loop_enabled)
            held, clear_id = cached.view, cached._clear_id
            assert held.source_frame == 2
            assert controller.actions()["start_sequence"] == (False, text("sequence_requires_scene"))
            controller.start_sequence()
            assert cached.view == held and cached._clear_id == clear_id
            phase("open_sequence")
            wait(lambda state: state["sequence_path"])
            controller.start_sequence()
            wait(lambda state: state["code"] == "SEQUENCE_RATE_MISMATCH", allowed=("SEQUENCE_RATE_MISMATCH",))
            assert cached.view == held and cached._clear_id == clear_id
            phase("cancel_result")
            notice = controller._switch_notice
            queued = []

            def hold_result(body):
                if body["event"] == "result" and not body["code"]:
                    queued.append(body)
                    phase("result_held")
                elif body["event"] == "cancel" and queued:
                    notice(queued[0])
                    notice(body)
                    notice(queued[0])
                    result["cancel_before_clear"] = True
                else:
                    notice(body)

            with patch.object(controller, "_switch_notice", side_effect=hold_result):
                wait(lambda state: result.get("cancel_before_clear") or
                     (queued and time.monotonic() >= controller._sequence.switch_deadline),
                     allowed=("SEQUENCE_RATE_MISMATCH", "SEQUENCE_UNAVAILABLE"))
            assert result.get("cancel_before_clear"), "UE cancellation after successful preflight never arrived"
            assert cached.view == held and cached._clear_id == clear_id
            # UE has granted permission, but Maya has not consumed it yet. Expiry
            # must keep the paused cache, including when the permission is replayed.
            phase("cancel_grant")
            delayed = []
            # First wait for UE to observe the disposition. Then keep it in
            # flight until Maya receives a fresh intent on the same upload.
            for expected_mode in (1, 2):
                result["expired_grant"] = False
                queued.clear()

                def hold_grant(body):
                    if body["event"] == "confirmed":
                        queued.append(body)
                        phase("grant_held")
                    elif body["event"] == "cancel" and queued:
                        controller._sequence.switch_deadline = 0
                        notice(queued[0])
                        notice(body)
                        result["expired_grant"] = True
                    else:
                        notice(body)

                submit = controller._session.submit_sequence

                def hold_disposition(row):
                    if expected_mode == 2 and row.get("payload", {}).get("event") == "cancel":
                        delayed.append(row)
                    else:
                        submit(row)

                with patch.object(controller._session, "submit_sequence", side_effect=hold_disposition), \
                        patch.object(controller, "_switch_notice", side_effect=hold_grant):
                    wait(lambda state: result.get("expired_grant") and state["mode_revision"] == expected_mode,
                         allowed=("SEQUENCE_UNAVAILABLE",))
                assert cached.view == held and cached._clear_id == clear_id
                assert not controller._sequence.switch
                assert "保留缓存" in controller.snapshot()["sequence"]["message"]
                notice(queued[0])
                if expected_mode == 1:
                    phase("grant_retired")
            result["before_change"] = controller._sequence.scene["selection_revision"]
            assert len(delayed) == 1

            def retry_before_disposition(body):
                notice(body)
                if body["event"] == "intent":
                    assert controller._sequence.switch["intent_id"] == body["intent_id"]
                    submit(delayed.pop())
                    result["retry_before_disposition"] = True

            with patch.object(controller, "_switch_notice", side_effect=retry_before_disposition):
                phase("change_target")
                wait(lambda state: cached.view.state == cached.REALTIME and not state["enabled"]
                     and state["selection_revision"] > result["before_change"],
                     allowed=("SEQUENCE_RATE_MISMATCH", "SEQUENCE_UNAVAILABLE"))
            assert not delayed
            assert not controller._sequence.pending and cached._clear_id == clear_id + 1
            controller.set_mode(config.CACHED_MODE)
            controller.upload_cache()
            wait(lambda state: cached.view.state == cached.READY, allowed=("SEQUENCE_UNAVAILABLE",))
            before_cancel = controller._sequence.revision
            phase("cancel_clear")
            wait(lambda state: cached.view.state == cached.REALTIME and not state["enabled"]
                 and state["mode_revision"] > before_cancel, allowed=("SEQUENCE_UNAVAILABLE",))
            assert not controller._sequence.pending and cached._clear_id == clear_id + 2
            # Deliver an old start as if already submitted when UE cancelled.
            # Its mode revision must be obsolete before the independent retry.
            from mtou_livelink.protocol import make_sequence_control
            controller._session.submit_sequence(make_sequence_control(
                result["session_id"], controller._sequence.scene["selection_revision"], before_cancel, True, fps))
            result["cancel_after_clear"] = True
            controller.set_mode(config.CACHED_MODE)
            controller.upload_cache()
            wait(lambda state: cached.view.state == cached.READY)
            phase("loop_ready")
            wait(lambda state: cached.view.loop_round > 0, allowed=("SEQUENCE_UNAVAILABLE",))
            result["loop_round"] = cached.view.loop_round
            assert scene_state(cmds) == baseline and cmds.currentTime(query=True) == frames[0]
            mark_follow_samples(probes, controller._session, fixture["synthetic_bones"][-1][0], result)

        result["phase"] = "starting"
        inject = fixture.get("inject_switch_fault", True)
        with observe_switch(controller, result, inject) if switches else nullcontext([]) as trace:
            controller.start_sequence()
            # On the broken build UE withdraws the check after clearing. Only
            # that observed cancellation permits a retry for diagnosis (#96).
            def started_or_cancelled(state):
                return state["enabled"] or (
                    switches and not state["pending"] and cached.view.state == cached.REALTIME
                    and any(row.get("payload", {}).get("event") == "cancel" for row in trace)
                    and trace[-1]["type"] == "sequence_state" and not trace[-1]["enabled"])

            started = wait(started_or_cancelled)
            if not started["enabled"]:
                result["diagnostic_retry"] = started
                controller.start_sequence()
                started = wait(lambda state: state["enabled"])
        result["start_revision"] = started["mode_revision"]
        result["phase"] = "following"
        for index, frame in enumerate(frames):
            if index:
                cmds.currentTime(frame)
            wait(lambda state: state["enabled"], 0.8 if index == len(frames) - 1 else 0.2)
            actual = cmds.currentTime(query=True)
            if abs(actual - frame) > 1e-6 or baseline != scene_state(cmds):
                raise RuntimeError(f"Unexpected change to Maya at frame {frame}")
            result["frames"].append(actual)
        result["phase"] = "stopping"
        controller.stop_sequence()
        stopped = wait(lambda state: not state["enabled"] and not state["pending"], 0.5)
        result["stop_revision"] = stopped["mode_revision"]
        if result["stop_revision"] <= result["start_revision"]:
            raise RuntimeError("Expected a newer revision on stop")
        if switches:
            controller.set_mode(config.CACHED_MODE)
            controller.upload_cache()
            wait(lambda state: cached.view.state == cached.READY)
            phase("pause_ready")
            wait(lambda state: cached.view.state == cached.PAUSED)
            result["paused_frame"] = cached.view.source_frame
            phase("pause_switch")
            with observe_switch(controller, result):
                wait(lambda state: state["enabled"], 0.25)
            if result.get("diagnostic_retry"):
                raise AssertionError("First switch required a retry after UE cancelled it")
            assert scene_state(cmds) == baseline and cmds.currentTime(query=True) == frames[-1]
            result["start_revision"] = controller._sequence.revision
            controller.stop_sequence()
            result["stop_revision"] = wait(lambda state: not state["enabled"] and not state["pending"], 0.25)["mode_revision"]
            controller.set_mode(config.CACHED_MODE)
            controller.upload_cache()
            wait(lambda state: cached.view.state == cached.READY)
            phase("lose_clear")
            controller.start_sequence()
            # Simulate loss after the real clear was submitted. No reply reaches the cache owner.
            route = cached._route_outcome
            dropped = []

            def withhold(row):
                if row["type"] == "cache_cleared":
                    dropped.append(row["clear_id"])
                else:
                    route(row)

            with patch.object(cached, "_route_outcome", side_effect=withhold):
                wait(lambda state: dropped and cached.view.state == cached.CLEARING)
                assert dropped == [cached._awaiting_clear]
                cached._clear_wait_deadline = 0
                cached._poll()
                until = time.monotonic() + timeout
                while controller._session and time.monotonic() < until:
                    mayaapi.drain_deferred()
                    time.sleep(0.01)
                assert controller._session is None and controller._last_diagnostic["code"] == "STREAM_INTERRUPTED"
                result["clear_timeout"] = True
        else:
            controller.disconnect()
    finally:
        probes.close()
        controller.close()
    result["time_after"] = cmds.currentTime(query=True)
    result["unchanged"] = baseline == scene_state(cmds) and abs(result["time_after"] - frames[-1]) < 1e-6
    if not result["unchanged"]:
        raise RuntimeError("Maya scene changed on stop")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--result", required=True)
    args = parser.parse_args()
    result = {"ok": False, "phase": "loading", "errors": [], "session_id": 0,
              "frames": [], "time_after": None, "unchanged": False,
              "start_revision": 0, "stop_revision": 0}
    write_json(args.result, result)
    try:
        fixture = read_json(args.fixture)
        if not fixture:
            raise ValueError("Missing or invalid fixture")
        import maya.standalone
        maya.standalone.initialize(name="python")
        try:
            sys.path.insert(0, str(SCRIPTS))
            exercise(fixture, result, args.result)
        finally:
            maya.standalone.uninitialize()
        result.update(phase="done", ok=True)
    except Exception as exc:
        result["errors"].append(f'{result["phase"]}: {exc}')
        result["traceback"] = traceback.format_exc()[-2000:]
        result["phase"] = "not-ready" if result["phase"] == "connecting" else "failed"
    write_json(args.result, result)
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
