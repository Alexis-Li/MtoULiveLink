# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Real-time streaming session, sender worker and negotiation events."""

import errno
import queue
import select
import socket
import threading
import time
from collections import deque
from uuid import uuid4

from .strings import text
from . import config, mayaapi
from .config import (
    CACHED_MODE,
    CHARACTER_OBJECT_ID,
    DEFAULT_PLAYBACK_CAP,
    ERROR_CLOSE_WINDOW_SECONDS,
    LINKAGE_MODE,
    REALTIME_MODE,
    SECONDARY_OBJECT_ID,
    WORKFLOW_ANIMATION,
    WORKFLOWS,
)
from .diagnostics import (
    DIAGNOSTICS,
    blendshape_warning_from_reply,
    error_reply_diagnostic,
    filter_bone_driven_differences,
    make_diagnostic,
    version_mismatch_diagnostic,
)
from .mayaapi import cmds, om
from .performance import StageTimings
from .protocol import (
    CAPABILITY_NOT_NEGOTIATED,
    DEFAULT_CAPABILITIES,
    capability_error,
    ProtocolVersionMismatch,
    character_space,
    encode_message,
    exact_int,
    finite_float,
    make_hello_message,
    make_init_message,
    make_remove_object_message,
    make_restart_cancel_message,
    make_restart_prepared_message,
    make_restart_request_message,
    make_linkage_end_ack,
    negotiated_capabilities,
    recv_message,
    required_capability,
    RESTART_STOP_CODES,
    validate_ready_identities,
    validate_reply,
)
from .pose_wire import REALTIME, PoseObject, encode_pose_packet
from .scene import CharacterSceneError
from .space import validate_frame_rate
from .timecontrol import TimeControl, TimeControlRefused
from .timeline import MayaTimeline, maya_is_playing, normalize_playback_cap


class LatestFrame(object):
    def __init__(self):
        self._lock = threading.Lock()
        self._value = None

    def put(self, value):
        with self._lock:
            replaced = self._value is not None
            self._value = value
            return replaced

    def take(self):
        with self._lock:
            value, self._value = self._value, None
            return value


# Where each Unreal message goes after the handshake, fixed for the life of the
# connection. Statements reach the session's statement handler in every mode;
# results reach the holder of the time-control state they belong to and are
# dropped while nobody holds it. An ``error`` is routed by its identity (see
# StreamingSession._route_error); any other type ends the connection.
STATEMENTS = "statements"
REPLY_ROUTES = {
    "mode_state": STATEMENTS,
    "object_removed": STATEMENTS,
    "camera_time": LINKAGE_MODE,
    "applied": LINKAGE_MODE,
    "cache_ready": CACHED_MODE,
    "cache_playing": CACHED_MODE,
    "cache_progress": CACHED_MODE,
    "cache_complete": CACHED_MODE,
    "cache_paused": CACHED_MODE,
    "cache_resumed": CACHED_MODE,
    "cache_seeked": CACHED_MODE,
    "cache_looped": CACHED_MODE,
    "cache_loop_changed": CACHED_MODE,
    "cache_stopped": CACHED_MODE,
    "cache_cleared": CACHED_MODE,
}


def route_reply(reply, time_control, on_statement=None, note_reason=None):
    """Deliver one post-ready Unreal message by REPLY_ROUTES (sender thread).

    An error with an upload or play identity belongs to Cached Playback. Any
    other error goes to ``on_statement`` to be reported, except the ``CACHE_``
    codes the protocol ignores without an identity, and ``note_reason`` keeps
    it unless ``on_statement`` returned False (routine scheduling). Whether the
    connection ends is Unreal's decision: when it closes the socket right
    after the noted error, that error is the reason. Returns False for a
    message the connection does not accept.
    """
    kind = reply.get("type")
    if kind == "error":
        if (exact_int(reply.get("upload_id")) is not None
                or exact_int(reply.get("play_id")) is not None):
            time_control.deliver(CACHED_MODE, reply)
        elif not str(reply.get("code") or "").startswith("CACHE_"):
            reported = on_statement(reply) if on_statement is not None else None
            if reported is not False and note_reason is not None:
                note_reason(error_reply_diagnostic(reply))
        return True
    route = REPLY_ROUTES.get(kind)
    if route is None:
        return False
    if kind == "cache_cleared":
        time_control.cache_cleared(exact_int(reply.get("clear_id")))
    if route == STATEMENTS:
        if on_statement is not None:
            on_statement(reply)
    else:
        time_control.deliver(route, reply)
    return True

# A second object's negotiation differences are listed with this prefix, so
# the warning dialog tells them apart from the primary character's.
SECONDARY_WARNING_PREFIX = text("secondary_warning_prefix")


def merge_object_warnings(warnings):
    """One warning for the whole set; the second object's entries are prefixed."""
    merged = {"missing_in_unreal": [], "missing_in_maya": [],
              "bone_name_remaps": [], "has_warning": False}
    for index, warning in enumerate(warnings):
        prefix = "" if index == 0 else SECONDARY_WARNING_PREFIX
        for key in ("missing_in_unreal", "missing_in_maya", "bone_name_remaps"):
            merged[key].extend(prefix + str(value) for value in warning.get(key) or ())
        merged["has_warning"] = merged["has_warning"] or bool(warning.get("has_warning"))
    return merged


def invalid_reply_diagnostic(error):
    """The diagnostic of a reply the protocol refuses.

    A reply of another protocol version is a version mismatch, which names the
    version it declared; every other refusal is an invalid message.
    """
    if isinstance(error, ProtocolVersionMismatch):
        return version_mismatch_diagnostic(
            plugin_version=error.peer_plugin_version,
            protocol_version=error.peer_protocol_version,
            message=str(error), details=str(error))
    return make_diagnostic("INVALID_MESSAGE", str(error), details=str(error))


RESTART_COORDINATION_SECONDS = 5.0
RESTART_TOTAL_SECONDS = 32.0
HANDSHAKE_PHASE_SECONDS = 5.0
NETWORK_POLL_SECONDS = 0.05


class RestartWindow(object):
    """Immutable deadlines and the first terminal result across TCP connections."""

    def __init__(self, worker=None):
        now = time.monotonic()
        self.coordination_deadline = now + RESTART_COORDINATION_SECONDS
        self.deadline = now + RESTART_TOTAL_SECONDS
        self._lock = threading.Lock()
        self._failure = None
        self._worker = worker

    @property
    def failure(self):
        with self._lock:
            return self._failure

    def stop(self, diagnostic):
        with self._lock:
            if self._failure is None:
                self._failure = diagnostic
            return self._failure

    def handoff(self, worker):
        with self._lock:
            self._worker = worker

    def remaining(self, worker, coordinating, awaiting):
        with self._lock:
            if self._worker is not worker or self._failure is not None:
                raise _RestartInterrupted()
            deadline = self.coordination_deadline if coordinating else self.deadline
            remaining = deadline - time.monotonic()
            if remaining <= 0.0:
                self._failure = make_diagnostic("RESTART_TIMEOUT", details=awaiting)
                raise _RestartInterrupted()
            return remaining


class _RestartInterrupted(Exception):
    pass


class _DeadlineReader(object):
    """Keep the framing reader inside one phase budget, including partial reads."""

    def __init__(self, worker, sock, deadline, awaiting):
        self._worker = worker
        self._socket = sock
        self._deadline = deadline
        self._awaiting = awaiting

    def recv(self, size):
        while True:
            timeout = self._worker._remaining(self._deadline, self._awaiting)
            try:
                return self._socket.recv(size)
            except (BlockingIOError, socket.timeout):
                select.select([self._socket], [], [], timeout)


