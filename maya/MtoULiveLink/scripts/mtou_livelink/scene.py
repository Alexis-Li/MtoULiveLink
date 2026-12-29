# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Maya character scene capture, bind pose and evaluated sampling."""

import importlib
import math
import re
import sys
import threading
from collections import Counter
from dataclasses import dataclass
from time import perf_counter

from . import mayaapi
from .config import BIND_MATRIX_TOLERANCE, CURVE_VALUE_TOLERANCE
from .diagnostics import DIAGNOSTICS, make_diagnostic
from .install import SAMPLER_ABI
from .mayaapi import cmds, om, oma


def normalize_name(path):
    return path.rsplit("|", 1)[-1].rsplit(":", 1)[-1]


class DuplicateBoneNamesError(ValueError):
    def __init__(self, duplicate_paths):
        self.duplicate_paths = duplicate_paths
        self.paths = [path for name in sorted(duplicate_paths)
                      for path in duplicate_paths[name]]
        names = ", ".join(sorted(duplicate_paths))
        super(DuplicateBoneNamesError, self).__init__(
            "duplicate normalized bone names: {0}".format(names))


def duplicate_bone_paths(records):
    paths_by_name = {}
    for record in records:
        paths_by_name.setdefault(record["name"], []).append(record["path"])
    return {
        name: paths for name, paths in paths_by_name.items() if len(paths) > 1
    }


def build_hierarchy(root, children, allow_duplicates=False):
    records = []
    stack = [(root, -1)]
    while stack:
        path, parent = stack.pop()
        index = len(records)
        records.append({"path": path, "name": normalize_name(path), "parent": parent})
        child_paths = list(children(path) or [])
        stack.extend((child, index) for child in reversed(child_paths))
    duplicates = duplicate_bone_paths(records)
    if duplicates and not allow_duplicates:
        raise DuplicateBoneNamesError(duplicates)
    return records


def duplicate_bone_diagnostic(error):
    lines = ["Duplicate normalized bone names:"]
    for name in sorted(error.duplicate_paths):
        lines.append("{0}:".format(name))
        lines.extend("  " + path for path in error.duplicate_paths[name])
    diagnostic = make_diagnostic(
        "DUPLICATE_BONE_NAMES", str(error), details="\n".join(lines))
    diagnostic["duplicate_paths"] = list(error.paths)
    return diagnostic


def require_maya():
    if cmds is None or om is None:
        raise RuntimeError("MtoU_LiveLink must be run inside Maya 2024 on Windows (64-bit)")
    if threading.current_thread() is not threading.main_thread():
        raise RuntimeError("Maya scene capture must run on Maya\x27s main thread.")


def _require_sampling_thread():
    if threading.current_thread() is not threading.main_thread():
        raise RuntimeError("Maya scene sampling must run on Maya's main thread.")


def _native_sampler():
    _require_sampling_thread()
    try:
        native = importlib.import_module(__package__ + "._maya_pose")
    except ImportError as exc:
        raise CharacterSceneError(
            "ROLE_SETUP_FAILED",
            "The Maya 2024 Win64 sampler could not load. Reinstall the complete Maya package.",
            details=str(exc)) from exc
    if native.ABI_VERSION != SAMPLER_ABI:
        raise CharacterSceneError(
            "ROLE_SETUP_FAILED",
            "The Maya sampler version differs from the package. "
            "Reinstall the complete Maya package.")
    return native


def dag_path(path):
    selection = om.MSelectionList()
    selection.add(path)
    return selection.getDagPath(0)


def transform_leads_to_joint(path):
    return bool(cmds.listRelatives(
        path, allDescendents=True, fullPath=True, type="joint"))


def maya_children(path):
    children = cmds.listRelatives(path, children=True, fullPath=True) or []
    result = []
    for child in children:
        try:
            node_type = cmds.nodeType(child)
        except (RuntimeError, ValueError):
            continue
        if node_type == "joint":
            result.append(child)
        elif node_type == "transform":
            if transform_leads_to_joint(child):
                result.append(child)
        # Other DAG types (mesh shapes, constraints, controllers) never
        # publish; joints beneath them are reported by
        # ensure_complete_capture instead of being silently pruned.
    return result


def describe_incomplete_joint(root, joint_path, published):
    current = joint_path
    while current != root:
        parents = cmds.listRelatives(current, parent=True, fullPath=True) or []
        if not parents:
            return ("joint {0} has no parent chain reaching selected root {1}".format(
                joint_path, root))
        parent = parents[0]
        if parent not in published:
            try:
                parent_type = cmds.nodeType(parent)
            except (RuntimeError, ValueError):
                parent_type = "unknown"
            if parent_type not in ("joint", "transform"):
                return ("joint {0} passes through {1} ({2}); "
                        "only joint/transform intermediates can be published".format(
                    joint_path, parent, parent_type))
            return ("joint {0} via unpublished {1} ({2}) was not captured".format(
                joint_path, parent, parent_type))
        current = parent
    return "joint {0} was not captured".format(joint_path)


def ensure_complete_capture(root, bones):
    published = set(bone["path"] for bone in bones)
    joints = cmds.listRelatives(
        root, allDescendents=True, fullPath=True, type="joint") or []
    for joint_path in sorted([root] + list(joints)):
        if joint_path in published:
            continue
        reason = describe_incomplete_joint(root, joint_path, published)
        message = "skeleton under {0} is missing joint {1}".format(root, joint_path)
        details = "{0}; {1}".format(message, reason)
        raise CharacterSceneError(
            "INCOMPLETE_SKELETON", message, details=details,
            context={"root": root, "missing_joint": joint_path})


