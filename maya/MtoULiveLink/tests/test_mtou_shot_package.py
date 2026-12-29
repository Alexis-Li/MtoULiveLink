# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
from copy import deepcopy
from dataclasses import replace
import importlib.util
import json
import math
from pathlib import Path
import sys
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[3]
if "mtou_livelink" not in sys.modules:
    sys.path.insert(0, str(REPO / "maya" / "MtoULiveLink" / "scripts"))
from mtou_livelink import camera, shot_package  # noqa: E402


def corpus_inputs():
    spec = importlib.util.spec_from_file_location(
        "shot_package_corpus", REPO / "protocol" / "generate_unreal_corpus.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return {case["id"]: case for case in module.shot_case_inputs(module.load_corpus())}


class ShotPackageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.corpus = corpus_inputs()
        cls.manifest = json.loads(cls.corpus["two-shots-with-a-returning-cut"]["json"])
        cls.package = shot_package.validate_shot_package(cls.manifest)

    def test_package_manifest_corpus_matches_the_unreal_cases(self):
        for identifier, case in self.corpus.items():
            with self.subTest(case=identifier):
                manifest = json.loads(case["json"])
                if case["error_code"] is None:
                    shot_package.validate_shot_package(manifest)
                else:
                    with self.assertRaises(shot_package.ShotPackageError) as caught:
                        shot_package.validate_shot_package(manifest)
                    self.assertEqual(case["error_code"], caught.exception.code)

    def test_reads_manifest_by_folder_or_manifest_and_checks_scene_file(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            manifest = directory / shot_package.MANIFEST
            manifest.write_text(self.corpus["two-shots-with-a-returning-cut"]["json"], encoding="utf-8")
            self.assertEqual(self.package, shot_package.load_and_validate_shot_package(directory))
            self.assertEqual(self.package, shot_package.load_and_validate_shot_package(manifest))
            self.assertIsNone(shot_package.load_and_validate_shot_package(manifest).scene_path)

            manifest.write_text(self.corpus["scene-included"]["json"], encoding="utf-8")
            with self.assertRaisesRegex(shot_package.ShotPackageError, "scene.fbx"):
                shot_package.load_and_validate_shot_package(directory)
            scene = directory / shot_package.SCENE_FBX
            scene.write_bytes(b"fixture FBX payload")
            self.assertEqual(scene, shot_package.load_and_validate_shot_package(directory).scene_path)

    def test_reader_rejects_bare_non_json_constants_even_in_unknown_fields(self):
        base = self.corpus["two-shots-with-a-returning-cut"]["json"]
        with tempfile.TemporaryDirectory() as directory:
            manifest = Path(directory) / shot_package.MANIFEST
            for constant in ("NaN", "Infinity", "-Infinity"):
                with self.subTest(constant=constant):
                    manifest.write_text(base[:-1] + ',"future":' + constant + "}", encoding="utf-8")
                    with self.assertRaises(shot_package.ShotPackageError) as caught:
                        shot_package.load_and_validate_shot_package(manifest)
                    self.assertEqual("SHOT_PACKAGE_INVALID_FIELD", caught.exception.code)
                    manifest.write_text(base[:-1] + ',"future":' + json.dumps(constant) + "}", encoding="utf-8")
                    self.assertEqual(self.package, shot_package.load_and_validate_shot_package(manifest))

    def test_time_unit_keeps_exact_rationals_and_accepts_only_supported_rates(self):
        rates = {
            (15, 1): "game", (24, 1): "film", (25, 1): "pal", (30, 1): "ntsc",
            (48, 1): "show", (50, 1): "palf", (60, 1): "ntscf", (120, 1): "120fps",
            (48000, 2002): "23.976fps", (30000, 1001): "29.97fps",
            (48000, 1001): "47.952fps", (60000, 1001): "59.94fps",
        }
        for (numerator, denominator), expected in rates.items():
            with self.subTest(rate=(numerator, denominator)):
                self.assertEqual(expected, shot_package.resolve_maya_time_unit(
                    {"numerator": numerator, "denominator": denominator}))
        for numerator, denominator in ((13, 1), (2997, 100), (120000, 1001)):
            with self.subTest(rate=(numerator, denominator)):
                with self.assertRaises(shot_package.ShotPackageError) as caught:
                    shot_package.resolve_maya_time_unit({"numerator": numerator, "denominator": denominator})
                self.assertEqual("SHOT_IMPORT_UNSUPPORTED_FPS", caught.exception.code)

    def test_plans_the_master_and_each_shot_on_root_display_frames(self):
        plan = shot_package.build_import_plan(self.package)
        self.assertEqual((1920, 1080), plan.resolution)
        self.assertEqual(1.0, plan.pixel_aspect)
        self.assertEqual("23.976fps", plan.time_unit)
        self.assertEqual("MtoU_MasterCamera", plan.master.name)
        self.assertEqual(self.package.source["shots_digest"], plan.master.content_digest)
        first, second = plan.shots
        self.assertEqual(("Shot_01", "Shot_02"), (first.name, second.name))
        self.assertEqual(("同名镜头", "同名镜头"), (first.display_name, second.display_name))
        self.assertEqual([-1, 0, 1, 2], [key.display_frame for key in plan.master.keys])
        self.assertEqual(["linear", "step", "step", "linear"],
                         [key.out_tangent for key in plan.master.keys])
        self.assertEqual([-1, 0, 2], [key.display_frame for key in first.keys])
        self.assertEqual(["linear", "step", "linear"], [key.out_tangent for key in first.keys])
        self.assertEqual([1], [key.display_frame for key in second.keys])
        self.assertEqual(first.keys[1].attributes, plan.master.keys[1].attributes)
        self.assertEqual(second.keys[0].attributes, plan.master.keys[2].attributes)
        self.assertEqual({"post_process_and_lens_distortion", "depth_of_field_look",
                          "far_clip_default", "constrained_letterbox"}, set(plan.approximations))
        attrs = second.keys[0].attributes
        self.assertEqual(10.0, attrs["translateX"])
        self.assertEqual(-90.0, attrs["rotateY"])
        self.assertAlmostEqual(24.0 / 25.4, attrs["horizontalFilmAperture"])
        self.assertAlmostEqual(24.0 / 25.4, attrs["verticalFilmAperture"])
        self.assertEqual(camera.FILM_FIT_VERTICAL, attrs["filmFit"])
        self.assertEqual(30.0, attrs["focalLength"])
        self.assertEqual(2.8, attrs["fStop"])
        self.assertEqual(410.0, attrs["focusDistance"])
        self.assertEqual(10.0, attrs["nearClipPlane"])
        self.assertEqual(75000.0, attrs["farClipPlane"])
        self.assertTrue(attrs["displayFilmGate"])
        self.assertEqual({"displayResolution": True, "displayGateMask": True, "depthOfField": False},
                         plan.static_camera_attributes)
        self.assertFalse(first.keys[0].attributes["displayFilmGate"])
        self.assertEqual(100000.0, first.keys[0].attributes["farClipPlane"])
        self.assertEqual(50.0, first.keys[-1].attributes["focalLength"])

    def test_names_skip_tool_names_and_existing_suffixes(self):
        manifest = deepcopy(self.manifest)
        manifest["shots"][0]["display_name"] = "MtoU_MasterCamera"
        manifest["shots"][1]["display_name"] = "MtoU_MasterCamera_01"
        package = shot_package.validate_shot_package(manifest)
        self.assertEqual(["MtoU_MasterCamera_02", "MtoU_MasterCamera_01"],
                         [shot.name for shot in shot_package.build_import_plan(package).shots])

    def test_constrained_fit_uses_canvas_pixel_aspect_even_when_frame_aperture_differs(self):
        manifest = deepcopy(self.manifest)
        for frame in manifest["frames"]:
            frame["gate"]["pixel_aspect_ratio"] = 0.5
        self._rehash(manifest)
        plan = shot_package.build_import_plan(shot_package.validate_shot_package(manifest))
        self.assertEqual(0.5, plan.pixel_aspect)
        self.assertEqual(camera.FILM_FIT_HORIZONTAL, plan.shots[1].keys[0].attributes["filmFit"])

    def test_gate_resolution_extensions_do_not_change_the_import_plan(self):
        manifest = deepcopy(self.manifest)
        for frame in manifest["frames"]:
            frame["gate"]["aperture_resolution"] = dict(frame["gate"]["output_resolution"])
        self._rehash(manifest)
        expected = shot_package.build_import_plan(shot_package.validate_shot_package(manifest))
        self.assertNotIn("constrained_letterbox", expected.approximations)

        for frame in manifest["frames"]:
            frame["gate"]["aperture_resolution"]["future"] = {"width_mode": "custom"}
        actual = shot_package.build_import_plan(shot_package.validate_shot_package(manifest))
        self.assertEqual(expected, actual)

    @staticmethod
    def _rehash(manifest):
        source, shots, frames = (manifest[key] for key in ("source", "shots", "frames"))
        digests, source["shots_digest"] = shot_package._content_digests(source, shots, frames)
        for shot in shots:
            shot["content_digest"] = digests[shot["shot_id"]]

    def test_checkpoint_pixel_report_uses_actual_master_and_each_shot_readback(self):
        plan = shot_package.build_import_plan(self.package)

        def readbacks(shot):
            return {key.display_frame: shot_package.CameraReadback(
                key.world_matrix, key.attributes, plan.resolution, plan.pixel_aspect)
                for key in shot.keys}

        master = readbacks(plan.master)
        shots = {shot.shot_id: readbacks(shot) for shot in plan.shots}
        report = shot_package.evaluate_checkpoint_errors(master, shots, self.package)
        self.assertAlmostEqual(0.0, report.max_error_px)
        self.assertFalse(report.warning)

        shot_id = plan.shots[1].shot_id
        readback = shots[shot_id][1]
        shots[shot_id][1] = replace(readback, attributes=dict(
            readback.attributes, focalLength=readback.attributes["focalLength"] * 1.01))
        expected = math.hypot(0.005 * 1080 * 0.6, 0.005 * 1080 * 0.6)
        report = shot_package.evaluate_checkpoint_errors(master, shots, self.package)
        self.assertAlmostEqual(expected, report.max_error_px)
        self.assertEqual(("shot", shot_id, 1), (report.camera, report.shot_id, report.display_frame))
        self.assertTrue(report.warning)

        actual = master[2]
        master[2] = replace(actual, attributes=dict(actual.attributes, focalLength=51.0))
        report = shot_package.evaluate_checkpoint_errors(master, shots, self.package)
        self.assertAlmostEqual(math.hypot(0.01 * 1920 * 0.6, 0.01 * 1080 * 0.6),
                               report.max_error_px)
        self.assertEqual(("master", 2), (report.camera, report.display_frame))

    def test_xyz_unwrap_avoids_an_artificial_full_turn_and_tracks_across_a_pole(self):
        def matrix(x_deg, y_deg, z_deg):
            x, y, z = map(math.radians, (x_deg, y_deg, z_deg))
            sx, cx, sy, cy, sz, cz = (math.sin(x), math.cos(x), math.sin(y),
                                      math.cos(y), math.sin(z), math.cos(z))
            return (cy * cz, cy * sz, -sy, 0,
                    sx * sy * cz - cx * sz, sx * sy * sz + cx * cz, sx * cy, 0,
                    cx * sy * cz + sx * sz, cx * sy * sz - sx * cz, cx * cy, 0,
                    0, 0, 0, 1)

        for keys in (((179, 30, 10), (181, 30, 10)),
                     ((15, 89, 20), (15, 90, 20), (15, 91, 20)),
                     ((15, -89, 20), (15, -90, 20), (15, -91, 20))):
            previous = None
            for angles in keys:
                previous = camera.maya_xyz_euler_degrees(matrix(*angles), previous)
                for actual, expected in zip(previous, angles):
                    self.assertAlmostEqual(expected, actual)


if __name__ == "__main__":
    unittest.main()
