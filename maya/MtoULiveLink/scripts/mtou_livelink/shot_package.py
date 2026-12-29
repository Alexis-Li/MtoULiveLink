# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Validate an offline shot package and plan its Maya keys without a Maya host."""

import hashlib
import json
import math
import re
import struct
import unicodedata
from collections import Counter
from dataclasses import dataclass
from datetime import datetime
from fractions import Fraction
from pathlib import Path

from . import camera

SCHEMA = "mtou-shot-package/1"
MANIFEST = "shot_package.json"
SCENE_FBX = "scene.fbx"
MASTER_CAMERA = "MtoU_MasterCamera"
CHECKPOINT_TOLERANCE_PX = 2.0

_SCHEMA_UNSUPPORTED = "SHOT_PACKAGE_SCHEMA_UNSUPPORTED"
_MISSING = "SHOT_PACKAGE_MISSING_FIELD"
_INVALID = "SHOT_PACKAGE_INVALID_FIELD"
_DUPLICATE = "SHOT_PACKAGE_DUPLICATE_SHOT"
_FRAME_COVERAGE = "SHOT_PACKAGE_NON_CONTIGUOUS_FRAMES"
_ORTHOGRAPHIC = "SHOT_PACKAGE_ORTHOGRAPHIC_CAMERA"
_EXPORTED_AT_PATTERN = re.compile(
    r"([0-9]{4})-([0-9]{2})-([0-9]{2})T([0-9]{2}):([0-9]{2}):([0-9]{2})(?:\.[0-9]+)?(?:Z|\+00:00)")

_POSITIVE_CAMERA_FIELDS = (
    "focal_length_mm", "sensor_width_mm", "sensor_height_mm",
    "sensor_aspect_ratio", "rendered_aspect_ratio", "squeeze_factor",
    "f_stop", "near_clip_cm",
)
_OFFSET_FIELDS = ("sensor_horizontal_offset_mm", "sensor_vertical_offset_mm")
_VECTOR_FIELDS = ("location", "right", "up", "forward")
_AXIS_CONSTRAINTS = ("MaintainXFOV", "MaintainYFOV", "MaintainMajorAxisFOV")
_RESERVED_NAMES = frozenset({
    "MtoU_Cameras", MASTER_CAMERA, "MtoU_Scene_Layer",
    "persp", "top", "front", "side",
})
_BASE_APPROXIMATIONS = ("post_process_and_lens_distortion", "depth_of_field_look")
_MAYA_TIME_UNITS = {
    Fraction(15): "game", Fraction(24): "film", Fraction(25): "pal",
    Fraction(30): "ntsc", Fraction(48): "show", Fraction(50): "palf",
    Fraction(60): "ntscf", Fraction(24000, 1001): "23.976fps",
    Fraction(30000, 1001): "29.97fps", Fraction(48000, 1001): "47.952fps",
    Fraction(60000, 1001): "59.94fps",
}
_MAYA_INTEGER_RATES = frozenset({
    2, 3, 4, 5, 6, 8, 10, 12, 16, 20, 40, 75, 80, 90, 100, 120, 125, 150, 200,
    240, 250, 300, 375, 400, 500, 600, 750, 1200, 1500, 2000, 3000, 6000, 44100, 48000,
})


class ShotPackageError(ValueError):
    def __init__(self, code, detail):
        super().__init__(f"{code}: {detail}")
        self.code = code
        self.detail = detail


@dataclass(frozen=True)
class ShotPackage:
    source: dict
    shots: tuple
    frames: tuple
    approximations: tuple
    scene: dict
    scene_path: Path = None


@dataclass(frozen=True)
class CameraKey:
    display_frame: int
    world_matrix: tuple
    attributes: dict
    out_tangent: str


@dataclass(frozen=True)
class ShotCameraPlan:
    shot_id: str
    name: str
    display_name: str
    content_digest: str
    keys: tuple


@dataclass(frozen=True)
class ShotImportPlan:
    time_unit: str
    resolution: tuple
    pixel_aspect: float
    static_camera_attributes: dict
    master: ShotCameraPlan
    shots: tuple
    approximations: tuple


@dataclass(frozen=True)
class CameraReadback:
    world_matrix: tuple
    attributes: dict
    resolution: tuple
    pixel_aspect: float


@dataclass(frozen=True)
class CheckpointReport:
    max_error_px: float
    display_frame: int
    shot_id: str
    checkpoint_id: str
    camera: str

    @property
    def warning(self):
        return self.max_error_px > CHECKPOINT_TOLERANCE_PX