class SenderWorker(threading.Thread):
    def __init__(self, init_message, hello_message=None, on_reply=None,
                 restart=None, expected_source=None, expected_targets=None,
                 permit_session_id=None):
        threading.Thread.__init__(self, name="MtoULiveLinkSender")
        self.daemon = True
        # One init per object of the set, primary first; a single dict is the
        # one-character set.
        if isinstance(init_message, (list, tuple)):
            self._init_messages = [dict(message) for message in init_message]
        else:
            self._init_messages = [init_message]
        self._hello_message = hello_message
        self._expected_source = expected_source
        self._expected_targets = expected_targets
        self._permit_session_id = permit_session_id
        self._target_identities = {}
        self._hello_reply = None
        self._space = None
        self._restart = restart
        self._restart_phase = None
        self._restart_token = None
        self._restart_packets = []
        self._prepared_revision = None
        self._init_started = False
        self._init_available = restart is None
        self._message_in_flight = False
        self._cancel_attempted = False
        self._peer_stopped = False
        self._latest = LatestFrame()
        self._realtime_timings = StageTimings()
        self._realtime_sent = 0
        self._realtime_sent_times = deque()
        self._realtime_replaced = 0
        self._peer_realtime_metrics = False
        self._peer_capabilities = None
        self._capability_diagnostic = None
        self._ue_metrics = None
        self._metrics_set_revision = None
        self._metrics_pending_set = None
        self._metrics_pending_clear = None
        self._metrics_pending_leave = None
        self._metrics_mode_revision = 0
        self._metrics_peer_realtime = True
        # Cache uploads bound pose records in chunks. JSON control messages
        # share one cap across ordered and carryover delivery.
        self._queued_controls = 0
        self._ordered = queue.Queue()
        # Controls queued in ordered mode survive the switch back to Latest
        # mode here, so a mode transition can never strand queued work.
        self._carryover = queue.Queue()
        self._ordered_mode = False
        self._stop_event = threading.Event()
        self._final_mode_refusal = None
        self._lock = threading.Lock()
        self._send_lock = threading.Lock()
        self._socket = None
        self._state = "connecting"
        self._detail = "Connecting to Unreal..."
        self._warning = {"missing_in_unreal": [], "missing_in_maya": [],
                         "bone_name_remaps": [],
                         "has_warning": False}
        self._diagnostic = None
        # Routes every post-ready Unreal message on this thread; False for a
        # message the connection does not accept, which ends it.
        self._on_reply = on_reply
        # The Unreal error received last, with the time it arrived: the
        # reason shown when Unreal closes the connection right after it.
        self._reason = None
        self._reason_at = None

    def submit(self, packet):
        with self._lock:
            if (self._restart_phase is not None or self._stop_event.is_set()
                    or self._ordered_mode):
                return False
            if self._latest.put(packet):
                self._realtime_replaced += 1
            return True

    def _prune_sent_times(self, now):
        while self._realtime_sent_times and self._realtime_sent_times[0] <= now - 1.0:
            self._realtime_sent_times.popleft()

    def realtime_metrics(self):
        with self._lock:
            if self._state != "ready" or self._stop_event.is_set():
                return None
            self._prune_sent_times(time.monotonic())
            ue = self._ue_metrics or {}
            return {"ue_apply_ms": ue.get("apply_ms"),
                    "ue_editor_fps": ue.get("editor_fps"),
                    "ue_set_revision": ue.get("set_revision"),
                    "sent_frames": self._realtime_sent,
                    "sent_hz": len(self._realtime_sent_times),
                    "replaced_frames": self._realtime_replaced,
                    "stages": self._realtime_timings.snapshot()}

    def begin_ordered(self):
        with self._send_lock:
            self._begin_ordered_locked()

    def _begin_ordered_locked(self):
        with self._lock:
            self._ordered_mode = True
            self._ue_metrics = None
            latest = self._latest.take()
            self._drain_ordered_locked()
            if latest is not None:
                self._ordered.put((latest, True, False))

    def _queue_control_locked(self, pending, packet):
        if self._queued_controls >= config.MAX_CONTROL_QUEUE:
            raise StreamingSessionError(
                "RESOURCE_LIMIT", "The pending control message limit was reached.",
                "{0} messages are still waiting to send.".format(self._queued_controls))
        pending.put((packet, False, True))
        self._queued_controls += 1

    def _drain_ordered_locked(self, keep=False):
        while True:
            try:
                item = self._ordered.get_nowait()
            except queue.Empty:
                return
            if keep:
                self._carryover.put(item)
            elif item[2]:
                self._queued_controls -= 1
            self._ordered.task_done()

    def submit_ordered(self, message, *, pose_capability=None):
        if pose_capability is None:
            self._require_message_capability(message)
            packet = encode_message(message)
        else:
            self._require_capability(pose_capability)
            packet = message
        with self._lock:
            if (self._restart_phase is not None or self._stop_event.is_set()
                    or not self._ordered_mode):
                return False
            if pose_capability is None:
                self._queue_control_locked(self._ordered, packet)
                if self._peer_realtime_metrics and message["type"] == "cache_clear":
                    self._metrics_pending_clear = message["clear_id"]
                    self._ue_metrics = None
            else:
                self._ordered.put((packet, False, False))
            return True

    def submit_control(self, message, *, discard_latest=False):
        """Queue one control message in order, whichever delivery mode is on.

        Latest mode never drains the ordered queue, so a control statement
        made while live frames stream (结束预览 after 返回实时, a refused
        entry) travels through the carryover queue that precedes them.
        """
        self._require_message_capability(message)
        packet = encode_message(message)
        with self._send_lock:
            with self._lock:
                if self._restart_phase is not None or self._stop_event.is_set():
                    return
                pending = self._ordered if self._ordered_mode else self._carryover
                self._queue_control_locked(pending, packet)
                if self._peer_realtime_metrics:
                    if message["type"] == "leave_linkage":
                        self._metrics_pending_leave = message["mode_revision"]
                        self._ue_metrics = None
                    elif message["type"] == "remove_object":
                        self._metrics_pending_set = message["set_revision"]
                        self._ue_metrics = None
                if discard_latest:
                    self._latest.take()

    def discard_pending_realtime(self):
        """Remove unwritten realtime poses without reordering controls."""
        with self._send_lock:
            with self._lock:
                self._latest.take()
                for pending in (self._carryover, self._ordered):
                    kept = []
                    while True:
                        try:
                            item = pending.get_nowait()
                        except queue.Empty:
                            break
                        pending.task_done()
                        if not item[1]:
                            kept.append(item)
                    for item in kept:
                        pending.put(item)

    def supports(self, capability):
        with self._lock:
            return capability in (self._peer_capabilities or ())

    def _require_message_capability(self, message):
        capability = required_capability(message)
        if capability is not None:
            self._require_capability(capability)

    def _require_capability(self, capability):
        if self._hello_message is not None and not self.supports(capability):
            raise StreamingSessionError(
                CAPABILITY_NOT_NEGOTIATED, text("capability_unavailable"), capability)

    def capability_diagnostic(self):
        with self._lock:
            return dict(self._capability_diagnostic) if self._capability_diagnostic else None

    def ordered_pending(self):
        """Approximate count of queued packets not yet sent to Unreal."""
        return self._ordered.unfinished_tasks

    def end_ordered(self, discard_pending=True):
        with self._send_lock:
            with self._lock:
                self._ordered_mode = False
                self._drain_ordered_locked(keep=not discard_pending)

    def status(self):
        with self._lock:
            return (self._state, self._detail, dict(self._warning),
                    dict(self._diagnostic) if self._diagnostic else None)

    def note_reason(self, diagnostic):
        """Keep ``diagnostic`` as the reason if Unreal closes the connection next."""
        with self._lock:
            self._reason = dict(diagnostic)
            self._reason_at = time.monotonic()

    def _close_reason(self):
        """The noted error when Unreal closed right after it, else None."""
        with self._lock:
            reason, noted_at = self._reason, self._reason_at
        if reason is None or noted_at is None:
            return None
        if time.monotonic() - noted_at > ERROR_CLOSE_WINDOW_SECONDS:
            return None
        return reason

    def _set_status(self, state, detail, warning=None, diagnostic=None):
        with self._lock:
            self._state = state
            self._detail = detail
            self._warning = dict(warning or {
                "missing_in_unreal": [], "missing_in_maya": [],
                "bone_name_remaps": [], "has_warning": False})
            self._diagnostic = dict(diagnostic) if diagnostic else None

    def stop(self):
        with self._lock:
            self._stop_event.set()
            sock = self._socket
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass

    def stop_with_reason(self, diagnostic):
        with self._lock:
            self._stop_event.set()
            self._state = "disconnected"
            if self._restart is not None:
                diagnostic = self._restart.stop(diagnostic)
                self._retire_restart_locked()
            self._send_cancel_locked(diagnostic)
        self.stop()

    def stop_after_mode_refusal(self, message):
        """Let the sender deliver the refusal and read its echo before closing."""
        deadline = time.monotonic() + 1.0
        with self._lock:
            self._final_mode_refusal = message, deadline
        try:
            self.join(max(0.0, deadline - time.monotonic()))
        finally:
            self.stop()

    def restart_status(self):
        with self._lock:
            if self._restart_phase == "permitted" and self._socket is not None:
                return self._restart, "coordinating", None
            return self._restart, self._restart_phase, self._restart_token

    def restart_identities(self):
        with self._lock:
            targets = self._target_identities or self._expected_targets
            return self._hello_reply["source_instance_id"], dict(targets)

    def forget_target(self, object_id):
        with self._lock:
            self._target_identities.pop(object_id, None)
            self._latest.take()

    def _begin_coordination_locked(self):
        if self._restart_phase is None:
            self._restart = self._restart or RestartWindow(self)
            self._restart_phase = "coordinating"
            self._ue_metrics = None
            self._state = "restarting"
            self._latest.take()

    def request_restart(self, revision):
        """Fence the connection synchronously, before Maya captures or restores."""
        with self._lock:
            if self._state == "error":
                return self._restart
            if self._state == "disconnected" or self._stop_event.is_set():
                return None
            if self._restart_phase == "permitted":
                return self._restart
            if self._state != "ready" and self._restart is None:
                return None
            if not self._init_started:
                self._init_available = False
                if self._hello_reply:
                    self._state = "preparing_init"
                return self._restart
            self._begin_coordination_locked()
            self._restart_packets[:] = [make_restart_request_message(
                self._hello_reply["session_id"], revision)]
            return self._restart

    def prepare_restart(self, revision):
        with self._lock:
            if self._restart_phase != "coordinating" or self._restart.failure:
                return
            self._restart_packets.append(make_restart_prepared_message(
                self._hello_reply["session_id"], revision))

    def prepare_init(self, messages):
        with self._lock:
            if self._restart_phase is None and not self._init_started:
                self._init_messages = messages
                self._init_available = True

    def cancel_restart(self, diagnostic):
        with self._lock:
            if self._restart is not None:
                self._restart.stop(diagnostic)

    def _expire_restart(self, awaiting):
        with self._lock:
            operation = self._restart
            coordinating = self._restart_phase == "coordinating"
            prepared = self._prepared_revision is not None
        if operation is None:
            return float("inf")
        if coordinating and not awaiting.startswith("sending restart_"):
            awaiting = ("waiting for Unreal restoration and restart permission" if prepared
                        else "waiting for Maya capture and resource restoration")
        return operation.remaining(self, coordinating, awaiting)

    def _remaining(self, deadline, awaiting):
        operation_remaining = self._expire_restart(awaiting)
        if self._stop_event.is_set():
            raise _RestartInterrupted()
        timeout = deadline - time.monotonic()
        if timeout <= 0.0:
            with self._lock:
                operation = self._restart
            if operation is not None:
                operation.stop(make_diagnostic("RESTART_TIMEOUT", details=awaiting))
                raise _RestartInterrupted()
            raise socket.timeout("timed out " + awaiting)
        return min(NETWORK_POLL_SECONDS, timeout, operation_remaining)

    def _connect(self):
        self._expire_restart("connecting to Unreal")
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        with self._lock:
            self._socket = sock
        if self._stop_event.is_set():
            return None
        sock.setblocking(False)
        # Read the endpoint at call time so a peer or a test can point the
        # worker at another port without reloading the module.
        result = sock.connect_ex((config.HOST, config.PORT))
        pending = (errno.EINPROGRESS, errno.EWOULDBLOCK)
        if result not in (0,) + pending:
            raise OSError(result, "connection failed")
        deadline = time.monotonic() + 2.0
        while result:
            timeout = self._remaining(deadline, "connecting to Unreal")
            _, writable, errors = select.select([], [sock], [sock], timeout)
            if writable or errors:
                result = sock.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR)
                if result:
                    raise OSError(result, "connection failed")
        return sock

    def _send_packet(self, sock, packet, deadline, awaiting, stream=False, initial=None):
        packet = memoryview(packet)
        started = False
        while packet:
            timeout = self._remaining(deadline, awaiting)
            with self._lock:
                # Finish an in-flight message to preserve framing on the
                # coordination TCP. A fenced connection cannot start a pose,
                # cached upload, group, or another init message.
                if self._stop_event.is_set():
                    raise _RestartInterrupted()
                if not started and ((stream or initial) and self._restart_phase):
                    return False
                if not started and stream and self._final_mode_refusal is not None:
                    return False
                if initial is not None and not started and (
                        not self._init_available or initial is not self._init_messages):
                    return False
                try:
                    sent = sock.send(packet)
                except (BlockingIOError, socket.timeout):
                    sent = None
                if sent:
                    started = True
                    self._message_in_flight = sent < len(packet)
                    if initial is not None:
                        self._init_started = True
                        if self._restart_phase is None:
                            self._state = "connecting"
            if sent is None:
                select.select([], [sock], [], timeout)
            elif not sent:
                raise EOFError("connection closed " + awaiting)
            else:
                packet = packet[sent:]
        return True

    def _send_initial(self, sock):
        deadline = self._init_deadline
        with self._lock:
            messages = self._init_messages
            space = self._space
        for message in messages:
            self._require_message_capability(message)
            if space is not None:
                message = dict(message, space_revision=space.revision)
            if not self._send_packet(sock, encode_message(message), deadline,
                                     "sending init message", initial=messages):
                return False
        return True

    def _receive(self, sock, deadline, awaiting):
        reply = validate_reply(recv_message(_DeadlineReader(self, sock, deadline, awaiting)))
        kind = reply["type"]
        capabilities = self._peer_capabilities
        if capabilities is None:
            if kind == "extension":
                raise ValueError("extension arrived before the greeting was complete")
            return reply
        if kind == "error" and reply["code"] == CAPABILITY_NOT_NEGOTIATED:
            with self._lock:
                self._capability_diagnostic = reply
            return None
        capability = required_capability(reply)
        unknown_extension = kind == "extension" and capability not in DEFAULT_CAPABILITIES
        if capability is not None and not unknown_extension and capability not in capabilities:
            self._send_packet(sock, encode_message(capability_error(capability)), deadline,
                              "responding to an unnegotiated capability")
            return None
        if kind == "extension":
            return None
        if (reply["type"] == "mode_state" and reply["mode"] == LINKAGE_MODE
                and self._hello_reply is not None
                and reply["session_id"] == self._hello_reply["session_id"]):
            space = character_space(reply["space_mode"], reply["space_revision"], reply["anchor"])
            if space != self._space:
                raise ValueError("linkage mode_state character space does not match hello_ack")
        return reply

    def _read_handshake_reply(self, sock, expected):
        deadline = time.monotonic() + HANDSHAKE_PHASE_SECONDS
        awaiting = "waiting for " + expected
        while not self._stop_event.is_set():
            if expected == "ready" and self._restart is not None:
                # Poll before starting a framed read so a local fence can
                # switch to coordination even if Unreal never replies Ready.
                with self._lock:
                    if self._restart_phase is not None:
                        return None
                timeout = self._remaining(deadline, awaiting)
                if not select.select([sock], [], [], timeout)[0]:
                    continue
            reply = self._receive(sock, deadline, awaiting)
            if reply is None:
                continue
            kind = reply["type"]
            if kind == "restart_state":
                self._receive_restart_state(reply)
                if self._restart_phase is not None:
                    return None
                continue
            if kind == "mode_state" and expected == "ready":
                continue
            if kind == "error":
                self._fail(error_reply_diagnostic(reply))
                return None
            if kind != expected:
                raise ValueError("expected {0}, received {1}".format(expected, kind))
            return reply
        return None

    def _greet(self, sock):
        deadline = time.monotonic() + HANDSHAKE_PHASE_SECONDS
        self._send_packet(sock, encode_message(self._hello_message), deadline, "sending hello")
        reply = self._read_handshake_reply(sock, "hello_ack")
        if reply is None:
            return False
        capabilities = negotiated_capabilities(self._hello_message["capabilities"], reply["capabilities"])
        if self._expected_source is not None and reply["source_instance_id"] != self._expected_source:
            self._fail(make_diagnostic("SUBJECT_CHANGED", details="Unreal Source instance changed"))
            return False
        with self._lock:
            self._hello_reply = reply
            space = reply["space"]
            self._space = character_space(space["mode"], space["space_revision"], space["anchor"])
            self._peer_capabilities = capabilities
            self._peer_realtime_metrics = "realtime_metrics" in capabilities
            if self._restart is not None:
                self._init_available = False
                self._state = "preparing_init"
        return True

    def _wait_for_init(self, sock):
        deadline = self._init_deadline
        awaiting = "waiting for the latest Maya snapshot after hello_ack"
        while True:
            timeout = self._remaining(deadline, awaiting)
            with self._lock:
                if self._restart_phase or self._init_available:
                    return
            if select.select([sock], [], [], timeout)[0]:
                reply = self._receive(sock, deadline, awaiting)
                if reply is None:
                    continue
                if reply["type"] == "restart_state":
                    self._receive_restart_state(reply)
                elif reply["type"] == "error":
                    self._fail(error_reply_diagnostic(reply))
                    raise _RestartInterrupted()
                elif reply["type"] != "mode_state":
                    raise ValueError("expected no reply before init, received " + reply["type"])

    def _identity_mismatch(self, reply, init_message):
        """Describe the first field the Ready reply fails to echo."""
        greeting = self._hello_reply or {}
        space = greeting.get("space", init_message)
        for field, source in (("object_id", init_message), ("session_id", greeting),
                              ("set_revision", init_message), ("space_revision", space),
                              ("revision", init_message), ("workflow", init_message)):
            expected = source.get(field)
            actual = reply.get(field)
            if field in ("session_id", "set_revision", "space_revision", "revision"):
                actual = exact_int(actual)
            if expected is not None and actual != expected:
                return "{0}: expected {1!r}, ready reported {2!r}".format(
                    field, expected, reply.get(field))
        return None

    def _negotiate_set(self, sock):
        warnings, replies = [], []
        for init_message in self._init_messages:
            reply = self._read_handshake_reply(sock, "ready")
            if reply is None:
                return None
            identity_error = self._identity_mismatch(reply, init_message)
            if identity_error is not None:
                raise ValueError("The Ready reply does not echo the negotiated identity. "
                                 + identity_error)
            warnings.append(blendshape_warning_from_reply(
                filter_bone_driven_differences(init_message, reply)))
            replies.append(reply)
        objects = self._init_messages[0].get("set_objects", [CHARACTER_OBJECT_ID])
        targets = validate_ready_identities(replies, objects)
        if self._expected_targets is not None and targets != self._expected_targets:
            self._fail(make_diagnostic("SUBJECT_CHANGED", details="Unreal actual target set changed"))
            return None
        self._expire_restart("waiting for all objects to become Ready")
        with self._lock:
            if self._restart_phase is not None:
                return None
            if self._restart is not None and self._restart.failure is not None:
                raise _RestartInterrupted()
            self._target_identities = targets
            self._metrics_set_revision = self._init_messages[0].get("set_revision")
            self._restart = None
            self._init_started = True
            self._state = "ready"
            self._detail = "Connected"
            self._warning = merge_object_warnings(warnings)
        return self._warning

    @property
    def session_id(self):
        with self._lock:
            return self._hello_reply["session_id"]

    @property
    def space_revision(self):
        with self._lock:
            return self._space.revision if self._space is not None else None

    def hello_reply(self):
        with self._lock:
            return dict(self._hello_reply) if self._hello_reply else None

    def _receive_restart_state(self, reply):
        with self._lock:
            phase = reply["state"]
            current = (self._hello_reply or {}).get("session_id")
            issued_permit = (self._restart is not None and phase == "stopped"
                             and reply["session_id"] == self._permit_session_id)
            if reply["session_id"] != current and not issued_permit:
                return
            if phase == "ending":
                if self._state == "ready" or self._restart is not None:
                    self._begin_coordination_locked()
            elif phase == "permitted":
                if (self._restart_phase == "coordinating" and self._prepared_revision is not None
                        and self._restart.failure is None):
                    # Permission itself must arrive inside the coordination window.
                    if time.monotonic() >= self._restart.coordination_deadline:
                        self._restart.stop(make_diagnostic(
                            "RESTART_TIMEOUT", details="waiting for Unreal restart permission"))
                        raise _RestartInterrupted()
                    self._restart_phase = "permitted"
                    self._restart_token = reply["restart_token"]
            elif self._restart_phase != "permitted":
                # A stopped state may be the first observable event if Unreal
                # already knows a changed subject cannot be reused.
                self._begin_coordination_locked()
                self._restart.stop(make_diagnostic(reply["code"], details=reply["detail"]))
                self._peer_stopped = True
                raise _RestartInterrupted()

    def _receive_realtime_metrics(self, reply):
        """Only retain a snapshot of the ready, current set under Maya's time."""
        with self._lock:
            if (self._peer_realtime_metrics and self._state == "ready"
                    and not self._stop_event.is_set() and not self._ordered_mode
                    and self._metrics_peer_realtime
                    and self._metrics_pending_set is None
                    and self._metrics_pending_clear is None
                    and self._metrics_pending_leave is None
                    and reply["session_id"] == self._hello_reply["session_id"]
                    and reply["set_revision"] == self._metrics_set_revision):
                self._ue_metrics = reply

    def _note_metrics_authority_locked(self, reply):
        if not self._peer_realtime_metrics:
            return
        kind = reply["type"]
        session_id = self._hello_reply["session_id"]
        if kind == "cache_cleared" and self._metrics_pending_clear is not None:
            if reply["clear_id"] >= self._metrics_pending_clear:
                self._metrics_pending_clear = None
        elif kind == "mode_state" and reply["session_id"] == session_id:
            revision = reply["mode_revision"]
            if revision >= self._metrics_mode_revision:
                if (revision != self._metrics_mode_revision
                        or (reply["mode"] == REALTIME_MODE) != self._metrics_peer_realtime):
                    self._ue_metrics = None
                self._metrics_mode_revision = revision
                self._metrics_peer_realtime = reply["mode"] == REALTIME_MODE
                if (self._metrics_pending_leave is not None
                        and revision >= self._metrics_pending_leave):
                    self._metrics_pending_leave = None
        elif kind == "object_removed" and reply["session_id"] == session_id:
            revision = reply["set_revision"]
            if revision > self._metrics_set_revision:
                self._ue_metrics = None
                self._metrics_set_revision = revision
                if self._metrics_pending_set is not None and revision >= self._metrics_pending_set:
                    self._metrics_pending_set = None

    def _pop_stream_packet(self):
        with self._lock:
            for pending in (self._carryover, self._ordered if self._ordered_mode else None):
                if pending is not None:
                    try:
                        packet, realtime, control = pending.get_nowait()
                        if control:
                            self._queued_controls -= 1
                        return packet, pending, realtime
                    except queue.Empty:
                        pass
            return self._latest.take(), None, True

    def _run_connected(self, sock):
        while not self._stop_event.is_set():
            remaining = self._expire_restart("waiting for Maya to use the restart permit")
            with self._lock:
                final_refusal = self._final_mode_refusal
                phase = self._restart_phase
                message = self._restart_packets.pop(0) if self._restart_packets else None
            if final_refusal is not None:
                self._send_final_mode_refusal(sock, *final_refusal)
                return
            if phase == "permitted":
                # Release the old TCP now, and keep the window enforced while
                # Maya's main thread may be blocked before starting the new TCP.
                self._close_socket()
                while not self._stop_event.wait(NETWORK_POLL_SECONDS):
                    self._expire_restart("waiting for Maya to use the restart permit")
                return
            if phase == "coordinating":
                if message is not None:
                    self._send_packet(sock, encode_message(message), float("inf"),
                                      "sending " + message["type"])
                    with self._lock:
                        if message["type"] == "restart_prepared":
                            self._prepared_revision = message["source_revision"]
            else:
                packet, pending, realtime = self._pop_stream_packet()
                if packet is not None:
                    try:
                        started = time.perf_counter()
                        sent = self._send_packet(sock, packet, time.monotonic() + 0.25,
                                                 "sending streaming data", stream=True)
                        if sent and realtime:
                            elapsed = time.perf_counter() - started
                            with self._lock:
                                now = time.monotonic()
                                self._realtime_timings.add("send", elapsed)
                                self._realtime_sent += 1
                                self._realtime_sent_times.append(now)
                                self._prune_sent_times(now)
                    finally:
                        if pending is not None:
                            pending.task_done()
            if not select.select([sock], [], [], min(0.01, remaining))[0]:
                continue
            reply = self._receive(sock, time.monotonic() + 0.25, "receiving streaming data")
            if reply is None:
                continue
            if reply["type"] == "restart_state":
                self._receive_restart_state(reply)
                continue
            if reply["type"] == "realtime_metrics":
                self._receive_realtime_metrics(reply)
                continue
            with self._lock:
                restarting = self._restart_phase is not None
                if not restarting:
                    self._note_metrics_authority_locked(reply)
                self._reason = None
            if restarting:
                # Poses and mode replies already in flight belong to the old
                # stream. A failure from that same negotiation still stops it.
                if reply["type"] == "error" and reply.get("kind") != "scheduling":
                    self._fail(error_reply_diagnostic(reply))
                    return
                continue
            if self._on_reply is None or not self._on_reply(reply):
                raise ValueError("unexpected runtime reply: " + reply["type"])

    def _send_final_mode_refusal(self, sock, message, deadline):
        self._require_message_capability(message)
        self._send_packet(sock, encode_message(message), deadline,
                          "sending the final mode refusal")
        # Unreal processes mode statements on its game thread. Closing on TCP
        # write alone can discard the parsed refusal before it reaches that thread.
        while True:
            reply = self._receive(sock, deadline, "waiting for Unreal to confirm the mode refusal")
            if reply is None:
                continue
            if (reply["type"] == "mode_state" and reply["mode"] == REALTIME_MODE
                    and reply["session_id"] == message["session_id"]
                    and reply["mode_revision"] == message["mode_revision"]):
                return

    def _fail(self, diagnostic):
        with self._lock:
            if self._restart is not None:
                diagnostic = self._restart.stop(diagnostic)
                self._retire_restart_locked()
        self._set_status("error", diagnostic["summary"], diagnostic=diagnostic)

    def _retire_restart_locked(self):
        self._restart_phase = "stopped"
        self._restart_token = None
        self._restart_packets.clear()
        self._prepared_revision = None
        self._init_available = False

    def _close_socket(self):
        with self._lock:
            sock, self._socket = self._socket, None
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass

    def _report_restart_failure(self):
        with self._lock:
            operation = self._restart
        diagnostic = operation.failure if operation is not None else None
        if diagnostic is not None:
            self._fail(diagnostic)
            with self._lock:
                self._send_cancel_locked(diagnostic)

    def _send_cancel_locked(self, diagnostic):
        if (self._socket is None or not self._hello_reply or self._message_in_flight
                or self._peer_stopped or self._cancel_attempted):
            return
        self._cancel_attempted = True
        code = diagnostic["code"]
        cancel = make_restart_cancel_message(
            self._hello_reply["session_id"],
            code if code in RESTART_STOP_CODES else "INTERNAL_ERROR",
            diagnostic["details"])
        try:
            self._socket.send(encode_message(cancel))
        except OSError:
            pass

    def _reply_to_invalid_message(self, diagnostic):
        if self._socket is None or self._message_in_flight:
            return
        message = {"type": "error", "code": diagnostic["code"], "kind": "failure",
                   "message": diagnostic["message"], "details": diagnostic["details"]}
        if diagnostic["code"] == "PROTOCOL_VERSION_MISMATCH":
            message.update(protocol_version=config.PROTOCOL_VERSION, plugin_version=config.__version__)
        try:
            self._send_packet(self._socket, encode_message(message), time.monotonic() + 0.25,
                              "sending the protocol refusal")
        except (OSError, EOFError, ValueError, _RestartInterrupted):
            pass

    def run(self):
        connected = False
        try:
            if self._restart is not None:
                self._restart.handoff(self)
            sock = self._connect()
            if sock is None or self._stop_event.is_set():
                return
            if self._hello_message is not None and not self._greet(sock):
                return
            self._init_deadline = time.monotonic() + HANDSHAKE_PHASE_SECONDS
            while not self._restart_phase:
                if self._restart is not None:
                    self._wait_for_init(sock)
                if self._send_initial(sock):
                    break
            if not self._restart_phase:
                ready = self._negotiate_set(sock)
                if ready is None and not self._restart_phase:
                    return
                connected = ready is not None
            self._run_connected(sock)
        except _RestartInterrupted:
            pass
        except Exception as exc:
            if not self._stop_event.is_set():
                reason = self._close_reason()
                if isinstance(exc, ValueError):
                    diagnostic = invalid_reply_diagnostic(exc)
                    self._reply_to_invalid_message(diagnostic)
                elif isinstance(exc, StreamingSessionError):
                    diagnostic = make_diagnostic(exc.code, exc.message, details=exc.details)
                elif connected and reason is not None:
                    diagnostic = reason
                else:
                    code = ("STREAM_INTERRUPTED" if connected or self._restart_phase
                            else "UNREAL_NOT_REACHABLE")
                    diagnostic = make_diagnostic(code, str(exc), details=str(exc))
                self._fail(diagnostic)
        finally:
            try:
                if not self._stop_event.is_set():
                    self._report_restart_failure()
            finally:
                self._close_socket()
            if self._stop_event.is_set():
                self._set_status("disconnected", "Disconnected")


