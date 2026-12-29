"""Main-thread dispatch, Sequence interaction and scene replacement tests."""

import concurrent.futures
import contextlib
import tempfile
import pathlib
import sys
import threading
import types
import unittest
from unittest import mock

SCRIPTS = pathlib.Path(__file__).resolve().parents[1] / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from mtou_livelink import cache as mtou_cache  # noqa: E402
from mtou_livelink import config as mtou_config  # noqa: E402
from mtou_livelink import controller as mtou_controller
from mtou_livelink import diagnostics as mtou_diagnostics  # noqa: E402
from mtou_livelink import mayaapi as mtou_mayaapi  # noqa: E402
from mtou_livelink import protocol as mtou_protocol  # noqa: E402
from mtou_livelink import scene as mtou_scene  # noqa: E402
from mtou_livelink import session as mtou_session  # noqa: E402
from mtou_livelink import space as mtou_space  # noqa: E402
from mtou_livelink import timeline as mtou_timeline  # noqa: E402
from mtou_livelink import timecontrol as mtou_timecontrol  # noqa: E402

# Every module that binds a Maya global at import time; the detail windows read
# theirs through `mayaapi`, so patching that module covers them too.
_PACKAGE_MODULES = (mtou_cache, mtou_config, mtou_controller, mtou_diagnostics,
                    mtou_mayaapi, mtou_protocol, mtou_scene,
                    mtou_session, mtou_space, mtou_timeline)


class _Bindings(object):
    """Patch the Maya bindings on every package module for one block."""

    def __init__(self, cmds=None, om=None):
        self._cmds = cmds
        self._om = om
        self._stack = None

    def __enter__(self):
        self._stack = contextlib.ExitStack()
        for name, value in (("cmds", self._cmds), ("om", self._om)):
            if value is None:
                continue
            for module in _PACKAGE_MODULES:
                if hasattr(module, name):
                    self._stack.enter_context(
                        mock.patch.object(module, name, value))
        return self

    def __exit__(self, *exc_info):
        self._stack.close()
        self._stack = None
        return False


class FakeStreamingSession(object):
    """A panel connection recording requested controls and stream revisions."""

    def __init__(self, ready=True, session_id=7, set_revision=1,
                 space_revision=1):
        self._ready = ready
        self.hello = {"session_id": session_id, "capabilities": {"sequence_follow": True},
                      "version": mtou_config.PROTOCOL_VERSION}
        self.messages = []
        self.revisions = []
        self.latest_selection_revision = 0
        self.paused = 0
        self.resumed = 0
        self.reasons = []
        # The panel's statement handler, as connect() would register it.
        self.statement_handler = None
        self.time_control = mtou_timecontrol.TimeControl(
            pause=self._pause, resume=self._resume)
        self.object_id = mtou_config.CHARACTER_OBJECT_ID
        self.set_revision = set_revision
        self.space_revision = space_revision

    def is_ready(self):
        return self._ready

    def realtime_metrics(self):
        return None

    @property
    def hello_reply(self):
        return dict(self.hello)

    def _pause(self):
        self.paused += 1

    def submit_sequence(self, message):
        self.messages.append(message)
        return True

    def set_sequence_revision(self, revision):
        self.revisions.append(revision)

    def _resume(self):
        self.resumed += 1

    def restart_status(self):
        return None, None, None

    def fence_for_disconnect(self, diagnostic):
        self.time_control.terminate()

    def release_restart_leases(self):
        self.time_control.terminate()

    def stop(self):
        self.stopped = True

    def route(self, reply):
        """Deliver one Unreal message the way the connection's sender does."""
        return mtou_session.route_reply(
            reply, self.time_control, self.statement_handler, self.reasons.append)


class FakeCharacterScene(object):
    """One sampleable character scene."""

    def close(self):
        self.closed = True


    def snapshot(self):
        return types.SimpleNamespace(root="|root", outfit="Clothes01", bones=(),
                                     curve_names=(), duplicate_paths=())


