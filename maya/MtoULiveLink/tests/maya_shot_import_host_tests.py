# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Camera acceptance cases included by the Maya host suite."""

import json
import tempfile
from copy import deepcopy
from pathlib import Path
from unittest import mock

from mtou_livelink import camera_import, controller, scene, shot_package
from mtou_livelink.mayaapi import cmds, om
from test_mtou_shot_package import corpus_inputs

_GROUP = "|MtoU_Cameras"
_MASTER = f"{_GROUP}|MtoU_MasterCamera"
_LAYER = "MtoU_Scene_Layer"
_POSE_PLUGS = ("tx", "ty", "tz", "rx", "ry", "rz")
_OPTICS = (
    "focalLength",
    "horizontalFilmAperture",
    "verticalFilmAperture",
    "horizontalFilmOffset",
    "verticalFilmOffset",
    "filmFit",
    "lensSqueezeRatio",
    "fStop",
    "focusDistance",
    "nearClipPlane",
    "farClipPlane",
    "displayFilmGate",
)


def _uuid(node):
    return cmds.ls(node, uuid=True)[0]


def _shape(transform):
    return cmds.listRelatives(transform, shapes=True, type="camera", fullPath=True)[0]


def _write(directory, manifest):
    source, shots, frames = (manifest[key] for key in ("source", "shots", "frames"))
    per_shot, source["shots_digest"] = shot_package._content_digests(source, shots, frames)
    for shot in shots:
        shot["content_digest"] = per_shot[shot["shot_id"]]
    path = directory / shot_package.MANIFEST
    path.write_text(json.dumps(manifest, ensure_ascii=False), encoding="utf-8")
    return path


def _manifest(with_scene=False):
    case = "scene-included" if with_scene else "two-shots-with-a-returning-cut"
    return json.loads(corpus_inputs()[case]["json"])


def _new_scene(axis="y"):
    cmds.file(new=True, force=True)
    cmds.upAxis(axis=axis, rotateView=False)
    cmds.currentUnit(linear="cm", angle="deg", time="film", updateAnimation=False)
    cmds.undoInfo(state=True, infinity=True)


def _user_scene():
    cube = cmds.polyCube(name="AnimatorCube", ch=False)[0]
    cmds.setKeyframe(cube + ".tx", time=7, value=8)
    cmds.setKeyframe(cube + ".tx", time=21, value=23)
    cmds.currentTime(11.25)
    cmds.playbackOptions(minTime=3, maxTime=56, animationStartTime=-11, animationEndTime=120)
    cmds.select(f"{cube}.vtx[1]")
    return cube


def _fbx_fixture(path, root_name="AssetRoot"):
    from maya import mel

    _new_scene(axis="z")
    cmds.loadPlugin("fbxmaya", quiet=True)
    root = cmds.createNode("transform", name=root_name)
    cube = cmds.polyCube(name="AssetMesh", width=2, height=3, depth=5, ch=False)[0]
    cube = cmds.parent(cube, root)[0]
    instance = cmds.instance(cube, name="AssetInstance")[0]
    cmds.setAttr(root + ".translate", 15, -29, 136)
    cmds.setAttr(root + ".rotate", 9, -22, 37)
    cmds.setAttr(cube + ".translate", 2, 8, 21)
    cmds.setAttr(cube + ".scale", 1.25, 0.65, 2.1)
    cmds.setAttr(instance + ".translate", 6, 3, -15)
    material = cmds.shadingNode("lambert", asShader=True, name="AssetMaterial")
    group = cmds.sets(renderable=True, noSurfaceShader=True, name="AssetMeshSG", empty=True)
    cmds.setAttr(material + ".color", 0.25, 0.5, 0.75, type="double3")
    cmds.connectAttr(material + ".outColor", group + ".surfaceShader")
    cmds.sets(cube, instance, edit=True, forceElement=group)
    cmds.select(root)
    mel.eval(
        "FBXResetExport; FBXExportFileVersion -v FBX202000; "
        "FBXExportInAscii -v false; FBXExportUpAxis z;"
    )
    mel.eval(f'FBXExport -f "{path.as_posix()}" -s;')
    _new_scene()


def _matrix(node):
    selection = om.MSelectionList()
    selection.add(node)
    return tuple(round(value, 6) for value in selection.getDagPath(0).inclusiveMatrix())


def _curve(plug):
    return cmds.connectionInfo(plug, sourceFromDestination=True).rsplit(".", 1)[0]


def _frames(plug):
    return [round(frame, 5) for frame in cmds.keyframe(_curve(plug), q=True, timeChange=True) or []]


def _values(plug):
    return cmds.keyframe(_curve(plug), q=True, valueChange=True)


def _owned_geometry_matrices():
    matrices = []
    for name in cmds.ls(dag=True, allPaths=True, long=True, type="mesh"):
        if cmds.objExists(name + ".mtouSceneOwned"):
            matrices.append(_matrix(name))
    return sorted(matrices)


def _snapshot():
    """Read the real scene rather than relying on the importer's undo status."""
    graph = {}
    iterator = om.MItDependencyNodes()
    while not iterator.isDone():
        node = iterator.thisNode()
        fn = om.MFnDependencyNode(node)
        path = fn.name()
        if node.hasFn(om.MFn.kDagNode):
            path = sorted(entry.fullPathName() for entry in om.MFnDagNode(node).getAllPaths())
        graph[fn.uuid().asString()] = path
        iterator.next()
    return {
        "graph": graph,
        "state": camera_import.read_imported_camera_state(),
        "unit": cmds.currentUnit(q=True, time=True),
        "frame": cmds.currentTime(q=True),
        "bounds": [
            cmds.playbackOptions(q=True, **{flag: True})
            for flag in ("minTime", "maxTime", "animationStartTime", "animationEndTime")
        ],
        "selection": cmds.ls(selection=True, long=True),
        "resolution": [
            cmds.getAttr("defaultResolution." + name)
            for name in (
                "width",
                "height",
                "pixelAspect",
                "deviceAspectRatio",
                "lockDeviceAspectRatio",
            )
        ],
        "user_keys": cmds.keyframe("AnimatorCube.tx", query=True, timeChange=True)
        if cmds.objExists("AnimatorCube")
        else None,
        "camera_keys": _values(_shape(_MASTER) + ".focalLength")
        if cmds.objExists(_MASTER)
        else None,
        "geometry": _owned_geometry_matrices(),
        "dirty": cmds.file(q=True, modified=True),
    }


