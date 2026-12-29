# ruff: noqa: E402
"""Transport tests: the worker must honour the endpoint the config reports.

The peers and the host checks point the Maya adapter at the port the host
listener actually uses by setting `mtou_config.PORT`; the worker therefore reads
the endpoint from the config module at call time instead of binding a copy at
import time. This module pins that behaviour with a real socket.
"""

import pathlib
import queue
import socket
import sys
import threading
import unittest
from unittest import mock

SCRIPTS = pathlib.Path(__file__).resolve().parents[1] / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from character_space_fixture import level_world
from sender_fixture import acknowledgement, description, sender
from pose_fixture import realtime_packet
from mtou_livelink import pose_wire
from mtou_livelink import config as mtou_config  # noqa: E402
from mtou_livelink import protocol as mtou_protocol
from mtou_livelink import session as mtou_session  # noqa: E402


class EndpointTests(unittest.TestCase):
    def test_worker_connects_to_the_endpoint_the_config_reports(self):
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(5.0)
        port = listener.getsockname()[1]
        self.addCleanup(listener.close)

        worker = sender()
        with mock.patch.object(mtou_config, "PORT", port), \
                mock.patch.object(mtou_config, "HOST", "127.0.0.1"):
            sock = worker._connect()
        self.assertIsNotNone(sock, "the worker refused the configured endpoint")
        self.addCleanup(sock.close)
        accepted, address = listener.accept()
        self.addCleanup(accepted.close)
        self.assertEqual("127.0.0.1", address[0])
        # The worker's own socket points at the listener the config reported.
        self.assertEqual(("127.0.0.1", port), sock.getpeername())


def greeted_sender(**kwargs):
    worker = sender(**kwargs)
    local, peer = socket.socketpair()
    with local, peer:
        peer.sendall(mtou_protocol.encode_message(acknowledgement()))
        if not worker._greet(local):
            raise AssertionError(worker.status())
        if mtou_protocol.recv_message(peer)["type"] != "hello":
            raise AssertionError("expected hello")
    return worker


class StreamingReadTests(unittest.TestCase):
    """A Maya scene edit can deschedule the reader between header and body."""

    REPLY = {"type": "sequence_state", "session_id": 17, "mode_revision": 1,
             "enabled": True, "code": "", "message": ""}

    def receive(self, *, partial=False, handshake=False):
        local, peer = socket.socketpair()
        self.addCleanup(peer.close)
        self.addCleanup(local.close)
        local.setblocking(False)
        packet = mtou_protocol.encode_message(self.REPLY)
        peer.sendall(packet[:-1] if partial else packet)
        clock = mock.Mock(return_value=1.0)
        replies = []

        def receive_then_yield(size):
            chunk = local.recv(size)
            # The whole packet (or all but its last byte) is queued already.
            # Only advance the worker clock, without making the test sleep.
            clock.return_value = 1.5
            return chunk

        def accept(reply):
            replies.append(reply)
            worker.stop()
            return True

        sock = mock.Mock(wraps=local)
        sock.recv.side_effect = receive_then_yield
        worker = greeted_sender(on_reply=accept)
        with mock.patch.object(mtou_session.time, "monotonic", clock):
            if handshake:
                worker._receive(sock, 1.25, "waiting for ready")
            else:
                worker._run_connected(sock)
        return replies

    def test_buffered_reply_survives_a_local_scheduling_pause(self):
        self.assertEqual([self.REPLY], self.receive())

    def test_missing_tail_still_times_out_without_a_new_wait(self):
        with self.assertRaisesRegex(socket.timeout, "receiving streaming data"):
            self.receive(partial=True)

    def test_handshake_deadline_remains_absolute(self):
        with self.assertRaisesRegex(socket.timeout, "waiting for ready"):
            self.receive(handshake=True)


