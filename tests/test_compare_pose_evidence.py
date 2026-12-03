# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))

import compare_pose_evidence as compare


TRANSFORM = [0, 0, 0, 0, 0, 0, 1, 1, 1, 1]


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
        "legacy_bind_local": [bind], "world_matrices": [[1, 0, 0, 0, 0, 1, 0, 0,
                                                        0, 0, 1, 0, 0, 0, 0, 1]],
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

    def write_cache(self):
        write(self.root, "ue-run.json", {"log_0000": "done"})
        write(self.root, "ue-cache.json", {"frame": -1, "cache_frame_count": 5})
        samples = {}
        for index in (0, 2, 4):
            samples[str(index)] = {"type": "cache_frame", "index": index,
                                   "transforms": [TRANSFORM], "curves": []}
            frame = 120 + index
            write(self.root, f"ue-cache-source-{frame}.json", {
                **display(frame), "cache_source_frame": frame, "cache_frame_count": 5,
            })
        write(self.root, "maya-cache.json", {
            "cache": {"capture_range": [120, 124], "completed": True, "frame_count": 5, "scene_fps": 30},
            "wire": {"begin": {"start_frame": 120, "end_frame": 124, "frame_count": 5, "fps": 30,
                               "payload_size": 20},
                     "payload_sizes": [4] * 5, "samples": samples, "end": True},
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
