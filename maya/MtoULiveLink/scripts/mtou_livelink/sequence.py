# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""One connection's Sequence selection, time-control requests and camera reference."""

from dataclasses import dataclass

from .config import SEQUENCE_MODE
from .protocol import (
    make_camera_reference, make_camera_request, make_sequence_control, valid_shots_digest,
)
from .strings import text
from .timecontrol import TimeControlRefused


@dataclass(frozen=True)
class CameraRequest:
    request_id: int
    selection_revision: int
    sequence_path: str
    camera_identity: tuple
    confirmed_digest: str = ""

    def matches(self, reply, identity):
        return (reply["selection_revision"] == self.selection_revision
                and reply["sequence_path"] == self.sequence_path
                and identity == self.camera_identity)


@dataclass(frozen=True)
class CameraPreview:
    package_digest: str
    reply: dict
    source_digest: str
    summary: str


def camera_reference(session_id, camera):
    resolution = camera.get("output_resolution") or {}
    width, height = resolution.get("width"), resolution.get("height")
    path, digest = camera.get("sequence_path"), camera.get("shots_digest")
    if (path and valid_shots_digest(digest) and camera.get("camera_count")
            and all(type(size) is int and 0 < size <= 2147483647 for size in (width, height))):
        return make_camera_reference(session_id, path, width, height, digest)
    return make_camera_reference(session_id)


class SequenceFollow:
    """UE assigns revisions. Maya reserves the lease before requesting a start."""

    def __init__(self):
        self.scene = dict(selection_revision=0, level="", sublevels=(), sequence_name="",
                          sequence_path="", target="", shots_digest="", digest_width=0, digest_height=0)
        self.revision = 0
        self.enabled = False
        self.pending = False
        self.lease = None
        self.message = text("sequence_inactive")
        self.code = ""
        self.reference = None
        self.camera_request = None
        self.camera_preview = None
        self._next_request = 1
        self.cache_follow_supported = False
        self.last_intent = 0
        self.next_check = 1
        self.switch = None
        self.switch_deadline = None
        # A committed exit can outlive the user's intent to start following.
        self.clearing_switch = None
        self.switch_accepted = False

    @property
    def reserved(self):
        return self.lease is not None and self.lease.active

    def snapshot(self):
        digest = self.scene["shots_digest"]
        reference = self.reference or {}
        changed = bool(digest and reference.get("shots_digest")
                       and reference["sequence_path"] == self.scene["sequence_path"]
                       and reference["width"] == self.scene["digest_width"]
                       and reference["height"] == self.scene["digest_height"]
                       and reference["shots_digest"] != digest)
        return dict(self.scene, enabled=self.enabled, pending=self.pending or self.switch is not None,
                    switching=self.switch is not None, cache_follow_supported=self.cache_follow_supported,
                    mode_revision=self.revision, code=self.code, message=self.message,
                    camera_pending=self.camera_request is not None, camera_update_available=changed,
                    camera_preview=self.camera_preview.summary if self.camera_preview else "")

    def describe(self, reply):
        if reply["selection_revision"] < self.scene["selection_revision"]:
            return
        self.scene = {key: reply[key] for key in self.scene}
        self.scene["sublevels"] = tuple(reply["sublevels"])

    def request(self, session, enabled, fps, prompt=None):
        if self.pending or self.enabled == enabled:
            return
        selection = self.scene["selection_revision"]
        if prompt is not None:
            if prompt["mode_revision"] != self.revision:
                return
            if prompt["selection_revision"] != selection:
                # Decline the original request without authorizing a different sequence.
                selection, enabled = prompt["selection_revision"], False
        if enabled:
            try:
                self.lease = session.time_control.acquire(SEQUENCE_MODE, self)
            except TimeControlRefused:
                if prompt is None:
                    raise
                enabled = False
        try:
            session.submit_sequence(make_sequence_control(
                session.hello_reply["session_id"], selection, self.revision, enabled, fps))
        except Exception:
            if enabled:
                self._release()
            raise
        self.pending = True
        self.code = ""
        self.message = text("sequence_starting" if enabled else "sequence_stopping")

    def confirm(self, session, reply):
        revision = reply["mode_revision"]
        if revision <= self.revision:
            return False
        if reply["enabled"] and not self.reserved:
            return False
        self.revision = revision
        self.pending = False
        was_enabled = self.enabled
        self.enabled = reply["enabled"]
        self.code = reply["code"]
        self.message = reply["message"] or text("camera_ue_follows" if self.enabled else "sequence_stopped")
        if not self.enabled:
            self._release()
        if self.enabled or was_enabled:
            session.set_sequence_revision(revision if self.enabled else None)
        return True

    def _release(self):
        if self.lease is not None:
            self.lease.release()
            self.lease = None

    def send_reference(self, session, camera):
        reference = camera_reference(session.hello_reply["session_id"], camera)
        if self.reference != reference:
            session.submit_sequence(reference)
            self.reference = reference

    def request_camera(self, session, identity, *, confirmed_digest=""):
        if self.camera_request is not None:
            return
        request = CameraRequest(self._next_request, self.scene["selection_revision"],
                                self.scene["sequence_path"], identity, confirmed_digest)
        session.submit_sequence(make_camera_request(
            session.hello_reply["session_id"], request.selection_revision,
            request.request_id, request.sequence_path))
        self.camera_request = request
        self._next_request += 1
