# ruff: noqa: E402
"""Mode transitions through the real panel, session, sender loop, cache and Sequence following.

Only Maya sampling, timers, controls and the socket are replaced: the sender
thread's loop runs against a fake socket that plays a minimal Unreal, so these
tests read what actually reaches the wire and in which order.
"""

import collections
import json
import pathlib
import select
import struct
import sys
import threading
import time
import types
import unittest
from unittest import mock

SCRIPTS = pathlib.Path(__file__).resolve().parents[1] / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from character_space_fixture import level_world
from mtou_livelink import cache as mtou_cache
from mtou_livelink import config as mtou_config
from mtou_livelink import controller as mtou_controller
from mtou_livelink import protocol as mtou_protocol
from mtou_livelink import scene as mtou_scene
from mtou_livelink import session as mtou_session
from mtou_livelink import shot_package

from pose_fixture import outgoing_type, read_outgoing, sample, world_matrix
from mtou_livelink import timeline as mtou_timeline
from mtou_livelink.shot_package import ShotPackageError
from test_mtou_shot_package import corpus_inputs

SESSION_ID = 4242
REVISION = 7
BIND = world_matrix()
WAIT_SECONDS = 5.0
ANSWER_SECONDS = 1.0


class FakeScene(object):
    """One sampleable character; Maya's scene is not involved."""

    pose = sample(REVISION, (BIND,), (0.0,))

    def snapshot(self):
        return mtou_scene.CharacterSnapshot(
            REVISION, "|root", "Clothes", [("root", -1)], ["Smile"], (), (), [(BIND, None)], 0)

    def sample_world(self, previous=None, timings=None):
        return self.pose

    def refresh_for_restart(self):
        return self.snapshot()

    def close(self):
        pass


def sequence_scene(selection=1, path="/Game/Scene.Scene", **fields):
    return dict({"type": "sequence_scene", "session_id": SESSION_ID, "selection_revision": selection,
                 "level": "Main", "sublevels": ["Stage", "Props"], "sequence_path": path,
                 "sequence_name": path.rsplit(".", 1)[-1], "target": "Hero", "shots_digest": "",
                 "digest_width": 0, "digest_height": 0},
                **fields)


def sequence_state(revision, enabled, code=""):
    return {"type": "sequence_state", "session_id": SESSION_ID, "mode_revision": revision,
            "enabled": enabled, "code": code, "message": "stopped" if code else ""}


def sequence_prompt(revision=0, selection=1):
    return {"type": "sequence_prompt", "session_id": SESSION_ID,
            "mode_revision": revision, "selection_revision": selection}


class UnrealSocket(object):
    """The socket the sender thread owns, played by a minimal Unreal.

    It records every message Maya sends after the handshake and confirms each
    ``cache_clear`` the way Unreal does.
    """

    def __init__(self):
        self._lock = threading.Lock()
        self._inbound = bytearray()
        self.sent = []
        self.closed = False
        # While set, cache clears are recorded but not yet confirmed.
        self.held_clears = None
        self.hung_up = False
        self.push({"type": "hello_ack", "pose_contract": "world_matrix_v1", "source_instance_id": "ue-source", "version": mtou_config.PROTOCOL_VERSION,
                   "session_id": SESSION_ID,
                   "capabilities": dict(mtou_protocol.DEFAULT_CAPABILITIES),
                   "targets": [],
                   "space": level_world()})
        self.push({"type": "ready", "target_instance_id": "hero-target", "session_id": SESSION_ID,
                   "object_id": mtou_config.CHARACTER_OBJECT_ID,
                   "set_revision": 1, "space_revision": 1, "revision": REVISION,
                   "missing_in_unreal": [], "missing_in_maya": [],
                   "bone_name_remaps": [], "workflow": "animation",
                   "target_morph_count": 1, "accepted_morph_count": 1})
        self.push(sequence_scene())

    def push(self, message):
        with self._lock:
            self._inbound += mtou_protocol.encode_message(message)

    def readable(self):
        with self._lock:
            return bool(self._inbound) or self.hung_up

    def hang_up(self):
        """Unreal closes the connection once what it already sent is read."""
        with self._lock:
            self.hung_up = True

    def settimeout(self, timeout):
        del timeout

    def recv(self, size):
        with self._lock:
            chunk = bytes(self._inbound[:size])
            del self._inbound[:size]
        return chunk

    def send(self, packet):
        packet = bytes(packet)
        size_sent = len(packet)
        while packet:
            size = struct.unpack(">Q", packet[:8])[0]
            message = read_outgoing(packet[8:8 + size])
            packet = packet[8 + size:]
            with self._lock:
                self.sent.append(message)
            if outgoing_type(message) == "cache_clear":
                if self.held_clears is not None:
                    self.held_clears.append(message["clear_id"])
                else:
                    self.confirm_clear(message["clear_id"])
        return size_sent

    def confirm_clear(self, clear_id):
        self.push({"type": "cache_cleared", "upload_id": 0, "play_id": 0,
                   "clear_id": clear_id})

    def shutdown(self, how):
        del how

    def close(self):
        self.closed = True

    def types(self):
        with self._lock:
            return [outgoing_type(message) for message in self.sent]


class ConnectionHarness(unittest.TestCase):
    """A connected panel whose sender thread talks to :class:`UnrealSocket`."""

    def setUp(self):
        self.deferred = collections.deque()
        self.timers = {}
        self.timer_ids = iter(range(1, 1000000))
        self.socket = UnrealSocket()
        self.fake_cmds = self._fake_cmds()
        self.fake_om = self._fake_om()
        for module in list(sys.modules.values()):
            name = getattr(module, "__name__", "")
            if not name.startswith("mtou_livelink"):
                continue
            for binding, value in (("cmds", self.fake_cmds), ("om", self.fake_om)):
                if hasattr(module, binding):
                    patcher = mock.patch.object(module, binding, value)
                    patcher.start()
                    self.addCleanup(patcher.stop)
        harness = self
        real_select = select.select

        def fake_select(readers, writers, errors, timeout):
            if readers and readers[0] is harness.socket:
                if harness.socket.readable():
                    return ([harness.socket], [], [])
                time.sleep(0.001)
                return ([], [], [])
            return real_select(readers, writers, errors, timeout)

        def connect(worker):
            worker._socket = harness.socket
            return harness.socket

        for patcher in (
                mock.patch.object(mtou_timeline.MayaTimeline, "scene_rate", return_value=24.0),
                mock.patch.object(mtou_timeline.MayaTimeline, "sample_time",
                                  lambda timeline: (float(timeline.current_frame()), 24.0)),
                mock.patch.object(mtou_session.SenderWorker, "_connect", connect),
                mock.patch.object(select, "select", fake_select),
                mock.patch.object(mtou_controller.Controller, "_notify_diagnostic",
                                  lambda controller, diagnostic, warning=False:
                                  harness.errors.append(diagnostic))):
            patcher.start()
            self.addCleanup(patcher.stop)
        self.errors = []
        self.controller = mtou_controller.Controller()
        self.controller._scene = FakeScene()
        holder = {}
        # Started the way the panel's connect() starts it.
        self.session = mtou_session.StreamingSession.start(
            self.controller._scene, 24.0,
            lambda event: self.controller._on_streaming_session_event(
                holder.get("session"), event),
            on_statement=lambda reply: self.controller._on_session_statement(
                holder, reply))
        holder["session"] = self.session
        self.controller._session = self.session
        self.addCleanup(self._stop)
        self.wait_until(lambda: self.session.hello_reply is not None,
                        "the handshake")
        # The first live tick notices the ready worker and announces it.
        self.tick()
        self.wait_until(lambda: self.controller._cached_playback is not None,
                        "the panel to attach Cached Playback")
        self.wait_until(lambda: "realtime_pose" in self.socket.types(), "the first live pose")
        self.wait_until(lambda: self.view()["selection_revision"] == 1, "the UE selection")
        self.assertEqual(["camera_reference", "realtime_pose"], self.socket.types()[-2:])
        self.assertEqual(mtou_protocol.make_camera_reference(SESSION_ID), self.socket.sent[-2])

    def _stop(self):
        session = self.controller._session
        if session is not None:
            session.stop()
        self.flush()

    def _fake_cmds(self):
        fake = mock.MagicMock()
        fake.control.return_value = False
        fake.play.return_value = False
        fake.currentUnit.side_effect = lambda **kwargs: "cm" if kwargs.get("linear") else "film"
        fake.about.return_value = False
        frame = 1.0

        def current_time(value=None, **options):
            nonlocal frame
            if options.get("query"):
                return frame
            frame = value
            return frame

        fake.currentTime.side_effect = current_time
        fake.evalDeferred.side_effect = self.deferred.append
        return fake

    def _fake_om(self):
        harness = self

        def add_timer(interval, callback):
            timer_id = next(harness.timer_ids)
            harness.timers[timer_id] = callback
            return timer_id

        def remove_callback(callback_id):
            harness.timers.pop(callback_id, None)

        return types.SimpleNamespace(
            MSceneMessage=types.SimpleNamespace(
                kBeforeNew=1, kBeforeOpen=2, kMayaExiting=3,
                addCallback=lambda message, callback: next(harness.timer_ids)),
            MEventMessage=types.SimpleNamespace(
                addEventCallback=lambda name, callback: next(harness.timer_ids)),
            MTimerMessage=types.SimpleNamespace(addTimerCallback=add_timer),
            MMessage=types.SimpleNamespace(removeCallback=remove_callback))

    # -------------------------------------------------------------- helpers
    def flush(self):
        """Run the work deferred to Maya's main thread."""
        while self.deferred:
            self.deferred.popleft()()

    def tick(self):
        """Maya's time changes once, as when the animator scrubs."""
        self.session._on_time_changed()
        self.flush()

    def fire_timers(self):
        """Run every Maya timer the tool registered once (session, cache)."""
        for callback in list(self.timers.values()):
            callback()
        self.flush()

    def wait_until(self, predicate, what):
        deadline = time.monotonic() + WAIT_SECONDS
        while time.monotonic() < deadline:
            self.fire_timers()
            if predicate():
                return
            time.sleep(0.002)
        self.fail("timed out waiting for {0}; sent {1}".format(
            what, self.socket.types()))

    def sent_after(self, count):
        return self.socket.types()[count:]

    def wait_for_sent(self, count, expected, what):
        """Wait until the messages after ``count`` start with ``expected``."""
        self.wait_until(
            lambda: self.sent_after(count)[:len(expected)] == list(expected), what)
        return count + len(expected)

    def view(self):
        return self.controller.snapshot()["sequence"]

    def answer_unreal_entry(self, mark):
        started = time.monotonic()
        self.socket.push(sequence_prompt())
        self.wait_for_sent(mark, ["sequence_control"], "Maya to answer the request")
        self.assertLess(time.monotonic() - started, ANSWER_SECONDS)

    def enter_sequence(self):
        mark = len(self.socket.types())
        self.controller.start_sequence()
        mark = self.wait_for_sent(mark, ["sequence_control"], "the start request")
        revision = self.view()["mode_revision"] + 1
        self.socket.push(sequence_state(revision, True))
        self.wait_for_sent(mark, ["realtime_pose"], "a fresh Sequence pose")
        self.assertEqual({"mode_revision": revision}, self.socket.sent[mark].metadata)

    def mode(self, mode):
        self.controller.set_mode(mode)
        self.flush()

    def start_enabled(self):
        return self.controller.actions()["start_sequence"]


