# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Pure camera geometry and filmback conversions for shot packages."""

import math

#: Millimetres per inch; Unreal reports the filmback in millimetres and Maya
#: the film aperture in inches.
MM_PER_INCH = 25.4

FILM_FIT_FILL = 0
FILM_FIT_HORIZONTAL = 1
FILM_FIT_VERTICAL = 2

#: Maya needs a finite far clip plane where Unreal has none. Report this
#: substitution as an approximation in the import plan.
DEFAULT_FAR_CLIP_CM = 100000.0

# --------------------------------------------------------------------------
# Axis conversion
# --------------------------------------------------------------------------

def ue_to_maya_point(x, y, z, *, up_axis="y"):
    """Map an Unreal vector or point to the Maya scene's world axes."""
    if up_axis == "z":
        return (float(x), -float(y), float(z))
    return (float(x), float(z), float(y))


def maya_to_ue_point(x, y, z):
    """Inverse of :func:`ue_to_maya_point`, used by tests and diagnostics."""
    return (float(x), float(z), float(y))


def ue_basis_to_maya_matrix(right, up, forward, location, *, up_axis="y"):
    """Build a Maya world matrix from an Unreal basis and location.

    Returns a row-major tuple of 16 floats (``cmds.xform(matrix=...)`` order)
    where row 0 is the Maya X axis, row 1 the Y axis, row 2 the Z axis and row 3
    the translation. The basis is mapped as ``maya_x = right``, ``maya_y = up``,
    ``maya_z = -forward``, each through :func:`ue_to_maya_point`, because Maya
    cameras look down their local ``-Z``.
    """
    maya_x = ue_to_maya_point(*right, up_axis=up_axis)
    maya_y = ue_to_maya_point(*up, up_axis=up_axis)
    negated_forward = (-float(forward[0]), -float(forward[1]), -float(forward[2]))
    maya_z = ue_to_maya_point(*negated_forward, up_axis=up_axis)
    maya_t = ue_to_maya_point(*location, up_axis=up_axis)
    return (
        maya_x[0], maya_x[1], maya_x[2], 0.0,
        maya_y[0], maya_y[1], maya_y[2], 0.0,
        maya_z[0], maya_z[1], maya_z[2], 0.0,
        maya_t[0], maya_t[1], maya_t[2], 1.0,
    )


def camera_space_point(point_maya, camera_matrix):
    """World point -> camera space using the Maya world matrix rows as axes."""
    px = float(point_maya[0]) - float(camera_matrix[12])
    py = float(point_maya[1]) - float(camera_matrix[13])
    pz = float(point_maya[2]) - float(camera_matrix[14])
    return (
        px * camera_matrix[0] + py * camera_matrix[1] + pz * camera_matrix[2],
        px * camera_matrix[4] + py * camera_matrix[5] + pz * camera_matrix[6],
        px * camera_matrix[8] + py * camera_matrix[9] + pz * camera_matrix[10],
    )


def maya_xyz_euler_degrees(matrix, previous=None):
    """Extract Maya XYZ angles from a rigid row matrix, continuous with the last key."""
    cos_y = math.hypot(matrix[0], matrix[1])
    y = math.atan2(-matrix[2], cos_y)
    if cos_y > 1e-10:
        x = math.atan2(matrix[6], matrix[10])
        z = math.atan2(matrix[1], matrix[0])
    else:
        # At the pole only x - sign(y) * z is observable.
        coupling = math.atan2(-matrix[9], matrix[5])
        z = math.radians(previous[2]) if previous is not None else 0.0
        x = coupling + math.copysign(1.0, y) * z
    angles = tuple(math.degrees(angle) for angle in (x, y, z))
    if previous is None:
        return angles

    def nearest(candidate):
        return tuple(angle + 360.0 * round((old - angle) / 360.0)
                     for angle, old in zip(candidate, previous))

    x, y, z = angles
    return min((nearest(angles), nearest((x + 180.0, 180.0 - y, z + 180.0))),
               key=lambda candidate: math.dist(candidate, previous))