def _invalid(path, rule):
    raise ShotPackageError(_INVALID, f"{path} {rule}")


def _field(obj, key, path, check, *args):
    label = f"{path}.{key}" if path else key
    if key not in obj:
        raise ShotPackageError(_MISSING, f"{label} is required")
    return check(obj[key], label, *args)


def _object(value, path):
    if not isinstance(value, dict):
        _invalid(path, "must be an object")
    return value


def _array(value, path):
    if not isinstance(value, list):
        _invalid(path, "must be an array")
    return value


def _text(value, path):
    if not isinstance(value, str) or not value or "\0" in value:
        _invalid(path, "must be a non-empty string without NUL characters")
    try:
        value.encode("utf-8")
    except UnicodeError:
        _invalid(path, "must contain valid Unicode")
    return value


def _digest(value, path):
    if not isinstance(value, str) or not re.fullmatch("[0-9a-f]{64}", value):
        _invalid(path, "must be a lowercase SHA-256 hex string")
    return value


def _exported_at(value, path):
    match = _EXPORTED_AT_PATTERN.fullmatch(value) if isinstance(value, str) else None
    if match is None:
        _invalid(path, "must be a UTC ISO 8601 timestamp")
    try:
        datetime(*map(int, match.groups()))
    except ValueError:
        _invalid(path, "must contain a valid UTC calendar date and time")


def _boolean(value, path):
    if not isinstance(value, bool):
        _invalid(path, "must be a boolean")
    return value


def _number(value, path):
    try:
        if type(value) in (int, float) and math.isfinite(value):
            return float(value)
    except OverflowError:
        pass
    _invalid(path, "must be a finite number")


def _positive(value, path):
    value = _number(value, path)
    if value <= 0:
        _invalid(path, "must be positive")
    return value


def _integer(value, path, minimum=-(2**31), maximum=2**31 - 1):
    number = _number(value, path)
    if not number.is_integer() or not minimum <= number <= maximum:
        _invalid(path, f"must be an integer in [{minimum}, {maximum}]")
    return int(number)


def _pair(value, path, first, second):
    obj = _object(value, path)
    return tuple(_field(obj, key, path, _integer, 1) for key in (first, second))


def _rate(value, path):
    return _pair(value, path, "numerator", "denominator")


def _resolution(value, path):
    return _pair(value, path, "width", "height")


def _range(value, path):
    obj = _object(value, path)
    start = _field(obj, "start_frame", path, _integer)
    end = _field(obj, "end_frame", path, _integer)
    if end < start:
        _invalid(path, "must have start_frame <= end_frame")
    return start, end


def _vector(value, path, axes="xyz"):
    obj = _object(value, path)
    return tuple(_field(obj, key, path, _number) for key in axes)


def _check_camera(value, path):
    obj = _object(value, path)
    if _field(obj, "projection_mode", path, _text) != "perspective":
        raise ShotPackageError(_ORTHOGRAPHIC, f"{path}.projection_mode must be perspective")
    for key in _VECTOR_FIELDS:
        _field(obj, key, path, _vector)
    for key in _POSITIVE_CAMERA_FIELDS:
        _field(obj, key, path, _positive)
    for key in _OFFSET_FIELDS:
        _field(obj, key, path, _number)
    constraint = _field(obj, "aspect_axis_constraint", path, _text)
    if constraint not in _AXIS_CONSTRAINTS:
        _invalid(f"{path}.aspect_axis_constraint", "must name a supported axis constraint")
    for key in ("constrain_aspect_ratio", "depth_of_field"):
        _field(obj, key, path, _boolean)
    _field(obj, "focus_method", path, _text)
    if _field(obj, "focus_distance_cm", path, _number) < 0:
        _invalid(f"{path}.focus_distance_cm", "must be nonnegative")
    far = _field(obj, "far_clip_cm", path, lambda value, label: (
        None if value is None else _positive(value, label)))
    if far is not None and far <= obj["near_clip_cm"]:
        _invalid(f"{path}.far_clip_cm", "must exceed near_clip_cm")


def _check_gate(value, path, resolution):
    obj = _object(value, path)
    output = _field(obj, "output_resolution", path, _pair, "x", "y")
    aperture = _field(obj, "aperture_resolution", path, _pair, "x", "y")
    pixel_aspect = _field(obj, "pixel_aspect_ratio", path, _positive)
    if output != resolution:
        _invalid(f"{path}.output_resolution", "must match source.output_resolution")
    if any(a > b for a, b in zip(aperture, resolution)):
        _invalid(f"{path}.aperture_resolution", "must fit inside the output")
    return pixel_aspect