class SequenceFlowTests(ConnectionHarness):
    def test_crossed_starts_reserve_time_once_without_stopping_live_sampling(self):
        mark = len(self.socket.types())
        self.controller.start_sequence()
        self.socket.push(sequence_prompt())
        self.assertTrue(self.view()["pending"])
        self.assertFalse(self.controller.actions()["cached"][0])
        self.assertFalse(self.session._sampling_paused)
        self.mode(mtou_config.CACHED_MODE)
        self.assertEqual("MODE_CONFLICT", self.errors[-1]["code"])
        self.controller._scene.pose = sample(REVISION, (BIND,), (0.25,))
        mark = self.wait_for_sent(mark, ["sequence_control", "realtime_pose"], "live sampling")
        self.assertEqual(mtou_protocol.make_sequence_control(SESSION_ID, 1, 0, True, 24),
                         self.socket.sent[mark - 2])
        self.assertEqual({}, self.socket.sent[mark - 1].metadata)
        self.socket.push(sequence_state(1, True))
        mark = self.wait_for_sent(mark, ["realtime_pose"], "the current frame after start")
        self.assertEqual(1, self.socket.types().count("sequence_control"))
        self.assertEqual({"mode_revision": 1}, self.socket.sent[mark - 1].metadata)
        self.assertEqual("maya", self.controller.snapshot()["authority"])
        self.assertEqual(mtou_config.SEQUENCE_MODE, self.controller._mode)
        self.assertFalse(self.controller.actions()["cached"][0])
        self.controller.stop_sequence()
        mark = self.wait_for_sent(mark, ["sequence_control"], "the stop request")
        self.assertEqual(mtou_protocol.make_sequence_control(SESSION_ID, 1, 1, False, 24),
                         self.socket.sent[mark - 1])
        self.assertFalse(self.controller.actions()["cached"][0])
        self.socket.push(sequence_state(2, False))
        self.wait_for_sent(mark, ["realtime_pose"], "a fresh ordinary pose")
        self.assertEqual({}, self.socket.sent[mark].metadata)
        self.assertTrue(self.controller.actions()["cached"][0])
        self.assertFalse(self.view()["pending"])
        self.assertFalse(self.view()["enabled"])

    def test_unreal_interruption_ends_following_and_restart_ignores_late_replies(self):
        start = len(self.socket.types())
        self.answer_unreal_entry(start)
        self.assertTrue(self.socket.sent[start]["enabled"])
        self.socket.push(sequence_state(1, True))
        mark = self.wait_for_sent(start + 1, ["realtime_pose"], "the first Sequence frame")
        self.socket.push(sequence_state(2, False, "SEQUENCE_USER_CONTROL"))
        self.wait_for_sent(mark, ["realtime_pose"], "resume after UE takes over")
        self.assertEqual("已停止跟随，UE 正在控制序列", self.view()["message"])
        self.assertEqual({}, self.socket.sent[mark].metadata)
        self.enter_sequence()
        self.socket.push(sequence_state(2, False))
        self.socket.push(dict(sequence_state(4, False), session_id=SESSION_ID + 1))
        self.socket.push(sequence_scene(2))
        self.wait_until(lambda: self.view()["selection_revision"] == 2, "new selection")
        self.assertTrue(self.view()["enabled"])
        self.assertEqual(3, self.view()["mode_revision"])
        self.assertEqual(1, self.socket.types().count("hello"))
        self.assertFalse(self.fake_cmds.currentTime.called and any(
            not call.kwargs.get("query") for call in self.fake_cmds.currentTime.call_args_list))
        self.fake_cmds.undoInfo.assert_not_called()
        self.fake_cmds.setAttr.assert_not_called()
        self.fake_cmds.lookThru.assert_not_called()

    def test_start_for_replaced_or_reopened_sequence_cannot_retarget_the_new_selection(self):
        mark = len(self.socket.types())
        self.controller.start_sequence()
        mark = self.wait_for_sent(mark, ["sequence_control"], "start A")
        self.assertEqual(1, self.socket.sent[mark - 1]["selection_revision"])
        self.socket.push(sequence_scene(2, "/Game/B.B"))
        self.socket.push(sequence_state(1, False, "SEQUENCE_UNAVAILABLE"))
        self.wait_until(lambda: not self.view()["pending"], "reject old selection")
        self.assertTrue(self.controller.actions()["cached"][0])
        self.assertEqual("B", self.view()["sequence_name"])
        self.socket.push(sequence_scene(3, "/Game/B.B"))
        self.socket.push(sequence_prompt(1, 2))
        self.wait_for_sent(mark, ["sequence_control"], "decline UE start for old selection")
        self.assertEqual(mtou_protocol.make_sequence_control(SESSION_ID, 2, 1, False, 24),
                         self.socket.sent[mark])
        self.assertFalse(self.view()["enabled"])
        self.assertTrue(self.controller.actions()["cached"][0])
        self.socket.push(sequence_state(2, False))
        self.wait_until(lambda: self.start_enabled()[0], "start available")
        self.enter_sequence()
        self.assertEqual(3, self.socket.sent[-2]["selection_revision"])

    def test_start_refusal_preserves_current_scene_and_releases_cache(self):
        mark = len(self.socket.types())
        self.controller.start_sequence()
        self.wait_for_sent(mark, ["sequence_control"], "a start request")
        self.socket.push(sequence_state(1, False, "SEQUENCE_RATE_MISMATCH"))
        self.wait_until(lambda: not self.view()["pending"], "rate mismatch")
        view = self.view()
        self.assertEqual(("Main", ("Stage", "Props"), "Hero", "Scene"),
                         (view["level"], view["sublevels"], view["target"], view["sequence_name"]))
        self.assertEqual("SEQUENCE_RATE_MISMATCH", view["code"])
        self.assertIn("帧率", view["message"])
        self.assertTrue(self.controller.actions()["cached"][0])
        self.assertTrue(self.session.is_ready)

    def test_input_revision_fences_the_old_connection_and_its_pending_notifications(self):
        self.enter_sequence()
        old = self.session
        old._route_reply(sequence_state(2, False, "SEQUENCE_USER_CONTROL"))
        self.controller._restart_for_input_change()
        self.assertFalse(old.is_ready)
        self.assertIsNotNone(self.controller._restart)
        self.flush()
        self.assertFalse(self.view()["enabled"])
        self.assertEqual(0, self.view()["mode_revision"])
        self.assertFalse(old.time_control.state == mtou_config.SEQUENCE_MODE)
        self.assertFalse(self.start_enabled()[0])


