# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Maya operations and their state, independent of windows and Qt."""

import logging
import threading
import time
from contextlib import nullcontext
from copy import deepcopy
from dataclasses import dataclass, replace
from types import MappingProxyType
from uuid import uuid4

from . import mayaapi
from .cache import CachedPlayback, CachedPlaybackError, playback_frames
from .config import (
    CACHED_MODE,
    CONTROL_MAYA,
    CONTROL_UNREAL,
    SECONDARY_OBJECT_ID,
    SEQUENCE_MODE,
    REALTIME_MODE,
    PROTOCOL_VERSION,
    __version__,
    WORKFLOW_ANIMATION,
    WORKFLOW_MODEL,
    WORKFLOWS,
)
from .diagnostics import (
    DIAGNOSTICS,
    DiagnosticHistory,
    error_reply_diagnostic,
    make_diagnostic,
    shot_import_diagnostic,
    camera_settings_text,
)
from .mayaapi import cmds, om
from .protocol import SEQUENCE_REPLIES, cache_follow_notice, cache_follow_payload, exact_int
from .scene import CharacterScene, CharacterSceneError, long_transform, require_maya, selected_root
from .session import StreamingSession, StreamingSessionError, bind_conflict_status
from .sequence import CameraPreview, SequenceFollow
from .shot_package import ShotPackageError, validate_camera_manifest
from .timecontrol import TimeControlRefused
from .space import centimeters_per_unit, frames_per_second, validate_frame_rate
from .timeline import MayaTimeline, load_playback_cap, maya_is_playing, normalize_playback_cap
from .preferences import ScenePreferences, SceneSettings
from .strings import SCENE_ERROR_DETAILS, text


_logger = logging.getLogger(__name__)


class InteractionCancelled(Exception):
    pass


@dataclass(frozen=True)
class _ConnectionStatus:
    """Only a character notice can be superseded by a display-only refresh."""

    message: str
    from_character: bool = False