class RealtimeMetricsTests(unittest.TestCase):
    SESSION_ID = 17
    SNAPSHOT = {"type": "realtime_metrics", "session_id": SESSION_ID,
                "set_revision": 1, "editor_fps": 56}

    def connect(self, peer_capability=True, maya_capability=True, space=None):
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.addCleanup(listener.close)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(5.0)
        hello = mtou_protocol.make_hello_message(
            "2024", "cm", 1, 24, capabilities=dict(mtou_protocol.DEFAULT_CAPABILITIES, realtime_metrics=maya_capability),
            maya_subject_id="test-maya")
        init = description(revision=9)
        self.replies = queue.Queue()

        def on_reply(reply):
            self.replies.put(reply["type"])
            return True

        worker = mtou_session.SenderWorker(init, hello, on_reply=on_reply)
        self.addCleanup(worker.join, 5.0)
        self.addCleanup(worker.stop)
        with mock.patch.object(mtou_config, "PORT", listener.getsockname()[1]):
            worker.start()
            self.peer, _ = listener.accept()
        self.addCleanup(self.peer.close)
        self.peer.settimeout(5.0)
        self.assertEqual(hello, mtou_protocol.recv_message(self.peer))
        caps = {"cache": True, "sequence_follow": True}
        ack = {"type": "hello_ack", "pose_contract": "world_matrix_v1", "version": mtou_config.PROTOCOL_VERSION,
               "session_id": self.SESSION_ID, "source_instance_id": "test-source",
               "capabilities": caps, "targets": [], "space": level_world() if space is None else space}
        if peer_capability is not None:
            caps["realtime_metrics"] = peer_capability and maya_capability
            ack.update(ue_host_version="5.7.4-test", ue_plugin_version="1.1-test")
        self.peer.sendall(mtou_protocol.encode_message(ack))
        init = dict(init, space_revision=ack["space"]["space_revision"])
        self.assertEqual(init, mtou_protocol.recv_message(self.peer))
        self.assertEqual(ack, worker.hello_reply())
        ready = dict(init, type="ready", target_instance_id="test-target",
                     session_id=self.SESSION_ID, workflow="animation",
                     missing_in_unreal=[], missing_in_maya=[], bone_name_remaps=[],
                     target_morph_count=0, accepted_morph_count=0)
        self.exchange(ready)
        return worker

    def exchange(self, *replies):
        barrier = {"type": "error", "code": "INTERNAL_ERROR", "kind": "failure",
                   "message": "test marker", "details": ""}
        self.peer.sendall(b"".join(mtou_protocol.encode_message(reply)
                                   for reply in (*replies, barrier)))
        while self.replies.get(timeout=5.0) != "error":
            pass

    def assert_metrics(self, worker, fps=None, apply_ms=None):
        metrics = worker.realtime_metrics()
        self.assertIsNotNone(metrics)
        self.assertEqual(fps, metrics["ue_editor_fps"])
        self.assertEqual(apply_ms, metrics["ue_apply_ms"])

    def test_only_the_current_ready_set_can_publish_zero_or_a_sample(self):
        worker = self.connect()
        self.assert_metrics(worker)
        self.exchange(dict(self.SNAPSHOT, editor_fps=0, apply_ms=0))
        self.assert_metrics(worker, 0, 0)
        self.exchange(dict(self.SNAPSHOT, session_id=self.SESSION_ID - 1),
                      dict(self.SNAPSHOT, set_revision=2))
        self.assert_metrics(worker, 0, 0)
        self.exchange(self.SNAPSHOT)
        self.assert_metrics(worker, 56)
        worker.submit_control(mtou_protocol.make_remove_object_message(
            self.SESSION_ID, "secondary", 2, ""), discard_latest=True)
        self.assertEqual("remove_object", mtou_protocol.recv_message(self.peer)["type"])
        self.exchange(self.SNAPSHOT)
        self.assert_metrics(worker)
        self.exchange({"type": "object_removed", "session_id": self.SESSION_ID,
                       "set_revision": 2, "object_id": "secondary",
                       "detail": ""}, self.SNAPSHOT)
        self.assert_metrics(worker)
        self.exchange(dict(self.SNAPSHOT, set_revision=2, apply_ms=1.25))
        self.assert_metrics(worker, 56, 1.25)
        received = threading.Event()
        receive = worker._receive_realtime_metrics

        def receive_metrics(reply):
            receive(reply)
            received.set()

        ending = {"type": "restart_state", "state": "ending",
                  "session_id": self.SESSION_ID, "code": "", "detail": "input changed"}
        with mock.patch.object(worker, "_receive_realtime_metrics", side_effect=receive_metrics):
            self.peer.sendall(mtou_protocol.encode_message(ending)
                              + mtou_protocol.encode_message(dict(self.SNAPSHOT, set_revision=2)))
            self.assertTrue(received.wait(5.0))
        self.assertIsNone(worker.realtime_metrics())

    def test_cache_clear_blocks_old_metrics_and_sequence_keeps_live_metrics(self):
        worker = self.connect()
        self.exchange(self.SNAPSHOT)
        self.assert_metrics(worker, 56)
        worker.begin_ordered()
        worker.submit_ordered(mtou_protocol.make_cache_clear_message(1))
        worker.end_ordered(discard_pending=False)
        self.assertEqual("cache_clear", mtou_protocol.recv_message(self.peer)["type"])
        self.exchange(self.SNAPSHOT)
        self.assert_metrics(worker)
        self.exchange({"type": "cache_cleared", "clear_id": 1, "upload_id": 0, "play_id": 0},
                      self.SNAPSHOT)
        self.assert_metrics(worker, 56)

        state = {"type": "sequence_state", "session_id": self.SESSION_ID, "mode_revision": 1,
                 "enabled": True, "code": "", "message": ""}
        self.exchange(state, dict(self.SNAPSHOT, apply_ms=0.5))
        self.assert_metrics(worker, 56, 0.5)
        worker.stop()
        self.assertIsNone(worker.realtime_metrics())

    def test_a_previous_unreal_greeting_leaves_metrics_unknown(self):
        worker = self.connect(peer_capability=None)
        self.assertNotIn("ue_host_version", worker.hello_reply())
        self.exchange(self.SNAPSHOT)
        self.assert_metrics(worker)

    def test_unreal_offering_metrics_alone_does_not_enable_them(self):
        worker = self.connect(maya_capability=False)
        self.exchange(self.SNAPSHOT)
        self.assert_metrics(worker)


