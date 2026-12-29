# ruff: noqa: E402
"""Object-set tests: a primary character and one independent object (no Maya host).

Covers two-object negotiation, whole realtime poses with and without Sequence
following, in-connection removal and the panel's object limits.
"""

import contextlib
import io
import pathlib
import select
import socket
import threading
import sys
import types
import unittest
from unittest import mock

SCRIPTS = pathlib.Path(__file__).resolve().parents[1] / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from character_space_fixture import level_world
from pose_fixture import recv_outgoing, sample, world_matrix
from mtou_livelink import pose_wire, timeline
from mtou_livelink import config as mtou_config
from mtou_livelink import controller as mtou_controller
from mtou_livelink import mayaapi as mtou_mayaapi
from mtou_livelink import protocol as mtou_protocol
from mtou_livelink import scene as mtou_scene
from mtou_livelink import session as mtou_session
from mtou_livelink import timecontrol as mtou_timecontrol

CHARACTER = mtou_config.CHARACTER_OBJECT_ID
SECONDARY = mtou_config.SECONDARY_OBJECT_ID
IDENTITY = {"world": world_matrix()}
BIND = (world_matrix(), None)


def snapshot(revision, root, bones, curves, outfit="Clothes01"):
    return mtou_scene.CharacterSnapshot(
        revision, root, outfit, bones, curves, (), (), [BIND for unused in bones], 0)


class FakeScene(object):
    """One sampleable object scene with a fixed snapshot."""

    def __init__(self, root, bones, curves, value=0.0, outfit="Clothes01"):
        self._snapshot = snapshot(1, root, bones, curves, outfit)
        self.value = value
        self.revision = 1
        self.closed = False
        self.samples = 0

    def snapshot(self):
        return self._snapshot

    def sample_world(self, previous=None, timings=None):
        self.samples += 1
        matrices = (world_matrix(self.value),) * len(self._snapshot.bones)
        curves = (self.value,) * len(self._snapshot.curve_names)
        frame = sample(self.revision, matrices, curves)
        return previous if previous == frame else frame

    def close(self):
        self.closed = True


def primary_scene():
    return FakeScene("|Hero|root", [("root", -1), ("spine", 0)], ["Smile"], value=1.0)


def secondary_scene():
    # Same bone and Morph names as the primary: they must never cross objects.
    return FakeScene("|Sword|root", [("root", -1), ("blade", 0)], ["Smile"], value=2.0,
                     outfit="")


def ready(object_id, revision=1, set_revision=1, session_id=4242, **extra):
    reply = {
        "type": "ready", "revision": revision, "target_instance_id": object_id + "-target",
        "object_id": object_id, "set_revision": set_revision, "space_revision": 1,
        "session_id": session_id,
        "missing_in_unreal": [], "missing_in_maya": [], "bone_name_remaps": [],
        "workflow": "animation", "target_morph_count": 1, "accepted_morph_count": 1,
    }
    reply.update(extra)
    return reply


GREETING = {
    "type": "hello_ack", "pose_contract": "world_matrix_v1", "source_instance_id": "ue-source", "version": mtou_config.PROTOCOL_VERSION, "session_id": 4242,
    "capabilities": dict(mtou_protocol.DEFAULT_CAPABILITIES),
    "targets": [
        {"object_id": CHARACTER, "kind": "binding_actor",
         "binding_path": "/Game/Level.Level:PersistentLevel.Hero", "generation": "1"},
        {"object_id": SECONDARY, "kind": "binding_actor",
         "binding_path": "/Game/Level.Level:PersistentLevel.Sword", "generation": "2"},
    ],
    "space": level_world(),
}


def run_worker(init_messages, replies, on_send=None):
    """Run one sender worker against scripted Unreal replies; return its status."""
    worker = mtou_session.SenderWorker(
        init_messages, mtou_protocol.make_hello_message("2024", "cm", 1.0, 24.0, maya_subject_id="maya-subject"))
    stream = b"".join(mtou_protocol.encode_message(reply) for reply in replies)

    class HandshakeSocket(object):
        def __init__(self):
            self.data = stream

        def settimeout(self, timeout):
            pass

        def recv(self, size):
            chunk, self.data = self.data[:size], self.data[size:]
            if not chunk:
                raise EOFError("closed")
            return chunk

        def send(self, packet):
            if on_send is not None:
                on_send(bytes(packet))
            return len(packet)

        def close(self):
            pass

    observed = []

    def selectable(unused_r, unused_w, unused_x, unused_timeout):
        if not observed:
            observed.append(worker.status())
        worker.stop()
        return ([], [], [])

    with mock.patch.object(worker, "_connect", return_value=HandshakeSocket()), \
            mock.patch.object(select, "select", side_effect=selectable):
        worker.run()
    return worker, (observed[0] if observed else worker.status())


def init_pair():
    pair = [CHARACTER, SECONDARY]
    return [
        mtou_protocol.make_init_message(
            [["root", -1, IDENTITY], ["spine", 0, IDENTITY]], ["Smile"], 1,
            object_id=CHARACTER, set_objects=pair),
        mtou_protocol.make_init_message(
            [["root", -1, IDENTITY], ["blade", 0, IDENTITY]], ["Smile"], 1,
            object_id=SECONDARY, set_objects=pair),
    ]


