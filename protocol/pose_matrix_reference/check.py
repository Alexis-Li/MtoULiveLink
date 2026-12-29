# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Check an independent binary64 affine solver against frozen Maya local transforms."""

import argparse
import json
import math
from pathlib import Path

POSITION_CM = 0.01
ROTATION_DEGREES = 0.05
SCALE_RELATIVE = 5e-4
SHEAR_ABSOLUTE = 5e-4
# These reproduce Maya 2024.2's decomposition while retaining the original small scales.
# The parent solve has an independent exact-zero pivot check.
MAYA_DECOMPOSITION_EPSILON = 1e-10
MAYA_EULER_EPSILON = 1e-5


class SingularParent(ValueError):
    """The affine solve needs a parent that has no inverse."""


def require(condition, message):
    if not condition:
        raise ValueError(message)


def finite_vector(values, size):
    return len(values) == size and all(type(x) in (int, float) and math.isfinite(x) for x in values)


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def reject_axis(row, basis, projection):
    return [value - projection * axis for value, axis in zip(row, basis)]


def normalize(values):
    length = math.hypot(*values)
    if length == 0.0 or not math.isfinite(length):
        raise ValueError("cannot normalize a zero or non-finite vector")
    return [value / length for value in values]


def solve_local(world, parent):
    """Solve local * parent = world in rows, including the translated origin."""
    child_rows = [world[i:i + 3] for i in (0, 4, 8, 12)]
    if parent is None:
        return child_rows
    child_rows[3] = [world[i] - parent[i] for i in (12, 13, 14)]
    # Transpose the parent linear block to put all four right-hand sides into columns.
    augmented = [
        [parent[i + 4 * j] for j in range(3)] + [row[i] for row in child_rows]
        for i in range(3)
    ]
    for column in range(3):
        pivot = max(range(column, 3), key=lambda row: abs(augmented[row][column]))
        augmented[column], augmented[pivot] = augmented[pivot], augmented[column]
        divisor = augmented[column][column]
        if divisor == 0.0:
            raise SingularParent("singular parent")
        pivot_row = [value / divisor for value in augmented[column]]
        augmented[column] = pivot_row
        for row in range(3):
            if row != column:
                augmented[row] = reject_axis(augmented[row], pivot_row, augmented[row][column])
    result = [[augmented[j][i] for j in range(3)] for i in range(3, 7)]
    require(all(finite_vector(row, 3) for row in result), "non-finite local matrix")
    return result


def reject_maya_projection(row, basis):
    projection = dot(row, basis)
    if abs(projection) <= MAYA_DECOMPOSITION_EPSILON:
        return row, 0.0
    return reject_axis(row, basis, projection), projection


def maya_rotation_basis(row):
    length = math.hypot(*row)
    if length > MAYA_DECOMPOSITION_EPSILON:
        return [value / length for value in row], length
    return row, length


def maya_xyz_quaternion(x, y, z):
    """Extract XYZ angles from the row basis, including Maya's near-gimbal branch."""
    planar_x = math.hypot(x[0], x[1])
    pitch = math.atan2(-x[2], planar_x)
    if planar_x > MAYA_EULER_EPSILON:
        roll = math.atan2(y[2], z[2])
        yaw = math.atan2(x[1], x[0])
    else:
        roll = math.atan2(-z[1], y[1])
        yaw = 0.0
    sx, sy, sz = (math.sin(angle / 2.0) for angle in (roll, pitch, yaw))
    cx, cy, cz = (math.cos(angle / 2.0) for angle in (roll, pitch, yaw))
    return (sx * cy * cz - cx * sy * sz, cx * sy * cz + sx * cy * sz,
            cx * cy * sz - sx * sy * cz, cx * cy * cz + sx * sy * sz)


def decompose_local(rows):
    x, y, z, translation = rows
    x, sx = maya_rotation_basis(x)
    y, xy = reject_maya_projection(y, x)
    y, sy = maya_rotation_basis(y)
    z, xz = reject_maya_projection(z, x)
    z, yz = reject_maya_projection(z, y)
    z, sz = maya_rotation_basis(z)

    cross_xy = [x[1] * y[2] - x[2] * y[1],
                x[2] * y[0] - x[0] * y[2],
                x[0] * y[1] - x[1] * y[0]]
    if dot(cross_xy, z) < 0.0:
        z = [-value for value in z]
        sz = -sz
        xz, yz = -xz, -yz

    tx, ty, tz = translation
    qx, qy, qz, qw = maya_xyz_quaternion(x, y, z)
    # Reflection changes the signed Z scale and both shear terms that use it.
    # Small recipient rows keep raw projections instead of dividing them.
    xy = xy / sy if sy > MAYA_DECOMPOSITION_EPSILON else xy
    if abs(sz) > MAYA_DECOMPOSITION_EPSILON:
        xz, yz = xz / abs(sz), yz / abs(sz)
    return [tx, tz, ty] + normalize((-qx, -qz, -qy, qw)) + [sx, sz, sy], [xy, xz, yz]


def orientation_error(a, b):
    cosine = min(1.0, abs(dot(normalize(a), normalize(b))))
    return math.degrees(2.0 * math.acos(cosine))


