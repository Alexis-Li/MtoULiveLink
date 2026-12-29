# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Import a shot package as persistent Maya cameras and optional geometry."""

import hashlib
import json
import math
from contextlib import contextmanager
from dataclasses import dataclass, replace
from datetime import datetime, timezone
from itertools import count

from . import camera
from .mayaapi import cmds, om, oma
from .shot_package import (
    ShotPackage,
    CheckpointReport,
    ShotPackageError,
    build_import_plan,
    compare_checkpoint_projections,
    load_and_validate_shot_package,
    resolve_maya_time_unit,
)

try:
    from maya import mel
except ImportError:
    mel = None


_GROUP = "|MtoU_Cameras"
_LAYER = ":MtoU_Scene_Layer"
_CAMERA_OWNED = "mtouShotPackageOwned"
_SCENE_OWNED = "mtouSceneOwned"
_SCENE_MEMBERS = "mtouSceneNodes"
_SEQUENCE_PATH = "mtouSequencePath"
_SHOTS_DIGEST = "mtouShotsDigest"
_SHOT_ID = "mtouShotId"
_SHOT_NAME = "mtouShotName"
_SHOT_DIGEST = "mtouShotDigest"
_SUMMARY = "mtouShotSummary"

_CONFLICT = "SHOT_IMPORT_SCENE_CONFLICT"
_MODIFIED = "SHOT_IMPORT_SCENE_MODIFIED"
_FBX_FAILED = "SHOT_IMPORT_FBX_FAILED"
_APPLY_FAILED = "SHOT_IMPORT_APPLY_FAILED"
_ROLLBACK_FAILED = "SHOT_IMPORT_ROLLBACK_FAILED"

_TRANSLATION = ("translateX", "translateY", "translateZ")
_ROTATION = ("rotateX", "rotateY", "rotateZ")
_TRANSFORM_KEYS = _TRANSLATION + _ROTATION
_IDENTITY_MATRIX = (
    1, 0, 0, 0,
    0, 1, 0, 0,
    0, 0, 1, 0,
    0, 0, 0, 1,
)
_STATIC_TRANSFORM = {
    "rotateOrder": 0,
    "inheritsTransform": True,
    "offsetParentMatrix": _IDENTITY_MATRIX,
    "scaleX": 1,
    "scaleY": 1,
    "scaleZ": 1,
    "shearXY": 0,
    "shearXZ": 0,
    "shearYZ": 0,
    "rotateAxisX": 0,
    "rotateAxisY": 0,
    "rotateAxisZ": 0,
    "rotatePivotX": 0,
    "rotatePivotY": 0,
    "rotatePivotZ": 0,
    "rotatePivotTranslateX": 0,
    "rotatePivotTranslateY": 0,
    "rotatePivotTranslateZ": 0,
    "scalePivotX": 0,
    "scalePivotY": 0,
    "scalePivotZ": 0,
    "scalePivotTranslateX": 0,
    "scalePivotTranslateY": 0,
    "scalePivotTranslateZ": 0,
}
_GROUP_TRANSFORM = {**dict.fromkeys(_TRANSFORM_KEYS, 0), **_STATIC_TRANSFORM}
_SHAPE_KEYS = (
    "focalLength",
    "horizontalFilmAperture",
    "verticalFilmAperture",
    "horizontalFilmOffset",
    "verticalFilmOffset",
    "filmFit",
    "lensSqueezeRatio",
    "fStop",
    "focusDistance",
    "nearClipPlane",
    "farClipPlane",
    "displayFilmGate",
)
_RESOLUTION = tuple(
    "defaultResolution." + name
    for name in (
        "width",
        "height",
        "pixelAspect",
        "deviceAspectRatio",
    )
)
_PLAYBACK = ("minTime", "maxTime", "animationStartTime", "animationEndTime")


@dataclass(frozen=True)
class ShotImportResult:
    state: dict
    checkpoint_report: CheckpointReport
    retained_shots: tuple
    previous_time_unit: str
    time_unit: str
    scene_replaced: bool
    previous_resolution: tuple
    resolution: tuple
    scene_skipped: bool = False


@dataclass(frozen=True)
class ImportPreview:
    package: ShotPackage
    target: tuple
    settings: tuple
    redo: bool
    scene_digest: bytes


@dataclass(frozen=True)
class _Interaction:
    time_unit: str
    frame: float
    playback: dict
    selection: object
    modified: bool
    resolution: tuple

    @classmethod
    def capture(cls):
        return cls(
            cmds.currentUnit(query=True, time=True),
            cmds.currentTime(query=True),
            {flag: cmds.playbackOptions(query=True, **{flag: True}) for flag in _PLAYBACK},
            om.MGlobal.getActiveSelectionList(),
            cmds.file(query=True, modified=True),
            tuple(cmds.getAttr(plug) for plug in _RESOLUTION),
        )

    def restore_timeline(self):
        if any(
            cmds.playbackOptions(query=True, **{flag: True}) != value
            for flag, value in self.playback.items()
        ):
            cmds.playbackOptions(**self.playback)
        _set_frame(self.frame)

    def restore(self, curves):
        if cmds.currentUnit(query=True, time=True) != self.time_unit:
            cmds.currentUnit(time=self.time_unit, updateAnimation=False)
        _restore_curve_times(curves)
        for plug, value in zip(_RESOLUTION, self.resolution):
            if cmds.getAttr(plug) != value:
                cmds.setAttr(plug, value)
        self.restore_timeline()
        om.MGlobal.setActiveSelectionList(self.selection)
        cmds.file(modified=self.modified)