class ProtocolShapeTests(unittest.TestCase):
    def test_set_objects_start_with_the_primary_and_hold_at_most_two(self):
        self.assertEqual([CHARACTER, SECONDARY],
                         mtou_protocol.validate_set_objects([CHARACTER, SECONDARY]))
        for bad, keyword in (([SECONDARY, CHARACTER], "starts with"),
                             ([CHARACTER, CHARACTER], "duplicate"),
                             ([CHARACTER, SECONDARY, "third"], "max_set_objects"),
                             ([CHARACTER, "prop"], "unknown")):
            with self.subTest(bad=bad):
                with self.assertRaisesRegex(ValueError, keyword):
                    mtou_protocol.validate_set_objects(bad)

    def test_model_init_keeps_the_single_character_set(self):
        with self.assertRaisesRegex(ValueError, "Model"):
            mtou_protocol.make_init_message(
                [["root", -1, IDENTITY]], [], 1, mtou_config.WORKFLOW_MODEL,
                object_id=CHARACTER, set_objects=[CHARACTER, SECONDARY])

    def test_realtime_frame_declares_one_or_two_complete_rows(self):
        primary = pose_wire.PoseObject.from_sample(0, sample(1, (world_matrix(),), (0.5,)))
        secondary = pose_wire.PoseObject.from_sample(1, sample(2, (world_matrix(),), (0.25,)))
        for objects in ((primary,), (primary, secondary)):
            packet = pose_wire.encode_pose_packet(pose_wire.REALTIME, 1, 1, 1, 0, 24, objects)
            self.assertEqual(objects, pose_wire.decode_pose_payload(packet[8:]).objects)

    def test_sequence_pose_refuses_a_duplicated_slot(self):
        row = pose_wire.PoseObject.from_sample(0, sample(1, (world_matrix(),), (0.5,)))
        with self.assertRaisesRegex(ValueError, "identity"):
            pose_wire.encode_pose_packet(
                pose_wire.REALTIME, 1, 1, 1, 0, 24, (row, row), {"mode_revision": 1})

    def test_only_the_second_object_can_be_removed_inside_a_connection(self):
        message = mtou_protocol.make_remove_object_message(4242, SECONDARY, 2, "done")
        self.assertEqual({"type": "remove_object", "session_id": 4242,
                          "object_id": SECONDARY, "set_revision": 2,
                          "detail": "done"}, message)
        with self.assertRaisesRegex(ValueError, "character"):
            mtou_protocol.make_remove_object_message(4242, CHARACTER, 2)


class SetNegotiationTests(unittest.TestCase):
    def test_the_connection_streams_only_after_every_object_is_ready(self):
        greeting = dict(GREETING, space=level_world(7))
        sent = io.BytesIO()
        worker, status = run_worker(
            init_pair(), [greeting, ready(CHARACTER, space_revision=7),
                          ready(SECONDARY, space_revision=7)], sent.write)
        self.assertEqual("ready", status[0])
        self.assertEqual(2, len(worker.hello_reply()["targets"]))
        self.assertEqual(7, worker.space_revision)
        sent.seek(0)
        outgoing = types.SimpleNamespace(recv=sent.read)
        self.assertEqual("hello", mtou_protocol.recv_message(outgoing)["type"])
        for object_id in (CHARACTER, SECONDARY):
            packet = mtou_protocol.recv_message(outgoing)
            self.assertEqual((object_id, 7), (packet["object_id"], packet["space_revision"]))

    def test_a_ready_with_the_wrong_space_revision_ends_the_whole_set(self):
        greeting = dict(GREETING, space=level_world(7))
        for first, second in ((1, 7), (7, 1)):
            with self.subTest(first=first, second=second):
                _, status = run_worker(
                    init_pair(), [greeting, ready(CHARACTER, space_revision=first),
                                  ready(SECONDARY, space_revision=second)])
                self.assertEqual("error", status[0])
                self.assertEqual("INVALID_MESSAGE", status[3]["code"])
                self.assertIn("space_revision", status[3]["details"])

    def test_a_refused_second_object_ends_the_whole_set(self):
        error = {"type": "error", "code": "ANCHOR_MISMATCH",
                 "message": "The second target does not share the primary placement.",
                 "details": "Sword stands 120 cm away from Hero"}
        unused, status = run_worker(init_pair(), [GREETING, ready(CHARACTER), error])
        state, unused_detail, unused_warning, diagnostic = status
        self.assertEqual("error", state)
        self.assertEqual("ANCHOR_MISMATCH", diagnostic["code"])

    def test_each_ready_must_name_its_own_object(self):
        unused, status = run_worker(
            init_pair(), [GREETING, ready(CHARACTER), ready(CHARACTER)])
        state, unused_detail, unused_warning, diagnostic = status
        self.assertEqual("error", state)
        self.assertEqual("INVALID_MESSAGE", diagnostic["code"])
        self.assertIn("object_id", diagnostic["details"])

    def test_the_second_objects_differences_are_listed_apart(self):
        unused, status = run_worker(
            init_pair(),
            [GREETING, ready(CHARACTER, missing_in_maya=["Blink"]),
             ready(SECONDARY, missing_in_unreal=["Smile"])])
        warning = status[2]
        self.assertTrue(warning["has_warning"])
        self.assertEqual(["Blink"], warning["missing_in_maya"])
        self.assertEqual([mtou_session.SECONDARY_WARNING_PREFIX + "Smile"],
                         warning["missing_in_unreal"])


class _FakeOpenMaya(object):
    """The callback surface a streaming session registers, recorded."""

    def __init__(self):
        self.timers = []
        test = self

        class _SceneMessage(object):
            kBeforeNew, kBeforeOpen, kMayaExiting = 1, 2, 3

            @staticmethod
            def addCallback(message, callback):
                return 10 + message

        class _EventMessage(object):
            @staticmethod
            def addEventCallback(event, callback):
                return 30

        class _TimerMessage(object):
            @staticmethod
            def addTimerCallback(interval, callback):
                test.timers.append(callback)
                return 20 + len(test.timers)

        class _Message(object):
            @staticmethod
            def removeCallback(callback_id):
                return None

        self.MSceneMessage = _SceneMessage
        self.MEventMessage = _EventMessage
        self.MTimerMessage = _TimerMessage
        self.MMessage = _Message


