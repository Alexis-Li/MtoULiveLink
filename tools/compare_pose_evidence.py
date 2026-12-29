# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Check Maya and Unreal pose records within and between two runs."""

import argparse
import hashlib
import json
import math
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "maya/MtoULiveLink/scripts"))
from mtou_livelink import pose_wire


POSITION_CM = 0.01
ROTATION_DEGREES = 0.05
MORPH_WEIGHT = 0.0001
# The archived run saved derived bind-local values. Normalizing Maya's
# homogeneous-column residue before conversion can move their last few bits.
LEGACY_BIND_ROUNDOFF = 1e-12
UE_RECORDS = {"ue-run.json", "ue-cache.json"}
MAYA_RECORDS = {"maya-command.json", "maya-driver-fixture.json", "maya-final.json",
                "maya-result.json", "maya-cache.json"}


def load(path):
    with path.open(encoding="utf-8-sig") as handle:
        return json.load(handle)


def require(condition, context, message):
    if not condition:
        raise ValueError(f"{context}: {message}")


def index_components(rows, context):
    parts = {}
    for row in rows:
        key = row["role"], row.get("part_index", -1)
        require(row["role"] != "part" or key[1] >= 0, context, "part index is missing")
        require(key not in parts, context, "display component identity is duplicated")
        parts[key] = row
    require(parts, context, "there are no display components")
    return parts


def angle_difference(left, right):
    left_norm, right_norm = math.hypot(*left), math.hypot(*right)
    if left_norm == 0 or right_norm == 0:
        raise ValueError("display returned a zero quaternion")
    if left == right:
        return 0.0
    dot = sum(a / left_norm * (b / right_norm) for a, b in zip(left, right))
    return math.degrees(2 * math.acos(min(1.0, abs(dot))))


def compare_component(old, new, maxima, context, target=None):
    keys = ("role", "visible", "registered", "hidden_in_game", "lod", "forced_lod",
            "render_lods")
    for key in keys:
        require(old.get(key) == new.get(key), context, f"{key} differs")
    # The generated mesh has a transient name. Its role, skeleton and render
    # sections supply the comparable identity instead.
    if not old["mesh"].startswith("/Engine/Transient."):
        require(old["mesh"] == new["mesh"], context, "mesh input differs")
    require((old["pose_source"] == old["name"]) == (new["pose_source"] == new["name"]),
            context, "pose following changed")
    require(old["registered"], context, "the component is unregistered")
    require(len(old["bones"]) == len(new["bones"]), context, "bone row count differs")
    require(old["morphs"].keys() == new["morphs"].keys(), context, "Morph names differ")
    require(0 <= old["lod"] < len(old["render_lods"]), context, "display LOD is missing")
    required = set(old["render_lods"][old["lod"]]["required_bones"])
    require(required and min(required) >= 0 and max(required) < len(old["bones"]),
            context, "display LOD does not identify its full required bone set")
    for index, (before, after) in enumerate(zip(old["bones"], new["bones"])):
        label = f"{context}/bone {index}"
        require((before["name"], before["parent"]) == (after["name"], after["parent"]),
                label, "bone name or parent differs")
        for space in ("component", "world"):
            left, right = before[space], after[space]
            require(len(left) == len(right) == 10 and all(map(math.isfinite, left + right)),
                    label, "missing or invalid transform values")
            if index in required:
                maxima[f"{space}_cm"] = max(maxima[f"{space}_cm"], math.dist(left[:3], right[:3]))
                maxima[f"{space}_degrees"] = max(maxima[f"{space}_degrees"],
                                                  angle_difference(left[3:7], right[3:7]))
                maxima["scale"] = max(maxima["scale"], max(abs(a - b) for a, b in
                                                           zip(left[7:], right[7:])))
                maxima["scale_sign_differences"] += sum(
                    (a < 0) != (b < 0) for a, b in zip(left[7:], right[7:]))
                maxima["zeroed_scale_axes"] += sum(
                    a != 0 and b == 0 for a, b in zip(left[7:], right[7:]))
    active = 0
    for name, weight in old["morphs"].items():
        candidate = new["morphs"][name]
        require(math.isfinite(weight) and math.isfinite(candidate), context, "invalid Morph weight")
        maxima["morph"] = max(maxima["morph"], abs(weight - candidate))
        if min(abs(weight), abs(candidate)) > MORPH_WEIGHT:
            active += 1
    if target:
        counts = maxima["active_morph_rows"]
        counts[target] = counts.get(target, 0) + (active if old.get("visible") else 0)
    maxima["required_bone_rows"] += len(required)
    maxima["all_bone_rows"] += len(old["bones"])
    maxima["morph_rows"] += len(old["morphs"])


