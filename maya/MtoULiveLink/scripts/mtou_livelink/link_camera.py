# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Apply and restore a borrowed camera for the current linkage session."""

from .camera import (
    ERR_INVALID_FIELD, ERR_MISSING_FIELD, FILM_FIT_NAMES, PayloadError, _gate_pair,
    applied_maya_time, camera_attributes, camera_field, display_rate_value,
    gate_extent_pixels, gate_field, gate_framing_pixels,
    gate_pixel_aspect, normalize_aspect_constraint, payload_basis, payload_location,
    require_mapping, require_number, require_vector, ue_basis_to_maya_matrix,
)
from .config import LINK_CAMERA_NAME
from .mayaapi import cmds, om

# Stable scene-refusal categories, mirroring the camera-sync prototype.
CATEGORY_UNSUPPORTED_SCENE_UNIT = "UNSUPPORTED_SCENE_LINEAR_UNIT"
CATEGORY_LOCKED_ATTRIBUTE = "LOCKED_SYNC_ATTRIBUTE"
CATEGORY_CAMERA_INPUT_DRIVEN = "CAMERA_INPUT_DRIVEN"
CATEGORY_CAMERA_NAME_CONFLICT = "CAMERA_NAME_CONFLICT"
CATEGORY_HOST_STATE_MISMATCH = "HOST_STATE_MISMATCH"
CATEGORY_NO_CAMERA_YET = "NO_CAMERA_YET"
CATEGORY_CAMERA_REPLACED = "LINK_CAMERA_REPLACED"

# Attributes this adapter owns on the tool-owned camera shape.
MANAGED_ATTRIBUTES = (
    "focalLength",
    "horizontalFilmAperture",
    "verticalFilmAperture",
    "horizontalFilmOffset",
    "verticalFilmOffset",
    "filmFit",
    "lensSqueezeRatio",
    "fStop",
    "focusDistance",
    "depthOfField",
    "nearClipPlane",
    "farClipPlane",
    "displayResolution",
    "displayGateMask",
)

# Transform plugs the world matrix is written through.
TRANSFORM_WRITE_ATTRIBUTES = ("translateX", "translateY", "translateZ",
                              "rotateX", "rotateY", "rotateZ",
                              "scaleX", "scaleY", "scaleZ",
                              "shearXY", "shearXZ", "shearYZ")

# The Maya resolution gate this adapter writes and restores.
RESOLUTION_PLUGS = ("defaultResolution.width", "defaultResolution.height",
                    "defaultResolution.pixelAspect", "defaultResolution.deviceAspectRatio")


class CameraSyncRefused(RuntimeError):
    """A scene configuration this adapter refuses instead of guessing."""

    def __init__(self, category, detail):
        RuntimeError.__init__(self, "{0}: {1}".format(category, detail))
        self.category = category
        self.detail = detail


_REQUIRED_CAMERA_FIELDS = ("focal_length_mm", "sensor_width_mm", "sensor_height_mm")
_CAMERA_TIME_FIELDS = ("session_id", "set_revision", "mode_revision", "space_revision",
                       "eval_id", "eval_serial", "transport_serial", "frame_serial",
                       "time", "camera", "gate")
_CAMERA_TIME_NUMBERS = ("session_id", "set_revision", "mode_revision", "space_revision",
                        "eval_serial", "transport_serial", "frame_serial")
_TIME_NUMBERS = ("display_frame", "source_frame", "seconds", "tick")
_TIME_RATIONALS = ("display_rate", "tick_resolution")


