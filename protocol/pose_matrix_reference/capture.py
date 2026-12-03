# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Capture the previous Maya sender's local transforms under Maya 2024 mayapy."""

import argparse
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
BASELINE = "08a050d1f7065d960201de77657ff2c19d56bdc2"
SCRIPTS = Path("maya/MtoULiveLink/scripts")


def create_node(cmds, name, parent="", *, kind="joint", **attributes):
    if parent:
        cmds.createNode(kind, name=name, parent=parent)
    else:
        cmds.createNode(kind, name=name)
    path = f"{parent}|{name}"
    if kind == "joint":
        cmds.setAttr(f"{path}.segmentScaleCompensate", False)
    for attribute, value in attributes.items():
        plug = f"{path}.{attribute}"
        if isinstance(value, tuple):
            cmds.setAttr(plug, *value, type="double3")
        else:
            cmds.setAttr(plug, value)
    return path


def capture_case(cmds, om, scene, case_id, root, new_error=None):
    bones = scene.build_hierarchy(root, scene.maya_children, allow_duplicates=True)
    for bone in bones:
        bone["dag_path"] = scene.dag_path(bone["path"])
    worlds = scene.read_world_matrices({"bones": bones})
    # The old sender calls sample_matrix and space.convert_transform here.
    old_trs = scene.convert_pose_matrices({"bones": bones}, worlds)
    if new_error and not worlds[new_error["parent_index"]].isSingular():
        raise ValueError("singular fixture must have a non-invertible parent in Maya")
    result = {
        "id": case_id,
        "display_unit": cmds.currentUnit(query=True, linear=True),
        "root_translation_in_display_units": cmds.xform(
            root, query=True, worldSpace=True, translation=True
        ),
        "bones": [],
    }
    if new_error:
        result["new_error"] = new_error
    for bone, world, trs in zip(bones, worlds, old_trs):
        parent = bone["parent"]
        local = world if parent == -1 else world * worlds[parent].inverse()
        result["bones"].append({
            "name": bone["name"],
            "path": bone["path"],
            "kind": cmds.nodeType(bone["path"]),
            "parent": parent,
            "world": list(world),
            "legacy_ue_local": trs,
            "legacy_maya_local_shear": om.MTransformationMatrix(local).shear(om.MSpace.kTransform),
        })
    return result


