"""Camera coordinates, projection and film gate conversions used by shot packages."""

import math
import pathlib
import sys
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1] / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from mtou_livelink import camera as mtou_camera  # noqa: E402


def close(test, first, second, places=9, message=""):
    test.assertAlmostEqual(first, second, places=places, msg=message)


def camera_payload(**overrides):
    """A shot camera payload, with both basis and rotation."""
    payload = {
        "name": "CineCameraActor",
        "location": {"x": 100.0, "y": 200.0, "z": 300.0},
        "right": {"x": 0.0, "y": 1.0, "z": 0.0},
        "up": {"x": 0.0, "y": 0.0, "z": 1.0},
        "forward": {"x": 1.0, "y": 0.0, "z": 0.0},
        "rotation": {"roll": 0.0, "pitch": 0.0, "yaw": 0.0},
        "focal_length_mm": 50.0,
        "sensor_width_mm": 24.89,
        "sensor_height_mm": 10.41,
        "sensor_horizontal_offset_mm": 0.5,
        "sensor_vertical_offset_mm": -0.25,
        "aspect_axis_constraint": "MaintainXFOV",
        "constrain_aspect_ratio": False,
        "f_stop": 2.8,
        "focus_distance_cm": 500.0,
        "depth_of_field": True,
        "squeeze_factor": 1.0,
        "near_clip_cm": 10.0,
        "far_clip_cm": None,
    }
    payload.update(overrides)
    return payload


def gate_payload(**overrides):
    """A shot resolution gate and its restore values."""
    payload = {
        "output_resolution": {"x": 1920, "y": 1080},
        "aperture_resolution": {"x": 1920, "y": 1080},
        "pixel_aspect_ratio": 1.0,
        "width": 1920,
        "height": 1080,
    }
    payload.update(overrides)
    return payload


class AxisConversionTest(unittest.TestCase):

    def test_known_vectors(self):
        # The common space: Maya (x, y, z) is Unreal (x, z, y), the same
        # mapping the character stream uses.
        self.assertEqual(mtou_camera.ue_to_maya_point(1, 0, 0), (1.0, 0.0, 0.0))
        self.assertEqual(mtou_camera.ue_to_maya_point(0, 1, 0), (0.0, 0.0, 1.0))
        self.assertEqual(mtou_camera.ue_to_maya_point(0, 0, 1), (0.0, 1.0, 0.0))
        self.assertEqual(mtou_camera.ue_to_maya_point(10.0, -20.0, 30.0),
                         (10.0, 30.0, -20.0))

    def test_round_trip(self):
        for point in ((0, 0, 0), (1, 2, 3), (-4.5, 6.25, -7.125), (100.0, 0.0, 0.0)):
            maya = mtou_camera.ue_to_maya_point(*point)
            back = mtou_camera.maya_to_ue_point(*maya)
            for first, second in zip(point, back):
                close(self, float(first), second)

    def test_conversion_is_a_reflection(self):
        columns = [mtou_camera.ue_to_maya_point(*vector)
                   for vector in ((1, 0, 0), (0, 1, 0), (0, 0, 1))]
        determinant = (
            columns[0][0] * (columns[1][1] * columns[2][2] - columns[1][2] * columns[2][1])
            - columns[0][1] * (columns[1][0] * columns[2][2] - columns[1][2] * columns[2][0])
            + columns[0][2] * (columns[1][0] * columns[2][1] - columns[1][1] * columns[2][0]))
        close(self, determinant, -1.0)


