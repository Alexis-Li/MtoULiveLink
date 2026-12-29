# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Stable diagnostic codes and the diagnostics derived from Unreal replies."""

from datetime import datetime
from math import isinf
from time import localtime, strftime

from . import config
from .config import WORKFLOW_MODEL
from .shot_package import CHECKPOINT_TOLERANCE_PX
from .space import frames_per_second
from .strings import DIAGNOSTICS, REALTIME_STAGE_LABELS, SHOT_APPROXIMATIONS, text


def realtime_diagnostic_text(metrics):
    if not metrics:
        return ""
    lines = [
        text("realtime_performance_title"),
        text("realtime_sent_frequency").format(metrics["sent_hz"]),
        text("realtime_delivery").format(
            metrics["sent_frames"], metrics["replaced_frames"]),
    ]
    stages = metrics["stages"]
    for stage, label in REALTIME_STAGE_LABELS:
        if stage in stages:
            lines.append(text("realtime_stage").format(
                label, stages[stage]["latest_ms"], stages[stage]["mean_ms"]))
    return "\n".join(lines)


def cache_summary_text(summary):
    if summary is None:
        return ""
    start, end = summary.capture_range
    date = strftime("%Y-%m-%d %H:%M:%S", localtime(summary.capture_time))
    return text("cache_summary").format(
        start, end, summary.frame_count, summary.scene_fps, date)


def make_diagnostic(code, message="", solution="", details=""):
    summary, default_solution = DIAGNOSTICS.get(code, DIAGNOSTICS["INTERNAL_ERROR"])
    return {
        "code": code,
        "summary": summary,
        "solution": solution or default_solution,
        "message": message or summary,
        "details": details or message,
    }


# What a version line shows for an item the peer did not provide.
UNKNOWN_PEER_VALUE = text("peer_value_unknown")


def _peer_text(value):
    return UNKNOWN_PEER_VALUE if value is None else str(value)


def _version_line(side, plugin_version, protocol_version):
    return text("version_line").format(
        side, _peer_text(plugin_version), _peer_text(protocol_version))


def version_mismatch_diagnostic(plugin_version=None, protocol_version=None,
                                message="", details=""):
    """The diagnostic of a refused protocol version.

    Maya's own side is the release that is loaded; Unreal's side is what the
    peer provided, ``None`` for an item it did not provide. The text of the
    peer's ``details`` is kept as it is but never read for a version.
    """
    diagnostic = make_diagnostic(
        "PROTOCOL_VERSION_MISMATCH", message, details=details)
    unreal = {"plugin_version": plugin_version, "protocol_version": protocol_version}
    maya = {"plugin_version": config.__version__,
            "protocol_version": config.PROTOCOL_VERSION}
    diagnostic["versions"] = {"maya": maya, "unreal": unreal}
    diagnostic["version_lines"] = [
        _version_line(text("maya_side"), maya["plugin_version"], maya["protocol_version"]),
        _version_line(text("ue_side"), plugin_version, protocol_version),
    ]
    return diagnostic


def error_reply_diagnostic(reply):
    """The diagnostic of one Unreal ``error``: the same when it is reported and
    when it later ends the connection, so the panel recognises a repeat."""
    message = reply.get("message") or text("peer_error")
    code = reply.get("code") or "STREAM_INTERRUPTED"
    details = reply.get("details") or message
    if code == "PROTOCOL_VERSION_MISMATCH":
        plugin_version = reply.get("plugin_version")
        protocol_version = reply.get("protocol_version")
        return version_mismatch_diagnostic(
            plugin_version if isinstance(plugin_version, str) else None,
            protocol_version if (isinstance(protocol_version, int)
                                 and not isinstance(protocol_version, bool)) else None,
            message, details)
    return make_diagnostic(code, message, details=details)


def diagnostic_dialog_text(diagnostic):
    """The text of a problem dialog: the summary, the version lines when the
    diagnostic has them, then what to do, separated by blank lines."""
    parts = [diagnostic["summary"]]
    lines = diagnostic.get("version_lines")
    if lines:
        parts.append("\n".join(lines))
    parts.append(diagnostic["solution"])
    return "\n\n".join(parts)


def blendshape_warning_from_reply(reply):
    missing_in_unreal = list(reply.get("missing_in_unreal")
                             or reply.get("missing_curves") or [])
    missing_in_maya = list(reply.get("missing_in_maya") or [])
    bone_name_remaps = list(reply.get("bone_name_remaps") or [])
    return {
        "missing_in_unreal": missing_in_unreal,
        "missing_in_maya": missing_in_maya,
        "bone_name_remaps": bone_name_remaps,
        "has_warning": bool(missing_in_unreal or missing_in_maya or bone_name_remaps),
    }


def negotiated_warning(init_message, reply):
    """Only warn about expression coverage when curves can participate."""
    warning = blendshape_warning_from_reply(reply)
    if init_message.get("workflow") == WORKFLOW_MODEL:
        enabled = init_message.get("blendshapes_enabled", True)
        if not enabled or not init_message.get("curves"):
            warning.update(missing_in_maya=[], missing_in_unreal=[],
                           has_warning=bool(warning["bone_name_remaps"]),
                           no_curves=enabled)
    return warning


class DiagnosticHistory:
    """The latest operation result. Earlier async replies cannot replace it."""

    def __init__(self):
        self.stamp = 0
        self.operation = None
        self._latest = {}

    @property
    def latest(self):
        return dict(self._latest)

    def begin(self, operation):
        self.stamp += 1
        self.operation = operation
        return self.stamp

    def record(self, diagnostic, operation=None, outcome="failure", stamp=None):
        if stamp is not None:
            if stamp != self.stamp:
                return
        elif operation != self.operation or operation is not None:
            self.begin(operation or self.operation)
        self._latest = dict(diagnostic, operation=operation or self.operation, outcome=outcome)