def check_case(case):
    bones = case["bones"]
    case_id = case["id"]
    maxima = [0.0] * 5
    new_error = None
    require(bool(bones), f"{case_id}: empty hierarchy")
    for index, bone in enumerate(bones):
        label = f"{case_id} {bone['path']}"
        world = bone["world"]
        parent = bone["parent"]
        require(finite_vector(world, 16) and world[3::4] == [0, 0, 0, 1],
                f"{label}: invalid affine input")
        require(type(parent) is int and (parent == -1 if index == 0 else 0 <= parent < index),
                f"{label}: invalid parent index")
        require(index == 0 or bone["path"].rsplit("|", 1)[0] == bones[parent]["path"],
                f"{label}: index does not address the actual parent")
        expected = bone["legacy_ue_local"]
        expected_shear = bone["legacy_maya_local_shear"]
        require(finite_vector(expected, 10) and math.isclose(math.hypot(*expected[3:7]), 1.0),
                f"{label}: invalid legacy TRS")
        require(finite_vector(expected_shear, 3), f"{label}: invalid legacy shear")

    # Reject the whole frame if any required inverse fails, even when the singular bone
    # itself (here the root) precedes the child that needs its inverse.
    local_rows = []
    for index, bone in enumerate(bones):
        parent = bone["parent"]
        try:
            local_rows.append(solve_local(
                bone["world"], None if parent == -1 else bones[parent]["world"]
            ))
        except SingularParent:
            new_error = {"code": "BIND_POSE_INVALID", "bone_index": index, "parent_index": parent}
            break

    require(new_error == case.get("new_error"), f"{case_id}: unexpected result {new_error}")
    if new_error:
        print(f"{case_id}: {new_error['code']} at bone {new_error['bone_index']} "
              f"(parent {new_error['parent_index']}); legacy recorded finite TRS")
        return

    for bone, rows in zip(bones, local_rows):
        label = f"{case_id} {bone['path']}"
        expected = bone["legacy_ue_local"]
        trs, shear = decompose_local(rows)
        require(finite_vector(trs, 10) and finite_vector(shear, 3), f"{label}: non-finite output")
        position = math.dist(trs[:3], expected[:3])
        rotation = orientation_error(trs[3:7], expected[3:7])
        scale_absolute = max(abs(a - b) for a, b in zip(trs[7:], expected[7:]))
        require(all((a == 0.0) == (b == 0.0) and (a < 0.0) == (b < 0.0)
                    for a, b in zip(trs[7:], expected[7:])), f"{label}: scale zero or sign differs")
        scale_relative = max(abs(a / b - 1.0) if b else 0.0 for a, b in zip(trs[7:], expected[7:]))
        shear_absolute = max(abs(a - b) for a, b in zip(shear, bone["legacy_maya_local_shear"]))
        maxima = [max(old, new) for old, new in zip(
            maxima, (position, rotation, scale_absolute, scale_relative, shear_absolute)
        )]
        require(position <= POSITION_CM, f"{label}: position error {position:.9g} cm")
        require(rotation <= ROTATION_DEGREES, f"{label}: rotation error {rotation:.9g} degrees")
        require(scale_relative <= SCALE_RELATIVE,
                f"{label}: relative scale error {scale_relative:.9g}")
        require(shear_absolute <= SHEAR_ABSOLUTE, f"{label}: shear error {shear_absolute:.9g}")

    position, rotation, scale_absolute, scale_relative, shear_absolute = maxima
    print(f"{case_id} ({len(bones)} bones): position {position:.9g} cm, "
          f"rotation {rotation:.9g} deg, scale abs {scale_absolute:.9g}, "
          f"scale rel {scale_relative:.9g}, shear abs {shear_absolute:.9g}")


def check_units(cases):
    cm = cases["ordinary_cm"]
    for unit, factor in (("m", 100.0), ("in", 2.54)):
        displayed = cases[f"ordinary_{unit}"]
        require(cm["display_unit"] == "cm" and displayed["display_unit"] == unit,
                f"{unit}: incorrect Maya display unit")
        require(cm["bones"] == displayed["bones"], f"{unit}: API sample differs from cm")
        cm_from_ui = [value * factor for value in displayed["root_translation_in_display_units"]]
        require(math.dist(cm_from_ui, cm["root_translation_in_display_units"]) < 1e-9,
                f"{unit}: UI conversion does not match cm")
    require(cm["root_translation_in_display_units"] == cm["bones"][0]["world"][12:15],
            "cm: UI root position does not match matrix")
    print("display units: cm, m and in have identical API matrices and legacy samples")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "corpus", type=Path, nargs="?", default=Path(__file__).with_name("cases.json")
    )
    args = parser.parse_args()
    try:
        data = json.loads(args.corpus.read_text(encoding="utf-8"))
        require(data["schema_version"] == 1, "unsupported schema version")
        cases = {case["id"]: case for case in data["cases"]}
        require(len(cases) == len(data["cases"]), "duplicate case ids")
        for case in cases.values():
            check_case(case)
        check_units(cases)
    except (OSError, ValueError, KeyError) as exc:
        parser.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()