class BasisVectorsTest(unittest.TestCase):

    def test_identity(self):
        right, up, forward = mtou_camera.ue_basis_vectors((0.0, 0.0, 0.0))
        self.assertEqual(forward, (1.0, 0.0, 0.0))
        self.assertEqual(right, (0.0, 1.0, 0.0))
        self.assertEqual(up, (0.0, 0.0, 1.0))

    def test_yaw_90(self):
        right, up, forward = mtou_camera.ue_basis_vectors((0.0, 0.0, 90.0))
        close(self, forward[0], 0.0)
        close(self, forward[1], 1.0)
        close(self, forward[2], 0.0)
        close(self, right[0], -1.0)
        close(self, up[2], 1.0)

    def test_pitch_90_looks_up(self):
        right, up, forward = mtou_camera.ue_basis_vectors((0.0, 90.0, 0.0))
        close(self, forward[2], 1.0)
        close(self, up[0], -1.0)

    def test_roll_90_matches_unreal_matrix(self):
        right, up, forward = mtou_camera.ue_basis_vectors((90.0, 0.0, 0.0))
        close(self, right[2], -1.0)
        close(self, up[1], 1.0)
        close(self, forward[0], 1.0)

    def test_basis_is_orthonormal_and_right_handed(self):
        for rotation in ((0, 0, 0), (10, 20, 30), (-45, 33, 170), (0, -89, 0),
                         (75, -15, -120), (5, 0, 359)):
            right, up, forward = mtou_camera.ue_basis_vectors(rotation)
            for first, second in ((right, up), (right, forward), (up, forward)):
                dot = sum(a * b for a, b in zip(first, second))
                close(self, dot, 0.0, places=9, message=str(rotation))
            for vector in (right, up, forward):
                close(self, math.sqrt(sum(v * v for v in vector)), 1.0, places=9)
            cross = (right[1] * up[2] - right[2] * up[1],
                     right[2] * up[0] - right[0] * up[2],
                     right[0] * up[1] - right[1] * up[0])
            for first, second in zip(cross, forward):
                close(self, first, second, places=9, message=str(rotation))


class WorldMatrixTest(unittest.TestCase):

    def test_identity_basis_gives_identity_matrix(self):
        matrix = mtou_camera.ue_basis_to_maya_matrix(
            (1, 0, 0), (0, 0, 1), (0, -1, 0), (0, 0, 0))
        expected = (1.0, 0.0, 0.0, 0.0,
                    0.0, 1.0, 0.0, 0.0,
                    0.0, 0.0, 1.0, 0.0,
                    0.0, 0.0, 0.0, 1.0)
        for first, second in zip(matrix, expected):
            close(self, first, second)

    def test_translation_is_the_last_row(self):
        matrix = mtou_camera.ue_basis_to_maya_matrix(
            (1, 0, 0), (0, 0, 1), (0, -1, 0), (100, 200, 300))
        self.assertEqual(matrix[12:16], (100.0, 300.0, 200.0, 1.0))
        self.assertEqual(matrix[3], 0.0)

    def test_z_axis_is_negative_mapped_forward(self):
        right, up, forward = mtou_camera.ue_basis_vectors((0.0, 40.0, 25.0))
        matrix = mtou_camera.ue_basis_to_maya_matrix(right, up, forward, (0, 0, 0))
        mapped_forward = mtou_camera.ue_to_maya_point(*forward)
        for index in range(3):
            close(self, matrix[8 + index], -mapped_forward[index])

    def test_camera_looks_along_mapped_forward(self):
        right, up, forward = mtou_camera.ue_basis_vectors((0.0, 12.0, 35.0))
        matrix = mtou_camera.ue_basis_to_maya_matrix(right, up, forward, (0, 0, 0))
        marker = tuple(component * 500.0 for component in forward)
        ndc = mtou_camera.project_point_ndc(
            mtou_camera.ue_to_maya_point(*marker), matrix, 50.0, (0.5, 0.25), 1, (1920, 1080))
        close(self, ndc[0], 0.0, places=9)
        close(self, ndc[1], 0.0, places=9)

    def test_camera_space_point_uses_matrix_rows(self):
        right, up, forward = mtou_camera.ue_basis_vectors((0.0, 0.0, 90.0))
        matrix = mtou_camera.ue_basis_to_maya_matrix(right, up, forward, (10, 20, 30))
        marker = (10.0 + 100.0 * forward[0], 20.0 + 100.0 * forward[1],
                  30.0 + 100.0 * forward[2])
        local = mtou_camera.camera_space_point(
            mtou_camera.ue_to_maya_point(*marker), matrix)
        close(self, local[0], 0.0, places=9)
        close(self, local[1], 0.0, places=9)
        close(self, local[2], -100.0, places=9)


