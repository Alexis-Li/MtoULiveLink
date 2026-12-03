# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""World-matrix samples and mixed-packet receivers for the Maya test peers."""

import struct

from mtou_livelink import pose_wire, protocol
from mtou_livelink.scene import CharacterWorldFrame


def world_matrix(x=0.0, y=0.0, z=0.0):
    return (1.0, 0.0, 0.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0,
            x, y, z, 1.0)


def sample(revision, matrices=(), curves=()):
    return CharacterWorldFrame(
        None, revision, b"".join(struct.pack("<16d", *row) for row in matrices),
        struct.pack("<{0}f".format(len(curves)), *curves))


def values(frame):
    return pose_wire.pose_values(pose_wire.PoseObject.from_sample(0, frame))


def read_outgoing(payload):
    if payload.startswith(b"M2UP"):
        return pose_wire.decode_pose_payload(payload)
    return protocol.decode_json_object(payload)


def recv_outgoing(socket):
    return read_outgoing(protocol.read_payload(socket))


def outgoing_type(message):
    if isinstance(message, pose_wire.PosePacket):
        return {pose_wire.REALTIME: "realtime_pose", pose_wire.CACHE: "cache_pose",
                pose_wire.LINKAGE: "linkage_pose"}[message.kind]
    return message["type"]


def realtime_packet(frame=0, session_id=1, set_revision=1, space_revision=1, revision=1):
    row = pose_wire.PoseObject.from_sample(0, sample(revision, (world_matrix(frame),)))
    return pose_wire.encode_pose_packet(pose_wire.REALTIME, session_id, set_revision,
                                        space_revision, frame, 24.0, (row,))