def capture(cmds, om, scene):
    def new_scene():
        cmds.file(new=True, force=True)
        cmds.currentUnit(linear="cm", angle="deg")

    def node(*args, **attributes):
        return create_node(cmds, *args, **attributes)

    def case(case_id, root, new_error=None):
        return capture_case(cmds, om, scene, case_id, root, new_error)

    new_scene()
    placement = node("unpublishedPlacement", kind="transform",
                     translate=(60, -20, 35), rotate=(13, -14, 17))
    root = node("ordinary", placement, translate=(125.45, -73.5, 82.125), rotate=(28, -9, 57))
    node("child", root, translate=(5.5, 12.0, -2.25), rotate=(20, 42, 9),
         jointOrient=(15, -35, -19), rotateOrder=4)
    cases = [case("ordinary_cm", root)]
    # Change the real UI unit on the same scene, with all plugs left untouched.
    cmds.currentUnit(linear="m")
    cases.append(case("ordinary_m", root))
    cmds.currentUnit(linear="in")
    cases.append(case("ordinary_in", root))

    new_scene()
    root = node("scaledRoot", translate=(1e9, -2e9, 3e9), rotate=(32, 54, -119),
                scale=(1.25, 0.65, 2.75))
    child = node("rotatedChild", root, translate=(-72, 23, 15), rotate=(45, -60, 11),
                 scale=(2, 3, 0.5))
    node("grandchild", child, translate=(8, 12, -31), rotate=(-35, 21, 72))
    cases.append(case("rotated_nonuniform_parent", root))

    new_scene()
    root = node("structureRoot", translate=(-19, 84, 9), rotate=(20, -41, 79))
    left = node("left", root, kind="transform", translate=(30, 12, 8), rotate=(51, -27, 4),
                scale=(1.1, 2.2, 3.3), shear=(0.25, -0.5, 0.75))
    right = node("right", root, kind="transform", translate=(8, -15, 21), rotate=(-35, 18, 63),
                 scale=(2.1, 0.9, 1.5), shear=(-0.2, 0.4, -0.6))
    node("tip", left, translate=(9, 14, 11), rotate=(53, -27, 72))
    node("tip", right, translate=(9, -14, 11), rotate=(42, 12, -9))
    node("excluded", root, kind="transform")
    cases.append(case("shear_structural_parent_duplicate_name", root))

    new_scene()
    root = node("reflectedRoot", translate=(13, -24, 42), rotate=(8, 28, -57), scale=(-1, 2, 3))
    for name, signs in (
        ("negativeX", (-1, 1, 1)),
        ("negativeY", (1, -1, 1)),
        ("negativeZ", (1, 1, -1)),
        ("negativeXY", (-1, -1, 1)),
        ("negativeXYZ", (-1, -1, -1)),
    ):
        branch = node(
            name, root, kind="transform", translate=(11, 8, 13), rotate=(34, -14, 39),
            scale=tuple(magnitude * sign for magnitude, sign in zip((2, 3, 4), signs)),
            shear=(0.375, -0.25, 0.625),
        )
        node("joint", branch, translate=(-8, 3, -5), rotate=(137, -82, 167))
    cases.append(case("reflections_and_shear", root))

    new_scene()
    root = node("tinyRotatedRoot", translate=(0, 0, 0), rotate=(24, -31, 106),
                scale=(1e-12, 2, 3))
    node("tinyChild", root, translate=(3, 2, -4), rotate=(16, 38, -61), scale=(0.7, 1.5, 2.3))
    cases.append(case("near_singular_rotated_parent", root))

    new_scene()
    root = node("tinyShearRoot")
    for name, scale in (("tinyX", (-1e-12, 3, 4)),
                        ("tinyY", (2, 1e-12, 4)),
                        ("tinyZ", (2, 3, 1e-12))):
        branch = node(name, root, kind="transform", rotate=(24, -31, 106),
                      scale=scale, shear=(0.27, -0.37, 0.46))
        node("tip", branch)
    cases.append(case("tiny_axes_with_shear", root))

    new_scene()
    root = node("tinyNearGimbal", rotate=(24, 89.9999, 106), scale=(2, 1e-12, 4))
    cases.append(case("tiny_axis_near_gimbal", root))

    new_scene()
    root = node("singularRoot", translate=(17, -9, 43))
    # Authored scale plugs can evaluate to 1e-12 at zero; the matrix plug
    # provides an exact zero row in the evaluated DAG.
    parent = node("collapsedParent", root, kind="transform")
    cmds.setAttr(f"{parent}.offsetParentMatrix", 0, 0, 0, 0, 0, 2, 0, 0,
                 0, 0, 3, 0, 0, 0, 0, 1, type="matrix")
    node("child", parent, translate=(24, 16, -6))
    cases.append(case("singular_parent", root, {
        "code": "BIND_POSE_INVALID", "bone_index": 2, "parent_index": 1
    }))
    return cases


def collect(legacy_root):
    def git(*args):
        return subprocess.run(
            ["git", "-C", str(legacy_root), *args], check=True, text=True, stdout=subprocess.PIPE
        ).stdout.strip()

    if git("rev-parse", "HEAD") != BASELINE:
        raise ValueError(f"--legacy-root must be at {BASELINE}")
    git("diff", "--quiet", "HEAD", "--", SCRIPTS.as_posix())
    sys.path.insert(0, str(legacy_root / SCRIPTS))

    import maya.standalone

    maya.standalone.initialize()
    try:
        from maya.api import OpenMaya as om
        from mtou_livelink import scene

        from maya import cmds

        if cmds.about(version=True) != "2024":
            raise ValueError("Use a Maya 2024 mayapy executable")
        return {
            "schema_version": 1,
            "legacy_commit": BASELINE,
            "maya_version": cmds.about(installedVersion=True),
            "maya_api_version": cmds.about(apiVersion=True),
            "cases": capture(cmds, om, scene),
        }
    finally:
        maya.standalone.uninitialize()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--legacy-root", required=True, type=Path)
    parser.add_argument("--output", type=Path, default=HERE / "cases.json")
    parser.add_argument("--check", action="store_true", help="compare with existing output")
    args = parser.parse_args()
    try:
        data = collect(args.legacy_root.resolve())
        formatted = json.dumps(data, allow_nan=False, indent=2)
        if args.check:
            if json.loads(args.output.read_text(encoding="utf-8")) != data:
                raise ValueError(f"capture differs from {args.output}")
            print(f"Maya capture matches {args.output.name} ({len(data['cases'])} cases)")
        else:
            args.output.write_text(formatted + "\n", encoding="utf-8", newline="\n")
            print(f"Wrote {len(data['cases'])} cases to {args.output.name}")
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"{exc}\n")


if __name__ == "__main__":
    main()