def _has_marker(node, marker):
    return (
        cmds.attributeQuery(marker, node=node, exists=True)
        and cmds.getAttr(f"{node}.{marker}", type=True) == "bool"
        and bool(cmds.getAttr(f"{node}.{marker}"))
    )


def _mark(node, attribute):
    cmds.addAttr(node, longName=attribute, attributeType="bool")
    cmds.setAttr(f"{node}.{attribute}", True, lock=True)


def _set_text(node, attribute, value):
    plug = f"{node}.{attribute}"
    if cmds.attributeQuery(attribute, node=node, exists=True):
        cmds.setAttr(plug, lock=False)
    else:
        cmds.addAttr(node, longName=attribute, dataType="string")
    cmds.setAttr(plug, value, type="string")
    cmds.setAttr(plug, lock=True)


def _text(node, attribute):
    if cmds.attributeQuery(attribute, node=node, exists=True):
        return cmds.getAttr(f"{node}.{attribute}")


def _dag_path(node):
    selection = om.MSelectionList()
    selection.add(node)
    return selection.getDagPath(0)


def _dependency(node):
    selection = om.MSelectionList()
    selection.add(node)
    return om.MFnDependencyNode(selection.getDependNode(0))


def _paths(obj):
    return om.MFnDagNode(obj).getAllPaths() if obj.hasFn(om.MFn.kDagNode) else ()


def _name(obj):
    paths = _paths(obj)
    return paths[0].fullPathName() if len(paths) else om.MFnDependencyNode(obj).name()


def _id(obj):
    return om.MFnDependencyNode(obj).uuid().asString()


def _editable(node):
    if (
        cmds.referenceQuery(node, isNodeReferenced=True)
        or cmds.lockNode(node, query=True, lock=True)[0]
    ):
        raise ShotPackageError(_MODIFIED, f"{node} is locked or referenced")


def _owned_group(strict=False):
    if not cmds.objExists(_GROUP):
        if strict:
            for node in (
                cmds.ls(f"*.{_SEQUENCE_PATH}", objectsOnly=True, recursive=True, long=True) or []
            ):
                if _has_marker(node, _CAMERA_OWNED) and not cmds.referenceQuery(
                    node, isNodeReferenced=True
                ):
                    raise ShotPackageError(_MODIFIED, f"{node} must remain at {_GROUP}")
        return False
    if cmds.nodeType(_GROUP) == "transform" and _has_marker(_GROUP, _CAMERA_OWNED):
        return True
    if strict:
        raise ShotPackageError(_CONFLICT, f"{_GROUP} already belongs to the scene")
    return False


def _camera_inventory(package):
    if not _owned_group(strict=True):
        return {}, {}, set()
    _editable(_GROUP)
    if _text(_GROUP, _SEQUENCE_PATH) != package.source["sequence_path"]:
        raise ShotPackageError(
            _CONFLICT, "the existing cameras come from a different Unreal sequence"
        )
    _check_static_transform(_GROUP, _GROUP_TRANSFORM)
    if len(_paths(_dag_path(_GROUP).node())) != 1 or not _dag_path(
        _GROUP
    ).inclusiveMatrix().isEquivalent(om.MMatrix(), 1e-10):
        raise ShotPackageError(_MODIFIED, f"{_GROUP} must remain an untransformed world group")
    owned, names, foreign = {}, {}, set()
    for node in cmds.listRelatives(_GROUP, children=True, fullPath=True) or []:
        name = node.rsplit("|", 1)[-1]
        if not _has_marker(node, _CAMERA_OWNED):
            foreign.add(name)
            continue
        shot_id = _text(node, _SHOT_ID)
        if shot_id is None or shot_id in owned:
            raise ShotPackageError(_MODIFIED, f"{node} has an invalid or duplicated shot identity")
        owned[shot_id] = node
        names[name] = node
    return owned, names, foreign


def _incoming(plug):
    return cmds.connectionInfo(plug, sourceFromDestination=True) or ""


def _check_static_transform(node, attributes):
    for attr, expected in attributes.items():
        plug = f"{node}.{attr}"
        if _incoming(plug):
            raise ShotPackageError(_MODIFIED, f"{plug} is driven by a scene connection")
        if not cmds.getAttr(plug, lock=True):
            raise ShotPackageError(_MODIFIED, f"{plug} was unlocked")
        actual = cmds.getAttr(plug)
        if attr == "offsetParentMatrix":
            actual = tuple(actual)
        if actual != expected:
            raise ShotPackageError(_MODIFIED, f"{plug} differs from its imported value")


def _owned_camera_shapes(transform):
    return [
        shape
        for shape in (
            cmds.listRelatives(transform, shapes=True, fullPath=True, type="camera") or []
        )
        if _has_marker(shape, _CAMERA_OWNED)
    ]


