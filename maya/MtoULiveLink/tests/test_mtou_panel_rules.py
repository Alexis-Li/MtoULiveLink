# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Headless rules for settings, diagnostics and Qt isolation."""

import ast
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

SCRIPTS = Path(__file__).resolve().parent.parent / "scripts"
sys.path.insert(0, str(SCRIPTS))

from sender_fixture import sender
from mtou_livelink.controller import Controller
from mtou_livelink.config import CACHED_MODE, CONTROL_MAYA, CONTROL_UNREAL
from mtou_livelink.diagnostics import make_diagnostic
from mtou_livelink.preferences import ScenePreferences, SceneSettings
from mtou_livelink.session import StreamingSessionEvent
from mtou_livelink.shot_package import ShotPackageError
from mtou_livelink.timecontrol import TimeControl


class CameraPageRulesTests(unittest.TestCase):
    def setUp(self):
        self.controller = Controller()
        self.camera = {
            "sequence_name": "Rooftop",
            "segments": [
                {"shot_id": "arrival", "display_name": "Arrival", "start_frame": 10, "end_frame": 20},
            ],
            "has_imported_scene": True, "scene_visible": True,
            "max_error_px": 2.0, "max_error_frame": 14, "max_error_shot_id": "arrival",
            "max_error_camera": "master", "approximations": ["depth_of_field_look"],
            "retained_shots": ["OldShot"],
        }
        self.result = SimpleNamespace(
            state=self.camera, previous_time_unit="film", time_unit="23.976fps",
            previous_resolution=(640, 480), resolution=(1920, 1080),
            retained_shots=("OldShot",), scene_replaced=True, scene_skipped=False,
        )
        self.host = mock.Mock()
        self.preview = SimpleNamespace(package=SimpleNamespace(scene_path=None), redo=False,
                                       settings=("film", "film", (640, 480, 1), (640, 480, 1)))
        self.preview.package.source = {"sequence_name": "Rooftop"}
        self.host.preview_shot_package.return_value = self.preview
        self.host.apply_preview.return_value = self.result
        self.host.read_imported_camera_state.return_value = self.camera
        host_patch = mock.patch.dict(sys.modules, {"mtou_livelink.camera_import": self.host})
        host_patch.start()
        self.addCleanup(host_patch.stop)
        fps_patch = mock.patch.object(self.controller, "_refresh_fps", side_effect=self.controller._publish)
        fps_patch.start()
        self.addCleanup(fps_patch.stop)

    def test_ready_reads_the_actual_scene_and_undo_sends_only_changed_references(self):
        panel = self.controller
        panel._camera_import = dict(self.camera, sequence_path="/Game/Old.Old")
        self.camera.update(sequence_path="/Game/New.New", camera_count=3,
                           shots_digest="b" * 64, output_resolution={"width": 1920, "height": 1080})
        session = SimpleNamespace(
            is_ready=True, secondary_scene=object(), submit_sequence=mock.Mock(),
            hello_reply={"session_id": 7, "capabilities": {"sequence_follow": True}})
        panel._session = session
        panel._on_streaming_session_event(session, StreamingSessionEvent("ready"))
        session.submit_sequence.assert_called_once_with({
            "type": "camera_reference", "session_id": 7, "sequence_path": "/Game/New.New",
            "width": 1920, "height": 1080, "shots_digest": "b" * 64})
        self.host.read_imported_camera_state.return_value = dict(self.camera, scene_visible=False)
        panel._on_undo_redo()
        session.submit_sequence.assert_called_once()
        self.host.read_imported_camera_state.return_value = {}
        panel._on_undo_redo()
        session.submit_sequence.assert_called_with({
            "type": "camera_reference", "session_id": 7, "sequence_path": "",
            "width": 0, "height": 0, "shots_digest": ""})

    def test_offline_import_reports_settings_retained_shots_and_threshold(self):
        for error, outcome in ((2.0, "success"), (2.01, "warning")):
            with self.subTest(error=error):
                self.camera["max_error_px"] = error
                self.controller.import_shot_package("Rooftop")
                self.host.apply_preview.assert_called_with("Rooftop", self.preview, False, mock.ANY)
                state = self.controller.snapshot()
                self.assertEqual("idle", state["connection"])
                self.assertEqual("Rooftop", state["camera_import"]["sequence_name"])
                self.assertEqual(outcome, state["diagnostic"]["outcome"])
                message = state["diagnostic"]["details"]
                for expected in ("24 → 23.976", "640 × 480 → 1920 × 1080", "OldShot",
                                 f"{error:.3f} px", "第 14 帧", "总相机（Arrival）", "景深观感"):
                    self.assertIn(expected, message)
                self.assertEqual(outcome == "warning", "超过 2 px" in message)
        state["camera_import"]["segments"][0]["display_name"] = "changed by caller"
        self.assertEqual("Arrival", self.controller.snapshot()["camera_import"]["segments"][0]["display_name"])

    def test_import_error_keeps_last_successful_scene_and_reports_cause(self):
        self.controller.import_shot_package("Rooftop")
        self.host.preview_shot_package.side_effect = ShotPackageError(
            "SHOT_PACKAGE_INVALID_FIELD", "scene.fbx is missing")
        self.controller.import_shot_package("Broken")
        state = self.controller.snapshot()
        self.assertEqual("Rooftop", state["camera_import"]["sequence_name"])
        self.assertEqual("failure", state["diagnostic"]["outcome"])
        self.assertEqual("SHOT_PACKAGE_INVALID_FIELD", state["diagnostic"]["code"])
        self.assertIn("scene.fbx", state["diagnostic"]["details"])

    def test_scene_visibility_refreshes_and_removal_requires_same_scene_confirmation(self):
        self.assertFalse(self.controller.actions()["imported_scene"][0])
        self.controller.import_shot_package("Rooftop")
        self.assertTrue(self.controller.actions()["imported_scene"][0])
        self.host.read_imported_camera_state.return_value = dict(self.camera, scene_visible=False)
        self.controller.toggle_imported_scene()
        self.host.set_imported_scene_visible.assert_called_once_with(False)
        self.assertFalse(self.controller.snapshot()["camera_import"]["scene_visible"])

        self.controller._interact = mock.Mock(return_value=False)
        self.controller.remove_imported_scene()
        self.host.remove_imported_scene.assert_not_called()
        self.controller._interact.assert_called_once_with("remove_imported_scene", None)

        def replace_while_confirming(kind, data):
            self.controller._on_before_scene_replaced()
            return True

        self.controller._interact = replace_while_confirming
        self.controller.remove_imported_scene()
        self.host.remove_imported_scene.assert_not_called()

        self.host.remove_imported_scene.return_value = 3
        self.host.read_imported_camera_state.return_value = dict(self.camera, has_imported_scene=False)
        self.controller._interact = mock.Mock(return_value=True)
        self.controller.remove_imported_scene()
        state = self.controller.snapshot()
        self.assertFalse(state["actions"]["imported_scene"][0])
        self.assertEqual("Rooftop", state["camera_import"]["sequence_name"])
        self.assertEqual("success", state["diagnostic"]["outcome"])
        self.assertIn("3", state["diagnostic"]["summary"])


