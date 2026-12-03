# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Protocol framing, message builders and reply validation."""

import json
import math
import struct
from typing import NamedTuple

from .config import (
    CHARACTER_OBJECT_ID,
    CONTROL_MAYA,
    CONTROL_UNREAL,
    ERROR_KINDS,
    LINKAGE_MODE,
    MAX_CACHE_FRAME_COUNT,
    MAX_CACHE_PAYLOAD_BYTES,
    MAX_FRAME_RATE,
    MAX_MESSAGE_BYTES,
    MAX_SET_OBJECTS,
    MIN_FRAME_RATE,
    MODE_CONTROL,
    MODES,
    POSE_MAGIC,
    PROTOCOL_VERSION,
    REALTIME_MODE,
    SECONDARY_OBJECT_ID,
    WORKFLOW_ANIMATION,
    WORKFLOW_MODEL,
    WORKFLOWS,
    __version__,
)


def validate_set_objects(set_objects):
    """The ordered object ids of one set: the primary first, no repeats."""
    objects = [str(value) for value in (set_objects or ())]
    if not objects or objects[0] != CHARACTER_OBJECT_ID:
        raise ValueError("an object set starts with the '{0}' object".format(
            CHARACTER_OBJECT_ID))
    if len(set(objects)) != len(objects):
        raise ValueError("an object set must not repeat a duplicate object id")
    if len(objects) > MAX_SET_OBJECTS:
        raise ValueError(
            "an object set holds at most {0} objects (max_set_objects)".format(
                MAX_SET_OBJECTS))
    if any(value not in (CHARACTER_OBJECT_ID, SECONDARY_OBJECT_ID) for value in objects):
        raise ValueError("unknown object id in the object set")
    return objects


def make_init_message(bones, curves, revision, workflow=WORKFLOW_ANIMATION,
                      blendshapes_enabled=True, object_id=CHARACTER_OBJECT_ID,
                      set_revision=1, space_revision=1, set_objects=None):
    if workflow not in WORKFLOWS:
        raise ValueError("workflow must be 'animation' or 'model'")
    if not object_id:
        raise ValueError("object id must not be empty")
    objects = validate_set_objects(set_objects or [CHARACTER_OBJECT_ID])
    if str(object_id) not in objects:
        raise ValueError("object id {0!r} is not part of set_objects".format(object_id))
    if workflow != WORKFLOW_ANIMATION and len(objects) > 1:
        raise ValueError("the Model workflow keeps the single-character object set")
    message = {
        "type": "init",
        "version": PROTOCOL_VERSION,
        "revision": int(revision),
        "object_id": str(object_id),
        "set_revision": _positive_int(set_revision, "set revision"),
        "workflow": workflow,
        "blendshapes_enabled": bool(blendshapes_enabled),
        "bones": bones,
        "curves": curves,
        "set_objects": objects,
    }
    if space_revision is not None:
        message["space_revision"] = _positive_int(space_revision, "space revision")
    return message


def make_cache_enter_message():
    return {"type": "cache_enter"}


def make_cache_begin_message(revision, start_frame, end_frame, fps, payload_size,
                             upload_id):
    revision = int(revision)
    start_frame = int(start_frame)
    end_frame = int(end_frame)
    frame_count = int(end_frame) - int(start_frame) + 1
    fps = float(fps)
    payload_size = int(payload_size)
    upload_id = int(upload_id)
    if not math.isfinite(fps):
        raise ValueError("cache fps must be finite")
    if upload_id < 1:
        raise ValueError("cache upload id must be a positive integer")
    if frame_count < 1 or frame_count > MAX_CACHE_FRAME_COUNT:
        raise ValueError("cache frame count is outside the supported range")
    if payload_size < 1 or payload_size > MAX_CACHE_PAYLOAD_BYTES:
        raise ValueError(
            "cache encoded size {0} bytes exceeds the Unreal transient"
            " limit of {1} bytes".format(
                payload_size, MAX_CACHE_PAYLOAD_BYTES))
    return {
        "type": "cache_begin",
        "upload_id": upload_id,
        "revision": revision,
        "fps": fps,
        "start_frame": start_frame,
        "end_frame": end_frame,
        "frame_count": frame_count,
        "payload_size": payload_size,
    }


