# ruff: noqa: E402
"""Mode transitions through the real panel, session, sender loop, cache and linkage.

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

from character_space_fixture import level_world, linkage_space
from mtou_livelink import cache as mtou_cache
from mtou_livelink import config as mtou_config
from mtou_livelink import controller as mtou_controller
from mtou_livelink import protocol as mtou_protocol
from mtou_livelink import scene as mtou_scene
from mtou_livelink import session as mtou_session

from pose_fixture import outgoing_type, read_outgoing, sample, world_matrix
from mtou_livelink import pose_wire, timeline as mtou_timeline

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

    def close(self):
        pass


class FakeHost(object):
    """The Maya linkage host adapter, without Maya."""

    def capture_state(self):
        return {"time": 1.0}

    def restore_state(self, state):
        del state
        return []

    def sample_group(self, object_ids):
        return (pose_wire.PoseObject.from_sample(0, sample(REVISION, (BIND,), (0.0,))),)


class UnrealSocket(object):
    """The socket the sender thread owns, played by a minimal Unreal.

    It records every message Maya sends after the handshake and confirms each
    ``cache_clear`` the way Unreal does.
    """

    def __init__(self, end_ack=False):
        self._lock = threading.Lock()
        self._inbound = bytearray()
        self.sent = []
        self.closed = False
        # While set, cache clears are recorded but not yet confirmed.
        self.held_clears = None
        self.hung_up = False
        self.push({"type": "hello_ack", "pose_contract": "world_matrix_v1", "source_instance_id": "ue-source", "version": mtou_config.PROTOCOL_VERSION,
                   "session_id": SESSION_ID,
                   "capabilities": dict(mtou_protocol.DEFAULT_CAPABILITIES, linkage_end_ack=end_ack),
                   "targets": [],
                   "space": level_world()})
        self.push({"type": "ready", "target_instance_id": "hero-target", "session_id": SESSION_ID,
                   "object_id": mtou_config.CHARACTER_OBJECT_ID,
                   "set_revision": 1, "space_revision": 1, "revision": REVISION,
                   "missing_in_unreal": [], "missing_in_maya": [],
                   "bone_name_remaps": [], "workflow": "animation",
                   "target_morph_count": 1, "accepted_morph_count": 1})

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

    END_ACK = False

    def setUp(self):
        self.deferred = collections.deque()
        self.timers = {}
        self.timer_ids = iter(range(1, 1000000))
        self.socket = UnrealSocket(self.END_ACK)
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
                mock.patch.object(mtou_session.SenderWorker, "_send_initial",
                                  lambda worker, sock: True),
                mock.patch.object(select, "select", fake_select),
                mock.patch.object(mtou_controller.Controller, "_linkage_host",
                                  lambda controller, scene, ids, rate: FakeHost()),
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

    def _stop(self):
        session = self.controller._session
        if session is not None:
            session.stop()
        self.flush()

    def _fake_cmds(self):
        fake = mock.MagicMock()
        fake.control.return_value = False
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
        """Run every Maya timer the tool registered once (session, cache, pump)."""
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

    def answer_unreal_entry(self, mark):
        """Unreal enters linkage; Maya's ``mode`` answer must follow at once."""
        started = time.monotonic()
        self.socket.push(mode_state(1))
        self.wait_for_sent(mark, ["mode"], "Maya's answer to the entry")
        # Unreal waits 5 s for the answer before it falls back (D-2); Maya
        # answers on its next main-thread pass, far inside that.
        self.assertLess(time.monotonic() - started, ANSWER_SECONDS)

    def mode(self, mode):
        self.controller.set_mode(mode)
        self.flush()

    def enter_linkage_enabled(self):
        return self.controller.actions()["enter_linkage"]


