# ruff: noqa: E402
import contextlib
import importlib.util
import os
import pathlib
import socket
import struct
import tempfile
import threading
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from unittest import mock

try:
    import maya.standalone
    MAYA_AVAILABLE = True
except ImportError:
    MAYA_AVAILABLE = False

import sys

SCRIPTS = pathlib.Path(os.environ.get(
    "MTOU_MAYA_SCRIPTS", pathlib.Path(__file__).resolve().parents[1] / "scripts")).resolve()
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from maya_shot_import_host_tests import ShotImportHostTests
from character_space_fixture import level_world
from pose_fixture import outgoing_type, recv_outgoing, sample as pose_sample, values, world_matrix
from mtou_livelink import pose_wire
from mtou_livelink import (  # noqa: E402
    cache as mtou_cache,
)
from mtou_livelink import (
    config as mtou_config,
)
from mtou_livelink import (
    controller as mtou_controller,
)
from mtou_livelink import (
    diagnostics as mtou_diagnostics,
)
from mtou_livelink import (
    mayaapi as mtou_mayaapi,
)
from mtou_livelink import (
    protocol as mtou_protocol,
)
from mtou_livelink import (
    scene as mtou_scene,
)
from mtou_livelink import (
    session as mtou_session,
)
from mtou_livelink import timecontrol  # noqa: E402
from mtou_livelink import (
    timeline as mtou_timeline,
)

_PACKAGE_MODULES = (mtou_cache, mtou_config, mtou_controller, mtou_mayaapi,
                    mtou_scene, mtou_session, mtou_timeline)


class _GlobalPatcher(object):
    # Patch one late-bound global on every package module that binds it.

    def __init__(self, name, value, kwargs):
        self._name = name
        self._value = value
        self._kwargs = kwargs
        self._stack = None
        self._mock = None

    def _make_mock(self):
        if self._value is not mock.DEFAULT:
            return self._value
        new_callable = self._kwargs.pop("new_callable", None)
        if new_callable is not None:
            return new_callable()
        return mock.MagicMock(**self._kwargs)

    def start(self):
        self._mock = self._make_mock()
        self._stack = contextlib.ExitStack()
        for module in _PACKAGE_MODULES:
            if hasattr(module, self._name):
                self._stack.enter_context(
                    mock.patch.object(module, self._name, self._mock))
        return self._mock

    def stop(self):
        if self._stack is not None:
            self._stack.close()
            self._stack = None
            self._mock = None

    def __enter__(self):
        return self.start()

    def __exit__(self, *exc_info):
        self.stop()
        return False


def patch_global(name, value=mock.DEFAULT, **kwargs):
    return _GlobalPatcher(name, value, kwargs)