def binary_pose(directory, record, kind, context):
    filename = record["file"]
    require(Path(filename).name == filename and filename.endswith(".m2up"), context,
            "binary pose filename is invalid")
    payload = (directory / filename).read_bytes()
    require(len(payload) == record["payload_bytes"]
            and hashlib.sha256(payload).hexdigest() == record["payload_sha256"], context,
            "saved binary payload size or digest differs")
    pose = pose_wire.decode_pose_payload(payload)
    require(pose.kind == kind and len(pose.objects) == len(record["objects"])
            and pose.metadata == record["metadata"], context, "binary pose metadata differs")
    for field in ("kind", "session_id", "set_revision", "space_revision", "maya_frame", "scene_fps"):
        require(getattr(pose, field) == record[field], context, f"binary pose {field} differs")
    for row, saved in zip(pose.objects, record["objects"]):
        matrices, curves = pose_wire.pose_values(row)
        require((row.slot, row.snapshot_revision, list(map(list, matrices)), list(curves)) == (
            saved["slot"], saved["snapshot_revision"], saved["world_matrices"], saved["curves"]),
                context, "binary pose object data differs")
    records_offset = 40 + struct.unpack_from("<I", payload, 20)[0]
    digest = hashlib.sha256(payload[8:20] + payload[records_offset:]).hexdigest()
    require(digest == record["content_sha256"], context, "binary pose content identity differs")
    return pose


def float32(values):
    return [struct.unpack("<f", struct.pack("<f", value))[0] for value in values]