class FourClickTests(ConnectionHarness):
    """D-1: 进入联动 → 返回实时 → 缓存播放 → 结束预览, then 实时."""

    def test_end_preview_during_cached_playback_leaves_the_cache_in_control(self):
        control = self.session.time_control
        start = len(self.socket.types())

        self.controller.enter_linkage()
        mark = self.wait_for_sent(start, ["mode"], "the linkage entry")
        self.controller.leave_linkage("realtime")
        mark = self.wait_for_sent(mark, ["leave_linkage", "realtime_pose"], "the return to realtime")
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(mark, ["cache_enter"], "the cached entry")
        self.controller.leave_linkage("end")
        mark = self.wait_for_sent(mark, ["leave_linkage"], "the end of the preview")

        # The cache still drives time: sampling stays paused, delivery ordered.
        self.tick()
        self.assertEqual(mtou_config.CACHED_MODE, control.state)
        self.assertEqual(mtou_config.CACHED_MODE, self.controller._mode)
        self.assertEqual([], self.sent_after(mark))

        self.mode(mtou_config.REALTIME_MODE)
        # The clear reaches Unreal first, then the first live pose.
        self.wait_for_sent(mark, ["cache_clear", "realtime_pose"], "the cache clear and live pose")
        self.assertEqual(mtou_config.REALTIME_MODE, control.state)
        self.wait_until(lambda: not control.cache_holds_connection(),
                        "Unreal to confirm the clear")
        self.assertEqual([], self.errors)



class LinkageAfterCachedTests(ConnectionHarness):
    """进入联动 waits for Unreal to confirm the clear that ended Cached Playback."""

    def test_entry_is_refused_during_cached_playback_and_until_the_clear_is_confirmed(self):
        start = len(self.socket.types())
        self.mode(mtou_config.CACHED_MODE)
        mark = self.wait_for_sent(start, ["cache_enter"], "the cached entry")
        enabled, tooltip = self.enter_linkage_enabled()
        self.assertFalse(enabled)
        self.assertIn("返回实时", tooltip)

        self.controller.enter_linkage()
        self.assertEqual("CACHE_NOT_CLEARED", self.errors[-1]["code"])

        self.socket.held_clears = []
        self.mode(mtou_config.REALTIME_MODE)
        mark = self.wait_for_sent(mark, ["cache_clear"], "the cache clear")
        self.tick()
        self.assertEqual(mtou_config.CACHED_MODE, self.session.time_control.state)
        self.assertEqual(mtou_config.CACHED_MODE, self.controller._mode)
        self.assertEqual([], self.sent_after(mark))
        enabled, tooltip = self.enter_linkage_enabled()
        self.assertFalse(enabled)
        self.assertIn("确认清除缓存", tooltip)

        self.controller.enter_linkage()
        self.assertEqual("CACHE_NOT_CLEARED", self.errors[-1]["code"])
        self.assertIsNone(self.controller._linkage)
        # No mode statement reached Unreal for either refused entry.
        self.assertNotIn("mode", self.socket.types())

        clear_id = self.socket.held_clears.pop()
        self.socket.confirm_clear(clear_id + 1)
        self.fire_timers()
        self.assertEqual(mtou_config.CACHED_MODE, self.session.time_control.state)
        self.socket.confirm_clear(clear_id)
        self.wait_until(lambda: self.enter_linkage_enabled()[0],
                        "进入联动 to become available")
        self.controller.enter_linkage()
        self.assertEqual(mtou_config.LINKAGE_MODE, self.controller._mode)
        self.wait_until(lambda: "mode" in self.sent_after(mark), "the linkage entry")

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
        self.assertTrue(self.enter_linkage_enabled()[0])

def mode_state(revision, mode="linkage"):
    message = {"type": "mode_state", "session_id": SESSION_ID,
               "mode_revision": revision, "mode": mode,
               "control": "unreal" if mode == "linkage" else "maya", "detail": ""}
    if mode == "linkage":
        message.update(linkage_space())
    return message