class CameraUpdateTests(ConnectionHarness):
    """Use a real sender and manifest parser, replacing only Maya scene edits."""

    @classmethod
    def setUpClass(cls):
        corpus = corpus_inputs()
        cls.manifest = corpus["two-shots-with-a-returning-cut"]["json"]
        cls.attachment = corpus["scene-included"]["json"]
        cls.source = json.loads(cls.manifest)["source"]

    def setUp(self):
        from mtou_livelink import camera_import

        self.host = camera_import
        self.apply_package = camera_import.apply_shot_package
        for name in ("read_imported_camera_state", "imported_camera_identity",
                     "apply_shot_package", "preview_shot_package", "apply_preview"):
            patcher = mock.patch.object(self.host, name)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.host.read_imported_camera_state.return_value = {}
        self.host.imported_camera_identity.return_value = ()
        self.imported = dict(self.source, camera_count=3)
        self.host.apply_shot_package.return_value = types.SimpleNamespace(
            state=self.imported, previous_time_unit="film", time_unit="23.976fps", scene_replaced=False, scene_skipped=False,
            retained_shots=(), previous_resolution=(640, 480), resolution=(1920, 1080))
        self.unit = "23.976fps"
        self.output = {"width": 1920, "height": 1080, "pixelAspect": 1.0,
                       "deviceAspectRatio": 16 / 9, "lockDeviceAspectRatio": False}
        self.locked = set()
        super().setUp()
        self.fake_cmds.currentUnit.side_effect = lambda **kw: "cm" if kw.get("linear") else self.unit
        self.fake_cmds.referenceQuery.return_value = False
        self.fake_cmds.lockNode.return_value = [False]
        self.fake_cmds.connectionInfo.return_value = ""
        self.fake_cmds.getAttr.side_effect = self.read_output
        self.selection = sequence_scene(2, self.source["sequence_path"])
        self.socket.push(self.selection)
        self.wait_until(lambda: self.view()["selection_revision"] == 2, "camera source")

    def read_output(self, plug, settable=False):
        node, attr = plug.split(".")
        self.assertEqual("defaultResolution", node)
        return attr not in self.locked if settable else self.output[attr]

    def request(self, number=1):
        mark = self.socket.types().count("camera_request")
        self.controller.update_camera()
        self.controller.update_camera()
        self.assertTrue(self.view()["camera_pending"])
        self.assertFalse(self.controller.actions()["update_camera"][0])
        self.wait_until(lambda: self.socket.types().count("camera_request") > mark, "camera request")
        request = [m for m in self.socket.sent if outgoing_type(m) == "camera_request"][-1]
        self.assertEqual(mtou_protocol.make_camera_request(
            SESSION_ID, self.view()["selection_revision"], number, self.source["sequence_path"]), request)
        return dict(request, type="camera_package", code="", message="", manifest=self.manifest)

    def respond(self, reply, code):
        self.socket.push(reply)
        self.wait_until(lambda: not self.view()["camera_pending"], "request completed")
        self.assertEqual(code, self.controller.snapshot()["diagnostic"].get("code"))

    def test_explicit_request_and_changed_reference_only_after_success(self):
        self.enter_sequence()
        self.host.apply_shot_package.side_effect = ShotPackageError("SHOT_IMPORT_APPLY_FAILED", "failed")
        self.respond(self.request(), "SHOT_IMPORT_APPLY_FAILED")
        self.assertEqual({}, self.controller.snapshot()["camera_import"])
        self.host.apply_shot_package.side_effect = None
        reply = self.request(2)
        self.socket.push(dict(reply, request_id=1))
        self.socket.push(dict(reply, session_id=SESSION_ID + 1))
        self.socket.push(dict(self.selection, shots_digest="a" * 64, digest_width=1920, digest_height=1080))
        self.wait_until(lambda: self.view()["shots_digest"] == "a" * 64, "digest before import")
        self.assertTrue(self.view()["camera_pending"])
        self.assertFalse(self.view()["camera_update_available"])
        self.assertEqual(1, self.socket.types().count("camera_reference"))
        self.socket.push(reply)
        self.wait_until(lambda: self.socket.types().count("camera_reference") == 2, "new reference")
        reference = [m for m in self.socket.sent if outgoing_type(m) == "camera_reference"][-1]
        self.assertEqual(mtou_protocol.make_camera_reference(
            SESSION_ID, self.source["sequence_path"], 1920, 1080, self.source["shots_digest"]), reference)
        self.assertTrue(self.view()["enabled"])
        self.assertTrue(self.view()["camera_update_available"])
        self.host.read_imported_camera_state.return_value = dict(self.imported, last_imported_at="new")
        self.controller._on_undo_redo()
        self.socket.push(sequence_scene(3, "/Game/Other.Other", shots_digest="b" * 64,
                                        digest_width=1920, digest_height=1080))
        self.wait_until(lambda: self.view()["selection_revision"] == 3, "other source")
        self.assertFalse(self.view()["camera_update_available"])
        self.assertFalse(self.controller.actions()["update_camera"][0])
        self.controller.update_camera()
        self.assertFalse(self.view()["camera_pending"])
        self.assertEqual("SHOT_IMPORT_SCENE_CONFLICT", self.controller.snapshot()["diagnostic"]["code"])
        self.assertEqual(2, self.socket.types().count("camera_reference"))
        self.assertEqual(2, self.socket.types().count("camera_request"))
        self.assertEqual(2, self.host.apply_shot_package.call_count)

    def camera_variant(self, width_scale, height_scale, focal_delta=0):
        manifest = json.loads(self.manifest)
        source = manifest["source"]
        source["output_resolution"]["width"] *= width_scale
        source["output_resolution"]["height"] *= height_scale
        for frame in manifest["frames"]:
            for size in ("output_resolution", "aperture_resolution"):
                frame["gate"][size]["x"] *= width_scale
                frame["gate"][size]["y"] *= height_scale
        manifest["frames"][1]["camera"]["focal_length_mm"] += focal_delta
        digests, source["shots_digest"] = shot_package._content_digests(
            source, manifest["shots"], manifest["frames"])
        for shot in manifest["shots"]:
            shot["content_digest"] = digests[shot["shot_id"]]
        return dict(shot_package.validate_shot_package(manifest).source, camera_count=3)

    def restore_camera(self, camera):
        mark = self.socket.types().count("camera_reference")
        self.host.read_imported_camera_state.return_value = camera
        self.controller._on_undo_redo()
        self.wait_until(lambda: self.socket.types().count("camera_reference") > mark, "camera reference")

    def describe_camera(self, camera, **fields):
        digest = camera["shots_digest"]
        resolution = camera["output_resolution"]
        self.socket.push(dict(self.selection, shots_digest=digest, digest_width=resolution["width"],
                              digest_height=resolution["height"], **fields))
        self.wait_until(lambda: self.view()["shots_digest"] == digest, "scene comparison")

    def test_camera_comparison_tracks_the_imported_resolution_through_undo_and_redo(self):
        large = self.camera_variant(2, 2)
        edited = self.camera_variant(2, 2, focal_delta=10)
        self.restore_camera(self.imported)
        self.describe_camera(self.imported)
        self.assertFalse(self.view()["camera_update_available"])
        result = self.host.apply_shot_package.return_value
        self.host.preview_shot_package.return_value = types.SimpleNamespace(
            package=types.SimpleNamespace(scene_path=None, source=self.source), redo=False,
            settings=("film", "film", (640, 480, 1), (640, 480, 1)))
        self.host.apply_preview.return_value = types.SimpleNamespace(
            **dict(vars(result), state=large, resolution=(3840, 2160)))
        self.controller.import_shot_package("large")
        self.assertFalse(self.view()["camera_update_available"])
        self.describe_camera(self.imported, sublevels=["Props"])
        self.wait_until(lambda: self.view()["sublevels"] == ("Props",), "repeated old comparison")
        self.assertFalse(self.view()["camera_update_available"])
        self.describe_camera(edited)
        self.assertTrue(self.view()["camera_update_available"])
        self.restore_camera(edited)
        self.assertFalse(self.view()["camera_update_available"])
        self.restore_camera(large)
        self.assertTrue(self.view()["camera_update_available"])
        self.restore_camera(self.imported)
        self.assertFalse(self.view()["camera_update_available"])
        self.describe_camera(self.imported)
        self.assertFalse(self.view()["camera_update_available"])
        self.restore_camera({})
        self.assertFalse(self.view()["camera_update_available"])
        self.restore_camera(large)
        self.assertFalse(self.view()["camera_update_available"])
        self.describe_camera(large)
        self.assertFalse(self.view()["camera_update_available"])

    def test_delayed_comparison_after_rapid_undo_must_not_mask_a_live_edit(self):
        self.enter_sequence()
        self.restore_camera(self.imported)
        self.describe_camera(self.imported)
        self.restore_camera(self.camera_variant(2, 2))
        self.restore_camera(self.imported)
        # Both replies describe the same previously unseen edit at different resolutions.
        with self.subTest(reply="late 4K"):
            self.describe_camera(self.camera_variant(2, 2, focal_delta=10), sublevels=["Props"])
            self.assertEqual(("Props",), self.view()["sublevels"])
            self.assertFalse(self.view()["camera_update_available"])
        with self.subTest(reply="current HD"):
            self.describe_camera(self.camera_variant(1, 1, focal_delta=10))
            self.assertTrue(self.view()["camera_update_available"])
        self.assertTrue(self.view()["enabled"])
        self.controller.disconnect()
        self.assertFalse(self.view()["camera_update_available"])

    def test_matching_only_one_camera_dimension_cannot_trigger_an_update(self):
        self.restore_camera(self.imported)
        for scale in ((2, 1), (1, 2)):
            with self.subTest(scale=scale):
                self.describe_camera(self.camera_variant(*scale))
                self.assertFalse(self.view()["camera_update_available"])

    def test_malformed_wrong_source_attachment_and_refusal_can_be_retried(self):
        wrong = json.loads(self.manifest)
        wrong["source"]["sequence_path"] = "/Game/Other.Other"
        file_path = str(pathlib.Path("camera/manifest.json").resolve())
        for index, manifest in enumerate((file_path, self.attachment,
                                          json.dumps(wrong), '{"schema": NaN}'), 1):
            self.respond(dict(self.request(index), manifest=manifest), "SHOT_PACKAGE_INVALID_FIELD")
            self.assertTrue(self.controller.actions()["update_camera"][0])
        self.respond(dict(self.request(5), manifest="", code="CAMERA_PACKAGE_TOO_LARGE",
                          message="too large"), "CAMERA_PACKAGE_TOO_LARGE")
        self.host.apply_shot_package.assert_not_called()
        self.assertEqual(1, self.socket.types().count("camera_reference"))
        self.assertTrue(self.controller.actions()["update_camera"][0])

    def test_playback_starts_or_camera_identity_changes_before_the_reply(self):
        response = self.request()
        self.fake_cmds.play.return_value = True
        self.respond(response, "CAMERA_UPDATE_BUSY")
        self.assertFalse(self.controller.actions()["update_camera"][0])
        self.fake_cmds.play.return_value = False
        response = self.request(2)
        self.host.imported_camera_identity.return_value = ("recreated",)
        self.respond(response, "CAMERA_UPDATE_EXPIRED")
        response = self.request(3)
        self.host.read_imported_camera_state.return_value = dict(self.source, camera_count=3)
        self.respond(response, "CAMERA_UPDATE_EXPIRED")
        response = self.request(4)
        self.host.read_imported_camera_state.return_value = dict(self.source, camera_count=3,
                                                               shots_digest="f" * 64)
        self.respond(response, "CAMERA_UPDATE_EXPIRED")
        self.host.apply_shot_package.assert_not_called()
        self.assertTrue(self.controller.actions()["update_camera"][0])

    def test_actual_render_settings_and_frame_rate_must_still_match_on_reply(self):
        self.host.read_imported_camera_state.return_value = dict(self.source, camera_count=3)
        self.host.apply_shot_package.side_effect = ShotPackageError("SHOT_IMPORT_APPLY_FAILED", "stale")
        fields = ("time", "width", "height", "pixelAspect", "deviceAspectRatio", "lockDeviceAspectRatio")
        for number, field in enumerate(fields, 1):
            with self.subTest(field=field):
                reply = self.request(number)
                if field == "time":
                    self.unit = "ntsc"
                else:
                    self.output[field] += 1
                self.respond(reply, "CAMERA_UPDATE_EXPIRED")
                self.assertTrue(self.controller.actions()["update_camera"][0])
                self.host.apply_shot_package.assert_not_called()
        # A deliberate retry may replace the settings the animator just chose.
        self.host.apply_shot_package.side_effect = None
        reply = self.request(len(fields) + 1)
        self.socket.push(reply)
        self.wait_until(lambda: self.view()["camera_preview"], "changed settings shown")
        self.controller.apply_camera_update()
        self.wait_until(lambda: self.socket.types().count("camera_request") == len(fields) + 2,
                        "fresh camera request")
        self.respond(dict(reply, request_id=len(fields) + 2), None)
        self.assertEqual("success", self.controller.snapshot()["diagnostic"]["outcome"])
        self.assertEqual(1, self.host.apply_shot_package.call_count)

    def test_camera_confirmation_rechecks_target_and_fences_late_reply(self):
        self.unit = "film"
        reply = self.request()
        self.socket.push(reply)
        self.wait_until(lambda: self.view()["camera_preview"], "preview before confirmation")
        self.controller.apply_camera_update()
        self.controller.apply_camera_update()
        self.wait_until(lambda: self.socket.types().count("camera_request") == 2, "one verification")
        self.output["width"] += 1
        self.respond(dict(reply, request_id=2), "CAMERA_UPDATE_EXPIRED")
        self.host.apply_shot_package.assert_not_called()
        self.socket.push(self.request(3))
        self.wait_until(lambda: self.view()["camera_preview"], "new preview")
        self.controller.apply_camera_update()
        self.wait_until(lambda: self.socket.types().count("camera_request") == 4, "new verification")
        self.controller.disconnect()
        self.controller._receive_sequence(self.session, dict(reply, request_id=4))
        self.host.apply_shot_package.assert_not_called()
        self.assertFalse(self.view()["camera_pending"])

    def test_locked_or_driven_resolution_blocks_the_request_and_any_late_reply(self):
        self.locked.add("width")
        self.controller.update_camera()
        self.assertFalse(self.view()["camera_pending"])
        self.assertEqual("SHOT_IMPORT_SCENE_MODIFIED", self.controller.snapshot()["diagnostic"]["code"])
        self.locked.clear()
        self.fake_cmds.connectionInfo.return_value = "external.output"
        self.controller.update_camera()
        self.assertFalse(self.view()["camera_pending"])
        self.fake_cmds.connectionInfo.return_value = ""
        self.fake_cmds.lockNode.return_value = [True]
        self.controller.update_camera()
        self.assertFalse(self.view()["camera_pending"])
        self.assertNotIn("camera_request", self.socket.types())
        self.fake_cmds.lockNode.return_value = [False]
        reply = self.request()
        self.locked.add("pixelAspect")
        self.respond(reply, "CAMERA_UPDATE_EXPIRED")
        self.locked.clear()
        reply = self.request(2)
        self.fake_cmds.connectionInfo.return_value = "external.output"
        self.respond(reply, "CAMERA_UPDATE_EXPIRED")
        self.host.apply_shot_package.assert_not_called()
        self.assertTrue(self.controller.actions()["update_camera"][0])

    def test_selection_reopened_even_when_its_callback_is_behind_the_package(self):
        reply = self.request()
        # The sender has seen both messages before Maya runs its main-thread queue.
        self.session._route_reply(reply)
        self.session._route_reply(dict(self.selection, selection_revision=3))
        self.assertEqual(2, self.view()["selection_revision"])
        self.assertEqual(3, self.session.latest_selection_revision)
        self.flush()
        self.assertEqual("CAMERA_UPDATE_EXPIRED", self.controller.snapshot()["diagnostic"]["code"])
        self.assertFalse(self.view()["camera_pending"])
        reply = self.request(2)
        self.socket.push(dict(self.selection, selection_revision=4))
        self.wait_until(lambda: not self.view()["camera_pending"], "superseded request")
        self.session._route_reply(reply)
        self.flush()
        self.host.apply_shot_package.assert_not_called()
        self.assertTrue(self.controller.actions()["update_camera"][0])

    def test_selection_reopened_while_building_camera_keys_cannot_start_an_edit(self):
        self.fake_cmds.upAxis.return_value = "y"
        self.fake_cmds.undoInfo.side_effect = lambda **kw: bool(kw.get("redoQueueEmpty"))
        reply = self.request()
        self.host.apply_shot_package.side_effect = self.apply_package
        self.fake_cmds.objExists.return_value = False
        self.fake_cmds.ls.return_value = []
        self.fake_om.MGlobal = mock.Mock()
        received = threading.Event()
        build = self.host.build_import_plan

        def defer(callback):
            self.deferred.append(callback)
            if self.session.latest_selection_revision == 3:
                received.set()

        def build_keys(*args, **kwargs):
            plan = build(*args, **kwargs)
            self.socket.push(dict(self.selection, selection_revision=3))
            self.assertTrue(received.wait(WAIT_SECONDS))
            self.assertEqual(2, self.view()["selection_revision"])
            return plan

        self.fake_cmds.evalDeferred.side_effect = defer
        with mock.patch.object(self.host, "build_import_plan", build_keys):
            self.socket.push(reply)
            self.wait_until(lambda: self.view()["selection_revision"] == 3, "reopened sequence")
        self.fake_cmds.createNode.assert_not_called()
        self.fake_cmds.setAttr.assert_not_called()
        self.assertTrue(all(call.kwargs.get("query") for call in self.fake_cmds.undoInfo.call_args_list))
        self.assertEqual("CAMERA_UPDATE_EXPIRED", self.controller.snapshot()["diagnostic"]["code"])
        self.assertFalse(self.view()["camera_pending"])
        self.assertTrue(self.controller.actions()["update_camera"][0])
        self.host.apply_shot_package.side_effect = None
        self.socket.push(self.request(2))
        self.wait_until(lambda: not self.view()["camera_pending"], "retry completed")
        self.assertEqual("success", self.controller.snapshot()["diagnostic"]["outcome"])

    def test_switching_to_cache_or_starting_capture_cancels_an_inflight_update(self):
        reply = self.request()
        self.mode(mtou_config.CACHED_MODE)
        self.assertFalse(self.view()["camera_pending"])
        self.session._route_reply(reply)
        self.flush()
        self.mode(mtou_config.REALTIME_MODE)
        self.wait_until(lambda: not self.session.time_control.cache_holds_connection(), "cache clear")
        reply = self.request(2)
        # Exercise the capture observer independently of the panel's mode action.
        self.controller._cached_playback.enter()
        self.controller._cached_playback.capture(capture_range=(1, 3))
        self.assertFalse(self.view()["camera_pending"])
        self.assertFalse(self.controller.actions()["update_camera"][0])
        self.session._route_reply(reply)
        self.flush()
        self.host.apply_shot_package.assert_not_called()

    def test_online_update_waits_for_cache_clear_but_file_import_and_follow_remain_independent(self):
        def assert_blocked():
            enabled, reason = self.controller.actions()["update_camera"]
            self.assertFalse(enabled)
            self.assertIn("实时", reason)
            self.assertIn("清除", reason)
            self.controller.update_camera()
            self.assertFalse(self.view()["camera_pending"])
            self.assertEqual("CACHE_NOT_CLEARED", self.controller.snapshot()["diagnostic"]["code"])
            self.assertNotIn("camera_request", self.socket.types())

        self.mode(mtou_config.CACHED_MODE)
        assert_blocked()
        self.assertTrue(self.controller.actions()["import_camera"][0])
        self.host.preview_shot_package.side_effect = ShotPackageError("SHOT_PACKAGE_INVALID_FIELD", "invalid")
        self.controller.import_shot_package("offline")
        self.host.preview_shot_package.assert_called_once_with("offline")
        self.socket.held_clears = []
        self.mode(mtou_config.REALTIME_MODE)
        self.wait_until(lambda: self.socket.held_clears, "the pending cache clear")
        assert_blocked()
        self.socket.confirm_clear(self.socket.held_clears.pop())
        self.wait_until(lambda: self.controller.actions()["update_camera"][0]
                        and self.socket.types()[-1] == "realtime_pose", "online update and live pose restored")
        self.assertEqual({}, self.socket.sent[-1].metadata)
        self.enter_sequence()
        response = self.request()
        self.respond(dict(response, manifest="", code="CACHE_NOT_CLEARED", message="busy"), "CACHE_NOT_CLEARED")
        self.assertTrue(self.view()["enabled"])
        self.assertTrue(self.controller.actions()["update_camera"][0])

    def test_late_camera_reply_during_cache_entry_and_capture_cannot_apply(self):
        reply = self.request()
        self.controller._cached_playback.enter()
        self.respond(reply, "CACHE_NOT_CLEARED")
        self.host.apply_shot_package.assert_not_called()
        self.controller._cached_playback.capture(capture_range=(1, 3))
        self.assertFalse(self.controller.actions()["update_camera"][0])
        self.controller.update_camera()
        self.assertFalse(self.view()["camera_pending"])
        self.assertEqual("CACHE_NOT_CLEARED", self.controller.snapshot()["diagnostic"]["code"])
        self.assertEqual(1, self.socket.types().count("camera_request"))

    def test_disconnect_before_the_main_thread_runs_fences_the_reply(self):
        self.session._route_reply(self.request())
        self.controller.disconnect()
        self.flush()
        self.assertFalse(self.view()["camera_pending"])
        self.host.apply_shot_package.assert_not_called()