def _validate_camera(camera):
    require_mapping(camera, "camera")
    for canonical in _REQUIRED_CAMERA_FIELDS:
        if camera_field(camera, canonical) is None:
            raise PayloadError(
                ERR_MISSING_FIELD,
                "camera is missing field {0!r}".format(canonical))
        require_number(camera_field(camera, canonical),
                       "camera.{0}".format(canonical))
    for canonical in ("sensor_horizontal_offset_mm", "sensor_vertical_offset_mm",
                      "sensor_aspect_ratio", "rendered_aspect_ratio", "f_stop",
                      "focus_distance_cm", "squeeze_factor", "near_clip_cm",
                      "far_clip_cm"):
        value = camera_field(camera, canonical)
        if value is not None:
            require_number(value, "camera.{0}".format(canonical))
    for canonical in ("constrain_aspect_ratio", "depth_of_field"):
        value = camera_field(camera, canonical)
        if value is not None and not isinstance(value, bool):
            raise PayloadError(ERR_INVALID_FIELD,
                               "camera.{0} must be a bool".format(canonical))
    method = camera_field(camera, "focus_method")
    if method is not None and (not isinstance(method, str) or not method.strip()):
        raise PayloadError(ERR_INVALID_FIELD,
                           "camera.focus_method must be a non-empty string")
    location = camera_field(camera, "location")
    if location is None:
        raise PayloadError(ERR_MISSING_FIELD, "camera is missing field 'location'")
    require_vector(location, "camera.location")
    basis = [camera_field(camera, name) for name in ("right", "up", "forward")]
    rotation = camera_field(camera, "rotation")
    if any(vector is not None for vector in basis):
        for name, vector in zip(("right", "up", "forward"), basis):
            if vector is None:
                raise PayloadError(
                    ERR_MISSING_FIELD,
                    "camera supplies a basis but not {0!r}".format(name))
            require_vector(vector, "camera." + name)
    elif rotation is None:
        raise PayloadError(
            ERR_MISSING_FIELD,
            "camera needs either right/up/forward or rotation")
    elif isinstance(rotation, dict):
        for axis in ("roll", "pitch", "yaw"):
            if axis not in rotation:
                raise PayloadError(
                    ERR_MISSING_FIELD, "camera.rotation is missing field {0!r}".format(axis))
            require_number(rotation[axis], "camera.rotation." + axis)
    else:
        require_vector(rotation, "camera.rotation")
    normalize_aspect_constraint(camera_field(camera, "aspect_axis_constraint"))
    return camera


def _validate_gate(gate):
    require_mapping(gate, "gate")
    output = gate_extent_pixels(gate)
    if output is None:
        raise PayloadError(ERR_MISSING_FIELD,
                           "gate is missing field 'output_resolution' or 'width'")
    if output[0] <= 0.0 or output[1] <= 0.0:
        raise PayloadError(ERR_INVALID_FIELD,
                           "gate output extent must be positive, got {0}x{1}".format(
                               output[0], output[1]))
    aperture = _gate_pair(gate, (("aperture_resolution", "aperture_width",
                                 "aperture_height"),), "gate aperture extent")
    if aperture is not None and (aperture[0] <= 0.0 or aperture[1] <= 0.0):
        raise PayloadError(ERR_INVALID_FIELD,
                           "gate aperture extent must be positive, got {0}x{1}".format(
                               aperture[0], aperture[1]))
    gate_pixel_aspect(gate)
    source = gate_field(gate, "resolution_source")
    if source is not None and not isinstance(source, str):
        raise PayloadError(ERR_INVALID_FIELD,
                           "gate.resolution_source must be a string")
    fraction = gate_field(gate, "overscan_resolution_fraction")
    if fraction is not None:
        require_number(fraction, "gate.overscan_resolution_fraction")
    return gate


def _validate_time(time_payload):
    require_mapping(time_payload, "camera_time.time")
    for field in _TIME_NUMBERS:
        if field in time_payload:
            require_number(time_payload[field], "camera_time.time." + field)
    if "display_frame" not in time_payload:
        raise PayloadError(ERR_MISSING_FIELD,
                           "camera_time.time is missing field 'display_frame'")
    require_number(time_payload["display_frame"], "camera_time.time.display_frame")
    for field in _TIME_RATIONALS:
        value = time_payload.get(field)
        if value is not None:
            display_rate_value(value)
    if "playback_range" in time_payload:
        playback_range = require_mapping(time_payload["playback_range"],
                                         "camera_time.time.playback_range")
        for bound in ("start", "end"):
            if bound in playback_range:
                require_number(playback_range[bound],
                               "camera_time.time.playback_range." + bound)
    return time_payload


def validate_camera_time(payload):
    """Validate one ``camera_time`` payload; returns it unchanged when valid.

    Rejects unknown message types, non-finite numbers, wrong shapes and missing
    fields with a stable ``PayloadError.category`` and actionable detail text.
    Unknown extra keys are tolerated, because the Unreal side adds fields as its
    camera evaluation grows. Nothing is applied unless the whole payload
    validates, so a rejected target never leaves a partially updated camera.
    """
    require_mapping(payload, "camera_time")
    message_type = payload.get("type")
    if message_type is not None and message_type != "camera_time":
        raise PayloadError(ERR_INVALID_FIELD,
                           "expected 'camera_time', got {0!r}".format(message_type))
    for field in _CAMERA_TIME_FIELDS:
        if field not in payload:
            raise PayloadError(ERR_MISSING_FIELD,
                               "camera_time payload is missing field {0!r}".format(field))
    for field in _CAMERA_TIME_NUMBERS:
        require_number(payload[field], "camera_time." + field)
    eval_id = payload["eval_id"]
    if not isinstance(eval_id, str) or not eval_id:
        raise PayloadError(ERR_INVALID_FIELD,
                           "camera_time.eval_id must be a non-empty string")
    _validate_time(payload["time"])
    _validate_camera(payload["camera"])
    _validate_gate(payload["gate"])
    cut = payload.get("cut")
    if cut is not None:
        require_mapping(cut, "camera_time.cut")
        for field in ("stage", "name"):
            if field in cut and not isinstance(cut[field], str):
                raise PayloadError(ERR_INVALID_FIELD,
                                   "camera_time.cut.{0} must be a string".format(field))
    return payload