class FirstPoseTests(unittest.TestCase):
    def test_sampling_waits_for_a_complete_distinct_set(self):
        for reply, reason in (
                (ready(CHARACTER, target_instance_id="secondary-target"), "object_id"),
                (ready(SECONDARY, target_instance_id="character-target"), "duplicate target_instance_id"),
                ({"type": "error", "code": "ANCHOR_MISMATCH", "message": "placement",
                  "details": "secondary anchor"}, "secondary anchor"),
                (ready(SECONDARY), None)):
            with self.subTest(reply=reply):
                self._check_first_pose(reply, reason)

    def _check_first_pose(self, reply, reason):
        primary, secondary = primary_scene(), secondary_scene()
        waiting = threading.Event()
        connected = threading.Event()
        events = []
        read_reply = mtou_session.SenderWorker._read_handshake_reply
        run_connected = mtou_session.SenderWorker._run_connected
        local, peer = socket.socketpair()
        local.setblocking(False)
        peer.settimeout(3)

        def connect(worker):
            worker._socket = local
            return local

        def read(worker, sock, expected):
            if expected == "ready" and first_consumed.is_set():
                waiting.set()
            result = read_reply(worker, sock, expected)
            if expected == "ready":
                first_consumed.set()
            return result

        def stream(worker, sock):
            connected.set()
            run_connected(worker, sock)

        first_consumed = threading.Event()
        with local, peer, contextlib.ExitStack() as stack:
            stack.enter_context(mock.patch.object(mtou_session, "om", _FakeOpenMaya()))
            stack.enter_context(mock.patch.object(mtou_session, "cmds", mock.MagicMock()))
            stack.enter_context(mock.patch.object(timeline.MayaTimeline, "sample_time",
                                                  return_value=(1.0, 24.0)))
            stack.enter_context(mock.patch.object(mtou_session.mayaapi, "run_deferred",
                                                  lambda action, unused: action()))
            stack.enter_context(mock.patch.multiple(
                mtou_session.SenderWorker, _connect=connect,
                _read_handshake_reply=read, _run_connected=stream))
            session = mtou_session.StreamingSession.start(
                primary, 24.0, events.append, playback_state=lambda: False, secondary_scene=secondary)
            stack.callback(session.stop)
            worker = session._worker
            self.assertEqual("hello", mtou_protocol.recv_message(peer)["type"])
            peer.sendall(mtou_protocol.encode_message(GREETING))
            for obj in (CHARACTER, SECONDARY):
                self.assertEqual(obj, mtou_protocol.recv_message(peer)["object_id"])
            peer.sendall(mtou_protocol.encode_message(ready(CHARACTER)))
            self.assertTrue(waiting.wait(2), worker.status())
            session._sample_and_submit(force=True)
            self.assertEqual((0, 0, []), (primary.samples, secondary.samples, events))
            self.assertFalse(select.select([peer], [], [], 0)[0])

            peer.sendall(mtou_protocol.encode_message(reply))
            if reason:
                worker.join(2)
                self.assertFalse(worker.is_alive())
                self.assertFalse(connected.is_set())
                session._sample_and_submit(force=True)
                self.assertEqual((0, 0), (primary.samples, secondary.samples))
                self.assertEqual(["failed"], [event.kind for event in events])
                self.assertEqual(reply.get("code", "INVALID_MESSAGE"), events[0].diagnostic["code"])
                self.assertIn(reason, events[0].diagnostic["details"])
                if reply["type"] == "ready":
                    self.assertEqual("INVALID_MESSAGE", mtou_protocol.recv_message(peer)["code"])
                self.assertEqual(b"", peer.recv(1))
                return

            self.assertTrue(connected.wait(2), worker.status())
            session._sample_and_submit(force=True)
            frame = recv_outgoing(peer)
            self.assertEqual(["ready"], [event.kind for event in events])
            self.assertEqual((1, 1), (primary.samples, secondary.samples))
            self.assertEqual((4242, 1, 1), (frame.session_id, frame.set_revision, frame.space_revision))
            self.assertEqual([0, 1], [row.slot for row in frame.objects])
            for row, value in zip(frame.objects, (1.0, 2.0)):
                self.assertEqual(((world_matrix(value),) * 2, (value,)), pose_wire.pose_values(row))


class FakeWorker(object):
    """The sender worker surface a streaming session drives."""

    def __init__(self, init_messages, hello_message, on_reply=None):
        self.init_messages = init_messages
        self.hello_message = hello_message
        self.frames = []
        self.controls = []
        self.state = "ready"

    def start(self):
        pass

    def status(self):
        return (self.state, "Connected", {"missing_in_unreal": [], "missing_in_maya": [],
                                          "bone_name_remaps": [], "has_warning": False},
                None)

    def submit(self, message):
        self.frames.append(pose_wire.decode_pose_payload(message[8:]))
        return True

    def submit_control(self, message, *, discard_latest=False):
        self.controls.append(message)

    session_id = 4242
    space_revision = 1

    def hello_reply(self):
        return dict(GREETING)

    def stop(self):
        pass

    def join(self, timeout=None):
        pass

    def end_ordered(self, discard_pending=True):
        pass

    def discard_pending_realtime(self):
        pass

    def forget_target(self, object_id):
        pass