class FilmBackTest(unittest.TestCase):

    def test_aperture_inches(self):
        horizontal, vertical = mtou_camera.film_aperture_inches(25.4, 12.7)
        close(self, horizontal, 1.0)
        close(self, vertical, 0.5)
        horizontal, vertical = mtou_camera.film_aperture_inches(24.89, 10.41)
        close(self, horizontal, 24.89 / 25.4)
        close(self, vertical, 10.41 / 25.4)

    def test_offset_inches_preserves_sign(self):
        self.assertEqual(mtou_camera.film_offset_inches(0.0, 0.0), (0.0, 0.0))
        close(self, mtou_camera.film_offset_inches(25.4, -12.7)[0], 1.0)
        close(self, mtou_camera.film_offset_inches(25.4, -12.7)[1], -0.5)

    def test_film_fit_selection(self):
        horizontal = mtou_camera.FILM_FIT_HORIZONTAL
        vertical = mtou_camera.FILM_FIT_VERTICAL
        fill = mtou_camera.FILM_FIT_FILL
        self.assertEqual(mtou_camera.film_fit("MaintainXFOV", True, 1.3333, 1.7778), horizontal)
        self.assertEqual(mtou_camera.film_fit("MaintainYFOV", True, 1.3333, 1.7778), vertical)
        self.assertEqual(mtou_camera.film_fit(0, False, 1.3333, 1.7778), horizontal)
        self.assertEqual(mtou_camera.film_fit(1, False, 1.3333, 1.7778), vertical)
        self.assertEqual(mtou_camera.film_fit("MaintainMajorAxisFOV", False, 1.3333, 1.7778),
                         horizontal)
        self.assertEqual(mtou_camera.film_fit("MaintainMajorAxisFOV", False, 1.3333, 0.5625),
                         vertical)
        self.assertEqual(mtou_camera.film_fit("MaintainMajorAxisFOV", True, 0.75, 1.7778),
                         vertical)
        self.assertEqual(mtou_camera.film_fit(None, False, 1.3333, 1.7778), fill)
        self.assertEqual(mtou_camera.film_fit(2, True, 1.3333, 1.7778), horizontal)

    def test_film_fit_rejects_unknown_value(self):
        with self.assertRaises(mtou_camera.PayloadError) as caught:
            mtou_camera.film_fit("MaintainZFOV", False, 1.0, 1.0)
        self.assertEqual(caught.exception.category, mtou_camera.ERR_INVALID_FIELD)
        with self.assertRaises(mtou_camera.PayloadError):
            mtou_camera.film_fit(7, False, 1.0, 1.0)

    def test_film_fit_reason_names_the_rule(self):
        reason = mtou_camera.film_fit_reason("MaintainXFOV", False, 1.3333, 1.7778)
        self.assertIn("Horizontal", reason)
        self.assertIn("horizontal aperture", reason)

    def test_gate_extent_horizontal_keeps_the_horizontal_aperture(self):
        width, height = mtou_camera.film_gate_extent_inches((0.5, 0.25), 1, (1920, 1080))
        close(self, width, 0.5)
        close(self, height, 0.5 * 1080 / 1920)
        close(self, width / height, 1920 / 1080)

    def test_gate_extent_vertical_keeps_vertical_aperture(self):
        width, height = mtou_camera.film_gate_extent_inches((0.5, 0.25), 2, (1920, 1080))
        close(self, height, 0.25)
        close(self, width, 0.25 * 1920 / 1080)

    def test_gate_extent_fill_inscribes_the_image_in_the_film_gate(self):
        width, height = mtou_camera.film_gate_extent_inches((0.5, 0.25), 0, (1920, 1080))
        close(self, height, 0.25)
        close(self, width, 0.25 * 1920 / 1080)
        self.assertLessEqual(width, 0.5)
        width, height = mtou_camera.film_gate_extent_inches((0.5, 0.25), 0, (2500, 1000))
        close(self, width, 0.5)
        close(self, height, 0.5 / 2.5)
        self.assertLessEqual(height, 0.25)

    def test_gate_extent_applies_squeeze_to_the_horizontal_aperture(self):
        plain = mtou_camera.film_gate_extent_inches((0.5, 0.25), 1, (1920, 1080))
        squeezed = mtou_camera.film_gate_extent_inches((0.5, 0.25), 1, (1920, 1080), 2.0)
        close(self, squeezed[0], plain[0] * 2.0)
        close(self, squeezed[1], plain[1] * 2.0)
        plain = mtou_camera.film_gate_extent_inches((0.5, 0.25), 2, (1920, 1080))
        squeezed = mtou_camera.film_gate_extent_inches((0.5, 0.25), 2, (1920, 1080), 2.0)
        close(self, squeezed[1], 0.25)
        close(self, squeezed[0], plain[0])
        plain = mtou_camera.film_gate_extent_inches((0.5, 0.25), 0, (1920, 1080))
        squeezed = mtou_camera.film_gate_extent_inches((0.5, 0.25), 0, (1920, 1080), 2.0)
        self.assertEqual(plain, (0.25 * 1920 / 1080, 0.25))
        self.assertEqual(squeezed, plain)
        squeezed = mtou_camera.film_gate_extent_inches((0.5, 0.25), 0, (5000, 1000), 2.0)
        self.assertEqual(squeezed, (1.0, 1.0 / 5.0))
        squeezed = mtou_camera.film_gate_extent_inches((0.5, 0.25), 0, (3000, 1000), 2.0)
        self.assertEqual(squeezed, (0.75, 0.25))

    def test_gate_extent_rejects_bad_input(self):
        with self.assertRaises(ValueError):
            mtou_camera.film_gate_extent_inches((0.5, 0.25), 1, (0, 1080))
        with self.assertRaises(ValueError):
            mtou_camera.film_gate_extent_inches((0.5, 0.25), 9, (1920, 1080))


