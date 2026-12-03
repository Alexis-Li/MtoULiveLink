# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Exercise the Maya adapter against the shared binary and greeting bytes."""

import json
from pathlib import Path
from queue import Queue
import socket
import struct
import sys
import unittest

TESTS = Path(__file__).resolve().parent
PROTOCOL = TESTS.parents[2] / "protocol"
for directory in (TESTS.parent / "scripts", PROTOCOL):
    if str(directory) not in sys.path:
        sys.path.insert(0, str(directory))

from generate_unreal_corpus import pose_wire_case_inputs  # noqa: E402
from mtou_livelink import config, pose_wire, protocol, session  # noqa: E402

CORPUS = json.loads((PROTOCOL / "conformance.json").read_text(encoding="utf-8"))
SCENARIOS = {scenario["id"]: scenario for scenario in CORPUS["wire_scenarios"]}
SAMPLE_VALUE_REJECTIONS = {
    "realtime-nonfinite-matrix", "realtime-nonaffine-matrix", "realtime-nonfinite-curve",
    "cache-nonfinite-matrix", "realtime-stale-set-skips-nonfinite-data",
    "linkage-stale-set-skips-nonfinite-data",
}


class ChunkReader:
    def __init__(self, wire, sizes):
        self.remaining = wire
        self.chunks = list(reversed(sizes))

    def recv(self, count):
        if self.chunks:
            count = min(count, self.chunks[-1])
            self.chunks[-1] -= count
            if not self.chunks[-1]:
                self.chunks.pop()
        chunk, self.remaining = self.remaining[:count], self.remaining[count:]
        return chunk


class BinaryCorpusTests(unittest.TestCase):
    def test_all_shared_pose_inputs_through_the_maya_framing_and_codec(self):
        cases = pose_wire_case_inputs(CORPUS)
        identifiers = {case["id"] for case in cases}
        self.assertLessEqual(SAMPLE_VALUE_REJECTIONS, identifiers)
        for case in cases:
            with self.subTest(case=case["id"]):
                self.assert_wire_case(case)

    def assert_wire_case(self, case):
        identifier, expected = case["id"], case["expected"]
        wire = bytes.fromhex(case["wire_hex"])
        reader = ChunkReader(wire, case.get("chunk_sizes", ()))

        def decode():
            return pose_wire.decode_pose_payload(protocol.read_payload(reader))

        # Current-set row mismatches are semantic checks in Unreal, after the
        # packet decoder. All other INVALID_MESSAGE / close inputs fail here.
        if (expected.get("close") and expected.get("error_code") == "INVALID_MESSAGE"
                and not identifier.startswith("realtime-current-set-")):
            with self.assertRaises(ValueError) as refused:
                decode()
            self.assertTrue(expected["close"])
            self.assertEqual(expected["error_code"],
                             session.invalid_reply_diagnostic(refused.exception)["code"])
            return

        packets = [decode() for unused in range(expected.get("message_count", 1))]
        self.assertEqual(b"", reader.remaining)
        decoded = expected.get("decoded")
        if decoded is not None:
            self.assert_decoded_values_and_encoding(packets[0], decoded, wire)
            return
        if identifier in SAMPLE_VALUE_REJECTIONS:
            with self.assertRaisesRegex(ValueError, "pose slot"):
                for row in packets[0].objects:
                    pose_wire.pose_values(row)
            return
        if expected.get("message_count"):
            encoded = [pose_wire.encode_pose_packet(*packet) for packet in packets]
            self.assertEqual(wire, b"".join(encoded))
        if "eval_id" in expected:
            self.assertEqual(expected["eval_id"], packets[0].metadata["eval_id"])
            self.assertEqual(expected["sample_serial"], packets[0].metadata["sample_serial"])
        if "upload_id" in expected:
            self.assertEqual(expected["upload_id"], packets[0].metadata["upload_id"])

    def assert_decoded_values_and_encoding(self, packet, decoded, wire):
        for key in ("kind", "session_id", "set_revision", "space_revision", "maya_frame", "scene_fps"):
            self.assertEqual(decoded[key], getattr(packet, key))
        metadata = decoded.get("metadata", {})
        self.assertEqual(metadata, packet.metadata)
        self.assertEqual(len(decoded["objects"]), len(packet.objects))
        independent_rows = []
        for values, row in zip(decoded["objects"], packet.objects):
            self.assertEqual(values["slot"], row.slot)
            self.assertEqual(values["snapshot_revision"], row.snapshot_revision)
            self.assertEqual(values["bone_count"], row.bone_count)
            self.assertEqual(values["curve_count"], row.curve_count)
            matrices, curves = pose_wire.pose_values(row)
            self.assertEqual(values["matrices"], [list(matrix) for matrix in matrices])
            self.assertEqual(values["curves"], list(curves))
            independent_rows.append(pose_wire.PoseObject(
                values["slot"], values["snapshot_revision"],
                b"".join(struct.pack("<16d", *matrix) for matrix in values["matrices"]),
                b"".join(struct.pack("<f", curve) for curve in values["curves"])))
        arguments = {key: value for key, value in decoded.items() if key != "objects"}
        self.assertEqual(wire, pose_wire.encode_pose_packet(objects=independent_rows, **arguments))
        if packet.kind == pose_wire.CACHE:
            row, = packet.objects
            self.assertEqual(len(wire) - 8, pose_wire.cache_payload_size(row.bone_count, row.curve_count))