def require_writable(plug):
    """Refuse a protected plug, including compound locks, without unlocking it.

    Checks every ancestor of the attribute (``translateX`` is written through
    ``translate``) and the node itself, then the plug's own driver, so a locked
    or driven attribute is refused before anything is written rather than
    silently ignored by ``setAttr``.
    """
    node, attribute = plug.rsplit(".", 1)
    while attribute:
        if cmds.getAttr(node + "." + attribute, lock=True):
            raise CameraSyncRefused(
                CATEGORY_LOCKED_ATTRIBUTE,
                "{0} is locked; the link camera never unlocks scene attributes "
                "and writes no target of a locked plug".format(plug))
        parents = cmds.attributeQuery(attribute, node=node, listParent=True) or []
        attribute = parents[0] if parents else None
    drivers = cmds.listConnections(plug, source=True, destination=False) or []
    if drivers:
        raise CameraSyncRefused(
            CATEGORY_CAMERA_INPUT_DRIVEN,
            "{0} has an input driver {1}; the link camera only writes static "
            "values, so remove the connection or use a different camera "
            "name".format(plug, drivers[0]))
    if cmds.lockNode(node, query=True, lock=True)[0]:
        raise CameraSyncRefused(
            CATEGORY_LOCKED_ATTRIBUTE,
            "{0} is locked; the link camera never unlocks scene nodes".format(node))


def require_scene_unit():
    """Refuse a scene that is not in centimetres, instead of rescaling."""
    unit = str(cmds.currentUnit(query=True, linear=True))
    if unit.strip().lower() != "cm":
        raise CameraSyncRefused(
            CATEGORY_UNSUPPORTED_SCENE_UNIT,
            "scene linear unit is {0!r}; Unreal sends centimetres and the link "
            "camera does not rescale - set Preferences > Settings > Linear to "
            "centimetres".format(unit))
    return unit


def require_maya():
    """Refuse a host call when this module runs outside Maya."""
    if cmds is None or om is None:
        raise RuntimeError("MtoU_LinkLink camera must run inside Maya")


def model_panels():
    """Every model panel Maya currently has; empty in a batch session."""
    panels = []
    for panel_type in ("modelPanel", "modelEditor"):
        for panel in (cmds.getPanel(type=panel_type) or []):
            if panel not in panels:
                panels.append(panel)
    return panels


def _panel_command(panel):
    # A model panel is a UI object, not a dependency node: node queries such as
    # nodeType or objExists do not know it, only the panel commands do.
    return cmds.modelPanel if cmds.modelPanel(panel, query=True, exists=True) else cmds.modelEditor


def panel_exists(panel):
    """True while the model panel or model editor is still open."""
    return bool(cmds.modelPanel(panel, query=True, exists=True)
                or cmds.modelEditor(panel, query=True, exists=True))


def require_panel(panel):
    """Refuse a model panel that closed before its camera could be switched.

    A panel's look-through camera can be neither locked nor driven, so the
    only thing to check before writing is that the panel is still open.
    """
    if not panel_exists(panel):
        raise CameraSyncRefused(
            CATEGORY_HOST_STATE_MISMATCH,
            "model panel {0} closed before its camera could be switched".format(panel))


def panel_camera(panel):
    """The look-through camera a model panel currently shows."""
    return _panel_command(panel)(panel, query=True, camera=True)


def set_panel_camera(panel, camera):
    """Make a model panel look through ``camera``."""
    _panel_command(panel)(panel, edit=True, camera=camera)


def _world_matrix(transform):
    """The world matrix of a transform, read through ``om`` so tests patch it."""
    selection = om.MSelectionList()
    selection.add(transform)
    return [float(value) for value in selection.getDagPath(0).inclusiveMatrix()]


def _optional_number(plug):
    """A possibly absent numeric attribute: a camera without an fStop."""
    if not cmds.objExists(plug):
        return None
    if hasattr(cmds.getAttr(plug), "__len__"):
        return None
    value = cmds.getAttr(plug)
    if value is None:
        return None
    return float(value)


def _optional_bool(plug):
    if not cmds.objExists(plug):
        return None
    value = cmds.getAttr(plug)
    if value is None:
        return None
    return bool(value)