def _check_checkpoints(value, path):
    checkpoints = _array(value, path)
    if len(checkpoints) != 5:
        _invalid(path, "must contain five checkpoints")
    identifiers = set()
    for index, entry in enumerate(checkpoints):
        label = f"{path}[{index}]"
        entry = _object(entry, label)
        identifier = _field(entry, "id", label, _text)
        if identifier in identifiers:
            _invalid(f"{label}.id", "duplicates a checkpoint")
        identifiers.add(identifier)
        _field(entry, "world_cm", label, _vector)
        ndc = _field(entry, "ndc", label, _vector, "xy")
        if any(abs(axis) > 1 for axis in ndc):
            _invalid(f"{label}.ndc", "must lie inside [-1, 1] on both axes")


def _scene(value, path):
    obj = _object(value, path)
    included = _field(obj, "included", path, _boolean)
    name = _field(obj, "fbx_file", path, lambda value, label: value)
    for key in ("object_count", "triangle_count"):
        count = _field(obj, key, path, _integer, 1 if included else 0, 2**53 - 1)
        if not included and count:
            _invalid(f"{path}.{key}", "must be zero when the scene is omitted")
    if name != (SCENE_FBX if included else None):
        _invalid(f"{path}.fbx_file", f"must be {SCENE_FBX!r} when included and null otherwise")
    return obj


def validate_shot_package(value):
    """Validate the v1 manifest, including its range coverage and fingerprints."""
    _object(value, "manifest")
    if value.get("schema") != SCHEMA:
        raise ShotPackageError(_SCHEMA_UNSUPPORTED, f"schema must be {SCHEMA!r}")
    source = _field(value, "source", "", _object)
    for key in ("sequence_name", "sequence_path"):
        _field(source, key, "source", _text)
    _field(source, "exported_at", "source", _exported_at)
    for key in ("ue_host_version", "plugin_version"):
        _field(source, key, "source", _text)
    _field(source, "display_rate", "source", _rate)
    _field(source, "tick_resolution", "source", _rate)
    start, end = _field(source, "playback_range", "source", _range)
    resolution = _field(source, "output_resolution", "source", _resolution)
    _field(source, "shots_digest", "source", _digest)

    shots = _field(value, "shots", "", _array)
    shot_ranges = {}
    for index, shot in enumerate(shots):
        path = f"shots[{index}]"
        shot = _object(shot, path)
        identifier = _field(shot, "shot_id", path, _text)
        if identifier in shot_ranges:
            raise ShotPackageError(_DUPLICATE, f"{path}.shot_id duplicates {identifier!r}")
        for key in ("display_name", "camera_name"):
            _field(shot, key, path, _text)
        bounds = _range(shot, path)
        ranges = _field(shot, "ranges", path, _array)
        declared = tuple(_range(entry, f"{path}.ranges[{i}]") for i, entry in enumerate(ranges))
        if not declared or (declared[0][0], declared[-1][1]) != bounds:
            _invalid(f"{path}.ranges", "must match the shot's start and end frames")
        _field(shot, "content_digest", path, _digest)
        shot_ranges[identifier] = declared

    frames = _field(value, "frames", "", _array)
    if len(frames) != end - start + 1:
        raise ShotPackageError(_FRAME_COVERAGE, "frames must cover the full playback range")
    actual_ranges = {identifier: [] for identifier in shot_ranges}
    pixel_aspect = None
    for index, frame in enumerate(frames):
        path = f"frames[{index}]"
        frame = _object(frame, path)
        number = _field(frame, "display_frame", path, _integer)
        identifier = _field(frame, "shot_id", path, _text)
        if number != start + index or identifier not in actual_ranges:
            raise ShotPackageError(
                _FRAME_COVERAGE, f"{path} must contain the next frame and a declared shot")
        ranges = actual_ranges[identifier]
        if ranges and ranges[-1][1] + 1 == number:
            ranges[-1] = (ranges[-1][0], number)
        else:
            ranges.append((number, number))
        _field(frame, "camera", path, _check_camera)
        aspect = _field(frame, "gate", path, _check_gate, resolution)
        if pixel_aspect is not None and pixel_aspect != aspect:
            _invalid(f"{path}.gate.pixel_aspect_ratio", "must be constant throughout the package")
        pixel_aspect = aspect
        _field(frame, "checkpoints", path, _check_checkpoints)
    for identifier, expected in shot_ranges.items():
        if tuple(actual_ranges[identifier]) != expected:
            _invalid("shots.ranges", f"do not match the contiguous frame runs of {identifier!r}")

    approximations = _field(value, "approximations", "", _array)
    for index, item in enumerate(approximations):
        _text(item, f"approximations[{index}]")
    scene = _field(value, "scene", "", _scene)
    expected_shots, expected_source = _content_digests(source, shots, frames)
    for shot in shots:
        if shot["content_digest"] != expected_shots[shot["shot_id"]]:
            _invalid("shots.content_digest", f"does not match {shot['shot_id']!r}")
    if source["shots_digest"] != expected_source:
        _invalid("source.shots_digest", "does not match the shots")
    return ShotPackage(source, tuple(shots), tuple(frames), tuple(approximations), scene)


