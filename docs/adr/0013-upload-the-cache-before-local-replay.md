# Upload caches before identity-scoped local replay

When Maya controlled the pace of replay, a late Maya timer delayed later
submissions and Live Link Latest mode could coalesce frames. Replay could
drop poses or stretch the duration. Cached Playback separates transfer from
playback to avoid both problems.

## Capture and upload

Maya captures an inclusive integer range from its current Playback Range or
the enabled custom start/end fields. At capture start it freezes the range
and scene rate without editing the scene range. Maya uploads the complete
cache without a real-time deadline and waits for Unreal to validate it
atomically. A partial cache is never Ready or replayable.

The Playback Range endpoints use Maya's existing nearest-integer sampling
conversion (half-integer ties round to even). Custom fields already contain
integers. A reversed range fails before sampling. One-frame and negative-start
ranges are valid, subject to the same 20,000-frame and 1 GiB limits. A
one-frame playback may complete with zero measured elapsed time.

## Local playback

Once the cache is Ready, playback waits for an explicit action in the Unreal
MtoU panel, which owns the playback controls. Unreal alone drives Cached
Playback on its monotonic clock at the captured scene rate.

Each **playback segment** is an ordered run of buffered poses with its own
timing baseline. Starting an attempt or seeking opens a segment. Resuming
adjusts the baseline to exclude the pause. Each loop round continues the
same schedule.

Unreal applies at most one source pose per target-world update. Playback
advances only after confirmation of actual display as defined in
[ADR 0016](0016-apply-complete-world-matrix-pose-groups.md). Unreal stops
with `CACHED_PLAYBACK_PERFORMANCE` instead of skipping frames, bursting
overdue frames or stretching a completed review.

- **Pause** holds the current pose, the cache, and the schedule. No pose is
  due while held, so an arbitrarily long pause can never produce
  `CACHED_PLAYBACK_PERFORMANCE`. **Resume** shifts the segment's baseline by
  the paused interval. Playback continues from the held position without
  replaying the pause and preserves the remaining interval of the current slot.
- **Seek** accepts only a Maya source frame sampled in the current cache.
  It displays the frame immediately and pauses, opening a new segment at
  the target. Unreal never clamps an out-of-range request. It returns
  `CACHE_SEEK_INVALID` with the requested frame and sampled range.
- **Loop** wraps from an accepted last frame to the first frame and keeps the
  continuous schedule, so repeated rounds never busy-loop or burst. Turning
  loop off completes the current round.

## Completion and timing

The scope of `cache_complete` records what the attempt actually played.

- `scope: "cache"` requires one unbroken segment that started at the first
  source frame and applied every buffered pose exactly once, in order,
  within the duration bound.
- A seek or a completed loop round rules out whole-cache completion for that
  attempt. The segment completes with `scope: "segment"` and reports its own
  `start_frame`, `end_frame` and `applied_frame_count`.

Paused time is excluded from the measured duration
rather than counted as lateness. Complete upload, bounded resources,
stale-command isolation, and no silent frame dropping during sequential
playback remain required.

Unreal drives time only for Cached Playback. Maya can start Sequence follow
after Unreal confirms the clear. The two operations share an exclusive
time-control lease as described in
[ADR 0014](0014-one-time-authority-and-staged-pose-groups.md).

## Session identities and cache lifetime

The protocol uses Character, `upload_id`, `play_id` and `clear_id` as the
authoritative identities for `init`, uploads, UE play attempts, pause, resume,
seek, loop selection and clear requests. A play attempt can start in two ways.

- Clicking Play starts an attempt with `cache_playing`, which includes the
  loop selection and precedes progress, pause, seek, loop, completion or stop.
- If no attempt is active, a successful seek opens one with a new `play_id`.
  Unreal reports `cache_seeked` directly, without a preceding `cache_playing`,
  and leaves playback paused at the selected frame.

In either case, all later outcomes carry the same `play_id`, including seeks
during the active attempt. Maya ignores older identities.

Each `cache_clear` request carries a positive session-scoped `clear_id`.
Unreal echoes it in `cache_cleared` and rejects reused clear IDs. Maya waits
for that exact acknowledgement even if an earlier play notification has
yet to arrive. Before a new capture, Maya first clears and ends the old UE
cache. Sampling waits for the matching `cache_cleared` acknowledgement.
Maya can cancel while waiting.

A new upload resets only the active play identity. Recapture, clear or
disconnect also discards the attempt's loop selection, positioned pose and
segment state. Within a Streaming session, play IDs keep increasing. Clearing
a cache preserves the session's upload, play and clear ID history so stale
IDs still fail. A newly negotiated session starts its own sequence from 1.
Delayed commands and outcomes from an older session cannot advance the new
one. Git history preserves deterministic and real-host reconnect evidence.

The bounded binary records in
[ADR 0016](0016-apply-complete-world-matrix-pose-groups.md) supply the poses.
Validation and runtime cache errors discard only the affected attempt and
leave the negotiated connection recoverable. Stop retains the last pose and
cache for replay. Clear, an incompatible revision, disconnect or teardown
releases the transient cache. No package or `.uasset` is created. When
Real-time Preview resumes, ordered controls still precede live poses.

The cache messages, identities and limits are part of the
[wire protocol](../../protocol/README.md#cached-playback), whose
[corpus](../../protocol/conformance.json) covers message identities,
application evidence, playback segments and their completion scopes,
pause/seek/loop outcomes, resource accounting, and mode transitions. The source
tree keeps only the current protocol version's contract and corpus. Superseded
contracts are preserved in Git and their historical limits do not govern the
current adapters.
