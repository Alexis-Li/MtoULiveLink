# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Read a real Unreal package in Maya 2024 and check both camera types."""

import argparse
import ctypes
import json
import math
from pathlib import Path
import sys
import traceback

import maya.standalone
from maya import cmds, mel
from maya.api import OpenMaya as om


TOLERANCE_PX = 2.0
MATRIX_TOLERANCE = 0.0001
CAMERA_GROUP = "|MtoU_Cameras"
MASTER_CAMERA = CAMERA_GROUP + "|MtoU_MasterCamera"
SCENE_LAYER = "MtoU_Scene_Layer"


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


def clean_scene():
    cmds.file(new=True, force=True)
    cmds.currentUnit(linear="cm", time="film")
    cmds.upAxis(axis="y")


def dag_path(name):
    selection = om.MSelectionList()
    selection.add(name)
    return selection.getDagPath(0)


def native_camera_projection(camera_path, width, height, pixel_aspect):
    camera = om.MFnCamera(camera_path)
    left, right, bottom, top = camera.getRenderingFrustum(width * pixel_aspect / height)
    near = camera.nearClippingPlane
    inverse = camera_path.inclusiveMatrixInverse()

    def project(ue_world):
        point = om.MPoint(ue_world["x"], ue_world["z"], ue_world["y"]) * inverse
        require(point.z < 0, f"{camera_path.fullPathName()} reads a checkpoint behind the camera")
        x = point.x * near / -point.z
        y = point.y * near / -point.z
        return 2 * (x - left) / (right - left) - 1, 2 * (y - bottom) / (top - bottom) - 1

    return project


def scene_cameras():
    master = None
    shots = {}
    for transform in cmds.listRelatives(CAMERA_GROUP, children=True, type="transform", fullPath=True) or []:
        camera_shape, = cmds.listRelatives(transform, shapes=True, type="camera", fullPath=True) or []
        if transform == MASTER_CAMERA:
            master = dag_path(camera_shape)
            continue
        shot_id = cmds.getAttr(transform + ".mtouShotId")
        require(shot_id and shot_id not in shots, f"Missing or duplicate mtouShotId on {transform}")
        shots[shot_id] = dag_path(camera_shape)
    require(master is not None, "The imported scene must contain its master camera")
    return master, shots


def check_camera_gate(camera, constrained):
    shape = camera.fullPathName()
    for attribute, expected in (
        ("displayFilmGate", constrained), ("displayResolution", True), ("displayGateMask", True)
    ):
        require(cmds.getAttr(f"{shape}.{attribute}") == expected, f"Unexpected {attribute} on {shape}")


def compare_cameras(manifest):
    expected_resolution = manifest["source"]["output_resolution"]
    width = cmds.getAttr("defaultResolution.width")
    height = cmds.getAttr("defaultResolution.height")
    pixel_aspect = cmds.getAttr("defaultResolution.pixelAspect")
    require((width, height) == (expected_resolution["width"], expected_resolution["height"]),
            "The actual Maya render canvas must have the dimensions of the Unreal output")

    master, shots = scene_cameras()
    require(set(shots) == {shot["shot_id"] for shot in manifest["shots"]},
            "Maya did not create every exported shot camera")
    worst = {"master": {"error_px": -1.0}, "shot": {"error_px": -1.0}}
    for frame in manifest["frames"]:
        display_frame = frame["display_frame"]
        shot_id = frame["shot_id"]
        require(math.isclose(pixel_aspect, frame["gate"]["pixel_aspect_ratio"], abs_tol=1e-6),
                "Actual Maya resolution pixel aspect ratio does not match the package")
        cmds.currentTime(display_frame, edit=True, update=True)
        for kind, camera in (("master", master), ("shot", shots[shot_id])):
            check_camera_gate(camera, frame["camera"]["constrain_aspect_ratio"])
            project = native_camera_projection(camera, width, height, pixel_aspect)
            for checkpoint in frame["checkpoints"]:
                u, v = project(checkpoint["world_cm"])
                ndc = checkpoint["ndc"]
                error = math.hypot((u - ndc["x"]) * width * .5, (v - ndc["y"]) * height * .5)
                require(math.isfinite(error), f"{kind} camera produced an invalid projection at frame {display_frame}")
                if error > worst[kind]["error_px"]:
                    worst[kind] = {
                        "error_px": error, "display_frame": display_frame,
                        "checkpoint": checkpoint["id"], "shot_id": shot_id,
                    }
    require(all(item["error_px"] >= 0 for item in worst.values()), "Both camera types need native readback")
    return worst