def _read_gate():
    """The Maya resolution gate as it stands right now."""
    return {
        "width": int(cmds.getAttr("defaultResolution.width")),
        "height": int(cmds.getAttr("defaultResolution.height")),
        "pixel_aspect_ratio": float(cmds.getAttr("defaultResolution.pixelAspect")),
        "device_aspect_ratio": float(
            cmds.getAttr("defaultResolution.deviceAspectRatio")),
    }


def _validate_camera_inputs(transform, shape):
    """Borrow only static cameras and static parents; never sever a driver."""
    node = shape
    while node:
        drivers = cmds.listConnections(
            node, source=True, destination=False, plugs=True, connections=True) or []
        for index in range(0, len(drivers), 2):
            if cmds.getAttr(drivers[index + 1], type=True) != "message":
                raise CameraSyncRefused(
                    CATEGORY_CAMERA_INPUT_DRIVEN,
                    "{0} is driven by {1}; the link camera borrows only static "
                    "cameras - use a different camera name".format(
                        drivers[index], drivers[index + 1]))
        parents = cmds.listRelatives(node, parent=True, fullPath=True) or []
        node = parents[0] if parents else None
    for attribute in TRANSFORM_WRITE_ATTRIBUTES:
        require_writable(transform + "." + attribute)
    for attribute in MANAGED_ATTRIBUTES:
        require_writable(shape + "." + attribute)


def _closed(actual, wanted, tolerance=1e-6):
    """Numeric comparison for values that survive a float round trip."""
    if isinstance(actual, bool) or isinstance(wanted, bool):
        return bool(actual) == bool(wanted)
    if actual is None or wanted is None:
        return actual == wanted
    return abs(float(actual) - float(wanted)) <= abs(tolerance)


def _holds(plug, value):
    """True when ``plug`` already holds the captured ``value``."""
    try:
        return _closed(cmds.getAttr(plug), value)
    except (RuntimeError, TypeError, ValueError):
        return False


def _resolution_value(plug):
    if plug.endswith("width") or plug.endswith("height"):
        return int(round(float(cmds.getAttr(plug))))
    return float(cmds.getAttr(plug))


def _node_uuid(node):
    """The node's UUID, or None where Maya cannot report one."""
    try:
        values = cmds.ls(node, uuid=True)
    except (AttributeError, RuntimeError, TypeError, ValueError):
        return None
    if isinstance(values, (list, tuple)) and values and isinstance(values[0], str):
        return values[0]
    return None


def _node_by_uuid(uuid, name):
    """The node path with this UUID, or None when no such node exists.

    Without a recorded UUID the name is the only identity available, which
    keeps a host that cannot report UUIDs on the previous behaviour.
    """
    if uuid is None:
        return name if name and cmds.objExists(name) else None
    try:
        nodes = cmds.ls(uuid, long=True)
    except (AttributeError, RuntimeError, TypeError, ValueError):
        return None
    if isinstance(nodes, (list, tuple)) and nodes:
        return nodes[0]
    return None


def _camera_shapes(name):
    shapes = cmds.listRelatives(name, shapes=True, type="camera") or []
    return [shape for shape in shapes]