def selected_root():
    selected = cmds.ls(selection=True, long=True) or []
    if len(selected) != 1 or cmds.nodeType(selected[0]) != "joint":
        raise CharacterSceneError("INVALID_CHARACTER_ROOT")
    return selected[0]


def long_transform(node):
    matches = cmds.ls(node, long=True) or []
    if len(matches) != 1:
        raise CharacterSceneError(
            "INVALID_DISPLAY", context={"reason": "display_node_unresolved", "path": node})
    path = matches[0]
    if cmds.nodeType(path) in ("mesh", "nurbsCurve"):
        parents = cmds.listRelatives(path, parent=True, fullPath=True) or []
        if not parents:
            raise CharacterSceneError(
                "INVALID_DISPLAY", context={"reason": "display_parent_missing", "path": path})
        path = parents[0]
    if cmds.nodeType(path) != "transform":
        raise CharacterSceneError(
            "INVALID_DISPLAY", context={"reason": "display_node_type", "path": path})
    return path


def namespace(path):
    leaf = path.rsplit("|", 1)[-1]
    return leaf.rsplit(":", 1)[0] if ":" in leaf else ""


def top_level(path):
    parts = [part for part in path.split("|") if part]
    return "|" + parts[0] if parts else path


def outfit_enum_entries(definition):
    entries = definition.split(":") if definition else []
    return entries if any(re.match(r"(?i)^clothes", entry) for entry in entries) else []


def enum_attributes(node):
    candidates = []
    for attribute in cmds.listAttr(node, userDefined=True) or []:
        plug = node + "." + attribute
        if cmds.getAttr(plug, type=True) != "enum":
            continue
        definitions = cmds.attributeQuery(attribute, node=node, listEnum=True) or []
        entries = outfit_enum_entries(definitions[0] if definitions else "")
        if entries:
            candidates.append({"attribute": attribute, "entries": entries, "plug": plug})
    return candidates


def display_candidates(root):
    top = top_level(root)
    descendants = cmds.listRelatives(top, allDescendents=True, fullPath=True,
                                     type="transform") or []
    expected_namespace = namespace(root)
    candidates = []
    for node in descendants:
        leaf = node.rsplit("|", 1)[-1]
        if normalize_name(leaf).lower() != "display_ctrl":
            continue
        if namespace(node) == expected_namespace:
            candidates.append(node)
    return sorted(candidates)


def current_enum_label(display):
    value = int(cmds.getAttr(display["plug"]))
    entries = display["entries"]
    return entries[value] if 0 <= value < len(entries) else str(value)


def effective_mesh_transform(geometry):
    paths = cmds.ls(geometry, long=True) or []
    if not paths:
        return None
    path = paths[0]
    if cmds.nodeType(path) != "mesh":
        shapes = cmds.listRelatives(path, shapes=True, fullPath=True, type="mesh") or []
        return path if visible_mesh_shapes(shapes) else None
    return path.rsplit("|", 1)[0] if visible_mesh_shapes([path]) else None


def skinned_mesh_candidates(bone_paths):
    """Find the exact skin output shapes, including hidden paths and instances."""
    skin_clusters = set()
    for path in bone_paths:
        skin_clusters.update(cmds.listConnections(path, type="skinCluster") or [])
    shapes = set()
    for skin_cluster in sorted(skin_clusters):
        selection = om.MSelectionList()
        selection.add(skin_cluster)
        function = oma.MFnSkinCluster(selection.getDependNode(0))
        for output in function.getOutputGeometry():
            if output.hasFn(om.MFn.kMesh):
                shapes.update(path.fullPathName() for path in om.MDagPath.getAllPathsTo(output))
    return sorted(shapes)


def visible_skinned_meshes(bone_paths):
    return mesh_transforms(visible_mesh_shapes(skinned_mesh_candidates(bone_paths)))


def mesh_transforms(shapes):
    return sorted({shape.rsplit("|", 1)[0] for shape in shapes})


def visible_mesh_shapes(candidates):
    """Keep every visible instance path, including multi-shape transforms."""
    paths = tuple(candidates)
    native = _native_sampler()
    mask = native.visible_mask(native.bind_visibility(paths))
    return [path for path, visible in zip(paths, mask) if visible]


def mesh_identities(mesh_paths):
    return tuple(sorted({cmds.ls(path, uuid=True)[0] for path in mesh_paths}))


def mesh_label(mesh_paths):
    """Use the shortest unambiguous DAG suffix, in deterministic path order."""
    paths = sorted(set(mesh_paths))
    labels = []
    for path in paths:
        parts = path.strip("|").split("|")
        for length in range(1, len(parts) + 1):
            suffix = "|".join(parts[-length:])
            if sum(other == "|" + suffix or other.endswith("|" + suffix)
                   for other in paths) == 1:
                break
        labels.append(suffix)
    return ", ".join(labels)


def skin_clusters_for_meshes(mesh_paths):
    skin_clusters = set()
    for mesh_path in mesh_paths:
        skin_clusters.update(
            node for node in cmds.listHistory(mesh_path, pruneDagObjects=True) or []
            if cmds.nodeType(node) == "skinCluster")
    return sorted(skin_clusters)


def matrix_attr(plug):
    value = cmds.getAttr(plug)
    if isinstance(value, (list, tuple)) and len(value) == 1:
        value = value[0]
    return om.MMatrix(value)


def matrix_is_finite(matrix):
    return all(math.isfinite(float(value)) for value in matrix)


def matrix_is_equivalent(left, right, tolerance=BIND_MATRIX_TOLERANCE):
    return all(abs(float(a) - float(b)) <= tolerance for a, b in zip(left, right))


class BindPoseError(ValueError):
    pass


