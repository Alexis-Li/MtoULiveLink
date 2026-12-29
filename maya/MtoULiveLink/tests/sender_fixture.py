# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""A complete greeting and a single-object sender for transport tests."""

from character_space_fixture import level_world
from mtou_livelink import config, protocol, session
from pose_fixture import world_matrix


def hello():
    return protocol.make_hello_message("2024", "cm", 1, 24, maya_subject_id="maya-subject")


def acknowledgement(session_id=1, space_revision=1):
    return {"type": "hello_ack", "pose_contract": "world_matrix_v1",
            "source_instance_id": "ue-source", "version": config.PROTOCOL_VERSION,
            "session_id": session_id, "capabilities": dict(protocol.DEFAULT_CAPABILITIES),
            "targets": [], "space": level_world(space_revision)}


def description(curves=(), revision=7, **inputs):
    return protocol.make_init_message(
        [["root", -1, {"world": list(world_matrix())}]], list(curves), revision, **inputs)


def sender(on_reply=None):
    return session.SenderWorker(description(), hello(), on_reply=on_reply)