class StreamingSetTests(unittest.TestCase):
    def setUp(self):
        self.fake_om = _FakeOpenMaya()
        self.workers = []
        stack = contextlib.ExitStack()
        stack.enter_context(mock.patch.object(timeline.MayaTimeline, "sample_time", return_value=(1.0, 24.0)))
        stack.enter_context(mock.patch.object(mtou_session, "om", self.fake_om))
        stack.enter_context(mock.patch.object(mtou_session, "cmds", mock.MagicMock()))
        stack.enter_context(mock.patch.object(
            mtou_session, "SenderWorker",
            side_effect=lambda *args, **kwargs: self.workers.append(
                FakeWorker(*args, **kwargs)) or self.workers[-1]))
        stack.enter_context(mock.patch.object(
            mtou_session.mayaapi, "run_deferred", lambda action, unused: action()))
        self.addCleanup(stack.close)
        self.primary = primary_scene()
        self.secondary = secondary_scene()

    def start(self, **kwargs):
        events = []
        session = mtou_session.StreamingSession.start(
            self.primary, 24.0, events.append, playback_state=lambda: False,
            secondary_scene=self.secondary, **kwargs)
        return session, self.workers[-1], events

    def test_one_init_per_object_with_the_same_set(self):
        session, worker, unused = self.start()
        self.assertEqual([CHARACTER, SECONDARY],
                         [message["object_id"] for message in worker.init_messages])
        for message in worker.init_messages:
            self.assertEqual([CHARACTER, SECONDARY], message["set_objects"])
            self.assertEqual(1, message["set_revision"])
        self.assertEqual((CHARACTER, SECONDARY), session.set_objects)
        self.assertEqual({CHARACTER: self.primary, SECONDARY: self.secondary},
                         session.object_scenes())

    def test_the_model_workflow_refuses_a_second_object(self):
        with self.assertRaises(mtou_session.StreamingSessionError) as caught:
            self.start(workflow=mtou_config.WORKFLOW_MODEL)
        self.assertEqual("OBJECT_SET_UNSUPPORTED", caught.exception.code)

    def test_realtime_frames_sample_both_objects_in_one_message(self):
        session, worker, events = self.start()
        session._sample_and_submit(force=True)
        self.assertEqual("ready", events[0].kind)
        frame = worker.frames[-1]
        self.assertEqual([0, 1], [row.slot for row in frame.objects])
        self.assertEqual(((world_matrix(1.0),) * 2, (1.0,)), pose_wire.pose_values(frame.objects[0]))
        self.assertEqual(((world_matrix(2.0),) * 2, (2.0,)), pose_wire.pose_values(frame.objects[1]))
        self.assertEqual(1, self.primary.samples)
        self.assertEqual(1, self.secondary.samples)

    def test_a_changed_second_object_ends_the_session(self):
        session, worker, events = self.start()
        self.secondary.revision = 2
        session._sample_and_submit(force=True)
        self.assertEqual("failed", events[-1].kind)
        self.assertIn("副对象", events[-1].diagnostic["message"])

    def test_a_secondary_only_change_sends_one_complete_set(self):
        session, worker, unused = self.start()

        def tick():
            session._last_sample_time = None
            session._sample_and_submit()

        tick()
        tick()
        self.assertEqual(1, len(worker.frames))
        self.secondary.value = 3.0
        tick()
        self.assertEqual(2, len(worker.frames))
        self.assertEqual(worker.frames[0].objects[0], worker.frames[1].objects[0])
        self.assertEqual((3.0,), pose_wire.pose_values(worker.frames[1].objects[1])[1])

    def test_removal_closes_the_old_set_until_unreal_confirms(self):
        session, worker, unused = self.start()
        session._sample_and_submit(force=True)
        revision = session.request_secondary_removal(4242, "pairing window")
        self.assertEqual(2, revision)
        self.assertEqual({"type": "remove_object", "session_id": 4242,
                          "object_id": SECONDARY, "set_revision": 2,
                          "detail": "pairing window"}, worker.controls[-1])
        self.assertTrue(session.removal_pending)
        frames = len(worker.frames)
        session._sample_and_submit(force=True)
        self.assertEqual(frames, len(worker.frames), "no frame of the closed set")
        # A repeated request waits for the same confirmation.
        self.assertEqual(2, session.request_secondary_removal(4242))
        self.assertEqual(1, len(worker.controls))

        removed = session.adopt_removal({
            "type": "object_removed", "session_id": 4242, "object_id": SECONDARY,
            "set_revision": 2, "detail": ""})
        self.assertIs(self.secondary, removed)
        self.assertFalse(session.removal_pending)
        self.assertEqual(2, session.set_revision)
        self.assertEqual((CHARACTER,), session.set_objects)
        # The primary continues at once, in the one-object frame shape.
        self.assertEqual([0], [row.slot for row in worker.frames[-1].objects])
        self.assertEqual(frames + 1, len(worker.frames))

    def test_a_removal_requested_while_sampling_discards_the_old_set(self):
        session, worker, unused = self.start()

        def sample_then_remove(previous=None, timings=None):
            session.request_secondary_removal(4242)
            return sample(1, (world_matrix(), world_matrix()), (1.0,))

        with mock.patch.object(self.secondary, "sample_world", side_effect=sample_then_remove):
            session._sample_and_submit(force=True)
        self.assertTrue(session.removal_pending)
        self.assertEqual([], worker.frames)
        session.adopt_removal({"type": "object_removed", "session_id": 4242,
                               "object_id": SECONDARY, "set_revision": 2})
        self.assertEqual([0], [row.slot for row in worker.frames[-1].objects])

    def test_an_unreal_started_removal_is_adopted_too(self):
        session, worker, unused = self.start()
        removed = session.adopt_removal({
            "type": "object_removed", "session_id": 4242, "object_id": SECONDARY,
            "set_revision": 2, "detail": "removed in Unreal"})
        self.assertIs(self.secondary, removed)
        self.assertEqual((CHARACTER,), session.set_objects)
        # A repeated confirmation of the set this session already has is noted.
        self.assertIsNone(session.adopt_removal({
            "type": "object_removed", "session_id": 4242, "object_id": SECONDARY,
            "set_revision": 2, "detail": ""}))
        with self.assertRaises(mtou_session.StreamingSessionError):
            session.adopt_removal({"type": "object_removed", "object_id": CHARACTER,
                                   "set_revision": 3})


    def test_sequence_sends_time_rate_and_secondary_changes_without_idle_duplicates(self):
        session, worker, unused = self.start()
        session._sample_and_submit(force=True)
        clock = mock.Mock(return_value=(-3.5, 24.0))
        session._timeline.sample_time = clock
        session._sample_and_submit(immediate=True)
        clock.assert_not_called()
        self.assertEqual(1, len(worker.frames))

        session.set_sequence_revision(3)
        self.assertEqual(2, len(worker.frames))
        session._sample_and_submit(immediate=True)
        self.assertEqual(2, len(worker.frames))
        clock.return_value = -3.25, 24.0
        session._sample_and_submit(immediate=True)
        clock.return_value = -3.25, 23.976
        session.change_rate(23.976)
        self.secondary.value = 3.0
        session._sample_and_submit(immediate=True)
        self.assertEqual([(-3.5, 24), (-3.25, 24), (-3.25, 23.976), (-3.25, 23.976)],
                         [(item.maya_frame, item.scene_fps) for item in worker.frames[1:]])
        for item in worker.frames[1:]:
            self.assertEqual({"mode_revision": 3}, item.metadata)
            self.assertEqual([0, 1], [row.slot for row in item.objects])
        self.assertEqual((3.0,), pose_wire.pose_values(worker.frames[-1].objects[1])[1])
        session.set_sequence_revision(None)
        self.assertEqual({}, worker.frames[-1].metadata)
        clock.return_value = 8.0, 24.0
        session._sample_and_submit(immediate=True)
        self.assertEqual(6, len(worker.frames))

    def test_sequence_exit_republishes_once_when_either_object_recovers_its_last_pose(self):
        for scene in (self.primary, self.secondary):
            with self.subTest(root=scene.snapshot().root), \
                    mock.patch.object(mtou_session.time, "time", return_value=1.0) as now:
                session, worker, events = self.start()
                session._timeline.sample_time.return_value = (1.0, 24.0)
                session.set_sequence_revision(3)
                previous, = worker.frames
                self.assertEqual({"mode_revision": 3}, previous.metadata)
                with mock.patch.object(scene, "sample_world", side_effect=FloatingPointError(
                        "Non-finite world matrix for bone 0")):
                    session.set_sequence_revision(None)
                    self.assertEqual("pose_rejected", events[-1].kind)
                    self.assertTrue(session.is_ready)
                    self.assertEqual([previous], worker.frames)

                tick = self.fake_om.timers[-1]
                now.return_value = 1.001
                tick()
                self.assertEqual([previous], worker.frames)
                session._timeline.sample_time.return_value = (8.0, 24.0)
                now.return_value = 1.05
                tick()
                self.assertEqual(2, len(worker.frames))
                resumed = worker.frames[-1]
                self.assertEqual(({}, 8.0, previous.objects),
                                 (resumed.metadata, resumed.maya_frame, resumed.objects))
                now.return_value = 1.10
                tick()
                self.assertEqual(2, len(worker.frames))

    def test_camera_import_suppresses_intermediate_frames_and_resumes_even_after_failure(self):
        session, worker, unused = self.start()
        session.set_sequence_revision(6)
        self.assertEqual(1, len(worker.frames))
        with self.assertRaisesRegex(ValueError, "aborted"):
            with session.importing_camera():
                self.secondary.value = 2.5
                session._on_time_changed()
                session._sample_and_submit(force=True)
                session.change_rate(30)
                self.assertEqual(1, len(worker.frames))
                self.secondary.value = 2.0
                raise ValueError("aborted")
        self.assertEqual(2, len(worker.frames))
        self.assertEqual(worker.frames[0], worker.frames[1])


