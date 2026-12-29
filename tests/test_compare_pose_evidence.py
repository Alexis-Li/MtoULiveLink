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
        "registered": True, "lod": 0, "render_lods": [{"required_bones": [0]}],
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