def _content_digests(source, shots, frames):
    """Hash the documented v1 byte layout, independently of the JSON writer."""
    rate = source["display_rate"]
    resolution = source["output_resolution"]
    prefix = struct.pack("<4i", int(rate["numerator"]), int(rate["denominator"]),
                         int(resolution["width"]), int(resolution["height"]))

    def text(value):
        raw = value.encode("utf-8")
        return struct.pack("<I", len(raw)) + raw

    def doubles(values):
        return b"".join(struct.pack("<d", value or 0.0) for value in values)

    hashes = {}
    for shot in shots:
        digest = hashlib.sha256(prefix)
        digest.update(struct.pack("<I", len(shot["ranges"])))
        for span in shot["ranges"]:
            digest.update(struct.pack("<ii", int(span["start_frame"]), int(span["end_frame"])))
        hashes[shot["shot_id"]] = digest
    for frame in frames:
        digest = hashes[frame["shot_id"]]
        sample = frame["camera"]
        digest.update(struct.pack("<i", int(frame["display_frame"])))
        for key in _VECTOR_FIELDS:
            digest.update(doubles(sample[key][axis] for axis in "xyz"))
        digest.update(doubles(sample[key] for key in _POSITIVE_CAMERA_FIELDS + _OFFSET_FIELDS))
        digest.update(text(sample["aspect_axis_constraint"]))
        digest.update(bytes((sample["constrain_aspect_ratio"],)))
        digest.update(text(sample["focus_method"]))
        digest.update(doubles((sample["focus_distance_cm"],)))
        digest.update(bytes((sample["depth_of_field"], sample["far_clip_cm"] is not None)))
        if sample["far_clip_cm"] is not None:
            digest.update(doubles((sample["far_clip_cm"],)))
        gate = frame["gate"]
        aperture = gate["aperture_resolution"]
        digest.update(struct.pack("<ii", int(aperture["x"]), int(aperture["y"])))
        digest.update(doubles((gate["pixel_aspect_ratio"],)))
    per_shot = {key: digest.hexdigest() for key, digest in hashes.items()}
    root = hashlib.sha256()
    for key in sorted(per_shot, key=lambda item: item.encode("utf-8")):
        root.update(text(key))
        root.update(bytes.fromhex(per_shot[key]))
    return per_shot, root.hexdigest()


def _reject_json_constant(value):
    _invalid(MANIFEST, f"contains an invalid JSON constant ({value})")


def validate_camera_manifest(manifest, sequence_path):
    """Validate a camera-only wire response entirely in memory."""
    try:
        package = validate_shot_package(json.loads(manifest, parse_constant=_reject_json_constant))
    except ShotPackageError:
        raise
    except (ValueError, OverflowError, RecursionError) as error:
        raise ShotPackageError(_INVALID, f"cannot read camera manifest: {error}") from error
    if package.scene["included"]:
        _invalid("scene.included", "a camera update cannot include a scene")
    if package.source["sequence_path"] != sequence_path:
        _invalid("source.sequence_path", "does not match the requested sequence")
    return package