def cache_sources(directory, names):
    prefix = "ue-cache-source-"
    cache_names = {name for name in names if name.startswith(prefix)}
    paths = [directory / name for name in ("maya-cache.json", "ue-cache.json")]
    if not cache_names and not any(path.exists() for path in paths):
        return {}
    maya, installed = map(load, paths)
    capture, wire = maya["cache"], maya["wire"]
    begin, sizes, samples = wire["begin"], wire["payload_sizes"], wire["samples"]
    first, last = capture["capture_range"]
    count = last - first + 1
    require(count > 0 and wire["end"] is True and capture["completed"] is True
            and capture["frame_count"] == begin["frame_count"] == installed["cache_frame_count"]
            == len(sizes) == count and (first, last) == (begin["start_frame"], begin["end_frame"])
            and capture["scene_fps"] == begin["fps"] and sum(sizes) == begin["payload_size"],
            directory, "cache capture, upload or installation metadata disagrees")
    indices = {0, (count - 1) // 2, count - 1}
    require(samples.keys() == {str(index) for index in indices}
            and cache_names == {f"{prefix}{first + index}.json" for index in indices},
            directory, "cache first, middle or last display/source sample is missing or unexpected")
    result = {}
    for index in indices:
        sample = samples[str(index)]
        name = f"{prefix}{first + index}.json"
        if "kind" in sample:
            pose = binary_pose(directory, sample, pose_wire.CACHE, name)
            require(pose.metadata == {"upload_id": begin["upload_id"], "index": index}
                    and (pose.maya_frame, pose.scene_fps) == (first + index, begin["fps"])
                    and len(pose.objects) == 1 and pose.objects[0].slot == 0
                    and pose.objects[0].snapshot_revision == begin["revision"]
                    and sizes[index] == sample["payload_bytes"], name, "cache pose disagrees with upload")
            row, = sample["objects"]
            require(len(sample["legacy_local"]) == len(row["world_matrices"]), name,
                    "archived pose projection is incomplete")
            matrices, transforms, curves = row["world_matrices"], sample["legacy_local"], row["curves"]
        else:
            require(sample["index"] == index and sample["type"] == "cache_frame"
                    and sample["transforms"] and isinstance(sample["curves"], list),
                    name, "archived cache source sample is malformed")
            matrices, transforms, curves = None, sample["transforms"], sample["curves"]
        result[name] = {"time": (first + index, count, begin["fps"]), "matrices": matrices,
                        "transforms": transforms, "curves": curves}
    return result


def display_samples(directory):
    names = {path.name for path in directory.glob("ue-*.json")} - UE_RECORDS
    for path in directory.glob("maya-*.json"):
        if path.name not in MAYA_RECORDS:
            name = "ue-" + path.name.removeprefix("maya-")
            require(name in names, directory, f"display sample {name} is missing")
    summary = directory / "ue-run.json"
    if summary.is_file():
        expected = load(summary).get("pose_display_samples")
        if expected is not None:
            require(len(expected) == len(names) and set(expected) == names, directory,
                    "run summary and display sample filenames disagree")
    return names, cache_sources(directory, names)


def compare_runs(reference, candidate, require_active_morph=()):
    old_names, old_cache = display_samples(reference)
    new_names, new_cache = display_samples(candidate)
    require(old_names and old_names == new_names, "frames", "display sample filenames differ")
    maxima = dict(component_cm=0.0, world_cm=0.0, component_degrees=0.0,
                  world_degrees=0.0, scale=0.0, morph=0.0,
                  scale_sign_differences=0, zeroed_scale_axes=0,
                  required_bone_rows=0, all_bone_rows=0, morph_rows=0, active_morph_rows={}, display_samples=0,
                  cache_raw_matrix_samples=0, cache_legacy_projection_samples=0)
    for name in sorted(old_names):
        old, new = load(reference / name), load(candidate / name)
        require(old["frame"] == new["frame"], name, "display time differs")
        require(("display" in old) == ("display" in new), name, "display record kind differs")
        if "display" in old:
            require(name not in old_cache, name, "cache display has no object set")
            compare_component(old["display"], new["display"], maxima, name)
            maxima["display_samples"] += 1
            continue
        require(old["objects"] and old["objects"].keys() == new["objects"].keys(), name,
                "display object set differs")
        if name in old_cache:
            cached_old, cached_new = old_cache[name], new_cache[name]
            require(cached_old["time"] == cached_new["time"], name, "cache source time differs")
            if cached_old["matrices"] is not None and cached_new["matrices"] is not None:
                require(cached_old["matrices"] == cached_new["matrices"], name, "cache source matrix differs")
                maxima["cache_raw_matrix_samples"] += 1
            else:
                require(cached_old["transforms"] == cached_new["transforms"], name,
                        "cache source archived transform differs")
                maxima["cache_legacy_projection_samples"] += 1
            old_curves, new_curves = cached_old["curves"], cached_new["curves"]
            if (cached_old["matrices"] is None) != (cached_new["matrices"] is None):
                old_curves, new_curves = float32(old_curves), float32(new_curves)
            require(old_curves == new_curves, name, "cache source curves differ")
            require(old["objects"].keys() == {"character"}, name, "cache display object set differs")
            for row in (old, new):
                require((row["frame"], row["cache_frame_count"]) == cached_old["time"][:2]
                        and row["cache_source_frame"] == row["frame"],
                        name, "cache displayed time or installed count disagrees with its source")
        else:
            maya_name = name.replace("ue-", "maya-", 1).replace("world-moved-", "world-", 1)
            before, after = load(reference / maya_name), load(candidate / maya_name)
            compare_sources(before, after, old["objects"], name)
            check_source_wire(reference, before, old, name)
            check_source_wire(candidate, after, new, name)
        for key, before in old["objects"].items():
            after = new["objects"][key]
            label = f"{name}/{key}"
            for field in ("actor_world", "space", "display_target", "binding", "driver_mesh"):
                require(before.get(field) == after.get(field), label, f"{field} differs")
            former = index_components(before["components"], label)
            latter = index_components(after["components"], label)
            require(former.keys() == latter.keys(), label, "display component list differs")
            for component, value in former.items():
                role, index = component
                target = f"{key}/{role}" + (f"/{index}" if role == "part" else "")
                compare_component(value, latter[component], maxima, label, target)
        maxima["display_samples"] += 1
    for target in require_active_morph:
        require(maxima["active_morph_rows"].get(target), target,
                "no matching active Morph on this visible component in both runs")
    return maxima


def same_frame(a, b):
    return abs(a - b) <= 1e-4


def realtime_delivery(source, display, pose, context):
    requested, delivered = source["realtime_pose"], source["realtime_delivery"]
    applied = display["realtime"]
    reuse = requested["reuse"]
    require(display["mode"] == "realtime" and not pose.metadata and type(reuse) is bool
            and isinstance(applied["generation"], str) and applied["generation"].startswith(f"{pose.session_id}/")
            and requested["sha256"] == applied["sha256"] == delivered["sha256"]
            and same_frame(requested["frame"], source["frame"])
            and (reuse or same_frame(requested["frame"], pose.maya_frame))
            and same_frame(applied["applied_maya_frame"], pose.maya_frame),
            context, "realtime request and displayed pose disagree")
    require(delivered["sent"] > 0 and (applied["generation"] == applied["prior_generation"]) == reuse
            and requested["sent_before"] == applied["sent_before"]
            and delivered["sent"] == requested["sent_before"] + (not reuse)
            and delivered["sent"] == applied["sent"] == applied["parsed"]
            == applied["retargeted"] == applied["applied_to_all_components"],
            context, "realtime send and component application counts disagree")
    return delivered


def check_source_wire(directory, source, display, name):
    context = f"{directory}/{name}"
    # Archived Unreal-led linkage mapped sequence time onto a different Maya range.
    if not (name.startswith("ue-linkage-") and display.get("mode") == "linkage"):
        require(same_frame(source["frame"], display["frame"]), context,
                "display time disagrees with its Maya source frame")
    record = source.get("wire", {}).get("frame", {})
    realtime = ("realtime_pose" in source or "realtime_delivery" in source
                or "realtime" in display or display.get("mode") == "realtime")
    sequence = "sequence_sample" in display or display.get("mode") == "sequence"
    if "kind" not in record:
        # Archived realtime runs used JSON frames and did not capture raw bind inputs.
        binary = ("bind_world_inputs" in source["objects"]["character"]
                  or "payload_sha256" in source.get("realtime_delivery", {}) or "payload_sha256" in record)
        require(not sequence and not (realtime and binary), context, "missing binary pose record")
        return
    pose = binary_pose(directory, record, pose_wire.REALTIME, context)
    # GUI workflows can also record the last live packet during cached playback.
    # Only the reference scenarios request a specific packet for every stop.
    if not (realtime or sequence):
        if "applied_maya_frame" in display:
            require(same_frame(display["applied_maya_frame"], pose.maya_frame),
                    context, "applied Maya frame differs from the packet")
        return
    require(realtime != sequence, context, "conflicting realtime and sequence records")
    if realtime:
        delivered = realtime_delivery(source, display, pose, context)
    else:
        sample = display["sequence_sample"]
        delivered = sample["delivery"]
        require(display["mode"] == "sequence" and "mode_revision" in pose.metadata
                and display["mode_revision"] == delivered["mode_revision"] == pose.metadata["mode_revision"]
                and sample["session"] == pose.session_id and sample["objects"] == len(pose.objects)
                and sample["applied"] > 0 and delivered["sent"] > 0
                and same_frame(sample["root_frame"], sample["maya_frame"])
                and same_frame(sample["maya_frame"], pose.maya_frame)
                and same_frame(source["frame"], pose.maya_frame),
                context, "sequence delivery and display disagree")
    require(delivered["sha256"] == record["content_sha256"]
            and delivered["payload_sha256"] == record["payload_sha256"]
            and same_frame(delivered["frame"], pose.maya_frame),
            context, "delivery differs from the saved packet")
    objects = source["objects"]
    names = ("character", "secondary")[:len(pose.objects)]
    require(objects.keys() == set(names), context, "packet object set differs from the Maya source")
    for slot, row in enumerate(record["objects"]):
        require(row["slot"] == slot, context, "incorrect packet object slot")
        obj = objects[names[slot]]
        require((row["snapshot_revision"], row["world_matrices"], row["curves"]) == (
            obj["revision"], obj["world_matrices"], obj["sampled_curves_f32"]),
                context, "payload differs from the evaluated Maya source")


def compare_sources(old, new, displayed_objects, context):
    require((old["frame"], old["fps"], old["objects"].keys()) ==
            (new["frame"], new["fps"], new["objects"].keys()),
            context, "source frame, rate or object set differs")
    require(old["objects"].keys() == displayed_objects.keys(), context,
            "display object set differs from the source")
    for key, source in old["objects"].items():
        candidate = new["objects"][key]
        for obj in (source, candidate):
            for field, width in (("legacy_bind_local", 10), ("world_matrices", 16)):
                values = obj[field]
                require(len(values) == len(obj["bones"]) and values
                        and all(len(row) == width and all(map(math.isfinite, row)) for row in values),
                        context, f"source {field} is incomplete or invalid for {key}")
            if "bind_world_inputs" in obj:
                inputs = obj["bind_world_inputs"]
                require(len(inputs) == len(obj["bones"]) and all(
                    world is not None and all(len(matrix) == 16 and all(map(math.isfinite, matrix))
                                              for matrix in (world, parent) if matrix is not None)
                    for world, parent in inputs), context, f"raw bind matrices are invalid for {key}")
                require(obj["sampled_curves_f32"] == float32(obj["curves"]), context,
                        f"native and original curve values differ for {key}")
        raw_bind_before = "bind_world_inputs" in source
        raw_bind_after = "bind_world_inputs" in candidate
        if raw_bind_before and raw_bind_after:
            require(source["bind_world_inputs"] == candidate["bind_world_inputs"], context,
                    f"source raw bind matrices differ for {key}")
        old_bind, new_bind = source["legacy_bind_local"], candidate["legacy_bind_local"]
        bind_matches = old_bind == new_bind
        if raw_bind_before != raw_bind_after:
            bind_matches = all(abs(left - right) <= LEGACY_BIND_ROUNDOFF
                               for before, after in zip(old_bind, new_bind, strict=True)
                               for left, right in zip(before, after))
        require(bind_matches, context, f"source legacy_bind_local differs for {key}")
        for field in ("root", "mesh_paths", "bones", "world_matrices", "curve_names", "curves"):
            require(source[field] == candidate[field], context,
                    f"source {field} differs for {key}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--require-active-morph", action="append", default=[], metavar="COMPONENT",
                        help="Require matching active Morph weights, e.g. character/part/0. Repeat per component.")
    args = parser.parse_args()
    try:
        maxima = compare_runs(args.reference, args.candidate, args.require_active_morph)
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(maxima, indent=2))
    return int(max(maxima["component_cm"], maxima["world_cm"]) > POSITION_CM
               or max(maxima["component_degrees"], maxima["world_degrees"]) > ROTATION_DEGREES
               or maxima["morph"] > MORPH_WEIGHT
               or maxima["scale_sign_differences"] > 0 or maxima["zeroed_scale_axes"] > 0)


if __name__ == "__main__":
    raise SystemExit(main())