class BindMatrixCandidate(object):
    SKIN_CLUSTER = "skinCluster"
    DAG_POSE = "dagPose"

    def __init__(self, kind, source, matrix, influence_count=0):
        self.kind = kind
        self.source = source
        self.matrix = matrix
        self.influence_count = int(influence_count)


_AFFINE_COLUMN = (3, 7, 11, 15)
_AFFINE_VALUES = (0.0, 0.0, 0.0, 1.0)
# Both dagPose and bindPreMatrix can store Maya's previous inverse calculation.
# A small double-precision allowance covers that stored homogeneous-column noise.
_BIND_AFFINE_ROUNDOFF = 64 * sys.float_info.epsilon


def _with_affine_column(matrix):
    values = list(matrix)
    for index, value in zip(_AFFINE_COLUMN, _AFFINE_VALUES):
        values[index] = value
    return om.MMatrix(values)


def _stored_bind_matrix(matrix, bone_path, source):
    if not matrix_is_finite(matrix):
        raise BindPoseError(
            "bone {0} has non-finite bind matrix from {1}".format(
                bone_path, source))
    column = tuple(matrix[index] for index in _AFFINE_COLUMN)
    if column == _AFFINE_VALUES:
        return matrix
    if any(abs(value - expected) > _BIND_AFFINE_ROUNDOFF
           for value, expected in zip(column, _AFFINE_VALUES)):
        raise BindPoseError(
            "bone {0} has non-affine bind matrix from {1}".format(bone_path, source))
    return _with_affine_column(matrix)


def matrix_inverse(matrix, bone_path, source):
    determinant = float(matrix.det4x4())
    if not math.isfinite(determinant) or determinant == 0.0:
        raise BindPoseError(
            "bone {0} has non-invertible bind matrix from {1}".format(
                bone_path, source))
    inverse = matrix.inverse()
    if not matrix_is_finite(inverse):
        raise BindPoseError(
            "bone {0} has non-finite inverse bind matrix from {1}".format(
                bone_path, source))
    # The inverse of an affine input is affine. Maya's general inverse may
    # leave numerical residue in its homogeneous column.
    return _with_affine_column(inverse)


def highest_priority_bind_candidates(records):
    dag_pose_records = [
        record for record in records
        if record.kind == BindMatrixCandidate.DAG_POSE]
    if dag_pose_records:
        return dag_pose_records
    largest_influence_count = max(record.influence_count for record in records)
    return [record for record in records
            if record.influence_count == largest_influence_count]


def select_bind_world_candidate(bone_path, records):
    preferred = highest_priority_bind_candidates(records)
    selected = preferred[0]
    if any(not matrix_is_equivalent(selected.matrix, record.matrix)
           for record in preferred[1:]):
        sources = ", ".join(sorted(record.source for record in preferred))
        raise BindPoseError(
            "bone {0} has conflicting equally ranked bind matrices: {1}".format(
                bone_path, sources))
    conflict = any(not matrix_is_equivalent(selected.matrix, record.matrix)
                   for record in records)
    return selected.matrix, conflict


def bind_world_candidates(subject):
    candidates = dict((bone["path"], []) for bone in subject["bones"])
    bone_paths = set(candidates)
    for skin_cluster in skin_clusters_for_meshes(subject.get("mesh_shapes", subject["meshes"])):
        selection = om.MSelectionList()
        selection.add(skin_cluster)
        function = oma.MFnSkinCluster(selection.getDependNode(0))
        influences = function.influenceObjects()
        for influence in influences:
            path = influence.fullPathName()
            if path not in bone_paths:
                continue
            logical_index = function.indexForInfluenceObject(influence)
            plug = "{0}.bindPreMatrix[{1}]".format(skin_cluster, logical_index)
            pre_bind = _stored_bind_matrix(matrix_attr(plug), path, plug)
            candidates[path].append(BindMatrixCandidate(
                BindMatrixCandidate.SKIN_CLUSTER,
                plug,
                matrix_inverse(pre_bind, path, plug),
                influence_count=len(influences)))

    for bone in subject["bones"]:
        if cmds.nodeType(bone["path"]) != "joint":
            # Structural transforms have no joint bindPose/dagPose; when they
            # are not skin influences they fall back to the capture-time
            # matrix pair.
            continue
        plug = bone["path"] + ".bindPose"
        for pose_plug in cmds.listConnections(
                plug, source=False, destination=True, plugs=True) or []:
            pose = pose_plug.split(".", 1)[0]
            if cmds.nodeType(pose) == "dagPose" and cmds.getAttr(pose + ".bindPose"):
                # The joint-connected dagPose is the pose Go to Bind Pose
                # restores and the most likely Skeletal Mesh export pose.
                matrix = _stored_bind_matrix(matrix_attr(pose_plug), bone["path"], pose_plug)
                matrix_inverse(matrix, bone["path"], pose_plug)
                candidates[bone["path"]].append(BindMatrixCandidate(
                    BindMatrixCandidate.DAG_POSE, pose_plug, matrix))
    return candidates


