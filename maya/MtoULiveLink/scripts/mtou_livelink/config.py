# Copyright (C) 2026 Alexis-Li
# SPDX-License-Identifier: GPL-3.0-only
# Licensed under the GPL with additional terms; see NOTICE.
"""Constants shared by the Maya adapter: versions, wire limits and cache contracts."""

import os

__version__ = "1.0.0"

PROTOCOL_VERSION = 12

POSE_MAGIC = b"M2UP"

WORKFLOW_ANIMATION = "animation"

WORKFLOW_MODEL = "model"

WORKFLOWS = (WORKFLOW_ANIMATION, WORKFLOW_MODEL)

# Frozen per-message framing ceiling enforced by both adapters before any
# JSON parse or allocation; oversized messages close the connection. Pinned by
# limits.max_message_bytes in the conformance corpus (asserted in tests).
MAX_MESSAGE_BYTES = 32 * 1024 * 1024

HOST = "127.0.0.1"

def _port(value, default=54321):
    """The Unreal listener's port; MTOU_LIVELINK_PORT moves it off the default."""
    try:
        port = int(value)
    except (TypeError, ValueError):
        return default
    return port if 1 <= port <= 65535 else default


PORT = _port(os.environ.get("MTOU_LIVELINK_PORT"))

SUBJECT_NAME = "MtoU_Character"

CURVE_VALUE_TOLERANCE = 1.0e-6

BIND_MATRIX_TOLERANCE = 1.0e-5

MIN_FRAME_RATE = 1.0

MAX_FRAME_RATE = 60.0

PLAYBACK_CAP_OPTION_VAR = "MtoULiveLinkPlaybackCap"

DEFAULT_PLAYBACK_CAP = 20

PLAYBACK_CAP_CHOICES = (15, 20, 24, 30, 60)

CACHE_OWNER = "MtoULiveLink"

CACHE_FORMAT_VERSION = 2

CACHE_FILE_PREFIX = "MtoULiveLinkPlayback-"

CACHE_METADATA_SUFFIX = ".metadata.json"

CACHE_FRAMES_SUFFIX = ".frames"

CACHE_PARTIAL_METADATA_SUFFIX = ".partial.json"

CACHE_PARTIAL_FRAMES_SUFFIX = ".partial.frames"

CACHE_CONFIRMATION_BYTES = 1 << 30

CACHE_STALE_SECONDS = 24 * 60 * 60

# Recalibrated with the first real-project capture (320 frames at 30 fps
# exceeding the previous 64 MiB estimate); still a frozen bound, not a
# user tuning knob.
MAX_CACHE_PAYLOAD_BYTES = 1024 * 1024 * 1024

MAX_CACHE_FRAME_COUNT = 20000

UPLOAD_CHUNK_FRAMES = 64

# Watchdog for a wedged-but-open connection during the Ready wait; the upload
# itself has no real-time deadline and is never paced by this value.
UPLOAD_READY_TIMEOUT_SECONDS = 60.0

# Unreal closes the connection right after the error that ends it. A close
# later than this after Maya received that error, or after any other message,
# is not explained by it.
ERROR_CLOSE_WINDOW_SECONDS = 2.0

REALTIME_MODE = "realtime"

CACHED_MODE = "cached"

SEQUENCE_MODE = "sequence"

CONTROL_MAYA = "maya"

CONTROL_UNREAL = "unreal"

ERROR_KIND_FAILURE = "failure"

# Undelivered control messages per direction; overflow is an error instead of
# an unbounded backlog.
MAX_CONTROL_QUEUE = 16

# Stable object identifiers of the object set: the primary character and the
# one independent object beside it. They are not display names, bone short
# names or list positions, so a reordered scene cannot silently re-target the
# wrong object.
CHARACTER_OBJECT_ID = "character"

SECONDARY_OBJECT_ID = "secondary"

# A set holds the primary character and at most one independent object.
MAX_SET_OBJECTS = 2

TIME_UNIT_FPS = {
    "game": 15.0,
    "film": 24.0,
    "pal": 25.0,
    "ntsc": 30.0,
    "show": 48.0,
    "palf": 50.0,
    "ntscf": 60.0,
    "29.97df": 29.97,
}
