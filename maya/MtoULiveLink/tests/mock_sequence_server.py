# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""One Unreal peer for the opt-in Maya panel and Sequence exercises."""

import json
import threading

from character_space_fixture import level_world
from mtou_livelink.config import PROTOCOL_VERSION
from mtou_livelink.pose_wire import REALTIME, PosePacket
from mtou_livelink.protocol import CHARACTER_SPACE_CONTRACT, POSE_CONTRACT, encode_message
from pose_fixture import recv_outgoing
from test_mtou_shot_package import corpus_inputs


class MockUnrealPeer:
    def __init__(self, sequence_name="过场"):
        self.session_id = 71
        self.object_id = "character"
        self.space_revision = 1
        self.space = level_world(self.space_revision)
        self.mode_revision = 0
        self.enabled = False
        self.errors = []
        self.stop = threading.Event()
        self.poses = []
        self.references = []
        self.manifest = json.loads(corpus_inputs()["two-shots-with-a-returning-cut"]["json"])
        self.source = self.manifest["source"]
        self.source["sequence_name"] = sequence_name

    def _send(self, sock, message):
        sock.sendall(encode_message(message))

    def describe(self, sock, digest=""):
        resolution = self.source["output_resolution"]
        self._send(sock, {
            "type": "sequence_scene", "session_id": self.session_id,
            "selection_revision": 1, "level": "Set", "sublevels": ["Lights", "Garden"],
            "sequence_name": self.source["sequence_name"], "sequence_path": self.source["sequence_path"],
            "target": "Hero", "shots_digest": digest,
            "digest_width": resolution["width"] if digest else 0,
            "digest_height": resolution["height"] if digest else 0,
        })

    def serve(self, sock):
        hello = recv_outgoing(sock)
        if hello.get("type") != "hello":
            self.errors.append("first message was {0!r}".format(hello.get("type")))
            return
        if hello.get("version") != PROTOCOL_VERSION:
            self.errors.append("hello version {0!r}".format(hello.get("version")))
            return
        if hello.get("space_contract") != CHARACTER_SPACE_CONTRACT:
            self.errors.append("hello lacks the current character space contract")
            return
        if hello.get("pose_contract") != POSE_CONTRACT:
            self.errors.append("hello lacks the world-matrix pose contract")
            return
        if not hello.get("maya_subject_id"):
            self.errors.append("hello has no Maya subject identity")
            return
        if not hello["capabilities"].get("sequence_follow"):
            self.errors.append("Maya did not offer Sequence follow")
            return
        self._send(sock, {
            "type": "hello_ack", "pose_contract": POSE_CONTRACT,
            "source_instance_id": "mock-sequence-source",
            "version": PROTOCOL_VERSION,
            "session_id": self.session_id,
            "capabilities": {"sequence_follow": True},
            "targets": [{"object_id": self.object_id, "kind": "binding_actor",
                         "binding_path": "/Game/Test/BP_Target", "generation": "1"}],
            "space": self.space,
        })
        init = recv_outgoing(sock)
        if init.get("type") != "init":
            self.errors.append("second message was {0!r}".format(init.get("type")))
            return
        if init.get("object_id") != self.object_id:
            self.errors.append("init object id {0!r}".format(init.get("object_id")))
        if init.get("space_revision") != self.space_revision:
            self.errors.append("init does not echo the negotiated space revision")
            return
        self._send(sock, {
            "type": "ready",
            "target_instance_id": "mock-sequence-target",
            "session_id": self.session_id,
            "object_id": self.object_id,
            "set_revision": init.get("set_revision", 1),
            "space_revision": self.space_revision,
            "revision": init.get("revision"),
            "missing_in_unreal": [],
            "missing_in_maya": [],
            "bone_name_remaps": [],
            "workflow": init.get("workflow", "animation"),
            "target_morph_count": 1,
            "accepted_morph_count": 1,
        })
        self.describe(sock)
        while not self.stop.is_set():
            try:
                message = recv_outgoing(sock)
            except EOFError:
                return
            self._receive(sock, message)

    def _receive(self, sock, message):
        if isinstance(message, PosePacket):
            if (message.kind != REALTIME or message.session_id != self.session_id
                    or message.set_revision != 1 or message.space_revision != self.space_revision
                    or len(message.objects) != 1):
                self.errors.append("expected a complete realtime pose for the Ready object")
            self.poses.append(message)
            return
        kind = message["type"]
        if message.get("session_id") != self.session_id:
            raise ValueError(f"unexpected session for {kind}")
        if kind == "restart_cancel" and message["code"] == "RESTART_CANCELLED":
            return
        if kind == "sequence_control":
            if message["selection_revision"] != 1 or message["mode_revision"] != self.mode_revision:
                raise ValueError("unexpected Sequence control revision")
            self.mode_revision += 1
            self.enabled = message["enabled"]
            self._send(sock, {
                "type": "sequence_state", "session_id": self.session_id, "enabled": self.enabled,
                "mode_revision": self.mode_revision, "code": "", "message": "",
            })
        elif kind == "camera_reference":
            resolution = self.source["output_resolution"]
            match = (message["sequence_path"] == self.source["sequence_path"]
                     and message["width"] == resolution["width"] and message["height"] == resolution["height"])
            self.describe(sock, self.source["shots_digest"] if match else "")
            self.references.append(message)
        elif kind == "camera_request":
            if message["selection_revision"] != 1 or message["sequence_path"] != self.source["sequence_path"]:
                raise ValueError("wrong sequence requested")
            self._send(sock, dict(message, type="camera_package", code="", message="",
                                  manifest=json.dumps(self.manifest, ensure_ascii=False)))
        else:
            raise ValueError(f"unexpected message: {kind}")