class PanelSession(object):
    """The streaming session surface the panel's object actions use."""

    def __init__(self, secondary=None):
        self.secondary_scene = secondary
        self.set_objects = (CHARACTER, SECONDARY) if secondary else (CHARACTER,)
        self.set_revision = 1
        self.removal_pending = False
        self.requests = []
        self.adopted = []
        self.stopped = False
        self.hello_reply = dict(GREETING)
        self.time_control = mtou_timecontrol.TimeControl()
        # The panel's statement handler, as connect() would register it.
        self.statement_handler = None

    def is_ready(self):
        return True

    def route(self, reply):
        """Deliver one Unreal message the way the connection's sender does."""
        return mtou_session.route_reply(reply, self.time_control, self.statement_handler)

    def request_secondary_removal(self, session_id, detail=""):
        self.requests.append((session_id, detail))
        self.removal_pending = True
        return 2

    def adopt_removal(self, message):
        self.adopted.append(message)
        removed, self.secondary_scene = self.secondary_scene, None
        self.removal_pending = False
        self.set_revision = message["set_revision"]
        self.set_objects = (CHARACTER,)
        return removed

    def stop(self):
        self.stopped = True

    def restart_status(self):
        return None, None, None

    def fence_for_disconnect(self, diagnostic):
        self.release_restart_leases()

    def release_restart_leases(self):
        self.time_control.terminate()