class ControlDeliveryTests(unittest.TestCase):
    """A control statement is delivered whichever delivery mode is on."""

    def test_control_in_latest_mode_precedes_live_frames(self):
        worker = greeted_sender()
        worker.submit(realtime_packet(1))
        worker.submit_control(mtou_protocol.make_sequence_control(1, 1, 0, True, 24))
        # Latest mode never drains the ordered queue; the carryover does.
        self.assertEqual(0, worker.ordered_pending())
        packet, pending, realtime = worker._pop_stream_packet()
        self.assertIn(b"sequence_control", packet)
        self.assertFalse(realtime)
        pending.task_done()

    def test_control_in_ordered_mode_keeps_its_place(self):
        worker = greeted_sender()
        worker.begin_ordered()
        worker.submit_control({"type": "mode", "transition": "ready"})
        self.assertEqual(1, worker.ordered_pending())
        self.assertTrue(worker._carryover.empty())

    def test_control_budget_is_shared_across_delivery_modes(self):
        worker = greeted_sender()
        for unused in range(mtou_config.MAX_CONTROL_QUEUE // 2):
            worker.submit_control(mtou_protocol.make_remove_object_message(1, "secondary", 2))
        worker.begin_ordered()
        for unused in range(mtou_config.MAX_CONTROL_QUEUE // 2):
            worker.submit_ordered({"type": "cache_enter"})
        with self.assertRaises(mtou_session.StreamingSessionError) as caught:
            worker.submit_control({"type": "mode"})
        self.assertEqual("RESOURCE_LIMIT", caught.exception.code)
        row = pose_wire.PoseObject(0, 1, b"", b"")
        packet = pose_wire.encode_pose_packet(pose_wire.CACHE, 1, 1, 1, 1, 24, (row,),
                                              {"upload_id": 1, "index": 0})
        self.assertTrue(worker.submit_ordered(packet, pose_capability="cache"))
        worker.end_ordered()
        self.assertTrue(worker._ordered.empty())
        worker.submit_control(mtou_protocol.make_remove_object_message(1, "secondary", 2))

    def test_realtime_counters_distinguish_replacement_send_and_discard(self):
        worker = greeted_sender()
        worker._set_status("ready", "Connected")
        worker.submit(realtime_packet(1))
        worker.submit(realtime_packet(2))
        worker.submit_control(mtou_protocol.make_remove_object_message(1, "secondary", 2), discard_latest=True)
        worker.submit(realtime_packet(3))
        worker.begin_ordered()
        self.assertFalse(worker.submit(realtime_packet(4)))
        worker.end_ordered(discard_pending=False)
        dropped = realtime_packet(4)
        worker.submit(dropped)

        def send(sock, packet, *args, **kwargs):
            return packet != dropped

        def idle(readers, writers, errors, timeout):
            if not wire_steps:
                raise AssertionError("unexpected extra connected loop")
            wire_steps.pop()
            if not wire_steps:
                worker._stop_event.set()
            return [], [], []

        wire_steps = ["discarded socket write", "live pose", "remove control"]
        with mock.patch.object(worker, "_send_packet", side_effect=send), \
                mock.patch.object(mtou_session.select, "select", side_effect=idle), \
                mock.patch.object(mtou_session.time, "monotonic", return_value=10.0):
            worker._run_connected(None)
        worker._stop_event.clear()  # Inspect the final ready counters.
        with mock.patch.object(mtou_session.time, "monotonic", return_value=10.5):
            metrics = worker.realtime_metrics()
        self.assertEqual(1, metrics["replaced_frames"])
        self.assertEqual(1, metrics["sent_frames"])
        self.assertEqual(1, metrics["sent_hz"])
        self.assertEqual(1, metrics["stages"]["send"]["count"])
        with mock.patch.object(mtou_session.time, "monotonic", return_value=11.1):
            self.assertEqual(0, worker.realtime_metrics()["sent_hz"])


if __name__ == "__main__":
    unittest.main()