class Controller:
    def __init__(self):
        self._session = None
        self._scene = None
        self._pending_root = None
        self._capture_args = None
        self._script_jobs = []
        self._maya_subject_id = uuid4().hex
        self._restart = None
        self._input_revision = 1
        self._restart_dispatch = None
        self._restart_released = None
        self._restart_prepared = None
        self._restart_recovery_failure = None
        self._connection_stop_diagnostic = None
        self._pending_stop_status = None
        self._settings = SceneSettings()
        self._preferences = None
        self._scene_path = ""
        self._cached_playback = None
        self._cached_view = None
        self._cached_retention = None
        self._maya_exit_callback = None
        self._scene_replace_callbacks = []
        self._shown_warning_signatures = set()
        self._sequence = SequenceFollow()
        # Unreal errors this connection already reported in a dialog; the
        # same error ending the connection does not open a second one.
        self._reported_errors = set()
        self._runtime_error_origin = None
        self._secondary_scene = None
        self._secondary_invalid = False
        self._object_set_detail = ""
        self._observers = []
        self._interact = None
        self._on_host_close = None
        self.closed = False
        self._started = False
        self._scene_generation = 0
        self._reference_refresh_pending = False
        self._last_warning = {"has_warning": False}
        self._difference = None
        self._status = _ConnectionStatus("")
        self._cache_status = ""
        self._camera_import = {}
        self._show_camera_result = True
        self._pending_connect_attempt = None
        self._pending_secondary_removal = None
        self._cache_attempt = None
        self._connection = "idle"
        self._fps = None
        self._hello = {}
        self._maya_version = None
        self._diagnostics = DiagnosticHistory()

    @property
    def settings(self):
        return self._settings

    def start(self, interact=None, on_host_close=None):
        """Register Maya callbacks and load the settings of the open scene."""
        if self.closed or self._started:
            return
        require_maya()
        mayaapi._in_batch_mode()
        self._started = True
        self._interact = interact
        self._on_host_close = on_host_close
        self._maya_version = cmds.about(version=True)
        self._preferences = ScenePreferences(cmds.internalVar(userPrefDir=True))
        self._script_jobs.append(cmds.scriptJob(event=["timeUnitChanged", self._on_time_unit_changed]))
        for event in ("Undo", "Redo"):
            self._script_jobs.append(cmds.scriptJob(event=[event, self._on_undo_redo]))
        messages = getattr(om, "MSceneMessage", None)
        if messages is not None:
            self._maya_exit_callback = messages.addCallback(messages.kMayaExiting, self._on_maya_exiting)
        for before, after, fallback in (("kBeforeNew", "kAfterNew", "NewSceneOpened"),
                                        ("kBeforeOpen", "kAfterOpen", "SceneOpened")):
            if self._add_scene_replace_callback(before, self._on_before_scene_replaced):
                self._add_scene_replace_callback(after, self._on_after_scene_replaced)
            else:
                self._script_jobs.append(cmds.scriptJob(event=[fallback, self._on_scene_change]))
        for name, callback in (
                ("kAfterSave", self._on_scene_saved),
                ("kAfterLoadReference", self._on_reference_changed),
                ("kAfterUnloadReference", self._on_reference_changed),
                ("kAfterImportReference", self._on_reference_changed),
                ("kAfterRemoveReference", self._on_reference_changed)):
            self._add_scene_replace_callback(name, callback)
        self._on_after_scene_replaced()

    def subscribe(self, observer):
        self._observers.append(observer)

        def unsubscribe():
            if observer in self._observers:
                self._observers.remove(observer)

        return unsubscribe

    def _publish(self):
        if self.closed or not self._observers:
            return
        snapshot = self.snapshot()
        for observer in tuple(self._observers):
            observer(snapshot)

    def metrics(self):
        if self._mode == CACHED_MODE or self._restart is not None or not self._session_ready():
            return {}
        get_metrics = getattr(self._session, "realtime_metrics", None)
        return (get_metrics() or {}) if callable(get_metrics) else {}

    def snapshot(self):
        """Current read-only state, queried on Maya's main thread."""
        character = None
        if self._scene is not None:
            try:
                character = self._scene.snapshot()
            except CharacterSceneError:
                pass
        objects = self.objects_state()
        scene_frame = None
        frame_range = self.settings.range_start, self.settings.range_end
        if self._started and not self.closed:
            try:
                timeline = MayaTimeline()
                scene_frame = timeline.current_frame()
                if not self.settings.custom_range:
                    frame_range = playback_frames(timeline.playback_range())
            except (RuntimeError, ValueError, TypeError, OverflowError):
                pass
        mode = self._mode
        diagnostic = self._diagnostics.latest
        return MappingProxyType({
            "connection": "reconnecting" if self._restart is not None else self._connection,
            "status": self._status.message, "mode": mode,
            "authority": CONTROL_UNREAL if mode == CACHED_MODE else CONTROL_MAYA,
            "fps": self._fps, "frame": scene_frame, "frame_range": frame_range,
            "root": character.root if character else self._pending_root,
            "outfit": character.outfit if character else None,
            "bone_count": len(character.bones) if character else 0,
            "curve_count": len(character.curve_names) if character else 0,
            "mesh_count": len(getattr(character, "mesh_paths", ())) if character else 0,
            "duplicates": tuple(getattr(character, "duplicate_paths", ())),
            "secondary": objects["secondary"], "objects": objects,
            "settings": self.settings, "cache": self._cached_view,
            "cache_status": self._cache_status, "sequence": self._sequence.snapshot(),
            "camera_import": deepcopy(self._camera_import),
            "camera_diagnostic": diagnostic if self._show_camera_result else {},
            "diagnostic": diagnostic,
            "connection_difference": dict(self._difference) if self._difference else None,
            "expression_feedback": self._expression_feedback(objects["members"]),
            "versions": {
                "maya_host": self._maya_version,
                "maya_plugin": __version__,
                "maya_protocol": PROTOCOL_VERSION,
                "ue_host": self._hello.get("ue_host_version"),
                "ue_plugin": self._hello.get("ue_plugin_version"),
                "ue_protocol": self._hello.get("version"),
            },
            "metrics": self.metrics(), "actions": self.actions(),
        })

    def actions(self):
        ready = self._session_ready()
        active = self._sequence.reserved
        cached_owner = self._cached_owns_session()
        two_objects = self._session_has_secondary()
        sequence = self._sequence
        connection_reason = (text("role_and_connection_required") if not ready else
                             text("capability_unavailable") if not self._supports_sequence() else
                             text("sequence_requires_scene") if not sequence.scene["sequence_path"] else "")
        switching = sequence.switch is not None
        can_switch = (cached_owner and sequence.cache_follow_supported and self._cached_view
                      and self._cached_view.state in (CachedPlayback.READY, CachedPlayback.REPLAYING,
                                                      CachedPlayback.PAUSED, CachedPlayback.SEEKED,
                                                      CachedPlayback.COMPLETED, CachedPlayback.STOPPED))
        start_reason = (connection_reason or
                        (text("sequence_cache_busy") if cached_owner and not can_switch else
                         text("sequence_wait") if sequence.pending or switching else
                         text("sequence_already_active") if active else ""))
        update_reason = connection_reason or (text("camera_waiting") if sequence.camera_request
                                              else self._camera_update_block()[1])
        busy = self._session is not None or self._restart is not None
        realtime = self._mode != CACHED_MODE
        view = self._cached_view
        clearing_cache = bool(view and view.state == CachedPlayback.CLEARING)
        can_capture = bool(view and view.can_capture and not switching)
        can_upload = bool(view and view.can_upload)
        can_cancel = bool(view and view.can_cancel)
        can_leave = bool(view and view.can_leave)
        animation = self.settings.workflow == WORKFLOW_ANIMATION
        cached_reason = (text("model_realtime_only") if not animation else
                         text("role_and_connection_required") if not ready else
                         text("cache_no_secondary") if two_objects else
                         text("cache_leave_sequence") if active else
                         text("cache_wait_capture"))
        state = {
            "connect": (True, ""),
            "set_display": (bool(self._pending_root or self._scene), text("set_role_first")),
            "select_duplicates": (bool(self._duplicate_paths()), text("no_duplicate_bones")),
            "blendshapes": (not animation, text("animation_always_passes_blendshapes")),
            "cap": (realtime and not can_cancel, text("cap_requires_realtime")),
            "realtime": ((realtime or can_leave) and not switching, text("realtime_unavailable")),
            "cached": (animation and ready and not (can_cancel or active or two_objects or clearing_cache or switching),
                       cached_reason),
            "range": (animation and not can_cancel, text("range_unavailable")),
            "capture": (not realtime and can_capture, text("capture_requires_cached")),
            "upload": (not realtime and can_upload, text("upload_requires_retention")),
            "cancel": (not realtime and can_cancel, text("cancel_requires_capture")),
            "start_sequence": (not start_reason, start_reason),
            "stop_sequence": (ready and (switching or sequence.enabled and not sequence.pending),
                              text("sequence_wait" if sequence.pending else "sequence_inactive")),
            "update_camera": (not update_reason, update_reason),
            "disconnecting": (busy, ""),
        }
        objects = self.object_actions()
        scene_imported = bool(self._camera_import.get("has_imported_scene"))
        state.update(
            set_secondary=objects["set"], remove_secondary=objects["remove"],
            join_secondary=objects["join"], clear_secondary=objects["clear"],
            import_camera=(not can_cancel, text("cache_wait_capture")),
            imported_scene=(scene_imported, ""),
        )
        return state

    def set_workflow(self, workflow):
        if workflow == self.settings.workflow or workflow not in WORKFLOWS:
            return
        if workflow != WORKFLOW_ANIMATION and (self._secondary_scene or self._secondary_invalid):
            self._show_error(make_diagnostic("OBJECT_SET_UNSUPPORTED"))
            return
        self._save_settings(workflow=workflow)
        self._restart_for_input_change()
        self._publish()

    def set_blendshapes(self, enabled):
        if bool(enabled) != self.settings.blendshapes_enabled:
            self._save_settings(blendshapes_enabled=bool(enabled))
            self._restart_for_input_change()
            self._publish()

    def set_popups(self, enabled):
        self._save_settings(show_popups=bool(enabled))
        self._publish()

    def set_playback_cap(self, value):
        value = normalize_playback_cap(value)
        if value == self.settings.playback_cap:
            return
        self._save_settings(playback_cap=value)
        if self._session is not None and self._mode != CACHED_MODE:
            self._session.change_cap(value)
        self._publish()

    def set_capture_range(self, custom, start=None, end=None):
        changes = {"custom_range": bool(custom)}
        if start is not None:
            changes["range_start"] = int(start)
        if end is not None:
            changes["range_end"] = int(end)
        self._save_settings(**changes)
        self._publish()

    def _selected_capture_range(self):
        if self.settings.custom_range:
            return self.settings.range_start, self.settings.range_end
        return None

    def _refresh_fps(self):
        try:
            self._fps = frames_per_second(cmds.currentUnit(query=True, time=True))
        except (RuntimeError, ValueError):
            self._fps = None
        self._publish()
        return self._fps

    def _set_connected(self, connected, status, *, from_character=False):
        if connected:
            self._connection = "connected"
        elif self._connection not in ("connecting", "interrupted") or self._session is None:
            if self._connection != "interrupted":
                self._connection = "idle"
        self._status = _ConnectionStatus(status, from_character)
        self._publish()

    def _choose_enum(self, candidates):
        if len(candidates) == 1:
            return candidates[0]
        chosen = self._request("choose_enum", tuple(candidates))
        if chosen not in candidates:
            raise InteractionCancelled()
        return chosen

    def _request(self, kind, data):
        if self._interact is not None and not self.closed:
            return self._interact(kind, data)
        return None

    @property
    def _last_diagnostic(self):
        return self._diagnostics.latest

    @_last_diagnostic.setter
    def _last_diagnostic(self, diagnostic):
        self._diagnostics.record(diagnostic)

    def _operation_succeeded(self, operation, stamp=None):
        self._diagnostics.record({}, operation, "success", stamp)

    def _notify_diagnostic(self, diagnostic, warning=False):
        self._request("warning" if warning else "error", diagnostic)

    def _show_warning(self, warning):
        self._notify_diagnostic(self._warning_diagnostic(warning), warning=True)

    def _show_error(self, diagnostic, session=False, operation=None):
        self._diagnostics.record(diagnostic, operation)
        self._publish()
        if self.settings.show_popups or (not session and operation != "preview"
                                         and self._diagnostics.operation not in ("connect", "reconnect")):
            self._notify_diagnostic(diagnostic)

    def _save_settings(self, *, operation=None, **changes):
        if operation is not None:
            self._operation_succeeded(operation)
        settings = replace(self.settings, **changes)
        if settings != self.settings:
            self._settings = settings
            self._write_scene_settings()

    def _write_scene_settings(self):
        if self._preferences is None or not self._scene_path:
            return
        try:
            self._preferences.save(self._scene_path, self.settings)
        except (OSError, ValueError) as error:
            self._diagnostics.record(make_diagnostic("PREFERENCES_WRITE_FAILED", details=str(error)),
                                     "preferences_save", "warning")
            self._publish()

    def _on_scene_saved(self, *unused):
        if self.closed:
            return
        path = cmds.file(query=True, sceneName=True) or ""
        if ScenePreferences.scene_key(path) != ScenePreferences.scene_key(self._scene_path):
            self._scene_path = path
            self._write_scene_settings()

    def _scene_event_sink(self, callback):
        generation = self._scene_generation

        def event_sink(event):
            if not self.closed and generation == self._scene_generation:
                callback(event)

        return event_sink

    def _on_scene_change(self, *unused):
        self._on_before_scene_replaced()
        if self._preferences is not None:
            self._on_after_scene_replaced()

    def _on_before_scene_replaced(self, *unused):
        if self.closed:
            return
        self._scene_generation += 1
        self._object_set_detail = ""
        self._reference_refresh_pending = False
        self._clear_role("Maya scene was opened or replaced")
        self._clear_secondary()

    def _on_after_scene_replaced(self, *unused):
        if self.closed:
            return
        self._scene_path = cmds.file(query=True, sceneName=True) or ""
        defaults = SceneSettings(playback_cap=load_playback_cap())
        self._diagnostics = DiagnosticHistory()
        self._connection = "idle"
        self._difference = None
        self._hello = {}
        self._sequence = SequenceFollow()
        self._status = _ConnectionStatus("")
        try:
            self._settings = self._preferences.load(self._scene_path, defaults)
        except (OSError, ValueError) as error:
            self._settings = defaults
            self._diagnostics.record(make_diagnostic("PREFERENCES_READ_FAILED", details=str(error)),
                                     "preferences", "warning")
        self._refresh_camera_import()
        self._restore_saved_roles()
        self._refresh_fps()
        self._publish()

    def _supports_sequence(self):
        hello = getattr(self._session, "hello_reply", None) or {}
        return bool(hello.get("capabilities", {}).get("sequence_follow"))

    def _send_camera_reference(self):
        if not self._session_ready() or not self._supports_sequence():
            return
        try:
            self._sequence.send_reference(self._session, self._camera_import)
        except StreamingSessionError as error:
            self._show_error(make_diagnostic(error.code, error.message, details=error.details),
                             session=True, operation="camera_import")

    def _refresh_camera_import(self):
        from .camera_import import read_imported_camera_state

        state = read_imported_camera_state()
        changed = state != self._camera_import
        self._camera_import = state
        self._send_camera_reference()
        return changed

    def _on_undo_redo(self, *unused):
        if not self.closed and self._refresh_camera_import():
            # The last operation's result stays in Diagnostics after history changes the scene.
            self._show_camera_result = False
            self._publish()

    def _camera_update_busy_code(self):
        if self._cached_owns_session():
            return "CACHE_NOT_CLEARED"
        if maya_is_playing() or (self._cached_view and self._cached_view.can_cancel):
            return "CAMERA_UPDATE_BUSY"
        return ""

    def _camera_update_block(self):
        busy = self._camera_update_busy_code()
        if busy == "CACHE_NOT_CLEARED":
            return busy, DIAGNOSTICS[busy][1]
        if busy:
            return busy, DIAGNOSTICS[busy][0]
        source = self._camera_import.get("sequence_path")
        if source and source != self._sequence.scene["sequence_path"]:
            return "SHOT_IMPORT_SCENE_CONFLICT", text("sequence_other_source")
        return "", ""

    def _camera_identity(self):
        from .camera_import import camera_update_settings, imported_camera_identity

        camera = self._camera_import
        return (self._scene_generation, imported_camera_identity(), camera.get("sequence_path"),
                camera.get("shots_digest"), camera.get("last_imported_at"),
                camera.get("output_resolution"), camera_update_settings(),
                not cmds.undoInfo(query=True, redoQueueEmpty=True), cmds.upAxis(query=True, axis=True))

    def update_camera(self):
        """Request the current sequence's cameras only on the animator's explicit action."""
        if (self.closed or not self._session_ready() or not self._supports_sequence()
                or not self._sequence.scene["sequence_path"] or self._sequence.camera_request):
            return
        self._show_camera_result = True
        self._refresh_camera_import()
        code, reason = self._camera_update_block()
        if code:
            self._show_error(make_diagnostic(code, details=reason), operation="camera_import")
            return
        try:
            self._sequence.request_camera(self._session, self._camera_identity())
        except ShotPackageError as error:
            self._show_error(make_diagnostic(error.code, details=error.detail), operation="camera_import")
        except StreamingSessionError as error:
            self._show_error(make_diagnostic(error.code, error.message, details=error.details),
                             operation="camera_import")
        self._publish()

    def _invalidate_camera_request(self):
        if self._sequence.camera_request is not None:
            self._sequence.camera_request = None
            self._sequence.camera_preview = None
            self._show_camera_result = True
            self._diagnostics.record(make_diagnostic("CAMERA_UPDATE_EXPIRED"), "camera_import")

    def _require_camera_request(self, session, request, reply):
        busy = self._camera_update_busy_code()
        if busy:
            raise ShotPackageError(busy, "")
        self._refresh_camera_import()
        try:
            identity = self._camera_identity()
        except ShotPackageError as error:
            raise ShotPackageError("CAMERA_UPDATE_EXPIRED", error.detail) from error
        if (self._session is not session or not self._session_ready()
                or self._session_id_of(session) != reply["session_id"]
                or self._sequence.camera_request is not request
                or not request.matches(reply, identity)
                or request.selection_revision != self._sequence.scene["selection_revision"]
                or request.sequence_path != self._sequence.scene["sequence_path"]
                or request.selection_revision < session.latest_selection_revision):
            raise ShotPackageError("CAMERA_UPDATE_EXPIRED", "")

    def _receive_camera(self, session, reply):
        from .camera_import import apply_shot_package, camera_settings_change

        request = self._sequence.camera_request
        if request is None or self._sequence.camera_preview or reply["request_id"] != request.request_id:
            return
        self._show_camera_result = True
        try:
            if reply["code"]:
                self._diagnostics.record(error_reply_diagnostic(reply), "camera_import")
                return
            package = validate_camera_manifest(reply["manifest"], request.sequence_path)
            self._require_camera_request(session, request, reply)
            digest = package.source["shots_digest"]
            if request.confirmed_digest:
                # This validated fingerprint covers all camera keys, rate and gate.
                if digest != request.confirmed_digest:
                    raise ShotPackageError("CAMERA_UPDATE_EXPIRED", "")
            else:
                changes = camera_settings_text(camera_settings_change(package))
                redo = not cmds.undoInfo(query=True, redoQueueEmpty=True)
                if changes or redo:
                    title = text("camera_preview").format(package.source["sequence_name"])
                    warning = text("camera_redo_warning") if redo else ""
                    self._sequence.camera_preview = CameraPreview(
                        digest, {key: reply[key] for key in ("session_id", "selection_revision", "sequence_path")},
                        self._sequence.scene["shots_digest"], "\n".join(filter(None, (title, changes, warning))))
                    return

            source_digest = self._sequence.scene["shots_digest"]

            def require_current():
                self._require_camera_request(session, request, reply)
                if self._sequence.scene["shots_digest"] != source_digest:
                    raise ShotPackageError("CAMERA_UPDATE_EXPIRED", "")

            self._import_cameras(lambda: apply_shot_package(package, before_edit=require_current))
        except ShotPackageError as error:
            self._diagnostics.record(make_diagnostic(error.code, details=error.detail), "camera_import")
        finally:
            if self._sequence.camera_request is request and not self._sequence.camera_preview:
                self._sequence.camera_request = None

    def cancel_camera_update(self):
        if self._sequence.camera_preview:
            self._sequence.camera_preview = None
            self._sequence.camera_request = None
            self._show_camera_result = False
            self._publish()

    def apply_camera_update(self):
        sequence, session = self._sequence, self._session
        request, preview = sequence.camera_request, sequence.camera_preview
        if self.closed or not request or not preview:
            return
        sequence.camera_preview = None
        try:
            self._require_camera_request(session, request, preview.reply)
            if sequence.scene["shots_digest"] != preview.source_digest:
                raise ShotPackageError("CAMERA_UPDATE_EXPIRED", "")
            # UE cannot report a comparison digest before the first import.
            # Ask for a fresh sample on consent, with a distinct request ID.
            sequence.camera_request = None
            sequence.request_camera(session, request.camera_identity,
                                    confirmed_digest=preview.package_digest)
        except ShotPackageError as error:
            self._diagnostics.record(make_diagnostic(error.code, details=error.detail), "camera_import")
        except StreamingSessionError as error:
            self._diagnostics.record(make_diagnostic(error.code, error.message, details=error.details),
                                     "camera_import")
        finally:
            if sequence.camera_request is request:
                sequence.camera_request = None
            self._publish()

    def preview_shot_package(self, path):
        from .camera_import import preview_shot_package

        preview = preview_shot_package(path)
        lines = [text("camera_preview").format(preview.package.source["sequence_name"]),
                 camera_settings_text(preview.settings) or text("camera_settings_unchanged")]
        if preview.redo:
            lines.append(text("camera_redo_warning"))
        return self._scene_generation, preview, "\n".join(lines)

    def import_shot_package(self, path, prepared=None):
        """Import an offline camera package into the current Maya scene."""
        if self.closed:
            return
        if self._cached_view and self._cached_view.can_cancel:
            self._show_error(make_diagnostic("CAMERA_UPDATE_BUSY"), operation="camera_import")
            return
        from .camera_import import apply_preview

        try:
            generation, preview, summary = prepared or self.preview_shot_package(path)
        except ShotPackageError as error:
            self._show_camera_result = True
            self._show_error(make_diagnostic(error.code, details=error.detail), operation="camera_import")
            return
        include_scene = False
        if preview.package.scene_path is not None:
            choice = self._request("import_camera_scene", summary)
            if choice not in ("camera", "scene"):
                return
            include_scene = choice == "scene"
        if self.closed:
            return

        def require_current():
            if self.closed or self._scene_generation != generation:
                raise ShotPackageError("SHOT_IMPORT_CHANGED", "")
            if self._cached_view and self._cached_view.can_cancel:
                raise ShotPackageError("CAMERA_UPDATE_BUSY", "")

        def import_offline():
            require_current()
            result = apply_preview(path, preview, include_scene, require_current)
            self._invalidate_camera_request()
            return result

        self._import_cameras(import_offline)

    def _import_cameras(self, apply):
        self._show_camera_result = True
        session = self._session
        try:
            with session.importing_camera() if session is not None else nullcontext():
                result = apply()
        except ShotPackageError as error:
            if error.code == "SHOT_IMPORT_ROLLBACK_FAILED":
                self._refresh_camera_import()
                self._refresh_fps()
            diagnostic = make_diagnostic(error.code, details=error.detail)
            if getattr(error, "history_lost", ""):
                diagnostic["summary"] += "\n" + text(error.history_lost)
            self._show_error(diagnostic, operation="camera_import")
            return
        self._camera_import = result.state
        diagnostic, outcome = shot_import_diagnostic(result)
        self._diagnostics.record(diagnostic, "camera_import", outcome)
        self._send_camera_reference()
        self._refresh_fps()

    def toggle_imported_scene(self):
        if self.closed or not self._camera_import.get("has_imported_scene"):
            return

        from .camera_import import set_imported_scene_visible

        try:
            set_imported_scene_visible(not self._camera_import["scene_visible"])
        except ShotPackageError as error:
            self._show_camera_result = True
            self._show_error(make_diagnostic(error.code, details=error.detail), operation="camera_scene_visibility")
            return
        self._refresh_camera_import()
        self._publish()

    def remove_imported_scene(self):
        if self.closed or not self._camera_import.get("has_imported_scene"):
            return
        generation = self._scene_generation
        if not self._request("remove_imported_scene", None):
            return
        if self.closed or generation != self._scene_generation:
            return

        from .camera_import import remove_imported_scene

        self._show_camera_result = True
        try:
            removed = remove_imported_scene()
        except ShotPackageError as error:
            self._show_error(make_diagnostic(error.code, details=error.detail), operation="camera_scene_remove")
            return
        self._refresh_camera_import()
        self._diagnostics.record({"summary": text("camera_scene_removed").format(removed)},
                                 "camera_scene_remove", "success")
        self._publish()

    @staticmethod
    def _exact_scene_path(path):
        return bool(path and (cmds.ls(path, long=True) or []) == [path])

    def _restore_saved_roles(self, references=False):
        settings = self.settings
        missing = []
        for root, display, attribute, secondary in (
                (settings.root, settings.display, settings.display_attribute, False),
                (settings.secondary_root, settings.secondary_display,
                 settings.secondary_display_attribute, True)):
            if not root or (secondary and self._secondary_scene is None):
                # A saved secondary is a preset. Only an explicit join captures it.
                continue
            root_exists = self._exact_scene_path(root)
            scene = self._secondary_scene if secondary else self._scene
            if references and scene is not None:
                try:
                    current_root = scene.snapshot().root
                except CharacterSceneError:
                    current_root = None
                if current_root != root or not root_exists:
                    if secondary:
                        self.disconnect(
                            status="Maya secondary object changed", code="SUBJECT_CHANGED")
                        self._clear_secondary(invalid=True)
                        continue
                    self._clear_role("Maya character changed")
                    scene = None
            if not root_exists or (secondary and roots_overlap(self._primary_root(), root)):
                missing.append(root)
                continue
            explicit_display = bool(display)
            discover_display = True
            if display:
                try:
                    if not self._exact_scene_path(display):
                        raise CharacterSceneError("INVALID_DISPLAY")
                    display, attribute = CharacterScene._resolve_display(root, display, attribute)
                except (RuntimeError, ValueError) as error:
                    missing_display = "{0}.{1}".format(display, attribute)
                    details = self._scene_diagnostic(error)["details"]
                    if missing_display not in details:
                        details = "\n".join(filter(None, (missing_display, details)))
                    missing.append(details)
                    display = attribute = None
                    discover_display = False
            try:
                if references and scene is not None:
                    if explicit_display:
                        if scene.display_binding != (display, attribute):
                            if display:
                                scene.set_display_controller(display, attribute)
                            else:
                                scene.clear_display_controller()
                        if not secondary:
                            display_uuid = cmds.ls(display, uuid=True)[0] if display else None
                            self._capture_args = (root, display_uuid, attribute, discover_display)
                    continue
                if not secondary:
                    self._capture_scene(root, display or None, attribute or None,
                                        restoring=True, discover_display=discover_display)
            except (RuntimeError, ValueError) as error:
                diagnostic = self._scene_diagnostic(error)
                details = diagnostic["details"] or diagnostic["summary"]
                missing.append("{0}\n{1}".format(root, details))
        if missing:
            self._diagnostics.record(
                make_diagnostic("PREFERENCES_ROLE_MISSING", details="\n".join(missing)),
                "preferences", "warning")
            self._status = _ConnectionStatus(self._last_diagnostic["summary"])

    def _on_reference_changed(self, *unused):
        if self.closed or self._reference_refresh_pending:
            return
        self._reference_refresh_pending = True
        generation = self._scene_generation

        def restore():
            if self.closed or generation != self._scene_generation:
                return
            self._reference_refresh_pending = False
            self._restore_saved_roles(references=True)
            self._publish()

        if self._defer_ui(restore) is False:
            self._reference_refresh_pending = False

    def _add_scene_replace_callback(self, name, callback=None):
        if om is None:
            return False
        messages = getattr(om, "MSceneMessage", None)
        message = getattr(messages, name, None)
        if message is None:
            return False
        self._scene_replace_callbacks.append(messages.addCallback(
            message, callback or self._on_before_scene_replaced))
        return True

    def _on_maya_exiting(self, *unused):
        host_close = self._on_host_close
        self.close()
        if host_close is not None:
            host_close()

    def close(self, *unused):
        if self.closed:
            return
        self.closed = True
        self._scene_generation += 1
        self._observers.clear()
        self._interact = self._on_host_close = None
        for job in self._script_jobs:
            try:
                if cmds.scriptJob(exists=job):
                    cmds.scriptJob(kill=job, force=True)
            except (RuntimeError, TypeError):
                pass
        self._script_jobs.clear()
        callbacks, self._scene_replace_callbacks = self._scene_replace_callbacks, []
        if self._maya_exit_callback is not None:
            callbacks.append(self._maya_exit_callback)
            self._maya_exit_callback = None
        for callback in callbacks:
            try:
                om.MMessage.removeCallback(callback)
            except (RuntimeError, TypeError):
                pass
        self._clear_role("Maya panel closed")
        self._session = None
        self._clear_secondary()

    @property
    def _mode(self):
        """The state that drives time on the connection, read from its time control."""
        control = self._time_control()
        if control is None or (control.state == SEQUENCE_MODE and not self._sequence.enabled):
            return REALTIME_MODE
        return control.state

    def _time_control(self):
        return getattr(self._session, "time_control", None)

    def _warning_signature(self, warning):
        missing_unreal = tuple(sorted(warning.get("missing_in_unreal") or ()))
        missing_maya = tuple(sorted(warning.get("missing_in_maya") or ()))
        remaps = tuple(sorted(warning.get("bone_name_remaps") or ()))
        return (missing_unreal, missing_maya, remaps)

    def _session_ready(self):
        session = self._session
        if session is None:
            return False
        ready = getattr(session, "is_ready", None)
        if callable(ready):
            try:
                return bool(ready())
            except (AttributeError, RuntimeError, TypeError):
                return False
        if ready is not None:
            return bool(ready)
        return False

    def _ensure_cached_playback(self):
        if self.settings.workflow != WORKFLOW_ANIMATION or self._session is None \
                or self._scene is None or self._cached_playback is None:
            raise CachedPlaybackError(
                "CACHED_PLAYBACK_NOT_READY",
                text("cache_requires_role"))
        return self._cached_playback

    def set_mode(self, mode):
        if self._sequence.switch is not None:
            return
        if mode == CACHED_MODE and self.settings.workflow != WORKFLOW_ANIMATION:
            return
        if mode == CACHED_MODE:
            if self._session_has_secondary():
                self._publish()
                self._show_error(make_diagnostic(
                    "OBJECT_SET_UNSUPPORTED",
                    text("cache_single_character"),
                    solution=text("cache_remove_secondary")))
                return
            if not self._session_ready():
                self._publish()
                self._show_error(make_diagnostic(
                    "CACHED_PLAYBACK_NOT_READY",
                    text("cache_requires_role")))
                return
            try:
                cached = self._ensure_cached_playback()
                cached.enter()
                self._invalidate_camera_request()
                self._operation_succeeded("cached_mode")
                self._set_connected(
                    True,
                    text("cache_entered"))
            except CachedPlaybackError as error:
                self._publish()
                self._show_error(make_diagnostic(
                    error.code if error.code in DIAGNOSTICS else "INTERNAL_ERROR",
                    error.message, details=error.details))
        elif self._sequence.reserved:
            self._publish()
            return
        else:
            if self._cached_playback is not None and self._mode == CACHED_MODE:
                self._cached_playback.leave()
                return
            if self._session_ready():
                self._set_connected(True, text("connected_realtime"))
            else:
                self._set_connected(False, text("disconnected"))
        self._publish()

    def capture_cache(self):
        if self._mode != CACHED_MODE or self._sequence.switch is not None:
            return
        self._diagnostics.begin("cache")
        self._cache_attempt = self._diagnostics.stamp
        previous_view, previous_status = self._cached_view, self._cache_status
        try:
            cached = self._ensure_cached_playback()
            self._cache_status = text("cache_preparing")
            self._publish()
            cached.capture(capture_range=self._selected_capture_range())
        except CachedPlaybackError as error:
            diagnostic = make_diagnostic(
                error.code if error.code in DIAGNOSTICS else "INTERNAL_ERROR",
                error.message, details=error.details)
            if error.display_text:
                diagnostic["summary"], diagnostic["solution"] = error.display_text
            self._show_error(diagnostic)
        except (RuntimeError, ValueError) as error:
            diagnostic = make_diagnostic("INTERNAL_ERROR", str(error), details=str(error))
            self._show_error(diagnostic)
        finally:
            # Preflight can reject the range before publishing a playback view.
            if self._cached_view is previous_view:
                self._cache_status = previous_status
            self._publish()

    def upload_cache(self):
        if self._mode != CACHED_MODE:
            return
        self._diagnostics.begin("cache")
        self._cache_attempt = self._diagnostics.stamp
        try:
            cached = self._ensure_cached_playback()
            cached.upload_retained_cache()
        except CachedPlaybackError as error:
            diagnostic = make_diagnostic(
                error.code if error.code in DIAGNOSTICS else "INTERNAL_ERROR",
                error.message, details=error.details)
            self._show_error(diagnostic)
        finally:
            self._publish()

    def cancel_capture(self):
        if self._cached_playback is not None:
            self._cached_playback.cancel_capture()
            if self._cached_view and self._cached_view.state == CachedPlayback.CAPTURING:
                self._cache_status = text("cache_cancelling")
                self._publish()

    def _on_cached_playback_view(self, view):
        previous = self._cached_view
        self._cached_view = view
        if self.closed or self._restart is not None:
            return
        state = view.state
        status = {
            CachedPlayback.CAPTURING: text("cache_capturing"),
            CachedPlayback.UPLOADING: text("cache_uploading"),
            CachedPlayback.READY: text("cache_ready"),
            CachedPlayback.REPLAYING: text("cache_replaying"),
            CachedPlayback.PAUSED: text("cache_paused"),
            CachedPlayback.COMPLETED: text("cache_completed"),
            CachedPlayback.STOPPED: text("cache_stopped"),
            CachedPlayback.CLEARING: text("cache_clear_unconfirmed"),
        }.get(state, "")
        if state == CachedPlayback.CAPTURING:
            self._invalidate_camera_request()
            if view.waiting_clear:
                status = text("cache_waiting_clear")
        if state == CachedPlayback.REPLAYING and not view.current:
            status = text("cache_local_playback")
        elif state == CachedPlayback.REPLAYING and view.loop_round:
            status = text("cache_loop")
        elif state == CachedPlayback.SEEKED:
            status = text("cache_seek")
        elif state == CachedPlayback.PAUSED and view.source_frame is not None:
            status = text("cache_paused_at")
        elif state == CachedPlayback.COMPLETED and view.segment_start is not None:
            status = text("cache_segment_done")
        self._cache_status = status.format(view.current, view.total, view.loop_round,
                                           view.source_frame, view.segment_start,
                                           view.segment_end)
        if view.diagnostic:
            diagnostic = view.diagnostic
            # A cached-playback object is attached to every eligible live
            # connection. Its detached view mirrors a connection failure.
            if state != CachedPlayback.DETACHED and (
                    previous is None or previous.diagnostic != diagnostic):
                self._diagnostics.record(diagnostic, "cache", "failure", self._cache_attempt)
            self._cache_status = diagnostic["summary"]
            if state == CachedPlayback.REALTIME:
                self._cache_status = text("cache_resumed_realtime").format(self._cache_status)
            if state != CachedPlayback.DETACHED:
                self._set_connected(self._session_ready(), self._cache_status)
        elif state == CachedPlayback.READY and (previous is None or previous.state != state):
            self._operation_succeeded("cache", stamp=self._cache_attempt)
        elif state == CachedPlayback.REALTIME and previous is not None and previous.state == CachedPlayback.CLEARING:
            self._operation_succeeded("realtime_mode")
            self._set_connected(True, text("connected_realtime"))
        self._publish()

    def _selected_display(self):
        selected = cmds.ls(selection=True, long=True) or []
        if len(selected) != 1:
            raise CharacterSceneError("DISPLAY_SELECTION_REQUIRED")
        return long_transform(selected[0])

    def _duplicate_paths(self):
        if self._scene is None:
            return ()
        try:
            return self._scene.snapshot().duplicate_paths
        except CharacterSceneError:
            return ()

    def select_duplicate_bones(self):
        # A diagnostic action renders the real connection state; it never
        # falsifies the indicator independently of the Streaming session.
        connected = self._session_ready()
        existing = [path for path in self._duplicate_paths() if cmds.objExists(path)]
        if not existing:
            self._publish()
            self._set_connected(connected, text("duplicates_missing"))
            return
        cmds.select(existing, replace=True)
        self._set_connected(connected, text("duplicates_selected").format(len(existing)))

    def _scene_diagnostic(self, error, default_code="ROLE_SETUP_FAILED"):
        if not isinstance(error, CharacterSceneError):
            return make_diagnostic(default_code, details=str(error))
        code = error.code if error.code in DIAGNOSTICS else default_code
        context = error.context
        description = SCENE_ERROR_DETAILS.get(context.get("reason"))
        message = error.message if error.message != error.code else ""
        details = error.details if error.details != error.code else ""
        if description:
            details = description.format(**context)
        return make_diagnostic(code, message, details=details)

    def _capture_scene(self, root, display=None, display_attribute=None,
                       saved_display_uuid=None, restoring=False, discover_display=True):
        try:
            scene = CharacterScene.capture(
                root, display=display, display_attribute=display_attribute,
                on_event=self._scene_event_sink(self._on_character_scene_event),
                saved_display_uuid=saved_display_uuid, discover_display=discover_display)
        except CharacterSceneError as error:
            if (error.code == "AMBIGUOUS_DISPLAY_ATTRIBUTE" and display is not None
                    and not restoring):
                attribute = self._choose_enum(
                    error.context.get("attribute_candidates", ()))
                return self._capture_scene(root, display, attribute)
            raise
        self._adopt_scene(scene, root, saved_display_uuid, display, display_attribute,
                          discover_display)
        return scene

    def _adopt_scene(self, scene, root, saved_display_uuid=None, display=None,
                     display_attribute=None, discover_display=True):
        self._scene = scene
        self._pending_root = None
        if display is not None:
            saved_display_uuid = cmds.ls(display, uuid=True)[0]
        self._capture_args = (root, saved_display_uuid, display_attribute, discover_display)
        self._publish()

    def set_role(self):
        self._set_selected_role(connecting=False)

    def _check_primary_root(self, root):
        configured = self.settings.secondary_root
        live = self._secondary_scene.snapshot().root if self._secondary_scene else None
        if any(path and roots_overlap(path, root) for path in (configured, live)):
            raise CharacterSceneError("PRIMARY_ROOT_OVERLAP")

    def _set_selected_role(self, connecting):
        require_maya()
        self._diagnostics.begin("connect" if connecting else "role")
        try:
            root = selected_root()
            self._check_primary_root(root)
            if connecting and self.settings.root and root != self.settings.root:
                # Validate without leaving live callbacks on a candidate during a modal dialog.
                CharacterScene.capture(root).close()
                generation, settings = self._scene_generation, self.settings
                identity = cmds.ls(root, uuid=True)
                if not self._request("replace_role", (settings.root, root)):
                    return
                if (self.closed or generation != self._scene_generation
                        or settings is not self.settings
                        or self._scene is not None or self._session is not None):
                    return
                if (selected_root() != root or not identity
                        or cmds.ls(root, uuid=True) != identity):
                    raise CharacterSceneError("SUBJECT_CHANGED")
                self._restore_saved_roles(references=True)
                if self._scene is not None:
                    self._set_connected(False, text("role_restored"))
                    return
                self._check_primary_root(root)
            scene = CharacterScene.capture(
                root, on_event=self._scene_event_sink(self._on_character_scene_event))
            snapshot = scene.snapshot()
            replaced = self._clear_role("Maya character was explicitly set again")
            self._adopt_scene(scene, root)
            status = text("role_captured")
            if snapshot.duplicate_paths:
                status += text("duplicate_bones_found").format(
                    len(snapshot.duplicate_paths))
            status += bind_conflict_status(snapshot)
            if replaced:
                status = self._last_diagnostic.get("summary", status) + " · " + status
            self._save_settings(operation="role", root=snapshot.root, display="", display_attribute="")
            self._set_connected(False, status, from_character=not replaced)
            return True
        except (RuntimeError, ValueError) as error:
            diagnostic = self._scene_diagnostic(error)
            self._set_connected(self._session_ready(), diagnostic["summary"])
            self._show_error(diagnostic)

    def set_display_controller(self):
        self._diagnostics.begin("display")
        try:
            root = self._primary_root()
            if not root:
                raise CharacterSceneError("DISPLAY_ROOT_REQUIRED")
            # Validate the requested selection first: an invalid selection
            # must never tear down the live session or a usable scene.
            display = self._selected_display()
            try:
                display, attribute = CharacterScene._resolve_display(root, display, None)
            except CharacterSceneError as error:
                if error.code != "AMBIGUOUS_DISPLAY_ATTRIBUTE":
                    raise
                attribute = self._choose_enum(error.context.get("attribute_candidates", ()))
                display, attribute = CharacterScene._resolve_display(root, display, attribute)
        except InteractionCancelled:
            return
        except (RuntimeError, ValueError) as error:
            self._show_error(self._scene_diagnostic(error))
            return
        try:
            if self._scene is not None:
                self._scene.set_display_controller(display, attribute)
                self._capture_args = (root, cmds.ls(display, uuid=True)[0], attribute, True)
                self._save_settings(operation="display", root=root,
                                    display=display, display_attribute=attribute)
                self._set_connected(self._session_ready(), text("display_source_set"),
                                    from_character=True)
                return
            # One clean termination before the replacement: the old Streaming
            # session ends while the old Character scene is still usable, so
            # a late old-session event can never close the new capture.
            self.disconnect(status=text("display_changing"))
            self._clear_scene(keep_pending=True)
            self._pending_root = root
            snapshot = self._capture_scene(root, display=display,
                                           display_attribute=attribute).snapshot()
            self._save_settings(operation="display", root=snapshot.root,
                                display=display, display_attribute=attribute)
            status = text("display_captured")
            self._set_connected(False, status + bind_conflict_status(snapshot), from_character=True)
        except (RuntimeError, ValueError) as error:
            self._show_error(self._scene_diagnostic(error))

    def _on_scene_refresh(self, event, *, primary):
        participates = primary or self._session_has_secondary()
        if event.kind == "character_change_started":
            if participates:
                self._restart_for_input_change()
            return
        if event.kind == "character_refreshed" and participates and self._restart is not None:
            self._schedule_restart(self._session)

        if (primary and self._session is None and self._restart is None
                and self._connection == "idle" and self._connection_stop_diagnostic is None):
            if event.inputs_changed:
                status = text("outfit_changed" if event.outfit_changed else "inputs_updated")
            elif event.kind == "display_changed" and self._status.from_character:
                status = text("display_updated")
            else:
                status = None
            if status:
                self._set_connected(False, status + bind_conflict_status(event.snapshot),
                                    from_character=True)
                return
        self._publish()

    def _on_character_scene_event(self, event):
        if event.kind == "character_invalidated":
            self._on_character_invalidated(event.error)
            self._scene = None
            self._pending_root = None
            self._capture_args = None
            self._publish()
        else:
            self._on_scene_refresh(event, primary=True)

    def _on_character_invalidated(self, error):
        if error.code == "CHARACTER_ROOT_DESTROYED":
            self._maya_subject_id = uuid4().hex
            self.disconnect(status=error.message, code="SUBJECT_CHANGED")
        else:
            self._restart_for_input_change()
            if self._restart is not None and self._session is not None:
                self._session.cancel_restart(self._scene_diagnostic(error))
            else:
                self.disconnect(status=error.message)

    def _restart_for_input_change(self):
        self._input_revision += 1
        session = self._session
        if session is None:
            self._discard_cached_playback()
            return
        operation = session.request_restart(self._input_revision)
        if operation is None:
            if self._restart is None and session.poll_connection():
                self.disconnect(status=text("input_changed_connect"))
            return
        if self._restart is None:
            self._diagnostics.begin("reconnect")
            self._pending_connect_attempt = self._diagnostics.stamp
        self._restart = operation
        self._set_connected(False, text("reconnecting_peer"))
        self._schedule_restart(session)

    def _schedule_restart(self, session):
        if session is None or self._restart_dispatch is session:
            return
        self._restart_dispatch = session

        def advance():
            if self._restart_dispatch is session:
                self._restart_dispatch = None
            if self._session is session:
                self._advance_restart(session)

        if self._defer_ui(advance) is False and self._restart_dispatch is session:
            self._restart_dispatch = None

    def _release_restart_resources(self, session):
        if self._restart_released is session:
            return None
        self._restart_released = session
        failures = []
        if session is not None:
            session.release_restart_leases()
        try:
            cache_failure = self._discard_cached_playback(verify_restoration=True)
            if cache_failure:
                failures.append(cache_failure)
        except (RuntimeError, ValueError) as error:
            failures.append(str(error))
        self._sequence = SequenceFollow()
        if failures:
            return make_diagnostic("INTERNAL_ERROR", details="; ".join(failures))
        return None

    def _advance_restart(self, session):
        operation, phase, token = session.restart_status()
        if operation is None:
            return
        self._restart = operation
        self._set_connected(False, text("reconnecting_peer"))
        self._publish()
        if phase is not None:
            failure = self._release_restart_resources(session)
            if failure:
                self._restart_recovery_failure = failure
                session.cancel_restart(failure)
                return
        if operation.failure is not None:
            return
        if phase is None and session.hello_reply is None:
            return
        try:
            if (self._scene is not session.object_scenes()[session.object_id]
                    or self._secondary_scene is not session.secondary_scene
                    or session.removal_pending):
                session.cancel_restart(make_diagnostic(
                    "SUBJECT_CHANGED", details="Maya character or object set changed"))
                return
            scenes = session.object_scenes().values()
            snapshots = [scene.refresh_for_restart() for scene in scenes]
            if len(snapshots) > 1 and self.settings.workflow != WORKFLOW_ANIMATION:
                raise StreamingSessionError(
                    "OBJECT_SET_UNSUPPORTED", text("model_single_character"))
            fps = validate_frame_rate(frames_per_second(cmds.currentUnit(query=True, time=True)))
            if self._session is not session or operation.failure is not None:
                return
            operation, phase, token = session.restart_status()
            if operation is None:
                return
            if phase == "coordinating":
                prepared = (session, self._input_revision)
                if prepared != self._restart_prepared:
                    session.prepare_restart(self._input_revision)
                    self._restart_prepared = prepared
            elif phase == "permitted":
                source, targets = session.restart_identities()
                permit_session_id = session.hello_reply["session_id"]
                self._session = None
                try:
                    handoff = (operation, token, source, targets, permit_session_id)
                    self._start_connection(fps, handoff,
                                           session.maya_subject_id)
                finally:
                    session.stop()
            else:
                session.prepare_restart_init(snapshots, self.settings.workflow, self.settings.blendshapes_enabled)
        except (CharacterSceneError, StreamingSessionError, RuntimeError, ValueError) as error:
            code = getattr(error, "code", "INTERNAL_ERROR")
            diagnostic = make_diagnostic(code, str(error), details=getattr(error, "details", str(error)))
            session.cancel_restart(diagnostic)

    def _on_time_unit_changed(self, *unused):
        if self.closed:
            return
        fps = self._refresh_fps()
        if fps is None:
            if self._session is not None:
                self._session.change_rate(0.0)
            return
        try:
            validate_frame_rate(fps)
        except ValueError:
            if self._session is not None:
                self._session.change_rate(fps)
            return
        if self._session is not None:
            self._session.change_rate(fps)

    def connect(self):
        require_maya()
        if self._session is not None or self._restart is not None:
            return
        try:
            if self._scene is None:
                if self._capture_args is not None:
                    root, display_uuid, attribute, discover_display = self._capture_args
                    try:
                        self._capture_scene(root, display_attribute=attribute,
                                            saved_display_uuid=display_uuid,
                                            discover_display=discover_display)
                    except CharacterSceneError:
                        if not self.settings.root:
                            raise
                elif self.settings.root:
                    self._restore_saved_roles(references=True)
                if self._scene is None and not self._set_selected_role(connecting=True):
                    return
            self._diagnostics.begin("connect")
            fps = validate_frame_rate(frames_per_second(cmds.currentUnit(query=True, time=True)))
        except CharacterSceneError as error:
            diagnostic = self._scene_diagnostic(error, "INTERNAL_ERROR")
            self._set_connected(False, diagnostic["summary"])
            self._show_error(diagnostic)
            return
        except (RuntimeError, ValueError) as exc:
            code = str(exc) if str(exc) in DIAGNOSTICS else "INVALID_FRAME_RATE" \
                if "frame rate" in str(exc) or "time unit" in str(exc) else "INTERNAL_ERROR"
            diagnostic = make_diagnostic(code, str(exc), details=str(exc))
            self._set_connected(False, diagnostic["summary"])
            self._show_error(diagnostic)
            return
        self._start_connection(fps)

    def _start_connection(self, fps, automatic_restart=None, maya_subject_id=None):
        self._connection_stop_diagnostic = None
        self._pending_connect_attempt = self._diagnostics.stamp
        secondary = self._secondary_scene
        if secondary is not None and self.settings.secondary_root:
            try:
                root = secondary.refresh_for_restart().root
                self._check_secondary_root(root)
                if root != self.settings.secondary_root or not self._exact_scene_path(root):
                    raise CharacterSceneError("INVALID_SECONDARY_ROOT")
            except (RuntimeError, ValueError) as error:
                self._clear_secondary(invalid=True)
                self._report_connect_failure(self._scene_diagnostic(error), automatic_restart)
                return
        if self._secondary_invalid:
            self._report_connect_failure(
                make_diagnostic("INVALID_SECONDARY_ROOT", solution=text("secondary_invalid")),
                automatic_restart)
            return
        if secondary is not None and self.settings.workflow != WORKFLOW_ANIMATION:
            diagnostic = make_diagnostic(
                "OBJECT_SET_UNSUPPORTED",
                text("model_single_character"),
                solution=text("model_remove_secondary"))
            self._report_connect_failure(diagnostic, automatic_restart)
            return
        self._shown_warning_signatures = set()
        self._object_set_detail = ""
        self._connection = "connecting"
        self._hello = {}
        self._pending_connect_attempt = self._diagnostics.stamp
        self._status = _ConnectionStatus(text("connecting_peer"))
        self._publish()
        self._reported_errors = set()
        self._runtime_error_origin = None
        holder = {}

        def on_event(event):
            self._on_streaming_session_event(holder.get("session"), event)

        def on_statement(reply):
            return self._on_session_statement(holder, reply)

        try:
            # Unreal's statements reach the panel from the first one on,
            # whatever drives time on the connection.
            linear_unit = cmds.currentUnit(query=True, linear=True)
            session = StreamingSession.start(
                self._scene, fps, on_event, playback_cap=self.settings.playback_cap,
                maya_version=cmds.about(version=True),
                scene_units=(linear_unit, centimeters_per_unit(linear_unit)),
                workflow=self.settings.workflow,
                blendshapes_enabled=self.settings.blendshapes_enabled,
                secondary_scene=secondary, on_statement=on_statement,
                maya_subject_id=maya_subject_id or self._maya_subject_id,
                automatic_restart=automatic_restart)
        except StreamingSessionError as error:
            diagnostic = make_diagnostic(
                error.code if error.code in DIAGNOSTICS else "INTERNAL_ERROR",
                error.message, details=error.details)
            if error.recapture_scene and automatic_restart is None:
                self._clear_scene(keep_capture=True)
            self._report_connect_failure(diagnostic, automatic_restart)
            return
        except (RuntimeError, ValueError) as error:
            self._report_connect_failure(make_diagnostic(
                "INTERNAL_ERROR", details=str(error)), automatic_restart)
            return
        holder["session"] = session
        self._session = session
        self._publish()

    def _report_connect_failure(self, diagnostic, automatic_restart):
        if automatic_restart is not None:
            diagnostic = automatic_restart[0].stop(diagnostic)
            self._clear_restart()
            self._connection_stop_diagnostic = diagnostic
        self._diagnostics.record(diagnostic, "connect", "failure", self._pending_connect_attempt)
        self._connection = "interrupted"
        self._set_connected(False, diagnostic["summary"])
        if automatic_restart is None and self.settings.show_popups:
            self._notify_diagnostic(diagnostic)

    def _clear_restart(self):
        self._restart = None
        self._restart_released = None
        self._restart_prepared = None
        self._restart_recovery_failure = None

    def _on_streaming_session_event(self, session, event):
        if session is None or self._session is not session:
            return
        if self.closed:
            self._session = None
            return
        if event.kind == "restart":
            self._schedule_restart(session)
            return
        if event.kind == "time_control":
            # A lease was taken or released, or Unreal confirmed a cache clear.
            self._publish()
            return
        if event.kind == "pose_rejected":
            self._show_runtime_error(event.diagnostic, session, "preview", self._diagnostics.stamp)
            return
        if event.kind == "ready":
            self._clear_restart()
            # Cached Playback keeps the single-character contract; a two-object
            # set continues streaming realtime poses while following a sequence.
            if self.settings.workflow == WORKFLOW_ANIMATION and not self._session_has_secondary():
                try:
                    cached_playback = CachedPlayback(
                        self._scene, session, on_change=self._on_cached_playback_view,
                        retention=self._cached_retention, on_poll=self._poll_switch)
                except CachedPlaybackError as error:
                    diagnostic = make_diagnostic(
                        error.code if error.code in DIAGNOSTICS else "INTERNAL_ERROR",
                        error.message, details=error.details)
                    self._diagnostics.record(diagnostic, "connect", "failure", self._pending_connect_attempt)
                    self._connection = "interrupted"
                    self._set_connected(False, diagnostic["summary"])
                    if not event.automatic and self.settings.show_popups:
                        self._notify_diagnostic(diagnostic)
                    session.stop()
                    return
                self._cached_retention = None
                self._cached_playback = cached_playback
                self._on_cached_playback_view(cached_playback.view)
            warning = event.warning or {}
            self._last_warning = warning
            self._difference = None
            self._hello = dict(getattr(session, "hello_reply", None) or {})
            self._connection = "connected"
            if self._supports_sequence():
                # The animator may have edited the scene since the panel was opened.
                self._refresh_camera_import()
            self._set_connected(True, text("connected_realtime"))
            if warning.get("has_warning"):
                diagnostic = self._warning_diagnostic(warning)
                self._difference = diagnostic
                self._diagnostics.record(diagnostic, "connect", "warning", self._pending_connect_attempt)
                signature = self._warning_signature(warning)
                if signature not in self._shown_warning_signatures:
                    self._shown_warning_signatures.add(signature)
                    if not event.automatic and self.settings.show_popups:
                        self._show_warning(warning)
            else:
                self._operation_succeeded("connect", stamp=self._pending_connect_attempt)
            self._publish()
            return
        cached_playback = self._cached_playback
        mode = self._mode
        automatic = event.automatic or self._restart is not None
        if automatic:
            recovery = self._restart_recovery_failure or self._release_restart_resources(session)
        elif cached_playback is not None:
            self._cached_retention = cached_playback.detach(event)
            self._cached_view = cached_playback.view
        self._session = None
        if getattr(session, "removal_pending", False) and self._secondary_scene is not None:
            # The connection ended before its acknowledgement. Keep the user's
            # primary-only choice for the next negotiation.
            self._maya_subject_id = uuid4().hex
            self._clear_secondary()
        origin, self._runtime_error_origin = self._runtime_error_origin, None
        self._sequence = SequenceFollow()
        self._clear_restart()
        self._publish()
        if event.kind == "failed":
            diagnostic = event.diagnostic or make_diagnostic("INTERNAL_ERROR")
            if automatic and recovery is not None and diagnostic != recovery:
                previous = diagnostic.get("details") or diagnostic["summary"]
                diagnostic = make_diagnostic("INTERNAL_ERROR", details="{0}\n{1}".format(
                    recovery["details"], previous))
            signature = _error_signature(diagnostic)
            shown = signature in self._reported_errors
            runtime_mode = diagnostic.get("runtime_mode")
            # EOF can arrive before the panel update that accompanied the
            # error. Use that reply's operation stamp for either delivery.
            stamp = self._pending_connect_attempt if self._connection == "connecting" else None
            stale = False
            if (runtime_mode and origin is not None
                    and origin[0].get("session") is session and origin[1] == signature):
                stamp = origin[2]
                stale = stamp != self._diagnostics.stamp
            if not stale and signature != _error_signature(self._last_diagnostic):
                failed_mode = runtime_mode or mode
                operation = {CACHED_MODE: "cache", SEQUENCE_MODE: "sequence"}.get(
                    failed_mode, "preview" if runtime_mode == REALTIME_MODE else "connect")
                self._diagnostics.record(diagnostic, operation, "failure", stamp)
            self._connection = "interrupted"
            if automatic:
                self._connection_stop_diagnostic = diagnostic
            if event.recapture_scene:
                self._clear_scene(keep_capture=True)
            self._set_connected(False, diagnostic["summary"])
            if not automatic and not stale and not shown and self.settings.show_popups:
                # Unreal closing after an error it reported shows that one dialog.
                self._notify_diagnostic(diagnostic)
            return
        if event.kind == "stopped":
            status = self._pending_stop_status or text("disconnected_status")
            self._pending_stop_status = None
            self._connection = "idle"
            self._set_connected(False, status)


    def _expression_feedback(self, members):
        model = self.settings.workflow == WORKFLOW_MODEL
        if model and not self.settings.blendshapes_enabled:
            return text("bs_disabled")
        if self._connection == "connected" and self._restart is None:
            warning = self._last_warning
            if model and warning.get("no_curves"):
                return text("bs_no_curves")
            # The connection report stays historical. Only a confirmed removal
            # changes which negotiated objects contribute to the live hint.
            by_object = warning.get("by_object")
            if by_object:
                affected = []
                for object_id in members:
                    item = by_object[object_id]
                    if item["missing_in_unreal"] or item["missing_in_maya"]:
                        affected.append(text("secondary" if object_id == SECONDARY_OBJECT_ID else "bs_primary"))
                if affected:
                    return text("bs_affected").format("、".join(affected), text("bs_partial"))
            elif warning.get("missing_in_unreal") or warning.get("missing_in_maya"):
                return text("bs_partial")
        return text("bs_explanation" if model else "bs_always")

    def _warning_diagnostic(self, warning):
        has_blendshape_warning = bool(
            warning["missing_in_unreal"] or warning["missing_in_maya"])
        diagnostic = make_diagnostic(
            "BLENDSHAPE_MISMATCH" if has_blendshape_warning else "BONE_NAME_REMAP")
        only_maya = warning["missing_in_unreal"]
        only_unreal = warning["missing_in_maya"]
        remaps = warning["bone_name_remaps"]
        diagnostic["details"] = text("connection_difference_details").format(
            "、".join(only_maya) or text("none"),
            "、".join(only_unreal) or text("none"), "、".join(remaps) or text("none"))
        summary = []
        if has_blendshape_warning:
            summary.append(text("blendshape_difference_count").format(len(only_maya), len(only_unreal)))
        if remaps:
            summary.append(text("bone_remap_count").format(len(remaps)))
        diagnostic["difference_summary"] = " · ".join(summary)
        if warning["bone_name_remaps"]:
            diagnostic["duplicate_paths"] = list(self._duplicate_paths())
        return diagnostic

    def disconnect(self, keep_error=False, status=text("disconnected_status"), code=None):
        del keep_error
        if code is None and self._session is not None:
            self._operation_succeeded("disconnect")
        session = self._session
        if session is None:
            self._connection = "idle"
            self._discard_cached_playback()
            self._sequence = SequenceFollow()
            self._set_connected(False, status)
            return
        operation, unused_phase, unused_token = session.restart_status()
        diagnostic = make_diagnostic(code or "RESTART_CANCELLED", details=status)
        if operation is not None:
            diagnostic = operation.stop(diagnostic)
        if operation is not None or code is not None:
            session.fence_for_disconnect(diagnostic)
            recovery = self._restart_recovery_failure or self._release_restart_resources(session)
        else:
            session.fence_for_disconnect(diagnostic)
            self._discard_cached_playback()
            self._sequence = SequenceFollow()
            recovery = None
        self._clear_restart()
        if recovery:
            self._last_diagnostic = recovery
            self._connection_stop_diagnostic = recovery
            status = recovery["summary"]
        elif code or operation is not None:
            self._last_diagnostic = diagnostic
            self._connection_stop_diagnostic = diagnostic
            status = diagnostic["summary"]
        self._pending_stop_status = status
        session.stop()

    def _discard_cached_playback(self, verify_restoration=False):
        cached_playback, self._cached_playback = self._cached_playback, None
        retention, self._cached_retention = self._cached_retention, None
        if retention is not None:
            retention._discard()
        recovery = None
        if cached_playback is not None:
            recovery = (cached_playback.discard(verify_restoration=True) if verify_restoration
                        else cached_playback.discard())
        self._cached_view = None
        self._cache_status = ""
        return recovery

    def _clear_scene(self, keep_pending=False, keep_capture=False):
        self._discard_cached_playback()
        scene, self._scene = self._scene, None
        if scene is not None:
            scene.close()
        if not keep_pending:
            self._pending_root = None
        if not keep_capture:
            self._capture_args = None

    def _clear_role(self, replacement=None):
        replaced = replacement is not None and self._session is not None
        self.disconnect(status=replacement if replaced else text("no_character"),
                        code="SUBJECT_CHANGED" if replaced else None)
        self._maya_subject_id = uuid4().hex
        self._clear_scene()
        self._publish()
        return replaced

    def start_sequence(self):
        if self.actions()["start_sequence"][0]:
            if self._cached_owns_session():
                self._begin_switch()
            else:
                self._request_sequence(True)

    def stop_sequence(self):
        if self._sequence.switch is not None:
            self._cancel_switch(text("switch_cancelled"))
        elif self.actions()["stop_sequence"][0]:
            self._request_sequence(False)

    def _cancel_switch(self, message, code=""):
        seq = self._sequence
        switch, seq.switch = seq.switch, None
        seq.switch_accepted = False
        seq.code = code
        seq.message = text("switch_cancel_pending") if seq.clearing_switch else message
        if switch and self._session_ready():
            try:
                self._session.submit_sequence(cache_follow_notice("cancel", **switch))
            except StreamingSessionError:
                pass  # Optional notification. The local request is already retired.
        self._publish()

    def _poll_switch(self):
        seq = self._sequence
        if seq.switch and seq.switch is not seq.clearing_switch and time.monotonic() >= seq.switch_deadline:
            self._cancel_switch(text("switch_timeout"), "SEQUENCE_UNAVAILABLE")

    def _switch_context(self):
        session = self._session
        seq = self._sequence
        if (not self._session_ready() or self._restart or not self._cached_playback
                or not seq.scene["sequence_path"] or self._session_has_secondary()
                or seq.scene["selection_revision"] < session.latest_selection_revision
                or session.revision != self._scene.snapshot().revision):
            return None
        session_id, set_revision, unused = session.pose_identity
        fps = validate_frame_rate(frames_per_second(cmds.currentUnit(query=True, time=True)))
        return dict(session_id=session_id, set_revision=set_revision, selection_revision=seq.scene["selection_revision"],
                    mode_revision=seq.revision, scene_fps=fps)

    def _begin_switch(self, intent=None):
        seq = self._sequence
        try:
            context = self._switch_context()
            cache = self._cached_playback.switch_identity() if context else None
            if not cache:
                self._cancel_switch(text("switch_changed"), "SEQUENCE_UNAVAILABLE")
                return
            upload, play, cache_fps = cache
            context.update(upload_id=upload, play_id=play)
            if intent and any(intent[key] != value for key, value in dict(context, scene_fps=cache_fps).items()):
                self._cancel_switch(text("switch_changed"), "SEQUENCE_UNAVAILABLE")
                return
            context.update(intent_id=intent["intent_id"] if intent else 0, request_id=seq.next_check)
            seq.next_check += 1
            self._session.submit_sequence(cache_follow_notice("check", **context))
            seq.switch = context
            seq.switch_deadline = time.monotonic() + 5.0
            seq.message, seq.code = text("switch_checking"), ""
        except (RuntimeError, ValueError) as error:
            self._cancel_switch(str(error), "SEQUENCE_UNAVAILABLE")
        self._publish()

    def _switch_matches(self, released=None):
        seq = self._sequence
        try:
            current = self._switch_context()
            ids = released if released is not None else self._cached_playback.switch_identity()
            return (current and ids and ids[:2] == (seq.switch["upload_id"], seq.switch["play_id"])
                    and all(seq.switch[key] == value for key, value in current.items()))
        except (RuntimeError, ValueError):
            return False

    def _finish_switch(self, request, released):
        seq = self._sequence
        if seq.clearing_switch is not request:
            return
        seq.clearing_switch = None
        # A realtime observer may already have cancelled, restarted or disconnected.
        if seq.switch is not request:
            if not (seq.switch or seq.pending or seq.enabled or self._cached_owns_session()):
                seq.message = text("switch_realtime")
                self._publish()
            return
        if not self._switch_matches(released):
            self._cancel_switch(text("switch_realtime"), "SEQUENCE_UNAVAILABLE")
            return
        seq.switch = None
        self._request_sequence(True)

    def _switch_notice(self, body):
        seq = self._sequence
        event = body["event"]
        if event == "support":
            if (not seq.cache_follow_supported
                    and self._session.hello_reply.get("capabilities", {}).get("cache")):
                try:
                    self._session.submit_sequence(cache_follow_notice("support", body["session_id"]))
                    seq.cache_follow_supported = True
                except StreamingSessionError:
                    return
        elif not seq.cache_follow_supported:
            return
        elif event == "intent":
            if body["intent_id"] <= seq.last_intent:
                return
            seq.last_intent = body["intent_id"]
            if self._cached_owns_session() and self.actions()["start_sequence"][0]:
                self._begin_switch(body)
        elif event == "cancel":
            seq.last_intent = max(seq.last_intent, body["intent_id"])
            if seq.switch and seq.switch["intent_id"] == body["intent_id"]:
                # Before receiving the check UE only knows the original intent
                # and captured rate. Later cancellations echo the exact check.
                if body["request_id"]:
                    matches = all(body[key] == value for key, value in seq.switch.items())
                else:
                    matches = all(body[key] == value for key, value in seq.switch.items()
                                  if key not in ("scene_fps", "request_id"))
                if matches:
                    self._cancel_switch(text("switch_cancelled"))
        elif (event == ("confirmed" if seq.switch_accepted else "result")
              and seq.switch and seq.switch is not seq.clearing_switch
              and all(body[key] == value for key, value in seq.switch.items())):
            # Timeout observers can immediately retry or replace the connection.
            request = seq.switch
            self._poll_switch()
            if self._sequence is not seq or seq.switch is not request:
                return
            if body["code"]:
                self._cancel_switch(body["message"], body["code"])
            elif not self._switch_matches():
                self._cancel_switch(text("switch_changed"), "SEQUENCE_UNAVAILABLE")
            elif event == "result":
                # A successful check can already be queued ahead of UE's cancel.
                # Only a second, still-live decision can authorize leaving.
                try:
                    self._session.submit_sequence(cache_follow_notice("accept", **request))
                except StreamingSessionError as error:
                    self._cancel_switch(str(error), "SEQUENCE_UNAVAILABLE")
                    return
                seq.switch_accepted = True
                seq.message = text("switch_accepted")
            else:
                seq.switch_accepted = False
                seq.clearing_switch = request
                seq.message = text("switch_clearing")
                self._cached_playback.leave(on_cleared=lambda released: self._finish_switch(request, released))

    def _request_sequence(self, enabled, prompt=None):
        try:
            fps = validate_frame_rate(frames_per_second(cmds.currentUnit(query=True, time=True)))
            self._sequence.request(self._session, enabled, fps, prompt)
        except (TimeControlRefused, StreamingSessionError) as error:
            self._show_error(make_diagnostic(error.code, error.message, details=error.details),
                             session=True, operation="sequence")
        except (RuntimeError, ValueError) as error:
            self._show_error(make_diagnostic("INVALID_FRAME_RATE", details=str(error)),
                             session=True, operation="sequence")
        self._publish()

    def _receive_sequence(self, session, reply):
        kind = reply["type"]
        body = cache_follow_payload(reply) if kind == "extension" else reply
        if (not body or session is None or session is not self._session or not self._session_ready()
                or body["session_id"] != self._session_id_of(session)
                or not self._supports_sequence()):
            return
        if kind == "extension":
            self._switch_notice(body)
        elif kind == "sequence_scene":
            self._sequence.describe(reply)
            switch = self._sequence.switch
            if switch and switch["selection_revision"] != self._sequence.scene["selection_revision"]:
                self._cancel_switch(text("switch_changed"), "SEQUENCE_UNAVAILABLE")
            request = self._sequence.camera_request
            if request and (self._sequence.scene["selection_revision"] != request.selection_revision
                            or self._sequence.scene["sequence_path"] != request.sequence_path):
                self._invalidate_camera_request()
        elif kind == "sequence_prompt":
            self._request_sequence(True, reply)
            return
        elif kind == "camera_package":
            self._receive_camera(session, reply)
        elif self._sequence.confirm(session, reply):
            if self._sequence.switch:
                self._cancel_switch(text("switch_changed"), "SEQUENCE_UNAVAILABLE")
            if reply["code"]:
                diagnostic = error_reply_diagnostic(reply)
                self._diagnostics.record(diagnostic, "sequence")
                self._sequence.message = diagnostic["summary"]
            else:
                self._operation_succeeded("sequence")
            if not self._cached_owns_session():
                self._status = _ConnectionStatus(self._sequence.message)
            elif not reply["code"] and not reply["enabled"]:
                self._sequence.message = text("switch_cancel_pending" if self._sequence.clearing_switch
                                              else "switch_cancelled")
        self._publish()

    def _cached_owns_session(self):
        """True while Cached Playback holds the connection or its clear is unconfirmed."""
        control = self._time_control()
        return bool(control is not None and control.cache_holds_connection())

    def _on_session_statement(self, holder, reply):
        """Resolve the receiving session on Maya's thread, even during start()."""
        kind = reply.get("type")
        if kind in SEQUENCE_REPLIES or kind == "extension":
            self._defer_ui(lambda: self._receive_sequence(holder.get("session"), reply))
        elif kind == "object_removed":
            self._defer_ui(lambda: self._finish_object_removal(reply, holder.get("session")))
        elif kind == "error":
            return self._report_runtime_error(reply, holder)
        return None

    def _report_runtime_error(self, reply, holder=None):
        """Report an error unless Maya has already retired its connection."""
        holder = holder if holder is not None else {"session": self._session}
        received_session = holder.get("session")
        if (self.closed or _stopped_by_maya(received_session) or
                (received_session is not None and received_session is not self._session)):
            return False
        diagnostic = error_reply_diagnostic(reply)
        stamp = self._diagnostics.stamp
        self._runtime_error_origin = (holder, _error_signature(diagnostic), stamp)
        operation = "sequence" if self._mode == SEQUENCE_MODE else "preview"
        self._defer_ui(lambda: self._show_runtime_error(
            diagnostic, holder.get("session"), operation, stamp))
        return True

    def _show_runtime_error(self, diagnostic, session, operation, stamp):
        if (self.closed or session is None or self._session is not session
                or _stopped_by_maya(session) or getattr(session, "restarting", False)
                or stamp != self._diagnostics.stamp):
            return
        self._diagnostics.record(diagnostic, operation, "failure", stamp)
        self._publish()
        signature = _error_signature(diagnostic)
        if (self.settings.show_popups and stamp == self._diagnostics.stamp
                and signature not in self._reported_errors):
            self._reported_errors.add(signature)
            self._notify_diagnostic(diagnostic)

    def _defer_ui(self, action):
        """Run one panel update on Maya's main thread."""
        if self.closed:
            return False

        def on_main_thread():
            if not self.closed and threading.current_thread() is threading.main_thread():
                action()

        if cmds is None:
            on_main_thread()
            return threading.current_thread() is threading.main_thread()
        try:
            mayaapi.run_deferred(on_main_thread, cmds.evalDeferred)
        except (AttributeError, RuntimeError, TypeError) as error:
            if not self.closed:
                _logger.warning("Maya could not queue a panel update: %s", error)
            return False
        return True

    def _session_id_of(self, session):
        """Unreal's session id for this connection, from the hello reply."""
        if session is None:
            return None
        reply = getattr(session, "hello_reply", None)
        if callable(reply):
            try:
                reply = reply()
            except (AttributeError, RuntimeError, TypeError):
                reply = None
        if not isinstance(reply, dict):
            return None
        return exact_int(reply.get("session_id"))

    # ------------------------------------------------------------ object set
    def _session_has_secondary(self):
        """True while the connection's negotiated set holds the second object."""
        return bool(getattr(self._session, "secondary_scene", None))

    def _primary_root(self):
        snapshot = getattr(self._scene, "snapshot", None)
        if callable(snapshot):
            try:
                return snapshot().root
            except CharacterSceneError:
                return None
        return self._pending_root

    def set_secondary_object(self):
        """Validate a new preset before releasing any working connection."""
        require_maya()
        self._diagnostics.begin("secondary")
        try:
            root, display = selected_secondary_root()
            self._check_secondary_root(root)
            generation = self._scene_generation
            scene = self._capture_secondary(root, display)
            if self.closed or generation != self._scene_generation:
                scene.close()
                return
        except InteractionCancelled:
            return
        except (RuntimeError, ValueError) as error:
            self._show_error(self._scene_diagnostic(error))
            return
        snapshot = scene.snapshot()
        if self._session is not None:
            self.disconnect(status="Maya secondary object was replaced", code="SUBJECT_CHANGED")
        self._clear_secondary()
        self._save_settings(operation="secondary", secondary_root=snapshot.root,
                            secondary_display=(scene._display_path or "") if display else "",
                            secondary_display_attribute=(scene._display_attribute or "") if display else "")
        if self.settings.workflow == WORKFLOW_ANIMATION:
            self._stage_secondary(scene)
        else:
            scene.close()
            self._set_connected(False, text("objects_model_limit"))

    def _check_secondary_root(self, root):
        primary = self._primary_root() or self.settings.root
        if primary and roots_overlap(primary, root):
            raise CharacterSceneError("SECONDARY_ROOT_OVERLAP")

    def _stage_secondary(self, scene):
        self._maya_subject_id = uuid4().hex
        self._secondary_scene = scene
        self._secondary_invalid = False
        self._set_connected(False, text("secondary_captured").format(len(scene.snapshot().bones)))

    def join_secondary_object(self):
        if not self.object_actions()["join"][0]:
            return
        self._diagnostics.begin("secondary")
        settings = self.settings
        try:
            self._check_secondary_root(settings.secondary_root)
            if not self._exact_scene_path(settings.secondary_root):
                raise CharacterSceneError("INVALID_SECONDARY_ROOT")
            scene = self._capture_secondary(
                settings.secondary_root, settings.secondary_display or None,
                settings.secondary_display_attribute or None, restoring=True)
        except (RuntimeError, ValueError) as error:
            self._show_error(self._scene_diagnostic(error))
            return
        reconnect = self._session is not None
        if reconnect:
            self.disconnect()
        self._stage_secondary(scene)
        if reconnect:
            self.connect()

    def clear_secondary_object(self):
        if self.object_actions()["clear"][0]:
            self._save_settings(operation="secondary_remove", secondary_root="",
                                secondary_display="", secondary_display_attribute="")
            self._object_set_detail = ""
            self._publish()

    def _capture_secondary(self, root, display=None, display_attribute=None,
                           restoring=False, discover_display=True):
        try:
            return CharacterScene.capture(
                root, display=display, display_attribute=display_attribute,
                on_event=self._scene_event_sink(self._on_secondary_scene_event),
                display_optional=True, discover_display=discover_display)
        except CharacterSceneError as error:
            if (error.code == "AMBIGUOUS_DISPLAY_ATTRIBUTE" and display is not None
                    and not restoring):
                attribute = self._choose_enum(
                    error.context.get("attribute_candidates", ()))
                return self._capture_secondary(root, display, attribute)
            raise

    def remove_secondary_object(self):
        """Remove the second object after Unreal confirms the new object set."""
        if not self.object_actions()["remove"][0]:
            return
        session = self._session
        if not self._session_has_secondary():
            self._maya_subject_id = uuid4().hex
            self._clear_secondary()
            self._set_connected(self._session_ready(), text("secondary_removed"))
            return
        try:
            self._diagnostics.begin("secondary_remove")
            self._pending_secondary_removal = self._diagnostics.stamp
            session.request_secondary_removal(
                self._session_id_of(session), "removed in the Maya connection page")
        except StreamingSessionError as error:
            self._show_error(make_diagnostic(
                error.code if error.code in DIAGNOSTICS else "INTERNAL_ERROR",
                error.message, details=error.details))
            return
        self._set_connected(True, text("secondary_removal_pending"))

    def _finish_object_removal(self, reply, session):
        if (self.closed or session is None or session is not self._session
                or getattr(session, "restarting", False)
                or reply["session_id"] != self._session_id_of(session)):
            return
        try:
            removed = session.adopt_removal(reply)
        except StreamingSessionError as error:
            self._show_error(make_diagnostic(
                error.code if error.code in DIAGNOSTICS else "INTERNAL_ERROR",
                error.message, details=error.details))
            return
        if removed is not None and removed is self._secondary_scene:
            self._maya_subject_id = uuid4().hex
            self._clear_secondary()

        self._object_set_detail = reply.get("detail") or text("secondary_removed")
        status = text("primary_continues")
        self._operation_succeeded("secondary_remove", stamp=self._pending_secondary_removal)
        if self.settings.workflow == WORKFLOW_ANIMATION and self._cached_playback is None:
            try:
                cached_playback = CachedPlayback(
                    self._scene, session, on_change=self._on_cached_playback_view,
                    retention=self._cached_retention, on_poll=self._poll_switch)
            except CachedPlaybackError:
                cached_playback = None
            if cached_playback is not None:
                self._cached_retention = None
                self._cached_playback = cached_playback
                self._on_cached_playback_view(cached_playback.view)
        self._set_connected(self._session_ready(), status)
        self._publish()

    def _clear_secondary(self, invalid=False):
        self._secondary_invalid = invalid
        scene, self._secondary_scene = self._secondary_scene, None
        if scene is not None:
            scene.close()
        self._publish()

    def _on_secondary_scene_event(self, event):
        """The second object changed: the negotiated set no longer describes it."""
        if event.kind == "character_invalidated":
            was_connected = self._session_has_secondary()
            error = event.error
            self._secondary_scene = None
            self._secondary_invalid = True
            if was_connected:
                self._on_character_invalidated(error)
            self._publish()
        else:
            self._on_scene_refresh(event, primary=False)

    def objects_state(self):
        """The current object set and its negotiation state."""
        session = self._session
        scene = self._secondary_scene
        requested = scene is not None or self._secondary_invalid
        negotiated = self._session_has_secondary()
        state = {"primary": self._primary_root(), "secondary": self.settings.secondary_root or None,
                 "requested": requested, "participating": negotiated and self._session_ready(),
                 "secondary_detail": text("secondary_unset_detail"), "state": text("primary_only"),
                 "state_tooltip": "", "set_revision": getattr(session, "set_revision", None),
                 "members": tuple(getattr(session, "set_objects", None) or ()),
                 "has_secondary": bool(self.settings.secondary_root or scene),
                 "last_removal": self._object_set_detail}
        if scene is not None:
            try:
                snapshot = scene.snapshot()
                state["secondary"] = snapshot.root
                outfit = snapshot.outfit or text("no_display_source")
                state["secondary_detail"] = text("secondary_details_count").format(
                    len(snapshot.bones), len(snapshot.curve_names), outfit)
            except CharacterSceneError as error:
                state["secondary_detail"] = text("secondary_details").format(error.message)
        if self._restart is not None:
            state["state"] = text("reconnecting_peer")
        elif getattr(session, "removal_pending", False):
            state["state"] = text("secondary_removal_pending")
        elif negotiated and self._session_ready():
            state["state"] = text("objects_connected")
            state["state_tooltip"] = text("objects_remove_keep_primary")
        elif negotiated:
            state["state"] = text("objects_connecting")
        elif self._secondary_invalid:
            state["state"] = text("secondary_invalid")
        elif state["secondary"] and self.settings.workflow != WORKFLOW_ANIMATION:
            state["state"] = text("objects_model_limit")
        elif state["secondary"] and self._mode == CACHED_MODE:
            state["state"] = text("secondary_cached")
        elif scene is not None:
            state["state"] = text("secondary_pending_connect")
        elif state["secondary"]:
            state["state"] = text("secondary_inactive")
        return state

    def object_actions(self):
        """The saved preset, intended set and negotiated set can differ."""
        session = self._session
        busy = bool(self._restart or getattr(session, "removal_pending", False)
                    or (session is not None and not self._session_ready())
                    or self._sequence.pending)
        requested = self._secondary_scene is not None or self._secondary_invalid
        configured = bool(self.settings.secondary_root)
        can_join = (configured and not self._secondary_scene and not busy
                    and self.settings.workflow == WORKFLOW_ANIMATION
                    and self._mode == REALTIME_MODE)
        return {
            "set": (not busy and self._mode == REALTIME_MODE, text("secondary_wait")),
            "remove": (requested and not busy, text("secondary_wait")),
            "join": (can_join, text("secondary_join_help")),
            "clear": (configured and not requested and not busy, text("secondary_wait")),
        }


def selected_secondary_root():
    """Return ``(root, display)`` for the second object from Maya's selection.

    One deformation root joint, optionally with its Display controller when
    the object has several; a prop without one is fine.
    """
    selected = cmds.ls(selection=True, long=True) or []
    joints = [path for path in selected if cmds.nodeType(path) == "joint"]
    others = [path for path in selected if path not in joints]
    if len(joints) != 1 or len(others) > 1:
        raise CharacterSceneError("INVALID_SECONDARY_ROOT")
    display = long_transform(others[0]) if others else None
    return joints[0], display


def roots_overlap(first, second):
    """True when one DAG root is the other or lies below it."""
    first = str(first or "")
    second = str(second or "")
    if not first or not second:
        return False
    return (first == second or first.startswith(second + "|")
            or second.startswith(first + "|"))


def _error_signature(diagnostic):
    """What makes two reports of an Unreal error the same one."""
    return (diagnostic.get("code"), diagnostic.get("details"))


def _stopped_by_maya(session):
    """True when Maya itself ended ``session``; doubles without it never are."""
    return getattr(session, "stopped", False) is True