class PanelObjectTests(unittest.TestCase):
    def route(self, session, reply):
        session.statement_handler = (
            lambda statement: self.controller._on_session_statement(
                {"session": session}, statement))
        return session.route(reply)

    def setUp(self):
        self.cmds = mock.MagicMock()
        self.cmds.currentUnit.side_effect = lambda **kwargs: "cm" if kwargs.get("linear") else "film"
        stack = contextlib.ExitStack()
        for module in (mtou_controller, mtou_mayaapi, mtou_scene):
            if hasattr(module, "cmds"):
                stack.enter_context(mock.patch.object(module, "cmds", self.cmds))
        stack.enter_context(mock.patch.object(mtou_controller, "require_maya", lambda: None))
        self.deferred = []
        stack.enter_context(mock.patch.object(
            mtou_controller.Controller, "_defer_ui",
            lambda controller, action: self.deferred.append(action)))
        self.errors = []
        stack.enter_context(mock.patch.object(
            mtou_controller.Controller, "_notify_diagnostic",
            lambda controller, diagnostic, warning=False: self.errors.append(diagnostic)))
        stack.enter_context(mock.patch.object(
            mtou_controller.Controller, "_on_cached_playback_view", lambda *a: None))
        self.addCleanup(stack.close)
        self.controller = mtou_controller.Controller()
        self.controller._scene = primary_scene()

    def flush(self):
        while self.deferred:
            self.deferred.pop(0)()

    def select(self, *paths, types_by_path=None):
        types_by_path = types_by_path or {}
        self.cmds.ls.return_value = list(paths)
        self.cmds.nodeType.side_effect = lambda path: types_by_path.get(path, "joint")

    def test_the_second_object_must_not_overlap_the_primary(self):
        self.select("|Hero|root|spine")
        self.controller.set_secondary_object()
        self.assertIsNone(self.controller._secondary_scene)
        self.assertEqual("SECONDARY_ROOT_OVERLAP", self.errors[-1]["code"])
        self.assertTrue(mtou_controller.roots_overlap("|A|root", "|A|root|b"))
        self.assertFalse(mtou_controller.roots_overlap("|A|root", "|A|root2"))

    def test_setting_the_second_object_while_connected_ends_the_connection(self):
        session = PanelSession()
        self.controller._session = session
        self.select("|Sword|root")
        captured = secondary_scene()
        with mock.patch.object(mtou_controller.CharacterScene, "capture",
                               return_value=captured) as capture:
            self.controller.set_secondary_object()
        self.assertTrue(session.stopped)
        self.assertIs(captured, self.controller._secondary_scene)
        self.assertTrue(capture.call_args[1]["display_optional"])

    def test_model_workflow_requires_explicit_primary_only_choice(self):
        self.controller._secondary_scene = secondary_scene()
        self.controller.set_workflow(mtou_config.WORKFLOW_MODEL)
        self.assertEqual(mtou_config.WORKFLOW_ANIMATION, self.controller.settings.workflow)
        self.assertEqual("OBJECT_SET_UNSUPPORTED", self.errors[-1]["code"])
        self.assertTrue(self.controller.objects_state()["requested"])
        self.controller.remove_secondary_object()
        self.controller.set_workflow(mtou_config.WORKFLOW_MODEL)
        self.assertEqual(mtou_config.WORKFLOW_MODEL, self.controller.settings.workflow)

    def test_cached_playback_is_unavailable_for_a_two_object_set(self):
        self.controller._session = PanelSession(secondary_scene())
        self.controller.set_mode(mtou_config.CACHED_MODE)
        self.assertEqual(mtou_config.REALTIME_MODE, self.controller._mode)
        self.assertEqual("OBJECT_SET_UNSUPPORTED", self.errors[-1]["code"])

    def test_removing_while_connected_asks_unreal_and_adopts_its_answer(self):
        secondary = secondary_scene()
        session = PanelSession(secondary)
        self.controller._session = session
        self.controller._secondary_scene = secondary
        self.controller._save_settings(secondary_root="|Sword|root")
        self.controller.remove_secondary_object()
        self.assertEqual([(4242, "removed in the Maya connection page")], session.requests)
        self.assertEqual("正在移除副对象，等待 Unreal 确认",
                         self.controller.objects_state()["state"])
        self.assertFalse(self.controller.object_actions()["remove"][0])

        reply = {"type": "object_removed", "session_id": 4242, "object_id": SECONDARY,
                 "set_revision": 2, "detail": ""}
        self.assertTrue(self.route(session, reply))
        with mock.patch.object(mtou_controller, "CachedPlayback"):
            self.flush()
        self.assertEqual([reply], session.adopted)
        self.assertEqual("|Sword|root", self.controller.settings.secondary_root)
        self.assertFalse(self.controller.objects_state()["participating"])
        self.assertFalse(self.controller.objects_state()["requested"])
        self.assertTrue(self.controller.object_actions()["join"][0])
        self.assertEqual((CHARACTER,), session.set_objects)
        self.assertFalse(session.stopped)
        self.assertIsNone(self.controller._secondary_scene)
        self.assertTrue(secondary.closed)
        self.assertIn("已移除副对象", self.controller._object_set_detail)

    def deliver_pair_warning(self, session, primary=False, secondary=False):
        session.submit_sequence = mock.Mock()
        _, status = run_worker(init_pair(), [
            GREETING, ready(CHARACTER, missing_in_maya=["Blink"] if primary else [],
                            target_morph_count=2 if primary else 1),
            ready(SECONDARY, missing_in_unreal=["Smile"] if secondary else [],
                  accepted_morph_count=0 if secondary else 1, target_morph_count=0 if secondary else 1)])
        self.assertEqual("ready", status[0])
        self.controller._on_streaming_session_event(
            session, mtou_session.StreamingSessionEvent("ready", warning=status[2]))

    def test_expression_feedback_tracks_confirmed_members_without_rewriting_history(self):
        for maya_request in (True, False):
            for primary, secondary in ((False, True), (True, True), (True, False)):
                with self.subTest(maya_request=maya_request, primary=primary, secondary=secondary):
                    controller = self.controller = mtou_controller.Controller()
                    controller._scene = primary_scene()
                    controller._save_settings(secondary_root="|Sword|root", show_popups=False)
                    controller._secondary_scene = secondary_scene()
                    session = controller._session = PanelSession(controller._secondary_scene)
                    self.deliver_pair_warning(session, primary, secondary)
                    before = controller.snapshot()
                    self.assertIn("未完全匹配", before["expression_feedback"])
                    self.assertEqual(primary, "主角色" in before["expression_feedback"])
                    self.assertEqual(secondary, "副对象" in before["expression_feedback"])
                    history = before["connection_difference"]
                    self.assertEqual(primary, "Blink" in history["details"])
                    self.assertEqual(secondary, "副对象 · Smile" in history["details"])
                    if maya_request:
                        controller.remove_secondary_object()
                    self.assertTrue(self.route(session, {
                        "type": "object_removed", "session_id": 4242, "object_id": SECONDARY,
                        "set_revision": 2, "detail": ""}))
                    self.assertEqual(before["expression_feedback"], controller.snapshot()["expression_feedback"])
                    with mock.patch.object(mtou_controller, "CachedPlayback"):
                        self.flush()
                    after = controller.snapshot()
                    self.assertFalse(after["objects"]["participating"])
                    self.assertEqual(primary, "未完全匹配" in after["expression_feedback"])
                    self.assertNotIn("副对象", after["expression_feedback"])
                    self.assertEqual(history, after["connection_difference"])
                    self.assertEqual("secondary_remove", after["diagnostic"]["operation"])
                    self.assertEqual("success", after["diagnostic"]["outcome"])
                    self.assertFalse(self.errors)

    def test_rejoined_object_uses_new_negotiation_instead_of_the_previous_difference(self):
        controller = self.controller
        controller._save_settings(secondary_root="|Sword|root", show_popups=False)
        controller._secondary_scene = secondary_scene()
        original = controller._session = PanelSession(controller._secondary_scene)
        self.deliver_pair_warning(original, secondary=True)
        reply = {"type": "object_removed", "session_id": 4242, "object_id": SECONDARY,
                 "set_revision": 2, "detail": ""}
        self.route(original, reply)
        with mock.patch.object(mtou_controller, "CachedPlayback"):
            self.flush()
        self.assertNotIn("未完全匹配", controller.snapshot()["expression_feedback"])

        original.stop = lambda: controller._on_streaming_session_event(
            original, mtou_session.StreamingSessionEvent("stopped"))
        self.select("|Sword|root")
        secondary = secondary_scene()
        secondary.refresh_for_restart = secondary.snapshot
        joined = PanelSession(secondary)
        with mock.patch.object(controller, "_capture_secondary", return_value=secondary), \
                mock.patch.object(mtou_controller.StreamingSession, "start", return_value=joined):
            controller.join_secondary_object()
        self.assertIs(joined, controller._session)
        self.deliver_pair_warning(joined, primary=True)
        current = controller.snapshot()
        self.assertTrue(current["objects"]["participating"])
        self.assertIn("主角色", current["expression_feedback"])
        self.assertNotIn("副对象", current["expression_feedback"])
        self.assertIn("Blink", current["connection_difference"]["details"])
        self.assertNotIn("Smile", current["connection_difference"]["details"])

    def connect_delivering(self, session, *early):
        """connect() whose sender reports ``early`` before start() returns."""
        handlers = []

        def start(*args, **kwargs):
            session.statement_handler = kwargs["on_statement"]
            handlers.append(kwargs["on_statement"])
            for reply in early:
                session.route(reply)
            return session

        with mock.patch.object(mtou_controller.StreamingSession, "start",
                               side_effect=start):
            self.controller.connect()
        return handlers[0]

    def test_rejoin_validates_before_ending_the_primary_session(self):
        primary = PanelSession()
        controller = self.controller
        controller._session = primary
        controller._save_settings(secondary_root="|Sword|root")
        self.select()
        controller.join_secondary_object()
        self.assertIs(controller._session, primary)
        self.assertFalse(primary.stopped)
        self.assertFalse(controller.objects_state()["requested"])

        self.select("|Sword|root")
        secondary = secondary_scene()
        secondary.refresh_for_restart = secondary.snapshot

        def stop():
            controller._on_streaming_session_event(
                primary, mtou_session.StreamingSessionEvent("stopped"))

        primary.stop = mock.Mock(side_effect=stop)
        joined = PanelSession(secondary)
        with mock.patch.object(controller, "_capture_secondary", return_value=secondary), \
                mock.patch.object(mtou_controller.StreamingSession, "start",
                                  return_value=joined) as start:
            controller.join_secondary_object()
        primary.stop.assert_called_once()
        self.assertIs(secondary, start.call_args.kwargs["secondary_scene"])
        self.assertTrue(controller.objects_state()["participating"])

    def test_connection_loss_respects_the_requested_set(self):
        for removing in (False, True):
            with self.subTest(removing=removing):
                secondary = secondary_scene()
                self.controller._save_settings(secondary_root="|Sword|root")
                self.controller._secondary_scene = secondary
                session = PanelSession(secondary)
                self.controller._session = session
                if removing:
                    self.controller.remove_secondary_object()
                self.controller._on_streaming_session_event(
                    session, mtou_session.StreamingSessionEvent("failed"))
                self.assertEqual("|Sword|root", self.controller.settings.secondary_root)
                self.assertEqual(not removing, self.controller.objects_state()["requested"])
                self.assertEqual(removing, secondary.closed)

    def test_a_removal_confirmed_before_start_returns_is_adopted(self):
        secondary = secondary_scene()
        self.controller._secondary_scene = secondary
        session = PanelSession(secondary)
        reply = {"type": "object_removed", "session_id": 4242, "object_id": SECONDARY,
                 "set_revision": 2, "detail": ""}

        self.connect_delivering(session, reply)
        with mock.patch.object(mtou_controller, "CachedPlayback"):
            self.flush()

        self.assertIs(session, self.controller._session)
        self.assertEqual([reply], session.adopted)
        self.assertEqual(2, session.set_revision)
        self.assertIsNone(self.controller._secondary_scene)
        self.assertTrue(secondary.closed)

    def test_a_late_removal_of_an_ended_connection_is_dropped(self):
        secondary = secondary_scene()
        self.controller._secondary_scene = secondary
        old = PanelSession(secondary)
        old_handler = self.connect_delivering(old)
        self.controller._session = None
        current = PanelSession(secondary)
        self.connect_delivering(current)

        old_handler({"type": "object_removed", "session_id": 4242,
                     "object_id": SECONDARY, "set_revision": 2,
                     "detail": ""})
        with mock.patch.object(mtou_controller, "CachedPlayback"):
            self.flush()

        self.assertEqual([], old.adopted)
        self.assertEqual([], current.adopted)
        self.assertIs(secondary, self.controller._secondary_scene)
        self.assertFalse(secondary.closed)

    def test_removing_without_a_connection_releases_the_live_capture(self):
        secondary = secondary_scene()
        self.controller._secondary_scene = secondary
        self.controller.remove_secondary_object()
        self.assertIsNone(self.controller._secondary_scene)
        self.assertTrue(secondary.closed)

    def test_a_removal_for_another_session_does_not_touch_the_current_set(self):
        secondary = secondary_scene()
        session = PanelSession(secondary)
        self.controller._session = session
        self.controller._secondary_scene = secondary
        self.route(session, {"type": "object_removed", "session_id": 4241,
                             "object_id": SECONDARY, "set_revision": 2, "detail": ""})
        self.flush()
        self.assertEqual([], session.adopted)
        self.assertIs(secondary, self.controller._secondary_scene)

    def test_snapshot_subscriptions_survive_page_changes_and_keep_the_set(self):
        received = []
        unsubscribe = self.controller.subscribe(received.append)
        self.controller._secondary_scene = secondary_scene()
        self.controller._publish()
        self.assertEqual("|Sword|root", received[-1]["secondary"])
        self.assertTrue(received[-1]["actions"]["remove_secondary"][0])
        unsubscribe()
        self.controller._publish()
        self.assertEqual(1, len(received))
        self.assertEqual("|Sword|root", self.controller.snapshot()["secondary"])

    def test_diagnostics_name_the_set_without_scene_paths(self):
        self.controller._secondary_scene = secondary_scene()
        self.controller._session = PanelSession(self.controller._secondary_scene)
        from mtou_livelink.diagnostics import object_set_diagnostic_text
        text = object_set_diagnostic_text(self.controller.objects_state())
        self.assertIn("character、secondary", text)
        self.assertIn("set：1", text)
        self.assertNotIn("|Sword|root", text)

    def test_the_objects_state_tells_what_the_set_does(self):
        self.assertEqual("只连接主角色", self.controller.objects_state()["state"])
        self.controller._secondary_scene = secondary_scene()
        state = self.controller.objects_state()
        self.assertEqual("|Sword|root", state["secondary"])
        self.assertIn("无 Display 控制器", state["secondary_detail"])
        self.assertIn("连接后", state["state"])
        self.controller._save_settings(secondary_root="|Sword|root")
        self.controller.remove_secondary_object()
        self.controller.set_workflow(mtou_config.WORKFLOW_MODEL)
        self.assertIn("模型工作流只支持单个角色",
                      self.controller.objects_state()["state"])