def mesh_and_transform_snapshot(roots):
    meshes = {}
    instances = {}
    transforms = {}
    for name in cmds.ls(dag=True, long=True, allPaths=True) or []:
        if not any(name == root or name.startswith(root + "|") for root in roots):
            continue
        path = dag_path(name)
        if path.hasFn(om.MFn.kTransform):
            transforms[name] = tuple(path.inclusiveMatrix())
        if path.hasFn(om.MFn.kMesh) and not cmds.getAttr(name + ".intermediateObject"):
            mesh = om.MFnMesh(path)
            meshes[name] = (mesh.numVertices, mesh.numPolygons)
            instance_uuid = mesh.uuid().asString()
            instances.setdefault(instance_uuid, []).append(name)
    require(meshes and all(vertices > 0 and faces > 0 for vertices, faces in meshes.values()),
            "The FBX must import real nonempty geometry")
    return meshes, {tuple(sorted(paths)) for paths in instances.values()}, transforms


def owned_scene_roots():
    members = cmds.editDisplayLayerMembers(SCENE_LAYER, query=True, fullNames=True) or []
    require(members and all(cmds.getAttr(name + ".mtouSceneOwned") for name in members),
            "The imported scene must have owned DAG roots in its display layer")
    return set(members)


def native_scene_roots(fbx):
    existing = set(cmds.ls(assemblies=True, long=True))
    mel.eval("FBXResetImport")
    require(mel.eval("FBXImportMode -q") == "merge", "Expected the default Maya FBX import mode")
    cmds.file(str(fbx), i=True, type="FBX", ignoreVersion=True, mergeNamespacesOnClash=False,
              namespace=":", options="v=0;")
    return set(cmds.ls(assemblies=True, long=True)) - existing


def compare_scene_geometry(evidence, packaged):
    clean_scene()
    manual = mesh_and_transform_snapshot(native_scene_roots(evidence / "native-selected.fbx"))
    package_meshes, package_instances, package_transforms = packaged
    manual_meshes, manual_instances, manual_transforms = manual
    require(package_meshes == manual_meshes, "Independent FBX imports have different mesh paths or topology counts")
    require(package_instances == manual_instances, "Independent FBX imports have different mesh instancing")
    require(package_transforms.keys() == manual_transforms.keys(),
            "Independent FBX imports have different transform paths")
    max_world_matrix_delta = max(
        abs(actual - expected)
        for name in package_transforms
        for actual, expected in zip(package_transforms[name], manual_transforms[name])
    )
    require(max_world_matrix_delta <= MATRIX_TOLERANCE,
            f"Independent imports differ in their world transforms by {max_world_matrix_delta:g}")
    return {
        "mesh_paths": len(package_meshes),
        "unique_meshes": len(package_instances),
        "transform_paths": len(package_transforms),
        "max_world_matrix_delta": max_world_matrix_delta,
    }


