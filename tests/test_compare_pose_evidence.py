# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
import hashlib
import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))

import compare_pose_evidence as compare


TRANSFORM = [0, 0, 0, 0, 0, 0, 1, 1, 1, 1]
MATRIX = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]


def write(directory, filename, row):
    (directory / filename).write_text(json.dumps(row), encoding="utf-8")


def display(frame):
    component = {
        "role": "primary", "name": "Mesh", "pose_source": "Mesh", "mesh": "/Game/Character",
        "registered": True, "visible": True, "lod": 0, "render_lods": [{"required_bones": [0]}],
        "bones": [{"name": "root", "parent": -1, "component": TRANSFORM, "world": TRANSFORM}],
        "morphs": {},
    }
    return {"frame": frame, "objects": {"character": {"components": [component]}}}


def source(frame, bind=TRANSFORM):
    return {"frame": frame, "fps": 30, "objects": {"character": {
        "root": "|root", "mesh_paths": ["|mesh"], "bones": [["|root", "root", -1]],
        "legacy_bind_local": [bind], "world_matrices": [MATRIX],
        "curve_names": [], "curves": [],
    }}}


class ComparePoseEvidenceTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def write_realtime(self, directory, bind=TRANSFORM):
        names = ["ue-realtime-0.json", "ue-realtime-1.json"]
        for name in names:
            write(directory, name, display(120))
            write(directory, name.replace("ue-", "maya-", 1), source(120, bind))
        write(directory, "ue-run.json", {"log_0000": "done", "pose_display_samples": names})
        write(directory, "maya-result.json", {"phase": "quit"})

    def live_pair(self, sequence=False, reuse=False):
        label = "sequence-0" if sequence else "realtime-0"
        frame = 119 if reuse else 120
        metadata = {"mode_revision": 4} if sequence else {}
        row = compare.pose_wire.PoseObject(0, 1, struct.pack("<16d", *MATRIX), b"")
        payload = compare.pose_wire.encode_pose_packet(
            compare.pose_wire.REALTIME, 3, 1, 1, frame, 30, (row,), metadata)[8:]
        filename = f"maya-{label}-frame.m2up"
        (self.root / filename).write_bytes(payload)
        digest = hashlib.sha256(payload[8:20] + payload[44 if sequence else 40:]).hexdigest()
        delivery = {"sent": 2, "frame": frame, "mode_revision": 4 if sequence else 0,
                    "sha256": digest, "payload_sha256": hashlib.sha256(payload).hexdigest()}
        maya, ue = source(120), display(120)
        maya["objects"]["character"].update(
            revision=1, bind_world_inputs=[[MATRIX, None]], sampled_curves_f32=[])
        maya["wire"] = {"frame": {
            "file": filename, "payload_bytes": len(payload), "payload_sha256": delivery["payload_sha256"],
            "content_sha256": digest, "kind": compare.pose_wire.REALTIME, "session_id": 3,
            "set_revision": 1, "space_revision": 1, "maya_frame": frame, "scene_fps": 30,
            "metadata": metadata, "objects": [{"slot": 0, "snapshot_revision": 1,
                                              "world_matrices": [MATRIX], "curves": []}]}}
        if sequence:
            ue.update(mode="sequence", mode_revision=4, sequence_sample={
                "maya_frame": frame, "root_frame": frame + 0.00001, "session": 3,
                "objects": 1, "applied": 1, "delivery": delivery})
        else:
            sent_before = 2 if reuse else 1
            maya.update(realtime_delivery=delivery, realtime_pose={
                "label": label, "frame": 120, "sent_before": sent_before, "reuse": reuse, "sha256": digest})
            ue.update(mode="realtime", realtime={
                "sha256": digest, "sent": 2, "sent_before": sent_before, "parsed": 2,
                "retargeted": 2, "applied_to_all_components": 2, "applied_maya_frame": frame,
                "generation": "3/1/2", "prior_generation": "3/1/2" if reuse else "3/1/1"})
        return maya, ue

    def compare_pair(self, label, maya, ue, required=()):
        write(self.root, f"maya-{label}.json", maya)
        write(self.root, f"ue-{label}.json", ue)
        return compare.compare_runs(self.root, self.root, required)

    def write_cache(self, directory=None, binary=False):
        directory = directory or self.root
        write(directory, "ue-run.json", {"log_0000": "done"})
        write(directory, "ue-cache.json", {"frame": -1, "cache_frame_count": 5})
        samples = {}
        upload = 2
        for index in (0, 2, 4):
            frame = 120 + index
            if binary:
                name = f"cache-{index}.m2up"
                row = compare.pose_wire.PoseObject(0, 1, struct.pack("<16d", *MATRIX), b"")
                metadata = {"upload_id": upload, "index": index}
                payload = compare.pose_wire.encode_pose_packet(
                    compare.pose_wire.CACHE, 3, 1, 1, frame, 30, (row,), metadata)[8:]
                (directory / name).write_bytes(payload)
                samples[str(index)] = {"file": name, "payload_bytes": len(payload),
                                       "payload_sha256": hashlib.sha256(payload).hexdigest(),
                                       "content_sha256": hashlib.sha256(payload[8:20] + payload[48:]).hexdigest(),
                                       "kind": compare.pose_wire.CACHE, "session_id": 3, "set_revision": 1,
                                       "space_revision": 1, "maya_frame": frame, "scene_fps": 30,
                                       "metadata": metadata, "legacy_local": [TRANSFORM],
                                       "objects": [{"slot": 0, "snapshot_revision": 1,
                                                    "world_matrices": [MATRIX], "curves": []}]}
            else:
                samples[str(index)] = {"type": "cache_frame", "index": index,
                                       "transforms": [TRANSFORM], "curves": []}
            write(directory, f"ue-cache-source-{frame}.json", {
                **display(frame), "cache_source_frame": frame, "cache_frame_count": 5,
            })
        size = compare.pose_wire.cache_payload_size(1, 0) if binary else 4
        write(directory, "maya-cache.json", {
            "cache": {"capture_range": [120, 124], "completed": True, "frame_count": 5, "scene_fps": 30},
            "wire": {"begin": {"start_frame": 120, "end_frame": 124, "frame_count": 5, "fps": 30,
                               "payload_size": size * 5, "upload_id": upload, "revision": 1},
                     "payload_sizes": [size] * 5, "samples": samples, "end": True},
        })

    def test_whole_realtime_directory_counts_adjacent_repeats(self):
        self.write_realtime(self.root)
        result = compare.compare_runs(self.root, self.root)
        self.assertEqual(2, result["display_samples"])
        (self.root / "ue-realtime-1.json").unlink()
        (self.root / "maya-realtime-1.json").unlink()
        with self.assertRaisesRegex(ValueError, "run summary"):
            compare.compare_runs(self.root, self.root)

    def test_identical_runs_cannot_hide_mismatched_frame_pairs(self):
        with self.assertRaisesRegex(ValueError, "source frame"):
            self.compare_pair("realtime-0", source(121), display(120))

    def test_archived_linkage_had_its_own_time_mapping(self):
        result = self.compare_pair("linkage-0", source(121), dict(display(1), mode="linkage"))
        self.assertEqual(result["display_samples"], 1)

    def test_reused_display_must_match_the_packet_even_when_request_time_changes(self):
        maya, ue = self.live_pair(reuse=True)
        self.assertEqual(1, self.compare_pair("realtime-0", maya, ue)["display_samples"])
        ue["realtime"]["applied_maya_frame"] = 120
        with self.assertRaisesRegex(ValueError, "realtime"):
            self.compare_pair("realtime-0", maya, ue)

    def test_realtime_requires_completed_display_and_binary_record(self):
        maya, ue = self.live_pair()
        self.assertEqual(1, self.compare_pair("realtime-0", maya, ue)["display_samples"])
        ue["realtime"]["applied_to_all_components"] = 1
        with self.assertRaisesRegex(ValueError, "realtime"):
            self.compare_pair("realtime-0", maya, ue)
        ue["realtime"]["applied_to_all_components"] = 2
        del maya["wire"]
        with self.assertRaisesRegex(ValueError, "binary"):
            self.compare_pair("realtime-0", maya, ue)

    def test_realtime_display_cannot_belong_to_an_old_session(self):
        maya, ue = self.live_pair()
        ue["realtime"]["generation"] = "2/1/2"
        with self.assertRaisesRegex(ValueError, "realtime"):
            self.compare_pair("realtime-0", maya, ue)

    def test_world_alignment_checks_the_applied_frame(self):
        maya, _ = self.live_pair()
        del maya["realtime_pose"], maya["realtime_delivery"]
        with self.assertRaisesRegex(ValueError, "applied Maya frame"):
            self.compare_pair("world-0", maya, dict(display(120), applied_maya_frame=119))

    def test_sequence_checks_actual_sample_and_delivery(self):
        maya, ue = self.live_pair(sequence=True)
        self.assertEqual(1, self.compare_pair("sequence-0", maya, ue)["display_samples"])
        sample = ue["sequence_sample"]
        for record, key, value in ((sample, "maya_frame", 119), (sample, "root_frame", 119),
                                   (sample, "session", 4), (sample, "applied", 0),
                                   (sample["delivery"], "sent", 0), (ue, "mode_revision", 5),
                                   (sample["delivery"], "payload_sha256", "stale"),
                                   (maya["objects"]["character"], "revision", 2)):
            with self.subTest(key=key):
                original, record[key] = record[key], value
                with self.assertRaisesRegex(ValueError, "ue-sequence-0"):
                    self.compare_pair("sequence-0", maya, ue)
                record[key] = original

    def test_active_morph_must_be_present_on_the_requested_visible_component(self):
        ue = display(120)
        components = ue["objects"]["character"]["components"]
        components[0]["morphs"] = {"smile": 1.0}
        part = dict(components[0], role="part", part_index=0)
        components.append(part)
        target = "character/part/0"
        for morphs, visible in (({}, True), ({"smile": 0}, True), ({"smile": 1}, False)):
            part.update(morphs=morphs, visible=visible)
            self.compare_pair("realtime-0", source(120), ue)
            with self.assertRaisesRegex(ValueError, target):
                self.compare_pair("realtime-0", source(120), ue, [target])
        part.update(morphs={"smile": -0.5}, visible=True)
        result = self.compare_pair("realtime-0", source(120), ue, [target])
        self.assertEqual(1, result["active_morph_rows"][target])

    def test_whole_short_cache_checks_three_source_frames(self):
        self.write_cache()
        self.assertEqual(3, compare.compare_runs(self.root, self.root)["display_samples"])
        (self.root / "ue-cache-source-122.json").unlink()
        with self.assertRaisesRegex(ValueError, "first, middle or last"):
            compare.compare_runs(self.root, self.root)

    def test_corrupted_cache_display_fails_even_in_self_comparison(self):
        self.write_cache()
        (self.root / "ue-cache-source-124.json").write_text("{", encoding="utf-8")
        with self.assertRaises(json.JSONDecodeError):
            compare.compare_runs(self.root, self.root)

    def test_binding_only_change_fails_before_display_comparison(self):
        candidate = self.root / "candidate"
        candidate.mkdir()
        self.write_realtime(self.root)
        self.write_realtime(candidate, [1, *TRANSFORM[1:]])
        with self.assertRaisesRegex(ValueError, "legacy_bind_local differs"):
            compare.compare_runs(self.root, candidate)

    def test_mixed_formats_allow_only_tiny_archived_bind_projection_roundoff(self):
        before = source(120)
        after = source(120, [8.526512829121202e-14, *TRANSFORM[1:]])
        primary = after["objects"]["character"]
        primary["bind_world_inputs"] = [[MATRIX, None]]
        primary["sampled_curves_f32"] = []
        compare.compare_sources(before, after, before["objects"], "mixed bind evidence")

        primary["legacy_bind_local"][0][0] = 1e-9
        with self.assertRaisesRegex(ValueError, "legacy_bind_local differs"):
            compare.compare_sources(before, after, before["objects"], "mixed bind evidence")

    def test_binary_cache_compares_with_archived_projection_and_validates_payload_bytes(self):
        candidate = self.root / "candidate"
        candidate.mkdir()
        self.write_cache()
        self.write_cache(candidate, binary=True)
        self.assertEqual(3, compare.compare_runs(self.root, candidate)["cache_legacy_projection_samples"])
        self.assertEqual(3, compare.compare_runs(candidate, candidate)["cache_raw_matrix_samples"])
        payload = candidate / "cache-2.m2up"
        data = payload.read_bytes()
        payload.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
        with self.assertRaisesRegex(ValueError, "binary payload size or digest differs"):
            compare.compare_runs(self.root, candidate)