class GreetingCorpusTests(unittest.TestCase):
    def start_worker(self, capabilities, workflow="animation"):
        sender, receiver = socket.socketpair()
        sender.setblocking(False)
        receiver.settimeout(5)
        self.addCleanup(receiver.close)
        hello = protocol.make_hello_message(
            "2024", "cm", 1, 30, capabilities=capabilities, plugin_version=None,
            maya_subject_id="maya-subject")
        init = {"type": "init", "object_id": "character", "revision": 7,
                "workflow": workflow, "set_revision": 1}
        routed = Queue()

        def on_reply(reply):
            routed.put(reply)
            return True

        worker = session.SenderWorker(init, hello, on_reply=on_reply)
        worker._socket = sender
        worker._connect = lambda: sender
        self.addCleanup(worker.join, 5)
        self.addCleanup(worker.stop)
        worker.start()
        self.assertEqual(hello, protocol.recv_message(receiver))
        return worker, receiver, routed

    def send(self, receiver, *messages):
        receiver.sendall(b"".join(map(protocol.encode_message, messages)))

    def greet(self, scenario, receiver):
        step = scenario["steps"][0]
        ack = step["expected"]["ack"]
        self.send(receiver, ack)
        self.assertEqual({"type": "init", "object_id": "character", "revision": 7,
                          "workflow": "animation", "set_revision": 1, "space_revision": 1},
                         protocol.recv_message(receiver))

    def ready(self, receiver):
        self.send(receiver, {"type": "ready", "object_id": "character", "revision": 7,
                             "workflow": "animation", "set_revision": 1, "space_revision": 1,
                             "session_id": 4242, "target_instance_id": "target-instance",
                             "missing_in_unreal": [], "missing_in_maya": [], "bone_name_remaps": [],
                             "target_morph_count": 0, "accepted_morph_count": 0})

    def marker(self, receiver, routed):
        reply = {"type": "object_removed", "object_id": "secondary", "session_id": 4242,
                 "set_revision": 2, "restored": True, "detail": ""}
        self.send(receiver, reply)
        self.assertEqual(reply, routed.get(timeout=5))

    def test_greeting_refusal_sends_only_a_diagnostic_and_closes(self):
        for scenario_name in ("greeting-maya-older-version-first", "greeting-maya-missing-marker",
                              "maya-refuses-unoffered-ack-capability"):
            with self.subTest(scenario=scenario_name):
                scenario = SCENARIOS[scenario_name]
                worker, receiver, unused = self.start_worker(
                    scenario.get("setup", {}).get("maya_capabilities", {}))
                step = scenario["steps"][-1]
                self.send(receiver, step["message"])
                actual = protocol.recv_message(receiver)
                expected = step["expected"]
                self.assertEqual(expected["error_code"], actual["code"])
                self.assertEqual(b"", receiver.recv(1))
                state, unused, warning, diagnostic = worker.status()
                self.assertEqual("error", state)
                self.assertEqual(expected["error_code"], diagnostic["code"])
                if "peer_versions" in expected:
                    self.assertEqual(expected["peer_versions"], diagnostic["versions"]["unreal"])
                    self.assertEqual(config.PROTOCOL_VERSION, actual["protocol_version"])

    def test_unnegotiated_reply_emits_one_diagnostic_and_core_traffic_continues(self):
        for scenario_name in ("capability-diagnostic-realtime_metrics",
                              "capability-diagnostic-realtime_metrics-while-waiting-ready"):
            with self.subTest(scenario=scenario_name):
                scenario = SCENARIOS[scenario_name]
                worker, receiver, routed = self.start_worker(scenario["setup"]["maya_capabilities"])
                self.greet(scenario, receiver)
                before_ready = scenario_name.endswith("while-waiting-ready")
                if not before_ready:
                    self.ready(receiver)
                injected = next(step for step in scenario["steps"] if step["action"] == "inject_optional")
                self.send(receiver, injected["message"])
                self.assertEqual(injected["expected"]["reply"], protocol.recv_message(receiver))
                diagnostic = next(step["message"] for step in scenario["steps"]
                                  if step["action"] == "receive_diagnostic")
                self.send(receiver, diagnostic)
                if before_ready:
                    self.ready(receiver)
                self.marker(receiver, routed)
                self.assertEqual(diagnostic, worker.capability_diagnostic())
                self.assertIsNone(worker._close_reason())
                self.assertEqual("ready", worker.status()[0])
                self.assertIsNone(worker.realtime_metrics()["ue_editor_fps"])
                receiver.settimeout(0.35)
                with self.assertRaises(socket.timeout):
                    receiver.recv(1)
                self.marker(receiver, routed)

    def test_capability_intersection_and_cache_linkage_entry_preserve_time_control(self):
        scenario_names = [name for name in SCENARIOS
                          if name.startswith("capabilities-")]
        for scenario_name in scenario_names:
            with self.subTest(scenario=scenario_name):
                scenario = SCENARIOS[scenario_name]
                worker, receiver, routed = self.start_worker(scenario["setup"]["maya_capabilities"])
                self.greet(scenario, receiver)
                self.ready(receiver)
                self.marker(receiver, routed)
                expected = scenario["setup"]["expected_capabilities"]
                for capability in protocol.DEFAULT_CAPABILITIES:
                    self.assertEqual(expected.get(capability, False), worker.supports(capability))
                stream = session.StreamingSession(None, 30, None)
                stream._worker = worker
                for mode, capability in ((config.CACHED_MODE, "cache"), (config.LINKAGE_MODE, "linkage")):
                    if worker.supports(capability):
                        continue
                    with self.assertRaises(session.TimeControlRefused) as refusal:
                        stream.time_control.acquire(mode, self)
                    self.assertEqual(protocol.CAPABILITY_NOT_NEGOTIATED, refusal.exception.code)
                    self.assertEqual("realtime", stream.time_control.state)
                    control = {"type": "cache_enter" if capability == "cache" else "mode"}
                    with self.assertRaises(session.StreamingSessionError) as blocked:
                        worker.submit_control(control)
                    self.assertEqual(protocol.CAPABILITY_NOT_NEGOTIATED, blocked.exception.code)
                    self.assertEqual(0, worker._carryover.unfinished_tasks)

    def test_model_init_is_not_sent_to_a_core_only_peer(self):
        scenario = SCENARIOS["capabilities-model-maya-only"]
        worker, receiver, unused = self.start_worker(
            scenario["setup"]["maya_capabilities"], workflow="model")
        self.send(receiver, scenario["steps"][0]["expected"]["ack"])
        self.assertEqual(b"", receiver.recv(1))
        self.assertEqual(protocol.CAPABILITY_NOT_NEGOTIATED, worker.status()[3]["code"])

    def test_unknown_extension_is_skipped_after_greeting(self):
        scenario = SCENARIOS["maya-skips-unknown-extension-on-ready-connection"]
        worker, receiver, routed = self.start_worker(scenario["setup"]["maya_capabilities"])
        self.greet(scenario, receiver)
        self.ready(receiver)
        step = next(step for step in scenario["steps"] if step["action"] == "inject_optional")
        self.send(receiver, step["message"])
        self.marker(receiver, routed)
        self.assertIsNone(worker.capability_diagnostic())
        receiver.settimeout(0.35)
        with self.assertRaises(socket.timeout):
            receiver.recv(1)

    def test_extension_before_greeting_and_retired_json_pose_types_close(self):
        scenario = SCENARIOS["extension-before-handshake-is-structural"]
        messages = [scenario["steps"][0]["message"]]
        messages.extend(case["payload"] for case in CORPUS["cases"]
                        if case["id"].startswith("retired-json-"))
        self.assertEqual(4, len(messages))
        for message in messages:
            with self.subTest(kind=message["type"]):
                unused, receiver, routed = self.start_worker({})
                self.send(receiver, message)
                self.assertEqual("INVALID_MESSAGE", protocol.recv_message(receiver)["code"])
                self.assertEqual(b"", receiver.recv(1))
                self.assertTrue(routed.empty())


if __name__ == "__main__":
    unittest.main()