CHARACTER_SPACE_CONTRACT = "character_space_v1"
POSE_CONTRACT = "world_matrix_v1"
LEVEL_WORLD_SPACE = "level_world"
BINDING_ORIGIN_SPACE = "binding_origin"


DEFAULT_CAPABILITIES = {
    "linkage": True,
    "cache": True,
    "model": True,
    "realtime_metrics": True,
    "linkage_end_ack": True,
}


CAPABILITY_NOT_NEGOTIATED = "CAPABILITY_NOT_NEGOTIATED"


def validate_capabilities(capabilities):
    if not isinstance(capabilities, dict):
        raise ValueError("capabilities must be a JSON object")
    for name, value in capabilities.items():
        if not isinstance(name, str) or exact_bool(value) is None:
            raise ValueError("capabilities.{0} must be a JSON boolean".format(name))
    return capabilities


def negotiated_capabilities(offered, acknowledged):
    """Known, mutually enabled capabilities; omitted and false both disable."""
    enabled = frozenset(name for name in DEFAULT_CAPABILITIES if acknowledged.get(name) is True)
    for name in sorted(enabled):
        if offered.get(name) is not True:
            raise ValueError("hello_ack enabled an unoffered capability: " + name)
    return enabled if "linkage" in enabled else enabled.difference(("linkage_end_ack",))


def validate_pose_contract(message):
    if message.get("pose_contract") != POSE_CONTRACT:
        raise ValueError("pose_contract must be world_matrix_v1. Update Maya and Unreal together.")


def required_capability(message):
    kind = message["type"]
    if kind.startswith("cache_"):
        return "cache"
    if kind in ("mode", "mode_state", "camera_time", "applied", "leave_linkage"):
        return "linkage"
    if kind == "realtime_metrics":
        return "realtime_metrics"
    if kind in ("init", "ready") and message.get("workflow") == WORKFLOW_MODEL:
        return "model"
    if kind == "extension":
        return message["capability"]
    if kind == "error" and message["code"] != CAPABILITY_NOT_NEGOTIATED:
        if "upload_id" in message or "play_id" in message:
            return "cache"
        if "eval_id" in message or "sample_serial" in message:
            return "linkage"
    return None


def capability_error(capability):
    return {"type": "error", "code": CAPABILITY_NOT_NEGOTIATED, "kind": "failure",
            "message": "Capability not negotiated", "details": capability}


def make_hello_message(maya_version, linear_unit, unit_scale, fps,
                       capabilities=None, plugin_version=__version__,
                       maya_subject_id=None, restart_token=None):
    """First message of a connection: version, scene units and capabilities.

    ``plugin_version`` is the release of the Maya component that is loaded; it
    only lets the peer name both releases when it refuses a protocol version.
    ``None`` leaves the field out. ``maya_subject_id`` is required for this
    v12 development contract; ``restart_token`` is supplied only by the owner
    of one permitted automatic attempt.
    """
    subject_id = _opaque_identity(maya_subject_id, "maya_subject_id")
    if restart_token is not None:
        _opaque_identity(restart_token, "restart_token")
    scale = finite_float(unit_scale)
    if scale is None or scale <= 0.0:
        raise ValueError("scene unit scale must be a positive finite number")
    rate = finite_float(fps)
    if rate is None or not MIN_FRAME_RATE <= rate <= MAX_FRAME_RATE:
        raise ValueError("scene frame rate must be between 1 and 60")
    declared = dict(validate_capabilities(
        DEFAULT_CAPABILITIES if capabilities is None else capabilities))
    message = {
        "type": "hello",
        "version": PROTOCOL_VERSION,
        "host": "maya",
        "space_contract": CHARACTER_SPACE_CONTRACT,
        "pose_contract": POSE_CONTRACT,
        "maya_subject_id": subject_id,
        "maya_version": str(maya_version),
        "scene": {
            "linear_unit": str(linear_unit),
            "unit_scale_cm": scale,
            "fps": rate,
        },
        "capabilities": declared,
    }
    if plugin_version is not None:
        message["plugin_version"] = str(plugin_version)
    if restart_token is not None:
        message["restart_token"] = restart_token
    return message