class MainThreadDeferralTests(unittest.TestCase):
    """Unreal statements arrive on the sender thread and must reach the panel.

    An interactive Maya silently drops ``cmds.evalDeferred`` called from a
    worker thread, so inside Maya the thread-safe ``maya.utils`` queue is used.
    """

    def test_statements_use_the_thread_safe_queue_inside_maya(self):
        queued = []
        fake_cmds = mock.MagicMock()
        fake_utils = types.SimpleNamespace(executeDeferred=queued.append)
        with mock.patch.object(mtou_mayaapi, "utils", fake_utils), \
                mock.patch.object(mtou_controller, "cmds", fake_cmds):
            controller = mtou_controller.Controller()
            ran = []
            with concurrent.futures.ThreadPoolExecutor() as worker:
                self.assertTrue(worker.submit(
                    controller._defer_ui, lambda: ran.append(threading.current_thread())).result(5))
                self.assertEqual(1, len(queued))
                self.assertEqual([], ran)
            queued[0]()
        self.assertEqual([threading.main_thread()], ran)
        fake_cmds.evalDeferred.assert_not_called()

    def test_without_maya_utils_the_cmds_queue_is_used(self):
        fake_cmds = mock.MagicMock()
        with mock.patch.object(mtou_mayaapi, "utils", None), \
                mock.patch.object(mtou_controller, "cmds", fake_cmds):
            controller = mtou_controller.Controller()
            action = mock.Mock()
            controller._defer_ui(action)
        fake_cmds.evalDeferred.assert_called_once()
        action.assert_not_called()
        fake_cmds.evalDeferred.call_args.args[0]()
        action.assert_called_once_with()

    def test_failed_maya_queue_never_runs_the_panel_update_on_the_sender(self):
        controller = mtou_controller.Controller()
        action = mock.Mock()
        with mock.patch.object(mtou_controller, "cmds", mock.Mock()), \
                mock.patch.object(mtou_mayaapi, "run_deferred",
                                  side_effect=RuntimeError("Maya idle queue is gone")), \
                self.assertLogs(mtou_controller.__name__, level="WARNING"):
            with concurrent.futures.ThreadPoolExecutor() as worker:
                self.assertFalse(worker.submit(controller._defer_ui, action).result(5))
        action.assert_not_called()

    def test_closing_discards_queued_updates(self):
        controller = mtou_controller.Controller()
        action = mock.Mock()
        with mock.patch.object(mtou_controller, "cmds", mock.Mock()), \
                mock.patch.object(mtou_mayaapi, "run_deferred") as defer:
            self.assertTrue(controller._defer_ui(action))
            controller.close()
            self.assertFalse(controller._defer_ui(action))
            defer.assert_called_once()
            defer.call_args.args[0]()
        action.assert_not_called()

    def test_without_maya_only_the_main_thread_can_deliver_updates(self):
        controller = mtou_controller.Controller()
        action = mock.Mock()
        with mock.patch.object(mtou_controller, "cmds", None), \
                concurrent.futures.ThreadPoolExecutor() as worker:
            self.assertFalse(worker.submit(controller._defer_ui, action).result(5))
            action.assert_not_called()
            self.assertTrue(controller._defer_ui(action))
        action.assert_called_once_with()