OPERATIONS = {
    "role": text("set_role"), "display": text("set_display"),
    "preferences": text("restore_preferences"), "preferences_save": text("save_preferences"),
    "connect": text("connect"), "reconnect": text("reconnect"), "disconnect": text("disconnect"),
    "cached_mode": text("enter_cached"), "realtime_mode": text("return_realtime"),
    "cache": text("cache_operation"), "sequence": text("sequence_follow"),
    "secondary": text("set_secondary_operation"), "secondary_remove": text("remove_secondary"), "preview": text("realtime_preview"),
    "camera_import": text("camera_import_operation"),
    "camera_scene_visibility": text("camera_scene_visibility"),
    "camera_scene_remove": text("remove_imported_scene"),
}
OUTCOMES = {"failure": text("result_failed"), "warning": text("result_warning"), "success": text("result_success")}


def diagnostic_parts(result):
    if not result:
        return text("no_operation_result"), ""
    title = " · ".join(filter(None, (OPERATIONS.get(result.get("operation")),
                                     OUTCOMES.get(result.get("outcome")), result.get("code"))))
    body = []
    for value in (result.get("summary"), result.get("message"), result.get("details")):
        if value and value not in body:
            body.append(value)
    if result.get("solution"):
        body.append(text("result_solution").format(result["solution"]))
    return title, "\n".join(body)


def diagnostic_result(result):
    return "\n".join(filter(None, diagnostic_parts(result)))

def camera_range_text(camera):
    if not camera.get("camera_count"):
        return ""
    rate = camera["display_rate"]
    return text("camera_range").format(
        camera["camera_count"], camera["start_frame"], camera["end_frame"],
        rate["numerator"] / rate["denominator"])


def camera_import_time_text(camera):
    value = camera.get("last_imported_at")
    if not value:
        return ""
    date = datetime.fromisoformat(value.replace("Z", "+00:00")).astimezone()
    return text("last_camera_import").format(date.strftime("%Y-%m-%d %H:%M:%S"))


def camera_checkpoint_warning(camera):
    error = camera.get("max_error_px")
    return error is not None and error > CHECKPOINT_TOLERANCE_PX


def camera_quality_text(camera):
    lines = []
    error = camera.get("max_error_px")
    if error is not None:
        shot_id = camera["max_error_shot_id"]
        name = next((segment["display_name"] for segment in camera["segments"]
                     if segment["shot_id"] == shot_id), shot_id)
        kind = text("master_camera" if camera["max_error_camera"] == "master" else "shot_camera")
        spot = text("camera_checkpoint_shot").format(kind, name) if name else kind
        measured = text("camera_checkpoint_unprojectable") if isinf(error) else f"{error:.3f} px"
        lines.append(text("camera_checkpoint_error").format(measured, camera["max_error_frame"], spot))
        if camera_checkpoint_warning(camera):
            lines.append(text("camera_checkpoint_warning").format(CHECKPOINT_TOLERANCE_PX))
    approximations = camera.get("approximations")
    if approximations:
        lines.append(text("camera_approximations").format(
            text("camera_list_separator").join(SHOT_APPROXIMATIONS.get(item, item) for item in approximations)))
    return "\n".join(lines)


def camera_retained_text(shots):
    return text("camera_retained_shots").format(text("camera_list_separator").join(shots)) if shots else ""


def camera_settings_text(settings):
    previous, unit, before, after = settings
    lines = []
    if previous != unit:
        lines.append(text("camera_import_frame_rate").format(_camera_fps(previous), _camera_fps(unit)))
    if before[:2] != after[:2]:
        lines.append(text("camera_import_resolution").format(*before[:2], *after[:2]))
    if abs(before[2] - after[2]) > 1e-6:
        lines.append(text("camera_pixel_aspect").format(before[2], after[2]))
    return "\n".join(lines)


def _camera_fps(unit):
    try:
        return f"{frames_per_second(unit):g}"
    except ValueError:
        return unit


def shot_import_diagnostic(result):
    camera = result.state
    before_width, before_height = result.previous_resolution
    width, height = result.resolution
    lines = [
        text("camera_import_frame_rate").format(_camera_fps(result.previous_time_unit), _camera_fps(result.time_unit)),
        text("camera_import_resolution").format(before_width, before_height, width, height),
    ]
    if result.scene_replaced:
        lines.append(text("camera_scene_replaced"))
    if result.scene_skipped:
        lines.append(text("camera_scene_skipped"))
    lines.extend((camera_retained_text(result.retained_shots), camera_quality_text(camera)))
    return ({"summary": text("camera_imported").format(camera["sequence_name"]),
             "details": "\n".join(filter(None, lines))},
            "warning" if camera_checkpoint_warning(camera) else "success")


def object_set_diagnostic_text(state):
    """对象集合 for 诊断详情: the negotiated set, its revision and the removal.

    Scene paths stay in the pairing window; the diagnostics name only the
    set identity the two hosts negotiated.
    """
    lines = [
        text("set_details"),
        text("secondary_details").format(text("configured") if state["has_secondary"] else text("not_configured")),
        text("diagnostic_state").format(state.get("state") or "—"),
        text("set_revision_details").format(
            "、".join(state["members"]) or "—",
            "—" if state.get("set_revision") is None else state.get("set_revision")),
    ]
    if state["last_removal"]:
        lines.append(text("last_secondary_removal").format(state["last_removal"]))
    return "\n".join(lines)