def _capture_bind_world_inputs(subject, previous_fallbacks):
    candidates = bind_world_candidates(subject)
    bones = subject["bones"]
    bone_ids = subject["bone_ids"]
    identity_keys = [(node, bone_ids[bone["parent"]] if bone["parent"] >= 0 else None)
                     for node, bone in zip(bone_ids, bones)]
    key_counts = Counter(identity_keys)
    instance_paths = []
    bind_inputs = []
    fallbacks = {}
    conflicts = 0
    for i, bone in enumerate(bones):
        parent = bone["parent"]
        instance = (instance_paths[parent] if parent >= 0 else ()) + (bone_ids[i],)
        instance_paths.append(instance)
        records = candidates[bone["path"]]
        if records:
            matrix, conflict = select_bind_world_candidate(bone["path"], records)
            conflicts += int(conflict)
            bind_inputs.append((tuple(matrix), None))
        else:
            # Keep both raw inputs across outfit and layout refreshes for the
            # same Maya nodes. A later evaluated pose cannot become the bind.
            key = identity_keys[i]
            prior_instances = previous_fallbacks.get(key, {})
            pair = prior_instances.get(instance)
            if pair is None and key_counts[key] == 1 and len(prior_instances) == 1:
                # A sole path keeps its first binding sample when an ancestor moves.
                pair = next(iter(prior_instances.values()))
            if pair is None:
                parent_world = (bones[parent]["dag_path"].inclusiveMatrix()
                                if parent >= 0 else om.MMatrix())
                pair = (tuple(bone["dag_path"].inclusiveMatrix()), tuple(parent_world))
            fallbacks.setdefault(key, {})[instance] = pair
            bind_inputs.append(pair)
    return bind_inputs, conflicts, fallbacks


def discover_curve_plugs(bone_paths, visible_meshes=None, previous_curves=()):
    if visible_meshes is None:
        visible_meshes = visible_mesh_shapes(skinned_mesh_candidates(bone_paths))
    deformers = set()
    for geometry in visible_meshes:
        deformers.update(node for node in cmds.listHistory(geometry, pruneDagObjects=True) or []
                         if cmds.nodeType(node) == "blendShape")
    curves = []
    for deformer in sorted(deformers):
        aliases = cmds.aliasAttr(deformer, query=True) or []
        if not aliases:
            continue
        deformer_uuid = cmds.ls(deformer, uuid=True)[0]
        for alias, attribute in zip(aliases[0::2], aliases[1::2]):
            match = re.match(r"(?:weight|w)\[(\d+)\]$", attribute)
            if match:
                index = int(match.group(1))
                curves.append({"name": alias, "plug": deformer + "." + attribute,
                               "sort": (deformer, index), "id": (deformer_uuid, index)})
    curves.sort(key=lambda curve: curve["sort"])
    previous_references = {curve["name"]: curve["reference_id"] for curve in previous_curves}
    by_name = {}
    for curve in curves:
        name, plug, plug_id = curve["name"], curve["plug"], curve["id"]
        group = by_name.get(name)
        if group is None:
            by_name[name] = {"name": name, "plugs": [plug], "reference_id": plug_id}
        elif plug_id == previous_references.get(name):
            # Sampling publishes the first plug and checks the others against it.
            group["plugs"].insert(0, plug)
            group["reference_id"] = plug_id
        else:
            group["plugs"].append(plug)
    if by_name.keys() == previous_references.keys():
        return [by_name[name] for name in previous_references]
    return list(by_name.values())


def capture_subject(root=None, bind_fallbacks=None, previous_curves=()):
    require_maya()
    root = root or selected_root()
    bones = build_hierarchy(root, maya_children, allow_duplicates=True)
    ensure_complete_capture(root, bones)
    for bone in bones:
        bone["dag_path"] = dag_path(bone["path"])
    shapes = visible_mesh_shapes(skinned_mesh_candidates([bone["path"] for bone in bones]))
    mesh_paths = mesh_transforms(shapes)
    if not mesh_paths:
        raise ValueError("NO_VISIBLE_SKINNED_MESH")
    subject = {"root": root, "bones": bones,
               "bone_ids": tuple(om.MFnDependencyNode(bone["dag_path"].node()).uuid().asString()
                                 for bone in bones),
               "meshes": mesh_paths,
               "mesh_shapes": shapes,
               "curves": discover_curve_plugs(
                   [bone["path"] for bone in bones], shapes, previous_curves)}
    bind_inputs, conflicts, fallbacks = _capture_bind_world_inputs(
        subject, bind_fallbacks or {})
    subject["bind_world_inputs"] = bind_inputs
    subject["bind_conflict_count"] = conflicts
    subject["bind_fallbacks"] = fallbacks
    subject["native_pose"] = _native_sampler().bind_pose(
        tuple(bone["path"] for bone in bones),
        tuple((curve["name"], tuple(curve["plugs"])) for curve in subject["curves"]),
        CURVE_VALUE_TOLERANCE)
    return subject


class CharacterSceneError(RuntimeError):
    def __init__(self, code, message="", details="", context=None,
                 duplicate_paths=None):
        self._code = code
        self._message = message or code
        self._details = details or self._message
        self._context = dict(context or {})
        self._duplicate_paths = tuple(duplicate_paths or ())
        super(CharacterSceneError, self).__init__(self._message)

    @property
    def code(self):
        return self._code

    @property
    def message(self):
        return self._message

    @property
    def details(self):
        return self._details

    @property
    def context(self):
        return dict(self._context)

    @property
    def duplicate_paths(self):
        return self._duplicate_paths


class CharacterSnapshot(object):
    def __init__(self, revision, root, outfit, bones, curve_names,
                 duplicate_paths=(), mesh_paths=(), bind_world_inputs=(),
                 bind_conflict_count=0, mesh_identities=()):
        self._revision = int(revision)
        self._root = root
        self._outfit = outfit
        self._bones = tuple((name, int(parent)) for name, parent in bones)
        self._curve_names = tuple(curve_names)
        self._duplicate_paths = tuple(duplicate_paths)
        self._mesh_paths = tuple(mesh_paths)
        self._mesh_identities = tuple(mesh_identities)
        self._bind_conflict_count = int(bind_conflict_count)
        self._bind_world_inputs = tuple(
            (tuple(world), None if parent is None else tuple(parent))
            for world, parent in bind_world_inputs)
        if len(self._bind_world_inputs) != len(self._bones):
            raise ValueError("bind pose count must match skeleton bone count")

    @property
    def revision(self):
        return self._revision

    @property
    def root(self):
        return self._root

    @property
    def outfit(self):
        return self._outfit

    @property
    def bones(self):
        return self._bones

    @property
    def curve_names(self):
        return self._curve_names

    @property
    def duplicate_paths(self):
        return self._duplicate_paths

    @property
    def mesh_paths(self):
        return self._mesh_paths

    @property
    def mesh_identities(self):
        return self._mesh_identities

    @property
    def bind_world_inputs(self):
        return self._bind_world_inputs

    @property
    def bind_conflict_count(self):
        return self._bind_conflict_count