@unittest.skipUnless(MAYA_AVAILABLE, "requires Maya mayapy")
class MayaHostTests(ShotImportHostTests, unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        maya.standalone.initialize(name="python")
        global cmds, module
        import maya.cmds as cmds
        script = pathlib.Path(__file__).resolve().parents[1] / "scripts" / "MtoULiveLink.py"
        spec = importlib.util.spec_from_file_location("MtoULiveLinkHost", str(script))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)

    @classmethod
    def tearDownClass(cls):
        maya.standalone.uninitialize()

    def setUp(self):
        mtou_mayaapi.drain_deferred()
        cmds.file(new=True, force=True)
        cmds.currentUnit(linear="cm", time="film")

    def _create_display(self, parent, entries="Clothes01:Clothes02", namespace=""):
        prefix = namespace + ":" if namespace else ""
        add_group = cmds.createNode(
            "transform", name=prefix + "Add_Ctrl_grp", parent=parent)
        display_group = cmds.createNode(
            "transform", name=prefix + "Display_ctrl_grp", parent=add_group
        )
        display = cmds.createNode(
            "transform", name=prefix + "Display_ctrl", parent=display_group)
        cmds.addAttr(display, longName="clothes", attributeType="enum", enumName=entries)
        return display

    def _create_character_group(self):
        group = cmds.createNode("transform", name="Group")
        motion = cmds.createNode("transform", name="MotionSystem", parent=group)
        display = self._create_display(motion)
        root = cmds.joint(name="root")
        cmds.parent(root, group)
        return group, root, display

    def _ready_pose_session(self, scene, secondary=None):
        worker = mtou_session.SenderWorker(None)
        worker._hello_reply = {"session_id": 71}
        space = level_world()
        worker._space = mtou_protocol.character_space(
            space["mode"], space["space_revision"], space["anchor"])
        worker._peer_capabilities = frozenset(("cache", "linkage"))
        worker._set_status("ready", "Host test")
        session = mtou_session.StreamingSession(
            scene, 24.0, None, playback_state=lambda: False, secondary_scene=secondary)
        session._worker = worker
        session._phase = "ready"
        session._revision = scene.snapshot().revision
        session._secondary_revision = None if secondary is None else secondary.snapshot().revision
        self.addCleanup(session.stop)
        return session, worker

    def test_native_realtime_group_uses_one_clock_and_deduplicates_across_time(self):
        from mtou_livelink import pose_wire

        root = cmds.createNode("joint", name="primary")
        other = cmds.createNode("joint", name="secondary")
        self._skinned_outfit(root, "body", "Smile")
        self._skinned_outfit(other, "prop", "Smile")
        cmds.setAttr("propBS.weight[0]", 0.75)
        cmds.currentUnit(time="23.976fps")
        cmds.currentTime(-2.25)
        primary, secondary = (mtou_scene.CharacterScene.capture(node) for node in (root, other))
        self.addCleanup(primary.close)
        self.addCleanup(secondary.close)
        session, worker = self._ready_pose_session(primary, secondary)
        read_time = session._timeline.sample_time
        with mock.patch.object(session._timeline, "sample_time", wraps=read_time) as measured:
            session._sample_and_submit(immediate=True)
            packet = pose_wire.decode_pose_payload(worker._latest.take()[8:])
            self.assertEqual((71, 1, 1), session.pose_identity)
            self.assertEqual((-2.25, read_time()[1]), (packet.maya_frame, packet.scene_fps))
            self.assertAlmostEqual(23.976, packet.scene_fps, places=3)
            self.assertEqual([0, 1], [row.slot for row in packet.objects])
            self.assertEqual([(0.25,), (0.75,)],
                             [pose_wire.pose_values(row)[1] for row in packet.objects])
            self.assertEqual(1, measured.call_count)
            cmds.currentTime(25.5)
            session._sample_and_submit(immediate=True)
            self.assertIsNone(worker._latest.take())
            self.assertEqual(1, session.realtime_metrics()["unchanged_samples"])

            cmds.setAttr(other + ".translateX", 12.5)
            session._sample_and_submit(immediate=True)
            packet = pose_wire.decode_pose_payload(worker._latest.take()[8:])
            self.assertEqual(25.5, packet.maya_frame)
            self.assertEqual(12.5, pose_wire.pose_values(packet.objects[1])[0][0][12])
            session._sample_and_submit(force=True)
            forced = pose_wire.decode_pose_payload(worker._latest.take()[8:])
            self.assertEqual(packet, forced)
            self.assertEqual(3, measured.call_count)

    def test_realtime_invalid_secondary_sample_leaves_previous_group_and_connection(self):
        root = cmds.createNode("joint", name="primary")
        other = cmds.createNode("joint", name="secondary")
        self._skinned_outfit(root, "body")
        self._skinned_outfit(other, "prop")
        primary, secondary = (mtou_scene.CharacterScene.capture(node) for node in (root, other))
        self.addCleanup(primary.close)
        self.addCleanup(secondary.close)
        session, worker = self._ready_pose_session(primary, secondary)
        events = []
        session._on_event = events.append
        session._sample_and_submit(immediate=True)
        accepted = worker._latest.take()
        cmds.setAttr(root + ".translateX", 5.0)
        cmds.setAttr(other + ".translateX", float("inf"))
        session._sample_and_submit(immediate=True)
        self.assertIsNone(worker._latest.take())
        self.assertTrue(session.is_ready)
        self.assertEqual("pose_rejected", events[-1].kind)
        self.assertIn("secondary: Non-finite world matrix for bone 0",
                      events[-1].diagnostic["details"])
        cmds.setAttr(other + ".translateX", 3.0)
        session._sample_and_submit(immediate=True)
        payload = worker._latest.take()
        self.assertNotEqual(accepted, payload)
        packet = pose_wire.decode_pose_payload(payload[8:])
        self.assertEqual([5.0, 3.0], [pose_wire.pose_values(row)[0][0][12] for row in packet.objects])

    def test_native_cache_captures_binary_records_retries_and_aborts_on_rate_change(self):
        from mtou_livelink import pose_wire

        root = cmds.createNode("joint", name="primary")
        self._skinned_outfit(root, "body")
        cmds.currentUnit(time="23.976fps")
        cmds.currentTime(4.5)
        character = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(character.close)
        session, worker = self._ready_pose_session(character)

        def drain():
            messages = []
            while True:
                data, pending, unused = worker._pop_stream_packet()
                if data is None:
                    return messages
                if pending is not None:
                    pending.task_done()
                payload = data[8:]
                messages.append(pose_wire.decode_pose_payload(payload) if payload.startswith(b"M2UP")
                                else mtou_protocol.decode_json_object(payload))

        with tempfile.TemporaryDirectory() as directory:
            cached = mtou_cache.CachedPlayback(character, session, temp_dir=directory)
            self.addCleanup(cached.discard)
            cached.capture(capture_range=(-2, -1))
            self.assertTrue(cached._capture_step())
            self.assertTrue(cached._capture_step())
            self.assertEqual(4.5, cmds.currentTime(query=True))
            enter, begin = drain()
            self.assertEqual(("cache_enter", "cache_begin"), (enter["type"], begin["type"]))
            cached._upload.advance()
            first, last, end = drain()
            self.assertEqual("cache_end", end["type"])
            self.assertEqual(2 * pose_wire.cache_payload_size(1, 0), begin["payload_size"])
            for index, packet in enumerate((first, last)):
                self.assertEqual(pose_wire.CACHE, packet.kind)
                self.assertEqual((-2 + index, begin["fps"]), (packet.maya_frame, packet.scene_fps))
                self.assertEqual({"upload_id": begin["upload_id"], "index": index}, packet.metadata)
            cache = mtou_cache.PlaybackCache.load(cached._cache.metadata_path)
            self.assertEqual(2 * mtou_cache.PlaybackCache.record_size(1, 0),
                             pathlib.Path(cache.frames_path).stat().st_size)

            reopened = mtou_cache.CacheUpload(session.submit_cached, session.cached_delivery_drained)
            self.addCleanup(reopened.close)
            start = reopened.start(cache, (begin["upload_id"] + 1, character.snapshot().revision),
                                   session.pose_identity)
            self.assertIsNone(start.action)
            drain()
            reopened.advance()
            retry_first, retry_last, unused = drain()
            self.assertGreater(retry_first.metadata["upload_id"], first.metadata["upload_id"])
            self.assertEqual((first.objects, last.objects), (retry_first.objects, retry_last.objects))

            cached.leave()
            cleared = next(row for row in drain() if isinstance(row, dict) and row["type"] == "cache_clear")
            session._route_reply({"type": "cache_cleared", "clear_id": cleared["clear_id"],
                                  "upload_id": 0, "play_id": 0})
            cached._poll()
            cached.capture(capture_range=(-2, -1))
            self.assertTrue(cached._capture_step())
            cmds.currentUnit(time="film")
            self.assertTrue(cached._capture_step())
            self.assertIsNone(cached._capture_cache)
            self.assertFalse(any(pathlib.Path(directory).iterdir()))
            self.assertEqual(4.5, cmds.currentTime(query=True))

    def test_character_scene_discovers_display_and_visible_skinned_meshes(self):
        group, root, display = self._create_character_group()
        geometry = cmds.createNode("transform", name="Geometry", parent=group)
        high_mesh = cmds.createNode("transform", name="HighMesh", parent=geometry)
        visible = cmds.polyCube(name="SM_C01_Clothes01")[0]
        hidden = cmds.polyCube(name="SM_C01_Clothes02")[0]
        cmds.parent(visible, hidden, high_mesh)
        cmds.skinCluster(root, visible, name="visibleSkin")
        cmds.skinCluster(root, hidden, name="hiddenSkin")
        cmds.setAttr(hidden + ".visibility", False)

        scene = mtou_scene.CharacterScene.capture("|Group|root")
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()

        self.assertEqual("Clothes01", snapshot.outfit)
        self.assertEqual((("root", -1),), snapshot.bones)
        self.assertEqual(
            ("|Group|Geometry|HighMesh|SM_C01_Clothes01",),
            snapshot.mesh_paths)

    def test_capture_rejects_character_without_visible_skinned_mesh(self):
        unused_group, root, unused_display = self._create_character_group()
        del unused_group, unused_display
        mesh = cmds.polyCube(name="hiddenBody")[0]
        cmds.skinCluster(root, mesh)
        cmds.setAttr(mesh + ".visibility", False)
        with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
            mtou_scene.CharacterScene.capture(root)
        self.assertEqual("NO_VISIBLE_SKINNED_MESH", caught.exception.code)

    def _skinned_outfit(self, root, name, alias=None):
        mesh = cmds.polyCube(name=name)[0]
        if alias:
            target = cmds.duplicate(mesh, name=name + "Target")[0]
            blend = cmds.blendShape(target, mesh, name=name + "BS")[0]
            cmds.aliasAttr(alias, blend + ".weight[0]")
            cmds.setAttr(blend + ".weight[0]", 0.25)
        cmds.skinCluster(root, mesh, name=name + "Skin")
        return cmds.ls(mesh, long=True)[0]

    def test_root_only_capture_and_optional_display_labels(self):
        group = cmds.createNode("transform", name="character")
        root = cmds.createNode("joint", name="root", parent=group)
        mesh = self._skinned_outfit(root, "outfit", "VisibleSmile")

        def capture_label():
            scene = mtou_scene.CharacterScene.capture(root)
            try:
                self.assertEqual((mesh,), scene.snapshot().mesh_paths)
                self.assertEqual(("VisibleSmile",), scene.snapshot().curve_names)
                self.assertEqual((0.25,), values(scene.sample_world())[1])
                return scene.snapshot().outfit
            finally:
                scene.close()

        self.assertEqual("outfit", capture_label())
        display = cmds.createNode("transform", name="Display_ctrl", parent=group)
        display = cmds.ls(display, long=True)[0]
        cmds.addAttr(display, longName="style", attributeType="enum", enumName="One:Two")
        self.assertEqual("outfit", capture_label())
        # Detection depends on option text, not the attribute name.
        cmds.addAttr(display, longName="wardrobe", attributeType="enum",
                     enumName="ClothesLegacy:ClothesOther")
        self.assertEqual("ClothesLegacy", capture_label())
        other = cmds.createNode("transform", name="controllers", parent=group)
        other = cmds.createNode("transform", name="Display_ctrl", parent=other)
        cmds.addAttr(other, longName="wardrobe", attributeType="enum",
                     enumName="ClothesA:ClothesB")
        self.assertEqual("outfit", capture_label())
        cmds.addAttr(display, longName="ambiguous", attributeType="enum",
                     enumName="ClothesC:ClothesD")
        explicit = mtou_scene.CharacterScene.capture(
            root, display=display, display_attribute="wardrobe")
        self.addCleanup(explicit.close)
        self.assertEqual("ClothesLegacy", explicit.snapshot().outfit)

    def test_worker_sampling_leaves_captured_character_and_callbacks_available(self):
        root = cmds.createNode("joint", name="root")
        self._skinned_outfit(root, "outfit", "Smile")
        character = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(character.close)
        before = character.sample_world()
        callbacks = character._callback_ids + character._input_callback_ids
        self.assertTrue(callbacks)

        with mock.patch.object(character, "_check_evaluated_inputs",
                               wraps=character._check_evaluated_inputs) as check:
            with ThreadPoolExecutor() as worker:
                with self.assertRaisesRegex(RuntimeError, "Maya's main thread"):
                    worker.submit(character.sample_world).result(timeout=5)
            check.assert_not_called()
        self.assertEqual(callbacks, character._callback_ids + character._input_callback_ids)
        self.assertIs(before, character.sample_world(previous=before))
        cmds.setAttr("outfitBS.weight[0]", 0.75)
        self.assertEqual(struct.pack("<f", 0.75), character.sample_world().curve_bytes)

    def test_native_samples_use_exact_dag_instances_and_frozen_values(self):
        parent_a = cmds.createNode("transform", name="instanceA")
        parent_b = cmds.createNode("transform", name="instanceB")
        cmds.setAttr(parent_b + ".translateX", 500.0)
        root = cmds.createNode("joint", name="root", parent=parent_a)
        cmds.createNode("joint", name="child", parent=root)
        self._skinned_outfit(root, "body", "Smile")
        cmds.parent(root, parent_b, addObject=True)
        path_a, path_b = "|instanceA|root", "|instanceB|root"
        first = mtou_scene.CharacterScene.capture(path_a)
        second = mtou_scene.CharacterScene.capture(path_b)
        self.addCleanup(first.close)
        self.addCleanup(second.close)
        cmds.setAttr(path_a + ".translateZ", 2.0)
        for units in ("cm", "m", "in"):
            cmds.currentUnit(linear=units)
            left = first.sample_world()
            right = second.sample_world()
            for owner, sample in ((first, left), (second, right)):
                self.assertEqual(2 * 128, len(sample.matrix_bytes))
                self.assertEqual(struct.pack("<f", 0.25), sample.curve_bytes)
                expected = b"".join(struct.pack("<16d", *matrix) for matrix in
                                    (bone["dag_path"].inclusiveMatrix()
                                     for bone in owner._subject["bones"]))
                self.assertEqual(expected, sample.matrix_bytes)
                self.assertEqual(owner.snapshot().revision, sample.revision)
                with self.assertRaises(AttributeError):
                    sample.revision = 8
            self.assertEqual((0.0, 0.0, 2.0), struct.unpack_from("<3d", left.matrix_bytes, 96))
            self.assertEqual((500.0, 0.0, 2.0),
                             struct.unpack_from("<3d", right.matrix_bytes, 96))
            self.assertIs(left, first.sample_world(previous=left))
            self.assertIsNot(right, first.sample_world(previous=right))
        other_root = cmds.createNode("joint", name="otherRoot")
        self._skinned_outfit(other_root, "otherBody", "Smile")
        other = mtou_scene.CharacterScene.capture(other_root)
        self.addCleanup(other.close)
        cmds.setAttr("otherBodyBS.weight[0]", 0.75)
        self.assertEqual(struct.pack("<f", 0.75), other.sample_world().curve_bytes)
        self.assertEqual(struct.pack("<f", 0.25), first.sample_world().curve_bytes)

        cmds.parent(path_b, removeObject=True)
        with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
            second.sample_world()
        self.assertEqual("CHARACTER_ROOT_DESTROYED", caught.exception.code)
        self.assertEqual(128 * 2, len(first.sample_world().matrix_bytes))

    def test_native_world_matrix_canonicalizes_only_homogeneous_roundoff(self):
        from maya import cmds
        from maya.api import OpenMaya
        from mtou_livelink import _maya_pose

        root = cmds.createNode("joint", name="matrixRoot")
        selected = OpenMaya.MSelectionList()
        selected.add(root)
        path = selected.getDagPath(0)
        pose = _maya_pose.bind_pose((path.fullPathName(),), (), 1e-6)
        column_indices = (3, 7, 11, 15)
        expected = (1.0, 0.25, 0.125, 0.0,
                    0.5, 2.0, -0.25, 0.0,
                    0.375, 0.625, 3.0, 0.0,
                    3.0, -4.0, 5.0, 1.0)

        def set_column(column):
            matrix = list(expected)
            for index, value in zip(column_indices, column):
                matrix[index] = value
            cmds.setAttr(root + ".offsetParentMatrix", *matrix, type="matrix")
            self.assertEqual(matrix, list(path.inclusiveMatrix()))

        epsilon = sys.float_info.epsilon
        for column in ((-1.3e-20, 1.3e-18, 1.9e-19, 1.0),
                       (epsilon, -epsilon, epsilon, 1.0)):
            with self.subTest(column=column):
                set_column(column)
                self.assertEqual((struct.pack("<16d", *expected), b""), _maya_pose.sample(pose))

        for column in ((2 * epsilon, 0, 0, 1), (0, -1e-4, 0, 1),
                       (0, 0, 1e-4, 1), (0, 0, 0, 1 + epsilon)):
            with self.subTest(column=column):
                set_column(column)
                with self.assertRaisesRegex(FloatingPointError, "Non-affine world matrix"):
                    _maya_pose.sample(pose)
        set_column((0, 0, 0, 1))
        cmds.setAttr(root + ".translateX", float("inf"))
        with self.assertRaisesRegex(FloatingPointError, "Non-finite world matrix"):
            _maya_pose.sample(pose)

    def test_edited_display_enum_labels_and_missing_entries_keep_the_revision(self):
        _group, root, display = self._create_character_group()
        self._skinned_outfit(root, "outfit")
        events = []
        scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
        self.addCleanup(scene.close)
        original = scene.sample_world()
        self.assertEqual("Clothes01", scene.snapshot().outfit)
        for entries, value, expected in (("ClothesA:ClothesB", None, "ClothesA"),
                                         ("ClothesX:ClothesY=4", 4, "4"),
                                         ("Mode:Other", 0, "outfit"),
                                         ("ClothesNew:ClothesOld", 0, "ClothesNew")):
            with self.subTest(entries=entries):
                cmds.addAttr(display + ".clothes", edit=True, enumName=entries)
                if value is not None:
                    cmds.setAttr(display + ".clothes", value)
                self.assertIs(original, scene.sample_world(previous=original))
                mtou_mayaapi.drain_deferred()
                self.assertEqual(expected, scene.snapshot().outfit)
        self.assertEqual(["display_changed"] * 4, [event.kind for event in events])

    def test_native_alias_diagnostics_and_invalid_handles(self):
        root = cmds.createNode("joint", name="root")
        child = cmds.createNode("joint", name="child", parent=root)
        self._skinned_outfit(root, "body", "Smile")
        self._skinned_outfit(root, "outfit", "Smile")
        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        cmds.setAttr("outfitBS.weight[0]", 0.25 + 0.9e-6)
        self.assertEqual(struct.pack("<f", 0.25), scene.sample_world().curve_bytes)
        cmds.setAttr("outfitBS.weight[0]", 0.25 + 1.3e-6)
        with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
            scene.sample_world()
        self.assertEqual("SAMPLING_FAILED", caught.exception.code)
        self.assertIn("conflicting values for BlendShape alias Smile", caught.exception.details)
        self.assertIn("bodyBS.weight[0]", caught.exception.details)
        self.assertIn("outfitBS.weight[0]", caught.exception.details)
        # These Maya double plugs preserve differences invisible at float precision.
        for name, value in (("testWeightA", 64.0), ("testWeightB", 64.0 + 0.9e-6)):
            cmds.addAttr(root, longName=name, attributeType="double", defaultValue=value)
        double_pose = scene._native.bind_pose(
            (), (("Double", (root + ".testWeightA", root + ".testWeightB")),), 1e-6)
        self.assertEqual(struct.pack("<f", 64.0), scene._native.sample(double_pose)[1])
        cmds.setAttr(root + ".testWeightB", 64.0 + 1.1e-6)
        with self.assertRaisesRegex(ValueError, "conflicting values for BlendShape alias Double"):
            scene._native.sample(double_pose)
        for value in (4e38, float("inf"), float("nan")):
            cmds.setAttr(root + ".testWeightA", value)
            with self.assertRaisesRegex(FloatingPointError, "finite float range"):
                scene._native.sample(double_pose)
        cmds.setAttr("outfitBS.weight[0]", 0.25)
        cmds.setAttr(root + ".translateX", float("inf"))
        with self.assertRaisesRegex(FloatingPointError, "Non-finite world matrix"):
            scene.sample_world()
        cmds.setAttr(root + ".translateX", 0.0)
        native_pose = scene._subject["native_pose"]
        with ThreadPoolExecutor() as executor:
            with self.assertRaisesRegex(RuntimeError, "Maya main thread"):
                executor.submit(scene._native.sample, native_pose).result(timeout=5)
        cmds.delete(child)
        with self.assertRaisesRegex(ValueError, "bone 1 is invalid"):
            scene._native.sample(native_pose)

    def test_instanced_output_paths_change_without_changing_mesh_identity(self):
        root = cmds.createNode("joint", name="root")
        mesh = self._skinned_outfit(root, "outfit", "Smile")
        copy = cmds.instance(mesh, name="outfitInstance")[0]
        parent = cmds.group(copy, name="hiddenAncestor")
        instance = "|" + parent + "|" + copy
        cmds.setKeyframe(parent, attribute="visibility", time=1, value=0)
        cmds.setKeyframe(parent, attribute="visibility", time=2, value=1)
        cmds.setKeyframe(mesh, attribute="visibility", time=1, value=1, shape=False)
        cmds.setKeyframe(mesh, attribute="visibility", time=2, value=0, shape=False)
        cmds.currentTime(1)
        events = []
        scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
        self.addCleanup(scene.close)
        before = scene.snapshot()
        self.assertEqual((mesh,), before.mesh_paths)
        cmds.currentTime(2)
        with mock.patch.object(mtou_scene, "skinned_mesh_candidates",
                               side_effect=AssertionError("per-frame graph scan")):
            self.assertEqual(before.revision, scene.sample_world().revision)
        mtou_mayaapi.drain_deferred()
        after = scene.snapshot()
        self.assertEqual((instance,), after.mesh_paths)
        self.assertEqual(before.mesh_identities, after.mesh_identities)
        self.assertEqual(before.revision, after.revision)
        self.assertEqual(["display_changed"], [event.kind for event in events])
        self.assertEqual(struct.pack("<f", 0.25), scene.sample_world().curve_bytes)

        cmds.delete(mesh, instance)
        replacement = self._skinned_outfit(root, "outfit", "Smile")
        self.assertEqual(mesh, replacement)
        mtou_mayaapi.drain_deferred()
        replaced = scene.snapshot()
        self.assertNotEqual(before.mesh_identities, replaced.mesh_identities)
        self.assertEqual(before.revision + 1, replaced.revision)

    def test_bind_world_fallback_keeps_both_original_matrices(self):
        root = cmds.createNode("joint", name="root")
        self._skinned_outfit(root, "body")
        extra = self._skinned_outfit(root, "replacement")
        cmds.setAttr(extra + ".visibility", False)
        parent = cmds.createNode("transform", name="structural", parent=root)
        leaf = cmds.createNode("joint", name="leaf", parent=parent)
        cmds.setAttr(root + ".translateX", 4.0)
        cmds.setAttr(parent + ".translateY", 3.0)
        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        bind = scene.snapshot().bind_world_inputs
        self.assertIsNone(bind[0][1])
        self.assertEqual(tuple(mtou_scene.dag_path(parent).inclusiveMatrix()), bind[1][0])
        self.assertEqual(tuple(mtou_scene.dag_path(root).inclusiveMatrix()), bind[1][1])
        self.assertEqual(tuple(mtou_scene.dag_path(leaf).inclusiveMatrix()), bind[2][0])
        self.assertEqual(bind[1][0], bind[2][1])
        cmds.setAttr(parent + ".translateY", 30.0)
        cmds.setAttr(extra + ".visibility", True)
        mtou_mayaapi.drain_deferred()
        self.assertEqual(bind[1:], scene.snapshot().bind_world_inputs[1:])

    def test_bind_world_fallback_preserves_both_instances_of_a_shared_branch(self):
        root = cmds.createNode("joint", name="root")
        self._skinned_outfit(root, "body")
        outfit = self._skinned_outfit(root, "outfit")
        cmds.setAttr(outfit + ".visibility", False)
        branches = [cmds.createNode("transform", name=name, parent=root)
                    for name in ("branchA", "branchB")]
        cmds.setAttr(branches[1] + ".translateX", 50)
        shared = cmds.createNode("transform", name="shared", parent=branches[0])
        cmds.createNode("joint", name="leaf", parent=shared)
        cmds.parent(shared, branches[1], addObject=True)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        previous = scene.snapshot()
        leaves = [i for i, (name, _) in enumerate(previous.bones) if name == "leaf"]
        self.assertEqual(2, len(leaves))
        self.assertEqual([(0.0, 0.0), (50.0, 50.0)],
                         [(previous.bind_world_inputs[i][0][12],
                           previous.bind_world_inputs[i][1][12]) for i in leaves])
        cmds.setAttr(branches[1] + ".translateX", 80)
        cmds.setAttr(outfit + ".visibility", True)
        mtou_mayaapi.drain_deferred()
        self.assertEqual(previous.bind_world_inputs, scene.snapshot().bind_world_inputs)

    def test_visibility_matrix_includes_template_reference_and_excludes_hidden_curves(self):
        cases = [("normal", None, None, True)]
        for owner in ("shape", "transform", "ancestor"):
            for attribute, value in (("visibility", False), ("lodVisibility", False),
                                     ("overrideVisibility", False),
                                     ("overrideDisplayType", 1), ("overrideDisplayType", 2)):
                cases.append((owner, attribute, value, attribute == "overrideDisplayType"))
        cases.append(("shape", "intermediateObject", True, False))
        for attribute, value in (("visibility", False), ("displayType", 1), ("displayType", 2)):
            cases.append(("layer", attribute, value, attribute == "displayType"))
        self.assertEqual(20, len(cases))
        for owner, attribute, value, visible in cases:
            with self.subTest(owner=owner, attribute=attribute, value=value):
                cmds.file(new=True, force=True)
                root = cmds.joint(name="root")
                # Keep one base mesh so a hidden outfit can still be captured.
                body = self._skinned_outfit(root, "body", "BodySmile")
                mesh = self._skinned_outfit(root, "outfit", "OutfitSmile")
                parent = cmds.group(mesh, name="geometry")
                mesh = cmds.ls("outfit", long=True)[0]
                shape = cmds.listRelatives(mesh, shapes=True, noIntermediate=True,
                                           fullPath=True)[0]
                if owner != "normal":
                    node = {"shape": shape, "transform": mesh, "ancestor": parent}.get(owner)
                    if owner == "layer":
                        node = cmds.createDisplayLayer(mesh, name="outfitLayer")
                    if attribute.startswith("override"):
                        cmds.setAttr(node + ".overrideEnabled", True)
                    cmds.setAttr(node + "." + attribute, value)
                scene = mtou_scene.CharacterScene.capture(root)
                try:
                    expected = tuple(sorted([body, mesh] if visible else [body]))
                    self.assertEqual(expected, scene.snapshot().mesh_paths)
                    names = ("BodySmile", "OutfitSmile") if visible else ("BodySmile",)
                    self.assertEqual(names, scene.snapshot().curve_names)
                    self.assertEqual((0.25,) * len(names), values(scene.sample_world())[1])
                finally:
                    scene.close()

    def test_multiple_shapes_and_inherited_overrides_use_each_visible_shape(self):
        root = cmds.joint(name="root")
        first = self._skinned_outfit(root, "first", "HiddenSmile")
        second = self._skinned_outfit(root, "second", "VisibleSmile")
        second_shape = cmds.listRelatives(second, shapes=True, noIntermediate=True,
                                          fullPath=True)[0]
        first_shape = cmds.listRelatives(first, shapes=True, noIntermediate=True,
                                         fullPath=True)[0]
        cmds.parent(second_shape, first, shape=True, relative=True)
        cmds.setAttr(first_shape + ".visibility", False)
        self.assertEqual(first, mtou_scene.effective_mesh_transform(first))
        self.assertEqual([first], mtou_scene.visible_skinned_meshes([root]))
        events = []
        scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
        self.addCleanup(scene.close)
        self.assertEqual(("VisibleSmile",), scene.snapshot().curve_names)
        self.assertEqual((0.25,), values(scene.sample_world())[1])
        previous = scene.snapshot().mesh_identities
        visible_shape = cmds.listRelatives(first, shapes=True, noIntermediate=True,
                                           fullPath=True)[1]
        cmds.setAttr(first_shape + ".visibility", True)
        cmds.setAttr(visible_shape + ".visibility", False)
        mtou_mayaapi.drain_deferred()
        self.assertEqual((first,), scene.snapshot().mesh_paths)
        self.assertEqual(("HiddenSmile",), scene.snapshot().curve_names)
        self.assertNotEqual(previous, scene.snapshot().mesh_identities)
        self.assertEqual(2, scene.snapshot().revision)
        scene.close()
        parent = cmds.group(first, name="geometry")
        first = cmds.ls("first", long=True)[0]
        cmds.setAttr(parent + ".overrideEnabled", True)
        cmds.setAttr(parent + ".overrideDisplayType", 2)
        self.assertEqual(first, mtou_scene.effective_mesh_transform(first))
        layer = cmds.createDisplayLayer(parent, name="hiddenLayer")
        cmds.setAttr(layer + ".visibility", False)
        self.assertIsNone(mtou_scene.effective_mesh_transform(first))

    def test_hidden_outfit_switches_coalesce_and_undo_redo_restore_identity(self):
        root = cmds.joint(name="root")
        first = self._skinned_outfit(root, "first", "FirstSmile")
        second = self._skinned_outfit(root, "second", "SecondSmile")
        cmds.setAttr(second + ".visibility", False)
        events = []
        scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
        self.addCleanup(scene.close)
        old_identity = scene.snapshot().mesh_identities
        cmds.undoInfo(openChunk=True)
        try:
            cmds.setAttr(first + ".visibility", False)
            cmds.setAttr(second + ".visibility", True)
        finally:
            cmds.undoInfo(closeChunk=True)
        with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
            scene.sample_world()
        self.assertEqual("CHARACTER_SCENE_REFRESHING", caught.exception.code)
        self.assertEqual(["character_change_started"], [event.kind for event in events])
        mtou_mayaapi.drain_deferred()
        self.assertEqual(["character_change_started", "outfit_changed"],
                         [event.kind for event in events])
        self.assertEqual(2, scene.snapshot().revision)
        self.assertEqual((second,), scene.snapshot().mesh_paths)
        self.assertEqual(("SecondSmile",), scene.snapshot().curve_names)
        self.assertEqual((0.25,), values(scene.sample_world())[1])
        cmds.undo()
        mtou_mayaapi.drain_deferred()
        self.assertEqual(3, scene.snapshot().revision)
        self.assertEqual(old_identity, scene.snapshot().mesh_identities)
        cmds.redo()
        mtou_mayaapi.drain_deferred()
        self.assertEqual(4, scene.snapshot().revision)
        self.assertEqual((second,), scene.snapshot().mesh_paths)
        self.assertEqual(3, sum(event.kind == "character_change_started" for event in events))

    def test_animated_visibility_is_checked_before_sampling_without_graph_rediscovery(self):
        root = cmds.joint(name="root")
        first = self._skinned_outfit(root, "first", "FirstSmile")
        second = self._skinned_outfit(root, "second", "SecondSmile")
        for mesh, start, end in ((first, 1, 0), (second, 0, 1)):
            cmds.setKeyframe(mesh, attribute="visibility", time=1, value=start)
            cmds.setKeyframe(mesh, attribute="visibility", time=2, value=end)
        cmds.currentTime(1)
        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        with mock.patch.object(mtou_scene, "skinned_mesh_candidates",
                               side_effect=AssertionError("per-frame graph scan")):
            scene.sample_world()
            cmds.currentTime(2)
            with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
                scene.sample_world()
        self.assertEqual("CHARACTER_SCENE_REFRESHING", caught.exception.code)
        mtou_mayaapi.drain_deferred()
        self.assertEqual((second,), scene.snapshot().mesh_paths)
        self.assertEqual(("SecondSmile",), scene.snapshot().curve_names)

    def test_labels_template_reference_rename_and_display_removal_do_not_change_revision(self):
        group, root, display = self._create_character_group()
        mesh = self._skinned_outfit(root, "outfit", "Smile")
        events = []
        nodes = [mtou_scene.dag_path(root).node(), mtou_scene.dag_path(mesh).node()]
        original_callbacks = [set(mtou_scene.om.MMessage.nodeCallbacks(node)) for node in nodes]
        scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
        self.addCleanup(scene.close)
        identity = scene.snapshot().mesh_identities
        for display_type in (1, 2):
            cmds.setAttr(mesh + ".overrideEnabled", True)
            cmds.setAttr(mesh + ".overrideDisplayType", display_type)
            mtou_mayaapi.drain_deferred()
            self.assertEqual(1, scene.sample_world().revision)
        cmds.setAttr(display + ".clothes", 1)
        mtou_mayaapi.drain_deferred()
        self.assertEqual("Clothes02", scene.snapshot().outfit)
        alternate = cmds.createNode("transform", name="alternateLabel", parent=group)
        cmds.addAttr(alternate, longName="wardrobe", attributeType="enum", enumName="ClothesNew")
        scene.set_display_controller(alternate, "wardrobe")
        mtou_mayaapi.drain_deferred()
        self.assertEqual("ClothesNew", scene.snapshot().outfit)
        scene.set_display_controller(display, "clothes")
        mtou_mayaapi.drain_deferred()
        cmds.deleteAttr(display + ".clothes")
        mtou_mayaapi.drain_deferred()
        self.assertEqual("outfit", scene.snapshot().outfit)
        mesh = cmds.rename(mesh, "renamedOutfit")
        mtou_mayaapi.drain_deferred()
        self.assertEqual("renamedOutfit", scene.snapshot().outfit)
        cmds.delete(display)
        mtou_mayaapi.drain_deferred()
        self.assertEqual(identity, scene.snapshot().mesh_identities)
        self.assertEqual(1, scene.sample_world().revision)
        self.assertNotIn("character_change_started", [event.kind for event in events])
        callback_ids = list(scene._callback_ids + scene._input_callback_ids)
        self.assertTrue(callback_ids)
        scene.close()
        scene.close()
        self.assertEqual([], scene._callback_ids + scene._input_callback_ids)
        self.assertEqual(original_callbacks,
                         [set(mtou_scene.om.MMessage.nodeCallbacks(node)) for node in nodes])
        count = len(events)
        cmds.setAttr(mesh + ".visibility", False)
        mtou_mayaapi.drain_deferred()
        self.assertEqual(count, len(events))

    def test_skin_graph_add_remove_and_same_path_replacement_change_mesh_identity(self):
        root = cmds.joint(name="root")
        first = self._skinned_outfit(root, "outfit", "FirstSmile")
        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        identity = scene.snapshot().mesh_identities
        second = self._skinned_outfit(root, "newOutfit", "SecondSmile")
        cmds.delete(first)
        cmds.rename(second, "outfit")
        mtou_mayaapi.drain_deferred()
        self.assertEqual((first,), scene.snapshot().mesh_paths)
        self.assertNotEqual(identity, scene.snapshot().mesh_identities)
        self.assertEqual(2, scene.snapshot().revision)
        self.assertEqual(("SecondSmile",), scene.snapshot().curve_names)

    def test_lod_override_and_layer_switches_refresh_the_hidden_candidates(self):
        for attribute in ("lodVisibility", "overrideVisibility", "displayLayer"):
            with self.subTest(attribute=attribute):
                cmds.file(new=True, force=True)
                root = cmds.joint(name="root")
                first = self._skinned_outfit(root, "first", "FirstSmile")
                second = self._skinned_outfit(root, "second", "SecondSmile")
                if attribute == "displayLayer":
                    first_plug = cmds.createDisplayLayer(first, name="firstLayer") + ".visibility"
                    second_plug = (cmds.createDisplayLayer(second, name="secondLayer")
                                   + ".visibility")
                else:
                    first_plug, second_plug = first + "." + attribute, second + "." + attribute
                    if attribute == "overrideVisibility":
                        cmds.setAttr(first + ".overrideEnabled", True)
                        cmds.setAttr(second + ".overrideEnabled", True)
                cmds.setAttr(second_plug, False)
                events = []
                scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
                try:
                    cmds.setAttr(first_plug, False)
                    cmds.setAttr(second_plug, True)
                    mtou_mayaapi.drain_deferred()
                    self.assertEqual((second,), scene.snapshot().mesh_paths)
                    self.assertEqual(("SecondSmile",), scene.snapshot().curve_names)
                    self.assertEqual(2, scene.sample_world().revision)
                    self.assertEqual(["character_change_started", "outfit_changed"],
                                     [event.kind for event in events])
                finally:
                    scene.close()

    def test_mesh_and_deformer_rename_preserve_bind_pose_at_another_evaluated_pose(self):
        root = cmds.joint(name="root")
        middle = cmds.createNode("transform", name="middle", parent=root)
        cmds.createNode("joint", name="tip", parent=middle)
        mesh = self._skinned_outfit(root, "outfit", "Smile")
        events = []
        scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
        self.addCleanup(scene.close)
        original = scene.snapshot()
        cmds.setAttr(middle + ".translateX", 3.0)
        cmds.rename(mesh, "renamedOutfit")
        cmds.rename("outfitBS", "renamedBS")
        mtou_mayaapi.drain_deferred()
        self.assertEqual(original.bind_world_inputs, scene.snapshot().bind_world_inputs)
        self.assertEqual(1, scene.sample_world().revision)
        self.assertEqual((0.25,), values(scene.sample_world())[1])
        self.assertEqual("renamedOutfit", scene.snapshot().outfit)
        self.assertEqual(["display_changed"], [event.kind for event in events])

    def test_unrelated_dag_edit_preserves_bind_inputs_during_animation(self):
        root = cmds.joint(name="root")
        self._skinned_outfit(root, "outfit", "Smile")
        middle = cmds.createNode("transform", name="middle", parent=root)
        cmds.createNode("joint", name="tip", parent=middle)
        cmds.setKeyframe(middle, attribute="translateX", time=1, value=1.0)
        cmds.setKeyframe(middle, attribute="translateX", time=2, value=3.0)
        cmds.currentTime(1)
        events = []
        scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
        self.addCleanup(scene.close)
        before = scene.snapshot()
        old_frame = scene.sample_world()

        cmds.currentTime(2)
        cmds.spaceLocator(name="unrelated")
        frame = scene.sample_world()
        mtou_mayaapi.drain_deferred()

        self.assertNotEqual(old_frame.matrix_bytes, frame.matrix_bytes)
        self.assertEqual(before.bind_world_inputs, scene.snapshot().bind_world_inputs)
        self.assertEqual(before.revision, frame.revision)
        self.assertEqual([], events)

    def test_deformer_rename_keeps_negotiated_curve_order_and_values(self):
        root = cmds.joint(name="root")
        self._skinned_outfit(root, "aOutfit", "Smile")
        self._skinned_outfit(root, "bOutfit", "Jaw")
        cmds.setAttr("bOutfitBS.weight[0]", 0.75)
        events = []
        scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
        self.addCleanup(scene.close)
        before = scene.snapshot()
        self.assertEqual(("Smile", "Jaw"), before.curve_names)

        deformer = cmds.rename("aOutfitBS", "zOutfitBS")
        mtou_mayaapi.drain_deferred()
        self.assertEqual(before.curve_names, scene.snapshot().curve_names)
        self.assertEqual((0.25, 0.75), values(scene.sample_world())[1])

        cmds.setAttr(deformer + ".weight[0]", 0.5)
        cmds.spaceLocator(name="unrelated")
        frame = scene.sample_world()
        self.assertEqual(before.curve_names, scene.snapshot().curve_names)
        self.assertEqual((0.5, 0.75), values(frame)[1])
        self.assertEqual(before.revision, frame.revision)
        self.assertEqual([], events)

    def test_realtime_skips_static_pose_but_sends_curve_edits_and_mode_recovery(self):
        root = cmds.joint(name="root")
        self._skinned_outfit(root, "body", "Smile")
        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        session, worker = self._ready_pose_session(scene)

        def tick():
            session._last_sample_time = None  # Exercise the next eligible sample.
            session._on_time_changed()
            packet, _, _ = worker._pop_stream_packet()
            return packet

        self.assertIsNotNone(tick())
        self.assertIsNone(tick())
        cmds.setAttr("bodyBS.weight[0]", 0.75)
        with mock.patch.object(worker, "submit", return_value=False):
            self.assertIsNone(tick())
        packet = pose_wire.decode_pose_payload(tick()[8:])
        self.assertEqual((0.75,), pose_wire.pose_values(packet.objects[0])[1])
        self.assertIsNone(tick())
        cmds.setAttr(root + ".translateY", 1.0e-12)
        self.assertIsNotNone(tick())
        self.assertIsNone(tick())
        metrics = session.realtime_metrics()
        self.assertEqual(4, metrics["stages"]["encoding"]["count"])
        self.assertEqual(4, metrics["stages"]["enqueue"]["count"])
        self.assertEqual(3, metrics["unchanged_samples"])

        for mode in (mtou_config.CACHED_MODE, mtou_config.LINKAGE_MODE):
            lease = session.time_control.acquire(mode, self)
            self.assertIsNone(tick())
            first = scene.sample_world()
            second = scene.sample_world()
            self.assertIsNot(first, second)
            self.assertEqual((0.75,), values(first)[1])
            self.assertEqual((0.75,), values(second)[1])
            self.assertTrue(lease.release())
            self.assertIsNotNone(worker._pop_stream_packet()[0])
            self.assertIsNone(tick())

        self.assertEqual(6, session.realtime_metrics()["stages"]["encoding"]["count"])
        session.stop()
        self.assertIsNone(session.realtime_metrics())

    def test_shared_alias_keeps_its_reference_weight_after_deformer_rename(self):
        root = cmds.joint(name="root")
        for name, value in (("aOutfit", 0.25), ("bOutfit", 0.25000075),
                            ("cOutfit", 0.24999925)):
            self._skinned_outfit(root, name, "Smile")
            cmds.setAttr(name + "BS.weight[0]", value)
        reference = cmds.getAttr("aOutfitBS.weight[0]")
        events = []
        scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
        self.addCleanup(scene.close)
        before = scene.sample_world()
        self.assertEqual((reference,), values(before)[1])

        deformer = cmds.rename("aOutfitBS", "zOutfitBS")
        mtou_mayaapi.drain_deferred()
        after_rename = scene.sample_world()
        self.assertEqual((reference,), values(after_rename)[1])
        self.assertEqual(before.revision, after_rename.revision)

        cmds.spaceLocator(name="unrelated")
        refreshed = scene.sample_world()
        self.assertEqual((reference,), values(refreshed)[1])
        self.assertEqual(before.revision, refreshed.revision)
        self.assertEqual(("Smile",), scene.snapshot().curve_names)
        self.assertEqual([], events)

        cmds.setAttr(deformer + ".weight[0]", 0.5)
        with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
            scene.sample_world()
        self.assertEqual("SAMPLING_FAILED", caught.exception.code)
        self.assertIn("conflicting values for BlendShape alias Smile", caught.exception.details)

    def test_manual_connect_recovers_the_explicit_display_by_identity(self):
        for change, outfit in (("delete", "outfit"), ("replace", "outfit"),
                               ("remove_enum", "outfit"), ("rename", "ClothesChosen")):
            with self.subTest(change=change):
                cmds.file(new=True, force=True)
                group, root, _ = self._create_character_group()
                root = cmds.ls(root, long=True)[0]
                self._skinned_outfit(root, "outfit")
                chosen = cmds.createNode("transform", name="alternateLabel", parent=group)
                chosen = cmds.ls(chosen, long=True)[0]
                cmds.addAttr(chosen, longName="wardrobe", attributeType="enum",
                             enumName="ClothesChosen")
                controller = mtou_controller.Controller()
                controller._set_connected = mock.Mock()
                controller._notify_diagnostic = mock.Mock()
                controller._selected_display = mock.Mock(return_value=chosen)
                self.addCleanup(controller._clear_scene)
                controller._capture_scene(root)
                controller.set_display_controller()
                mtou_mayaapi.drain_deferred()
                scene = controller._scene
                self.assertEqual("ClothesChosen", scene.snapshot().outfit)
                if change in ("delete", "replace"):
                    cmds.delete(chosen)
                if change == "replace":
                    replacement = cmds.createNode(
                        "transform", name="alternateLabel", parent=group)
                    cmds.addAttr(replacement, longName="wardrobe", attributeType="enum",
                                 enumName="ClothesReplacement")
                elif change == "remove_enum":
                    cmds.deleteAttr(chosen + ".wardrobe")
                elif change == "rename":
                    cmds.rename(chosen, "renamedLabel")
                mtou_mayaapi.drain_deferred()
                self.assertEqual(outfit, scene.snapshot().outfit)

                def on_event(event):
                    controller._on_streaming_session_event(session, event)

                session = mtou_session.StreamingSession(scene, 24.0, on_event)
                session._worker = mock.Mock()
                session._worker.status.return_value = ("ready", "", None, None)
                session._phase = "ready"
                controller._session = session
                with mock.patch.object(scene, "sample_world", side_effect=mtou_scene.CharacterSceneError(
                        "SAMPLING_FAILED", "bad evaluated pose")):
                    session._sample_and_submit(force=True)
                mtou_mayaapi.drain_deferred()
                self.assertIsNone(controller._scene)
                self.assertIsNone(controller._session)
                self.assertEqual("SAMPLING_FAILED", controller._notify_diagnostic.call_args[0][0]["code"])
                controller._notify_diagnostic.reset_mock()

                with mock.patch.object(mtou_session.StreamingSession, "start") as start:
                    controller.connect()
                controller._session = None
                start.assert_called_once()
                controller._notify_diagnostic.assert_not_called()
                self.assertEqual(outfit, controller._scene.snapshot().outfit)

                outside = cmds.createNode("transform", name="outside")
                controller._selected_display.return_value = outside
                controller.set_display_controller()
                diagnostic = controller._notify_diagnostic.call_args[0][0]
                self.assertEqual("INVALID_DISPLAY", diagnostic["code"])
                self.assertIn("不在同一个角色组内", diagnostic["details"])
                self.assertEqual(outfit, controller._scene.snapshot().outfit)
                controller._clear_scene()

    def test_reference_reload_revalidates_saved_display_without_replacing_the_root(self):
        from maya.api import OpenMaya as om

        with tempfile.TemporaryDirectory() as scratch:
            paths = {}
            for case in ("valid", "renamed", "removed", "different_type", "different_entries"):
                cmds.file(new=True, force=True)
                display = cmds.createNode("transform", name="customLabel")
                if case not in ("removed", "different_type"):
                    cmds.addAttr(display, longName="renamedWardrobe" if case == "renamed" else "wardrobe",
                                 attributeType="enum",
                                 enumName="Options" if case == "different_entries" else "ClothesChosen")
                elif case == "different_type":
                    cmds.addAttr(display, longName="wardrobe", attributeType="bool")
                paths[case] = pathlib.Path(scratch, case + ".ma").as_posix()
                cmds.file(rename=paths[case])
                cmds.file(save=True, type="mayaAscii")

            for case, secondary in (("valid", False), ("renamed", False), ("removed", True),
                                    ("different_type", False), ("different_entries", True)):
                with self.subTest(case=case, secondary=secondary):
                    cmds.file(new=True, force=True)
                    cmds.file(paths["valid"], reference=True, namespace="wardrobe")
                    group = cmds.createNode("transform", name="character")
                    cmds.parent("wardrobe:customLabel", group)
                    self._create_display(group, entries="ClothesFallback", namespace="wardrobe")
                    root = cmds.createNode("joint", name="wardrobe:root", parent=group)
                    root = cmds.ls(root, long=True)[0]
                    display = cmds.ls("wardrobe:customLabel", long=True)[0]
                    self._skinned_outfit(root, "outfit")
                    reference_node = cmds.referenceQuery(display, referenceNode=True)
                    controller = mtou_controller.Controller()
                    try:
                        if secondary:
                            cmds.select(root, display, replace=True)
                            controller.set_secondary_object()
                            scene = controller._secondary_scene
                        else:
                            cmds.select(root, replace=True)
                            controller.set_role()
                            cmds.select(display, replace=True)
                            controller.set_display_controller()
                            scene = controller._scene
                        mtou_mayaapi.drain_deferred()
                        self.assertEqual("ClothesChosen", scene.snapshot().outfit)
                        revision = scene.snapshot().revision
                        reference_changed = mock.Mock(wraps=controller._on_reference_changed)
                        callback = om.MSceneMessage.addCallback(om.MSceneMessage.kAfterLoadReference,
                                                                reference_changed)
                        try:
                            cmds.file(paths[case], loadReference=reference_node)
                            modified = cmds.file(query=True, modified=True)
                            reference_changed.assert_called()
                            mtou_mayaapi.drain_deferred()
                        finally:
                            om.MMessage.removeCallback(callback)
                        self.assertEqual([display], cmds.ls(display, long=True))
                        self.assertEqual([root], cmds.ls(root, long=True))
                        self.assertIs(scene, controller._secondary_scene if secondary else controller._scene)
                        self.assertEqual(root, scene.snapshot().root)
                        self.assertEqual(revision, scene.snapshot().revision)
                        self.assertEqual(modified, cmds.file(query=True, modified=True))
                        if case == "valid":
                            self.assertEqual((display, "wardrobe"), scene.display_binding)
                            self.assertNotEqual("PREFERENCES_ROLE_MISSING", controller._last_diagnostic.get("code"))
                        else:
                            self.assertEqual((None, None), scene.display_binding)
                            self.assertEqual("outfit", scene.snapshot().outfit)
                            self.assertEqual("PREFERENCES_ROLE_MISSING", controller._last_diagnostic["code"])
                            self.assertIn(display + ".wardrobe", controller._last_diagnostic["details"])
                    finally:
                        controller.close()

    def test_role_and_display_selection_errors_have_chinese_recovery_and_raw_host_details(self):
        group, root, _ = self._create_character_group()
        mesh = self._skinned_outfit(root, "outfit")
        controller = mtou_controller.Controller()
        self.addCleanup(controller.close)
        for selection in ((), (group,), (group, root)):
            with self.subTest(root_selection=selection):
                cmds.select(selection, replace=True) if selection else cmds.select(clear=True)
                controller.set_role()
                diagnostic = controller._last_diagnostic
                self.assertEqual("INVALID_CHARACTER_ROOT", diagnostic["code"])
                self.assertIn("请只选中一个角色的变形根骨骼", diagnostic["solution"])
        cmds.select(clear=True)
        controller.set_secondary_object()
        self.assertEqual("INVALID_SECONDARY_ROOT", controller._last_diagnostic["code"])
        self.assertIn("副对象", controller._last_diagnostic["solution"])
        controller.set_display_controller()
        self.assertEqual("DISPLAY_ROOT_REQUIRED", controller._last_diagnostic["code"])
        with mock.patch.object(cmds, "ls", side_effect=RuntimeError("Maya plug read failed")):
            controller.set_role()
        diagnostic = controller._last_diagnostic
        self.assertEqual("ROLE_SETUP_FAILED", diagnostic["code"])
        self.assertIn("根骨骼", diagnostic["solution"])
        self.assertEqual("Maya plug read failed", diagnostic["details"])

        cmds.select(root, replace=True)
        controller.set_role()
        empty_display = cmds.createNode("transform", name="emptyDisplay", parent=group)
        light = cmds.createNode("pointLight", name="wrongDisplay", parent=group)
        for selection, code, guidance in (
                ((), "DISPLAY_SELECTION_REQUIRED", "请只选中一个 Display 控制器"),
                ((root, empty_display), "DISPLAY_SELECTION_REQUIRED", "请只选中一个 Display 控制器"),
                ((empty_display,), "DISPLAY_ENUM_MISSING", "带有 Clothes 选项"),
                ((light,), "INVALID_DISPLAY", "与根骨骼同命名空间"),
                ((mesh,), "INVALID_DISPLAY", "与根骨骼同命名空间")):
            with self.subTest(display_selection=selection):
                cmds.select(selection, replace=True) if selection else cmds.select(clear=True)
                controller.set_display_controller()
                diagnostic = controller._last_diagnostic
                self.assertEqual(code, diagnostic["code"])
                self.assertIn(guidance, diagnostic["solution"])

    def test_curve_manifest_and_bind_input_changes_increase_revision(self):
        root = cmds.joint(name="root")
        self._skinned_outfit(root, "outfit", "Smile")
        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        cmds.aliasAttr("outfitBS.Smile", remove=True)
        cmds.aliasAttr("Grin", "outfitBS.weight[0]")
        mtou_mayaapi.drain_deferred()
        self.assertEqual(("Grin",), scene.snapshot().curve_names)
        self.assertEqual(2, scene.snapshot().revision)
        previous_bind = scene.snapshot().bind_world_inputs
        matrix = list(cmds.getAttr(root + ".bindPose"))
        matrix[12] = 2.0
        cmds.setAttr(root + ".bindPose", *matrix, type="matrix")
        mtou_mayaapi.drain_deferred()
        self.assertNotEqual(previous_bind, scene.snapshot().bind_world_inputs)
        self.assertEqual(3, scene.snapshot().revision)

    def test_same_path_root_replacement_and_new_scene_invalidate_and_clean_observers(self):
        for action in ("replace_root", "new_scene"):
            with self.subTest(action=action):
                cmds.file(new=True, force=True)
                root = cmds.joint(name="root")
                self._skinned_outfit(root, "outfit")
                events = []
                scene = mtou_scene.CharacterScene.capture(root, on_event=events.append)
                try:
                    if action == "replace_root":
                        cmds.delete(root)
                        cmds.joint(name="root")
                    else:
                        cmds.file(new=True, force=True)
                    mtou_mayaapi.drain_deferred()
                    with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
                        scene.sample_world()
                    self.assertEqual("CHARACTER_ROOT_DESTROYED", caught.exception.code)
                    self.assertEqual(["character_invalidated"], [event.kind for event in events])
                    self.assertEqual([], scene._callback_ids + scene._input_callback_ids)
                finally:
                    scene.close()

    def test_duplicate_bone_action_selects_every_conflicting_dag_path(self):
        root = cmds.joint(name="duplicateRoot")
        left_parent = cmds.joint(name="leftHair")
        cmds.select(root)
        right_parent = cmds.joint(name="rightHair")
        cmds.select(left_parent)
        cmds.joint(name="duplicateTip")
        cmds.select(right_parent)
        cmds.joint(name="duplicateTip")
        paths = cmds.ls("duplicateTip", long=True, type="joint")

        class FakeScene(object):
            @staticmethod
            def snapshot():
                return mtou_scene.CharacterSnapshot(
                    1, "|duplicateRoot", "Clothes01", [], [], paths)

        controller = mtou_controller.Controller()
        controller._scene = FakeScene()
        controller.select_duplicate_bones()

        self.assertEqual(sorted(paths), sorted(cmds.ls(selection=True, long=True)))

    def test_captures_evaluated_joints_and_blendshape_alias(self):
        cmds.namespace(add="Hero")
        group = cmds.createNode("transform", name="Hero:Group")
        motion = cmds.createNode("transform", name="Hero:MotionSystem", parent=group)
        self._create_display(motion, namespace="Hero")
        root = cmds.joint(name="Hero:root", position=(1, 2, 3))
        cmds.parent(root, group)
        cmds.joint(name="Hero:spine", position=(1, 5, 3))
        base = cmds.polyCube(name="body")[0]
        target = cmds.duplicate(base, name="smileTarget")[0]
        blendshape = cmds.blendShape(target, base, name="faceBS")[0]
        cmds.aliasAttr("Smile", blendshape + ".weight[0]")
        cmds.skinCluster(root, base, name="bodySkin")
        cmds.setAttr(blendshape + ".Smile", 0.25)
        cmds.select(root, replace=True)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()
        frame = scene.sample_world()

        self.assertEqual((("root", -1), ("spine", 0)), snapshot.bones)
        self.assertEqual((1.0, 2.0, 3.0), values(frame)[0][0][12:15])
        self.assertEqual((1.0, 5.0, 3.0), values(frame)[0][1][12:15])
        self.assertEqual(("Smile",), snapshot.curve_names)
        self.assertEqual((0.25,), values(frame)[1])

    def test_bind_pose_is_independent_of_current_frame_and_covers_non_influence_joint(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        cmds.select(root, replace=True)
        cmds.joint(name="middle", position=(1, 5, 3))
        child = cmds.joint(name="child", position=(1, 8, 3))
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, child, mesh, name="bodySkin")
        cmds.setAttr(root + ".rotateZ", 30.0)
        cmds.setAttr(child + ".rotateX", 20.0)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()
        current = scene.sample_world()

        self.assertEqual((0.0, 0.0, 0.0), snapshot.bind_world_inputs[0][0][12:15])
        for actual, expected in zip(
                snapshot.bind_world_inputs[1][0][12:15], (1.0, 5.0, 3.0)):
            self.assertAlmostEqual(expected, actual)
        for actual, expected in zip(
                snapshot.bind_world_inputs[2][0][12:15], (1.0, 8.0, 3.0)):
            self.assertAlmostEqual(expected, actual)
        self.assertNotEqual(tuple(world for world, unused in snapshot.bind_world_inputs), values(current)[0])
        self.assertEqual("middle", snapshot.bones[1][0])

    def test_bind_and_evaluated_world_root_stay_in_centimetres_in_a_metre_scene(self):
        cmds.currentUnit(linear="m")
        group, root, unused_display = self._create_character_group()
        cmds.xform(group, worldSpace=True, translation=(1, 2, 3))
        cmds.select(root, replace=True)
        child = cmds.joint(name="child", relative=True, position=(0, 0.5, 0))
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, child, mesh)
        cmds.xform(group, worldSpace=True, translation=(4, 5, 6))

        def check_capture():
            with contextlib.closing(mtou_scene.CharacterScene.capture(root)) as scene:
                snapshot = scene.snapshot()
                evaluated = scene.sample_world()
                self.assertEqual((("root", -1), ("child", 0)), snapshot.bones)
                for transform, expected in (
                        (snapshot.bind_world_inputs[0][0], (100, 200, 300)),
                        (snapshot.bind_world_inputs[1][0], (100, 250, 300)),
                        (values(evaluated)[0][0], (400, 500, 600)),
                        (values(evaluated)[0][1], (400, 550, 600))):
                    for wanted, actual in zip(expected, transform[12:15]):
                        self.assertAlmostEqual(wanted, actual)

        check_capture()
        cmds.currentUnit(linear="cm")
        check_capture()

    def test_hidden_outfit_bone_reads_bind_matrix_from_dagpose(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        cmds.select(root, replace=True)
        cmds.joint(name="spine", position=(0, 5, 0))
        visible = cmds.polyCube(name="SM_C01_Clothes01")[0]
        cmds.skinCluster(root, visible, name="visibleSkin")
        cmds.select(root, replace=True)
        skirt = cmds.joint(name="skirt", position=(0, -2, 0))
        hidden = cmds.polyCube(name="SM_C01_Clothes02")[0]
        cmds.skinCluster(skirt, hidden, name="hiddenSkin")
        cmds.setAttr(hidden + ".visibility", False)
        cmds.setAttr(skirt + ".rotateZ", 45.0)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()
        current = scene.sample_world()

        bones = [name for name, _ in snapshot.bones]
        self.assertEqual(["root", "spine", "skirt"], bones)
        for actual, expected in zip(
                snapshot.bind_world_inputs[2][0][12:15], (0.0, -2.0, 0.0)):
            self.assertAlmostEqual(expected, actual)
        self.assertNotEqual(tuple(world for world, unused in snapshot.bind_world_inputs), values(current)[0])

    def test_conflicting_bind_matrices_resolve_to_joint_dagpose(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        cmds.select(root, replace=True)
        hand = cmds.joint(name="hand", position=(0, 5, 0))
        first_mesh = cmds.polyCube(name="firstBody")[0]
        second_mesh = cmds.polyCube(name="secondBody")[0]
        cmds.skinCluster(root, hand, first_mesh, name="firstSkin")
        cmds.setAttr(hand + ".rotateZ", 30.0)
        cmds.skinCluster(root, hand, second_mesh, name="secondSkin")

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()

        self.assertEqual(1, snapshot.bind_conflict_count)
        for actual, expected in zip(
                snapshot.bind_world_inputs[1][0], world_matrix(y=5)):
            self.assertAlmostEqual(expected, actual, places=5)

    def test_conflicting_bind_matrices_prefer_largest_skin_cluster_without_dagpose(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        cmds.select(root, replace=True)
        hand = cmds.joint(name="hand", position=(0, 5, 0))
        first_mesh = cmds.polyCube(name="firstBody")[0]
        second_mesh = cmds.polyCube(name="secondBody")[0]
        cmds.skinCluster(root, hand, first_mesh, name="aSmallSkin")
        cmds.setAttr(hand + ".rotateZ", 30.0)
        cmds.select(root, replace=True)
        cmds.joint(name="extra", position=(0, 1, 0))
        cmds.skinCluster(
            root, hand, "|Group|root|extra", second_mesh, name="bBigSkin")
        for pose in cmds.ls(type="dagPose"):
            cmds.delete(pose)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()

        self.assertEqual(1, snapshot.bind_conflict_count)
        self.assertAlmostEqual(
            0.5, snapshot.bind_world_inputs[1][0][1], places=4)

    def test_equal_size_conflicting_skin_clusters_without_dagpose_are_rejected(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        first_mesh = cmds.polyCube(name="firstBody")[0]
        second_mesh = cmds.polyCube(name="secondBody")[0]
        cmds.skinCluster(root, first_mesh, name="zFirstSkin")
        cmds.setAttr(root + ".translateX", 5.0)
        cmds.skinCluster(
            root, second_mesh, name="aSecondSkin", ignoreBindPose=True)
        for pose in cmds.ls(type="dagPose"):
            cmds.delete(pose)

        with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
            mtou_scene.CharacterScene.capture(root)

        self.assertEqual("BIND_POSE_INVALID", caught.exception.code)
        self.assertIn("equally ranked bind matrices", caught.exception.details)
        self.assertIn("aSecondSkin.bindPreMatrix[0]", caught.exception.details)
        self.assertIn("zFirstSkin.bindPreMatrix[0]", caught.exception.details)

    def test_non_finite_bindpre_matrix_is_rejected_before_inverse(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, mesh, name="bodySkin")
        original_matrix_attr = mtou_scene.matrix_attr

        def matrix_attr(plug):
            if ".bindPreMatrix[" in plug:
                values = [1.0, 0.0, 0.0, 0.0,
                          0.0, 1.0, 0.0, 0.0,
                          0.0, 0.0, 1.0, 0.0,
                          0.0, 0.0, 0.0, float("inf")]
                return mtou_mayaapi.om.MMatrix(values)
            return original_matrix_attr(plug)

        with patch_global("matrix_attr", side_effect=matrix_attr):
            with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
                mtou_scene.CharacterScene.capture(root)

        self.assertEqual("BIND_POSE_INVALID", caught.exception.code)
        self.assertIn("non-finite bind matrix", caught.exception.details)
        self.assertIn("bodySkin.bindPreMatrix[0]", caught.exception.details)

    def test_non_invertible_bindpre_matrix_is_rejected_before_inverse(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, mesh, name="bodySkin")
        original_matrix_attr = mtou_scene.matrix_attr

        def matrix_attr(plug):
            if ".bindPreMatrix[" in plug:
                return mtou_mayaapi.om.MMatrix([0.0] * 15 + [1.0])
            return original_matrix_attr(plug)

        with patch_global("matrix_attr", side_effect=matrix_attr):
            with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
                mtou_scene.CharacterScene.capture(root)

        self.assertEqual("BIND_POSE_INVALID", caught.exception.code)
        self.assertIn("non-invertible bind matrix", caught.exception.details)
        self.assertIn("bodySkin.bindPreMatrix[0]", caught.exception.details)

    def test_bind_capture_canonicalizes_roundoff_but_rejects_projective_input(self):
        _, root, _ = self._create_character_group()
        mesh = cmds.polyCube(name="body")[0]
        skin = cmds.skinCluster(root, mesh, name="bodySkin")[0]
        for pose in cmds.ls(type="dagPose"):
            cmds.delete(pose)
        plug = skin + ".bindPreMatrix[0]"
        affine = [0.75, 0.5, 0.05, -6.78e-20,
                  -0.5, 0.75, -0.05, -1.87e-19,
                  0.0, 0.0, 1.0, -2.12e-18,
                  17.75, 32.125, -5.25, 1.000000000000007]
        cmds.setAttr(plug, *affine, type="matrix")
        character = mtou_scene.CharacterScene.capture(root)
        try:
            snapshot = character.snapshot()
            world, captured_parent = snapshot.bind_world_inputs[0]
            self.assertEqual((0.0, 0.0, 0.0, 1.0), tuple(world[index] for index in (3, 7, 11, 15)))
            self.assertIsNone(captured_parent)
            canonical = list(affine)
            canonical[3], canonical[7], canonical[11], canonical[15] = 0.0, 0.0, 0.0, 1.0
            expected = tuple(mtou_mayaapi.om.MMatrix(canonical).inverse())
            for index in (0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14):
                self.assertAlmostEqual(expected[index], world[index], places=12)
        finally:
            character.close()

        affine[3] = 0.25
        cmds.setAttr(plug, *affine, type="matrix")
        with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
            mtou_scene.CharacterScene.capture(root)
        self.assertEqual("BIND_POSE_INVALID", caught.exception.code)
        self.assertIn("non-affine bind matrix", caught.exception.details)
        self.assertIn(plug, caught.exception.details)

    def test_ignore_bindpose_rebind_resolves_to_original_bind_pose(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        first_mesh = cmds.polyCube(name="firstBody")[0]
        second_mesh = cmds.polyCube(name="secondBody")[0]
        cmds.skinCluster(root, first_mesh, name="firstSkin")
        cmds.setAttr(root + ".translateX", 5.0)
        cmds.skinCluster(
            root, second_mesh, name="secondSkin", ignoreBindPose=True)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()

        self.assertEqual(1, snapshot.bind_conflict_count)
        for actual, expected in zip(
                snapshot.bind_world_inputs[0][0][12:15], (0.0, 0.0, 0.0)):
            self.assertAlmostEqual(expected, actual)

    def test_joint_added_after_bind_falls_back_to_capture_pose(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, mesh, name="bodySkin")
        cmds.select(root, replace=True)
        late = cmds.joint(name="addedAfterBind", position=(0, 5, 0))
        cmds.setAttr(late + ".rotateZ", 20.0)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()

        self.assertEqual("addedAfterBind", snapshot.bones[1][0])
        for actual, expected in zip(
                snapshot.bind_world_inputs[1][0][12:15], (0.0, 5.0, 0.0)):
            self.assertAlmostEqual(expected, actual)
        for actual, expected in zip(
                snapshot.bind_world_inputs[0][0][12:15], (0.0, 0.0, 0.0)):
            self.assertAlmostEqual(expected, actual)

    def test_late_joint_fallback_keeps_parent_bind_frame(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        cmds.select(root, replace=True)
        spine = cmds.joint(name="spine", position=(0, 5, 0))
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, spine, mesh, name="bodySkin")
        cmds.select(spine, replace=True)
        late = cmds.joint(name="slider", position=(1, 0, 0))
        cmds.setAttr(spine + ".rotateZ", 30.0)
        cmds.setAttr(late + ".rotateX", 10.0)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()

        # Keep the raw slider and parent pair from the evaluated capture, so
        # resolving the parent to its saved bind later does not alter that pair.
        self.assertEqual("slider", snapshot.bones[2][0])
        child_world, captured_parent = snapshot.bind_world_inputs[2]
        self.assertEqual(tuple(mtou_scene.dag_path(late).inclusiveMatrix()), child_world)
        self.assertEqual(tuple(mtou_scene.dag_path(spine).inclusiveMatrix()), captured_parent)
        self.assertNotEqual(snapshot.bind_world_inputs[1][0], captured_parent)

    def test_same_alias_on_multiple_mesh_parts_streams_one_curve(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        for suffix in ("Face", "Teeth"):
            base = cmds.polyCube(name="body" + suffix)[0]
            target = cmds.duplicate(base, name="smile" + suffix)[0]
            blendshape = cmds.blendShape(
                target, base, name="blendShape" + suffix
            )[0]
            cmds.aliasAttr("Smile", blendshape + ".weight[0]")
            cmds.skinCluster(root, base, name="skin" + suffix)
            cmds.setAttr(blendshape + ".Smile", 0.25)
        cmds.select(root, replace=True)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()
        frame = scene.sample_world()

        self.assertEqual(("Smile",), snapshot.curve_names)
        self.assertEqual((0.25,), values(frame)[1])

    def test_separately_named_head_part_publishes_its_own_blendshape(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        # A separated Head is its own visible skinned mesh of the same
        # character, so its BlendShapes join the one published manifest.
        body = cmds.polyCube(name="bodyMesh")[0]
        body_target = cmds.duplicate(body, name="smileBody")[0]
        body_blendshape = cmds.blendShape(
            body_target, body, name="blendShapeBody")[0]
        cmds.aliasAttr("Smile", body_blendshape + ".weight[0]")
        cmds.skinCluster(root, body, name="skinBody")
        cmds.setAttr(body_blendshape + ".Smile", 0.25)

        head = cmds.polyCube(name="headMesh")[0]
        cmds.setAttr(head + ".translateY", 12.0)
        head_target = cmds.duplicate(head, name="jawHead")[0]
        head_blendshape = cmds.blendShape(
            head_target, head, name="blendShapeHead")[0]
        cmds.aliasAttr("Jaw", head_blendshape + ".weight[0]")
        cmds.aliasAttr("Smile", head_blendshape + ".weight[1]")
        cmds.skinCluster(root, head, name="skinHead")
        cmds.setAttr(head_blendshape + ".Jaw", 0.75)
        cmds.setAttr(head_blendshape + ".Smile", 0.25)
        cmds.select(root, replace=True)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()
        frame = scene.sample_world()

        # The Head's own name is transmitted once, and the name both meshes
        # own is transmitted once for every mesh that owns it.
        self.assertEqual(("Smile", "Jaw"), snapshot.curve_names)
        self.assertEqual((0.25, 0.75), values(frame)[1])

    def test_same_alias_with_conflicting_values_is_rejected(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        for suffix, value in (("Face", 0.25), ("Teeth", 0.5)):
            base = cmds.polyCube(name="body" + suffix)[0]
            target = cmds.duplicate(base, name="smile" + suffix)[0]
            blendshape = cmds.blendShape(
                target, base, name="blendShape" + suffix
            )[0]
            cmds.aliasAttr("Smile", blendshape + ".weight[0]")
            cmds.skinCluster(root, base, name="skin" + suffix)
            cmds.setAttr(blendshape + ".Smile", value)
        cmds.select(root, replace=True)

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
            scene.sample_world()
        self.assertEqual("SAMPLING_FAILED", caught.exception.code)
        self.assertIn("conflicting values for BlendShape alias Smile", caught.exception.details)

    def test_streaming_session_uses_real_maya_callbacks_and_timer_cleanup(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, mesh)
        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        events = []

        class FakeWorker(object):
            instance = None

            def __init__(self, init_messages, hello_message=None, on_reply=None):
                # One init per object of the set; this session has one object.
                self.init_message = init_messages[0]
                self.init_count = len(init_messages)
                self.hello_message = hello_message
                self.stopped = False
                self.joined = None
                self.__class__.instance = self

            def start(self):
                pass

            def status(self):
                return ("connecting", "Connecting", None, None)

            def stop(self):
                self.stopped = True

            def join(self, timeout):
                self.joined = timeout

            def end_ordered(self, discard_pending=True):
                pass

        with patch_global("SenderWorker", FakeWorker):
            session = mtou_session.StreamingSession.start(scene, 24.0, events.append)
            session.change_rate(30.0)
            session.stop()
            session.stop()

        self.assertEqual(["stopped"], [event.kind for event in events])
        self.assertTrue(FakeWorker.instance.stopped)
        self.assertEqual(1.0, FakeWorker.instance.joined)
        self.assertEqual(mtou_config.PROTOCOL_VERSION,
                         FakeWorker.instance.init_message["version"])
        self.assertEqual("character", FakeWorker.instance.init_message["object_id"])
        self.assertEqual(["character"], FakeWorker.instance.init_message["set_objects"])
        self.assertEqual(1, FakeWorker.instance.init_count)
        self.assertEqual(mtou_config.PROTOCOL_VERSION,
                         FakeWorker.instance.hello_message["version"])
        self.assertEqual("cm", FakeWorker.instance.hello_message["scene"]["linear_unit"])
        self.assertEqual("animation", FakeWorker.instance.init_message["workflow"])
        self.assertTrue(FakeWorker.instance.init_message["blendshapes_enabled"])
        self.assertEqual(3, len(FakeWorker.instance.init_message["bones"][0]))

    @staticmethod
    def _send_restart_reply(peer, reply):
        peer.sendall(mtou_protocol.encode_message(reply))

    def _restart_peer_init(self, controller_session, peer, session_id, fresh=False):
        peer.settimeout(3)
        hello = mtou_protocol.recv_message(peer)
        self.assertEqual("hello", hello["type"])
        self._send_restart_reply(peer, {
            "type": "hello_ack", "pose_contract": "world_matrix_v1", "version": mtou_config.PROTOCOL_VERSION,
            "session_id": session_id, "source_instance_id": "source",
            "capabilities": dict(mtou_protocol.DEFAULT_CAPABILITIES), "targets": [],
            "space": level_world(),
        })
        if fresh:
            deadline = time.monotonic() + 3
            while controller_session.hello_reply is None:
                self.assertLess(time.monotonic(), deadline)
                threading.Event().wait(0.005)
            controller_session.poll_connection()
            mtou_mayaapi.drain_deferred()
        return hello, mtou_protocol.recv_message(peer)

    def _ready_restart_peer(self, active, peer, session_id, init, missing_in_unreal=(),
                            secondary_init=None):
        init_rows = (init,) if secondary_init is None else (init, secondary_init)
        for row in init_rows:
            self._send_restart_reply(peer, {
                "type": "ready", "revision": row["revision"], "workflow": row["workflow"],
                "session_id": session_id, "target_instance_id": row["object_id"] + "-target",
                "object_id": row["object_id"], "set_revision": 1, "space_revision": 1,
                "missing_in_unreal": list(missing_in_unreal), "missing_in_maya": [],
                "bone_name_remaps": [], "target_morph_count": 0, "accepted_morph_count": 0,
            })
        deadline = time.monotonic() + 3
        while not active.is_ready:
            self.assertLess(time.monotonic(), deadline)
            threading.Event().wait(0.005)

    def _restart_listener(self):
        listener = socket.socket()
        self.addCleanup(listener.close)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(3)
        return listener

    def test_workflow_and_evaluated_outfit_restart_once_on_a_fresh_tcp(self):
        unused_group, root, unused_display = self._create_character_group()
        body = cmds.polyCube(name="body")[0]
        garment = cmds.polyCube(name="coat")[0]
        cmds.skinCluster(root, body)
        cmds.skinCluster(root, garment)
        cmds.setAttr(garment + ".visibility", False)
        controller = mtou_controller.Controller()
        character = controller._capture_scene(root)
        controller._set_connected = mock.Mock()
        controller._notify_diagnostic = mock.Mock()
        controller._show_warning = mock.Mock()
        self.addCleanup(controller.close)
        listener = self._restart_listener()
        with mock.patch.multiple(mtou_config, HOST="127.0.0.1", PORT=listener.getsockname()[1]):
            controller.connect()
            old_session = controller._session
            with listener.accept()[0] as old_peer:
                old_hello, init = self._restart_peer_init(old_session, old_peer, 19)
                self._ready_restart_peer(old_session, old_peer, 19, init)
                old_session._sample_and_submit(force=True)
                self.assertEqual("realtime_pose", outgoing_type(recv_outgoing(old_peer)))

                controller.set_workflow(mtou_config.WORKFLOW_MODEL)
                cmds.setAttr(body + ".visibility", False)
                cmds.setAttr(garment + ".visibility", True)
                mtou_mayaapi.drain_deferred()

                while True:
                    message = mtou_protocol.recv_message(old_peer)
                    self.assertIn(message["type"], ("restart_request", "restart_prepared"))
                    if (message["type"] == "restart_prepared"
                            and message["source_revision"] == controller._input_revision):
                        break
                self._send_restart_reply(old_peer, {
                    "type": "restart_state", "session_id": 19, "state": "permitted",
                    "restart_token": "permission", "code": "", "detail": "",
                })
                self.assertEqual(b"", old_peer.recv(1))

            old_session.poll_connection()
            mtou_mayaapi.drain_deferred()
            fresh = controller._session
            self.assertIsNotNone(fresh)
            self.assertIsNot(fresh, old_session)
            with listener.accept()[0] as new_peer:
                new_hello, new_init = self._restart_peer_init(fresh, new_peer, 20, fresh=True)
                self.assertNotIn("restart_token", old_hello)
                self.assertEqual("permission", new_hello["restart_token"])
                self.assertEqual(old_hello["maya_subject_id"], new_hello["maya_subject_id"])
                self.assertIs(character, controller._scene)
                self.assertEqual(("|coat",), character.snapshot().mesh_paths)
                self.assertGreater(new_init["revision"], init["revision"])
                self.assertEqual("model", new_init["workflow"])
                self._ready_restart_peer(fresh, new_peer, 20, new_init, ["MayaOnly"])
                fresh._sample_and_submit(force=True)
                self.assertEqual("realtime_pose", outgoing_type(recv_outgoing(new_peer)))
                self.assertIsNone(controller._restart)
                self.assertEqual("BLENDSHAPE_MISMATCH", controller._last_diagnostic["code"])
                controller._show_warning.assert_not_called()
                controller._notify_diagnostic.assert_not_called()

    def _assert_live_sample_starts_restart(self, edited_mesh):
        root = cmds.createNode("joint", name="bodyRoot")
        secondary_root = cmds.createNode("joint", name="coatRoot")
        self._skinned_outfit(root, "body", "Smile")
        self._skinned_outfit(secondary_root, "coat", "Smile")
        controller = mtou_controller.Controller()
        body = controller._capture_scene(root)
        controller._set_connected = mock.Mock()
        controller._notify_diagnostic = mock.Mock()
        self.addCleanup(controller.close)
        cmds.select(secondary_root, replace=True)
        controller.set_secondary_object()
        coat = controller._secondary_scene
        self.assertIsNotNone(coat)
        scene = {"body": body, "coat": coat}[edited_mesh]
        listener = self._restart_listener()

        with mock.patch.multiple(mtou_config, HOST="127.0.0.1", PORT=listener.getsockname()[1]):
            controller.connect()
            active = controller._session
            self.assertIsNotNone(active)
            with listener.accept()[0] as peer:
                unused_hello, init = self._restart_peer_init(active, peer, 19)
                secondary_init = mtou_protocol.recv_message(peer)
                self.assertEqual("secondary", secondary_init["object_id"])
                self._ready_restart_peer(active, peer, 19, init, secondary_init=secondary_init)
                active._sample_and_submit(force=True)
                self.assertEqual("realtime_pose", outgoing_type(recv_outgoing(peer)))

                deformer = edited_mesh + "BS"
                cmds.aliasAttr(deformer + ".Smile", remove=True)
                cmds.aliasAttr("Grin", deformer + ".weight[0]")
                self.assertEqual(("Smile",), scene.snapshot().curve_names)

                # Run the live timer's sampling path before mayapy drains the
                # deferred refresh queued by the alias edit.
                active._sample_and_submit(force=True)
                self.assertEqual(2, scene.snapshot().revision)
                self.assertEqual(("Grin",), scene.snapshot().curve_names)
                self.assertTrue(active.poll_connection(),
                                getattr(active._terminal_event, "diagnostic", None))
                self.assertTrue(active.restarting)
                self.assertFalse(active.is_ready)

                input_revision = controller._input_revision
                mtou_mayaapi.drain_deferred()
                self.assertIs(active, controller._session)
                self.assertEqual(input_revision, controller._input_revision)
                for kind in ("restart_request", "restart_prepared"):
                    message = mtou_protocol.recv_message(peer)
                    self.assertEqual((kind, input_revision),
                                     (message["type"], message["source_revision"]))
                controller._notify_diagnostic.assert_not_called()

    def test_primary_live_sample_starts_restart_before_deferred_refresh(self):
        self._assert_live_sample_starts_restart("body")

    def test_secondary_live_sample_starts_restart_before_deferred_refresh(self):
        self._assert_live_sample_starts_restart("coat")

    def test_restart_deadline_closes_tcp_with_maya_main_thread_blocked(self):
        unused_group, root, unused_display = self._create_character_group()
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, mesh)
        controller = mtou_controller.Controller()
        controller._capture_scene(root)
        controller._set_connected = mock.Mock()
        controller._notify_diagnostic = mock.Mock()
        self.addCleanup(controller.close)
        listener = self._restart_listener()
        with mock.patch.multiple(mtou_config, HOST="127.0.0.1", PORT=listener.getsockname()[1]), \
                mock.patch.object(mtou_session, "RESTART_COORDINATION_SECONDS", 0.3):
            controller.connect()
            active = controller._session
            self.assertIsNotNone(active)
            with listener.accept()[0] as peer:
                unused_hello, init = self._restart_peer_init(active, peer, 19)
                self._ready_restart_peer(active, peer, 19, init)
                active._sample_and_submit(force=True)
                controller._cached_playback.enter()
                while outgoing_type(recv_outgoing(peer)) != "cache_enter":
                    pass
                peer.sendall(mtou_protocol.encode_message({
                    "type": "restart_state", "session_id": 19, "state": "ending",
                    "code": "", "detail": "UE changed its composition",
                }))
                # Maya's host thread stays in a blocking read. It never drains
                # deferred work, samples the scene, or gives up the cache lease.
                reply = mtou_protocol.recv_message(peer)
                self.assertEqual(("restart_cancel", "RESTART_TIMEOUT"),
                                 (reply["type"], reply["code"]))
                self.assertEqual(b"", peer.recv(1))
                self.assertTrue(active.time_control.cache_holds_connection())

                active.poll_connection()
                mtou_mayaapi.drain_deferred()
                self.assertIsNone(controller._session)
                self.assertIsNone(controller._restart)
                self.assertIsNone(controller._cached_playback)
                self.assertFalse(active.time_control.cache_holds_connection())
                self.assertEqual("RESTART_TIMEOUT", controller._last_diagnostic["code"])
                controller._notify_diagnostic.assert_not_called()

    def test_termination_from_a_worker_thread_is_delivered_without_an_idle_loop(self):
        # mayapy never runs maya.utils.executeDeferred work; batch mode queues
        # it for the host loop instead, which drains it on the main thread.
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, mesh)
        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        events = []

        class FakeWorker(object):
            def __init__(self, init_message, hello_message=None, on_reply=None):
                pass

            def start(self):
                pass

            def status(self):
                return ("connecting", "Connecting", None, None)

            def stop(self):
                pass

            def join(self, timeout):
                pass

            def end_ordered(self, discard_pending=True):
                pass

        with patch_global("SenderWorker", FakeWorker):
            session = mtou_session.StreamingSession.start(scene, 24.0, events.append)
            self.addCleanup(session.stop)
            main_thread = threading.get_ident()
            ran_on = []
            mtou_mayaapi.run_deferred(
                lambda: ran_on.append(threading.get_ident()), cmds.evalDeferred)
            self.assertEqual([], ran_on)
            self.assertEqual(1, mtou_mayaapi.drain_deferred())
            self.assertEqual([main_thread], ran_on)

            worker = threading.Thread(target=lambda: session._request_failure(
                mtou_diagnostics.make_diagnostic(
                    "STREAM_INTERRUPTED", "connection lost"), False))
            worker.start()
            worker.join()
            self.assertEqual([], [event.kind for event in events])
            self.assertEqual(1, mtou_mayaapi.drain_deferred())

        self.assertEqual(["failed"], [event.kind for event in events])
        self.assertEqual(0, mtou_mayaapi.drain_deferred())

    def test_cached_capture_uses_real_playback_range_and_restores_after_cancel(self):
        cmds.playbackOptions(min=10, max=12)
        cmds.currentTime(11, edit=True)
        playing = {"value": True}

        def play(**kwargs):
            if "state" in kwargs:
                playing["value"] = bool(kwargs["state"])

        with patch_global("maya_is_playing", side_effect=lambda: playing["value"]), \
                mock.patch.object(mtou_mayaapi.cmds, "play", side_effect=play):
            timeline = mtou_timeline.MayaTimeline()
            self.assertTrue(timeline.is_playing())
            original_frame = timeline.current_frame()
            snapshot = mtou_scene.CharacterSnapshot(
                1, "|root", "Clothes01", [("root", -1)], [],
                bind_world_inputs=[(world_matrix(), None)])

            class FakeScene(object):
                @staticmethod
                def snapshot():
                    return snapshot

                @staticmethod
                def sample_world():
                    value = float(cmds.currentTime(query=True))
                    return pose_sample(1, (world_matrix(value),))

            class FakeStream(object):
                is_ready = True
                revision = 1

                def __init__(self):
                    self.resumed = 0
                    self.time_control = timecontrol.TimeControl(
                        resume=self._resume)

                def _resume(self):
                    self.resumed += 1

                def submit_cached(self, message):
                    if message["type"] == "cache_clear":
                        mtou_session.route_reply(
                            {"type": "cache_cleared", "upload_id": 0, "play_id": 0,
                             "clear_id": message["clear_id"]}, self.time_control)

            stream = FakeStream()
            progress = []

            class FakeTimer(object):
                def __init__(self):
                    self.callbacks = {}
                    self.next_id = 1
                    self.removed = []

                def addTimerCallback(self, unused_interval, callback):
                    timer_id = self.next_id
                    self.next_id += 1
                    self.callbacks[timer_id] = callback
                    return timer_id

                def removeCallback(self, timer_id):
                    self.removed.append(timer_id)
                    self.callbacks.pop(timer_id, None)

                def fire(self):
                    for callback in list(self.callbacks.values()):
                        callback()

            timer = FakeTimer()
            holder = {}

            def on_change(view):
                if view.state == mtou_cache.CachedPlayback.CAPTURING and view.current:
                    progress.append((view.current, view.total))
                    if view.current == 2:
                        holder["cached"].cancel_capture()

            with tempfile.TemporaryDirectory() as directory:
                cached = mtou_cache.CachedPlayback(
                    FakeScene(), stream, on_change=on_change, timeline=timeline,
                    temp_dir=directory,
                    disk_usage=lambda unused: (1, 1, 1 << 40), timer_api=timer)
                holder["cached"] = cached
                cached.enter()
                cached.capture(lambda unused_size, unused_frames: True)
                while cached.view.state in (cached.CAPTURING, cached.CLEARING):
                    timer.fire()
                self.assertEqual([(1, 3), (2, 3)], progress)
                self.assertFalse(timeline.is_playing())
                self.assertEqual(original_frame, timeline.current_frame())
                self.assertEqual(1, stream.resumed)
                self.assertIsNone(cached.view.cache_summary)
                self.assertEqual(mtou_cache.CachedPlayback.REALTIME, cached.view.state)
                self.assertEqual({}, timer.callbacks)
                cached.discard()
            self.assertFalse(playing["value"])


    def test_playback_state_query_uses_maya_host_state_without_editing_scene(self):
        current_time = cmds.currentTime(query=True)
        with mock.patch.object(mtou_mayaapi.cmds, "play", return_value=True) as play:
            self.assertTrue(mtou_timeline.maya_is_playing())
        play.assert_called_once_with(query=True, state=True)
        self.assertEqual(current_time, cmds.currentTime(query=True))

    def test_structural_chain_preserves_world_matrices_and_bind_parents(self):
        group, root, unused_display = self._create_character_group()
        del group, unused_display
        mid = cmds.createNode("transform", name="mid_grp", parent=root)
        cmds.setAttr(mid + ".translate", 1.0, 2.0, 3.0)
        cmds.setAttr(mid + ".rotate", 10.0, 20.0, 30.0)
        cmds.setAttr(mid + ".scale", 1.5, 2.0, 0.5)
        mid2 = cmds.createNode("transform", name="mid2_grp", parent=mid)
        cmds.setAttr(mid2 + ".translate", -2.0, 0.5, 4.0)
        cmds.setAttr(mid2 + ".rotate", -15.0, 45.0, 5.0)
        cmds.setAttr(mid2 + ".scale", 0.8, 1.2, 1.0)
        cmds.select(mid2, replace=True)
        tip = cmds.joint(name="tip", position=(4.0, 5.0, 6.0))
        unrelated = cmds.createNode("transform", name="unrelated_grp", parent=root)
        cmds.createNode("transform", name="geo_grp", parent=unrelated)
        mesh = cmds.polyCube(name="body")[0]
        cmds.skinCluster(root, tip, mesh, name="bodySkin")

        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()
        frame = scene.sample_world()

        self.assertEqual(
            (("root", -1), ("mid_grp", 0), ("mid2_grp", 1), ("tip", 2)),
            snapshot.bones)
        worlds = values(frame)[0]
        self.assertEqual(4, len(worlds))
        self.assertEqual(4, len(snapshot.bind_world_inputs))
        for index, bone in enumerate(scene._subject["bones"]):
            self.assertEqual(tuple(bone["dag_path"].inclusiveMatrix()), worlds[index])
        for index in (1, 2):
            self.assertEqual((worlds[index], worlds[index - 1]), snapshot.bind_world_inputs[index])

    def test_published_raw_matrices_match_maya_bind_and_animated_worlds(self):
        group, root, unused = self._create_character_group()
        mid = cmds.createNode("transform", name="offset", parent=root)
        inner = cmds.createNode("transform", name="inner", parent=mid)
        cmds.select(inner)
        tip = cmds.joint(name="tip")
        cmds.setAttr(tip + ".segmentScaleCompensate", False)
        for node, t, r, scale in (
                (root, (2, 3, 4), (10, -20, 15), (1.1, 1.2, 0.9)),
                (mid, (1, 2, 3), (15, 25, 35), (1.5, 2, 0.5)),
                (inner, (-2, 1, 4), (-20, 10, 5), (0.8, 1.2, 1.1)),
                (tip, (4, 5, 6), (8, 12, -15), (1, 1, 1))):
            cmds.setAttr(node + ".translate", *t)
            cmds.setAttr(node + ".rotate", *r)
            cmds.setAttr(node + ".scale", *scale)
        mesh = cmds.polyCube()[0]
        cmds.skinCluster(root, tip, mesh)
        scene = mtou_scene.CharacterScene.capture(root)
        self.addCleanup(scene.close)
        snapshot = scene.snapshot()
        paths = [bone["path"] for bone in scene._subject["bones"]]
        bind_worlds = [cmds.xform(path, q=True, ws=True, matrix=True) for path in paths]
        cmds.setAttr(mid + ".rotate", -35, 12, 21)
        cmds.setAttr(inner + ".translate", 3, -1, 8)
        cmds.setAttr(tip + ".rotate", 30, -10, 45)
        current_worlds = [cmds.xform(path, q=True, ws=True, matrix=True) for path in paths]
        for label, transforms, expected in (
                ("bind", tuple(world for world, unused in snapshot.bind_world_inputs), bind_worlds),
                ("animated", values(scene.sample_world())[0], current_worlds)):
            for path, actual, wanted in zip(paths, transforms, expected):
                with self.subTest(pose=label, path=path):
                    self.assertLess(max(abs(a - b) for a, b in zip(actual, wanted)), 1.e-6)

    def test_capture_subject_isolates_second_character(self):
        first_group = cmds.createNode("transform", name="CharA")
        cmds.select(clear=True)
        first_root = cmds.joint(name="rootA", position=(0, 0, 0))
        cmds.parent(first_root, first_group)
        first_root = cmds.ls(first_root, long=True)[0]
        first_mid = cmds.createNode(
            "transform", name="grpA", parent=first_root)
        first_mid = cmds.ls(first_mid, long=True)[0]
        cmds.select(first_mid, replace=True)
        first_tip = cmds.joint(name="tipA", position=(0, 5, 0))
        first_tip = cmds.ls(first_tip, long=True)[0]
        first_mesh = cmds.polyCube(name="bodyA")[0]
        cmds.skinCluster(first_root, first_tip, first_mesh, name="skinA")
        second_group = cmds.createNode("transform", name="CharB")
        cmds.select(clear=True)
        second_root = cmds.joint(name="rootB", position=(10, 0, 0))
        cmds.parent(second_root, second_group)
        second_root = cmds.ls(second_root, long=True)[0]
        second_mid = cmds.createNode(
            "transform", name="grpB", parent=second_root)
        second_mid = cmds.ls(second_mid, long=True)[0]
        cmds.select(second_mid, replace=True)
        second_tip = cmds.joint(name="tipB", position=(10, 5, 0))
        second_tip = cmds.ls(second_tip, long=True)[0]
        second_mesh = cmds.polyCube(name="bodyB")[0]
        cmds.skinCluster(second_root, second_tip, second_mesh, name="skinB")

        first = mtou_scene.capture_subject(first_root)
        second = mtou_scene.capture_subject(second_root)

        self.assertEqual(
            [first_root, first_mid, first_tip],
            [bone["path"] for bone in first["bones"]])
        self.assertEqual(
            [second_root, second_mid, second_tip],
            [bone["path"] for bone in second["bones"]])

    # ------------------------------------------------- linkage scene safety
    def _linkage_host(self):
        from mtou_livelink import link_host

        return link_host.MayaLinkageHost(None, ["character"])

    # Each evaluation mode keeps a different part of the last evaluated pose
    # until the scene is evaluated again: DG mode the bones, the Evaluation
    # Manager modes the Morph weights. A stale sample is certain in every mode.
    def test_linkage_samples_the_pose_of_the_applied_frame_in_dg_mode(self):
        self._assert_linkage_samples_the_applied_frame("off")

    def test_linkage_samples_the_pose_of_the_applied_frame_in_serial_mode(self):
        self._assert_linkage_samples_the_applied_frame("serial")

    def test_linkage_samples_the_pose_of_the_applied_frame_in_parallel_mode(self):
        self._assert_linkage_samples_the_applied_frame("parallel")

    def _assert_linkage_samples_the_applied_frame(self, evaluation_mode):
        import test_mtou_camera as payloads
        from mtou_livelink import link_host

        group, root, unused_display = self._create_character_group()
        del unused_display
        base = cmds.polyCube(name="body")[0]
        target = cmds.duplicate(base, name="blinkTarget")[0]
        blendshape = cmds.blendShape(target, base, name="faceBS")[0]
        cmds.aliasAttr("Blink", blendshape + ".weight[0]")
        cmds.skinCluster(root, base, name="bodySkin")
        for plug, values in ((blendshape + ".Blink", (0.0, 1.0)),
                             (root + ".translateX", (0.0, 10.0))):
            for frame, value in zip((0, 100), values):
                cmds.setKeyframe(plug, time=frame, value=value,
                                 inTangentType="linear", outTangentType="linear")
        mode = cmds.evaluationManager(query=True, mode=True)[0]
        self.addCleanup(cmds.evaluationManager, mode=mode)
        cmds.evaluationManager(mode=evaluation_mode)
        self.assertEqual(evaluation_mode,
                         cmds.evaluationManager(query=True, mode=True)[0])
        cmds.currentTime(0, edit=True)
        scene = mtou_scene.CharacterScene.capture(cmds.ls(root, long=True)[0])
        self.addCleanup(scene.close)
        scene.sample_world()
        host = link_host.MayaLinkageHost(scene, ["character"])
        host.set_origin_frame(0.0)
        self.addCleanup(lambda: cmds.objExists(mtou_config.LINK_CAMERA_NAME)
                        and cmds.delete(mtou_config.LINK_CAMERA_NAME))
        for frame, weight, translate_x in ((50.0, 0.5, 5.0), (100.0, 1.0, 10.0)):
            applied, unused_readback, rate = host.apply_target(
                {"display_frame": frame, "playback_range": {"start": 0, "end": 100},
                 "display_rate": {"numerator": 24, "denominator": 1}},
                payloads.camera_payload(), payloads.gate_payload())
            self.assertEqual(frame, applied["maya_frame"])
            row = host.sample_group(["character"])[0]
            matrices, weights = pose_wire.pose_values(row)
            self.assertEqual(24.0, rate)
            self.assertAlmostEqual(weight, weights[0], places=5)
            self.assertAlmostEqual(translate_x, matrices[0][12], places=4)

    def _foreign_scene_file(self):
        """A saved scene with its own MtoU_LinkCamera, gate and frame."""
        folder = tempfile.mkdtemp(prefix="mtou-linkage-scene-")
        self.addCleanup(lambda: __import__("shutil").rmtree(folder, ignore_errors=True))
        path = str(pathlib.Path(folder) / "foreign.ma")
        cmds.file(new=True, force=True)
        self._create_foreign_state()
        cmds.file(rename=path)
        cmds.file(save=True, type="mayaAscii", force=True)
        return path

    def _create_foreign_state(self):
        transform = cmds.createNode("transform", name=mtou_config.LINK_CAMERA_NAME)
        cmds.createNode("camera", name=mtou_config.LINK_CAMERA_NAME + "Shape",
                        parent=transform)
        cmds.setAttr("defaultResolution.width", 2048)
        cmds.playbackOptions(minTime=1, maxTime=100)
        cmds.currentTime(48)

    def _assert_foreign_state_kept(self):
        self.assertTrue(cmds.objExists(mtou_config.LINK_CAMERA_NAME))
        self.assertEqual(2048, cmds.getAttr("defaultResolution.width"))
        self.assertEqual(48.0, cmds.currentTime(query=True))

    def _start_linkage_state(self, host):
        cmds.setAttr("defaultResolution.width", 960)
        cmds.currentTime(1)
        state = host.capture_state()
        # The tool camera exists, as after the first applied target.
        host._camera_adapter()._ensure_camera()
        cmds.setAttr("defaultResolution.width", 1280)
        return state

    def test_linkage_restore_reports_a_locked_camera_it_cannot_delete(self):
        host = self._linkage_host()
        state = self._start_linkage_state(host)
        camera_node = mtou_config.LINK_CAMERA_NAME
        cmds.lockNode(camera_node, lock=True)
        self.addCleanup(lambda: cmds.objExists(camera_node)
                        and cmds.lockNode(camera_node, lock=False))
        residual = host.restore_state(state)
        self.assertTrue(any(entry.startswith("camera:") and camera_node in entry
                            for entry in residual), residual)
        # The other resources are still restored.
        self.assertEqual(960, cmds.getAttr("defaultResolution.width"))

    def test_linkage_restore_writes_nothing_into_an_opened_scene(self):
        path = self._foreign_scene_file()
        cmds.file(new=True, force=True)
        host = self._linkage_host()
        state = self._start_linkage_state(host)
        cmds.file(path, open=True, force=True)
        residual = host.restore_state(state)
        self.assertEqual(1, len(residual))
        self.assertTrue(residual[0].startswith("scene:"))
        self._assert_foreign_state_kept()

    def test_linkage_restore_writes_nothing_into_a_new_scene(self):
        host = self._linkage_host()
        state = self._start_linkage_state(host)
        cmds.file(new=True, force=True)
        self._create_foreign_state()
        residual = host.restore_state(state)
        self.assertTrue(residual and residual[0].startswith("scene:"))
        self._assert_foreign_state_kept()

    def test_linkage_refuses_locked_or_driven_inputs_and_restores_every_resource(self):
        # Real camera, gate and timeline: a locked or driven input is refused
        # before anything is written; a target that applies is undone by the
        # restore (time, playback range, gate, undo state, tool camera).
        import test_mtou_camera as payloads
        from mtou_livelink import link_camera as mtou_camera
        host = self._linkage_host()
        cmds.playbackOptions(minTime=10, maxTime=90)
        cmds.currentTime(37)
        cmds.setAttr("defaultResolution.width", 1024)
        cmds.setAttr("defaultResolution.height", 768)
        undo_before = cmds.undoInfo(query=True, state=True)
        self.addCleanup(lambda: cmds.objExists(mtou_config.LINK_CAMERA_NAME)
                        and cmds.delete(mtou_config.LINK_CAMERA_NAME))
        state = host.capture_state()
        host.set_origin_frame(37.0)
        time_payload = {"display_frame": 12.0, "playback_range": {"start": 0, "end": 100},
                        "display_rate": {"numerator": 24, "denominator": 1}}

        def assert_refused(category):
            with self.assertRaises(mtou_camera.CameraSyncRefused) as caught:
                host.apply_target(time_payload, payloads.camera_payload(),
                                  payloads.gate_payload())
            self.assertEqual(category, caught.exception.category)
            self.assertEqual(37.0, cmds.currentTime(query=True))
            self.assertEqual(1024, cmds.getAttr("defaultResolution.width"))
            self.assertEqual(768, cmds.getAttr("defaultResolution.height"))

        cmds.setAttr("defaultResolution.width", lock=True)
        assert_refused(mtou_camera.CATEGORY_LOCKED_ATTRIBUTE)
        self.assertFalse(cmds.objExists(mtou_config.LINK_CAMERA_NAME))
        cmds.setAttr("defaultResolution.width", lock=False)

        driver = cmds.expression(
            string="defaultResolution.deviceAspectRatio = 1.5;", name="gateDriver")
        assert_refused(mtou_camera.CATEGORY_CAMERA_INPUT_DRIVEN)
        cmds.delete(driver)

        applied, unused_readback, rate = host.apply_target(
            time_payload, payloads.camera_payload(), payloads.gate_payload())
        self.assertEqual(49.0, applied["maya_frame"])
        self.assertEqual(49.0, cmds.currentTime(query=True))
        self.assertEqual(1920, cmds.getAttr("defaultResolution.width"))
        self.assertTrue(cmds.objExists(mtou_config.LINK_CAMERA_NAME))

        self.assertEqual([], host.restore_state(state))
        self.assertEqual(37.0, cmds.currentTime(query=True))
        self.assertEqual((10.0, 90.0), (cmds.playbackOptions(query=True, minTime=True),
                                        cmds.playbackOptions(query=True, maxTime=True)))
        self.assertEqual(1024, cmds.getAttr("defaultResolution.width"))
        self.assertEqual(768, cmds.getAttr("defaultResolution.height"))
        self.assertEqual(undo_before, cmds.undoInfo(query=True, state=True))
        self.assertFalse(cmds.objExists(mtou_config.LINK_CAMERA_NAME))

        # A camera of the tool's name the scene owns, with a locked focal
        # length, is refused and kept exactly as it was.
        transform, shape = self._camera(mtou_config.LINK_CAMERA_NAME, 35.0, 4.0)
        cmds.setAttr(shape + ".focalLength", lock=True)
        host = self._linkage_host()
        state = host.capture_state()
        host.set_origin_frame(37.0)
        assert_refused(mtou_camera.CATEGORY_LOCKED_ATTRIBUTE)
        self.assertEqual((35.0, 4.0), self._camera_values(transform))
        self.assertEqual([], host.restore_state(state))
        self.assertEqual((35.0, 4.0), self._camera_values(transform))

    def test_linkage_restores_the_whole_gate_once_and_skips_a_locked_unchanged_plug(self):
        # The camera adapter alone captures and restores the resolution gate:
        # all four attributes return to their pre-linkage values, and a plug the
        # user locked that still holds its value is not a residual.
        import test_mtou_camera as payloads

        gate_plugs = ("width", "height", "pixelAspect", "deviceAspectRatio")

        def gate():
            return tuple(round(cmds.getAttr("defaultResolution." + name), 6)
                         for name in gate_plugs)

        cmds.setAttr("defaultResolution.width", 1024)
        cmds.setAttr("defaultResolution.height", 768)
        cmds.setAttr("defaultResolution.pixelAspect", 1.1)
        cmds.setAttr("defaultResolution.deviceAspectRatio", 1024 * 1.1 / 768)
        before = gate()
        self.addCleanup(lambda: cmds.objExists(mtou_config.LINK_CAMERA_NAME)
                        and cmds.delete(mtou_config.LINK_CAMERA_NAME))
        time_payload = {"display_frame": 12.0, "playback_range": {"start": 0, "end": 100},
                        "display_rate": {"numerator": 24, "denominator": 1}}
        host = self._linkage_host()
        state = host.capture_state()
        self.assertNotIn("gate", state)
        host.apply_target(time_payload, payloads.camera_payload(),
                          payloads.gate_payload())
        self.assertNotEqual(before, gate())
        self.assertEqual([], host.restore_state(state))
        self.assertEqual(before, gate())

        # Locked before entering and never written: restoring reports nothing.
        host = self._linkage_host()
        state = host.capture_state()
        cmds.setAttr("defaultResolution.width", lock=True)
        self.addCleanup(lambda: cmds.setAttr("defaultResolution.width", lock=False))
        self.assertEqual([], host.restore_state(state))
        self.assertEqual(before, gate())

    def _camera(self, name, focal, x):
        transform = cmds.createNode("transform", name=name)
        shape = cmds.createNode("camera", name=name + "Shape", parent=transform)
        cmds.setAttr(shape + ".focalLength", focal)
        cmds.setAttr(transform + ".translateX", x)
        return transform, shape

    def _camera_values(self, transform):
        shape = cmds.listRelatives(transform, shapes=True, type="camera", fullPath=True)[0]
        return (round(cmds.getAttr(shape + ".focalLength"), 3),
                round(cmds.getAttr(transform + ".translateX"), 3))

    def test_borrowed_camera_restore_follows_a_rename(self):
        from mtou_livelink import link_camera as mtou_camera

        name = mtou_config.LINK_CAMERA_NAME
        self._camera(name, 35.0, 0.0)
        link = mtou_camera.LinkCamera()
        snapshot = link.capture_state()
        cmds.rename(name, "BorrowedRenamed")
        renamed = "BorrowedRenamed"
        cmds.setAttr(cmds.listRelatives(renamed, shapes=True, fullPath=True)[0]
                     + ".focalLength", 50.0)
        cmds.setAttr(renamed + ".translateX", 20.0)
        # Another camera now carries the old name.
        self._camera(name, 85.0, 100.0)
        residual = link.restore_state(snapshot)
        self.assertEqual([], residual)
        self.assertEqual((85.0, 100.0), self._camera_values(name))
        self.assertEqual((35.0, 0.0), self._camera_values(renamed))

    def test_borrowed_camera_with_a_replaced_shape_is_refused(self):
        from mtou_livelink import link_camera as mtou_camera

        name = mtou_config.LINK_CAMERA_NAME
        transform, shape = self._camera(name, 35.0, 0.0)
        link = mtou_camera.LinkCamera()
        snapshot = link.capture_state()
        cmds.delete(shape)
        replacement = cmds.createNode("camera", name="ReplacementShape", parent=transform)
        cmds.setAttr(replacement + ".focalLength", 85.0)
        cmds.setAttr(transform + ".translateX", 100.0)
        residual = link.restore_state(snapshot)
        self.assertEqual(1, len(residual))
        self.assertIn("shape was replaced", residual[0])
        self.assertEqual((85.0, 100.0), self._camera_values(name))

    def _captured_and_applied_camera(self):
        """A borrowed tool camera after capture and one real apply."""
        import test_mtou_camera as payloads
        from mtou_livelink import link_camera as mtou_camera

        self._camera(mtou_config.LINK_CAMERA_NAME, 35.0, 0.0)
        link = mtou_camera.LinkCamera()
        snapshot = link.capture_state()
        link.apply(payloads.camera_payload(), payloads.gate_payload())
        return link, snapshot, payloads

    def test_apply_keeps_writing_the_borrowed_camera_after_a_rename(self):
        name = mtou_config.LINK_CAMERA_NAME
        link, snapshot, payloads = self._captured_and_applied_camera()
        cmds.rename(name, "OriginalRenamed")
        self._camera(name, 85.0, 1000.0)
        foreign_matrix = cmds.xform(name, query=True, worldSpace=True, matrix=True)
        report, unused_values = link.apply(
            payloads.camera_payload(focal_length_mm=60.0), payloads.gate_payload())
        self.assertEqual(cmds.ls("OriginalRenamed", long=True)[0],
                         cmds.ls(report["camera"], long=True)[0])
        self.assertEqual((60.0, 100.0), self._camera_values("OriginalRenamed"))
        self.assertEqual((85.0, 1000.0), self._camera_values(name))
        self.assertEqual(foreign_matrix,
                         cmds.xform(name, query=True, worldSpace=True, matrix=True))
        self.assertEqual([], link.restore_state(snapshot))
        self.assertEqual((35.0, 0.0), self._camera_values("OriginalRenamed"))
        self.assertEqual((85.0, 1000.0), self._camera_values(name))

    def test_apply_refuses_a_camera_that_replaced_the_deleted_one(self):
        from mtou_livelink import link_camera as mtou_camera

        name = mtou_config.LINK_CAMERA_NAME
        link, snapshot, payloads = self._captured_and_applied_camera()
        cmds.delete(name)
        self._camera(name, 85.0, 1000.0)
        with self.assertRaises(mtou_camera.CameraSyncRefused) as caught:
            link.apply(payloads.camera_payload(focal_length_mm=60.0),
                       payloads.gate_payload())
        self.assertEqual(mtou_camera.CATEGORY_CAMERA_REPLACED, caught.exception.category)
        self.assertEqual((85.0, 1000.0), self._camera_values(name))
        self.assertEqual([], link.restore_state(snapshot))
        self.assertEqual((85.0, 1000.0), self._camera_values(name))

    def test_apply_refuses_a_borrowed_camera_whose_shape_was_replaced(self):
        from mtou_livelink import link_camera as mtou_camera

        name = mtou_config.LINK_CAMERA_NAME
        link, snapshot, payloads = self._captured_and_applied_camera()
        transform = cmds.ls(name, long=True)[0]
        cmds.delete(cmds.listRelatives(transform, shapes=True, fullPath=True))
        replacement = cmds.createNode("camera", name="ReplacementShape", parent=transform)
        cmds.setAttr(replacement + ".focalLength", 85.0)
        cmds.setAttr(transform + ".translateX", 1000.0)
        with self.assertRaises(mtou_camera.CameraSyncRefused) as caught:
            link.apply(payloads.camera_payload(focal_length_mm=60.0),
                       payloads.gate_payload())
        self.assertEqual(mtou_camera.CATEGORY_CAMERA_REPLACED, caught.exception.category)
        self.assertEqual((85.0, 1000.0), self._camera_values(name))
        residual = link.restore_state(snapshot)
        self.assertTrue(residual and "shape was replaced" in residual[0], residual)
        self.assertEqual((85.0, 1000.0), self._camera_values(name))

    def test_panel_restores_linkage_before_the_scene_is_replaced(self):
        import maya.api.OpenMaya as om
        from mtou_livelink import linkage

        class Session(object):
            messages = []
            time_control = timecontrol.TimeControl()

            def submit_linkage(self, message):
                self.messages.append(message)
                return True

        path = self._foreign_scene_file()
        cmds.file(new=True, force=True)
        host = self._linkage_host()
        controller = mtou_controller.Controller()
        session = linkage.LinkageSession(host, Session())
        session.set_session_id(1)
        cmds.setAttr("defaultResolution.width", 960)
        cmds.currentTime(1)
        session.enter(1)
        host._camera_adapter()._ensure_camera()
        controller._linkage = session
        callback = om.MSceneMessage.addCallback(
            om.MSceneMessage.kBeforeOpen, controller._on_before_scene_replaced)
        self.addCleanup(om.MMessage.removeCallback, callback)
        cmds.file(path, open=True, force=True)
        # The old scene was restored while it was still open...
        self.assertIsNone(controller._linkage)
        self.assertEqual((), session.recovery_records())
        # ...and the opened scene keeps its own camera, gate and frame.
        self._assert_foreign_state_kept()

    def test_qt_windows_wrap_and_select_diagnostics_and_keep_long_names(self):
        # Maya Standalone owns a different Qt application. Use Maya's Python
        # in a separate process for native QWidget assertions.
        import subprocess
        check = pathlib.Path(__file__).with_name("maya_qt_window_tests.py")
        result = subprocess.run([sys.executable, str(check)], capture_output=True,
                                timeout=45)
        self.assertEqual(0, result.returncode,
                         (result.stdout + result.stderr).decode("utf-8", "replace"))


if __name__ == "__main__":
    unittest.main()