class StreamingSessionError(RuntimeError):
    def __init__(self, code, message="", details="", recapture_scene=False):
        self._code = code
        self._message = message or code
        self._details = details or self._message
        self._recapture_scene = bool(recapture_scene)
        super(StreamingSessionError, self).__init__(self._message)

    @property
    def code(self):
        return self._code

    @property
    def message(self):
        return self._message

    @property
    def details(self):
        return self._details

    @property
    def recapture_scene(self):
        return self._recapture_scene


def copy_session_payload(value):
    if isinstance(value, dict):
        return {key: copy_session_payload(item) for key, item in value.items()}
    if isinstance(value, (list, tuple)):
        return tuple(copy_session_payload(item) for item in value)
    return value


class StreamingSessionEvent(object):
    def __init__(self, kind, warning=None, diagnostic=None, recapture_scene=False,
                 automatic=False):
        self._kind = kind
        self._warning = copy_session_payload(warning) if warning else None
        self._diagnostic = copy_session_payload(diagnostic) if diagnostic else None
        self._recapture_scene = bool(recapture_scene)
        self.automatic = automatic

    @property
    def kind(self):
        return self._kind

    @property
    def warning(self):
        return copy_session_payload(self._warning) if self._warning else None

    @property
    def diagnostic(self):
        return copy_session_payload(self._diagnostic) if self._diagnostic else None

    @property
    def recapture_scene(self):
        return self._recapture_scene


