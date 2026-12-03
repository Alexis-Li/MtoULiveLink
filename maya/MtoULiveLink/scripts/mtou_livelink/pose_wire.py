# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""World-matrix packet layout shared by Maya's three pose send paths."""

import json
import math
import struct
from typing import NamedTuple

from .config import MAX_FRAME_RATE, MAX_MESSAGE_BYTES, MIN_FRAME_RATE, POSE_MAGIC
from .protocol import decode_json_object, exact_int, finite_float, frame_payload

REALTIME = 1
CACHE = 2
LINKAGE = 3

_HEADER = struct.Struct("<4sBBHIIIIdd")
_ROW = struct.Struct("<IIII")
_CACHE_METADATA = struct.Struct("<II")
MATRIX_BYTES = struct.calcsize("<16d")
CURVE_BYTES = struct.calcsize("<f")
_INT32_MAX = (1 << 31) - 1
_UINT32_MAX = (1 << 32) - 1


class PosePayloadLimit(ValueError):
    def __init__(self, size):
        self.size = size
        super().__init__("pose packet of {0} bytes exceeds the {1} byte message limit".format(
            size, MAX_MESSAGE_BYTES))


class PoseObject(NamedTuple):
    slot: int
    snapshot_revision: int
    matrix_bytes: bytes
    curve_bytes: bytes

    @classmethod
    def from_sample(cls, slot, sample):
        return cls(slot, sample.revision, sample.matrix_bytes, sample.curve_bytes)

    @property
    def bone_count(self):
        return len(self.matrix_bytes) // MATRIX_BYTES

    @property
    def curve_count(self):
        return len(self.curve_bytes) // CURVE_BYTES


class PosePacket(NamedTuple):
    kind: int
    session_id: int
    set_revision: int
    space_revision: int
    maya_frame: float
    scene_fps: float
    objects: tuple
    metadata: dict


def cache_payload_size(bone_count, curve_count):
    """Size of one cache payload, excluding the eight-byte TCP length."""
    return (_HEADER.size + _CACHE_METADATA.size + _ROW.size
            + MATRIX_BYTES * bone_count + CURVE_BYTES * curve_count)


def _integer(value, minimum, maximum):
    return exact_int(value) is not None and minimum <= value <= maximum


def _validate_header(kind, count, session_id, set_revision, space_revision, maya_frame, scene_fps):
    if exact_int(kind) not in (REALTIME, CACHE, LINKAGE) or count not in (1, 2):
        raise ValueError("pose kind and object count must be supported")
    if any(not _integer(value, 1, _INT32_MAX)
           for value in (session_id, set_revision, space_revision)):
        raise ValueError("pose session, set revision and space revision must be positive int32")
    rate = finite_float(scene_fps)
    if finite_float(maya_frame) is None or rate is None or not MIN_FRAME_RATE <= rate <= MAX_FRAME_RATE:
        raise ValueError("pose needs a finite Maya frame and a scene rate between 1 and 60")


def _validate_linkage_metadata(metadata, maya_frame):
    if (not _integer(metadata.get("mode_revision"), 1, _INT32_MAX)
            or not all(_integer(metadata.get(key), 0, _INT32_MAX)
                       for key in ("transport_serial", "sample_serial"))
            or not isinstance(metadata.get("eval_id"), str) or not metadata["eval_id"]
            or not isinstance(metadata.get("camera"), dict)):
        raise ValueError("linkage pose metadata has invalid identities or camera")
    clocks = metadata.get("time")
    if (not isinstance(clocks, dict)
            or finite_float(clocks.get("maya_frame")) != maya_frame
            or finite_float(clocks.get("ue_display_frame")) is None):
        raise ValueError("linkage pose metadata time must match the header Maya frame")


def _encode_metadata(kind, metadata, maya_frame):
    if kind == REALTIME:
        if metadata:
            raise ValueError("realtime pose metadata must be empty")
        return b""
    if not isinstance(metadata, dict):
        raise ValueError("pose metadata must be an object")
    if kind == CACHE:
        upload_id, index = metadata.get("upload_id"), metadata.get("index")
        if not _integer(upload_id, 1, _INT32_MAX) or not _integer(index, 0, _UINT32_MAX):
            raise ValueError("cache pose metadata has an invalid upload identity or index")
        return _CACHE_METADATA.pack(upload_id, index)
    _validate_linkage_metadata(metadata, maya_frame)
    return json.dumps(metadata, separators=(",", ":"), allow_nan=False).encode("utf-8")


