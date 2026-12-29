"""Camera coordinates, projection and film gate conversions used by shot packages."""

import pathlib
import sys
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1] / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from mtou_livelink import camera as mtou_camera  # noqa: E402


def close(test, first, second, places=9, message=""):
    test.assertAlmostEqual(first, second, places=places, msg=message)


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
        right, up, forward = (0.8, -0.6, 0), (0.36, 0.48, -0.8), (0.48, 0.64, 0.6)
        matrix = mtou_camera.ue_basis_to_maya_matrix(right, up, forward, (0, 0, 0))
        mapped_forward = mtou_camera.ue_to_maya_point(*forward)
        for index in range(3):
            close(self, matrix[8 + index], -mapped_forward[index])

    def test_camera_looks_along_mapped_forward(self):
        right, up, forward = (0.8, -0.6, 0), (0.36, 0.48, -0.8), (0.48, 0.64, 0.6)
        matrix = mtou_camera.ue_basis_to_maya_matrix(right, up, forward, (0, 0, 0))
        marker = tuple(component * 500.0 for component in forward)
        ndc = mtou_camera.project_point_ndc(
            mtou_camera.ue_to_maya_point(*marker), matrix, 50.0, (0.5, 0.25), 1, (1920, 1080))
        close(self, ndc[0], 0.0, places=9)
        close(self, ndc[1], 0.0, places=9)

    def test_camera_space_point_uses_matrix_rows(self):
        right, up, forward = (-1, 0, 0), (0, 0, 1), (0, 1, 0)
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


if __name__ == "__main__":
    unittest.main()