class ProjectionTest(unittest.TestCase):
    """Hand-computed expectations for Maya's film-aperture projection."""

    EXPECTED = 0.7874015748031495

    def setUp(self):
        self.matrix = mtou_camera.ue_basis_to_maya_matrix(
            (1, 0, 0), (0, 0, 1), (0, -1, 0), (0, 0, 0))
        self.aperture = (0.5, 0.25)

    def test_hand_computed_point(self):
        # Maya camera space (10, 5, -100) cm; extent (0.5, 0.25) inches.
        ndc = mtou_camera.project_point_ndc(
            (10.0, 5.0, -100.0), self.matrix, 50.0, self.aperture, 1, (1000, 500))
        close(self, ndc[0], self.EXPECTED)
        close(self, ndc[1], self.EXPECTED)

    def test_optical_axis_maps_to_the_gate_centre(self):
        ndc = mtou_camera.project_point_ndc(
            (0.0, 0.0, -250.0), self.matrix, 50.0, self.aperture, 1, (1000, 500))
        close(self, ndc[0], 0.0)
        close(self, ndc[1], 0.0)

    def test_horizontal_fit_ignores_the_vertical_aperture(self):
        ndc = mtou_camera.project_point_ndc(
            (10.0, 5.0, -100.0), self.matrix, 50.0, (0.5, 0.5), 1, (1000, 500))
        close(self, ndc[1], self.EXPECTED)

    def test_aperture_edge_is_exactly_one(self):
        offset = 0.25 * 100.0 / (50.0 / 25.4)
        ndc = mtou_camera.project_point_ndc(
            (offset, 0.0, -100.0), self.matrix, 50.0, self.aperture, 1, (1000, 500))
        close(self, ndc[0], 1.0)
        ndc = mtou_camera.project_point_ndc(
            (0.0, offset / 2.0, -100.0), self.matrix, 50.0, self.aperture, 1, (1000, 500))
        close(self, ndc[1], 1.0)

    def test_film_offset_shifts_the_frame(self):
        ndc = mtou_camera.project_point_ndc(
            (0.0, 0.0, -100.0), self.matrix, 50.0, self.aperture, 1, (1000, 500),
            film_offset=(0.1, 0.0))
        close(self, ndc[0], -0.4)
        ndc = mtou_camera.project_point_ndc(
            (0.0, 0.0, -100.0), self.matrix, 50.0, self.aperture, 1, (1000, 500),
            film_offset=(0.0, -0.025))
        close(self, ndc[1], 0.2)

    def test_film_offset_shifts_content_the_other_way(self):
        ndc = mtou_camera.project_point_ndc(
            (0.1 * 100.0 / (50.0 / 25.4), 0.0, -100.0), self.matrix, 50.0,
            self.aperture, 1, (1000, 500), film_offset=(0.1, 0.0))
        close(self, ndc[0], 0.0)

    def test_vertical_fit_keeps_the_vertical_aperture(self):
        horizontal = mtou_camera.project_point_ndc(
            (0.0, 5.0, -100.0), self.matrix, 50.0, self.aperture, 1, (500, 500))
        vertical = mtou_camera.project_point_ndc(
            (0.0, 5.0, -100.0), self.matrix, 50.0, self.aperture, 2, (500, 500))
        close(self, horizontal[1], 0.0984251968503937 / (0.5 / 2.0))
        close(self, vertical[1], 0.0984251968503937 / 0.125)
        close(self, vertical[1], self.EXPECTED)

    def test_squeeze_widens_the_horizontal_extent(self):
        plain = mtou_camera.project_point_ndc(
            (10.0, 0.0, -100.0), self.matrix, 50.0, self.aperture, 1, (1000, 500))
        squeezed = mtou_camera.project_point_ndc(
            (10.0, 0.0, -100.0), self.matrix, 50.0, self.aperture, 1, (1000, 500),
            lens_squeeze_ratio=2.0)
        close(self, squeezed[0], plain[0] / 2.0)

    def test_point_behind_the_camera_is_rejected(self):
        with self.assertRaises(ValueError):
            mtou_camera.project_point_ndc(
                (0.0, 0.0, 10.0), self.matrix, 50.0, self.aperture, 1, (1000, 500))