class ShotImportHostTests:
    """Shared standalone host setup lives in maya_host_tests.py."""

    def _shot_directory(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        return Path(temporary.name)

    def _unchanged_on_refusal(self, action, code):
        before = _snapshot()
        with self.assertRaises(shot_package.ShotPackageError) as caught:
            action()
        self.assertEqual(code, caught.exception.code, str(caught.exception))
        self.assertEqual(before, _snapshot())
        return caught.exception.detail

    def test_shot_import_keys_the_master_and_shots_without_retiming_user_animation(self):
        _new_scene()
        user = _user_scene()
        directory = self._shot_directory()
        manifest = _manifest()
        _write(directory, manifest)
        selection = cmds.ls(sl=True, long=True)
        result = camera_import.import_shot_package(directory)
        self.assertEqual(("film", "23.976fps"), (result.previous_time_unit, result.time_unit))
        self.assertEqual("23.976fps", cmds.currentUnit(q=True, time=True))
        self.assertEqual(result.resolution, (1920, 1080))
        self.assertEqual([7.0, 21.0], _frames(user + ".tx"))
        self.assertEqual(selection, cmds.ls(sl=True, long=True))
        self.assertAlmostEqual(11.25, cmds.currentTime(q=True))
        self.assertAlmostEqual(56, cmds.playbackOptions(q=True, maxTime=True))
        self.assertAlmostEqual(120, cmds.playbackOptions(q=True, animationEndTime=True))
        self.assertEqual(1920, cmds.getAttr("defaultResolution.width"))
        self.assertEqual(1080, cmds.getAttr("defaultResolution.height"))
        self.assertAlmostEqual(1920 / 1080, cmds.getAttr("defaultResolution.deviceAspectRatio"))
        self.assertFalse(cmds.getAttr("defaultResolution.width", lock=True))

        for transform, frames in (
            (_MASTER, [-1, 0, 1, 2]),
            (f"{_GROUP}|Shot_01", [-1, 0, 2]),
            (f"{_GROUP}|Shot_02", [1]),
        ):
            shape = _shape(transform)
            plugs = [f"{transform}.{attr}" for attr in _POSE_PLUGS] + [
                f"{shape}.{attr}" for attr in _OPTICS
            ]
            for plug in plugs:
                self.assertEqual(frames, _frames(plug), plug)
                self.assertTrue(cmds.getAttr(plug, lock=True), plug)
                for cut_end in {0, 1}.intersection(frames):
                    self.assertEqual(
                        ["step"],
                        cmds.keyTangent(
                            _curve(plug), q=True, time=(cut_end, cut_end), outTangentType=True
                        ),
                        plug,
                    )
            self.assertTrue(cmds.getAttr(shape + ".displayResolution"))
            self.assertTrue(cmds.getAttr(shape + ".displayGateMask"))
            self.assertFalse(cmds.getAttr(shape + ".depthOfField"))
        self.assertTrue(cmds.getAttr(_GROUP + ".offsetParentMatrix", lock=True))
        self.assertTrue(cmds.getAttr(_GROUP + ".scaleZ", lock=True))
        self.assertEqual(list(om.MMatrix()), cmds.xform(_GROUP, q=True, ws=True, matrix=True))
        master = _shape(_MASTER)
        self.assertEqual(30, cmds.getAttr(master + ".focalLength", time=1))
        self.assertAlmostEqual(2.8, cmds.getAttr(master + ".fStop", time=1), places=5)
        self.assertEqual(410, cmds.getAttr(master + ".focusDistance", time=1))
        self.assertEqual(10, cmds.getAttr(master + ".nearClipPlane", time=1))
        self.assertEqual(75000, cmds.getAttr(master + ".farClipPlane", time=1))
        self.assertAlmostEqual(
            24 / 25.4, cmds.getAttr(master + ".horizontalFilmAperture", time=1), places=6
        )
        self.assertTrue(cmds.getAttr(master + ".displayFilmGate", time=1))
        self.assertIn("constrained_letterbox", result.state["approximations"])
        self.assertLess(result.checkpoint_report.max_error_px, 0.01)
        self.assertEqual(3, result.state["camera_count"])
        self.assertEqual(
            [-1, 1, 2], [segment["start_frame"] for segment in result.state["segments"]]
        )

    def test_shot_readback_does_not_scrub_the_character(self):
        _new_scene()
        _user_scene()
        path = _write(self._shot_directory(), _manifest())
        camera_import.import_shot_package(path)
        cmds.currentTime(11.25)
        before = om.MDGContext.current()
        times = []

        def record(time, *_):
            times.append(time.asUnits(om.MTime.uiUnit()))

        callback = om.MDGMessage.addTimeChangeCallback(record)
        try:
            result = camera_import.import_shot_package(path)
        finally:
            om.MMessage.removeCallback(callback)
        self.assertTrue(before.isCurrent())
        self.assertAlmostEqual(11.25, cmds.currentTime(query=True))
        self.assertFalse(result.checkpoint_report.warning)
        # Restoring interaction can notify at the user's own frame.
        for frame in times:
            self.assertAlmostEqual(11.25, frame)

    def test_shot_readback_failure_restores_context_and_rolls_back_new_keys(self):
        _new_scene()
        _user_scene()
        directory = self._shot_directory()
        manifest = _manifest()
        camera_import.import_shot_package(_write(directory, manifest))
        manifest["frames"][1]["camera"]["focal_length_mm"] = 70.0
        changed = _write(directory, manifest)
        before = om.MDGContext.current()
        project = camera_import._project_points
        calls = []

        def fail_on_shot(path, aspect, points):
            calls.append(path.fullPathName())
            if len(calls) == 2:
                raise RuntimeError("Failed to read the shot camera")
            return project(path, aspect, points)

        with mock.patch.object(camera_import, "_project_points", side_effect=fail_on_shot):
            self._unchanged_on_refusal(
                lambda: camera_import.import_shot_package(changed), "SHOT_IMPORT_APPLY_FAILED"
            )
        self.assertEqual(2, len(calls))
        self.assertNotEqual(*calls)
        self.assertTrue(before.isCurrent())
        self.assertTrue(cmds.undoInfo(q=True, state=True))
        self.assertTrue(cmds.undoInfo(q=True, redoQueueEmpty=True))

    def test_shot_import_reads_both_cameras_and_reports_mismatch_without_rejecting(self):
        _new_scene()
        directory = self._shot_directory()
        manifest = _manifest()
        path = _write(directory, manifest)
        original = camera_import._write_camera

        def change_one_camera(*args):
            path = original(*args)
            if args[0].shot_id == manifest["shots"][1]["shot_id"]:
                node = path.fullPathName()
                # This deliberately tests readback differing from the import plan.
                plug = node + ".focalLength"
                cmds.setAttr(plug, lock=False)
                cmds.setKeyframe(plug, time=1, value=33)
                cmds.setAttr(plug, lock=True)
            return path

        with mock.patch.object(camera_import, "_write_camera", side_effect=change_one_camera):
            result = camera_import.import_shot_package(path)
        report = result.checkpoint_report
        self.assertTrue(report.warning)
        self.assertGreater(report.max_error_px, 40)
        self.assertEqual((1, "shot"), (report.display_frame, report.camera))
        self.assertEqual(report.max_error_px, result.state["max_error_px"])
        self.assertEqual(30, cmds.getAttr(_shape(_MASTER) + ".focalLength", time=1))

    def test_shot_import_square_major_axis_and_z_up_use_the_real_camera(self):
        _new_scene(axis="z")
        cmds.currentUnit(angle="rad")
        directory = self._shot_directory()
        manifest = _manifest()
        manifest["source"]["output_resolution"] = {"width": 1080, "height": 1080}
        for frame in manifest["frames"]:
            sample = frame["camera"]
            sample.update(
                constrain_aspect_ratio=False,
                sensor_width_mm=36,
                sensor_height_mm=18,
                sensor_aspect_ratio=2,
                rendered_aspect_ratio=1,
                squeeze_factor=1,
                sensor_horizontal_offset_mm=0,
                sensor_vertical_offset_mm=0,
                aspect_axis_constraint="MaintainMajorAxisFOV",
                location=dict(x=20, y=-30, z=60),
                right=dict(x=0, y=1, z=0),
                up=dict(x=0, y=0, z=1),
                forward=dict(x=1, y=0, z=0),
            )
            for key in ("output_resolution", "aperture_resolution"):
                frame["gate"][key] = {"x": 1080, "y": 1080}
            # Square Unreal canvases retain the vertical FOV in MajorAxis mode.
            half_extent = 500 * 0.5 * sample["sensor_height_mm"] / sample["focal_length_mm"]
            for point in frame["checkpoints"]:
                ndc = point["ndc"]
                point["world_cm"] = dict(
                    x=520, y=-30 + half_extent * ndc["x"], z=60 + half_extent * ndc["y"]
                )
        result = camera_import.import_shot_package(_write(directory, manifest))
        self.assertLess(result.checkpoint_report.max_error_px, 0.01)
        self.assertEqual(2, cmds.getAttr(_shape(_MASTER) + ".filmFit", time=0))
        self.assertEqual(((20.0, 30.0, 60.0),), tuple(cmds.getAttr(_MASTER + ".translate", time=0)))

    def test_shot_import_updates_by_sequence_and_shot_identity_and_survives_scene_reload(self):
        _new_scene()
        directory = self._shot_directory()
        manifest = _manifest()
        path = _write(directory, manifest)
        camera_import.import_shot_package(path)
        kept = cmds.rename(f"{_GROUP}|Shot_01", "PreservedShot")
        kept = cmds.ls(kept, long=True)[0]
        removed = f"{_GROUP}|Shot_02"
        kept_shape = _shape(kept)
        focal_plug = kept_shape + ".focalLength"
        curve = cmds.listConnections(focal_plug, source=True, destination=False)[0]
        ids_before = tuple(_uuid(node) for node in (_MASTER, kept, kept_shape, removed, curve))
        holder = cmds.createNode("network", name="ExistingShotUse")
        cmds.addAttr(holder, longName="camera", attributeType="message")
        cmds.connectAttr(kept + ".message", holder + ".camera")
        cmds.addAttr(holder, longName="focalLength", attributeType="double")
        cmds.connectAttr(curve + ".output", holder + ".focalLength")

        only_shot = manifest["shots"][0]
        only_shot.update(
            display_name="Revised name",
            ranges=[dict(start_frame=0, end_frame=2)],
            start_frame=0,
            end_frame=2,
        )
        manifest["source"]["playback_range"]["start_frame"] = 0
        manifest["shots"] = [only_shot]
        manifest["frames"] = manifest["frames"][1:]
        for frame in manifest["frames"]:
            frame["shot_id"] = only_shot["shot_id"]
            frame["camera"]["focal_length_mm"] = 70.0
        result = camera_import.import_shot_package(_write(directory, manifest))
        self.assertEqual(3, result.state["camera_count"])
        self.assertEqual(1, len(result.retained_shots))
        self.assertEqual(
            ids_before, tuple(_uuid(node) for node in (_MASTER, kept, kept_shape, removed, curve))
        )
        self.assertEqual([0, 1, 2], _frames(focal_plug))
        self.assertEqual([70, 70, 70], _values(focal_plug))
        self.assertEqual([1], _frames(_shape(removed) + ".focalLength"))
        self.assertEqual(_uuid(kept), _uuid(cmds.listConnections(holder + ".camera")[0]))
        self.assertEqual(_uuid(curve), _uuid(cmds.listConnections(holder + ".focalLength")[0]))
        different_source = deepcopy(manifest)
        different_source["source"]["sequence_path"] = "/Game/New/LS_One.LS_One"
        self._unchanged_on_refusal(
            lambda: camera_import.import_shot_package(_write(directory, different_source)),
            "SHOT_IMPORT_SCENE_CONFLICT",
        )

        scene = directory / "work.ma"
        cmds.file(rename=str(scene))
        cmds.file(save=True, type="mayaAscii", force=True)
        _new_scene()
        self.assertFalse(camera_import.read_imported_camera_state()["sequence_name"])
        cmds.file(str(scene), open=True, force=True)
        self.assertEqual(result.state, camera_import.read_imported_camera_state())
        self.assertEqual(
            ids_before, tuple(_uuid(node) for node in (_MASTER, kept, kept_shape, removed, curve))
        )
        cmds.setAttr(_GROUP + ".mtouShotSummary", lock=False)
        cmds.setAttr(_GROUP + ".mtouShotSummary", '{"segments":null}', type="string")
        self.assertEqual(0, camera_import.read_imported_camera_state()["camera_count"])

    def test_shot_import_choices_keep_history_until_explicit_scene_import(self):
        directory = self._shot_directory()
        fbx = directory / shot_package.SCENE_FBX
        _fbx_fixture(fbx)
        path = _write(directory, _manifest(with_scene=True))
        _new_scene()
        panel = controller.Controller()
        user = cmds.polyCube(name="AssetRoot", ch=False)[0]
        identity = _uuid(user)
        cmds.setAttr(user + ".tx", 8)
        cmds.setAttr(user + ".tx", 9)
        cmds.undo()
        panel._interact = mock.Mock(return_value=None)
        original = _snapshot()
        panel.import_shot_package(path)
        kind, summary = panel._interact.call_args.args
        self.assertEqual("import_camera_scene", kind)
        self.assertIn("24 → 23.976", summary)
        self.assertIn("重做", summary)
        self.assertEqual(original, _snapshot())
        self.assertFalse(cmds.undoInfo(q=True, undoQueueEmpty=True))
        self.assertFalse(cmds.undoInfo(q=True, redoQueueEmpty=True))

        original_fbx = fbx.read_bytes()
        prepared = panel.preview_shot_package(path)
        fbx.write_bytes(original_fbx[:-1] + bytes([original_fbx[-1] ^ 1]))
        panel._interact.return_value = "scene"
        panel.import_shot_package(path, prepared)
        self.assertEqual("SHOT_IMPORT_CHANGED", panel.snapshot()["diagnostic"]["code"])
        self.assertNotIn("已清空", panel.snapshot()["diagnostic"]["summary"])
        self.assertFalse(cmds.undoInfo(q=True, redoQueueEmpty=True))
        self.assertEqual(original, _snapshot())
        fbx.write_bytes(original_fbx)

        changed_manifest = _manifest(with_scene=True)
        changed_manifest["frames"][1]["camera"]["focal_length_mm"] = 70.0
        _write(directory, changed_manifest)
        panel.import_shot_package(path, prepared)
        self.assertEqual("SHOT_IMPORT_CHANGED", panel.snapshot()["diagnostic"]["code"])
        self.assertEqual(original, _snapshot())
        self.assertFalse(cmds.undoInfo(q=True, redoQueueEmpty=True))
        _write(directory, _manifest(with_scene=True))
        panel.import_shot_package(path)
        self.assertTrue(cmds.undoInfo(q=True, undoQueueEmpty=True))
        self.assertTrue(cmds.undoInfo(q=True, redoQueueEmpty=True))
        self.assertEqual(identity, _uuid(user))
        self.assertEqual(8, cmds.getAttr(user + ".tx"))
        self.assertTrue(panel.snapshot()["camera_import"]["has_imported_scene"])
        owned = {_uuid(node) for node in cmds.listConnections(_LAYER + ".mtouSceneNodes")}
        prepared = panel.preview_shot_package(path)
        master = _shape(_MASTER)
        cmds.rename(master, "ArtistCameraShape")
        cmds.delete(_MASTER)
        panel.import_shot_package(path, prepared)
        self.assertEqual("SHOT_IMPORT_CHANGED", panel.snapshot()["diagnostic"]["code"])
        self.assertEqual(owned, {_uuid(node) for node in cmds.listConnections(_LAYER + ".mtouSceneNodes")})
        cmds.undo()
        cmds.undo()
        cmds.setAttr(user + ".tx", 10)
        cmds.setAttr(user + ".tx", 11)
        cmds.undo()
        panel._interact.return_value = "camera"
        panel.import_shot_package(directory)
        self.assertIn("布景未更新", panel.snapshot()["diagnostic"]["details"])
        self.assertEqual(owned, {_uuid(node) for node in cmds.listConnections(_LAYER + ".mtouSceneNodes")})
        cmds.undo()
        cmds.undo()
        self.assertEqual(8, cmds.getAttr(user + ".tx"))
        self.assertEqual(identity, _uuid(user))

    def test_shot_import_reports_only_history_actually_lost(self):
        directory = self._shot_directory()
        _fbx_fixture(directory / shot_package.SCENE_FBX)
        _new_scene()
        panel = controller.Controller()
        panel._interact = mock.Mock(return_value="scene")
        user = _user_scene()
        cmds.setAttr(user + ".ty", 5)
        cmds.undo()
        path = _write(directory, _manifest())
        prepared = panel.preview_shot_package(path)
        self.assertIn("重做", prepared[2])
        cmds.currentUnit(time="ntsc", updateAnimation=False)
        panel.import_shot_package(path, prepared)
        self.assertEqual("SHOT_IMPORT_CHANGED", panel.snapshot()["diagnostic"]["code"])
        self.assertNotIn("已清空", panel.snapshot()["diagnostic"]["summary"])
        cmds.undo()
        self.assertFalse(cmds.undoInfo(q=True, redoQueueEmpty=True))
        with mock.patch.object(camera_import, "_write_camera", side_effect=RuntimeError("key failure")):
            panel.import_shot_package(path)
        self.assertTrue(cmds.undoInfo(q=True, redoQueueEmpty=True))
        self.assertFalse(cmds.undoInfo(q=True, undoQueueEmpty=True))
        diagnosis = panel.snapshot()["diagnostic"]
        self.assertEqual("SHOT_IMPORT_APPLY_FAILED", diagnosis["code"])
        self.assertIn("重做记录已清空", diagnosis["summary"])
        self.assertNotIn("撤销", diagnosis["summary"])
        self.assertFalse(cmds.objExists(_GROUP))

        cmds.setAttr(user + ".ty", 6)
        cmds.undo()
        native = camera_import._import_fbx

        def fail_after_translation(file):
            native(file)
            raise RuntimeError("after native translation")

        with mock.patch.object(camera_import, "_import_fbx", side_effect=fail_after_translation):
            panel.import_shot_package(_write(directory, _manifest(with_scene=True)))
        self.assertTrue(cmds.undoInfo(q=True, redoQueueEmpty=True))
        self.assertTrue(cmds.undoInfo(q=True, undoQueueEmpty=True))
        self.assertIn("撤销和重做记录已清空", panel.snapshot()["diagnostic"]["summary"])
        self.assertFalse(cmds.objExists(_GROUP))
        self.assertFalse(cmds.objExists(_LAYER))

    def test_shot_import_preserves_real_fbx_geometry_and_limits_layer_operations_to_owned_nodes(
        self,
    ):
        _new_scene()
        directory = self._shot_directory()
        fbx_path = directory / shot_package.SCENE_FBX
        package = _write(directory, _manifest(with_scene=True))
        _fbx_fixture(fbx_path)
        from maya import mel

        mel.eval("FBXResetImport;")
        cmds.file(str(fbx_path), i=True, type="FBX")
        manual = sorted(
            _matrix(node) for node in cmds.ls(dag=True, allPaths=True, long=True, type="mesh")
        )
        self.assertEqual(2, len(manual))
        _new_scene()
        user = _user_scene()
        old_root = cmds.polyCube(name="AssetRoot", ch=False)[0]
        old_uuid = _uuid(old_root)
        cmds.setAttr(old_root + ".tx", 821)
        cmds.select(f"{user}.vtx[1]")
        found = camera_import.import_shot_package(package)
        self.assertEqual(manual, _owned_geometry_matrices())
        self.assertTrue(found.state["has_imported_scene"])
        self.assertFalse(found.scene_replaced)
        self.assertEqual([f"|{user}.vtx[1]"], cmds.ls(selection=True, long=True))
        layer_id, camera_id = _uuid(_LAYER), _uuid(_MASTER)
        self.assertEqual(old_uuid, _uuid(old_root))
        self.assertEqual(821, cmds.getAttr(old_root + ".tx"))
        group = cmds.listConnections(_LAYER + ".mtouSceneNodes", type="shadingEngine")[0]
        # Maya's GUI FBX translator can keep this link to the original
        # default surface. It must permit layer operations and keep the shader.
        original_shader = _uuid("standardSurface1")
        material_info = cmds.listConnections(_LAYER + ".mtouSceneNodes", type="materialInfo")[0]
        cmds.connectAttr("standardSurface1.outColor", group + ".surfaceShader", force=True)
        cmds.connectAttr("standardSurface1.message", material_info + ".material", force=True)
        self.assertTrue(camera_import.set_imported_scene_visible(False))
        self.assertFalse(cmds.getAttr(_LAYER + ".visibility"))
        self.assertFalse(camera_import.read_imported_camera_state()["scene_visible"])
        owners = {_uuid(node) for node in cmds.listConnections(_LAYER + ".mtouSceneNodes")}
        replaced = camera_import.import_shot_package(package)
        self.assertTrue(replaced.scene_replaced)
        self.assertEqual(manual, _owned_geometry_matrices())
        self.assertEqual(layer_id, _uuid(_LAYER))
        self.assertFalse(replaced.state["scene_visible"])
        self.assertTrue(
            owners.isdisjoint(
                {_uuid(node) for node in cmds.listConnections(_LAYER + ".mtouSceneNodes")}
            )
        )
        packet_only = camera_import.import_shot_package(_write(directory, _manifest()))
        self.assertTrue(packet_only.state["has_imported_scene"])
        self.assertEqual(manual, _owned_geometry_matrices())
        self.assertGreater(camera_import.remove_imported_scene(), 0)
        self.assertFalse(cmds.objExists(_LAYER))
        self.assertFalse(_owned_geometry_matrices())
        self.assertEqual(camera_id, _uuid(_MASTER))
        self.assertEqual(old_uuid, _uuid(old_root))
        self.assertEqual(original_shader, _uuid("standardSurface1"))
        self.assertTrue(cmds.objExists(user))

    def test_shot_import_protects_external_nodes_and_preflight_leaves_scene_untouched(self):
        _new_scene()
        directory = self._shot_directory()
        manifest = _manifest()
        path = _write(directory, manifest)
        _user_scene()
        cmds.createNode("transform", name="MtoU_Cameras")
        self.assertFalse(camera_import.read_imported_camera_state()["sequence_name"])
        self._unchanged_on_refusal(
            lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_SCENE_CONFLICT"
        )
        cmds.delete(_GROUP)
        cmds.currentUnit(linear="m")
        self._unchanged_on_refusal(
            lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_UNSUPPORTED_SCENE_UNIT"
        )
        cmds.currentUnit(linear="cm")
        cmds.setAttr("defaultResolution.width", lock=True)
        self._unchanged_on_refusal(
            lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_SCENE_MODIFIED"
        )
        cmds.setAttr("defaultResolution.width", lock=False)
        manifest["source"]["display_rate"]["numerator"] = 13
        self._unchanged_on_refusal(
            lambda: camera_import.import_shot_package(_write(directory, manifest)),
            "SHOT_IMPORT_UNSUPPORTED_FPS",
        )

    def test_shot_import_rolls_back_when_fbx_occupies_the_camera_group_path(self):
        directory = self._shot_directory()
        _fbx_fixture(directory / shot_package.SCENE_FBX, root_name=_GROUP[1:])
        path = _write(directory, _manifest(with_scene=True))
        _user_scene()
        cmds.file(modified=False)
        native_import = camera_import._import_fbx

        def import_with_conflict(fbx_path):
            native_import(fbx_path)
            self.assertEqual("transform", cmds.nodeType(_GROUP))
            self.assertFalse(cmds.objExists(_GROUP + ".mtouShotPackageOwned"))
            self.assertNotEqual(tuple(om.MMatrix()), _matrix(_GROUP))

        with mock.patch.object(camera_import, "_import_fbx", side_effect=import_with_conflict):
            detail = self._unchanged_on_refusal(
                lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_SCENE_CONFLICT"
            )
        self.assertIn(_GROUP, detail)
        self.assertFalse(cmds.objExists(_GROUP))
        self.assertFalse(cmds.objExists(_LAYER))

    def test_shot_import_rejects_the_actual_group_name_returned_by_maya_if_it_differs(self):
        _new_scene()
        directory = self._shot_directory()
        path = _write(directory, _manifest())
        native_create = cmds.createNode

        def occupy_group_name(node_type, **kwargs):
            if kwargs.get("name") == ":" + _GROUP[1:]:
                native_create("transform", name=_GROUP[1:], skipSelect=True)
                created = native_create(node_type, **kwargs)
                self.assertEqual("MtoU_Cameras1", created)
                return created
            return native_create(node_type, **kwargs)

        with mock.patch.object(cmds, "createNode", side_effect=occupy_group_name):
            detail = self._unchanged_on_refusal(
                lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_SCENE_CONFLICT"
            )
        self.assertIn("|MtoU_Cameras1", detail)

    def test_shot_reimport_refuses_external_edits_to_locked_static_camera_transforms(self):
        _new_scene()
        directory = self._shot_directory()
        path = _write(directory, _manifest())
        _user_scene()
        camera_import.import_shot_package(path)
        offset = list(om.MMatrix())
        offset[12] = 100.0
        shot = f"{_GROUP}|Shot_01"
        for plug, edited, default, options, relock in (
            (shot + ".rotateOrder", (2,), (0,), {}, True),
            (shot + ".offsetParentMatrix", offset, list(om.MMatrix()), {"type": "matrix"}, True),
            (_MASTER + ".scaleX", (), (), {}, False),
            (_GROUP + ".rotatePivotY", (), (), {}, False),
        ):
            with self.subTest(plug=plug):
                try:
                    cmds.setAttr(plug, lock=False)
                    if edited:
                        cmds.setAttr(plug, *edited, **options)
                    if relock:
                        cmds.setAttr(plug, lock=True)
                    before = (cmds.getAttr(plug), cmds.getAttr(plug, lock=True))
                    detail = self._unchanged_on_refusal(
                        lambda: camera_import.import_shot_package(path),
                        "SHOT_IMPORT_SCENE_MODIFIED",
                    )
                    self.assertIn(plug, detail)
                    self.assertEqual(before, (cmds.getAttr(plug), cmds.getAttr(plug, lock=True)))
                finally:
                    cmds.setAttr(plug, lock=False)
                    if default:
                        cmds.setAttr(plug, *default, **options)
                    cmds.setAttr(plug, lock=True)

    def test_shot_reimport_refuses_a_moved_camera_and_keeps_its_external_connection(self):
        _new_scene()
        directory = self._shot_directory()
        path = _write(directory, _manifest())
        _user_scene()
        camera_import.import_shot_package(path)
        shot = f"{_GROUP}|Shot_01"
        shape, identity = _shape(shot), _uuid(shot)
        holder = cmds.createNode("network", name="AnimatorShotUse")
        cmds.addAttr(holder, longName="camera", attributeType="message")
        cmds.connectAttr(shape + ".message", holder + ".camera")
        shape_id = _uuid(shape)
        parent = cmds.createNode("transform", name="AnimatorCameras")
        cmds.parent(shot, parent, relative=True)
        moved = f"|{parent}|Shot_01"
        detail = self._unchanged_on_refusal(
            lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_SCENE_MODIFIED"
        )
        self.assertIn(moved, detail)
        self.assertEqual(identity, _uuid(moved))
        self.assertEqual(shape_id, _uuid(_curve(holder + ".camera")))
        self.assertFalse(cmds.objExists(shot))

    def test_renamed_imported_display_layer_controls_replacement_visibility_and_removal(self):
        directory = self._shot_directory()
        _fbx_fixture(directory / shot_package.SCENE_FBX)
        path = _write(directory, _manifest(with_scene=True))
        camera_import.import_shot_package(path)
        renamed = cmds.rename(_LAYER, "AnimatorSceneLayer")
        identity = _uuid(renamed)
        geometry = _owned_geometry_matrices()
        members = {_uuid(node) for node in cmds.listConnections(renamed + ".mtouSceneNodes")}
        self.assertTrue(camera_import.read_imported_camera_state()["has_imported_scene"])
        self.assertTrue(camera_import.set_imported_scene_visible(False))
        self.assertFalse(cmds.getAttr(renamed + ".visibility"))
        self.assertFalse(camera_import.read_imported_camera_state()["scene_visible"])
        replaced = camera_import.import_shot_package(path)
        self.assertTrue(replaced.scene_replaced)
        self.assertFalse(replaced.state["scene_visible"])
        self.assertEqual(geometry, _owned_geometry_matrices())
        self.assertEqual(identity, _uuid(renamed))
        self.assertFalse(cmds.objExists(_LAYER))
        self.assertTrue(
            members.isdisjoint(
                _uuid(node) for node in cmds.listConnections(renamed + ".mtouSceneNodes")
            )
        )
        self.assertTrue(camera_import.set_imported_scene_visible(True))
        self.assertTrue(cmds.getAttr(renamed + ".visibility"))
        self.assertGreater(camera_import.remove_imported_scene(), 0)
        self.assertFalse(cmds.objExists(renamed))
        self.assertFalse(_owned_geometry_matrices())
        self.assertTrue(cmds.objExists(_MASTER))

    def test_renamed_local_shot_layer_is_managed_alongside_a_referenced_package(self):
        directory = self._shot_directory()
        _fbx_fixture(directory / shot_package.SCENE_FBX)
        manifest = _manifest(with_scene=True)
        path = _write(directory, manifest)
        first = camera_import.import_shot_package(path)
        reference_path = directory / "referenced_shot.ma"
        cmds.file(rename=str(reference_path))
        cmds.file(save=True, type="mayaAscii")
        _new_scene()

        camera_import.import_shot_package(path)
        local_layer = cmds.rename(_LAYER, "AnimatorSceneLayer")
        local_layer_id = _uuid(local_layer)
        local_members = local_layer + ".mtouSceneNodes"
        local_nodes = {_uuid(node) for node in cmds.listConnections(local_members)}
        local_master_id = _uuid(_MASTER)

        cmds.file(str(reference_path), reference=True, namespace="OtherTake")
        reference_layer = "OtherTake:" + _LAYER
        reference_root = "|OtherTake:AssetRoot"
        reference_master = "|OtherTake:MtoU_Cameras|OtherTake:MtoU_MasterCamera"
        reference_shape = _shape(reference_master)
        reference_plugs = ("camera", "model")
        user = cmds.createNode("network", name="AnimatorReferenceUse")
        for attr, source in zip(reference_plugs, (reference_shape, reference_root)):
            cmds.addAttr(user, longName=attr, attributeType="message")
            cmds.connectAttr(source + ".message", f"{user}.{attr}")
        self.assertTrue(cmds.referenceQuery(reference_layer, isNodeReferenced=True))
        self.assertTrue(cmds.referenceQuery(reference_master, isNodeReferenced=True))

        def reference_snapshot():
            return (
                _uuid(reference_layer),
                cmds.getAttr(reference_layer + ".visibility"),
                sorted(cmds.editDisplayLayerMembers(reference_layer, q=True, fullNames=True)),
                {_uuid(node) for node in cmds.listConnections(reference_layer + ".mtouSceneNodes")},
                _matrix(reference_root),
                tuple(_uuid(node) for node in (reference_master, reference_shape)),
                _frames(reference_shape + ".focalLength"),
                _values(reference_shape + ".focalLength"),
                tuple(
                    cmds.connectionInfo(f"{user}.{attr}", sourceFromDestination=True)
                    for attr in reference_plugs
                ),
                cmds.referenceQuery(reference_layer, editStrings=True),
            )

        before_reference = reference_snapshot()
        state = camera_import.read_imported_camera_state()
        self.assertTrue(state["has_imported_scene"])
        self.assertEqual(first.state["camera_count"], state["camera_count"])
        self.assertTrue(camera_import.set_imported_scene_visible(False))
        self.assertFalse(cmds.getAttr(local_layer + ".visibility"))
        self.assertFalse(camera_import.read_imported_camera_state()["scene_visible"])
        self.assertEqual(before_reference, reference_snapshot())

        for frame in manifest["frames"]:
            frame["camera"]["focal_length_mm"] = 70.0
        replaced = camera_import.import_shot_package(_write(directory, manifest))
        self.assertTrue(replaced.scene_replaced)
        self.assertFalse(replaced.state["scene_visible"])
        self.assertEqual(local_layer_id, _uuid(local_layer))
        self.assertEqual(local_master_id, _uuid(_MASTER))
        self.assertEqual(
            [70.0] * len(manifest["frames"]), _values(_shape(_MASTER) + ".focalLength")
        )
        self.assertTrue(
            local_nodes.isdisjoint(_uuid(node) for node in cmds.listConnections(local_members))
        )
        self.assertEqual(before_reference, reference_snapshot())

        self.assertTrue(camera_import.set_imported_scene_visible(True))
        self.assertTrue(cmds.getAttr(local_layer + ".visibility"))
        self.assertGreater(camera_import.remove_imported_scene(), 0)
        self.assertFalse(cmds.objExists(local_layer))
        self.assertEqual(local_master_id, _uuid(_MASTER))
        self.assertFalse(camera_import.read_imported_camera_state()["has_imported_scene"])
        self.assertFalse(camera_import.set_imported_scene_visible(False))
        self.assertEqual(0, camera_import.remove_imported_scene())
        self.assertEqual(before_reference, reference_snapshot())

        # Open the reference in an otherwise empty scene before importing a local copy.
        _new_scene()
        cmds.currentUnit(time=replaced.time_unit, updateAnimation=False)
        cmds.file(str(reference_path), reference=True, namespace="OtherTake")
        state = camera_import.read_imported_camera_state()
        self.assertFalse(state["has_imported_scene"])
        self.assertEqual(0, state["camera_count"])
        self.assertFalse(camera_import.set_imported_scene_visible(False))
        self.assertEqual(0, camera_import.remove_imported_scene())
        local = camera_import.import_shot_package(path)
        self.assertFalse(local.scene_replaced)
        self.assertTrue(local.state["has_imported_scene"])
        self.assertTrue(cmds.objExists(_LAYER))
        self.assertTrue(cmds.getAttr(reference_layer + ".visibility"))

    def test_multiple_local_shot_layers_still_block_scene_operations(self):
        directory = self._shot_directory()
        _fbx_fixture(directory / shot_package.SCENE_FBX)
        path = _write(directory, _manifest(with_scene=True))
        camera_import.import_shot_package(path)
        duplicate = cmds.createDisplayLayer(name="AnotherShotLayer", empty=True)
        cmds.addAttr(duplicate, longName="mtouSceneOwned", attributeType="bool", defaultValue=True)
        cmds.addAttr(duplicate, longName="mtouSceneNodes", attributeType="message", multi=True)
        self.assertFalse(camera_import.read_imported_camera_state()["has_imported_scene"])
        for action in (
            camera_import.remove_imported_scene,
            lambda: camera_import.import_shot_package(path),
            lambda: camera_import.set_imported_scene_visible(False),
        ):
            detail = self._unchanged_on_refusal(action, "SHOT_IMPORT_SCENE_MODIFIED")
            self.assertIn("multiple imported scene layers", detail)
            self.assertIn(duplicate, detail)

    def test_shot_import_scene_operations_refuse_a_user_child_connection_or_layer_member(self):
        _new_scene()
        directory = self._shot_directory()
        _fbx_fixture(directory / shot_package.SCENE_FBX)
        path = _write(directory, _manifest(with_scene=True))
        camera_import.import_shot_package(path)
        root = "|AssetRoot"
        user = cmds.createNode("transform", name="AnimatorAttachment")
        attachment = cmds.parent(user, root, relative=True)[0]
        for action in (
            camera_import.remove_imported_scene,
            lambda: camera_import.import_shot_package(path),
            lambda: camera_import.set_imported_scene_visible(False),
        ):
            self._unchanged_on_refusal(action, "SHOT_IMPORT_SCENE_MODIFIED")
        cmds.parent(attachment, world=True)
        holder = cmds.createNode("network", name="AnimatorReference")
        cmds.addAttr(holder, longName="scene", attributeType="message")
        cmds.connectAttr(root + ".message", holder + ".scene")
        self._unchanged_on_refusal(
            camera_import.remove_imported_scene, "SHOT_IMPORT_SCENE_MODIFIED"
        )
        cmds.disconnectAttr(root + ".message", holder + ".scene")
        cmds.editDisplayLayerMembers(_LAYER, user, noRecurse=True)
        self._unchanged_on_refusal(
            camera_import.remove_imported_scene, "SHOT_IMPORT_SCENE_MODIFIED"
        )
        cmds.editDisplayLayerMembers("defaultLayer", user, noRecurse=True)
        cmds.lockNode(root, lock=True)
        self._unchanged_on_refusal(
            camera_import.remove_imported_scene, "SHOT_IMPORT_SCENE_MODIFIED"
        )
        cmds.lockNode(root, lock=False)

        cmds.namespace(add="Artist")
        external_shader = cmds.shadingNode(
            "standardSurface", asShader=True, name="Artist:standardSurface1"
        )
        group = cmds.listConnections(_LAYER + ".mtouSceneNodes", type="shadingEngine")[0]
        material_info = cmds.listConnections(_LAYER + ".mtouSceneNodes", type="materialInfo")[0]
        for source, target in (
            ("outColor", group + ".surfaceShader"),
            ("message", material_info + ".material"),
        ):
            original = cmds.connectionInfo(target, sourceFromDestination=True)
            external_plug = external_shader + "." + source
            cmds.connectAttr(external_plug, target, force=True)
            self._unchanged_on_refusal(
                camera_import.remove_imported_scene, "SHOT_IMPORT_SCENE_MODIFIED"
            )
            if original:
                cmds.connectAttr(original, target, force=True)
            else:
                cmds.disconnectAttr(external_plug, target)
        self.assertGreater(camera_import.remove_imported_scene(), 0)
        self.assertTrue(cmds.objExists(external_shader))
        self.assertTrue(cmds.objExists(user))
        self.assertTrue(cmds.objExists(holder))

    def test_shot_import_recovers_camera_scene_and_user_state_from_native_failures(self):
        _new_scene()
        directory = self._shot_directory()
        fbx_path = directory / shot_package.SCENE_FBX
        path = _write(directory, _manifest(with_scene=True))
        _fbx_fixture(fbx_path)
        original_file = fbx_path.read_bytes()
        _user_scene()
        camera_import.import_shot_package(path)
        camera_import.set_imported_scene_visible(False)
        master = _shape(_MASTER)
        holder = cmds.createNode("network", name="AnimatorCameraView")
        cmds.addAttr(holder, longName="camera", attributeType="message")
        cmds.connectAttr(master + ".message", holder + ".camera")
        cmds.currentUnit(time="ntsc", updateAnimation=False)
        cmds.currentTime(12.25)
        cmds.file(modified=False)

        with self.subTest("native translator silently returns no geometry"):
            fbx_path.write_bytes(original_file[: len(original_file) // 2])
            self._unchanged_on_refusal(
                lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_FBX_FAILED"
            )
        fbx_path.write_bytes(original_file)

        def fail_after_translation(*args):
            native_import(*args)
            raise RuntimeError("injected after actual Maya FBX translation")

        native_import = camera_import._import_fbx
        with mock.patch.object(camera_import, "_import_fbx", side_effect=fail_after_translation):
            self._unchanged_on_refusal(
                lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_FBX_FAILED"
            )

        def fail_after_attachment(*args):
            native_attach(*args)
            cmds.setAttr(master + ".focalLength", 110)

        native_attach = camera_import._attach_scene
        with mock.patch.object(camera_import, "_attach_scene", side_effect=fail_after_attachment):
            self._unchanged_on_refusal(
                lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_APPLY_FAILED"
            )
        self.assertEqual(_uuid(master), _uuid(_curve(holder + ".camera")))
        self.assertTrue(cmds.undoInfo(q=True, redoQueueEmpty=True))

        def unreadable_fbx(file, *args, **kwargs):
            if file == fbx_path:
                raise PermissionError("test: no access to scene.fbx")
            return original_open(file, *args, **kwargs)

        original_open = Path.open
        with mock.patch.object(Path, "open", unreadable_fbx):
            self._unchanged_on_refusal(
                lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_FBX_FAILED"
            )

    def test_shot_import_camera_only_failure_recovers_with_undo_recording_disabled(self):
        _new_scene()
        directory = self._shot_directory()
        path = _write(directory, _manifest())
        _user_scene()
        camera_import.import_shot_package(path)
        cmds.currentUnit(time="ntsc", updateAnimation=False)
        cmds.currentTime(13.125)
        cmds.undoInfo(stateWithoutFlush=False)
        self.addCleanup(lambda: cmds.undoInfo(stateWithoutFlush=True))
        cmds.file(modified=False)
        native_measure = camera_import._measure

        def fail_after_measure(*args):
            native_measure(*args)
            cmds.setAttr(_shape(_MASTER) + ".focalLength", 99)

        with mock.patch.object(camera_import, "_measure", side_effect=fail_after_measure):
            self._unchanged_on_refusal(
                lambda: camera_import.import_shot_package(path), "SHOT_IMPORT_APPLY_FAILED"
            )
        self.assertFalse(cmds.undoInfo(q=True, state=True))
        self.assertTrue(cmds.undoInfo(q=True, redoQueueEmpty=True))

    def _connected_camera_case(self):
        _new_scene()
        root = cmds.joint(name="root")
        self._skinned_outfit(root, "body")
        character = scene.CharacterScene.capture(root)
        self.addCleanup(character.close)
        session, worker = self._ready_pose_session(character)
        panel = controller.Controller()
        panel._session = session
        panel._scene = character
        original = _manifest()
        source = original["source"]
        selection = {"type": "sequence_scene", "session_id": 71, "selection_revision": 1,
                     "level": "Map", "sublevels": [], "sequence_name": source["sequence_name"],
                     "sequence_path": source["sequence_path"], "target": "Character", "shots_digest": "",
                     "digest_width": 0, "digest_height": 0}
        panel._receive_sequence(session, selection)
        response = {"type": "camera_package", "session_id": 71, "selection_revision": 1,
                    "request_id": 1, "sequence_path": source["sequence_path"],
                    "manifest": json.dumps(original), "code": "", "message": ""}
        return panel, session, selection, response

    def test_connected_update_rolls_back_partial_keys_and_keeps_imports_after_retry(self):
        directory = self._shot_directory()
        _fbx_fixture(directory / shot_package.SCENE_FBX)
        panel, session, selection, response = self._connected_camera_case()
        user = _user_scene()
        with mock.patch.object(panel, "_request", return_value="scene"):
            panel.import_shot_package(_write(directory, _manifest(with_scene=True)))
        self.assertTrue(panel.snapshot()["camera_import"]["has_imported_scene"])
        panel.toggle_imported_scene()
        self.assertFalse(cmds.getAttr(_LAYER + ".visibility"))

        def protected():
            return (
                camera_import.imported_camera_identity(),
                _uuid(_LAYER), cmds.getAttr(_LAYER + ".visibility"),
                {_uuid(node) for node in cmds.listConnections(_LAYER + ".mtouSceneNodes")},
                _owned_geometry_matrices(), _uuid(user), _frames(user + ".tx"), _values(user + ".tx"),
            )

        original = protected()
        edited = json.loads(response["manifest"])
        edited["frames"][1]["camera"]["focal_length_mm"] = 70.0
        body = _write(directory, edited).read_text(encoding="utf-8")
        panel._receive_sequence(session, dict(selection, shots_digest=edited["source"]["shots_digest"],
                                              digest_width=1920, digest_height=1080))
        focal = _shape(_MASTER) + ".focalLength"
        before = _values(focal)
        written = []
        write = camera_import._write_camera

        def fail_after_master(*args):
            write(*args)
            written.append(cmds.getAttr(focal, time=0))
            raise RuntimeError("injected after writing master keys")

        panel.update_camera()
        with mock.patch.object(camera_import, "_write_camera", side_effect=fail_after_master):
            panel._receive_sequence(session, dict(response, manifest=body))
        self.assertEqual([70.0], written)
        self.assertEqual("SHOT_IMPORT_APPLY_FAILED", panel.snapshot()["diagnostic"]["code"])
        self.assertEqual(before, _values(focal))
        self.assertEqual(original, protected())
        self.assertTrue(panel.snapshot()["sequence"]["camera_update_available"])

        panel.update_camera()
        panel._receive_sequence(session, dict(response, request_id=2, manifest=body))
        self.assertFalse(panel.snapshot()["sequence"]["camera_update_available"])
        self.assertEqual(70.0, cmds.getAttr(focal, time=0))
        self.assertEqual(original, protected())
        updated = _values(focal)
        for revision, action, enabled in (
            (1, panel.start_sequence, True), (2, panel.stop_sequence, False)
        ):
            action()
            self.assertTrue(panel.snapshot()["sequence"]["pending"])
            panel._receive_sequence(session, {
                "type": "sequence_state", "session_id": 71, "mode_revision": revision,
                "enabled": enabled, "code": "", "message": "",
            })
            self.assertEqual(enabled, panel.snapshot()["sequence"]["enabled"])
            self.assertEqual(updated, _values(focal))
            self.assertEqual(original, protected())
        panel.close()
        self.assertEqual(updated, _values(focal))
        self.assertEqual(original, protected())

    def test_connected_update_first_preview_rechecks_unreferenced_sequence(self):
        panel, session, selection, response = self._connected_camera_case()
        user = _user_scene()
        cmds.setAttr("defaultResolution.width", 640)
        cmds.setAttr(user + ".tz", 17)
        cmds.undo()
        before = _snapshot()
        history = (cmds.undoInfo(q=True, undoName=True), cmds.undoInfo(q=True, redoName=True))
        panel.update_camera()
        panel._receive_sequence(session, response)
        self.assertIn("24 → 23.976", panel.snapshot()["sequence"]["camera_preview"])
        changed = json.loads(response["manifest"])
        changed["frames"][1]["camera"]["focal_length_mm"] = 70.0
        body = _write(self._shot_directory(), changed).read_text(encoding="utf-8")
        self.assertFalse(selection["shots_digest"])
        panel._receive_sequence(session, selection)
        panel.apply_camera_update()
        panel.apply_camera_update()
        panel._receive_sequence(session, response)
        panel._receive_sequence(session, dict(response, request_id=2, manifest=body))
        self.assertFalse(cmds.objExists(_MASTER))
        self.assertEqual(before, _snapshot())
        self.assertEqual(history, (cmds.undoInfo(q=True, undoName=True), cmds.undoInfo(q=True, redoName=True)))
        self.assertEqual("CAMERA_UPDATE_EXPIRED", panel.snapshot()["diagnostic"]["code"])
        self.assertTrue(panel.actions()["update_camera"][0])
        panel.update_camera()
        panel._receive_sequence(session, dict(response, request_id=3, manifest=body))
        self.assertIn("24 → 23.976", panel.snapshot()["sequence"]["camera_preview"])
        panel.apply_camera_update()
        panel._receive_sequence(session, dict(response, request_id=2, manifest=body))
        self.assertEqual(before, _snapshot())
        panel._receive_sequence(session, dict(response, request_id=4, manifest=body))
        self.assertEqual(70, cmds.getAttr(_shape(_MASTER) + ".focalLength", time=0))

    def test_connected_update_preview_cancels_and_rechecks_before_edit(self):
        panel, session, selection, response = self._connected_camera_case()
        user = _user_scene()
        cmds.setAttr("defaultResolution.width", 640)
        cmds.setAttr("defaultResolution.height", 480)
        cmds.setAttr(user + ".tz", 17)
        cmds.undo()
        history = (cmds.undoInfo(q=True, undoName=True), cmds.undoInfo(q=True, redoName=True))
        before = _snapshot()

        def receive(number):
            panel.update_camera()
            panel._receive_sequence(session, dict(response, request_id=number))
            return panel.snapshot()["sequence"]["camera_preview"]

        message = receive(1)
        for field in ("24 → 23.976", "640 × 480 → 1920 × 1080", "重做"):
            self.assertIn(field, message)
        self.assertEqual(before, _snapshot())
        panel.cancel_camera_update()
        panel.apply_camera_update()
        self.assertTrue(panel.actions()["update_camera"][0])
        self.assertEqual(before, _snapshot())
        self.assertEqual(history, (cmds.undoInfo(q=True, undoName=True), cmds.undoInfo(q=True, redoName=True)))
        self.assertEqual(message, receive(2))
        cmds.setAttr("defaultResolution.width", 800)
        changed = _snapshot()
        panel.apply_camera_update()
        self.assertEqual("CAMERA_UPDATE_EXPIRED", panel.snapshot()["diagnostic"]["code"])
        self.assertEqual(changed, _snapshot())
        self.assertIn("800 × 480", receive(3))
        panel.apply_camera_update()
        panel._receive_sequence(session, dict(response, request_id=4))
        self.assertEqual("23.976fps", cmds.currentUnit(q=True, time=True))
        self.assertTrue(cmds.objExists(_MASTER))
        self.assertFalse(receive(5))
        self.assertFalse(panel.snapshot()["sequence"]["camera_pending"])
        self.assertEqual("success", panel.snapshot()["diagnostic"]["outcome"])

    def test_connected_update_keeps_user_settings_changed_while_waiting(self):
        panel, session, selection, response = self._connected_camera_case()
        panel.update_camera()
        panel._receive_sequence(session, response)
        self.assertIn("24 → 23.976", panel.snapshot()["sequence"]["camera_preview"])
        panel.apply_camera_update()
        panel._receive_sequence(session, dict(response, request_id=2))
        previous = camera_import.imported_camera_identity()
        self.assertIn(_uuid(_MASTER), previous)
        edited = json.loads(response["manifest"])
        edited["frames"][1]["camera"]["focal_length_mm"] = 70.0
        body = _write(self._shot_directory(), edited).read_text(encoding="utf-8")
        panel._receive_sequence(session, dict(selection, shots_digest=edited["source"]["shots_digest"],
                                              digest_width=1920, digest_height=1080))

        def increase(attr, amount):
            plug = "defaultResolution." + attr
            cmds.setAttr(plug, cmds.getAttr(plug) + amount)

        changes = (
            ("fps", lambda: cmds.currentUnit(time="ntsc", updateAnimation=False)),
            ("width", lambda: increase("width", 8)),
            ("height", lambda: increase("height", 8)),
            ("pixelAspect", lambda: increase("pixelAspect", 0.125)),
            ("lock", lambda: cmds.setAttr("defaultResolution.width", lock=True)),
        )
        for index, (field, edit) in enumerate(changes, 3):
            with self.subTest(field=field):
                panel.update_camera()
                self.assertTrue(panel.snapshot()["sequence"]["camera_pending"])
                edit()
                before = _snapshot()
                undo = cmds.undoInfo(query=True, undoName=True)
                panel._receive_sequence(session, dict(response, request_id=index, manifest=body))
                self.assertEqual("CAMERA_UPDATE_EXPIRED", panel.snapshot()["diagnostic"]["code"])
                self.assertEqual(before, _snapshot())
                self.assertEqual(undo, cmds.undoInfo(query=True, undoName=True))
                self.assertTrue(panel.snapshot()["sequence"]["camera_update_available"])
                self.assertFalse(panel.snapshot()["sequence"]["camera_pending"])
        self.assertTrue(cmds.getAttr("defaultResolution.width", lock=True))
        cmds.setAttr("defaultResolution.width", lock=False)
        self.assertTrue(panel.actions()["update_camera"][0])
        panel.update_camera()
        panel._receive_sequence(session, dict(response, request_id=len(changes) + 3, manifest=body))
        self.assertIn("像素宽高比", panel.snapshot()["sequence"]["camera_preview"])
        panel.apply_camera_update()
        panel._receive_sequence(session, dict(response, request_id=len(changes) + 4, manifest=body))
        self.assertEqual(previous, camera_import.imported_camera_identity())
        self.assertEqual(70, cmds.getAttr(_shape(_MASTER) + ".focalLength", time=0))
        self.assertEqual("23.976fps", cmds.currentUnit(query=True, time=True))
        self.assertEqual(1920, cmds.getAttr("defaultResolution.width"))
        self.assertEqual(1080, cmds.getAttr("defaultResolution.height"))
        self.assertAlmostEqual(1.0, cmds.getAttr("defaultResolution.pixelAspect"))
        self.assertFalse(panel.snapshot()["sequence"]["camera_update_available"])

    def test_connected_update_creates_then_reuses_shots_and_reports_undo_redo(self):
        panel, session, selection, response = self._connected_camera_case()
        original = json.loads(response["manifest"])
        source = original["source"]
        self.assertTrue(panel.actions()["update_camera"][0])
        panel.update_camera()
        self.assertTrue(panel.snapshot()["sequence"]["camera_pending"])
        panel._receive_sequence(session, response)
        self.assertIn("24 → 23.976", panel.snapshot()["sequence"]["camera_preview"])
        panel.apply_camera_update()
        panel._receive_sequence(session, dict(response, request_id=2))
        self.assertEqual(3, panel.snapshot()["camera_import"]["camera_count"])
        before = camera_import.imported_camera_identity()
        self.assertIn(_uuid(_MASTER), before)
        previous = _values(_shape(_MASTER) + ".focalLength")
        revised = deepcopy(original)
        revised["frames"][1]["camera"]["focal_length_mm"] = 70.0
        body = _write(self._shot_directory(), revised).read_text(encoding="utf-8")
        changed = revised["source"]["shots_digest"]
        panel._receive_sequence(session, dict(selection, shots_digest=changed, digest_width=1920,
                                              digest_height=1080))
        self.assertTrue(panel.snapshot()["sequence"]["camera_update_available"])
        panel.update_camera()
        panel._receive_sequence(session, dict(response, request_id=3, manifest=body))
        self.assertEqual(70, cmds.getAttr(_shape(_MASTER) + ".focalLength", time=0))
        self.assertEqual(before, camera_import.imported_camera_identity())
        self.assertFalse(panel.snapshot()["sequence"]["camera_update_available"])
        cmds.undo()
        panel._on_undo_redo()
        self.assertEqual(previous, _values(_shape(_MASTER) + ".focalLength"))
        self.assertTrue(panel.snapshot()["sequence"]["camera_update_available"])
        cmds.redo()
        panel._on_undo_redo()
        self.assertEqual(before, camera_import.imported_camera_identity())
        self.assertFalse(panel.snapshot()["sequence"]["camera_update_available"])
        panel.update_camera()
        cmds.undo()
        panel._receive_sequence(session, dict(response, request_id=4, manifest=body))
        self.assertEqual("CAMERA_UPDATE_EXPIRED", panel.snapshot()["diagnostic"]["code"])
        self.assertTrue(panel.actions()["update_camera"][0])
        self.assertEqual(previous, _values(_shape(_MASTER) + ".focalLength"))
        self.assertEqual(before, camera_import.imported_camera_identity())
        self.assertEqual(source["shots_digest"], panel.snapshot()["camera_import"]["shots_digest"])