def _decode_metadata(kind, data, maya_frame):
    if kind == REALTIME:
        if data:
            raise ValueError("realtime pose metadata must be empty")
        return {}
    if kind == CACHE:
        if len(data) != _CACHE_METADATA.size:
            raise ValueError("cache pose metadata must be eight bytes")
        upload_id, index = _CACHE_METADATA.unpack(data)
        if not _integer(upload_id, 1, _INT32_MAX):
            raise ValueError("cache pose upload identity must be a positive int32")
        return {"upload_id": upload_id, "index": index}
    metadata = decode_json_object(data.tobytes())
    _validate_linkage_metadata(metadata, maya_frame)
    return metadata


def encode_pose_packet(kind, session_id, set_revision, space_revision, maya_frame,
                       scene_fps, objects, metadata=None):
    """Frame validated sample bytes for the socket in one contiguous copy.

    The sampler owns matrix and curve value validation. Check the fixed widths
    and identifiers here without walking those values again on Maya's main thread.
    """
    _validate_header(kind, len(objects), session_id, set_revision, space_revision,
                     maya_frame, scene_fps)
    if kind == CACHE and len(objects) != 1:
        raise ValueError("cache pose needs exactly one object")
    metadata_bytes = _encode_metadata(kind, metadata, maya_frame)
    records = []
    for slot, row in enumerate(objects):
        if (exact_int(row.slot) != slot or not _integer(row.snapshot_revision, 1, _INT32_MAX)
                or len(row.matrix_bytes) % MATRIX_BYTES or len(row.curve_bytes) % CURVE_BYTES):
            raise ValueError("pose has an invalid object identity or record width")
        records.extend((_ROW.pack(row.slot, row.snapshot_revision, row.bone_count, row.curve_count),
                        row.matrix_bytes, row.curve_bytes))
    header = _HEADER.pack(POSE_MAGIC, 1, kind, len(objects), session_id, set_revision,
                          space_revision, len(metadata_bytes), maya_frame, scene_fps)
    size = len(header) + len(metadata_bytes) + sum(map(len, records))
    if size > MAX_MESSAGE_BYTES:
        raise PosePayloadLimit(size)
    return frame_payload(header, metadata_bytes, *records)


def decode_pose_payload(payload):
    """Check packet structure while retaining slices of the original sample bytes.

    Callers that inspect values do so after comparing the session and object
    shapes. Maya emits pose packets and does not accept them as Unreal replies.
    """
    data = memoryview(payload)
    if not _HEADER.size <= len(data) <= MAX_MESSAGE_BYTES:
        raise ValueError("pose payload length is out of range")
    (magic, layout, kind, count, session_id, set_revision, space_revision,
     metadata_size, maya_frame, scene_fps) = _HEADER.unpack_from(data)
    if magic != POSE_MAGIC or layout != 1:
        raise ValueError("pose magic or layout is invalid")
    _validate_header(kind, count, session_id, set_revision, space_revision, maya_frame, scene_fps)
    offset = _HEADER.size + metadata_size
    if offset > len(data):
        raise ValueError("pose metadata exceeds the payload")
    metadata = _decode_metadata(kind, data[_HEADER.size:offset], maya_frame)
    rows = []
    for unused in range(count):
        if offset + _ROW.size > len(data):
            raise ValueError("pose is missing an object record header")
        slot, revision, bones, curves = _ROW.unpack_from(data, offset)
        start = offset + _ROW.size
        curve_start = start + MATRIX_BYTES * bones
        offset = curve_start + CURVE_BYTES * curves
        if offset > len(data):
            raise ValueError("pose object values exceed the payload")
        rows.append(PoseObject(slot, revision, data[start:curve_start], data[curve_start:offset]))
    if offset != len(data):
        raise ValueError("pose payload has trailing bytes")
    return PosePacket(kind, session_id, set_revision, space_revision, maya_frame,
                      scene_fps, tuple(rows), metadata)


def pose_values(row):
    """Read one object's finite affine matrices and finite weights."""
    matrices = tuple(struct.iter_unpack("<16d", row.matrix_bytes))
    curves = tuple(value for (value,) in struct.iter_unpack("<f", row.curve_bytes))
    for index, matrix in enumerate(matrices):
        if (not all(map(math.isfinite, matrix))
                or (matrix[3], matrix[7], matrix[11], matrix[15]) != (0, 0, 0, 1)):
            raise ValueError("pose slot {0} matrix {1} is not finite affine".format(row.slot, index))
    for index, curve in enumerate(curves):
        if not math.isfinite(curve):
            raise ValueError("pose slot {0} curve {1} is not finite".format(row.slot, index))
    return matrices, curves