# Stable reasons of an automatic operation that stopped. Text never classifies it.
RESTART_STOP_CODES = frozenset({
    "SUBJECT_CHANGED", "RESTART_TIMEOUT", "RESTART_CANCELLED",
    "RECOVERY_REFUSED", "PREVIEW_NOT_READY", "PREVIEW_MORPH_MISMATCH",
    "INVALID_BINDING", "INVALID_MESSAGE", "PROTOCOL_VERSION_MISMATCH", "SECOND_CLIENT_REJECTED",
    "NO_BINDING_ACTOR", "MULTIPLE_BINDING_ACTORS", "SKELETON_MISMATCH",
    "BIND_POSE_INVALID", "PAIRING_REQUIRED", "TARGET_UNKNOWN",
    "TARGET_ALREADY_PAIRED", "WRITER_NOT_ISOLATABLE", "SHARED_WRITER",
    "MOVING_SOCKET", "ANCHOR_MISMATCH", "OBJECT_SET_UNSUPPORTED",
    "MODE_CONFLICT", "CACHE_NOT_CLEARED", "SET_REVISION_STALE",
    "SPACE_REVISION_STALE", "EVAL_STALE", "LINKAGE_APPLY_FAILED",
    "LINKAGE_NOT_ACTIVE", "RESOURCE_LIMIT", "INTERNAL_ERROR",
    "CACHE_METADATA_INVALID", "CACHE_PAYLOAD_TOO_LARGE",
    "CACHE_FRAME_INDEX_INVALID", "CACHE_FRAME_CONTENTS_INVALID",
    "CACHE_INVALID_STATE", "CACHE_NOT_READY", "CACHE_REVISION_MISMATCH",
    "CACHE_SEEK_INVALID", "CACHE_SEEK_FAILED", "CACHED_PLAYBACK_PERFORMANCE",
})


def _opaque_identity(value, name):
    if not isinstance(value, str) or not value:
        raise ValueError("field '{0}' must be a non-empty string; update both hosts together".format(name))
    return value


def _restart_int(value, name):
    if (isinstance(value, bool) or not isinstance(value, (int, float))
            or not 1 <= value <= 2147483647 or int(value) != value):
        raise ValueError("field '{0}' must be a positive int32".format(name))
    return int(value)


def validate_restart_message(message):
    """Validate a coordination shape, without granting or consuming a permit.

    Session matching, phase ordering, token lifetime and immutable deadlines
    belong to the connection owner. A valid message alone authorizes no work.
    """
    if not isinstance(message, dict):
        raise ValueError("restart message must be an object")
    kind = message.get("type")
    if kind not in ("restart_request", "restart_prepared", "restart_cancel", "restart_state"):
        raise ValueError("unknown restart message type")
    _restart_int(message.get("session_id"), "session_id")
    if kind in ("restart_request", "restart_prepared"):
        _restart_int(message.get("source_revision"), "source_revision")
    if kind == "restart_request" and message.get("reason") != "input_changed":
        raise ValueError("restart reason must be 'input_changed'")
    if kind in ("restart_cancel", "restart_state"):
        if not isinstance(message.get("detail"), str):
            raise ValueError("restart detail must be a string")
        code = message.get("code")
        if not isinstance(code, str):
            raise ValueError("restart code must be a string")
        stopped = kind == "restart_cancel" or message.get("state") == "stopped"
        if stopped and code not in RESTART_STOP_CODES:
            raise ValueError("restart code must be a defined stable stop code")
        if not stopped and code:
            raise ValueError("restart ending/permitted code must be empty")
    if kind == "restart_state":
        state = message.get("state")
        if state not in ("ending", "permitted", "stopped"):
            raise ValueError("restart state must be 'ending', 'permitted' or 'stopped'")
        if state == "permitted":
            _opaque_identity(message.get("restart_token"), "restart_token")
        elif "restart_token" in message:
            raise ValueError("restart_token is only defined for permitted state")
    return message


