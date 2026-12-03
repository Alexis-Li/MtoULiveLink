# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Compare paired AC-03 exports from the old and replacement display paths."""

import argparse
import json
import math
from pathlib import Path


POSITION_CM = 0.01
ROTATION_DEGREES = 0.05
MORPH_WEIGHT = 0.0001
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


def compare_component(old, new, maxima, context):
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
    for name, weight in old["morphs"].items():
        candidate = new["morphs"][name]
        require(math.isfinite(weight) and math.isfinite(candidate), context, "invalid Morph weight")
        maxima["morph"] = max(maxima["morph"], abs(weight - candidate))
    maxima["required_bone_rows"] += len(required)
    maxima["all_bone_rows"] += len(old["bones"])
    maxima["morph_rows"] += len(old["morphs"])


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
        require(sample["index"] == index and sample["type"] == "cache_frame"
                and sample["transforms"] and isinstance(sample["curves"], list),
                name, "cache source sample is malformed")
        result[name] = (first + index, count, begin["fps"], sample["transforms"], sample["curves"])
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


def compare_runs(reference, candidate):
    old_names, old_cache = display_samples(reference)
    new_names, new_cache = display_samples(candidate)
    require(old_names and old_names == new_names, "frames", "display sample filenames differ")
    maxima = dict(component_cm=0.0, world_cm=0.0, component_degrees=0.0,
                  world_degrees=0.0, scale=0.0, morph=0.0,
                  scale_sign_differences=0, zeroed_scale_axes=0,
                  required_bone_rows=0, all_bone_rows=0, morph_rows=0, display_samples=0)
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
            require(old_cache[name] == new_cache[name], name, "cache source input differs")
            require(old["objects"].keys() == {"character"}, name, "cache display object set differs")
            for row in (old, new):
                require((row["frame"], row["cache_frame_count"]) == old_cache[name][:2]
                        and row["cache_source_frame"] == row["frame"],
                        name, "cache displayed time or installed count disagrees with its source")
        else:
            maya_name = name.replace("ue-", "maya-", 1).replace("world-moved-", "world-", 1)
            compare_sources(load(reference / maya_name), load(candidate / maya_name), old["objects"], name)
        for key, before in old["objects"].items():
            after = new["objects"][key]
            label = f"{name}/{key}"
            for field in ("actor_world", "space", "display_target", "binding", "driver_mesh"):
                require(before.get(field) == after.get(field), label, f"{field} differs")
            former = index_components(before["components"], label)
            latter = index_components(after["components"], label)
            require(former.keys() == latter.keys(), label, "display component list differs")
            for component, value in former.items():
                compare_component(value, latter[component], maxima, label)
        maxima["display_samples"] += 1
    return maxima


def compare_sources(old, new, displayed_objects, context):
    require((old["frame"], old["fps"], old["objects"].keys()) ==
            (new["frame"], new["fps"], new["objects"].keys()),
            context, "source frame, rate or object set differs")
    require(old["objects"].keys() == displayed_objects.keys(), context,
            "display object set differs from the source")
    for key, source in old["objects"].items():
        bind = source["legacy_bind_local"]
        require(len(bind) == len(source["bones"]) and bind
                and all(len(row) == 10 and all(map(math.isfinite, row)) for row in bind),
                context, f"source legacy_bind_local is incomplete or invalid for {key}")
        for field in ("root", "mesh_paths", "bones", "world_matrices", "legacy_bind_local",
                      "curve_names", "curves"):
            require(source[field] == new["objects"][key][field], context,
                    f"source {field} differs for {key}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    try:
        maxima = compare_runs(args.reference, args.candidate)
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(maxima, indent=2))
    return int(max(maxima["component_cm"], maxima["world_cm"]) > POSITION_CM
               or max(maxima["component_degrees"], maxima["world_degrees"]) > ROTATION_DEGREES
               or maxima["morph"] > MORPH_WEIGHT
               or maxima["scale_sign_differences"] > 0 or maxima["zeroed_scale_axes"] > 0)


if __name__ == "__main__":
    raise SystemExit(main())