class SequenceOperationTests(unittest.TestCase):
    def setUp(self):
        self.timers = []
        self.removed_callbacks = []
        self.deferred = []
        self.session = FakeStreamingSession()
        self.controller = mtou_controller.Controller()
        self.controller._session = self.session
        self.session.statement_handler = (
            lambda reply: self.controller._on_session_statement(
                {"session": self.session}, reply))
        self.controller._scene = FakeCharacterScene()
        self.fake_cmds = self._fake_cmds()
        self.fake_om = self._fake_om()
        camera_patch = mock.patch.object(
            mtou_controller.Controller, "_refresh_camera_import")
        camera_patch.start()
        self.addCleanup(camera_patch.stop)
        error_patch = mock.patch.object(
            mtou_controller.Controller, "_notify_diagnostic")
        error_patch.start()
        self.addCleanup(error_patch.stop)
        self.show_error = mtou_controller.Controller._notify_diagnostic

    # ----------------------------------------------------------- fake Maya
    def _fake_cmds(self):
        preferences = tempfile.TemporaryDirectory()
        self.addCleanup(preferences.cleanup)
        fake = mock.Mock()
        fake.currentUnit.side_effect = lambda **kwargs: "cm" if kwargs.get("linear") else "film"
        fake.file.return_value = ""
        fake.play.return_value = False
        fake.internalVar.return_value = preferences.name
        fake.evalDeferred.side_effect = self.deferred.append
        fake.scriptJob.return_value = 99
        return fake

    def _fake_om(self):
        class _Timer(object):
            @staticmethod
            def addTimerCallback(interval, callback):
                self.timers.append((interval, callback))
                return len(self.timers)

        class _Message(object):
            @staticmethod
            def removeCallback(callback_id):
                self.removed_callbacks.append(callback_id)

        return type("FakeOpenMaya", (), {
            "MTimerMessage": _Timer,
            "MMessage": _Message,
        })

    # -------------------------------------------------------------- helpers
    @property
    def bindings(self):
        return _Bindings(self.fake_cmds, self.fake_om)

    def _route(self, reply):
        with self.bindings:
            routed = self.session.route(reply)
            self.flush()
        return routed

    def enter_sequence(self):
        self._route({"type": "sequence_scene", "session_id": 7, "selection_revision": 1,
                     "level": "Level", "sublevels": [], "sequence_path": "/Game/A.A",
                     "sequence_name": "A", "target": "Hero", "shots_digest": "",
                     "digest_width": 0, "digest_height": 0})
        with self.bindings:
            self.controller.start_sequence()
        self._route({"type": "sequence_state", "session_id": 7, "mode_revision": 1,
                     "enabled": True, "code": "", "message": ""})
        self.assertTrue(self.controller.snapshot()["sequence"]["enabled"])

    def flush(self):
        """Run the panel work the controller deferred to Maya's main thread."""
        while self.deferred:
            self.deferred.pop(0)()


    def start_controller(self):
        with self.bindings:
            self.controller.start()

    # --------------------------------------------------------------- tests
    def test_legal_notice_contains_the_gpl_terms(self):
        from mtou_livelink.strings import legal_text
        for expected in ("版权所有 (C) 2026 Alexis-Li", "不提供任何担保", "再分发和修改",
                         "LICENSE", "https://github.com/Alexis-Li/MtoULiveLink"):
            self.assertIn(expected, legal_text(mtou_config.__version__))

    def test_sequence_actions_describe_missing_connection_and_capability(self):
        self.session._ready = False
        actions = self.controller.actions()
        self.assertFalse(actions["start_sequence"][0])
        self.assertIn("连接 Unreal", actions["start_sequence"][1])
        self.assertFalse(actions["stop_sequence"][0])
        self.assertFalse(actions["update_camera"][0])
        self.session._ready = True
        self.session.hello["capabilities"] = {}
        self.controller.start_sequence()
        self.controller.update_camera()
        self.assertIn("不支持", self.controller.actions()["start_sequence"][1])
        self.assertEqual([], self.session.messages)
        self.assertTrue(self.controller.actions()["import_camera"][0])

    def test_late_sequence_notifications_cannot_change_a_replacement_session(self):
        with self.bindings:
            self.session.route({"type": "sequence_prompt", "session_id": 7,
                                "mode_revision": 0, "selection_revision": 1})
            self.controller.disconnect()
            self.controller._session = FakeStreamingSession(session_id=7)
            self.flush()
        self.assertEqual([], self.session.messages)
        self.assertEqual([], self.controller._session.messages)
        self.assertFalse(self.controller.snapshot()["sequence"]["enabled"])

    def test_operation_snapshot_preserves_full_character_names_and_counts(self):
        root = "|C01_MetaHuman_Body_Rig_Group|DHIbody_root_with_a_very_long_name|root"
        outfit = "Clothes13_LongGarmentVariantName_WithExtraSuffix_v027_服装变体名称"
        character = types.SimpleNamespace(root=root, outfit=outfit, bones=[1] * 214,
                                         curve_names=["c"] * 312, duplicate_paths=())
        self.controller._scene = types.SimpleNamespace(snapshot=lambda: character)
        state = self.controller.snapshot()
        self.assertEqual(root, state["root"])
        self.assertEqual(outfit, state["outfit"])
        self.assertEqual(214, state["bone_count"])
        self.assertEqual(312, state["curve_count"])

    def test_cache_summary_preserves_capture_bounds_and_rate(self):
        from mtou_livelink.diagnostics import cache_summary_text
        for start, end in ((100, 160), (-9999, 10000), (-123456789, -123436790),
                           (12345678901234, 12345678921233)):
            cache = types.SimpleNamespace(capture_range=(start, end),
                                         frame_count=end - start + 1,
                                         scene_fps=23.976, capture_time=0.0)
            summary = cache_summary_text(cache)
            self.assertIn("{0}–{1}".format(start, end), summary)
            self.assertIn("{0:,} 帧".format(end - start + 1), summary)
            self.assertIn("23.976 fps", summary)
        self.assertEqual("", cache_summary_text(None))

    def test_an_error_is_reported_the_same_way_before_and_during_sequence(self):
        # Unreal refusing one message keeps the connection in every mode; the
        # report is also the reason if Unreal closes the connection next.
        error = {"type": "error", "code": "INVALID_MESSAGE",
                 "message": "bad frame", "details": "frame 3"}
        self.assertTrue(self._route(dict(error)))
        self.assertEqual("INVALID_MESSAGE", self.show_error.call_args[0][0]["code"])
        self.assertEqual(["INVALID_MESSAGE"],
                         [reason["code"] for reason in self.session.reasons])
        self.enter_sequence()
        self.show_error.reset_mock()
        self.assertTrue(self._route(dict(error)))
        self.show_error.assert_not_called()
        self.assertEqual(2, len(self.session.reasons))

    def test_runtime_reply_reports_an_error_reply_without_dropping_the_session(self):
        self.enter_sequence()

        with self.bindings:
            self.session.route({
                "type": "error", "code": "PAIRING_REQUIRED",
                "message": "target is not paired", "details": "no target"})
        self.flush()

        diagnostic = self.controller._last_diagnostic
        self.assertEqual("PAIRING_REQUIRED", diagnostic["code"])
        self.assertTrue(self.controller.snapshot()["sequence"]["enabled"])

    def scene_replacement_harness(self):
        """Build the panel with Maya's scene messages; return them by name."""
        registered = {}

        class _SceneMessage(object):
            kMayaExiting, kBeforeNew, kBeforeOpen = "exiting", "before_new", "before_open"
            kAfterNew, kAfterOpen = "after_new", "after_open"

            @staticmethod
            def addCallback(message, callback):
                registered[message] = callback
                return len(registered) + 100

        self.fake_om.MSceneMessage = _SceneMessage
        self.start_controller()
        return registered

    def after_open_notices(self):
        return [call[1]["event"][1] for call in self.fake_cmds.scriptJob.call_args_list
                if call[1].get("event", [None])[0] in ("SceneOpened", "NewSceneOpened")]

    def test_a_late_scene_notice_keeps_the_role_set_in_the_new_scene(self):
        callbacks = self.scene_replacement_harness()
        self.enter_sequence()

        with self.bindings:
            callbacks["before_open"]()
        self.assertFalse(self.controller.snapshot()["sequence"]["enabled"])
        self.assertIsNone(self.controller._scene)
        # The artist sets the role in the opened scene and connects before
        # Maya's idle queue delivers anything about the open.
        new_scene, new_session = FakeCharacterScene(), FakeStreamingSession()
        self.controller._scene, self.controller._session = new_scene, new_session
        with self.bindings:
            for notice in self.after_open_notices():
                notice()

        self.assertIs(new_scene, self.controller._scene)
        self.assertIs(new_session, self.controller._session)
        self.assertFalse(getattr(new_scene, "closed", False))

    def test_a_new_scene_still_releases_sequence_before_it_replaces_the_old(self):
        callbacks = self.scene_replacement_harness()
        self.enter_sequence()

        with self.bindings:
            callbacks["before_new"]()

        self.assertFalse(self.controller.snapshot()["sequence"]["enabled"])
        self.assertIsNone(self.controller._scene)
        self.assertFalse(self.session.time_control.state == mtou_config.SEQUENCE_MODE)

    def test_without_scene_messages_the_after_open_notice_releases_the_role(self):
        self.start_controller()  # the fake OpenMaya has no MSceneMessage
        self.enter_sequence()
        notices = self.after_open_notices()

        with self.bindings:
            for notice in notices:
                notice()

        self.assertEqual(2, len(notices))
        self.assertFalse(self.controller.snapshot()["sequence"]["enabled"])
        self.assertIsNone(self.controller._scene)

    def test_maya_exit_releases_sequence(self):
        self.enter_sequence()

        with self.bindings:
            self.controller._on_maya_exiting()

        self.assertFalse(self.controller.snapshot()["sequence"]["enabled"])


if __name__ == "__main__":
    unittest.main()