@dataclass(frozen=True)
class CharacterWorldFrame:
    """One frozen pose in snapshot order, safe to pass to the sender thread."""

    _origin: object
    revision: int
    matrix_bytes: bytes
    curve_bytes: bytes


class CharacterSceneEvent(object):
    def __init__(self, kind, snapshot=None, error=None):
        self._kind = kind
        self._snapshot = snapshot
        self._error = error

    @property
    def kind(self):
        return self._kind

    @property
    def snapshot(self):
        return self._snapshot

    @property
    def error(self):
        return self._error


class CharacterScene(object):
    """Owns one configured, sampleable Maya character scene."""

    def __init__(self, root, display, display_attribute, on_event):
        self._root = root
        self._display_path = display
        self._display_attribute = display_attribute
        self._on_event = on_event
        self._subject = None
        self._snapshot = None
        self._callback_ids = []
        self._input_callback_ids = []
        self._candidate_paths = ()
        self._candidate_uuids = ()
        self._native = None
        self._visibility = None
        self._visibility_mask = None
        self._visible_mesh_paths = ()
        self._visible_mesh_ids = ()
        self._mesh_outfit = ""
        self._display_input = None
        self._display_definition = None
        self._display_entries = ()
        self._sample_origin = object()
        self._graph_dirty = False
        self._paths_dirty = False
        self._refresh_token = None
        self._root_dag = None
        self._root_handle = None
        self._display_dag = None
        self._refreshing = False
        self._closed = False
        self._terminal_error = None
        self._cleanup_error = None

    @classmethod
    def capture(cls, root, display=None, display_attribute=None, on_event=None,
                display_optional=True, saved_display_uuid=None, discover_display=True):
        """Capture one object scene.

        Display is an optional label source for both primary and secondary
        objects. ``display_optional`` remains accepted for existing callers.
        """
        require_maya()
        scene = None
        try:
            root = cls._resolve_root(root)
            if saved_display_uuid is not None:
                display, display_attribute = cls._resolve_saved_display(
                    root, saved_display_uuid, display_attribute)
            elif display is not None or discover_display:
                display, display_attribute = cls._resolve_display(
                    root, display, display_attribute, display_optional)
            scene = cls(root, display, display_attribute, on_event)
            scene._commit_capture(revision=1)
            scene._register_callbacks()
            return scene
        except CharacterSceneError:
            if scene is not None:
                scene.close()
            raise
        except (RuntimeError, ValueError) as exc:
            if scene is not None:
                scene.close()
            raise cls._wrap_error("ROLE_SETUP_FAILED", exc)

    @staticmethod
    def _resolve_root(root):
        matches = cmds.ls(root, long=True) or []
        if len(matches) != 1 or cmds.nodeType(matches[0]) != "joint":
            raise CharacterSceneError(
                "INVALID_CHARACTER_ROOT", context={"reason": "root_node_invalid", "path": root})
        return matches[0]

    @staticmethod
    def _resolve_display(root, display, display_attribute, display_optional=True):
        del display_optional
        if display is None:
            candidates = [(node, attributes[0]["attribute"])
                          for node in display_candidates(root)
                          for attributes in [enum_attributes(node)]
                          if len(attributes) == 1]
            if len(candidates) != 1:
                return None, None
            display, inferred_attribute = candidates[0]
            if display_attribute is None:
                display_attribute = inferred_attribute
        else:
            try:
                display = long_transform(display)
            except (RuntimeError, ValueError) as exc:
                raise CharacterScene._wrap_error("INVALID_DISPLAY", exc)
        role_top = top_level(root)
        if display != role_top and not display.startswith(role_top + "|"):
            raise CharacterSceneError(
                "INVALID_DISPLAY",
                context={"reason": "display_group_mismatch", "path": display, "root": root})
        if namespace(display) != namespace(root):
            raise CharacterSceneError(
                "INVALID_DISPLAY",
                context={"reason": "display_namespace_mismatch", "path": display, "root": root})
        attributes = enum_attributes(display)
        by_name = dict((item["attribute"], item) for item in attributes)
        if display_attribute is None:
            if not attributes:
                raise CharacterSceneError(
                    "DISPLAY_ENUM_MISSING",
                    context={"reason": "display_enum_missing", "path": display})
            if len(attributes) > 1:
                raise CharacterSceneError(
                    "AMBIGUOUS_DISPLAY_ATTRIBUTE",
                    context={"attribute_candidates": tuple(sorted(by_name))})
            display_attribute = attributes[0]["attribute"]
        if display_attribute not in by_name:
            raise CharacterSceneError(
                "INVALID_DISPLAY_ATTRIBUTE",
                context={"reason": "display_attribute_invalid", "path": display,
                         "attribute": display_attribute,
                         "attribute_candidates": tuple(sorted(by_name))})
        return display, display_attribute

    @classmethod
    def _resolve_saved_display(cls, root, display_uuid, display_attribute):
        # Recovery may follow a rename, deletion, or replacement of the
        # explicitly selected label source. Only the same usable node qualifies.
        matches = cmds.ls(display_uuid, long=True) or []
        if len(matches) == 1:
            try:
                return cls._resolve_display(root, matches[0], display_attribute)
            except CharacterSceneError as error:
                if error.code not in ("INVALID_DISPLAY", "INVALID_DISPLAY_ATTRIBUTE",
                                      "DISPLAY_ENUM_MISSING", "AMBIGUOUS_DISPLAY_ATTRIBUTE"):
                    raise
        return None, None

    @staticmethod
    def _wrap_error(code, error):
        if isinstance(error, CharacterSceneError):
            return error
        return CharacterSceneError(code, str(error), details=str(error))

    def _display_record(self):
        if self._display_path is None:
            return None
        for record in enum_attributes(self._display_path):
            if record["attribute"] == self._display_attribute:
                return record
        return None

    def _capture_values(self, revision):
        try:
            previous_subject = self._subject or {}
            subject = capture_subject(
                self._root, previous_subject.get("bind_fallbacks"),
                previous_subject.get("curves", ()))
            record = self._display_record()
            outfit = (current_enum_label(record) if record is not None
                      else mesh_label(subject["meshes"]))
        except BindPoseError as exc:
            raise self._wrap_error("BIND_POSE_INVALID", exc)
        except (RuntimeError, ValueError) as exc:
            code = str(exc) if str(exc) in DIAGNOSTICS else "ROLE_SETUP_FAILED"
            raise self._wrap_error(code, exc)
        duplicates = duplicate_bone_paths(subject["bones"])
        duplicate_paths = [path for name in sorted(duplicates)
                           for path in duplicates[name]]
        snapshot = CharacterSnapshot(
            revision,
            self._root,
            outfit,
            [(bone["name"], bone["parent"]) for bone in subject["bones"]],
            [curve["name"] for curve in subject["curves"]],
            duplicate_paths,
            subject["meshes"],
            subject["bind_world_inputs"],
            subject.get("bind_conflict_count", 0),
            mesh_identities(subject["mesh_shapes"]))
        return subject, snapshot

    def _commit_capture(self, revision):
        subject, snapshot = self._capture_values(revision)
        self._subject = subject
        self._snapshot = snapshot

    def _register_callbacks(self):
        try:
            self._root_dag = self._subject["bones"][0]["dag_path"]
            root_node = self._root_dag.node()
            self._root_handle = om.MObjectHandle(root_node)
            self._callback_ids.append(om.MNodeMessage.addNodeDestroyedCallback(
                root_node, self._on_root_destroyed))
            if self._display_path is not None:
                self._display_dag = dag_path(self._display_path)
            self._callback_ids.append(om.MDagMessage.addAllDagChangesCallback(
                self._on_graph_changed))
            for node_type in ("skinCluster", "mesh", "joint", "blendShape", "displayLayer"):
                self._callback_ids.append(om.MDGMessage.addNodeAddedCallback(
                    self._on_graph_changed, node_type))
                self._callback_ids.append(om.MDGMessage.addNodeRemovedCallback(
                    self._on_graph_changed, node_type))
            for event in ("Undo", "Redo"):
                self._callback_ids.append(om.MEventMessage.addEventCallback(
                    event, self._on_graph_changed))
            for event in (om.MSceneMessage.kBeforeNew, om.MSceneMessage.kBeforeOpen):
                self._callback_ids.append(om.MSceneMessage.addCallback(
                    event, self._on_root_destroyed))
            self._rebuild_input_observers()
        except (RuntimeError, ValueError) as exc:
            self._remove_callbacks()
            raise self._wrap_error("ROLE_SETUP_FAILED", exc)

    def snapshot(self):
        self._ensure_available()
        return self._snapshot

    def refresh_for_restart(self):
        """Capture the current evaluated inputs before preparing a restart."""
        if not self._refreshing:
            self._ensure_available()
            self._check_evaluated_inputs()
        if self._refresh_token is not None or self._refreshing:
            self._refresh_inputs()
        return self.snapshot()

    def set_display_controller(self, display, display_attribute=None):
        """Choose a label source without replacing the captured character."""
        self._ensure_available()
        display, attribute = self._resolve_display(self._root, display, display_attribute)
        self._set_display_label_source(display, attribute)

    @property
    def display_binding(self):
        return self._display_path, self._display_attribute

    def clear_display_controller(self):
        """Use the mesh names while the chosen Display controller is unavailable."""
        self._ensure_available()
        self._set_display_label_source(None, None)

    def _set_display_label_source(self, display, attribute):
        self._display_path, self._display_attribute = display, attribute
        self._display_dag = dag_path(display) if display is not None else None
        self._rebuild_input_observers()
        self._queue_refresh()

    def sample_world(self, previous=None, timings=None):
        """Read one full world-matrix and curve sample on Maya's main thread."""
        _require_sampling_thread()
        started = perf_counter() if timings is not None else None
        self._ensure_available()
        self._check_evaluated_inputs()
        self._ensure_available()
        revision, subject = self._snapshot.revision, self._subject
        try:
            if timings is not None:
                timings("inputs", perf_counter() - started)
                started = perf_counter()
            matrices, curves = self._native.sample(subject["native_pose"])
            if timings is not None:
                timings("matrices_curves", perf_counter() - started)
                started = perf_counter()
            unchanged = (previous is not None and previous._origin is self._sample_origin
                         and previous.revision == revision
                         and previous.matrix_bytes == matrices and previous.curve_bytes == curves)
            if timings is not None:
                timings("compare", perf_counter() - started)
            if unchanged:
                return previous
            return CharacterWorldFrame(self._sample_origin, revision, matrices, curves)
        except (RuntimeError, ValueError) as exc:
            raise self._wrap_error("SAMPLING_FAILED", exc)

    def close(self):
        if self._closed:
            return
        self._closed = True
        self._refresh_token = None
        self._refreshing = False
        self._remove_callbacks()
        self._subject = None
        if self._terminal_error is None:
            self._terminal_error = CharacterSceneError(
                "CHARACTER_SCENE_CLOSED", "The character scene is closed.")

    def _ensure_available(self):
        if self._terminal_error is not None:
            raise self._terminal_error
        if self._closed:
            raise CharacterSceneError(
                "CHARACTER_SCENE_CLOSED", "The character scene is closed.")
        if self._refreshing:
            raise CharacterSceneError(
                "CHARACTER_SCENE_REFRESHING", "The character scene is refreshing.")

    def _remove_callbacks(self):
        callback_ids = self._callback_ids + self._input_callback_ids
        self._callback_ids, self._input_callback_ids = [], []
        self._candidate_paths = ()
        self._candidate_uuids = ()
        self._visibility = None
        self._visibility_mask = None
        self._display_input = None
        self._remove_callback_ids(callback_ids)

    def _remove_callback_ids(self, callback_ids):
        for callback_id in callback_ids:
            try:
                om.MMessage.removeCallback(callback_id)
            except RuntimeError as exc:
                if self._cleanup_error is None:
                    self._cleanup_error = exc

    def _emit(self, event):
        if self._on_event is None:
            return
        try:
            self._on_event(event)
        except Exception as exc:
            if cmds is not None:
                try:
                    cmds.warning(
                        "MtoU_LiveLink character event callback failed: {0}".format(exc))
                except Exception:
                    pass

    def _rebuild_input_observers(self):
        old_ids, self._input_callback_ids = self._input_callback_ids, []
        self._remove_callback_ids(old_ids)
        self._update_paths()
        bones = build_hierarchy(self._root, maya_children, allow_duplicates=True)
        candidates = skinned_mesh_candidates([bone["path"] for bone in bones])
        self._candidate_paths = tuple(candidates)
        self._candidate_uuids = tuple(cmds.ls(path, uuid=True)[0] for path in candidates)
        self._native = _native_sampler()
        self._visibility = self._native.bind_visibility(self._candidate_paths)
        self._visibility_mask = None
        self._cache_display_input()
        nodes = set(candidates + [bone["path"] for bone in bones])
        if self._display_path is not None:
            nodes.add(self._display_dag.fullPathName())
            self._input_callback_ids.append(om.MNodeMessage.addNodeDestroyedCallback(
                self._display_dag.node(), self._on_display_destroyed))
        for path in list(nodes):
            current = path
            while current:
                nodes.add(current)
                current = current.rsplit("|", 1)[0]
        # Observe outputs, ancestors, hidden variants and their deformation
        # inputs. Layer membership itself can change, so observe layers too.
        for path in candidates:
            nodes.update(cmds.listHistory(path, pruneDagObjects=True) or [])
        nodes.update(cmds.ls(type="displayLayer") or [])
        for path in sorted(nodes):
            selection = om.MSelectionList()
            selection.add(path)
            node = selection.getDependNode(0)
            self._input_callback_ids.append(om.MNodeMessage.addAttributeChangedCallback(
                node, self._on_input_changed))
            self._input_callback_ids.append(om.MNodeMessage.addNameChangedCallback(
                node, self._on_name_changed))

    def _on_name_changed(self, node, *unused):
        if self._closed:
            return
        if any(node == bone["dag_path"].node() for bone in self._subject["bones"]):
            self._on_graph_changed()
            return
        self._paths_dirty = True
        self._queue_refresh()

    def _on_input_changed(self, message, plug, other_plug, client_data):
        del other_plug, client_data
        if self._closed or self._terminal_error is not None:
            return
        graph_messages = (om.MNodeMessage.kConnectionMade | om.MNodeMessage.kConnectionBroken
                          | om.MNodeMessage.kAttributeAdded | om.MNodeMessage.kAttributeRemoved
                          | om.MNodeMessage.kAttributeRenamed)
        if message & graph_messages:
            self._on_graph_changed()
            return
        if not message & om.MNodeMessage.kAttributeSet:
            return
        attribute = plug.partialName(useLongNames=True).split("[", 1)[0].split(".", 1)[0]
        if attribute in ("bindPreMatrix", "bindPose", "attributeAliasList"):
            self._on_graph_changed()
            return
        if attribute in ("worldMatrix", "matrix"):
            # Bone animation changes worldMatrix continually; bind inputs are
            # meaningful only on dependency nodes (skinCluster / dagPose).
            if om.MFnDependencyNode(plug.node()).typeName in ("skinCluster", "dagPose"):
                self._on_graph_changed()
            return
        if attribute not in ("visibility", "lodVisibility", "overrideEnabled",
                             "overrideVisibility", "intermediateObject", "drawInfo",
                             "displayType", "overrideDisplayType", self._display_attribute):
            return
        self._queue_refresh()

    def _on_graph_changed(self, *unused):
        if self._closed:
            return
        self._graph_dirty = True
        self._queue_refresh()

    def _queue_refresh(self):
        if self._closed or self._refresh_token is not None:
            return
        token = self._refresh_token = object()
        mayaapi.run_deferred(lambda: self._refresh_inputs(token), cmds.evalDeferred)

    def _begin_change(self):
        if not self._refreshing:
            self._refreshing = True
            self._emit(CharacterSceneEvent(
                "character_change_started", snapshot=self._snapshot))

    def _cache_display_input(self):
        self._display_input = None
        self._display_definition = None
        self._display_entries = ()
        if self._display_path is not None and self._display_attribute is not None:
            node = om.MFnDependencyNode(self._display_dag.node())
            if node.hasAttribute(self._display_attribute):
                plug = node.findPlug(self._display_attribute, False)
                if plug.attribute().hasFn(om.MFn.kEnumAttribute):
                    self._display_input = plug

    def _read_outfit_label(self):
        if self._display_input is None:
            return self._mesh_outfit
        # Maya 2024 emits no attribute-change callback for edits to enum
        # definitions. Read this one definition when a label source is set.
        definition = cmds.attributeQuery(
            self._display_attribute, node=self._display_path, listEnum=True) or ()
        if definition != self._display_definition:
            self._display_definition = definition
            self._display_entries = outfit_enum_entries(definition[0] if definition else "")
        if not self._display_entries:
            return self._mesh_outfit
        value = self._display_input.asInt()
        entries = self._display_entries
        return entries[value] if 0 <= value < len(entries) else str(value)

    def _visible_inputs(self):
        mask = self._native.visible_mask(self._visibility)
        if mask != self._visibility_mask:
            visible = [(path, identity) for path, identity, show
                       in zip(self._candidate_paths, self._candidate_uuids, mask) if show]
            self._visible_mesh_paths = tuple(mesh_transforms(path for path, _ in visible))
            self._visible_mesh_ids = tuple(sorted({identity for _, identity in visible}))
            self._mesh_outfit = mesh_label(self._visible_mesh_paths)
            self._visibility_mask = mask
        return self._visible_mesh_paths, self._visible_mesh_ids, self._read_outfit_label()

    def _update_paths(self):
        path = (self._root_dag.fullPathName()
                if self._root_handle.isValid() and self._root_dag.isValid() else None)
        if not path:
            raise CharacterSceneError(
                "CHARACTER_ROOT_DESTROYED", "The character root was deleted or unloaded.")
        self._root = path
        if self._display_dag is not None:
            path = self._display_dag.fullPathName() if self._display_dag.isValid() else None
            self._display_path = path or None

    def _check_evaluated_inputs(self):
        # Visibility can be animated or driven without an attribute-set event.
        # Only cached candidates are queried on the normal per-frame path.
        if self._graph_dirty or self._paths_dirty:
            self._refresh_inputs()
            return
        try:
            meshes, identities, outfit = self._visible_inputs()
            if identities != self._snapshot.mesh_identities:
                self._begin_change()
            if (self._refreshing or tuple(meshes) != self._snapshot.mesh_paths
                    or outfit != self._snapshot.outfit):
                self._queue_refresh()
        except (RuntimeError, ValueError) as exc:
            self._invalidate(self._wrap_error("ROLE_SETUP_FAILED", exc))

    def _refresh_inputs(self, token=None):
        if self._closed or (token is not None and token is not self._refresh_token):
            return
        # A synchronous refresh consumes the queued request as well. Its
        # deferred callback must leave any later request's dirty state alone.
        self._refresh_token = None
        previous = self._snapshot
        try:
            graph_dirty, self._graph_dirty = self._graph_dirty, False
            paths_dirty, self._paths_dirty = self._paths_dirty, False
            if graph_dirty or paths_dirty:
                self._rebuild_input_observers()
            else:
                self._cache_display_input()
            meshes, identities, outfit = self._visible_inputs()
            if identities != previous.mesh_identities:
                self._begin_change()
            if self._closed:
                return
            if graph_dirty or paths_dirty or identities != previous.mesh_identities:
                subject, candidate = self._capture_values(previous.revision + 1)
            else:
                subject = self._subject
                candidate = CharacterSnapshot(
                    previous.revision + 1, self._root, outfit, previous.bones,
                    previous.curve_names, previous.duplicate_paths, meshes,
                    previous.bind_world_inputs, previous.bind_conflict_count, identities)
        except (RuntimeError, ValueError) as error:
            self._invalidate(self._wrap_error("ROLE_SETUP_FAILED", error))
            return
        changed = (
            candidate.mesh_identities != previous.mesh_identities
            or candidate.bones != previous.bones
            or subject["bone_ids"] != self._subject["bone_ids"]
            or candidate.bind_world_inputs != previous.bind_world_inputs
            or candidate.curve_names != previous.curve_names)
        if changed:
            self._begin_change()
        if self._closed:
            return
        if not changed:
            candidate = CharacterSnapshot(
                previous.revision, candidate.root, candidate.outfit,
                candidate.bones, candidate.curve_names, candidate.duplicate_paths,
                candidate.mesh_paths, candidate.bind_world_inputs,
                candidate.bind_conflict_count, candidate.mesh_identities)
        self._subject = subject
        self._snapshot = candidate
        was_refreshing, self._refreshing = self._refreshing, False
        if changed or was_refreshing:
            self._emit(CharacterSceneEvent("outfit_changed", snapshot=candidate))
        elif (candidate.outfit != previous.outfit or candidate.mesh_paths != previous.mesh_paths
              or candidate.root != previous.root
              or candidate.duplicate_paths != previous.duplicate_paths
              or candidate.bind_conflict_count != previous.bind_conflict_count):
            self._emit(CharacterSceneEvent("display_changed", snapshot=candidate))

    def _on_root_destroyed(self, *unused):
        self._invalidate(CharacterSceneError(
            "CHARACTER_ROOT_DESTROYED", "The character root was deleted or unloaded."))

    def _on_display_destroyed(self, *unused):
        self._display_path = self._display_dag = None
        self._display_attribute = None
        self._queue_refresh()

    def _invalidate(self, error):
        if self._closed or self._terminal_error is not None:
            return
        self._terminal_error = error
        self._closed = True
        self._refresh_token = None
        self._refreshing = False
        self._remove_callbacks()
        self._subject = None
        self._emit(CharacterSceneEvent("character_invalidated", error=error))