class LinkageEndAckTests(ConnectionHarness):
    END_ACK = True

    def confirm(self, revision, target="end", session_id=SESSION_ID):
        reply = mode_state(revision, mode="realtime")
        reply.update(leave_target=target, session_id=session_id)
        self.socket.push(reply)

    def edit_at_same_frame(self):
        self.controller._scene.pose = sample(REVISION, (BIND,), (0.75,))
        self.tick()

    def test_local_end_holds_real_edits_until_the_exact_acknowledged_revision(self):
        self.answer_unreal_entry(len(self.socket.types()))
        mark = len(self.socket.types())
        self.controller.leave_linkage("end")
        mark = self.wait_for_sent(mark, ["leave_linkage"], "the explicit end")
        self.edit_at_same_frame()
        self.confirm(1)
        self.confirm(2, session_id=SESSION_ID + 1)
        for _ in range(4):
            self.tick()
            time.sleep(0.05)
        self.assertEqual([], self.sent_after(mark))
        self.confirm(2)
        mark = self.wait_for_sent(mark, ["extension", "realtime_pose"], "ack before the changed pose")
        self.confirm(2)
        self.tick()
        self.assertEqual([], self.sent_after(mark))

    def test_confirmed_local_reentry_clears_the_wait_for_the_previous_end(self):
        self.answer_unreal_entry(len(self.socket.types()))
        mark = len(self.socket.types())
        self.controller.leave_linkage("end")
        mark = self.wait_for_sent(mark, ["leave_linkage"], "the explicit end")
        self.controller.enter_linkage()
        mark = self.wait_for_sent(mark, ["mode"], "the new entry on the same connection")
        self.socket.push(mode_state(3))
        self.wait_until(lambda: not self.controller._linkage._awaiting_confirmation,
                        "Unreal to accept the new entry")
        self.controller.leave_linkage("realtime")
        mark = self.wait_for_sent(mark, ["leave_linkage", "realtime_pose"],
                                  "the realtime pose after reentry")
        self.confirm(2)
        self.confirm(4, target="realtime")
        self.edit_at_same_frame()
        self.wait_for_sent(mark, ["realtime_pose"], "a same-frame edit after reentry")
        self.assertEqual(["realtime_pose"], self.sent_after(mark))
        self.assertIs(self.session, self.controller._session)

    def test_crossed_exits_acknowledge_the_newer_end_without_republishing_the_old_pose(self):
        self.answer_unreal_entry(len(self.socket.types()))
        mark = len(self.socket.types())
        self.controller.leave_linkage("end")
        mark = self.wait_for_sent(mark, ["leave_linkage"], "Maya's end at revision 2")
        self.confirm(2, target="realtime")
        self.confirm(3)
        self.wait_until(lambda: self.controller._linkage.mode_revision() == 3,
                        "Unreal's newer end at revision 3")
        mark = self.wait_for_sent(mark, ["extension"], "the acknowledgment for revision 3")
        ack = self.socket.sent[mark - 1]
        self.assertEqual("end_ack", ack["name"])
        self.assertEqual({"session_id": SESSION_ID, "mode_revision": 3}, ack["payload"])
        self.confirm(2)
        self.confirm(3)
        self.edit_at_same_frame()
        self.wait_for_sent(mark, ["realtime_pose"], "a same-frame edit after the newer end")
        self.assertEqual(["realtime_pose"], self.sent_after(mark))
        self.assertIs(self.session, self.controller._session)

    def test_remote_end_keeps_the_restored_pose_silent_until_the_next_edit(self):
        self.answer_unreal_entry(len(self.socket.types()))
        mark = len(self.socket.types())
        self.confirm(2)
        mark = self.wait_for_sent(mark, ["extension"], "the remote end acknowledgment")
        self.tick()
        self.assertEqual([], self.sent_after(mark))
        self.edit_at_same_frame()
        self.wait_for_sent(mark, ["realtime_pose"], "one genuinely changed pose")

    def test_return_realtime_immediately_publishes_then_an_end_requests_a_barrier(self):
        self.answer_unreal_entry(len(self.socket.types()))
        mark = len(self.socket.types())
        self.confirm(2, target="realtime")
        self.confirm(3)
        self.wait_until(lambda: "extension" in self.sent_after(mark), "end after the rapid return")
        self.assertIn(self.sent_after(mark), (["extension"], ["realtime_pose", "extension"]))
        self.tick()
        self.assertEqual("extension", self.socket.types()[-1])

    def test_return_realtime_alone_publishes_immediately(self):
        self.answer_unreal_entry(len(self.socket.types()))
        mark = len(self.socket.types())
        self.confirm(2, target="realtime")
        self.wait_for_sent(mark, ["realtime_pose"], "the current realtime pose")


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
        self.assertEqual(("realtime", 1, "failed"),
                         (refusal["mode"], refusal["mode_revision"],
                          refusal["transition"]))
        self.assertEqual("CACHE_NOT_CLEARED", self.errors[-1]["code"])
        self.assertIsNone(self.controller._linkage)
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

    def make_ready(self):
        cached = self.controller._cached_playback
        first, last = self.CAPTURE_RANGE
        self.socket.push({"type": "cache_ready", "upload_id": cached._active_upload_id,
                          "revision": REVISION, "frame_count": last - first + 1})
        self.wait_until(lambda: (self.fire_timers() or cached._phase == "ready_to_play"),
                        "the upload to become Ready")

    # AC-04: an Unreal entry during the upload is refused at once and the
    # upload completes undisturbed.
    def test_an_unreal_entry_is_refused_at_once_and_the_upload_completes(self):
        mark = self.start_upload()

        self.answer_unreal_entry(mark)

        refusal = self.socket.sent[mark]
        self.assertEqual(("realtime", 1, "failed"),
                         (refusal["mode"], refusal["mode_revision"], refusal["transition"]))
        self.assertEqual("CACHE_NOT_CLEARED", self.errors[-1]["code"])
        self.assertIsNone(self.controller._linkage)
        self.assertEqual("uploading", self.controller._cached_playback._phase)
        self.make_ready()
        self.assertEqual(mtou_config.CACHED_MODE, self.session.time_control.state)
        self.assertNotIn("cache_clear", self.sent_after(mark))
        self.assertEqual(["CACHE_NOT_CLEARED"], [error["code"] for error in self.errors])

    # AC-08: a connection lost during the upload ends with its real reason.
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
        self.controller.enter_linkage()
        mark = self.wait_for_sent(mark, ["mode"], "the linkage entry")
        self.controller.leave_linkage("realtime")
        mark = self.wait_for_sent(mark, ["leave_linkage", "realtime_pose"],
                                  "the return to realtime")
        self.controller.leave_linkage("end")
        self.wait_for_sent(mark, ["leave_linkage"], "the end of the preview")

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
        self.socket.push(mode_state(50, mode="realtime"))
        self.wait_until(lambda: self.controller._linkage_revision >= 50,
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
        self.socket.push(mode_state(50, mode="realtime"))
        self.wait_until(lambda: self.controller._linkage_revision >= 50,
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

    # What Unreal answers a cache command during linkage: no identity.
    REFUSAL = {"type": "error", "code": "MODE_CONFLICT",
               "message": "Unreal owns the sequence time while linkage is active.",
               "details": "Unreal owns the sequence time while linkage is active."}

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

    def enter_linkage(self):
        start = len(self.socket.types())
        self.controller.enter_linkage()
        self.wait_for_sent(start, ["mode"], "the linkage entry")

    def test_during_linkage_no_cache_clear_is_sent(self):
        self.enter_linkage()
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
        self.enter_linkage()
        route = self.session._route_reply
        self.controller.disconnect()
        route(dict(self.REFUSAL))
        self.flush()
        self.assertEqual([], self.errors)

    def test_an_error_reported_just_before_the_disconnect_is_not_shown(self):
        self.enter_linkage()
        self.session._route_reply(dict(self.REFUSAL))
        # The dialog waits for Maya's next main-thread pass; the panel closes first.
        self.controller.disconnect()
        self.flush()
        self.assertEqual([], self.errors)


class DisconnectReasonTests(ConnectionHarness):
    """A connection lost while sampling is paused ends with its real reason."""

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

    def test_during_linkage(self):
        start = len(self.socket.types())
        self.controller.enter_linkage()
        self.wait_for_sent(start, ["mode"], "the linkage entry")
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