class SequenceAfterCachedTests(ConnectionHarness):
    def test_entry_is_refused_during_cached_playback_and_until_the_clear_is_confirmed(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        enabled, tooltip = self.start_enabled()
        self.assertFalse(enabled)
        self.assertIn("返回实时", tooltip)
        self.controller.start_sequence()
        self.socket.held_clears = []
        self.mode(mtou_config.REALTIME_MODE)
        mark = self.wait_for_sent(mark, ["cache_clear"], "the cache clear")
        self.tick()
        self.assertEqual(mtou_config.CACHED_MODE, self.session.time_control.state)
        self.assertFalse(self.start_enabled()[0])
        self.controller.start_sequence()
        self.assertNotIn("sequence_control", self.socket.types())
        self.answer_unreal_entry(mark)
        self.assertFalse(self.socket.sent[mark]["enabled"])
        self.socket.push(sequence_state(1, False, "CACHE_NOT_CLEARED"))
        self.wait_until(lambda: not self.view()["pending"], "end the refused start")
        self.assertEqual(mtou_config.CACHED_MODE, self.controller._mode)
        clear_id = self.socket.held_clears.pop()
        self.socket.confirm_clear(clear_id + 1)
        self.fire_timers()
        self.assertEqual(mtou_config.CACHED_MODE, self.session.time_control.state)
        self.socket.confirm_clear(clear_id)
        self.wait_until(lambda: self.start_enabled()[0] and self.socket.types()[-1] == "realtime_pose",
                        "resume ordinary realtime after cache clear")
        self.enter_sequence()
        self.assertEqual(mtou_config.SEQUENCE_MODE, self.controller._mode)

    def test_full_control_queue_disconnects_instead_of_resuming_realtime(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        worker = self.session._worker

        with mock.patch.object(worker, "_pop_stream_packet", return_value=(None, None, False)):
            for _ in range(mtou_config.MAX_CONTROL_QUEUE):
                self.session.submit_cached(mtou_protocol.make_cache_enter_message())
            self.assertEqual(mtou_config.MAX_CONTROL_QUEUE, worker.ordered_pending())
            self.mode(mtou_config.REALTIME_MODE)
            self.wait_until(lambda: self.socket.closed and self.controller._session is None,
                            "Maya to close a connection whose cache cannot be cleared")

        self.assertEqual([], self.sent_after(mark))
        self.assertEqual("STREAM_INTERRUPTED", self.controller._last_diagnostic["code"])

    def test_unconfirmed_clear_times_out_and_disconnects_without_a_live_pose(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        self.socket.held_clears = []
        self.mode(mtou_config.REALTIME_MODE)
        mark = self.wait_for_sent(mark, ["cache_clear"], "the cache clear")
        self.controller._cached_playback._clear_wait_deadline = time.monotonic() - 1
        self.wait_until(lambda: self.socket.closed and self.controller._session is None,
                        "Maya to close the connection after the missing confirmation")
        self.assertEqual([], self.sent_after(mark))
        self.assertEqual("STREAM_INTERRUPTED", self.controller._last_diagnostic["code"])

    def test_a_confirmation_that_arrives_before_the_release_still_frees_the_entry(self):
        # The clear is queued before the cache releases its lease, so the
        # sender thread may report Unreal's confirmation first.
        control = self.session.time_control
        worker = self.session._worker
        confirmed = threading.Event()
        route = worker._on_reply

        def route_then_signal(reply):
            routed = route(reply)
            if reply.get("type") == "cache_cleared":
                confirmed.set()
            return routed

        release = control.release

        def release_after_the_confirmation(lease, clear_id=None):
            if clear_id is not None:
                self.assertTrue(confirmed.wait(WAIT_SECONDS),
                                "the sender thread to report the clear")
            return release(lease, clear_id)

        worker._on_reply = route_then_signal
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(start, ["cache_enter"], "the cached entry")

        with mock.patch.object(control, "release", release_after_the_confirmation):
            self.mode(mtou_config.REALTIME_MODE)

        self.wait_for_sent(mark, ["cache_clear"], "the cache clear")
        self.assertIsNone(control.pending_clear())
        self.assertFalse(control.cache_holds_connection())
        self.assertTrue(self.start_enabled()[0])


class UnrealDuringCachedTests(ConnectionHarness):
    """Unreal's statements reach the panel while Cached Playback holds time."""

    def enter_cached(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        return self.wait_for_sent(start, ["cache_enter"], "the cached entry")

    def test_an_unreal_entry_is_refused_at_once_and_the_cache_keeps_time(self):
        mark = self.enter_cached()
        view = self.controller._cached_playback.view

        self.answer_unreal_entry(mark)

        refusal = self.socket.sent[mark]
        self.assertEqual(mtou_protocol.make_sequence_control(SESSION_ID, 1, 0, False, 24), refusal)
        self.assertFalse(self.view()["enabled"])
        self.assertEqual(mtou_config.CACHED_MODE, self.session.time_control.state)
        self.assertEqual(view.state, self.controller._cached_playback.view.state)
        self.assertNotIn("cache_clear", self.sent_after(mark))


class DuringUploadTests(ConnectionHarness):
    """A real capture whose upload Unreal has received but not yet made Ready."""

    CAPTURE_RANGE = (1, 3)

    def start_upload(self):
        """Capture three frames and send them; return the mark after cache_end."""
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        cached = self.controller._cached_playback
        cached.capture(capture_range=self.CAPTURE_RANGE)
        self.wait_until(lambda: (self.fire_timers() or "cache_end" in self.socket.types()),
                        "the upload to reach cache_end")
        self.assertEqual("uploading", cached._phase)
        return len(self.socket.types())

    def ready_switch(self):
        self.start_upload()
        self.make_ready()
        self.assertFalse(self.start_enabled()[0])
        self.socket.push(mtou_protocol.cache_follow_notice("support", SESSION_ID))
        self.wait_until(lambda: self.start_enabled()[0] and self.socket.types()[-1] == "extension",
                        "both hosts support cache checks")
        self.socket.held_clears = []
        return self.controller._cached_playback

    def switch_check(self, intent=0):
        mark = len(self.socket.types())
        if intent:
            self.socket.push(mtou_protocol.cache_follow_notice(
                "intent", SESSION_ID, selection_revision=1, mode_revision=0, set_revision=1,
                upload_id=1, play_id=0, intent_id=intent, request_id=0, scene_fps=24))
        else:
            self.controller.start_sequence()
        self.wait_for_sent(mark, ["extension"], "read-only check")
        check = self.socket.sent[mark]["payload"]
        self.assertEqual("check", check["event"])
        self.assertEqual(intent, check["intent_id"])
        return dict(self.socket.sent[mark], payload=dict(check, event="result", code="", message=""))

    def approve_switch(self, result):
        mark = len(self.socket.types())
        self.socket.push(result)
        self.wait_for_sent(mark, ["extension"], "Maya accepts the check")
        self.assertEqual("accept", self.socket.sent[mark]["payload"]["event"])
        self.socket.push(dict(result, payload=dict(result["payload"], event="confirmed")))
        return mark + 1

    def test_switch_v1_peer_keeps_manual_exit_path(self):
        self.start_upload()
        self.make_ready()
        self.socket.push(dict(mtou_protocol.cache_follow_notice("support", SESSION_ID), name="cache_follow_v1"))
        self.socket.push(dict(sequence_scene(), level="Marker"))
        self.wait_until(lambda: self.view()["level"] == "Marker", "legacy notice")
        self.assertFalse(self.start_enabled()[0])
        self.assertNotIn("extension", self.socket.types())
        self.mode(mtou_config.REALTIME_MODE)
        self.wait_until(lambda: self.socket.types()[-1] == "realtime_pose", "manual exit")
        self.enter_sequence()

    def test_switch_stale_grant_and_cancel_cannot_retire_a_retry(self):
        cache = self.ready_switch()
        first = self.switch_check()
        mark = len(self.socket.types())
        self.socket.push(first)
        self.wait_for_sent(mark, ["extension"], "accept")
        self.controller.stop_sequence()
        self.wait_for_sent(mark + 1, ["extension"], "cancel")
        second = self.switch_check()
        self.socket.push(second)
        self.socket.push(dict(first, payload=dict(first["payload"], event="confirmed")))
        self.socket.push(dict(first, payload=dict(first["payload"], event="cancel")))
        self.socket.push(dict(sequence_scene(), level="Marker"))
        self.wait_until(lambda: self.view()["level"] == "Marker", "old notices")
        self.assertEqual(cache.READY, cache.view.state)
        self.assertTrue(self.view()["pending"])
        self.assertIn("否则保留缓存", self.view()["message"])
        self.socket.push(dict(second, payload=dict(second["payload"], event="confirmed")))
        self.wait_until(lambda: self.socket.held_clears, "fresh exit")

    def test_switch_result_queued_before_ue_cancel_does_not_clear(self):
        cache = self.ready_switch()
        result = self.switch_check(intent=1)
        mark = len(self.socket.types())
        self.socket.push(result)
        self.socket.push(dict(result, payload=dict(result["payload"], event="cancel")))
        self.socket.push(dict(sequence_scene(), level="Marker"))
        self.wait_until(lambda: self.view()["level"] == "Marker", "queued cancellation")
        self.assertNotIn("cache_clear", self.sent_after(mark))
        self.assertEqual(cache.READY, cache.view.state)
        self.assertFalse(self.view()["pending"])

    def test_switch_from_unreal_waits_for_matching_clear_and_publishes_first_pose(self):
        cache = self.ready_switch()
        result = self.switch_check(intent=1)
        self.controller.start_sequence()
        mark = self.approve_switch(result)
        self.wait_for_sent(mark, ["cache_clear"], "approved cache exit")
        clear = self.socket.held_clears.pop()
        self.socket.confirm_clear(clear + 1)
        self.socket.push(result)
        self.socket.push(sequence_scene())
        self.fire_timers()
        self.assertEqual(["cache_clear"], self.sent_after(mark))
        self.socket.push(dict(type="cache_cleared", clear_id=clear, upload_id=1, play_id=0))
        self.wait_until(lambda: "sequence_control" in self.sent_after(mark), "start after clear")
        self.assertEqual(cache.REALTIME, cache.view.state)
        control = next(row for row in self.socket.sent[mark:] if isinstance(row, dict)
                       and row["type"] == "sequence_control")
        self.assertEqual(mtou_protocol.make_sequence_control(SESSION_ID, 1, 0, True, 24), control)
        mark = len(self.socket.types())
        self.socket.push(sequence_state(1, True))
        self.wait_until(lambda: any(getattr(row, "metadata", None) == {"mode_revision": 1}
                                    for row in self.socket.sent[mark:]), "first follow pose")
        first = next(row for row in self.socket.sent[mark:] if getattr(row, "metadata", None))
        self.assertEqual((1, {"mode_revision": 1}), (first.maya_frame, first.metadata))

    def test_switch_survives_a_failed_realtime_notification(self):
        cache = self.ready_switch()
        mark = self.approve_switch(self.switch_check())
        self.wait_until(lambda: self.socket.held_clears, "cache exit")
        failures = []

        def fail_once(snapshot):
            if snapshot["cache"].state == cache.REALTIME and not failures:
                failures.append(snapshot["sequence"]["switching"])
                raise RuntimeError("failed realtime notification")

        self.addCleanup(self.controller.subscribe(fail_once))
        clear = self.socket.held_clears.pop()
        self.socket.push(dict(type="cache_cleared", clear_id=clear, upload_id=1, play_id=0))
        self.wait_until(lambda: failures, "observer at cache release")
        self.assertEqual([True], failures)
        self.assertIn("failed realtime notification", str(self.fake_cmds.warning.call_args))
        self.wait_until(lambda: "sequence_control" in self.sent_after(mark), "automatic start")
        self.socket.push(sequence_state(1, True))
        self.wait_until(lambda: self.view()["enabled"], "follow")
        self.assertEqual(1, self.sent_after(mark).count("sequence_control"))

    def test_cancel_in_realtime_notification_keeps_the_new_start(self):
        cache = self.ready_switch()
        mark = self.approve_switch(self.switch_check())
        self.wait_until(lambda: self.socket.held_clears, "cache exit")

        def replace_intent(snapshot):
            if snapshot["cache"].state == cache.REALTIME:
                unsubscribe()
                self.controller.stop_sequence()
                self.controller.start_sequence()

        unsubscribe = self.controller.subscribe(replace_intent)
        self.socket.push(dict(type="cache_cleared", clear_id=self.socket.held_clears.pop(), upload_id=1, play_id=0))
        self.wait_until(lambda: "sequence_control" in self.sent_after(mark), "new start")
        self.assertEqual(["cancel"], [row["payload"]["event"] for row in self.socket.sent[mark:]
                                      if isinstance(row, dict) and row["type"] == "extension"])
        self.assertEqual(mtou_controller.text("sequence_starting"), self.view()["message"])
        self.assertEqual(1, self.sent_after(mark).count("sequence_control"))

    def test_changed_rate_at_clear_blocks_follow(self):
        cache = self.ready_switch()
        mark = self.approve_switch(self.switch_check())
        self.wait_until(lambda: self.socket.held_clears, "cache exit")

        def change_rate(snapshot):
            if snapshot["cache"].state == cache.REALTIME:
                self.fake_cmds.currentUnit.side_effect = lambda **kw: "cm" if kw.get("linear") else "ntsc"

        self.addCleanup(self.controller.subscribe(change_rate))
        self.socket.push(dict(type="cache_cleared", clear_id=self.socket.held_clears.pop(), upload_id=1, play_id=0))
        self.wait_until(lambda: self.start_enabled()[0], "return to realtime")
        self.assertEqual("SEQUENCE_UNAVAILABLE", self.view()["code"])
        self.assertNotIn("sequence_control", self.sent_after(mark))

    def test_switch_cancellation_rejection_expiry_and_stale_result_keep_position(self):
        cache = self.ready_switch()
        self.socket.push(dict(type="cache_playing", upload_id=1, play_id=1, loop=True))
        self.socket.push(dict(type="cache_paused", play_id=1, source_frame=2, applied_frames=2))
        self.wait_until(lambda: cache.view.state == cache.PAUSED, "pause")
        held = cache.view
        mark = len(self.socket.types())
        old = self.switch_check()
        self.controller.stop_sequence()
        self.wait_until(lambda: self.socket.types().count("extension") == 3, "cancel notification")
        second = self.switch_check()
        self.assertNotEqual(old["payload"]["request_id"], second["payload"]["request_id"])
        self.socket.push(old)
        second["payload"].update(code="SEQUENCE_RATE_MISMATCH", message="wrong fps")
        self.socket.push(second)
        self.wait_until(lambda: self.view()["message"] == "wrong fps", "refusal")
        self.wait_until(lambda: self.socket.types().count("extension") == 5, "check retired")
        late = self.switch_check()
        self.controller._sequence.switch_deadline = 0
        self.fire_timers()
        self.socket.push(late)
        self.socket.push(sequence_scene(2))
        self.wait_until(lambda: self.view()["selection_revision"] == 2, "late answer drained")
        self.assertEqual(held, cache.view)
        self.assertNotIn("cache_clear", self.sent_after(mark))
        self.assertNotIn("sequence_control", self.sent_after(mark))
        self.assertTrue(self.start_enabled()[0])

    def check_retry_during_expiry(self, event, code=""):
        cache = self.ready_switch()
        self.socket.push(dict(type="cache_playing", upload_id=1, play_id=1, loop=True))
        self.socket.push(dict(type="cache_paused", play_id=1, source_frame=2, applied_frames=2))
        self.wait_until(lambda: cache.view.state == cache.PAUSED, "pause")
        held = cache.view
        self.assertEqual((True, 2), (held.loop_enabled, held.source_frame))
        old = self.switch_check()
        if event == "confirmed":
            mark = len(self.socket.sent)
            self.socket.push(old)
            self.wait_for_sent(mark, ["extension"], "first acceptance")
            self.assertEqual("accept", self.socket.sent[mark]["payload"]["event"])
        late = dict(old, payload=dict(old["payload"], event=event, code=code, message="refused" if code else ""))

        def retry(snapshot):
            if snapshot["sequence"]["code"] == "SEQUENCE_UNAVAILABLE":
                unsubscribe()
                self.controller.start_sequence()

        unsubscribe = self.controller.subscribe(retry)
        mark = len(self.socket.sent)
        # Deliver at the deadline, before a timer can retire the request separately.
        self.controller._sequence.switch_deadline = 0
        with mock.patch.object(self.session, "submit_sequence", wraps=self.session.submit_sequence) as submit:
            self.controller._receive_sequence(self.session, late)
            events = [call.args[0]["payload"]["event"] for call in submit.call_args_list]
            self.assertEqual(["cancel", "check"], events)
        self.assertEqual(cache.PAUSED, cache.view.state)
        self.assertEqual(held, cache.view)
        self.assertTrue(self.view()["switching"])
        self.wait_for_sent(mark, ["extension", "extension"], "timeout and retry")
        check = self.socket.sent[mark + 1]
        self.assertNotEqual(old["payload"]["request_id"], check["payload"]["request_id"])
        self.socket.push(late)
        result = dict(check, payload=dict(check["payload"], event="result", code="", message=""))
        start = self.approve_switch(result)
        self.wait_for_sent(start, ["cache_clear"], "retry's own confirmation")
        self.assertEqual(1, self.sent_after(mark).count("cache_clear"))
        self.assertNotIn("sequence_control", self.sent_after(mark))
        self.socket.push(dict(type="cache_cleared", clear_id=self.socket.held_clears.pop(), upload_id=1, play_id=1))
        self.wait_until(lambda: "sequence_control" in self.sent_after(mark), "start the retry")
        self.socket.push(sequence_state(1, True))
        self.wait_until(lambda: self.view()["enabled"], "follow on the original connection")
        self.assertEqual(1, self.sent_after(mark).count("sequence_control"))

    def test_retry_during_expiry_ignores_old_permission(self):
        self.check_retry_during_expiry("confirmed")

    def test_retry_during_expiry_ignores_old_result(self):
        self.check_retry_during_expiry("result")

    def test_retry_during_expiry_ignores_old_refusal(self):
        self.check_retry_during_expiry("result", "SEQUENCE_RATE_MISMATCH")

    def test_switch_after_clear_selection_change_does_not_follow_and_can_retry(self):
        self.ready_switch()
        approval = self.switch_check()
        mark = self.approve_switch(approval)
        self.wait_for_sent(mark, ["cache_clear"], "approved cache exit")
        self.socket.push(sequence_scene(2, "/Game/Other.Other"))
        self.wait_until(lambda: self.view()["selection_revision"] == 2, "new selection")
        self.socket.push(dict(type="cache_cleared", clear_id=self.socket.held_clears[0], upload_id=1, play_id=0))
        self.wait_until(lambda: not self.session.time_control.cache_holds_connection(), "clear")
        self.assertNotIn("sequence_control", self.sent_after(mark))
        self.wait_until(lambda: self.socket.types()[-1] == "realtime_pose", "resume")
        self.enter_sequence()

    def test_switch_ignores_unknown_notification_bad_result_and_repeated_intent(self):
        cache = self.ready_switch()
        approval = self.switch_check(intent=1)
        mark = len(self.socket.types())
        self.socket.push(dict(approval, name="future_follow_notice"))
        self.socket.push(dict(approval, payload=dict(approval["payload"], request_id=True)))
        self.socket.push(dict(approval, payload=dict(approval["payload"], set_revision=2)))
        self.socket.push(dict(approval, payload=dict(approval["payload"], event="cancel", request_id=0)))
        self.socket.push(dict(approval, payload=dict(approval["payload"], event="intent", request_id=0)))
        self.socket.push(sequence_scene(2))
        self.wait_until(lambda: self.view()["selection_revision"] == 2, "all notices drained")
        self.assertFalse(self.view()["pending"])
        self.assertEqual(cache.READY, cache.view.state)
        self.assertNotIn("cache_clear", self.sent_after(mark))
        self.assertFalse(any(row.get("payload", {}).get("event") == "check"
                             for row in self.socket.sent[mark:] if isinstance(row, dict)))

    def test_switch_cancel_after_submission_and_wrong_release_identity_return_to_realtime(self):
        cache = self.ready_switch()
        approval = self.switch_check()
        self.approve_switch(approval)
        self.wait_until(lambda: self.socket.held_clears, "cache exit")
        self.controller.stop_sequence()
        old_clear = dict(type="cache_cleared", clear_id=self.socket.held_clears.pop(), upload_id=1, play_id=0)
        self.socket.push(old_clear)
        self.wait_until(lambda: self.socket.types()[-1] == "realtime_pose", "cancelled exit")
        self.assertNotIn("sequence_control", self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        self.controller.upload_cache()
        self.wait_until(lambda: self.socket.types().count("cache_end") == 2, "second upload")
        self.make_ready()
        second = self.switch_check()
        self.socket.push(old_clear)
        self.socket.push(dict(approval, payload=dict(approval["payload"], event="cancel")))
        self.approve_switch(second)
        self.wait_until(lambda: self.socket.held_clears, "second exit")
        self.socket.push(old_clear)
        self.socket.push(dict(type="cache_cleared", clear_id=self.socket.held_clears.pop(), upload_id=1, play_id=0))
        self.wait_until(lambda: cache.view.state == cache.REALTIME, "wrong cache identity")
        self.assertNotIn("sequence_control", self.socket.types())
        self.assertTrue(self.start_enabled()[0])

    def test_switch_unconfirmed_clear_disconnects_without_a_start(self):
        cache = self.ready_switch()
        approval = self.switch_check()
        mark = self.approve_switch(approval)
        self.wait_for_sent(mark, ["cache_clear"], "approved cache exit")
        cache._clear_wait_deadline = 0
        self.wait_until(lambda: self.socket.closed and self.controller._session is None, "disconnect")
        self.assertNotIn("sequence_control", self.sent_after(mark))

    def test_cancel_upload_then_explicit_retry_ignores_old_ready_and_clear(self):
        mark = self.start_upload()
        cache = self.controller._cached_playback
        previous = cache._active_upload_id
        summary = cache.view.cache_summary
        self.assertFalse(self.controller.actions()["capture"][0])
        self.assertTrue(self.controller.actions()["cancel"][0])
        self.controller.capture_cache()
        self.controller.upload_cache()
        self.socket.held_clears = []
        self.controller.cancel_capture()
        self.controller.cancel_capture()
        self.assertEqual(cache.CLEARING, cache.view.state)
        self.wait_for_sent(mark, ["cache_clear"], "one cancellation")
        self.assertEqual(1, len(self.socket.held_clears))
        clear = self.socket.held_clears.pop()
        self.socket.confirm_clear(clear)
        self.wait_for_sent(mark + 1, ["realtime_pose"], "realtime restored")
        self.assertEqual(summary, cache.view.cache_summary)
        self.mode(mtou_config.CACHED_MODE)
        self.assertTrue(self.controller.actions()["upload"][0])
        self.controller.upload_cache()
        self.wait_until(lambda: self.socket.types().count("cache_end") == 2, "retry")
        self.assertGreater(cache._active_upload_id, previous)
        self.socket.confirm_clear(clear)
        self.socket.push({"type": "cache_ready", "upload_id": previous,
                          "revision": REVISION, "frame_count": summary.frame_count})
        self.socket.push(sequence_scene(2))
        self.wait_until(lambda: self.view()["selection_revision"] == 2, "late messages drained")
        self.assertEqual(cache.UPLOADING, cache.view.state)
        self.make_ready()
        self.assertEqual(summary, cache.view.cache_summary)

    def test_failed_and_cancelled_capture_restore_first_pose_and_allow_retry(self):
        cached = self.controller._cached_playback
        for failure, weight in (("space", 0.25), ("cancel", 0.75)):
            mark = len(self.socket.types())
            self.controller._scene.pose = sample(REVISION, (BIND,), (weight,))
            if failure == "space":
                with mock.patch.object(cached, "_disk_usage", return_value=0):
                    with self.assertRaises(mtou_cache.CachedPlaybackError) as caught:
                        cached.capture(capture_range=(-3, -1))
                self.assertEqual("CACHED_PLAYBACK_SPACE", caught.exception.code)
                self.assertEqual([], self.sent_after(mark))
                self.assertFalse(self.session.time_control.cache_holds_connection())
                self.assertEqual(1, cached._timeline.current_frame())
                continue
            else:
                cached.capture(capture_range=(-3, -1))
                self.fire_timers()
                self.assertEqual(-3, cached._timeline.current_frame())
                cached.cancel_capture()
            end = self.wait_for_sent(mark, ["cache_enter", "cache_clear", "realtime_pose"],
                                     "first live pose after " + failure)
            pose = self.socket.sent[end - 1]
            self.assertEqual(1, cached._timeline.current_frame())
            self.assertEqual(1, pose.maya_frame)
            self.assertEqual(struct.pack("<f", weight), pose.objects[0].curve_bytes)
            self.assertIs(self.session, self.controller._session)
        self.start_upload()
        self.make_ready()
        mark = len(self.socket.types())
        self.controller._scene.pose = sample(REVISION, (BIND,), (0.5,))
        self.mode(mtou_config.REALTIME_MODE)
        end = self.wait_for_sent(mark, ["cache_clear", "realtime_pose"], "live pose after clear")
        pose = self.socket.sent[end - 1]
        self.assertEqual(1, pose.maya_frame)
        self.assertEqual(struct.pack("<f", 0.5), pose.objects[0].curve_bytes)
        self.assertIs(self.session, self.controller._session)

    def make_ready(self):
        cached = self.controller._cached_playback
        first, last = self.CAPTURE_RANGE
        self.socket.push({"type": "cache_ready", "upload_id": cached._active_upload_id,
                          "revision": REVISION, "frame_count": last - first + 1})
        self.wait_until(lambda: (self.fire_timers() or cached._phase == "ready_to_play"),
                        "the upload to become Ready")

    # An Unreal entry during the upload is refused at once and the
    # upload completes undisturbed.
    def test_an_unreal_entry_is_refused_at_once_and_the_upload_completes(self):
        mark = self.start_upload()

        self.answer_unreal_entry(mark)

        refusal = self.socket.sent[mark]
        self.assertEqual(mtou_protocol.make_sequence_control(SESSION_ID, 1, 0, False, 24), refusal)
        self.assertFalse(self.view()["enabled"])
        self.assertEqual("uploading", self.controller._cached_playback._phase)
        self.make_ready()
        self.assertEqual(mtou_config.CACHED_MODE, self.session.time_control.state)
        self.assertNotIn("cache_clear", self.sent_after(mark))
        self.assertEqual([], self.errors)

    # A connection lost during the upload ends with its real reason.
    def test_a_connection_lost_during_the_upload_ends_with_its_reason(self):
        self.start_upload()

        self.socket.hang_up()
        self.wait_until(lambda: (self.fire_timers() or self.controller._session is None),
                        "the connection to end")

        self.assertEqual(["STREAM_INTERRUPTED"], [error["code"] for error in self.errors])
        # The panel's status line names the same reason, not the upload.
        self.assertEqual("STREAM_INTERRUPTED", self.controller._last_diagnostic["code"])

    def test_an_unreal_error_that_closes_during_the_upload_names_that_error(self):
        self.start_upload()

        self.socket.push({"type": "error", "code": "PAIRING_REQUIRED",
                          "message": "the target was removed",
                          "details": "Binding Actor deleted"})
        self.socket.hang_up()
        self.wait_until(lambda: (self.fire_timers() or self.controller._session is None),
                        "the connection to end")

        self.assertEqual([("PAIRING_REQUIRED", "Binding Actor deleted")],
                         [(error["code"], error["details"]) for error in self.errors])


class UnrealErrorTests(ConnectionHarness):
    """An Unreal error has one outcome whatever modes the connection used."""

    ERROR = {"type": "error", "code": "INVALID_MESSAGE", "message": "bad frame",
             "details": "frame 3 has 2 transforms"}

    def use_every_mode(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        self.mode(mtou_config.REALTIME_MODE)
        mark = self.wait_for_sent(mark, ["cache_clear", "realtime_pose"], "the cache clear")
        self.wait_until(lambda: not self.session.time_control.cache_holds_connection(),
                        "Unreal to confirm the clear")
        self.enter_sequence()
        self.controller.stop_sequence()
        mark = self.wait_for_sent(mark + 2, ["sequence_control"], "the stop request")
        self.socket.push(sequence_state(2, False))
        self.wait_for_sent(mark, ["realtime_pose"], "resume realtime")

    def report(self):
        self.socket.push(dict(self.ERROR))
        self.wait_until(lambda: self.errors, "the error to be reported")

    def assert_reported_once_and_kept(self):
        self.report()
        self.fire_timers()
        self.assertEqual([("INVALID_MESSAGE", "frame 3 has 2 transforms")],
                         [(error["code"], error["details"]) for error in self.errors])
        self.assertIs(self.session, self.controller._session)
        self.assertTrue(self.session.is_ready)

    def assert_reported_once_and_ended(self):
        self.report()
        self.socket.hang_up()
        self.wait_until(lambda: (self.fire_timers() or self.controller._session is None),
                        "the connection to end")
        self.assertEqual([("INVALID_MESSAGE", "frame 3 has 2 transforms")],
                         [(error["code"], error["details"]) for error in self.errors])
        self.assertEqual("bad frame", self.controller._last_diagnostic["message"])

    def test_on_a_fresh_connection_it_is_reported_and_the_connection_stays(self):
        self.assert_reported_once_and_kept()

    def test_after_every_mode_it_is_reported_and_the_connection_stays(self):
        self.use_every_mode()
        self.assert_reported_once_and_kept()

    def test_on_a_fresh_connection_unreal_closing_ends_with_that_reason(self):
        self.assert_reported_once_and_ended()

    def test_after_every_mode_unreal_closing_ends_with_that_reason(self):
        self.use_every_mode()
        self.assert_reported_once_and_ended()

    def assert_a_later_close_has_its_own_reason(self):
        self.socket.hang_up()
        self.wait_until(lambda: (self.fire_timers() or self.controller._session is None),
                        "the connection to end")
        self.assertEqual(["INVALID_MESSAGE", "STREAM_INTERRUPTED"],
                         [error["code"] for error in self.errors])
        self.assertEqual("STREAM_INTERRUPTED", self.controller._last_diagnostic["code"])

    def test_a_close_after_other_messages_is_not_blamed_on_the_error(self):
        self.assert_reported_once_and_kept()
        self.socket.push(sequence_state(50, False))
        self.wait_until(lambda: self.view()["mode_revision"] >= 50,
                        "the message after the error")
        self.assert_a_later_close_has_its_own_reason()

    def test_a_close_long_after_the_error_is_not_blamed_on_it(self):
        self.assert_reported_once_and_kept()
        # Unreal closes after the error that ends a connection at once.
        with mock.patch.object(mtou_session, "ERROR_CLOSE_WINDOW_SECONDS", -1.0):
            self.assert_a_later_close_has_its_own_reason()

    def test_a_cache_error_without_an_identity_is_ignored(self):
        self.socket.push({"type": "error", "code": "CACHE_METADATA_INVALID",
                          "message": "stale clear", "details": "clear_id 1"})
        self.socket.push(sequence_state(50, False))
        self.wait_until(lambda: self.view()["mode_revision"] >= 50,
                        "the message after the error")
        self.assertEqual([], self.errors)
        self.assertTrue(self.session.is_ready)


class UploadTimeoutTests(ConnectionHarness):
    """Unreal never accepts an upload while the connection stays open."""

    def setUp(self):
        super(UploadTimeoutTests, self).setUp()
        self.status = []
        show = self.controller._set_connected
        patcher = mock.patch.object(
            self.controller, "_set_connected",
            lambda connected, status: (self.status.append(status),
                                       show(connected, status)))
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_the_upload_fails_and_realtime_resumes_on_the_same_connection(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        cached = self.controller._cached_playback
        control = self.session.time_control
        upload = mock.Mock()
        # What CacheUpload.advance returns once Unreal's Ready deadline passed.
        with mock.patch.object(mtou_cache, "UPLOAD_READY_TIMEOUT_SECONDS", -1.0):
            real = mtou_cache.CacheUpload(lambda message: None, lambda: True)
            real._end_sent = True
            upload.advance.return_value = real.advance()
        cached._phase = "uploading"
        cached._upload = upload

        cached._poll()
        self.flush()

        self.wait_for_sent(mark, ["cache_clear", "realtime_pose"], "the clear and the live pose")
        self.assertEqual(mtou_config.REALTIME_MODE, control.state)
        self.assertIs(self.session, self.controller._session)
        self.assertTrue(self.session.is_ready)
        self.assertEqual(cached.REALTIME, cached.view.state)
        # The panel stays connected and names the failure in its status line.
        self.assertEqual(mtou_cache.CachedPlayback.REALTIME, cached.view.state)
        self.assertEqual("CACHED_UPLOAD_TIMEOUT", self.controller._last_diagnostic["code"])
        self.assertTrue(self.controller._session_ready())
        self.assertIn("未在时限内确认", self.status[-1])
        self.wait_until(lambda: not control.cache_holds_connection(),
                        "Unreal to confirm the clear")

    def test_a_send_failure_on_a_usable_connection_does_not_say_it_ended(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        cached = self.controller._cached_playback
        upload = mock.Mock()
        upload.advance.return_value = mtou_cache.CacheUploadResult(
            False, mtou_cache.CacheUpload.TRANSPORT,
            mtou_session.StreamingSessionError(
                "STREAM_INTERRUPTED", "the cached queue refused a frame"))
        cached._phase = "uploading"
        cached._upload = upload

        cached._poll()
        self.flush()

        self.wait_for_sent(mark, ["cache_clear", "realtime_pose"], "the clear and the live pose")
        self.assertEqual(mtou_config.REALTIME_MODE, self.session.time_control.state)
        self.assertTrue(self.controller._session_ready())
        self.assertEqual("CACHED_UPLOAD_INTERRUPTED",
                         self.controller._last_diagnostic["code"])
        self.assertNotIn("中断", self.status[-1])


class MayaDisconnectTests(ConnectionHarness):
    """Maya ends the connection itself (断开连接, closing the panel, a new scene)."""

    REFUSAL = {"type": "error", "code": "MODE_CONFLICT",
               "message": "Cannot switch modes now.", "details": "Cache busy."}

    def queued_by(self, action):
        """The message types ``action`` hands the sender."""
        queued = []
        worker = self.session._worker
        for name in ("submit_ordered", "submit_control"):
            original = getattr(worker, name)

            def spy(message, original=original):
                queued.append(message.get("type"))
                return original(message)
            patcher = mock.patch.object(worker, name, spy)
            patcher.start()
            self.addCleanup(patcher.stop)
        action()
        return queued

    def test_during_sequence_no_cache_clear_is_sent(self):
        self.enter_sequence()
        self.assertNotIn("cache_clear", self.queued_by(self.controller.disconnect))
        self.assertEqual([], self.errors)

    def test_during_cached_playback_disconnect_closes_without_resuming(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        self.controller.disconnect()
        self.wait_until(lambda: self.socket.closed, "the cached connection to close")
        self.assertNotIn("realtime_pose", self.sent_after(mark))

    def test_an_error_arriving_after_the_disconnect_is_not_shown(self):
        self.enter_sequence()
        route = self.session._route_reply
        self.controller.disconnect()
        route(dict(self.REFUSAL))
        self.flush()
        self.assertEqual([], self.errors)

    def test_an_error_reported_just_before_the_disconnect_is_not_shown(self):
        self.enter_sequence()
        self.session._route_reply(dict(self.REFUSAL))
        # The dialog waits for Maya's next main-thread pass; the panel closes first.
        self.controller.disconnect()
        self.flush()
        self.assertEqual([], self.errors)


class DisconnectReasonTests(ConnectionHarness):
    """Transport loss keeps its reason during both Sequence and cache playback."""

    def assert_ends_with(self, code, details=None):
        self.socket.hang_up()
        self.wait_until(lambda: (self.fire_timers() or self.controller._session is None),
                        "the connection to end")
        self.assertEqual(code, self.errors[-1]["code"])
        if details is not None:
            self.assertEqual(details, self.errors[-1]["details"])
        self.assertEqual(1, len(self.errors))

    def test_during_cached_playback(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        self.assert_ends_with("STREAM_INTERRUPTED")

    def test_during_sequence(self):
        self.enter_sequence()
        self.assert_ends_with("STREAM_INTERRUPTED")

    def test_after_an_error_during_cached_playback(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        self.socket.push({"type": "error", "code": "PAIRING_REQUIRED",
                          "message": "the target was removed",
                          "details": "Binding Actor deleted"})
        self.assert_ends_with("PAIRING_REQUIRED", "Binding Actor deleted")


if __name__ == "__main__":
    unittest.main()