class LinkCamera(object):
    """Applies one Unreal ``camera_time`` target to Maya and restores the scene.

    The class is import-safe outside Maya: ``cmds``/``om`` are ``None`` until
    Maya is imported and every host call goes through them, so tests patch the
    module-level names. One instance owns one tool-owned camera, created on
    demand and named :data:`LINK_CAMERA_NAME`, and one resolution gate.

    ``apply(camera_payload, gate_payload)`` validates the payloads, refuses
    anything it cannot write, then writes the mapped camera attributes, the
    world matrix and the resolution gate inside one undo chunk and reads the
    values Maya holds back. ``capture_state()`` and ``restore_state(state)``
    capture and restore everything the adapter may change: the look-through
    camera of each model panel, the resolution-gate attributes, the undo state
    and the borrowed camera, deleting only the camera this adapter created.
    """

    def __init__(self, name=None):
        self.name = LINK_CAMERA_NAME if name is None else name
        self._transform = None
        self._shape = None
        self._created = False
        # Identity of the camera this adapter created: a node that merely
        # carries the tool name (another scene's camera, a user's node) is
        # never deleted or rewritten as if it were the created one.
        self._created_uuid = None
        # Identity of the camera in use (created or borrowed). Every later
        # write resolves the node from it, so a rename never redirects a write
        # to another node that took the old name.
        self._camera_uuid = None
        # Identity of that camera's shape: a replaced shape is refused rather
        # than written through the transform that still holds the identity.
        self._shape_uuid = None
        self._reused = False
        self._state = None
        self.last_report = None
        self.last_notes = None

    # ------------------------------------------------------------------ apply

    def apply(self, camera_payload, gate_payload):
        """Apply one camera/gate payload to the scene and report what Maya holds.

        Returns ``(report, values)``: ``report`` describes what was written,
        ``values`` is the host read-back compared against
        ``notes["intended"]``. Every refusal happens before any Maya call that
        changes the scene.
        """
        camera = _validate_camera(camera_payload)
        gate = _validate_gate(gate_payload)
        require_maya()
        require_scene_unit()

        matrix = ue_basis_to_maya_matrix(*(payload_basis(camera)
                                          + (payload_location(camera),)))
        attributes, notes = camera_attributes(camera, gate)
        # Maya has a single gate, while Unreal renders the film aperture inside
        # the output resolution and leaves bars where the two aspects differ.
        # The gate therefore follows the aperture pixels the publisher reports,
        # which is what makes Maya's derived axis match Unreal's rendered
        # extent.
        pixels = gate_framing_pixels(gate)
        pixel_aspect = gate_pixel_aspect(gate)
        panels = model_panels()

        for panel in panels:
            require_panel(panel)
        for plug in RESOLUTION_PLUGS:
            require_writable(plug)

        # The snapshot is taken before the camera exists, so it records the
        # scene as it looked before this adapter touched anything.
        if self._state is None:
            self._state = self.capture_state()

        transform, shape, borrowed = self._ensure_camera()
        created_now = self._created and not self._reused
        self._reused = True
        for attribute in TRANSFORM_WRITE_ATTRIBUTES:
            require_writable(transform + "." + attribute)
        for attribute in MANAGED_ATTRIBUTES:
            require_writable(shape + "." + attribute)
        for panel in panels:
            require_panel(panel)

        report = {
            "camera": transform,
            "shape": shape,
            "created": created_now,
            "attributes": dict(attributes),
            "notes": notes,
            "panels": panels,
            "gate": {"output_width": pixels[0], "output_height": pixels[1],
                     "pixel_aspect_ratio": pixel_aspect},
        }
        self.last_notes = notes
        self.last_report = report

        undo_open = bool(cmds.undoInfo(query=True, state=True))
        if not undo_open:
            cmds.undoInfo(stateWithoutFlush=True)
        time_before = float(cmds.currentTime(query=True))
        cmds.undoInfo(openChunk=True)
        try:
            cmds.xform(transform, worldSpace=True, matrix=list(matrix))
            for attribute, value in sorted(attributes.items()):
                cmds.setAttr("{0}.{1}".format(shape, attribute), value)
            self._apply_resolution_gate(pixels, pixel_aspect)
            for panel in panels:
                set_panel_camera(panel, transform)
            for plug in (shape + ".displayResolution", shape + ".displayGateMask"):
                cmds.setAttr(plug, True)
            values = self.readback()
            self._verify(values, attributes, notes, matrix)
        except BaseException:
            cmds.undoInfo(closeChunk=True)
            try:
                cmds.undo()
            except RuntimeError as undo_error:
                report["undo_error"] = str(undo_error)
            try:
                cmds.currentTime(time_before, edit=True)
            except RuntimeError:
                pass
            raise
        else:
            cmds.undoInfo(closeChunk=True)
        finally:
            if not undo_open:
                try:
                    cmds.undoInfo(stateWithoutFlush=False)
                except RuntimeError:
                    pass
        return (report, values)

    def _ensure_camera(self):
        """The tool-owned camera transform and shape, created on demand.

        A camera that already carries the tool name is borrowed after its
        inputs are validated, so the adapter never deletes a node it did not
        create; a foreign node under the same name is refused.
        """
        if self._camera_uuid is not None:
            current = _node_by_uuid(self._camera_uuid, None)
            shape = self._shape_in_use(current) if current else None
            if shape is not None:
                self._transform = current
                self._shape = shape
                return (current, shape, self._created)
            if current is not None or not self._created or cmds.objExists(self.name):
                # The camera in use was deleted or its shape replaced. Whatever
                # carries its name now is another node: writing into it would
                # change a camera linkage never captured, so the target is
                # refused instead of claiming that node.
                raise CameraSyncRefused(
                    CATEGORY_CAMERA_REPLACED,
                    "the camera linkage writes to ({0!r}) was deleted or its "
                    "shape replaced; end linkage and start it again to use the "
                    "current camera".format(self._transform or self.name))
            # The camera this adapter created was deleted and its name is free:
            # create it again under the same ownership.
            self._forget_created()
        elif self._transform and cmds.objExists(self._transform):
            shapes = _camera_shapes(self._transform)
            if shapes:
                return (self._transform, shapes[0], self._created)
        if cmds.objExists(self.name):
            shapes = _camera_shapes(self.name)
            if not shapes:
                raise CameraSyncRefused(
                    CATEGORY_CAMERA_NAME_CONFLICT,
                    "{0!r} exists and is not a camera; the link camera refuses "
                    "to reuse a foreign node - pick another name".format(self.name))
            self._transform = self.name
            self._shape = shapes[0]
            _validate_camera_inputs(self._transform, self._shape)
            self._pin_identity()
            return (self._transform, self._shape, self._created)
        transform = cmds.createNode("transform", name=self.name)
        shape = cmds.createNode("camera", name=self.name + "Shape", parent=transform)
        self._transform = transform
        self._shape = shape
        self._created = True
        self._created_uuid = _node_uuid(transform)
        self._pin_identity()
        return (transform, shape, True)

    def _pin_identity(self):
        """Fix the camera in use to the current transform and shape nodes."""
        self._camera_uuid = _node_uuid(self._transform)
        self._shape_uuid = _node_uuid(self._shape)

    def _shape_in_use(self, transform):
        """The pinned camera shape under ``transform``, or None when replaced."""
        shapes = _camera_shapes(transform)
        if self._shape_uuid is None:
            return shapes[0] if shapes else None
        for shape in shapes:
            if _node_uuid(shape) == self._shape_uuid:
                return shape
        return None

    def _apply_resolution_gate(self, output, pixel_aspect):
        """Set the rendered pixel extent and the device aspect Maya derives.

        Maya's film fit reads ``defaultResolution.deviceAspectRatio``, which
        does not follow ``width``/``height`` when they are set through the API,
        so it is written as well; otherwise a non-16:9 gate would keep framing
        with the previous aspect. ``pixelAspect`` carries the gate's own pixel
        aspect so a non-square-pixel gate frames exactly as Unreal renders it.
        """
        cmds.setAttr("defaultResolution.width", int(round(float(output[0]))))
        cmds.setAttr("defaultResolution.height", int(round(float(output[1]))))
        cmds.setAttr("defaultResolution.pixelAspect", float(pixel_aspect))
        cmds.setAttr("defaultResolution.deviceAspectRatio",
                     float(output[0]) * float(pixel_aspect) / float(output[1]))

    # --------------------------------------------------------------- readback

    def readback(self):
        """The values Maya actually holds after the last applied target.

        Reports the world matrix through ``om``, every managed camera
        attribute through ``cmds.getAttr`` and the resolution gate, so a
        caller can compare them against :func:`camera_attributes`' ``intended``
        notes. Raises when no camera has been applied yet.
        """
        require_maya()
        if not (self._transform and cmds.objExists(self._transform)):
            raise CameraSyncRefused(
                CATEGORY_NO_CAMERA_YET,
                "no MtoU_LinkCamera camera has been applied; call apply() first")
        shape = self._shape
        values = {
            "camera": self._transform,
            "shape": shape,
            "maya_time": float(cmds.currentTime(query=True)),
            "world_matrix": _world_matrix(self._transform),
            "focal_length_mm": float(cmds.getAttr(shape + ".focalLength")),
            "horizontal_film_aperture_in": float(
                cmds.getAttr(shape + ".horizontalFilmAperture")),
            "vertical_film_aperture_in": float(
                cmds.getAttr(shape + ".verticalFilmAperture")),
            "horizontal_film_offset_in": float(
                cmds.getAttr(shape + ".horizontalFilmOffset")),
            "vertical_film_offset_in": float(
                cmds.getAttr(shape + ".verticalFilmOffset")),
            "film_fit": int(cmds.getAttr(shape + ".filmFit")),
            "lens_squeeze_ratio": float(cmds.getAttr(shape + ".lensSqueezeRatio")),
            "f_stop": _optional_number(shape + ".fStop"),
            "focus_distance_cm": _optional_number(shape + ".focusDistance"),
            "depth_of_field": _optional_bool(shape + ".depthOfField"),
            "near_clip_cm": float(cmds.getAttr(shape + ".nearClipPlane")),
            "far_clip_cm": float(cmds.getAttr(shape + ".farClipPlane")),
        }
        notes = self.last_notes or {}
        intended = notes.get("intended", {})
        values["far_clip_substituted"] = intended.get("far_clip_substituted")
        values["far_clip_source"] = intended.get("far_clip_source")
        values["film_fit_name"] = FILM_FIT_NAMES.get(values["film_fit"],
                                                     str(values["film_fit"]))
        values["gate"] = _read_gate()
        return values

    # ------------------------------------------------------------ capture/restore

    def capture_state(self):
        """An opaque snapshot of everything this adapter may change.

        Records the look-through camera of each model panel it will touch, the
        resolution-gate attributes, the undo state, and whether a tool camera
        already exists together with its borrowed state. Called once when
        linkage starts; the result is passed back to :meth:`restore_state`.
        """
        require_maya()
        state = {
            "name": self.name,
            "panels": dict((panel, panel_camera(panel)) for panel in model_panels()),
            "resolution": dict((plug, _resolution_value(plug))
                               for plug in RESOLUTION_PLUGS),
            "undo": bool(cmds.undoInfo(query=True, state=True)),
            "camera": None,
        }
        if cmds.objExists(self.name):
            state["camera"] = self._borrow_state()
        return state

    def _borrow_state(self):
        """Remember a camera that already carries the tool name.

        The adapter only ever deletes a camera it created, so a node that
        already carries the name is reused and gets its managed attributes and
        placement written back, leaving a borrowed node exactly as it was.
        Ownership is deliberately left untouched: the caller may hold a camera
        this adapter created, and clearing ``_created`` here would strand that
        node in the scene when the adapter later restores.
        """
        if self._camera_uuid is None:
            shapes = _camera_shapes(self.name) if cmds.objExists(self.name) else []
            if not shapes:
                return None
            # The camera that carries the tool name now is the one linkage
            # borrows: its identity is fixed here, so every later apply writes
            # this node even after it is renamed or another node takes the name.
            self._transform = self.name
            self._shape = shapes[0]
            self._pin_identity()
        else:
            transform = _node_by_uuid(self._camera_uuid, None)
            shape = self._shape_in_use(transform) if transform else None
            if shape is None:
                return None
            self._transform, self._shape = transform, shape
        shapes = [self._shape]
        state = {"transform": self._transform, "shape": shapes[0],
                 "uuid": _node_uuid(self._transform),
                 "shape_uuid": _node_uuid(shapes[0]),
                 "attributes": dict((attribute, cmds.getAttr(
                     "{0}.{1}".format(shapes[0], attribute)))
                     for attribute in MANAGED_ATTRIBUTES),
                 "world_matrix": _world_matrix(self._transform)}
        return state

    def restore_state(self, state=None):
        """Restore a captured state idempotently; returns the residual notes.

        ``state`` may be ``None`` (nothing captured) or a snapshot from
        :meth:`capture_state`. Only the camera this adapter created is
        deleted; a borrowed camera is written back. A resource that cannot be
        restored is reported in the returned ``residual`` list rather than
        raising, so one unrecoverable plug never strands the others.
        """
        require_maya()
        if state is None:
            state, self._state = self._state, None
        elif state is not self._state:
            self._state = state
        residual = []
        name = self.name if state is None else state.get("name", self.name)

        for panel, camera in (state or {}).get("panels", {}).items():
            residual.extend(self._restore_panel(panel, camera))

        captured_gate = (state or {}).get("resolution", {})
        # In the order apply writes them, so the derived device aspect lands last.
        for plug in RESOLUTION_PLUGS:
            if plug not in captured_gate:
                continue
            value = captured_gate[plug]
            try:
                if _holds(plug, value):
                    # Never written, or already back: a locked plug that holds
                    # its captured value is restored, not a residual.
                    continue
                require_writable(plug)
                cmds.setAttr(plug, value)
            except (RuntimeError, ValueError, CameraSyncRefused) as error:
                residual.append("{0}: {1}".format(plug, error))

        residual.extend(self._restore_camera(state))

        undo_state = (state or {}).get("undo")
        if undo_state is False:
            try:
                cmds.undoInfo(stateWithoutFlush=False)
            except RuntimeError as error:
                residual.append("undo state: {0}".format(error))

        if self._created:
            created = _node_by_uuid(self._created_uuid, name)
            if created is None:
                # The created node is gone (or only a foreign node carries the
                # name): there is nothing of ours left to delete.
                self._forget_created()
            else:
                try:
                    cmds.delete(created)
                except RuntimeError as error:
                    residual.append("camera {0}: {1}".format(name, error))
                else:
                    self._forget_created()
        else:
            # A borrowed camera is released: the next linkage borrows whatever
            # camera carries the tool name when it starts.
            self._forget_created()
        return residual

    def _forget_created(self):
        self._created = False
        self._created_uuid = None
        self._camera_uuid = None
        self._shape_uuid = None
        self._transform = None
        self._shape = None

    def _restore_panel(self, panel, camera):
        """Put one model panel's look-through camera back, or report why not."""
        if not camera or not panel_exists(panel):
            return []
        try:
            set_panel_camera(panel, camera)
        except (RuntimeError, ValueError, CameraSyncRefused) as error:
            return ["{0}: {1}".format(panel, error)]
        return []

    def _restore_camera(self, state):
        """Write a borrowed camera back, or delete the one this adapter created.

        The borrowed camera is found by the identity recorded at capture, never
        by its old name: after a rename the snapshot follows the node it was
        taken from, and a node that now carries the old name is left alone. A
        camera whose shape changed is refused rather than half restored.
        """
        borrowed = (state or {}).get("camera")
        if not borrowed:
            return []
        transform, shape = borrowed.get("transform"), borrowed.get("shape")
        uuid = borrowed.get("uuid")
        if uuid is not None:
            transform = _node_by_uuid(uuid, None)
            if transform is None:
                # The borrowed camera was deleted; there is nothing to restore.
                return []
            shape = None
            for candidate in _camera_shapes(transform):
                if _node_uuid(candidate) == borrowed.get("shape_uuid"):
                    shape = candidate
                    break
            if shape is None:
                return ["camera {0}: its camera shape was replaced after linkage "
                        "borrowed it; the captured values were not written".format(
                            transform)]
        elif not shape or not cmds.objExists(shape):
            return []
        residual = []
        try:
            # Only what differs from the capture is written back, so a camera
            # a refused target never touched restores without touching a
            # locked attribute of its own.
            matrix = list(borrowed["world_matrix"])
            current = cmds.xform(transform, query=True, worldSpace=True, matrix=True)
            if not all(_closed(left, right) for left, right in zip(current, matrix)):
                for attribute in TRANSFORM_WRITE_ATTRIBUTES:
                    require_writable(transform + "." + attribute)
            for attribute, value in sorted(borrowed.get("attributes", {}).items()):
                plug = "{0}.{1}".format(shape, attribute)
                if not _holds(plug, value):
                    cmds.setAttr(plug, value)
            if not all(_closed(left, right) for left, right in zip(current, matrix)):
                cmds.xform(transform, worldSpace=True, matrix=matrix)
        except (RuntimeError, ValueError, CameraSyncRefused) as error:
            residual.append("camera {0}: {1}".format(shape, error))
        return residual

    # ------------------------------------------------------------------- time

    def applied_time(self, maya_time):
        """The frame Maya is actually moved to; fractional frames are kept."""
        return applied_maya_time(require_number(maya_time, "maya_time"))

    def set_time(self, maya_time):
        """Move Maya's current time to ``maya_time`` and report the host value.

        Fractional frames are set directly and never rounded. No keyframe is
        created and the Playback Range is untouched.
        """
        require_maya()
        frame = self.applied_time(maya_time)
        cmds.currentTime(frame, edit=True)
        applied = float(cmds.currentTime(query=True))
        if not _closed(applied, frame):
            raise CameraSyncRefused(
                CATEGORY_HOST_STATE_MISMATCH,
                "Maya reports current time {0} after setting {1}".format(applied, frame))
        return applied

    # ------------------------------------------------------------ verification

    #: Written attribute or note key -> the read-back key that reports it.
    _VERIFIED_KEYS = (
        ("focalLength", "focal_length_mm"),
        ("horizontalFilmAperture", "horizontal_film_aperture_in"),
        ("verticalFilmAperture", "vertical_film_aperture_in"),
        ("horizontalFilmOffset", "horizontal_film_offset_in"),
        ("verticalFilmOffset", "vertical_film_offset_in"),
        ("filmFit", "film_fit"),
        ("lensSqueezeRatio", "lens_squeeze_ratio"),
        ("fStop", "f_stop"),
        ("focusDistance", "focus_distance_cm"),
        ("depthOfField", "depth_of_field"),
        ("nearClipPlane", "near_clip_cm"),
        ("farClipPlane", "far_clip_cm"),
    )

    def _verify(self, values, attributes, notes, matrix):
        """Compare the read-back values with the intended ones.

        Maya's own read-back is the evidence Unreal receives, so a mismatch is
        a hard failure: the caller must not claim a target was applied. The
        camera identifies itself by name, so a foreign node cannot stand in.
        """
        differences = []
        for written, reported in self._VERIFIED_KEYS:
            wanted = (attributes[written] if written in attributes
                      else notes["intended"].get(reported))
            if wanted is None:
                continue
            actual = values.get(reported)
            if actual is None:
                differences.append("{0} is missing".format(reported))
            elif not _closed(actual, wanted):
                differences.append("{0}={1!r} != {2!r}".format(reported, actual, wanted))
        if values.get("camera") != self._transform:
            differences.append("camera={0!r}".format(values.get("camera")))
        if values.get("shape") != self._shape:
            differences.append("shape={0!r}".format(values.get("shape")))
        if values.get("far_clip_source") != notes["intended"]["far_clip_source"]:
            differences.append("far_clip_source={0!r} != {1!r}".format(
                values.get("far_clip_source"), notes["intended"]["far_clip_source"]))
        for actual, wanted in zip(values["world_matrix"], matrix):
            if not _closed(actual, wanted, 1e-6):
                differences.append("world_matrix")
                break
        if differences:
            raise CameraSyncRefused(
                CATEGORY_HOST_STATE_MISMATCH,
                "Maya read-back differs from the target: " + ", ".join(differences))