def make_restart_request_message(session_id, source_revision, reason="input_changed"):
    return validate_restart_message({"type": "restart_request", "session_id": session_id,
                                     "source_revision": source_revision, "reason": reason})


def make_restart_prepared_message(session_id, source_revision):
    return validate_restart_message({"type": "restart_prepared", "session_id": session_id,
                                     "source_revision": source_revision})


def make_restart_cancel_message(session_id, code, detail=""):
    return validate_restart_message({"type": "restart_cancel", "session_id": session_id,
                                     "code": code, "detail": detail})


def validate_ready_identities(replies, set_objects):
    """Require one distinct actual target identity for every negotiated object."""
    objects = validate_set_objects(set_objects)
    replies = list(replies)
    seen_objects, seen_targets = set(), set()
    for reply in replies:
        validate_reply(reply)
        if reply.get("type") != "ready":
            raise ValueError("target identities require ready replies")
        object_id = reply["object_id"]
        target_id = reply["target_instance_id"]
        if object_id not in objects or object_id in seen_objects:
            raise ValueError("ready contains a duplicate or unknown object identity")
        if target_id in seen_targets:
            raise ValueError("ready contains a duplicate target_instance_id")
        seen_objects.add(object_id)
        seen_targets.add(target_id)
    if seen_objects != set(objects):
        raise ValueError("ready identities must cover the complete object set")
    return {reply["object_id"]: reply["target_instance_id"] for reply in replies}


def validate_mode_control(mode, control):
    """A statement names a wire mode and the one controller that mode has.

    ``linkage`` is controlled by ``unreal`` and ``realtime`` by ``maya``; any
    other mode (``cached`` included) or pairing is not a statement either host
    can follow.
    """
    if mode not in MODES:
        raise ValueError("mode must be one of {0}".format(", ".join(MODES)))
    if control not in (CONTROL_MAYA, CONTROL_UNREAL):
        raise ValueError("control must be 'maya' or 'unreal'")
    if MODE_CONTROL[mode] != control:
        raise ValueError("mode '{0}' is controlled by '{1}', not '{2}'".format(
            mode, MODE_CONTROL[mode], control))


def make_mode_message(session_id, mode_revision, mode, control, transition,
                      detail=""):
    """Maya's authority statement for one time-control state."""
    validate_mode_control(mode, control)
    if transition not in ("ready", "failed"):
        raise ValueError("mode transition must be 'ready' or 'failed'")
    if mode == LINKAGE_MODE and transition != "ready":
        raise ValueError(
            "a linkage statement is 'ready'; a failed transition is a realtime statement")
    return {
        "type": "mode",
        "session_id": _positive_int(session_id, "session id"),
        "mode_revision": _positive_int(mode_revision, "mode revision"),
        "mode": mode,
        "control": control,
        "transition": transition,
        "detail": str(detail),
    }


def make_leave_linkage_message(session_id, mode_revision, target, detail=""):
    if target not in ("realtime", "end"):
        raise ValueError("linkage exit target must be 'realtime' or 'end'")
    return {
        "type": "leave_linkage",
        "session_id": _positive_int(session_id, "session id"),
        "mode_revision": _positive_int(mode_revision, "mode revision"),
        "target": target,
        "detail": str(detail),
    }


def make_linkage_end_ack(session_id, mode_revision):
    return {"type": "extension", "capability": "linkage_end_ack", "name": "end_ack",
            "payload": {"session_id": _positive_int(session_id, "session id"),
                        "mode_revision": _positive_int(mode_revision, "mode revision")}}


def make_remove_object_message(session_id, object_id, set_revision, detail=""):
    """Maya removes the second object; the revision names the new set."""
    if str(object_id) != SECONDARY_OBJECT_ID:
        raise ValueError(
            "only the '{0}' object can be removed inside a connection; removing "
            "the 'character' object ends the connection".format(SECONDARY_OBJECT_ID))
    return {
        "type": "remove_object",
        "session_id": _positive_int(session_id, "session id"),
        "object_id": str(object_id),
        "set_revision": _positive_int(set_revision, "set revision"),
        "detail": str(detail),
    }