class SceneDisplayOptionalTests(unittest.TestCase):
    def test_mesh_labels_are_sorted_and_disambiguate_duplicate_short_names(self):
        self.assertEqual("left|shirt, right|shirt, shoes", mtou_scene.mesh_label([
            "|hero|right|shirt", "|hero|shoes", "|hero|left|shirt", "|hero|shoes"]))

    def test_automatic_display_uses_one_legal_controller_and_enum_pair(self):
        candidates = ["|Hero|bad|Display_ctrl", "|Hero|good|Display_ctrl"]
        enums = {candidates[0]: [], candidates[1]: [{"attribute": "wardrobe"}]}
        with mock.patch.object(mtou_scene, "display_candidates", return_value=candidates), \
             mock.patch.object(mtou_scene, "enum_attributes", side_effect=enums.__getitem__):
            self.assertEqual((candidates[1], "wardrobe"),
                             mtou_scene.CharacterScene._resolve_display("|Hero|root", None, None))
            enums[candidates[0]] = [{"attribute": "other"}]
            self.assertEqual((None, None),
                             mtou_scene.CharacterScene._resolve_display("|Hero|root", None, None))

    def test_explicit_invalid_controller_remains_an_error(self):
        with mock.patch.object(mtou_scene, "long_transform", return_value="|Other|Display_ctrl"):
            with self.assertRaises(mtou_scene.CharacterSceneError) as caught:
                mtou_scene.CharacterScene._resolve_display(
                    "|Hero|root", "|Other|Display_ctrl", None)
        self.assertEqual("INVALID_DISPLAY", caught.exception.code)

    def test_a_root_without_display_resolves_without_an_outfit(self):
        with mock.patch.object(mtou_scene, "display_candidates", return_value=[]):
            self.assertEqual(
                (None, None),
                mtou_scene.CharacterScene._resolve_display("|Sword|root", None, None,
                                                           display_optional=True))
            self.assertEqual(
                (None, None),
                mtou_scene.CharacterScene._resolve_display("|Hero|root", None, None))


if __name__ == "__main__":
    unittest.main()