def render_production_frames(evidence, mesh_paths):
    frames_dir = evidence / "frames"
    plan_path = frames_dir / "plan.json"
    if not plan_path.is_file():
        return 0
    plan = json.loads(plan_path.read_text(encoding="utf-8"))
    width, height = plan["width"], plan["height"]
    cmds.workspace(str(frames_dir), openWorkspace=True)
    cmds.setAttr("defaultRenderGlobals.currentRenderer", "mayaSoftware", type="string")
    cmds.setAttr("defaultRenderGlobals.imageFormat", 32)
    cmds.setAttr("defaultRenderGlobals.animation", False)
    shader = cmds.shadingNode("surfaceShader", asShader=True)
    shading_group = cmds.sets(empty=True, renderable=True, noSurfaceShader=True)
    cmds.connectAttr(shader + ".outColor", shading_group + ".surfaceShader", force=True)
    cmds.setAttr(shader + ".outColor", 0.8, 0.8, 0.8, type="double3")
    cmds.sets(sorted(mesh_paths), edit=True, forceElement=shading_group)

    rows = []
    foreground_found = False
    for frame in plan["frames"]:
        cmds.currentTime(frame, edit=True, update=True)
        cmds.setAttr("defaultRenderGlobals.imageFilePrefix", f"maya-{frame}", type="string")
        filename = Path(cmds.render(MASTER_CAMERA, x=width, y=height))
        destination = frames_dir / f"maya-{frame}.png"
        require(filename.is_file(), f"Maya did not render frame {frame}")
        if filename.resolve() != destination.resolve():
            filename.replace(destination)
        rendered = om.MImage()
        rendered.readFromFile(str(destination))
        require(tuple(rendered.getSize()) == (width, height), f"Maya rendered an unexpected canvas at frame {frame}")
        pixels = ctypes.string_at(rendered.pixels(), width * height * 4)
        foreground_found |= any(pixels[offset] > 140 for offset in range(0, len(pixels), 4))
        rows.append(
            f"<h2>Frame {frame}</h2><div><img src='ue-{frame}.png' alt='Unreal'>"
            f"<img src='maya-{frame}.png' alt='Maya'></div>")
    require(foreground_found, "Selected production geometry must appear in a Maya render")
    (frames_dir / "index.html").write_text(
        "<!doctype html><html lang='en'><meta charset='utf-8'><title>Camera framing comparison</title>"
        "<style>body{font:16px system-ui;background:#202020;color:#fff}div{display:flex;gap:12px}"
        "img{width:calc(50% - 6px);object-fit:contain}</style>"
        "<h1>Camera framing comparison</h1><p>Unreal left. Maya right. Selected geometry only.</p>"
        + "\n".join(rows) + "</html>\n", encoding="utf-8")
    return len(rows)

def run(args, report):
    sys.path.insert(0, str(args.scripts))
    from mtou_livelink import camera_import

    version = cmds.about(apiVersion=True) // 10000
    require(version == 2024, f"Expected Maya 2024, found {version}")
    cmds.loadPlugin("fbxmaya", quiet=True)
    report["maya_version"] = cmds.about(version=True)
    report["fbx_version"] = cmds.pluginInfo("fbxmaya", query=True, version=True)
    report["packages"] = {}
    packages = ("landscape", "square") if args.mode == "generated" else ("production",)
    for name in packages:
        clean_scene()
        directory = args.evidence / name
        with (directory / "shot_package.json").open(encoding="utf-8-sig") as stream:
            manifest = json.load(stream)
        imported = camera_import.import_shot_package(directory)
        observed = compare_cameras(manifest)
        details = {
            "camera_errors": observed,
            "frames": len(manifest["frames"]),
            "cuts": len(manifest["shots"]),
            "importer_max_error_px": imported.checkpoint_report.max_error_px,
            "approximations": manifest["approximations"],
        }
        report["packages"][name] = details
        for kind, worst in observed.items():
            require(worst["error_px"] <= TOLERANCE_PX,
                    f"{name} {kind} camera exceeds {TOLERANCE_PX:g} px: {worst}")
        require(imported.checkpoint_report.max_error_px <= TOLERANCE_PX,
                f"{name} importer reports a checkpoint beyond {TOLERANCE_PX:g} px")
        if args.mode == "production":
            require(manifest["scene"]["included"], "Production acceptance needs an attached scene FBX")
            packaged = mesh_and_transform_snapshot(owned_scene_roots())
            details["visual_frames"] = render_production_frames(args.evidence, packaged[0])
            details["geometry"] = compare_scene_geometry(args.evidence, packaged)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("generated", "production"))
    parser.add_argument("evidence", type=Path)
    parser.add_argument("scripts", type=Path)
    args = parser.parse_args()
    report = {"mode": args.mode, "passed": False}
    initialized = False
    try:
        maya.standalone.initialize()
        initialized = True
        run(args, report)
        report["passed"] = True
    except Exception as exc:
        report["error"] = str(exc)
        report["traceback"] = traceback.format_exc()
        print(report["traceback"], file=sys.stderr)
    finally:
        (args.evidence / "maya-roundtrip.json").write_text(
            json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        if initialized:
            maya.standalone.uninitialize()
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