def _checked_camera(transform, setup):
    _editable(transform)
    shapes = _owned_camera_shapes(transform)
    if (
        len(shapes) != 1
        or len(_paths(_dag_path(transform).node())) != 1
        or len(_paths(_dag_path(shapes[0]).node())) != 1
    ):
        raise ShotPackageError(_MODIFIED, f"{transform} has an altered or instanced camera shape")
    shape = shapes[0]
    _editable(shape)
    _check_static_transform(transform, _STATIC_TRANSFORM)
    for attr in setup:
        plug = f"{shape}.{attr}"
        if _incoming(plug):
            raise ShotPackageError(_MODIFIED, f"{plug} is driven by a scene connection")
    for node, attributes in ((transform, _TRANSFORM_KEYS), (shape, _SHAPE_KEYS)):
        for attr in attributes:
            plug = f"{node}.{attr}"
            source = _incoming(plug)
            if not source:
                continue
            curve = source.rsplit(".", 1)[0]
            if not cmds.nodeType(curve).startswith("animCurveT") or not _has_marker(
                curve, _CAMERA_OWNED
            ):
                raise ShotPackageError(_MODIFIED, f"{plug} is driven by a scene connection")
            _editable(curve)
            # The tool keeps this curve in place. Connections reading it remain valid.
    return shape


def _camera_targets(package, plan):
    existing, names, foreign = _camera_inventory(package)
    planned = (plan.master, *plan.shots)
    reserved = {entry.name for entry in planned}
    active_ids = {entry.shot_id for entry in planned}
    identified = cmds.ls(f"*.{_SHOT_ID}", objectsOnly=True, recursive=True, long=True) or []
    for node in identified:
        if (
            node.rsplit("|", 1)[0] != _GROUP
            and _has_marker(node, _CAMERA_OWNED)
            and _text(node, _SHOT_ID) in active_ids
            and not cmds.referenceQuery(node, isNodeReferenced=True)
        ):
            raise ShotPackageError(_MODIFIED, f"{node} must remain directly under {_GROUP}")
    result = []
    for entry in planned:
        if entry.shot_id in existing:
            node = existing[entry.shot_id]
            result.append((entry, node, _checked_camera(node, plan.static_camera_attributes)))
            continue
        if entry.name in foreign:
            raise ShotPackageError(_CONFLICT, f"{_GROUP}|{entry.name} already belongs to the scene")
        name = entry.name
        if name in names:
            suffix = 1
            occupied = reserved | foreign | names.keys()
            while name in occupied:
                name = f"{entry.name}_{suffix:02d}"
                suffix += 1
        names[name] = None
        result.append((entry, f"{_GROUP}|{name}", None))
    retained = tuple(
        _text(node, _SHOT_NAME) or node.rsplit("|", 1)[-1]
        for shot_id, node in existing.items()
        if shot_id not in active_ids
    )
    return result, retained


def _create_camera(path):
    base_name = path.rsplit("|", 1)[-1]
    cmds.createNode("transform", name=f":{base_name}", parent=_GROUP, skipSelect=True)
    shape_name = cmds.createNode("camera", name=f":{base_name}Shape", parent=path, skipSelect=True)
    shape = f"{path}|{shape_name.rsplit('|', 1)[-1]}"
    for node in (path, shape):
        _mark(node, _CAMERA_OWNED)
    for attr in _STATIC_TRANSFORM:
        cmds.setAttr(f"{path}.{attr}", lock=True)
    return shape


def _write_camera(entry, transform, shape, setup, radians):
    if shape is None:
        shape = _create_camera(transform)
    for attr, value in setup.items():
        plug = f"{shape}.{attr}"
        cmds.setAttr(plug, lock=False)
        cmds.setAttr(plug, value)
        cmds.setAttr(plug, lock=True)
    for node, attributes in ((transform, _TRANSFORM_KEYS), (shape, _SHAPE_KEYS)):
        for attr in attributes:
            plug = f"{node}.{attr}"
            cmds.setAttr(plug, lock=False)
            # Keep a temporary key until the replacement exists. Clearing all
            # keys deletes the curve and breaks any connections observing it.
            old = cmds.keyframe(plug, query=True, timeChange=True) or []
            if old:
                temporary_time = math.ceil(max(old[-1], entry.keys[-1].display_frame)) + 1
                cmds.setKeyframe(plug, time=temporary_time, value=cmds.getAttr(plug))
                cmds.cutKey(plug, index=(0, len(old) - 1), clear=True, animation="objects")
            for key in entry.keys:
                value = key.attributes[attr]
                if radians and attr in _ROTATION:
                    value = math.radians(value)
                if not cmds.setKeyframe(
                    plug,
                    time=key.display_frame,
                    value=value,
                    inTangentType="linear",
                    outTangentType=key.out_tangent,
                ):
                    raise ShotPackageError(
                        _APPLY_FAILED, f"could not key {plug} at {key.display_frame}"
                    )
            if old:
                last = len(entry.keys)
                cmds.cutKey(plug, index=(last, last), clear=True, animation="objects")
            curve = _incoming(plug).rsplit(".", 1)[0]
            if not _has_marker(curve, _CAMERA_OWNED):
                _mark(curve, _CAMERA_OWNED)
            cmds.setAttr(plug, lock=True)
    _set_text(transform, _SHOT_ID, entry.shot_id)
    _set_text(transform, _SHOT_NAME, entry.display_name)
    _set_text(transform, _SHOT_DIGEST, entry.content_digest)
    return _dag_path(shape)