def load_and_validate_shot_package(package_or_json_path):
    """Open the manifest from its directory or from the fixed manifest filename."""
    manifest = Path(package_or_json_path)
    if manifest.is_dir():
        manifest /= MANIFEST
    if manifest.name != MANIFEST:
        _invalid("manifest", f"must be named {MANIFEST!r}")
    try:
        package = validate_shot_package(json.loads(
            manifest.read_text(encoding="utf-8"), parse_constant=_reject_json_constant))
    except (OSError, UnicodeError, json.JSONDecodeError, RecursionError) as error:
        raise ShotPackageError(_INVALID, f"cannot read {manifest.name}: {error}") from error
    if not package.scene["included"]:
        return package
    scene_path = manifest.with_name(SCENE_FBX)
    try:
        if scene_path.is_symlink() or not scene_path.is_file() or scene_path.stat().st_size == 0:
            _invalid("scene.fbx", "must be a non-empty file in the package directory")
    except OSError as error:
        raise ShotPackageError(_INVALID, f"cannot read scene.fbx: {error}") from error
    return ShotPackage(package.source, package.shots, package.frames,
                       package.approximations, package.scene, scene_path)


def resolve_maya_time_unit(display_rate):
    """Use an exact rational match with time units Maya 2024 can represent."""
    rate = Fraction(*_rate(display_rate, "display_rate"))
    if rate in _MAYA_TIME_UNITS:
        return _MAYA_TIME_UNITS[rate]
    if rate in _MAYA_INTEGER_RATES:
        return f"{rate.numerator}fps"
    raise ShotPackageError("SHOT_IMPORT_UNSUPPORTED_FPS", f"Maya cannot represent {rate} fps")


def _maya_camera_base(display_name):
    decomposed = unicodedata.normalize("NFKD", display_name)
    name = "".join(ch for ch in decomposed if not unicodedata.combining(ch))
    name = re.sub(r"[^a-zA-Z0-9_]+", "_", name).strip("_") or "Shot"
    return f"Shot_{name}" if name[0].isdigit() else name


def _camera_names(shots):
    bases = [_maya_camera_base(shot["display_name"]) for shot in shots]
    counts = Counter(bases)
    occupied = set(_RESERVED_NAMES).union(bases)
    next_suffix = Counter()
    names = {}
    for shot, base in zip(shots, bases):
        candidate = base
        if counts[base] > 1 or base in _RESERVED_NAMES:
            while candidate in occupied:
                next_suffix[base] += 1
                candidate = f"{base}_{next_suffix[base]:02d}"
            occupied.add(candidate)
        names[shot["shot_id"]] = candidate
    return names


def _film_fit(sample, device_aspect):
    aspect = float(sample["rendered_aspect_ratio"])
    if sample["constrain_aspect_ratio"]:
        return camera.FILM_FIT_HORIZONTAL if aspect >= device_aspect else camera.FILM_FIT_VERTICAL
    constraint = sample["aspect_axis_constraint"]
    if constraint == "MaintainXFOV":
        return camera.FILM_FIT_HORIZONTAL
    if constraint == "MaintainYFOV":
        return camera.FILM_FIT_VERTICAL
    # MaintainMajorAxisFOV uses the vertical axis for a square output.
    return camera.FILM_FIT_HORIZONTAL if aspect > 1.0 else camera.FILM_FIT_VERTICAL


def _camera_attributes(sample, device_aspect):
    """Map a validated frame to the optical keys written by the Maya importer."""
    aperture = camera.film_aperture_inches(sample["sensor_width_mm"], sample["sensor_height_mm"])
    offsets = camera.film_offset_inches(
        sample["sensor_horizontal_offset_mm"], sample["sensor_vertical_offset_mm"])
    far = sample["far_clip_cm"]
    return {
        "focalLength": float(sample["focal_length_mm"]),
        "horizontalFilmAperture": aperture[0],
        "verticalFilmAperture": aperture[1],
        "horizontalFilmOffset": offsets[0],
        "verticalFilmOffset": offsets[1],
        "filmFit": _film_fit(sample, device_aspect),
        "lensSqueezeRatio": float(sample["squeeze_factor"]),
        "nearClipPlane": float(sample["near_clip_cm"]),
        "farClipPlane": camera.DEFAULT_FAR_CLIP_CM if far is None else float(far),
        "fStop": float(sample["f_stop"]),
        # Maya requires a positive optical distance even when UE focus is off.
        "focusDistance": float(sample["focus_distance_cm"]) or 1.0,
        "displayFilmGate": sample["constrain_aspect_ratio"],
    }