class StreamingSession(object):
    """Owns one Maya-to-Unreal streaming connection lifecycle."""

    def __init__(self, scene, fps, on_event, playback_cap=DEFAULT_PLAYBACK_CAP,
                 playback_state=None, workflow=WORKFLOW_ANIMATION,
                 blendshapes_enabled=True, object_id=CHARACTER_OBJECT_ID,
                 set_revision=1, scene_units=None,
                 maya_version=None, secondary_scene=None, on_statement=None,
                 maya_subject_id=None, automatic_restart=None):
        if workflow not in WORKFLOWS:
            raise StreamingSessionError(
                "INVALID_MESSAGE",
                "workflow must be 'animation' or 'model'.",
                "requested workflow: {0}".format(workflow))
        if secondary_scene is not None and workflow != WORKFLOW_ANIMATION:
            raise StreamingSessionError(
                "OBJECT_SET_UNSUPPORTED",
                text("model_single_character"),
                "a second object streams only in the Animation workflow")
        self._scene = scene
        # The independent object beside the primary character; None for the
        # one-character set. Removal inside the connection clears it.
        self._secondary_scene = secondary_scene
        self._secondary_revision = None
        # The new set revision a requested removal waits for; frames pause
        # until Unreal confirms it.
        self._removal_pending = None
        self._scene_fps = fps
        self._timeline = MayaTimeline()
        self._playback_cap = normalize_playback_cap(playback_cap)
        self._playback_state = playback_state or maya_is_playing
        self._is_playing = self._read_playback_state()
        self._on_event = on_event
        # Unreal's connection-level statements, on the sender thread: mode
        # statements, object removals and errors that belong to no cache
        # operation. Returns False for an error that is routine work, not a
        # reason the connection could end for.
        self._on_statement = on_statement
        self._workflow = workflow
        self._blendshapes_enabled = bool(blendshapes_enabled)
        self._object_id = str(object_id)
        self._set_revision = int(set_revision)
        self._scene_units = tuple(scene_units or ("cm", 1.0))
        self._maya_version = maya_version
        self._maya_subject_id = maya_subject_id or uuid4().hex
        self._automatic_restart = automatic_restart
        self._reported_restart_state = None
        self._worker = None
        self._worker_started = False
        self._callback_ids = []
        self._timer_id = None
        self._timer_generation = 0
        self._revision = None
        self._last_sample_time = None
        self._last_frames = (None, None)
        self._linkage_end_revision = None
        self._sample_timings = StageTimings()
        self._samples = 0
        self._unchanged_samples = 0
        self._phase = "starting"
        self._outcome = None
        self._terminal_event = None
        self._final_mode_refusal = None
        self._cleanup_pending = False
        self._cleaned = False
        self._cleanup_error = None
        # Who drives time on this connection; Cached Playback and linkage
        # take leases from it, which pause live sampling while they hold one.
        self._time_control = TimeControl(
            pause=self._pause_sampling, resume=self._resume_sampling,
            on_change=self._on_time_control_changed, check_entry=self._check_time_control_entry)

    @property
    def object_id(self):
        return self._object_id

    @property
    def set_objects(self):
        """The ordered object ids of the current set, primary first."""
        if self._secondary_scene is not None:
            return (self._object_id, SECONDARY_OBJECT_ID)
        return (self._object_id,)

    @property
    def secondary_scene(self):
        return self._secondary_scene

    @property
    def time_control(self):
        return self._time_control

    @property
    def _sampling_paused(self):
        return self._time_control.state != REALTIME_MODE

    @property
    def removal_pending(self):
        return self._removal_pending is not None

    def object_scenes(self):
        """Map of object id to its scene for the current set."""
        scenes = {self._object_id: self._scene}
        if self._secondary_scene is not None:
            scenes[SECONDARY_OBJECT_ID] = self._secondary_scene
        return scenes

    @property
    def set_revision(self):
        return self._set_revision

    @property
    def space_revision(self):
        return self._worker.space_revision if self._worker is not None else None

    @property
    def pose_identity(self):
        return self._worker.session_id, self._set_revision, self.space_revision

    @property
    def hello_reply(self):
        if self._worker is None:
            return None
        return self._worker.hello_reply()

    @property
    def maya_subject_id(self):
        return self._maya_subject_id

    @property
    def automatic(self):
        return self._automatic_restart is not None

    def restart_status(self):
        if self._worker is None:
            return None, None, None
        return self._worker.restart_status()

    @property
    def restarting(self):
        return self.restart_status()[0] is not None

    def request_restart(self, revision):
        if self._worker is None or self._outcome is not None:
            return None
        return self._worker.request_restart(revision)

    def prepare_restart(self, revision):
        self._worker.prepare_restart(revision)

    def prepare_restart_init(self, snapshots, workflow, blendshapes_enabled):
        if len(snapshots) > 1 and workflow != WORKFLOW_ANIMATION:
            raise StreamingSessionError(
                "OBJECT_SET_UNSUPPORTED", text("model_single_character"))
        self._workflow = workflow
        self._blendshapes_enabled = blendshapes_enabled
        self._revision = snapshots[0].revision
        if len(snapshots) > 1:
            self._secondary_revision = snapshots[1].revision
        self._worker.prepare_init([self._object_init(snapshot, object_id)
                                  for snapshot, object_id in zip(snapshots, self.set_objects)])

    def cancel_restart(self, diagnostic):
        if self._worker is not None:
            self._worker.cancel_restart(diagnostic)

    def restart_identities(self):
        return self._worker.restart_identities()

    def release_restart_leases(self):
        self._time_control.terminate()
        if self._worker is not None:
            self._worker.end_ordered(discard_pending=True)

    def fence_for_disconnect(self, diagnostic):
        if self._final_mode_refusal is not None:
            # The session is already fenced. Its terminal cleanup owns the
            # socket until the refusal is confirmed or the delivery window ends.
            return
        if self._worker is not None:
            self._worker.stop_with_reason(diagnostic)
        self.release_restart_leases()

    @property
    def revision(self):
        return self._revision

    @property
    def workflow(self):
        return self._workflow

    @property
    def blendshapes_enabled(self):
        return self._blendshapes_enabled

    @property
    def stopped(self):
        """True once Maya itself ended the session (disconnect, scene change)."""
        return self._outcome == "stopped"

    @property
    def is_ready(self):
        if self._outcome is not None or self._worker is None:
            return False
        try:
            return self._worker.status()[0] == "ready"
        except (AttributeError, IndexError, TypeError):
            return self._phase == "ready"

    def realtime_metrics(self):
        """Realtime timings and delivery counts for the current ready session."""
        if not self.is_ready:
            return None
        delivery = self._worker.realtime_metrics()
        if delivery is None:
            return None
        if (delivery.pop("ue_set_revision", None) != self._set_revision
                or self._sampling_paused or self._removal_pending is not None):
            delivery.update(ue_apply_ms=None, ue_editor_fps=None)
        stages = self._sample_timings.snapshot()
        stages.update(delivery["stages"])
        return dict(delivery, stages=stages, samples=self._samples,
                    unchanged_samples=self._unchanged_samples)

    @classmethod
    def start(cls, scene, fps, on_event=None, playback_cap=DEFAULT_PLAYBACK_CAP,
              playback_state=None, workflow=WORKFLOW_ANIMATION,
              blendshapes_enabled=True, object_id=CHARACTER_OBJECT_ID,
              set_revision=1, scene_units=None,
              maya_version=None, secondary_scene=None, on_statement=None,
              maya_subject_id=None, automatic_restart=None):
        try:
            fps = validate_frame_rate(fps)
            snapshot = scene.snapshot()
        except CharacterSceneError as error:
            raise StreamingSessionError(
                error.code, error.message, error.details, recapture_scene=True)
        except (RuntimeError, ValueError) as exc:
            raise StreamingSessionError(
                "INVALID_FRAME_RATE", str(exc), details=str(exc))
        secondary_snapshot = None
        if secondary_scene is not None:
            try:
                secondary_snapshot = secondary_scene.snapshot()
            except CharacterSceneError as error:
                raise StreamingSessionError(
                    error.code, text("secondary_reason_prefix") + error.message, error.details)
        session = cls(scene, fps, on_event, playback_cap, playback_state,
                      workflow, blendshapes_enabled, object_id, set_revision,
                      scene_units, maya_version, secondary_scene,
                      on_statement, maya_subject_id, automatic_restart)
        try:
            session._start(snapshot, secondary_snapshot)
        except Exception as exc:
            session._cleanup()
            if isinstance(exc, StreamingSessionError):
                raise
            raise StreamingSessionError(
                "INTERNAL_ERROR", str(exc), details=str(exc))
        return session

    def _object_init(self, snapshot, object_id):
        if len(snapshot.bind_world_inputs) != len(snapshot.bones):
            raise StreamingSessionError(
                "BIND_POSE_INVALID",
                "The captured bind pose does not match the captured skeleton.")
        bones = []
        for (name, parent), (world, capture_parent) in zip(
                snapshot.bones, snapshot.bind_world_inputs):
            for matrix in (world,) if capture_parent is None else (world, capture_parent):
                if (len(matrix) != 16 or any(finite_float(value) is None for value in matrix)
                        or (matrix[3], matrix[7], matrix[11], matrix[15]) != (0, 0, 0, 1)):
                    raise StreamingSessionError(
                        "BIND_POSE_INVALID", "The captured bind matrix is not finite affine.", name)
            binding = ({"world": world} if capture_parent is None else
                       {"capture_world": world, "capture_parent_world": capture_parent})
            bones.append([name, parent, binding])
        return make_init_message(
            bones, list(snapshot.curve_names), snapshot.revision,
            workflow=self._workflow,
            blendshapes_enabled=self._blendshapes_enabled,
            object_id=object_id,
            set_revision=self._set_revision,
            space_revision=None,
            set_objects=list(self.set_objects))

    def _start(self, snapshot, secondary_snapshot=None):
        init_messages = [self._object_init(snapshot, self._object_id)]
        if secondary_snapshot is not None:
            init_messages.append(
                self._object_init(secondary_snapshot, SECONDARY_OBJECT_ID))
            self._secondary_revision = secondary_snapshot.revision
        restart, token, expected_source, expected_targets, permit_session_id = (
            self._automatic_restart or (None, None, None, None, None))
        hello_message = make_hello_message(
            self._maya_version or "unknown",
            self._scene_units[0], self._scene_units[1], self._scene_fps,
            maya_subject_id=self._maya_subject_id, restart_token=token)
        self._maya_subject_id = hello_message["maya_subject_id"]
        restart_options = ({"restart": restart, "expected_source": expected_source,
                            "expected_targets": expected_targets,
                            "permit_session_id": permit_session_id} if restart else {})
        self._worker = SenderWorker(
            init_messages, hello_message, on_reply=self._route_reply, **restart_options)
        self._revision = snapshot.revision
        self._worker.start()
        self._worker_started = True
        for message in (
                om.MSceneMessage.kBeforeNew,
                om.MSceneMessage.kBeforeOpen,
                om.MSceneMessage.kMayaExiting):
            self._callback_ids.append(
                om.MSceneMessage.addCallback(message, self._on_scene_change))
        self._callback_ids.append(
            om.MEventMessage.addEventCallback(
                "timeChanged", self._on_time_changed))
        condition_message = getattr(om, "MConditionMessage", None)
        if condition_message is not None:
            self._callback_ids.append(
                condition_message.addConditionCallback(
                    "playingBack", self._on_playback_condition_changed))
        self._timer_id = self._add_timer(self._effective_rate())
        self._phase = "connecting"

    def _add_timer(self, fps):
        self._timer_generation += 1
        generation = self._timer_generation

        def on_timer(*args):
            self._on_timer(generation, *args)

        return om.MTimerMessage.addTimerCallback(1.0 / fps, on_timer)

    def _replace_timer(self, fps):
        old_timer = self._timer_id
        try:
            new_timer = self._add_timer(fps)
        except (RuntimeError, ValueError) as exc:
            self._timer_generation += 1
            self._request_failure(
                make_diagnostic("INTERNAL_ERROR", str(exc), details=str(exc)),
                recapture_scene=False)
            return False
        if old_timer is not None:
            try:
                om.MMessage.removeCallback(old_timer)
            except RuntimeError as exc:
                self._remove_callback(new_timer)
                self._timer_generation += 1
                self._request_failure(
                    make_diagnostic("INTERNAL_ERROR", str(exc), details=str(exc)),
                    recapture_scene=False)
                return False
        self._timer_id = new_timer
        self._last_sample_time = None
        return True

    def _check_time_control_entry(self, state):
        capability = "cache" if state == CACHED_MODE else "linkage"
        if self._worker is not None and not self._worker.supports(capability):
            raise TimeControlRefused(
                CAPABILITY_NOT_NEGOTIATED, text("capability_unavailable"), capability)

    def _pause_sampling(self):
        """Time-control hook: stop live sampling and deliver in order.

        The timer stays: while paused it only watches the connection, so a
        connection Unreal ends still reaches the terminal event with its reason.
        """
        if self._worker is not None:
            self._worker.begin_ordered()
        self._last_sample_time = None

    def _resume_sampling(self):
        """Time-control hook: queued ordered messages, then live samples."""
        if self._worker is not None:
            # Lossless: what the lease holder queued precedes the live frames.
            self._worker.end_ordered(discard_pending=False)
        if self._outcome is not None or self._worker is None:
            return
        # A rate or cap changed while paused reaches the timer only now.
        if not self._replace_timer(self._effective_rate()):
            return
        self._sample_and_submit(force=True)

    def _route_reply(self, reply):
        return route_reply(reply, self._time_control, self._deliver_statement,
                           self._note_reason)

    def _note_reason(self, diagnostic):
        worker = self._worker
        if worker is not None:
            # The socket can close before Maya delivers the deferred error
            # observer. Keep its origin with the reason for that terminal event.
            worker.note_reason(dict(diagnostic, runtime_mode=self._time_control.state))

    def _deliver_statement(self, reply):
        handler = self._on_statement
        if handler is None:
            return None
        try:
            return handler(reply)
        except Exception as exc:  # never end the sender thread
            if cmds is not None:
                try:
                    cmds.warning(
                        "MtoU_LiveLink statement handler failed: {0}".format(exc))
                except Exception:
                    pass
            return None

    def _on_time_control_changed(self):
        """Tell the panel, on Maya's main thread, that the time control changed."""
        def notify():
            self._emit(StreamingSessionEvent("time_control"))

        if cmds is None:
            notify()
            return
        mayaapi.run_deferred(notify, cmds.evalDeferred)

    def cached_delivery_drained(self):
        """True once every ordered cached message has reached the socket.

        Meaningful while Cached Playback holds its time-control lease.
        An empty backlog proves wire delivery, never Unreal-side parsing;
        only an identity-matched cache_ready outcome confirms acceptance.
        Terminal or unstarted sessions are vacuously drained so a drain
        gate can never wedge.
        """
        worker = self._worker
        if worker is None:
            return True
        return worker.ordered_pending() == 0

    def submit_cached(self, message):
        if not self.is_ready:
            raise StreamingSessionError(
                "CACHED_PLAYBACK_NOT_READY",
                "The streaming session is not ready for cached messages.")
        submitted = (self._worker.submit_ordered(message, pose_capability="cache")
                     if isinstance(message, bytes) else self._worker.submit_ordered(message))
        if not submitted:
            raise StreamingSessionError("STREAM_INTERRUPTED", "The ordered cache connection ended.")

    def submit_linkage_pose(self, packet):
        if (not self.is_ready
                or not self._worker.submit_ordered(packet, pose_capability="linkage")):
            raise StreamingSessionError("STREAM_INTERRUPTED", text("linkage_requires_connection"))

    def supports_linkage_end_ack(self):
        return self._worker is not None and self._worker.supports("linkage_end_ack")

    def fence_linkage_end(self, revision):
        self._linkage_end_revision = revision
        self._worker.discard_pending_realtime()

    def capture_linkage_end_baseline(self):
        if self._time_control.cache_holds_connection():
            return
        if not self._sample_and_submit(force=True, capture_only=True) and self.is_ready:
            self._request_failure(
                make_diagnostic("SAMPLING_FAILED", "The restored Maya pose could not be read."),
                recapture_scene=False)

    def note_linkage_end_state(self, revision, mode, leave_target):
        """Resolve the current connection's wait from an Unreal mode statement."""
        pending = self._linkage_end_revision
        if pending is None or revision < pending:
            return
        if revision == pending and mode == REALTIME_MODE:
            self.complete_linkage_end(revision, leave_target)
        elif revision > pending:
            self._linkage_end_revision = None

    def complete_linkage_end(self, revision, leave_target="end"):
        if revision != self._linkage_end_revision:
            return
        if leave_target == "end" and self.is_ready:
            self._worker.submit_control(make_linkage_end_ack(self._worker.session_id, revision),
                                        discard_latest=True)
        self._linkage_end_revision = None
        # A same-revision return to realtime can be Unreal's own transition.
        # The restored baseline still applies; only a missing target gets the
        # legacy forced refresh.
        if not self._sampling_paused and leave_target != "realtime":
            self._sample_and_submit(force=leave_target is None, immediate=True)

    def submit_linkage(self, message):
        """Queue one ordered linkage message; False when the worker is gone."""
        if not self.is_ready or self._worker is None:
            raise StreamingSessionError(
                "STREAM_INTERRUPTED",
                text("linkage_requires_connection"))
        self._worker.submit_control(message)
        return True

    def fail_after_mode_refusal(self, diagnostic, message):
        """Fence this session and retain the recovery diagnostic through closing."""
        self._request_failure(diagnostic, recapture_scene=False, final_mode_refusal=message)

    def fail_cache_clear(self, diagnostic):
        """End an unconfirmed cache exit without resuming real-time poses."""
        self._request_failure(diagnostic, recapture_scene=False)

    def ordered_pending(self):
        if self._worker is None:
            return 0
        return self._worker.ordered_pending()

    def request_secondary_removal(self, session_id, detail=""):
        """Ask Unreal to remove the second object; returns the new set revision.

        Frames of the old set stop here: realtime sampling pauses until Unreal
        confirms the new set with ``object_removed``.
        """
        if not self.is_ready or self._worker is None:
            raise StreamingSessionError(
                "STREAM_INTERRUPTED", text("secondary_remove_requires_connection"))
        if self._secondary_scene is None:
            raise StreamingSessionError(
                "INVALID_MESSAGE", text("secondary_not_in_session"))
        if self._removal_pending is not None:
            return self._removal_pending
        revision = self._set_revision + 1
        self._worker.submit_control(make_remove_object_message(
            session_id, SECONDARY_OBJECT_ID, revision, detail), discard_latest=True)
        self._removal_pending = revision
        return revision

    def adopt_removal(self, message):
        """Adopt Unreal's ``object_removed``: the set holds the primary only.

        Accepts Maya's own removal and one the Unreal user started. Returns the
        removed scene, which the caller owns, or None for a confirmation of a
        set this session already has.
        """
        revision = exact_int(message.get("set_revision"))
        if message.get("object_id") != SECONDARY_OBJECT_ID or revision is None:
            raise StreamingSessionError(
                "INVALID_MESSAGE", "object_removed names no removable object.",
                "object_removed {0!r} at set revision {1!r}".format(
                    message.get("object_id"), message.get("set_revision")))
        if revision <= self._set_revision:
            return None
        removed, self._secondary_scene = self._secondary_scene, None
        self._secondary_revision = None
        self._set_revision = revision
        self._removal_pending = None
        self._worker.forget_target(SECONDARY_OBJECT_ID)
        if not self._sampling_paused:
            self._sample_and_submit(force=True)
        return removed

    def change_rate(self, fps):
        if self._outcome is not None:
            return
        try:
            fps = validate_frame_rate(fps)
        except (RuntimeError, ValueError) as exc:
            self._request_failure(
                make_diagnostic("INVALID_FRAME_RATE", str(exc), details=str(exc)),
                recapture_scene=False)
            return
        self._scene_fps = fps
        if not self._sampling_paused:
            self._replace_timer(self._effective_rate())

    def change_cap(self, playback_cap):
        if self._outcome is not None:
            return
        self._playback_cap = normalize_playback_cap(playback_cap)
        if self._sampling_paused:
            return
        if not self._replace_timer(self._effective_rate()):
            return
        self._sample_and_submit(immediate=True)

    def stop(self):
        if self._outcome is None:
            self._outcome = "stopped"
            self._terminal_event = StreamingSessionEvent("stopped")
            self._phase = "terminal"
        elif self._cleaned:
            return
        self._finish_terminal()

    def _on_scene_change(self, *unused):
        self.stop()

    def _on_timer(self, generation, *unused):
        if generation != self._timer_generation:
            return
        if self._sampling_paused:
            # A lease holder drives time; the timer only watches the connection.
            self.poll_connection()
            return
        self._update_playback_state()
        self._sample_and_submit()

    def _on_time_changed(self, *unused):
        del unused
        if self._sampling_paused:
            return
        self._update_playback_state()
        self._sample_and_submit()

    def _on_playback_condition_changed(self, *args):
        if self._sampling_paused:
            return
        playing = None
        for value in args:
            if isinstance(value, bool):
                playing = value
                break
        self._update_playback_state(playing)

    def _read_playback_state(self):
        try:
            return bool(self._playback_state())
        except (AttributeError, RuntimeError, TypeError):
            return False

    def _effective_rate(self):
        if not self._is_playing:
            return self._scene_fps
        return min(self._scene_fps, self._playback_cap)

    def _update_playback_state(self, playing=None):
        if self._outcome is not None:
            return False
        next_state = self._read_playback_state() if playing is None else bool(playing)
        if next_state == self._is_playing:
            return False
        was_playing = self._is_playing
        self._is_playing = next_state
        self._last_sample_time = None
        if not self._replace_timer(self._effective_rate()):
            return True
        if was_playing and not next_state:
            self._sample_and_submit(immediate=True)
        return True

    def poll_connection(self):
        """Notice a worker that failed or disconnected; True while it is usable.

        The session's timer calls this while sampling is paused. Cached
        Playback calls it when it finds the connection unusable, and a linkage
        driver without Maya's idle loop (mayapy) calls it explicitly, so the
        terminal event carries the worker's own reason.
        """
        if self._outcome is not None or self._worker is None:
            return False
        state, detail, unused_warning, diagnostic = self._worker.status()
        if self._fail_on_worker_state(state, detail, diagnostic):
            return False
        self._notice_restart(state)
        return True

    def _notice_restart(self, state):
        if state not in ("restarting", "preparing_init"):
            return
        operation, phase, unused_token = self.restart_status()
        signature = (state, operation, phase)
        if self._reported_restart_state != signature:
            self._reported_restart_state = signature
            self._emit(StreamingSessionEvent("restart"))

    def _fail_on_worker_state(self, state, detail, diagnostic):
        """Request the terminal failure for a failed worker; True when it did."""
        if state == "error":
            operation, unused_phase, unused_token = self.restart_status()
            self._request_failure(
                diagnostic or make_diagnostic("INTERNAL_ERROR", "Streaming failed."),
                recapture_scene=False, automatic=self.automatic or operation is not None)
            return True
        if state == "disconnected":
            self._request_failure(
                make_diagnostic(
                    "STREAM_INTERRUPTED", detail or "Live Link connection ended.",
                    details=detail or "The streaming worker disconnected unexpectedly."),
                recapture_scene=False)
            return True
        return False

    def _sample_and_submit(self, force=False, *, immediate=False, capture_only=False):
        """Sample immediately when requested. Force also bypasses pose reuse."""
        if self._outcome is not None or self._worker is None:
            return
        state, detail, warning, diagnostic = self._worker.status()
        if self._fail_on_worker_state(state, detail, diagnostic):
            return
        if state != "ready":
            self._notice_restart(state)
            return
        if self._phase == "connecting":
            self._phase = "ready"
            automatic = self.automatic
            self._automatic_restart = None
            self._emit(StreamingSessionEvent("ready", warning=warning, automatic=automatic))
            if not self.is_ready:
                return
        if self._linkage_end_revision is not None and not capture_only:
            return
        if self._removal_pending is not None:
            # The old set is closed; the new one starts with Unreal's answer.
            return
        now = time.time()
        sample_interval = 1.0 / self._effective_rate()
        if (not (force or immediate) and self._last_sample_time is not None
                and now >= self._last_sample_time
                and now - self._last_sample_time < sample_interval):
            return
        self._last_sample_time = now
        started = time.perf_counter()
        stages = {}

        def record(stage, elapsed):
            stages[stage] = stages.get(stage, 0.0) + elapsed

        self._samples += 1
        try:
            return self._sample_frame_set(force, record, capture_only=capture_only)
        finally:
            for stage, elapsed in stages.items():
                self._sample_timings.add(stage, elapsed)
            self._sample_timings.add("sample_total", time.perf_counter() - started)

    def _sample_frame_set(self, republish, record, *, capture_only=False):
        set_revision = self._set_revision
        previous, previous_secondary = (None, None) if republish else self._last_frames
        try:
            frame = self._scene.sample_world(previous=previous, timings=record)
        except FloatingPointError as error:
            self._report_invalid_pose(CHARACTER_OBJECT_ID, error)
            return
        except CharacterSceneError as error:
            if not self.is_ready:
                return
            self._request_failure(
                make_diagnostic(
                    error.code if error.code in DIAGNOSTICS else "SAMPLING_FAILED",
                    error.message, details=error.details),
                recapture_scene=True)
            return
        # Sampling can synchronously discover a revision and fence this set.
        if (not self.is_ready or self._removal_pending is not None
                or self._set_revision != set_revision):
            return
        if frame.revision != self._revision:
            self._request_failure(
                make_diagnostic(
                    "SAMPLING_FAILED",
                    "The character description changed during this session.",
                    details="character scene revision changed from {0} to {1}".format(
                        self._revision, frame.revision)),
                recapture_scene=True)
            return
        secondary = None
        if self._secondary_scene is not None:
            # Both objects come from the same evaluation: the set is one
            # message, so Unreal never shows them at two Maya times.
            try:
                secondary = self._secondary_scene.sample_world(
                    previous=previous_secondary, timings=record)
            except FloatingPointError as error:
                self._report_invalid_pose(SECONDARY_OBJECT_ID, error)
                return
            except CharacterSceneError as error:
                if not self.is_ready:
                    return
                self._request_failure(
                    make_diagnostic(
                        error.code if error.code in DIAGNOSTICS else "SAMPLING_FAILED",
                        text("secondary_reason_prefix") + error.message, details=error.details),
                    recapture_scene=False)
                return
            if (not self.is_ready or self._removal_pending is not None
                    or self._set_revision != set_revision):
                return
            if secondary.revision != self._secondary_revision:
                self._request_failure(
                    make_diagnostic(
                        "SAMPLING_FAILED",
                        text("secondary_description_changed"),
                        details="secondary scene revision changed from {0} to {1}".format(
                            self._secondary_revision, secondary.revision)),
                    recapture_scene=False)
                return
        if capture_only:
            self._last_frames = frame, secondary
            return True
        if frame is previous and secondary is previous_secondary:
            self._unchanged_samples += 1
            return
        started = time.perf_counter()
        try:
            maya_frame, scene_fps = self._timeline.sample_time()
            record("time", time.perf_counter() - started)
            started = time.perf_counter()
            rows = [PoseObject.from_sample(0, frame)]
            if secondary is not None:
                rows.append(PoseObject.from_sample(1, secondary))
            packet = encode_pose_packet(
                REALTIME, self._worker.session_id, set_revision, self.space_revision,
                maya_frame, scene_fps, rows)
            record("encoding", time.perf_counter() - started)
        except (RuntimeError, ValueError) as error:
            self._request_failure(
                make_diagnostic("SAMPLING_FAILED", str(error), details=str(error)),
                recapture_scene=False)
            return
        started = time.perf_counter()
        if self._worker.submit(packet):
            self._last_frames = frame, secondary
        record("enqueue", time.perf_counter() - started)

    def _report_invalid_pose(self, object_id, error):
        if self.is_ready:
            self._emit(StreamingSessionEvent("pose_rejected", diagnostic=make_diagnostic(
                "SAMPLING_FAILED", str(error), details="{0}: {1}".format(object_id, error))))

    def _request_failure(self, diagnostic, recapture_scene, automatic=False,
                         final_mode_refusal=None):
        if self._outcome is not None:
            return
        self._outcome = "failed"
        self._phase = "terminal"
        self._final_mode_refusal = final_mode_refusal
        self._terminal_event = StreamingSessionEvent(
            "failed", diagnostic=diagnostic, recapture_scene=recapture_scene,
            automatic=automatic)
        if not self._cleanup_pending:
            self._cleanup_pending = True
            mayaapi.run_deferred(self._finish_terminal, cmds.evalDeferred)

    def _finish_terminal(self):
        if self._cleaned:
            return
        self._cleanup_pending = False
        self._cleanup()
        self._cleaned = True
        event, self._terminal_event = self._terminal_event, None
        if event is not None:
            self._emit(event)

    def _cleanup(self):
        if self._cleaned:
            return
        self._timer_generation += 1
        self._time_control.terminate()
        if self._worker is not None:
            self._worker.end_ordered(discard_pending=True)
        callback_ids, self._callback_ids = self._callback_ids, []
        timer_id, self._timer_id = self._timer_id, None
        for callback_id in callback_ids:
            self._remove_callback(callback_id)
        if timer_id is not None:
            self._remove_callback(timer_id)
        worker, self._worker = self._worker, None
        self._last_frames = (None, None)
        if worker is not None:
            try:
                if self._worker_started and self._final_mode_refusal is not None:
                    worker.stop_after_mode_refusal(self._final_mode_refusal)
                else:
                    worker.stop()
            except Exception as exc:
                self._record_cleanup_error(exc)
            if self._worker_started:
                try:
                    worker.join(1.0)
                except Exception as exc:
                    self._record_cleanup_error(exc)
        self._worker_started = False

    def _remove_callback(self, callback_id):
        try:
            om.MMessage.removeCallback(callback_id)
        except RuntimeError as exc:
            self._record_cleanup_error(exc)

    def _record_cleanup_error(self, error):
        if self._cleanup_error is None:
            self._cleanup_error = error

    def _emit(self, event):
        if self._on_event is None:
            return
        try:
            self._on_event(event)
        except Exception as exc:
            if cmds is not None:
                try:
                    cmds.warning(
                        "MtoU_LiveLink session event callback failed: {0}".format(exc))
                except Exception:
                    pass


def bind_conflict_status(snapshot):
    if not snapshot.bind_conflict_count:
        return ""
    return text("resolved_bind_conflicts").format(
        snapshot.bind_conflict_count)