class AccessorsTest(unittest.TestCase):

    def test_camera_field_tolerates_the_tolerated_spellings(self):
        camera = {"focal_length_mm": 35.0}
        self.assertEqual(35.0, mtou_camera.camera_field(camera, "focal_length_mm"))
        self.assertIsNone(mtou_camera.camera_field(camera, "f_stop"))
        self.assertEqual(2.8, mtou_camera.camera_field(
            {"aperture": 2.8}, "f_stop"))
        self.assertEqual(2.8, mtou_camera.camera_field(
            {"current_aperture": 2.8}, "f_stop"))

    def test_require_number_rejects_bools_strings_and_non_finite(self):
        for value in (True, False, "50", None, float("nan"), float("inf")):
            with self.assertRaises(mtou_camera.PayloadError) as caught:
                mtou_camera.require_number(value, "camera.focal_length_mm")
            self.assertEqual(caught.exception.category, mtou_camera.ERR_INVALID_FIELD)
        self.assertEqual(35.0, mtou_camera.require_number(35, "camera.focal_length_mm"))

    def test_require_mapping_and_sequence(self):
        with self.assertRaises(mtou_camera.PayloadError) as caught:
            mtou_camera.require_mapping([1, 2], "camera")
        self.assertIn("must be an object", caught.exception.detail)
        with self.assertRaises(mtou_camera.PayloadError):
            mtou_camera.require_sequence({"x": 1}, "markers")
        self.assertEqual([1.0, 2.0], mtou_camera.require_sequence([1, 2], "markers"))

    def test_require_vector_accepts_objects_and_sequences(self):
        self.assertEqual((1.0, 2.0, 3.0), mtou_camera.require_vector(
            {"x": 1, "y": 2, "z": 3}, "camera.location"))
        self.assertEqual((1.0, 2.0, 3.0), mtou_camera.require_vector(
            [1, 2, 3], "camera.location"))
        for broken in ({"x": 1, "y": 2}, [1, 2], [1, 2, 3, 4], {"x": "a", "y": 1, "z": 2}):
            with self.assertRaises(mtou_camera.PayloadError):
                mtou_camera.require_vector(broken, "camera.location")

    def test_normalize_aspect_constraint_spellings(self):
        self.assertIsNone(mtou_camera.normalize_aspect_constraint(None))
        self.assertEqual("maintain_xfov", mtou_camera.normalize_aspect_constraint(0))
        self.assertEqual("maintain_yfov", mtou_camera.normalize_aspect_constraint("MaintainYFOV"))
        self.assertEqual("maintain_major_axis_fov",
                         mtou_camera.normalize_aspect_constraint("maintainmajoraxisfov"))
        for broken in (7, "MaintainZFOV", True, 1.5):
            with self.assertRaises(mtou_camera.PayloadError):
                mtou_camera.normalize_aspect_constraint(broken)


