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
from pathlib import Path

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
        "undo": cmds.undoInfo(query=True, undoName=True),
        "time_unit": cmds.currentUnit(query=True, time=True),
    }


def exercise(fixture, result):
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

    def wait(condition, delay=0.0):
        started = time.monotonic()
        while True:
            # Standalone Maya has no event loop to run the panel's timer.
            mayaapi.drain_deferred()
            session = controller._session
            if session is None:
                raise RuntimeError(str(controller.snapshot()["diagnostic"]))
            session._sample_and_submit()
            state = controller.snapshot()["sequence"]
            if state["code"]:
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
        wait(lambda state: state["sequence_path"])
        result["session_id"] = controller._session.hello_reply["session_id"]
        baseline = scene_state(cmds)
        result["phase"] = "starting"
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
        controller.disconnect()
    finally:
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
            exercise(fixture, result)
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