def _set_frame(value):
    oma.MAnimControl.setCurrentTime(om.MTime(value, om.MTime.uiUnit()))


def _project_points(path, aspect, points):
    fn = om.MFnCamera(path)
    try:
        left, right, bottom, top = fn.getRenderingFrustum(aspect)
        inverse = path.inclusiveMatrixInverse()
        near = fn.nearClippingPlane
    except (RuntimeError, ValueError):
        return (None for _ in points)

    def project(point):
        local = point * inverse
        if local.z >= 0.0 or right == left or top == bottom:
            return None
        scale = near / -local.z
        return (
            2.0 * (local.x * scale - left) / (right - left) - 1.0,
            2.0 * (local.y * scale - bottom) / (top - bottom) - 1.0,
        )

    return (project(point) for point in points)


def _measure(package, cameras, up_axis):
    width, height, pixel_aspect, _ = (cmds.getAttr(plug) for plug in _RESOLUTION)
    aspect = width * pixel_aspect / height

    def project_frame(number, shot_id, checkpoints):
        points = [
            om.MPoint(
                *camera.ue_to_maya_point(
                    *(point["world_cm"][axis] for axis in "xyz"), up_axis=up_axis
                )
            )
            for point in checkpoints
        ]
        # Keep the context alive until both cameras have been read. Maya
        # dereferences it during path evaluation. Never yield while it is active.
        context = om.MDGContext(om.MTime(number, om.MTime.uiUnit()))
        previous = context.makeCurrent()
        try:
            return (
                ("master", tuple(_project_points(cameras[""], aspect, points))),
                ("shot", tuple(_project_points(cameras[shot_id], aspect, points))),
            )
        finally:
            previous.makeCurrent()

    return compare_checkpoint_projections(package, project_frame)


def _set_render_resolution(resolution, pixel_aspect):
    width, height = resolution
    for plug, value in zip(
        _RESOLUTION, (width, height, pixel_aspect, width * pixel_aspect / height)
    ):
        cmds.setAttr(plug, value)


def _owned_layer(strict=False):
    owned = [
        name for name in cmds.ls(type="displayLayer") or []
        if _has_marker(name, _SCENE_OWNED)
        and cmds.attributeQuery(_SCENE_MEMBERS, node=name, exists=True)
        and not cmds.referenceQuery(name, isNodeReferenced=True)
    ]
    if len(owned) == 1:
        return _dependency(owned[0])
    if strict and owned:
        raise ShotPackageError(_MODIFIED, f"multiple imported scene layers: {', '.join(owned)}")
    if strict and cmds.objExists(_LAYER):
        raise ShotPackageError(_CONFLICT, f"{_LAYER[1:]} already belongs to the scene")
    return None


def _layer_members(layer):
    if layer is None:
        return {}
    array = layer.findPlug(_SCENE_MEMBERS, False)
    members = {}
    for index in array.getExistingArrayAttributeIndices():
        for source in array.elementByLogicalIndex(index).connectedTo(True, False):
            node = source.node()
            members[_id(node)] = node
    return members


def _is_default_scene_connection(local, remote):
    # Registration in Maya's default shader collections, layer manager, or
    # clock makes these imported nodes work without borrowing user nodes.
    own_attr = local.name().split(".", 1)[-1]
    other_node, other_attr = remote.name().split(".", 1)
    if own_attr == "message":
        if other_node == "lightLinker1":
            return (other_attr.startswith("link[") and other_attr.endswith(".object")) or (
                other_attr.startswith("shadowLink[") and other_attr.endswith(".shadowObject")
            )
        for name, attr in (
            ("defaultShaderList1", "shaders["),
            ("defaultTextureList1", "textures["),
            ("defaultRenderUtilityList1", "utilities["),
        ):
            if other_node == name and other_attr.startswith(attr):
                return True
    if other_node in ("lambert1", "standardSurface1"):
        # FBX uses Maya's default surface for both the shading group's color
        # and the materialInfo node's material association.
        return (
            local.isDestination
            and remote.isSource
            and om.MFnDependencyNode(remote.node()).isDefaultNode
            and (om.MFnDependencyNode(local.node()).typeName, own_attr, other_attr)
            in (
                ("shadingEngine", "surfaceShader", "outColor"),
                ("materialInfo", "material", "message"),
            )
        )
    if own_attr == "partition":
        return other_node == "renderPartition" and other_attr.startswith("sets[")
    if own_attr.startswith("instObjGroups"):
        return other_node == "initialShadingGroup" and other_attr.startswith("dagSetMembers[")
    if own_attr == "drawOverride":
        return other_node == "defaultLayer" and other_attr == "drawInfo"
    if own_attr == "identification":
        return other_node == "layerManager" and other_attr.startswith("displayLayerId[")
    return (
        own_attr == "input"
        and local.node().hasFn(om.MFn.kAnimCurve)
        and other_node == "time1"
        and other_attr == "outTime"
    )