def _positive_int(value, label, allow_zero=False):
    number = exact_int(value)
    minimum = 0 if allow_zero else 1
    if number is None or number < minimum or number > 2147483647:
        raise ValueError("{0} must be a positive int32".format(label))
    return number


def make_cache_end_message():
    return {"type": "cache_end"}


def make_cache_clear_message(clear_id):
    if (exact_int(clear_id) is None or clear_id < 1 or clear_id > 2147483647):
        raise ValueError("cache clear id must be a positive int32")
    return {"type": "cache_clear", "clear_id": clear_id}


def frame_payload(*parts):
    size = sum(map(len, parts))
    if not 1 <= size <= MAX_MESSAGE_BYTES:
        raise ValueError("protocol message length exceeds the supported range")
    return b"".join((struct.pack(">Q", size), *parts))


def encode_message(message):
    payload = json.dumps(message, ensure_ascii=False, allow_nan=False,
                         separators=(",", ":")).encode("utf-8")
    return frame_payload(payload)


def recv_exact(sock, size, *, allow_clean_eof=False):
    chunks = []
    remaining = size
    while remaining:
        chunk = sock.recv(remaining)
        if not chunk:
            if allow_clean_eof and not chunks:
                raise EOFError("connection closed before the next protocol message")
            raise ValueError("connection closed during an incomplete protocol message")
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def read_payload(sock):
    size = struct.unpack(">Q", recv_exact(sock, 8, allow_clean_eof=True))[0]
    if not 1 <= size <= MAX_MESSAGE_BYTES:
        raise ValueError("protocol message length exceeds the supported range")
    return recv_exact(sock, size)


def _invalid_json_constant(value):
    raise ValueError("invalid JSON constant: " + value)


def decode_json_object(payload):
    value = json.loads(payload.decode("utf-8"), parse_constant=_invalid_json_constant)
    if not isinstance(value, dict):
        raise ValueError("protocol message must be a JSON object")
    return value


def recv_message(sock):
    payload = read_payload(sock)
    if payload.startswith(POSE_MAGIC):
        raise ValueError("binary pose packets are only sent from Maya to Unreal")
    return decode_json_object(payload)


def exact_int(value):
    """Return value when it is a non-bool integer JSON number, else None."""
    if isinstance(value, bool) or not isinstance(value, int):
        return None
    return value


def exact_bool(value):
    """Return value when it is a JSON boolean, else None.

    ``bool`` is the only accepted type: JSON ``1``/``0`` are numbers, and
    ``isinstance(1, int)`` style leniency must never turn a count into a
    selection.
    """
    return value if isinstance(value, bool) else None