# --------------------------------------------------------------------------
# Film back
# --------------------------------------------------------------------------

def film_aperture_inches(sensor_width_mm, sensor_height_mm):
    """Unreal filmback sensor size (mm) -> Maya film aperture (inches)."""
    return (float(sensor_width_mm) / MM_PER_INCH,
            float(sensor_height_mm) / MM_PER_INCH)


def film_offset_inches(horizontal_offset_mm, vertical_offset_mm):
    """Unreal sensor offsets (mm) -> Maya film offsets (inches)."""
    return (float(horizontal_offset_mm) / MM_PER_INCH,
            float(vertical_offset_mm) / MM_PER_INCH)


def film_gate_extent_inches(aperture_inches, film_fit_value, resolution,
                            lens_squeeze_ratio=1.0):
    """Image extent on the film plane for the film fit and the gate aspect.

    ``aperture_inches`` is ``(horizontal, vertical)`` in inches (sensor size,
    before the squeeze). ``resolution`` is the rendered pixel extent, which is
    Maya's device aspect once the applier keeps ``defaultResolution`` in step.
    Returns the ``(width, height)`` in inches of the image window that the
    resolution gate covers.
    """
    aperture_x = float(aperture_inches[0]) * float(lens_squeeze_ratio)
    aperture_y = float(aperture_inches[1])
    width = float(resolution[0])
    height = float(resolution[1])
    if width <= 0.0 or height <= 0.0:
        raise ValueError("resolution must be positive, got {0!r}".format(resolution))
    gate_aspect = width / height
    if int(film_fit_value) == FILM_FIT_HORIZONTAL:
        return (aperture_x, aperture_x / gate_aspect)
    if int(film_fit_value) == FILM_FIT_VERTICAL:
        return (aperture_y * gate_aspect, aperture_y)
    if int(film_fit_value) == FILM_FIT_FILL:
        if gate_aspect >= aperture_x / aperture_y:
            return (aperture_x, aperture_x / gate_aspect)
        return (aperture_y * gate_aspect, aperture_y)
    raise ValueError("unknown film fit {0!r}".format(film_fit_value))


# --------------------------------------------------------------------------
# Projection
# --------------------------------------------------------------------------

def project_point_ndc(point_maya, camera_matrix, focal_length_mm,
                      film_aperture_inches, film_fit, resolution,
                      film_offset=None, lens_squeeze_ratio=1.0):
    """Project a Maya world point with Maya's own film-aperture projection.

    Returns ``(ndc_x, ndc_y)`` in ``-1..1`` with ``+Y`` up. With the world point
    ``p`` expressed in camera space as ``(lx, ly, lz)`` and the focal length
    ``f`` in inches, the film-plane coordinates are ``u = f * lx / -lz`` and
    ``v = f * ly / -lz``; the film gate centre is displaced by the film offsets
    and the film fit selects the image extent, so

    ``ndc_x = (u - ox) / (ex / 2)`` and ``ndc_y = (v - oy) / (ey / 2)``.

    Raises ``ValueError`` for a point on or behind the film plane, where the
    pinhole projection is undefined.
    """
    local_x, local_y, local_z = camera_space_point(point_maya, camera_matrix)
    if local_z >= 0.0:
        raise ValueError("point is on or behind the film plane (camera z={0:.6f})".format(
            local_z))
    focal_inches = float(focal_length_mm) / MM_PER_INCH
    extent_x, extent_y = film_gate_extent_inches(
        film_aperture_inches, film_fit, resolution, lens_squeeze_ratio)
    offset_x, offset_y = (0.0, 0.0) if film_offset is None else (
        float(film_offset[0]), float(film_offset[1]))
    distance = -local_z
    u = focal_inches * local_x / distance
    v = focal_inches * local_y / distance
    return ((u - offset_x) / (extent_x / 2.0), (v - offset_y) / (extent_y / 2.0))