def _protect_scene(layer, members):
    if layer is None:
        return
    permitted = {*members, _id(layer.object())}
    for node in (layer.object(), *members.values()):
        name = _name(node)
        _editable(name)
        if node != layer.object() and not _has_marker(name, _SCENE_OWNED):
            raise ShotPackageError(_MODIFIED, f"{name} lost its imported-scene ownership")
        paths = _paths(node)
        for path in paths:
            if path.length() > 1:
                parent = om.MDagPath(path)
                parent.pop()
                if _id(parent.node()) not in members:
                    raise ShotPackageError(
                        _MODIFIED, f"{path.fullPathName()} has a parent outside the import"
                    )
        if len(paths):
            dag = om.MFnDagNode(node)
            for index in range(dag.childCount()):
                child = dag.child(index)
                if _id(child) not in members:
                    raise ShotPackageError(_MODIFIED, f"{_name(child)} is attached to {name}")
        for local in om.MFnDependencyNode(node).getConnections():
            for remote in local.connectedTo(True, True):
                if _id(remote.node()) not in permitted and not _is_default_scene_connection(
                    local, remote
                ):
                    raise ShotPackageError(
                        _MODIFIED, f"{local.name()} is connected to {remote.name()}"
                    )


def _scene_inventory():
    layer = _owned_layer(strict=True)
    members = _layer_members(layer)
    _protect_scene(layer, members)
    return layer, members


def _node_ids():
    iterator = om.MItDependencyNodes()
    while not iterator.isDone():
        node = iterator.thisNode()
        yield _id(node), node
        iterator.next()


def _added_nodes(before):
    return {identifier: node for identifier, node in _node_ids() if identifier not in before}


@contextmanager
def _fbx_defaults():
    try:
        cmds.loadPlugin("fbxmaya", quiet=True)
        mel.eval("FBXPushSettings;")
        try:
            # Keep Maya's native transform/material behavior and protect existing
            # same-name objects by giving the newly imported objects unique names.
            mel.eval('FBXResetImport; FBXImportMode -v "add";')
            yield
        finally:
            mel.eval("FBXPopSettings;")
    except (OSError, RuntimeError, ValueError) as error:
        raise ShotPackageError(_FBX_FAILED, f"could not import scene.fbx: {error}") from error


def _import_fbx(path):
    cmds.file(str(path.resolve()), i=True, type="FBX", returnNewNodes=True)


def _require_geometry(nodes):
    if not any(
        node.hasFn(om.MFn.kMesh) and om.MFnMesh(node).numPolygons > 0 for node in nodes.values()
    ):
        raise ShotPackageError(_FBX_FAILED, "scene.fbx produced no polygon geometry in Maya")


def _delete_nodes(nodes):
    if nodes:
        cmds.delete([_name(node) for node in nodes])


def _attach_scene(layer, added):
    if layer is None:
        name = cmds.createDisplayLayer(name=_LAYER, empty=True)
        _mark(name, _SCENE_OWNED)
        cmds.addAttr(name, longName=_SCENE_MEMBERS, attributeType="message", multi=True)
        layer = _dependency(name)
    layer_name = layer.name()
    array = layer.findPlug(_SCENE_MEMBERS, False)
    occupied = {
        index
        for index in array.getExistingArrayAttributeIndices()
        if array.elementByLogicalIndex(index).isDestination
    }
    indices = (index for index in count() if index not in occupied)
    roots = []
    for index, node in zip(indices, added.values()):
        name = _name(node)
        _mark(name, _SCENE_OWNED)
        cmds.connectAttr(f"{name}.message", f"{layer_name}.{_SCENE_MEMBERS}[{index}]")
        roots.extend(path.fullPathName() for path in _paths(node) if path.length() == 1)
    if roots:
        cmds.editDisplayLayerMembers(layer_name, *roots, noRecurse=True)


def _empty_state():
    return dict(
        sequence_name=None,
        sequence_path=None,
        shots_digest=None,
        segments=[],
        camera_count=0,
        start_frame=None,
        end_frame=None,
        display_rate=None,
        output_resolution=None,
        last_imported_at=None,
        has_imported_scene=False,
        scene_visible=False,
        max_error_px=None,
        max_error_frame=None,
        max_error_shot_id=None,
        max_error_camera=None,
        approximations=[],
        retained_shots=[],
    )


def _summary(package, plan, report, retained):
    return dict(
        sequence_name=package.source["sequence_name"],
        segments=sorted(
            (
                dict(
                    shot_id=shot["shot_id"],
                    display_name=shot["display_name"],
                    start_frame=segment["start_frame"],
                    end_frame=segment["end_frame"],
                )
                for shot in package.shots
                for segment in shot["ranges"]
            ),
            key=lambda segment: segment["start_frame"],
        ),
        start_frame=package.source["playback_range"]["start_frame"],
        end_frame=package.source["playback_range"]["end_frame"],
        display_rate=dict(
            zip(
                ("numerator", "denominator"),
                (package.source["display_rate"][key] for key in ("numerator", "denominator")),
            )
        ),
        output_resolution=dict(zip(("width", "height"), plan.resolution)),
        last_imported_at=datetime.now(timezone.utc)
        .isoformat(timespec="seconds")
        .replace("+00:00", "Z"),
        max_error_px=report.max_error_px if math.isfinite(report.max_error_px) else "Infinity",
        max_error_frame=report.display_frame,
        max_error_shot_id=report.shot_id,
        max_error_camera=report.camera,
        approximations=list(plan.approximations),
        retained_shots=list(retained),
    )