def build_import_plan(package, *, up_axis="y"):
    """Generate keys on the exact display frames and mark all intervening cuts."""
    time_unit = resolve_maya_time_unit(package.source["display_rate"])
    resolution = _resolution(package.source["output_resolution"], "source.output_resolution")
    pixel_aspect = package.frames[0]["gate"]["pixel_aspect_ratio"]
    device_aspect = resolution[0] * pixel_aspect / resolution[1]
    names = _camera_names(package.shots)
    per_shot = {shot["shot_id"]: [] for shot in package.shots}
    master = []
    approximations = dict.fromkeys(_BASE_APPROXIMATIONS + package.approximations)
    for index, frame in enumerate(package.frames):
        identifier = frame["shot_id"]
        sample = frame["camera"]
        location, right, up, forward = (
            tuple(sample[field][axis] for axis in "xyz") for field in _VECTOR_FIELDS)
        matrix = camera.ue_basis_to_maya_matrix(right, up, forward, location, up_axis=up_axis)
        attributes = _camera_attributes(sample, device_aspect)
        if sample["constrain_aspect_ratio"]:
            aperture = frame["gate"]["aperture_resolution"]
            if (aperture["x"], aperture["y"]) != resolution:
                approximations["constrained_letterbox"] = None
        if sample["far_clip_cm"] is None:
            approximations["far_clip_default"] = None
        cut = index + 1 < len(package.frames) and package.frames[index + 1]["shot_id"] != identifier
        number = int(frame["display_frame"])
        shot_keys = per_shot[identifier]
        rotation = camera.maya_xyz_euler_degrees(
            matrix, _key_rotation(shot_keys[-1]) if shot_keys else None)
        attributes.update(zip(("translateX", "translateY", "translateZ"), matrix[12:15]))
        attributes.update(zip(("rotateX", "rotateY", "rotateZ"), rotation))
        key = CameraKey(number, matrix, attributes, "step" if cut else "linear")
        shot_keys.append(key)
        master.append(key)
    shots = tuple(ShotCameraPlan(shot["shot_id"], names[shot["shot_id"]], shot["display_name"],
                                 shot["content_digest"], tuple(per_shot[shot["shot_id"]]))
                  for shot in package.shots)
    master_plan = ShotCameraPlan("", MASTER_CAMERA, MASTER_CAMERA,
                                 package.source["shots_digest"], tuple(master))
    setup = {"displayResolution": True, "displayGateMask": True, "depthOfField": False}
    return ShotImportPlan(time_unit, resolution, pixel_aspect, setup, master_plan, shots,
                          tuple(approximations))


def _key_rotation(key):
    return tuple(key.attributes[attr] for attr in ("rotateX", "rotateY", "rotateZ"))


def compare_checkpoint_projections(package, project_frame):
    """Measure both projected cameras against the same Unreal output canvas."""
    width, height = _resolution(package.source["output_resolution"], "source.output_resolution")
    worst = None
    for frame in package.frames:
        number, shot_id = frame["display_frame"], frame["shot_id"]
        checkpoints = frame["checkpoints"]
        for kind, projected in project_frame(number, shot_id, checkpoints):
            for checkpoint, actual in zip(checkpoints, projected):
                expected = checkpoint["ndc"]
                error = (math.inf if actual is None else
                         math.hypot(0.5 * width * (actual[0] - expected["x"]),
                                    0.5 * height * (actual[1] - expected["y"])))
                if not math.isfinite(error):
                    error = math.inf
                if worst is None or error > worst.max_error_px:
                    worst = CheckpointReport(error, number, shot_id, checkpoint["id"], kind)
    return worst


def evaluate_checkpoint_errors(master_readback, shot_readbacks, package):
    """Compare camera values using the pure projection for callers without Maya."""
    def project(point, readback):
        attributes = readback.attributes
        device_pixels = (readback.resolution[0] * readback.pixel_aspect,
                         readback.resolution[1])
        try:
            return camera.project_point_ndc(
                camera.ue_to_maya_point(*_vector(point["world_cm"], "world_cm")),
                readback.world_matrix, attributes["focalLength"],
                (attributes["horizontalFilmAperture"], attributes["verticalFilmAperture"]),
                attributes["filmFit"], device_pixels,
                (attributes["horizontalFilmOffset"], attributes["verticalFilmOffset"]),
                attributes["lensSqueezeRatio"])
        except (ValueError, ZeroDivisionError):
            return None

    def project_frame(number, shot_id, checkpoints):
        for kind, readback in (("master", master_readback[number]),
                               ("shot", shot_readbacks[shot_id][number])):
            yield kind, (project(point, readback) for point in checkpoints)

    return compare_checkpoint_projections(package, project_frame)