class CameraAttributesTest(unittest.TestCase):

    def test_units_and_film_fit(self):
        attributes, notes = mtou_camera.camera_attributes(
            camera_payload(), gate_payload())
        close(self, attributes["focalLength"], 50.0)
        close(self, attributes["horizontalFilmAperture"], 24.89 / 25.4)
        close(self, attributes["verticalFilmAperture"], 10.41 / 25.4)
        close(self, attributes["horizontalFilmOffset"], 0.5 / 25.4)
        close(self, attributes["verticalFilmOffset"], -0.25 / 25.4)
        self.assertEqual(attributes["filmFit"], mtou_camera.FILM_FIT_HORIZONTAL)
        close(self, attributes["fStop"], 2.8)
        close(self, attributes["focusDistance"], 500.0)
        self.assertTrue(attributes["depthOfField"])
        close(self, attributes["nearClipPlane"], 10.0)
        close(self, attributes["lensSqueezeRatio"], 1.0)
        self.assertIn("MaintainXFOV", notes["film_fit_reason"])
        self.assertEqual("Horizontal", notes["film_fit_name"])
        # The intended notes are what the read-back is compared against.
        close(self, notes["intended"]["focal_length_mm"], 50.0)
        close(self, notes["intended"]["horizontal_film_aperture_in"], 24.89 / 25.4)

    def test_focal_length_alias_and_sequence_basis(self):
        attributes, _ = mtou_camera.camera_attributes(
            {"location": [0, 0, 0], "forward": [1, 0, 0], "focal_length_mm": 35.0,
             "sensor_width_mm": 36.0, "sensor_height_mm": 20.25}, gate_payload())
        close(self, attributes["focalLength"], 35.0)

    def test_depth_of_field_comes_from_focus_method(self):
        def camera_with(method):
            camera = camera_payload()
            del camera["depth_of_field"]
            camera["focus_method"] = method
            return camera

        _, disabled = mtou_camera.camera_attributes(
            camera_with("Disable"), gate_payload())
        self.assertFalse(disabled["intended"]["depth_of_field"])
        _, manual = mtou_camera.camera_attributes(
            camera_with("Manual"), gate_payload())
        self.assertTrue(manual["intended"]["depth_of_field"])
        _, tracking = mtou_camera.camera_attributes(
            camera_with("Tracking"), gate_payload())
        self.assertTrue(tracking["intended"]["depth_of_field"])
        # An explicit flag always wins over the method, and neither is a
        # rejection when the payload simply declares no depth of field.
        _, explicit = mtou_camera.camera_attributes(
            camera_payload(focus_method="Disable"), gate_payload())
        self.assertTrue(explicit["intended"]["depth_of_field"])
        _, undeclared = mtou_camera.camera_attributes(
            camera_payload(depth_of_field=None), gate_payload())
        self.assertIsNone(undeclared["intended"]["depth_of_field"])

    def test_far_clip_falls_back_to_the_documented_default(self):
        _, notes = mtou_camera.camera_attributes(camera_payload(), gate_payload())
        close(self, notes["far_clip_cm"], mtou_camera.DEFAULT_FAR_CLIP_CM)
        self.assertTrue(notes["far_clip_substituted"])
        self.assertEqual("module_default", notes["far_clip_source"])
        _, finite = mtou_camera.camera_attributes(
            camera_payload(far_clip_cm=12345.0), gate_payload())
        close(self, finite["far_clip_cm"], 12345.0)
        self.assertFalse(finite["far_clip_substituted"])
        self.assertEqual("camera", finite["far_clip_source"])

    def test_sensor_aspect_and_rendered_aspect_are_read(self):
        _, notes = mtou_camera.camera_attributes(
            camera_payload(sensor_aspect_ratio=2.39, rendered_aspect_ratio=1.85,
                           aspect_axis_constraint="MaintainMajorAxisFOV"),
            gate_payload())
        close(self, notes["sensor_aspect"], 2.39)
        close(self, notes["output_aspect"], 1.85)
        self.assertEqual(mtou_camera.FILM_FIT_HORIZONTAL, notes["film_fit"])

    def test_gate_aliases_and_pixel_aspect(self):
        for gate in ({"width": 1280, "height": 720, "pixel_aspect_ratio": 1.0},
                     {"output_width": 1280, "output_height": 720},
                     {"output_resolution": {"x": 1280, "y": 720}},
                     {"resolution": {"x": 1280, "y": 720}}):
            _, notes = mtou_camera.camera_attributes(camera_payload(), gate)
            close(self, notes["output_aspect"], 1280.0 / 720.0)
        _, notes = mtou_camera.camera_attributes(
            camera_payload(), {"output_resolution": {"x": 1920, "y": 1080},
                               "pixel_aspect_ratio": 2.0})
        close(self, notes["output_aspect"], 1920.0 * 2.0 / 1080.0)

    def test_optional_attributes_are_omitted_when_not_declared(self):
        camera = camera_payload()
        for field in ("f_stop", "focus_distance_cm", "depth_of_field"):
            del camera[field]
        attributes, _ = mtou_camera.camera_attributes(camera, gate_payload())
        for attribute in ("fStop", "focusDistance", "depthOfField"):
            self.assertNotIn(attribute, attributes)

    def test_a_camera_without_focus_keeps_maya_focus_distance(self):
        # A production CineCamera with focus disabled reports a focus distance
        # of 0; the camera still maps, only the focus distance is not written.
        camera = camera_payload(focus_distance_cm=0.0, depth_of_field=False)
        attributes, notes = mtou_camera.camera_attributes(camera, gate_payload())
        self.assertNotIn("focusDistance", attributes)
        self.assertFalse(attributes["depthOfField"])
        self.assertIsNone(notes["intended"]["focus_distance_cm"])

    def test_invalid_values_are_rejected(self):
        for camera in (camera_payload(focal_length_mm=0.0),
                       camera_payload(sensor_width_mm=-1.0),
                       camera_payload(f_stop=0.0),
                       camera_payload(squeeze_factor=0.0),
                       camera_payload(focus_distance_cm=-5.0)):
            with self.assertRaises(mtou_camera.PayloadError):
                mtou_camera.camera_attributes(camera, gate_payload())


if __name__ == "__main__":
    unittest.main()