def _validate_summary(summary):
    if not isinstance(summary, dict):
        return {}
    fields = {
        "sequence_name": str,
        "segments": list,
        "start_frame": int,
        "end_frame": int,
        "display_rate": dict,
        "output_resolution": dict,
        "last_imported_at": str,
        "max_error_px": (float, int, str),
        "max_error_frame": int,
        "max_error_shot_id": str,
        "max_error_camera": str,
        "approximations": list,
        "retained_shots": list,
    }
    if not all(isinstance(summary.get(key), types) for key, types in fields.items()):
        return {}
    if isinstance(summary["max_error_px"], str):
        if summary["max_error_px"] != "Infinity":
            return {}
        summary["max_error_px"] = math.inf
    for key, names in (
        ("display_rate", ("numerator", "denominator")),
        ("output_resolution", ("width", "height")),
    ):
        if not all(isinstance(summary[key].get(name), int) for name in names):
            return {}
    try:
        timestamp = datetime.fromisoformat(summary["last_imported_at"].replace("Z", "+00:00"))
    except ValueError:
        return {}
    if timestamp.utcoffset() != timezone.utc.utcoffset(None):
        return {}
    for segment in summary["segments"]:
        if not isinstance(segment, dict) or not all(
            isinstance(segment.get(key), types)
            for key, types in (
                ("shot_id", str),
                ("display_name", str),
                ("start_frame", int),
                ("end_frame", int),
            )
        ):
            return {}
    for key in ("approximations", "retained_shots"):
        if not all(isinstance(value, str) for value in summary[key]):
            return {}
    return {key: summary[key] for key in fields}


def _require_editable_resolution():
    _editable("defaultResolution")
    for plug in _RESOLUTION:
        if not cmds.getAttr(plug, settable=True) or _incoming(plug):
            raise ShotPackageError(_MODIFIED, f"{plug} is locked or driven by a scene connection")


def camera_update_settings():
    """Read the live settings an incoming camera package would replace."""
    _require_editable_resolution()
    return (cmds.currentUnit(query=True, time=True),
            tuple(cmds.getAttr(plug) for plug in _RESOLUTION),
            cmds.getAttr("defaultResolution.lockDeviceAspectRatio"))


def imported_camera_identity():
    """Identify the owned nodes during a pending update, including a recreated camera."""
    if cmds is None or not _owned_group():
        return ()
    children = cmds.listRelatives(_GROUP, allDescendents=True, fullPath=True) or []
    owned = [_GROUP] + [node for node in children if _has_marker(node, _CAMERA_OWNED)]
    return tuple(sorted(cmds.ls(owned, uuid=True) or []))


def read_imported_camera_state():
    """Read the imported camera and geometry summary from the current scene."""
    state = _empty_state()
    if cmds is None:
        return state
    if _owned_group():
        try:
            summary = _validate_summary(json.loads(_text(_GROUP, _SUMMARY) or "{}"))
            if summary:
                state.update(summary)
                state["sequence_path"] = _text(_GROUP, _SEQUENCE_PATH)
                state["shots_digest"] = _text(_GROUP, _SHOTS_DIGEST)
                state["camera_count"] = sum(
                    bool(_owned_camera_shapes(node))
                    for node in cmds.listRelatives(
                        _GROUP, children=True, fullPath=True, type="transform"
                    ) or []
                    if _has_marker(node, _CAMERA_OWNED)
                )
        except (ValueError, TypeError, RuntimeError):
            state = _empty_state()
    layer = _owned_layer()
    if layer is not None and _layer_members(layer):
        state["has_imported_scene"] = True
        state["scene_visible"] = bool(cmds.getAttr(f"{layer.name()}.visibility"))
    return state


def _require_top_level():
    if cmds.undoInfo(query=True, chunkName=True):
        raise ShotPackageError(
            _APPLY_FAILED, "finish the open Maya undo operation before importing"
        )


def _record_selection():
    selected = cmds.ls(selection=True, long=True) or []
    if selected:
        cmds.select(selected, replace=True, noExpand=True)
    else:
        cmds.select(clear=True)