class PanelRulesTests(unittest.TestCase):
    def test_preferences_round_trip_by_normalized_path(self):
        defaults = SceneSettings()
        with tempfile.TemporaryDirectory() as user_preferences:
            prefs = ScenePreferences(user_preferences)
            first = str(Path(user_preferences) / "first.ma")
            second = str(Path(user_preferences) / "second.ma")
            alias = str(Path(user_preferences) / "nested" / ".." / "first.ma")
            saved = SceneSettings(workflow="model", blendshapes_enabled=False,
                                  show_popups=False, playback_cap=24, custom_range=True,
                                  range_start=-10, range_end=70, root="|主角|root",
                                  secondary_root="|道具|root", display="|主角|Display",
                                  display_attribute="clothes")
            prefs.save(first, saved)
            prefs.save(second, SceneSettings(playback_cap=30))
            self.assertEqual(saved, prefs.load(alias, defaults))
            self.assertEqual(30, prefs.load(second, defaults).playback_cap)
            self.assertEqual(defaults, prefs.load("", defaults))
            self.assertFalse(Path(first).exists())
            self.assertFalse(Path(second).exists())

    def test_corrupt_preferences_are_limited_to_one_scene_and_can_be_replaced(self):
        with tempfile.TemporaryDirectory() as user_preferences:
            prefs = ScenePreferences(user_preferences)
            defaults = SceneSettings()
            settings = SceneSettings(show_popups=False)
            prefs.save("one.ma", settings)
            prefs.save("two.ma", settings)
            prefs.path_for("one.ma").write_bytes(b'{"version":')
            with self.assertRaises(ValueError):
                prefs.load("one.ma", defaults)
            self.assertEqual(settings, prefs.load("two.ma", defaults))
            prefs.save("one.ma", defaults)
            self.assertEqual(defaults, prefs.load("one.ma", settings))
            self.assertEqual(settings, prefs.load("two.ma", defaults))

    def test_failed_write_keeps_current_settings_and_a_visible_warning(self):
        operations = Controller()
        operations._scene_path = "character.ma"
        operations._preferences = mock.Mock()
        operations._preferences.save.side_effect = OSError("directory unavailable")
        operations._save_settings(operation="role", root="|Character|root")
        state = operations.snapshot()
        self.assertEqual("|Character|root", state["settings"].root)
        self.assertEqual("PREFERENCES_WRITE_FAILED", state["diagnostic"]["code"])
        self.assertEqual("preferences_save", state["diagnostic"]["operation"])
        self.assertTrue(state["diagnostic"]["solution"])

    def test_disabled_bs_feedback_is_model_only(self):
        operations = Controller()
        operations.set_workflow("model")
        operations.set_blendshapes(False)
        self.assertIn("不能用于模型验收", operations.snapshot()["expression_feedback"])
        operations.set_workflow("animation")
        self.assertIn("始终传递", operations.snapshot()["expression_feedback"])

    def test_new_failure_keeps_earlier_difference_and_fences_late_results(self):
        operations = Controller()
        received = []
        operations.subscribe(received.append)
        operations._interact = mock.Mock()
        operations._scene = SimpleNamespace(snapshot=lambda: SimpleNamespace(
            root="|root", outfit="Clothes01", bones=[], curve_names=[],
            duplicate_paths=[], mesh_paths=[]))
        operations.set_workflow("model")
        operations.set_popups(False)
        session = SimpleNamespace(is_ready=True, hello_reply={"session_id": 4, "version": 12})
        operations._session = session
        operations._diagnostics.begin("connect")
        operations._pending_connect_attempt = operations._diagnostics.stamp
        warning = {"has_warning": True, "missing_in_unreal": ["Smile"],
                   "missing_in_maya": [], "bone_name_remaps": []}
        ready = StreamingSessionEvent("ready", warning=warning)
        operations._on_streaming_session_event(session, ready)
        self.assertEqual("BLENDSHAPE_MISMATCH", received[-1]["diagnostic"]["code"])
        deferred = []
        operations._defer_ui = deferred.append
        operations._report_runtime_error(
            {"type": "error", "code": "STREAM_INTERRUPTED", "details": "old frame"})
        failure = make_diagnostic("PREVIEW_BUILD_FAILED", details="latest operation")
        operations._show_error(failure, operation="sequence")
        deferred.pop()()
        operations._on_streaming_session_event(session, ready)
        after = received[-1]
        self.assertEqual("PREVIEW_BUILD_FAILED", after["diagnostic"]["code"])
        self.assertEqual("latest operation", after["diagnostic"]["details"])
        self.assertIn("Smile", after["connection_difference"]["details"])
        self.assertIn("未完全匹配", after["expression_feedback"])
        operations._on_streaming_session_event(
            session, StreamingSessionEvent("ready", warning={"no_curves": True}))
        self.assertIn("没有表情曲线", received[-1]["expression_feedback"])
        self.assertIsNone(received[-1]["connection_difference"])
        self.assertTrue(after["diagnostic"]["solution"])

    def test_realtime_disconnect_with_an_attached_cache_keeps_the_realtime_failure(self):
        from mtou_livelink.cache import CachedPlayback
        from mtou_livelink.cache import CachedPlaybackView

        operations = Controller()
        operations.set_popups(False)
        operations._session = session = SimpleNamespace(is_ready=True)
        operations._connection = "connected"
        failure = make_diagnostic("INVALID_BINDING", details="Live Binding removed")
        operations._report_runtime_error(
            {"type": "error", "code": failure["code"], "details": failure["details"]})

        cached = mock.Mock()
        cached.view = CachedPlaybackView(CachedPlayback.DETACHED, diagnostic=failure)

        def detach(event):
            operations._on_cached_playback_view(cached.view)

        cached.detach.side_effect = detach
        operations._cached_playback = cached
        operations._on_streaming_session_event(
            session, StreamingSessionEvent("failed", diagnostic=failure))
        state = operations.snapshot()
        self.assertEqual("interrupted", state["connection"])
        self.assertEqual("INVALID_BINDING", state["diagnostic"]["code"])
        self.assertEqual("preview", state["diagnostic"]["operation"])
        self.assertEqual("Live Binding removed", state["diagnostic"]["details"])

    def test_terminal_realtime_error_keeps_its_origin_before_deferred_delivery(self):
        from mtou_livelink.session import StreamingSession
        operations = Controller()
        operations._connection = "connected"
        session = StreamingSession(None, 24, None)
        session._worker = worker = sender()
        session._on_statement = lambda reply: operations._on_session_statement(
            {"session": session}, reply)
        operations._session = session
        deferred = []
        operations._defer_ui = deferred.append
        operations._interact = popup = mock.Mock()
        session._route_reply({"type": "error", "kind": "failure", "code": "INVALID_BINDING",
                              "details": "Live Binding removed"})
        failure = worker._close_reason()
        operations._on_streaming_session_event(
            session, StreamingSessionEvent("failed", diagnostic=failure))
        deferred.pop()()
        result = operations.snapshot()["diagnostic"]
        self.assertEqual("preview", result["operation"])
        self.assertEqual("INVALID_BINDING", result["code"])
        self.assertEqual("Live Binding removed", result["details"])
        self.assertEqual(1, popup.call_count)

    def test_repeated_runtime_errors_refresh_diagnostics_even_when_eof_arrives_first(self):
        from mtou_livelink.session import StreamingSession

        for eof_first in (False, True):
            with self.subTest(eof_first=eof_first):
                operations = Controller()
                operations._connection = "connected"
                operations._session = session = StreamingSession(None, 24, None)
                session._worker = worker = sender()
                holder = {"session": session}
                session._on_statement = lambda reply: operations._on_session_statement(holder, reply)
                deferred = []
                operations._defer_ui = deferred.append
                operations._interact = popup = mock.Mock()
                first = {"type": "error", "code": "INVALID_BINDING", "details": "invalid target"}
                second = {"type": "error", "code": "MODE_CONFLICT", "details": "mode switched"}
                for reply in (first, second):
                    session._route_reply(reply)
                    deferred.pop(0)()
                self.assertEqual("MODE_CONFLICT", operations.snapshot()["diagnostic"]["code"])

                session._route_reply(first)
                finish = StreamingSessionEvent("failed", diagnostic=worker._close_reason())
                if not eof_first:
                    deferred.pop(0)()
                    self.assertEqual("INVALID_BINDING", operations.snapshot()["diagnostic"]["code"])
                operations._on_streaming_session_event(session, finish)
                if eof_first:
                    deferred.pop(0)()
                result = operations.snapshot()["diagnostic"]
                self.assertEqual("INVALID_BINDING", result["code"])
                self.assertEqual("preview", result["operation"])
                self.assertEqual(first["details"], result["details"])
                self.assertEqual(2, popup.call_count)

    def test_terminal_runtime_error_does_not_replace_a_newer_operation(self):
        from mtou_livelink.session import StreamingSession

        operations = Controller()
        operations._connection = "connected"
        operations._session = session = StreamingSession(None, 24, None)
        session._worker = worker = sender()
        holder = {"session": session}
        session._on_statement = lambda reply: operations._on_session_statement(holder, reply)
        deferred = []
        operations._defer_ui = deferred.append
        operations._interact = popup = mock.Mock()
        session._route_reply({"type": "error", "code": "INVALID_BINDING", "details": "old target"})
        operations._show_error(make_diagnostic("PREVIEW_BUILD_FAILED"), operation="sequence")
        operations._on_streaming_session_event(
            session, StreamingSessionEvent("failed", diagnostic=worker._close_reason()))
        deferred.pop(0)()
        self.assertEqual("interrupted", operations.snapshot()["connection"])
        self.assertEqual("PREVIEW_BUILD_FAILED", operations.snapshot()["diagnostic"]["code"])
        self.assertEqual(1, popup.call_count)

    def test_disconnected_range_matches_capture_including_half_even_and_custom(self):
        from mtou_livelink.cache import capture_frame_range
        controller = Controller()
        controller._started = True
        with mock.patch("mtou_livelink.controller.MayaTimeline") as timeline:
            for raw, expected in (((-1.75, 9.75), (-2, 10)), ((-2.5, 2.5), (-2, 2)),
                                  ((-1.5, -0.5), (-2, 0)), ((1.5, 2.5), (2, 2))):
                timeline.return_value.playback_range.return_value = raw
                self.assertEqual(expected, controller.snapshot()["frame_range"])
                self.assertEqual(expected, capture_frame_range(raw))
            self.assertTrue(controller.actions()["range"][0])
            controller._settings = SceneSettings(custom_range=True, range_start=-7, range_end=-7)
            self.assertEqual((-7, -7), controller.snapshot()["frame_range"])

    def test_single_character_cache_gives_time_control_to_unreal(self):
        operations = Controller()
        operations._session = SimpleNamespace(time_control=TimeControl())
        state = operations.snapshot()
        self.assertEqual(CONTROL_MAYA, state["authority"])
        operations._session.time_control.acquire(CACHED_MODE, self)
        state = operations.snapshot()
        self.assertEqual(CACHED_MODE, state["mode"])
        self.assertEqual(CONTROL_UNREAL, state["authority"])

    def test_controller_and_actual_entry_import_without_maya_or_qt_work(self):
        script = """
import sys
from types import ModuleType
maya = ModuleType("maya")
maya.__path__ = []
cmds = ModuleType("maya.cmds")
def fail(*args, **kwargs):
    raise AssertionError("Maya command during import")
cmds.about = fail
maya.cmds = cmds
api = ModuleType("maya.api")
api.__path__ = []
maya.api = api
api.OpenMaya = ModuleType("maya.api.OpenMaya")
api.OpenMayaAnim = ModuleType("maya.api.OpenMayaAnim")
sys.modules.update({"maya": maya, "maya.cmds": cmds, "maya.api": api,
                    "maya.api.OpenMaya": api.OpenMaya, "maya.api.OpenMayaAnim": api.OpenMayaAnim})
sys.path.insert(0, sys.argv[1])
import MtoULiveLink
assert callable(MtoULiveLink.run)
assert not any(name.startswith(("PySide", "shiboken")) for name in sys.modules)
"""
        process = subprocess.run([sys.executable, "-I", "-c", script, str(SCRIPTS)],
                                 capture_output=True, text=True, timeout=20)
        self.assertEqual(0, process.returncode, process.stderr)

    def test_qt_bindings_and_panel_strings_have_single_owners(self):
        package = SCRIPTS / "mtou_livelink"
        qt_modules = {"PySide2", "PySide6", "shiboken2", "shiboken6"}
        for path in package.rglob("*.py"):
            if path.name in {"qt_compat.py", "strings.py", "install.py"}:
                continue
            tree = ast.parse(path.read_text(encoding="utf-8"))
            docstrings = {node.body[0].value for node in ast.walk(tree)
                          if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef))
                          and node.body and isinstance(node.body[0], ast.Expr)}
            for node in ast.walk(tree):
                if isinstance(node, ast.Import):
                    direct = {item.name.partition(".")[0] for item in node.names}
                    self.assertFalse(direct & qt_modules, path)
                elif isinstance(node, ast.ImportFrom) and node.module:
                    self.assertNotIn(node.module.partition(".")[0], qt_modules, path)
                elif (isinstance(node, ast.Constant) and isinstance(node.value, str)
                      and node not in docstrings):
                    self.assertFalse(any("\u3400" <= char <= "\u9fff" for char in node.value),
                                     "{0}:{1}".format(path, node.lineno))