def finite_float(value):
    """Return value as float when it is a non-bool finite JSON number."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    try:
        number = float(value)
    except OverflowError:
        return None
    return number if math.isfinite(number) else None


class _CharacterSpace(NamedTuple):
    mode: str
    revision: int
    anchor: tuple


def character_space(mode, revision, anchor):
    """Validate and return the known fields of the negotiated character space."""
    if mode not in (LEVEL_WORLD_SPACE, BINDING_ORIGIN_SPACE):
        raise ValueError("character space mode must be 'level_world' or 'binding_origin'")
    revision = _positive_int(revision, "character space_revision")
    if not isinstance(anchor, dict):
        raise ValueError("character space must name its anchor")
    location = anchor.get("location_cm")
    rotation = anchor.get("rotation_deg")
    scale = anchor.get("scale")
    for name, vector in (("location_cm", location), ("scale", scale)):
        if (not isinstance(vector, list) or len(vector) != 3
                or any(finite_float(value) is None for value in vector)):
            raise ValueError("anchor field '{0}' must be three finite numbers".format(name))
    angles = ("roll", "pitch", "yaw")
    if not isinstance(rotation, dict) or any(
            finite_float(rotation.get(name)) is None for name in angles):
        raise ValueError("anchor field 'rotation_deg' must name finite roll, pitch and yaw")
    transform = tuple(location), tuple(rotation[name] for name in angles), tuple(scale)
    if mode == LEVEL_WORLD_SPACE and transform != ((0, 0, 0), (0, 0, 0), (1, 1, 1)):
        raise ValueError("the level_world anchor must be the identity transform")
    return _CharacterSpace(mode, revision, transform)


# List fields whose entries are objects rather than names.
STRING_LIST_EXCEPTIONS = ("components", "targets")

# The code of an ``error`` that refuses a protocol version. It alone carries the
# refusing release (``protocol_version`` and ``plugin_version``).
PROTOCOL_VERSION_MISMATCH = "PROTOCOL_VERSION_MISMATCH"


class ProtocolVersionMismatch(ValueError):
    """A reply of another protocol version, refused by Maya itself.

    ``peer_protocol_version`` is the version the peer declared: always an
    integer, because a version that is missing or not an integer is an
    ordinary malformed reply.
    """

    def __init__(self, peer_protocol_version, peer_plugin_version=None):
        self.peer_protocol_version = peer_protocol_version
        self.peer_plugin_version = peer_plugin_version if isinstance(peer_plugin_version, str) else None
        super(ProtocolVersionMismatch, self).__init__(
            "protocol reply field 'version' is {0}; it must equal the current"
            " protocol version {1}".format(peer_protocol_version, PROTOCOL_VERSION))


def validate_reply(reply):
    if not isinstance(reply, dict):
        raise ValueError("protocol reply must be a JSON object")
    reply_type = reply.get("type")
    if not isinstance(reply_type, str):
        raise ValueError("protocol reply type must be a string")
    if reply_type == "hello_ack" or "version" in reply:
        peer_version = exact_int(reply.get("version"))
        if peer_version is None:
            raise ValueError("protocol reply field 'version' must equal the current protocol version")
        if peer_version != PROTOCOL_VERSION:
            peer_plugin = reply.get("ue_plugin_version") if reply_type == "hello_ack" else None
            raise ProtocolVersionMismatch(peer_version, peer_plugin)
    if reply_type == "restart_state":
        return validate_restart_message(reply)
    required = {
        "extension": {"capability": str, "name": str, "payload": dict},
        "ready": {
            "target_instance_id": str,
            "object_id": str,
            "revision": (int, float),
            "missing_in_unreal": list,
            "missing_in_maya": list,
            "bone_name_remaps": list,
            "workflow": str,
            "target_morph_count": (int, float),
            "accepted_morph_count": (int, float),
        },
        "error": {"code": str, "message": str, "details": str},
        "cache_ready": {
            "upload_id": (int, float),
            "revision": (int, float),
            "frame_count": (int, float),
        },
        "cache_playing": {
            "upload_id": (int, float), "play_id": (int, float), "loop": bool},
        "cache_progress": {"play_id": (int, float), "applied": (int, float)},
        "cache_complete": {
            "play_id": (int, float),
            "applied_frame_count": (int, float),
            "elapsed_seconds": (int, float),
            "scope": str,
            "start_frame": (int, float),
            "end_frame": (int, float),
        },
        "cache_paused": {"play_id": (int, float), "applied_frames": (int, float)},
        "cache_resumed": {"play_id": (int, float), "applied_frames": (int, float)},
        "cache_seeked": {
            "play_id": (int, float),
            "source_frame": (int, float),
            "applied_frames": (int, float),
        },
        "cache_looped": {
            "play_id": (int, float),
            "round": (int, float),
            "source_frame": (int, float),
        },
        "cache_loop_changed": {"play_id": (int, float), "loop": bool},
        "cache_stopped": {"play_id": (int, float)},
        "cache_cleared": {
            "upload_id": (int, float), "play_id": (int, float), "clear_id": int},
        "hello_ack": {
            "source_instance_id": str,
            "pose_contract": str,
            "version": (int, float),
            "session_id": (int, float),
            "capabilities": dict,
            "targets": list,
            "space": dict,
        },
        "realtime_metrics": {
            "session_id": int,
            "set_revision": int,
            "editor_fps": int,
        },
        "object_removed": {
            "session_id": (int, float),
            "object_id": str,
            "set_revision": (int, float),
            "restored": bool,
            "detail": str,
        },
        "mode_state": {
            "session_id": (int, float),
            "mode_revision": (int, float),
            "mode": str,
            "control": str,
            "detail": str,
        },
        "camera_time": {
            "session_id": (int, float),
            "set_revision": (int, float),
            "mode_revision": (int, float),
            "space_revision": (int, float),
            "eval_id": str,
            "eval_serial": (int, float),
            "transport_serial": (int, float),
            "frame_serial": (int, float),
            "time": dict,
            "camera": dict,
            "gate": dict,
        },
        "applied": {
            "session_id": (int, float),
            "mode_revision": (int, float),
            "eval_id": str,
            "sample_serial": (int, float),
            "applied": bool,
            "applied_display_frame": (int, float),
            "lag_seconds": (int, float),
            "components": list,
            "reason": str,
        },
    }
    # ``source_frame`` is present only once the attempt has applied a pose; a
    # pause or resume before the first frame omits it instead of inventing a
    # frame the character never showed.
    optional = {
        "cache_paused": {"source_frame": (int, float)},
        "cache_resumed": {"source_frame": (int, float)},
        "camera_time": {"cut": dict},
        "applied": {"display_frame": (int, float)},
        "hello_ack": {"detail": str, "ue_host_version": str, "ue_plugin_version": str},
        "realtime_metrics": {"apply_ms": (int, float)},
        # ``kind`` may be absent (a peer of another version answers
        # PROTOCOL_VERSION_MISMATCH without one) and then reads as a failure;
        # ``eval_id`` and ``sample_serial`` identify the group an error refused.
        "error": {"kind": str, "eval_id": str, "sample_serial": (int, float),
                  "upload_id": int, "play_id": int},
    }
    fields = required.get(reply_type)
    if fields is None:
        raise ValueError("unknown or retired protocol reply type: " + reply_type)
    for name, expected_type in fields.items():
        if name not in reply:
            raise ValueError("protocol reply requires field '{0}'".format(name))
        if not isinstance(reply[name], expected_type):
            raise ValueError("protocol reply field '{0}' has the wrong JSON type".format(name))
        if expected_type is list and name not in STRING_LIST_EXCEPTIONS \
                and any(not isinstance(value, str) for value in reply[name]):
            raise ValueError("protocol reply field '{0}' must contain strings".format(name))
    for name, expected_type in optional.get(reply_type, {}).items():
        if name in reply and not isinstance(reply[name], expected_type):
            raise ValueError("protocol reply field '{0}' has the wrong JSON type".format(name))
    if reply_type == "extension":
        _opaque_identity(reply["capability"], "extension capability")
        _opaque_identity(reply["name"], "extension name")
        if reply["capability"] == "linkage_end_ack" and reply["name"] == "end_ack":
            for field in ("session_id", "mode_revision"):
                _positive_int(reply["payload"].get(field), "end_ack " + field)
        return reply
    if reply_type == "realtime_metrics":
        for name in ("session_id", "set_revision", "editor_fps"):
            value = exact_int(reply[name])
            minimum = 0 if name == "editor_fps" else 1
            if value is None or not minimum <= value <= 2147483647:
                raise ValueError("realtime_metrics field '{0}' is out of range".format(name))
        if "apply_ms" in reply:
            value = finite_float(reply["apply_ms"])
            if value is None or value < 0.0:
                raise ValueError("realtime_metrics apply_ms must be a finite nonnegative number")
        return reply
    for name in ("revision", "target_morph_count", "accepted_morph_count",
                 "upload_id", "play_id", "clear_id",
                 "applied_frame_count", "applied_frames", "round",
                 "start_frame", "end_frame", "session_id", "set_revision",
                 "mode_revision", "space_revision", "eval_serial",
                 "transport_serial", "frame_serial", "sample_serial",
                 "version"):
        if name not in reply:
            continue
        value = reply[name]
        if name == "space_revision" and reply_type in ("ready", "mode_state"):
            _positive_int(value, "space_revision")
            continue
        if isinstance(value, bool) or not float(value).is_integer():
            raise ValueError(
                "protocol reply field '{0}' must be an integer count".format(name))
    if reply_type == "cache_progress":
        applied = reply.get("applied")
        if isinstance(applied, bool) or not float(applied).is_integer():
            raise ValueError(
                "protocol reply field 'applied' must be an integer count")
    if reply_type == "cache_complete" and reply["scope"] not in ("cache", "segment"):
        raise ValueError(
            "protocol reply field 'scope' must be 'cache' or 'segment'")
    if reply_type == "ready":
        _opaque_identity(reply["target_instance_id"], "target_instance_id")
        if reply["object_id"] not in (CHARACTER_OBJECT_ID, SECONDARY_OBJECT_ID):
            raise ValueError("ready names an unknown object_id")
    if reply_type == "hello_ack":
        _opaque_identity(reply["source_instance_id"], "source_instance_id")
        validate_pose_contract(reply)
        validate_capabilities(reply["capabilities"])
        if exact_int(reply["session_id"]) is None or not 1 <= reply["session_id"] <= 2147483647:
            raise ValueError("hello_ack session_id must be a positive int32")
        target_ids = []
        for target in reply["targets"]:
            if not isinstance(target, dict):
                raise ValueError("hello_ack targets must be objects")
            for name in ("object_id", "kind", "binding_path", "generation"):
                if not isinstance(target.get(name), str):
                    raise ValueError(
                        "hello_ack target field '{0}' must be a string".format(name))
            target_ids.append(target["object_id"])
        if target_ids:
            validate_set_objects(target_ids)
        space = reply["space"]
        character_space(space.get("mode"), space.get("space_revision"), space.get("anchor"))
    if reply_type == "error" and "kind" in reply and reply["kind"] not in ERROR_KINDS:
        raise ValueError(
            "protocol reply field 'kind' must be one of {0}".format(
                ", ".join(ERROR_KINDS)))
    if reply_type == "error":
        for name in ("upload_id", "play_id"):
            if name in reply and not 1 <= reply[name] <= 2147483647:
                raise ValueError("error {0} must be a positive int32".format(name))
    if reply_type == "error" and reply["code"] == CAPABILITY_NOT_NEGOTIATED:
        _opaque_identity(reply["details"], "capability refusal details")
        if (reply.get("kind") != "failure"
                or any(name in reply for name in ("eval_id", "sample_serial", "upload_id",
                                                 "play_id", "protocol_version", "plugin_version"))):
            raise ValueError("a capability refusal must be a core failure diagnostic")
    if reply_type == "error" and reply["code"] == PROTOCOL_VERSION_MISMATCH:
        # The refusing release, shown to the user. Either field may be absent
        # (a peer of another version names none), but not of another type.
        if "protocol_version" in reply and exact_int(reply["protocol_version"]) is None:
            raise ValueError(
                "protocol reply field 'protocol_version' must be an integer")
        if "plugin_version" in reply and not isinstance(reply["plugin_version"], str):
            raise ValueError(
                "protocol reply field 'plugin_version' has the wrong JSON type")
    if reply_type == "mode_state":
        if "leave_target" in reply:
            if reply["mode"] != REALTIME_MODE or reply["leave_target"] not in ("end", "realtime"):
                raise ValueError("leave_target must be end or realtime on a realtime mode_state")
        try:
            validate_mode_control(reply["mode"], reply["control"])
        except ValueError as exc:
            raise ValueError("protocol reply mode_state: {0}".format(exc))
        if reply["mode"] == LINKAGE_MODE:
            character_space(reply.get("space_mode"), reply.get("space_revision"), reply.get("anchor"))
    if reply_type == "applied" and not reply["applied"]:
        if not reply["reason"]:
            raise ValueError(
                "a failed linkage application must name its reason")
    if reply_type in ("camera_time", "applied") and not reply["eval_id"]:
        raise ValueError("protocol reply field 'eval_id' must not be empty")
    if "clear_id" in reply and not 1 <= reply["clear_id"] <= 2147483647:
        raise ValueError("protocol reply field 'clear_id' must be a positive int32")
    if "elapsed_seconds" in reply and finite_float(reply["elapsed_seconds"]) is None:
        raise ValueError(
            "protocol reply field 'elapsed_seconds' must be a finite number")
    if "lag_seconds" in reply and finite_float(reply["lag_seconds"]) is None:
        raise ValueError("protocol reply field 'lag_seconds' must be a finite number")
    return reply