def _with_undo(action, label):
    enabled = cmds.undoInfo(query=True, state=True)
    if not enabled:
        cmds.undoInfo(stateWithoutFlush=True)
    cmds.undoInfo(openChunk=True, chunkName=label)
    try:
        try:
            # A selection command inside the chunk ensures even a failure
            # before the first write cannot accidentally undo a previous import.
            _record_selection()
            return action()
        finally:
            cmds.undoInfo(closeChunk=True)
    except Exception as error:
        try:
            if cmds.undoInfo(query=True, undoName=True) != label:
                raise RuntimeError("Maya did not record the import's undo operation")
            cmds.undo()
            # A new command drops the failed edit from the redo queue. The caller
            # restores the original selection by API, which does not affect undo.
            _record_selection()
        except RuntimeError as rollback:
            raise ShotPackageError(
                _ROLLBACK_FAILED, f"{error}; recovery failed: {rollback}"
            ) from rollback
        raise
    finally:
        if not enabled:
            cmds.undoInfo(stateWithoutFlush=False)


def _preflight(package):
    _require_top_level()
    linear = cmds.currentUnit(query=True, linear=True)
    if linear != "cm":
        raise ShotPackageError(
            "SHOT_IMPORT_UNSUPPORTED_SCENE_UNIT",
            f"Maya linear unit is {linear!r}; the shot package uses centimetres",
        )
    _require_editable_resolution()
    if package.scene_path is not None:
        try:
            with package.scene_path.open("rb") as source:
                if not source.read(1):
                    raise ShotPackageError(_FBX_FAILED, "scene.fbx is empty")
        except OSError as error:
            raise ShotPackageError(_FBX_FAILED, f"could not read scene.fbx: {error}") from error
        return _scene_inventory()
    return None, {}


def _curve_times():
    iterator = om.MItDependencyNodes(om.MFn.kAnimCurve)
    curves = []
    while not iterator.isDone():
        node = iterator.thisNode()
        curve = oma.MFnAnimCurve(node)
        if curve.isTimeInput and curve.numKeys:
            curves.append(
                (
                    om.MObjectHandle(node),
                    tuple(curve.input(index) for index in range(curve.numKeys)),
                )
            )
        iterator.next()
    return curves


def _restore_curve_times(curves):
    # In fractional units, undoing currentUnit(updateAnimation=False) can
    # shift the round-trip by a Maya tick. Restore the pre-import times exactly.
    for handle, original in curves:
        if not handle.isValid() or not handle.isAlive():
            continue
        curve = oma.MFnAnimCurve(handle.object())
        if curve.numKeys != len(original):
            raise RuntimeError(f"{curve.name()} has a different key count after undo")
        observed = [curve.input(index).asUnits(value.unit) for index, value in enumerate(original)]
        # Move earlier keys first when going left and later keys first when
        # going right, leaving space even for immediately adjacent keyframes.
        for index, value in enumerate(original):
            if value.value < observed[index]:
                curve.setInput(index, value)
        for index in reversed(range(len(original))):
            value = original[index]
            if value.value > observed[index]:
                curve.setInput(index, value)


def _restore_interaction(interaction, before, curves=()):
    enabled = cmds.undoInfo(query=True, state=True)
    cmds.undoInfo(stateWithoutFlush=False)
    try:
        if before is not None:
            _delete_nodes(_added_nodes(before).values())
        interaction.restore(curves)
    finally:
        cmds.undoInfo(stateWithoutFlush=enabled)


def camera_settings_change(package):
    current, values, _ = camera_update_settings()
    size = package.source["output_resolution"]
    return (current, resolve_maya_time_unit(package.source["display_rate"]),
            values, (size["width"], size["height"], package.frames[0]["gate"]["pixel_aspect_ratio"]))


def _scene_digest(path):
    if path is None:
        return b""
    digest = hashlib.sha256()
    try:
        with path.open("rb") as source:
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                digest.update(chunk)
    except OSError as error:
        raise ShotPackageError(_FBX_FAILED, str(error)) from error
    return digest.digest()


def _import_target(package):
    layer = _owned_layer() if package.scene_path else None
    return (imported_camera_identity(), camera_update_settings(), cmds.upAxis(query=True, axis=True),
            _text(_GROUP, _SUMMARY) if _owned_group() else None,
            (_id(layer.object()), frozenset(_layer_members(layer))) if layer else None)


def preview_shot_package(path):
    package = load_and_validate_shot_package(path)
    return ImportPreview(package, _import_target(package), camera_settings_change(package),
                         not cmds.undoInfo(query=True, redoQueueEmpty=True), _scene_digest(package.scene_path))


def apply_preview(path, preview, include_scene, require_current):
    """Only apply the package and target the artist saw in the picker."""
    package = preview.package

    def check():
        if (load_and_validate_shot_package(path) != package
                or (include_scene and _scene_digest(package.scene_path) != preview.scene_digest)
                or _import_target(package) != preview.target
                or (not cmds.undoInfo(query=True, redoQueueEmpty=True)) != preview.redo):
            raise ShotPackageError("SHOT_IMPORT_CHANGED", "")
        require_current()

    skipped = package.scene_path is not None and not include_scene
    selected = replace(package, scene_path=None) if skipped else package
    return apply_shot_package(selected, before_edit=check)


def import_shot_package(package_or_json_path):
    """Apply the cameras and optional FBX, restoring scene contents on failure."""
    return apply_shot_package(load_and_validate_shot_package(package_or_json_path))


def apply_shot_package(package, *, before_edit=None):
    """Apply a validated local or in-memory package in one Maya operation."""
    if cmds is None:
        raise ShotPackageError(_APPLY_FAILED, "shot packages must be imported inside Maya")
    up_axis = cmds.upAxis(query=True, axis=True)
    plan = build_import_plan(package, up_axis=up_axis)
    layer, scene_members = _preflight(package)
    targets, retained = _camera_targets(package, plan)
    group = _dag_path(_GROUP).node() if _owned_group() else None
    interaction = _Interaction.capture()
    before = None
    retimed_curves = ()

    def apply():
        nonlocal retimed_curves
        group_exists = cmds.objExists(_GROUP)
        if group_exists != (group is not None) or (
            group_exists and _dag_path(_GROUP).node() != group
        ):
            raise ShotPackageError(_CONFLICT, f"reserved group path {_GROUP} changed during import")
        if group is None:
            created = cmds.createNode("transform", name=f":{_GROUP[1:]}", skipSelect=True)
            group_path = _dag_path(created).fullPathName()
            if group_path != _GROUP:
                raise ShotPackageError(
                    _CONFLICT, f"could not create {_GROUP}: Maya created {group_path}"
                )
            _mark(group_path, _CAMERA_OWNED)
            for attr in _GROUP_TRANSFORM:
                cmds.setAttr(f"{group_path}.{attr}", lock=True)
        if cmds.currentUnit(query=True, time=True) != plan.time_unit:
            retimed_curves = _curve_times()
            cmds.currentUnit(time=plan.time_unit, updateAnimation=False)
        _set_render_resolution(plan.resolution, plan.pixel_aspect)
        radians = cmds.currentUnit(query=True, angle=True) == "rad"
        cameras = {
            entry.shot_id: _write_camera(
                entry, transform, shape, plan.static_camera_attributes, radians
            )
            for entry, transform, shape in targets
        }
        report = _measure(package, cameras, up_axis)
        _set_text(_GROUP, _SEQUENCE_PATH, package.source["sequence_path"])
        _set_text(_GROUP, _SHOTS_DIGEST, package.source["shots_digest"])
        _set_text(
            _GROUP,
            _SUMMARY,
            json.dumps(
                _summary(package, plan, report, retained),
                ensure_ascii=False,
                allow_nan=False,
            ),
        )
        if before is not None:
            _attach_scene(layer, added)
        interaction.restore_timeline()
        om.MGlobal.setActiveSelectionList(interaction.selection)
        # Native undo can recreate deleted FBX nodes under new UUIDs. Leave the
        # original graph untouched until all import work has succeeded.
        _delete_nodes(scene_members.values())
        return report

    # Planning and checking the targets can outlive an online request. Reject
    # it before even opening the undo chunk or entering the rollback path.
    if before_edit is not None:
        before_edit()
    had_redo = not cmds.undoInfo(query=True, redoQueueEmpty=True)
    try:
        if package.scene_path is not None:
            with _fbx_defaults():
                before = {identifier for identifier, _ in _node_ids()}
                _import_fbx(package.scene_path)
            added = _added_nodes(before)
            _require_geometry(added)
        report = _with_undo(apply, "MtoU Import Shot Package")
    except Exception as error:
        try:
            _restore_interaction(interaction, before, retimed_curves)
        except Exception as rollback:
            error = ShotPackageError(_ROLLBACK_FAILED, f"{error}; recovery failed: {rollback}")
        if not isinstance(error, ShotPackageError):
            error = ShotPackageError(_APPLY_FAILED, str(error))
        error.history_lost = ("camera_history_cleared" if before is not None else
                              "camera_redo_cleared" if had_redo and cmds.undoInfo(
                                  query=True, redoQueueEmpty=True) else "")
        raise error
    finally:
        if before is not None:
            # Maya's FBX translation already clears the prior undo history.
            # Do not leave a camera-stage undo that can expose a partial import.
            cmds.flushUndo()
    return ShotImportResult(
        read_imported_camera_state(),
        report,
        retained,
        interaction.time_unit,
        plan.time_unit,
        bool(scene_members),
        interaction.resolution[:2],
        plan.resolution,
        package.scene_path is None,
    )


def set_imported_scene_visible(visible):
    """Set the imported display layer's visibility, if it owns a scene."""
    layer, members = _scene_inventory()
    if not members:
        return False
    plug = f"{layer.name()}.visibility"
    if not cmds.getAttr(plug, settable=True) or _incoming(plug):
        raise ShotPackageError(_MODIFIED, f"{plug} is locked or driven by a scene connection")
    cmds.setAttr(plug, bool(visible))
    return True


def remove_imported_scene():
    """Remove the imported geometry and its layer without touching the cameras."""
    _require_top_level()
    layer, members = _scene_inventory()
    if layer is None:
        return 0
    interaction = _Interaction.capture()

    def remove():
        om.MGlobal.setActiveSelectionList(interaction.selection)
        _delete_nodes((*members.values(), layer.object()))

    try:
        _with_undo(remove, "MtoU Remove Imported Scene")
    except Exception as error:
        _restore_interaction(interaction, None)
        if isinstance(error, ShotPackageError):
            raise
        raise ShotPackageError(_APPLY_FAILED, str(error)) from error
    return len(members)
