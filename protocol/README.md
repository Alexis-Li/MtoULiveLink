# MtoU Live Link wire protocol

Protocol version: **12**. This document is the complete wire contract the Maya component and the Unreal plugin implement; neither host reads the other's source, configuration or runtime files. Its executable form is [`conformance.json`](conformance.json), which both hosts' test suites run.

[Version pairing](#version-pairing) · [Binary validation order](#validation-order) · [Message reference](#message-reference) · [Rejection codes](#rejection-codes) · [Shot package file contract](#shot-package-file-contract)

| File | Role |
| --- | --- |
| `README.md` | This contract: transport, identities, messages, workflows, limits and rejection codes |
| `conformance.json` | Language-neutral accepted and rejected cases plus the `limits` block both hosts assert their constants against |
| `generate_unreal_corpus.py` | Validates the corpus and writes the Unreal test-only projection `unreal/MtoULiveLink/Source/MtoULiveLink/Private/Tests/MtoUConformanceCorpus.inl`; `--check` fails when the projection is stale |

None of these files is installed. Earlier protocol versions are kept only in Git history.

## Version pairing

- Both components in MtoU 1.2.0 declare `version: 12`. This contract requires character space, world-matrix poses, the greeting identities and coordinated restart. Optional capabilities can all be absent. A change to a released protocol increments its version.
- The first exchange is JSON `hello` / `hello_ack`. Each receiver checks the protocol version before any other greeting field. A different version is `PROTOCOL_VERSION_MISMATCH` even when other fields are missing or malformed. Unreal refuses before target discovery or scene writes. Maya reports the refusal, ends the connection and sends no init or pose. Other control messages that carry a mismatching `version` use the same code.
- A same-v12 greeting requires `pose_contract: "world_matrix_v1"` in **both** directions. The hello also requires `space_contract: "character_space_v1"` and `maya_subject_id`. The acknowledgement requires the negotiated `space` declaration and `source_instance_id`. Missing or invalid fields are `INVALID_MESSAGE` with a diagnostic to update both components together.
- To display both installed releases upon version refusal, `hello.plugin_version` optionally names the loaded Maya release. An `error` with `PROTOCOL_VERSION_MISMATCH` optionally carries the refuser's `protocol_version` (integer) and `plugin_version` (string). A different-version acknowledgement supplies its `version` and, when present, `ue_plugin_version`. Maya displays its own loaded versions and the peer fields available, showing an absent value as unknown. Version strings and diagnostic text are for display. A wrongly typed known version field is `INVALID_MESSAGE` after the protocol version check.

## Subject identities and greeting barrier

Identities are opaque non-empty strings, generated in memory and never paths, pointers, persistent asset identities or release strings. One connection uses three distinct layers:

| Field | Owner and lifetime |
| --- | --- |
| `hello.maya_subject_id` | Maya scene/character subject, including the complete object set; changes when the scene or any captured subject changes |
| `hello_ack.source_instance_id` | The Unreal listener instance, independent of the editor panel and map; unloading and restarting the service replaces it |
| `ready.target_instance_id` | One actual target object, including its World, Actor, Binding instance, object slot and pairing generation; replacing any of these invalidates the identity, including the otherwise unpaired unique Actor |

Maya sends only `hello` and waits for a valid `hello_ack` before sending the complete ordered init set. Each receiver checks the protocol version before validating the greeting identities. No legacy mode bypasses this barrier.

For peers on v12, a missing, empty or wrongly typed identity causes `INVALID_MESSAGE` with a diagnostic to update both hosts together.

| Message | Required identity | Effect of an invalid identity |
| --- | --- | --- |
| `hello` (ordinary or automatic) | `maya_subject_id` | Unreal closes the connection before negotiation or any Actor or scene change. |
| Same-version `hello_ack` | `source_instance_id` | Maya sends no init. |
| Each `ready` | Known `object_id` and non-empty `target_instance_id` | Sampling and display takeover cannot begin. |

Greeting `targets` lists only explicitly paired objects. Each `ready` must still identify the actual target. Unknown or duplicate object ids and duplicate actual target identities are `INVALID_MESSAGE`. All objects in the negotiated set must be Ready before Unreal applies the selected character space or either host begins sampling or display takeover.

For an automatic hello Maya additionally sends the single-use `restart_token` from the old listener. Unreal validates that token **on the game thread** against the pinned old subject references and pairing generation before admitting init. Maya compares `source_instance_id` with the old listener before sending any init. Unreal checks the pinned actual targets again at each init, the complete Ready commit and display submission, so replacement after hello cannot gain authority.

## Transport and framing

- TCP on `127.0.0.1`, port 54321. Unreal's runtime module owns the listener independently of the editor panel, map and engine Live Link. The test switch `-MtoULiveLinkPort=<n>` moves the Unreal listener and `MTOU_LIVELINK_PORT` moves the Maya client.
- One client at a time. Unreal answers a second connection with `SECOND_CLIENT_REJECTED` and closes it.
- Each packet starts with an eight-byte unsigned big-endian payload length. Check `1 <= length <= 33554432` before reading or allocating the payload. TCP can split or join packets arbitrarily. A complete packet consumes exactly its own payload. An incomplete header or payload at EOF is a structural error.
- A payload whose first four bytes are ASCII `M2UP` is binary. All other payloads must be UTF-8 JSON objects using the existing JSON whitespace rules. A receiver sends only the declared payload to its parser. Binary matrix and curve bytes are never scanned as UTF-8 or JSON.
- A JSON control has a string `type`. Ignore unknown ordinary fields while validating every known field and enum. Invalid UTF-8, malformed JSON and unknown core types are structural errors, including before negotiation. The only optional notification form is `extension`.
- Structural errors close the connection with `INVALID_MESSAGE`. Send the diagnostic where the connection is still writable.

## Capabilities and optional notifications

The core contract includes the greeting, identity and reconnect, Animation realtime, space, the object set and removal, and diagnostic errors. A peer with only that core can connect and stream.

| Optional capability | Messages and entry points |
| --- | --- |
| `cache` | Cached Playback commands and outcomes, including binary kind 2 |
| `model` | Model init and the corresponding Model negotiation result |
| `sequence_follow` | Sequence controls, scene context, camera comparison and update, and the mode revision in a realtime packet |
| `realtime_metrics` | Realtime performance snapshots |

An omitted capability or `false` means unsupported. Capability values are JSON booleans. Hello advertises the local set. The acknowledgement advertises the intersection, and Maya refuses an acknowledgement enabling a known capability it did not offer. Each host uses that same intersection at its feature entry points and on send and receive. An unsupported local request reports the reason without taking time ownership. Unknown capability names do not imply support.

Once the intersection is set, a structurally complete known optional message without its capability is rejected before it changes scene state or time ownership. The receiver replies once with the core diagnostic `{"type":"error","code":"CAPABILITY_NOT_NEGOTIATED","kind":"failure","message":"Capability not negotiated","details":"realtime_metrics"}`. Message and details are diagnostic strings. Details identifies the refused capability. This diagnostic carries no cache or version reply fields. Both hosts consume it before checking optional capabilities or handling ordinary errors, including while Maya waits for init results or Ready. The recipient records it and keeps the connection, current authority and feature state. It sends no reply and does not use it as a disconnect reason. Before the capability intersection exists, errors follow the greeting-phase rules.

An optional notification uses `{"type":"extension","capability":"…","name":"…","payload":{…}}`, with nonempty capability and name strings and an object payload. A sender uses it only after the greeting and with that capability negotiated. After the greeting a receiver skips a structurally valid notification it does not recognize, with no state change or acknowledgement. A known optional notification with an unnegotiated capability follows the diagnostic rule above. A malformed notification or one received during the greeting closes with `INVALID_MESSAGE`. A new operation that must be executed needs a capability of its own.

## Limits

The corpus `limits` block pins the budgets. Each host asserts the constants it uses. Changes require a recorded reason.

| Limit | Value | Enforced where |
| --- | --- | --- |
| `max_message_bytes` | 33,554,432 (32 MiB) | outer header, applies to every JSON and binary payload |
| `max_control_queue` | 16 undelivered control messages per direction | both hosts, refused at overflow |
| `max_set_objects` | 2 (primary character and optional independent object) | negotiation and binary fixed header |
| `max_cache_frame_count` | 20,000 frames | Maya before capture and Unreal at `cache_begin` |
| `max_cache_payload_bytes` | 1,073,741,824 (1 GiB) of complete kind-2 payloads | Maya preflight and Unreal at declaration and receipt; excludes outer TCP lengths |
| `max_cache_intake_frames` | 512 queued frames | Unreal intake, with TCP backpressure |
| `max_cache_intake_bytes` | 67,108,864 (64 MiB) | Unreal intake, with TCP backpressure |
| `max_cache_memory_bytes` | 1,610,612,736 (1,536 MiB) | Unreal preflight and allocation; the total bound below |

Unreal preflights the cache's resident binary records, input queue, current worker packet, index and the maximum additional bytes for the current playback group, previous complete group and display staging using checked arithmetic and actual storage capacity bounds. It moves ownership through the pipeline. The common pose rate is 1–60 fps. Bone and curve counts have no separate numeric quota beyond complete fitting records and the negotiated manifests.

## Roles and authority

- **Maya** owns the character scenes, evaluated samples and realtime frame. That frame also drives the Unreal sequence during Sequence follow.
- **Unreal** owns the targets, evaluated camera, view filter and cache clock. A cache controls playback locally until cleared.
- The whole object set shares one time authority. Cache entry and Sequence follow are mutually exclusive.

## Identity

| Field | Owner | Meaning |
| --- | --- | --- |
| `revision` | Maya | the positive character snapshot revision `init` establishes and `ready` echoes; cache uploads and binary row `snapshot_revision` name it |
| `session_id` | Unreal | positive int32 for one TCP connection, repeated on binary packets, sequence, camera and removal messages |
| `set_revision` | Maya | the object set's revision: 1 for the set a connection negotiates, +1 for every accepted removal |
| `set_objects` | Maya | the ordered object ids of the negotiated set, primary first |
| `object_id` | both | stable object identifier, never a display name, bone short name or list position: `character` for the primary character, `secondary` for the independent object |
| `upload_id`, `play_id`, `clear_id` | Maya (`upload_id`, `clear_id`), Unreal (`play_id`) | positive, increasing per connection; every cache outcome echoes the identity it belongs to, and reused or older identities are refused or ignored. A new connection starts again from 1 |
| `mode_revision` | Unreal | starts at 0, advances with each current Sequence follow decision or local interruption |
| `space_revision` | Unreal | positive int32 from `hello_ack.space`, fixed for the session and echoed by each `init`, `ready` and pose |
| `selection_revision` | Unreal | identifies one world, root sequence instance and replacement selection, starting at 1 |
| `request_id` | Maya | positive int32 identifying an explicit camera request in this session |

## Connection and negotiation

1. Maya sends `hello` with the pose and character space contracts, display units, rate and capabilities. After those checks, Unreal resolves the explicitly paired primary Actor or the unique eligible placed Actor and pins the target on the game thread. An automatic hello uses the target fixed by the permit. A missing or ambiguous primary, or an invalid explicit pairing, fails before `init`. `hello_ack` supplies the `session_id`, capabilities, explicitly paired targets and the primary Actor’s character space. Maya sends one `hello` per connection. If Unreal receives a second valid `hello` before `init`, it replies with `INVALID_MESSAGE` and closes the connection. The optional `ue_host_version` and `ue_plugin_version` describe the running Editor and the loaded plugin for display.
2. Maya validates the greeting and sends one `init` per object in `set_objects` order. Each carries the acknowledged space revision, selected `workflow` (`animation` or `model`), `blendshapes_enabled`, the parent-first bone list with the [bind matrix records](#bind-pose) and the complete ordered `curves` manifest.
3. Unreal validates the acknowledged space revision, the actual targets, the workflow's readiness and the skeleton and Morph pairing. It answers each `init` with `ready` (including the acknowledged space revision, accepted counts, missing names and bone-name remaps) or a connection-closing `error`. A failed object ends the whole set. Maya checks the session and space against `hello_ack`, and the object, set revision, snapshot revision and workflow against the corresponding `init`. Each actual target must be distinct. Sampling starts only after the entire set passes.

In both workflows Maya sends all curve values in every pose, regardless of `blendshapes_enabled`. In Animation, Unreal counts and applies matching curves even with `blendshapes_enabled: false`. Only in Model does that setting force `ready.accepted_morph_count` to zero and prevent Unreal from applying any transferred curves.

With BlendShape transfer enabled in the Model workflow, Unreal matches the Maya manifest against the union of Morph names on the Generated Preview, the Primary Driver and the enabled Additional Parts. The accepted Morph set is the intersection. A name found only on the Driver or on one part still drives that mesh if it appears in the manifest ([ADR 0011](../docs/adr/0011-activate-only-current-outfit-morphs.md)).

- If the current outfit declares no BlendShapes, Unreal accepts an empty Morph set.
- If the manifest is non-empty and no names match, Unreal refuses negotiation with `PREVIEW_MORPH_MISMATCH`.
- Unreal accepts a partial intersection with a warning.

With one object, a single placed Binding Actor needs no pairing; more than one needs an explicit pairing (`MULTIPLE_BINDING_ACTORS`) and none is `NO_BINDING_ACTOR`. Model additionally needs a ready generated preview (`PREVIEW_NOT_READY`).

## Bind pose

Each entry in `init.bones` is `[name, parent_index, bind]`. Entries are parent-first. The root has parent index `-1`. The bind object has exactly one of the two matrix forms below. Each matrix uses the same finite 16-number Maya world layout as a binary pose matrix.

- `{"world":[...]}` holds the authoritative saved bind world matrix selected using the existing dagPose/skinCluster evidence. Maya inverts a `bindPreMatrix` to obtain this saved world matrix. Unreal derives the local bind matrix using the resolved parent's inverse bind world.
- `{"capture_world":[...],"capture_parent_world":[...]}` holds the initial capture's world matrix and its actual parent's world matrix at that instant. A root uses the identity parent. Unreal derives the local bind from this captured pair and combines it with the resolved parent's bind world. A repeat negotiation preserves the captured pair by node and parent identity, so the current animated pose does not replace the fallback bind.

Unreal freezes the negotiated parents, source bind local and component matrices and their needed inverses, target reference matrices, source indices and mesh mappings at Ready. If the Maya bind pose or Unreal target reference pose fails validation, negotiation ends with `BIND_POSE_INVALID`. Examples include a singular bind matrix required for inversion and a zero scale axis in the target reference pose.

## Binary pose packets

Binary pose data travel from Maya to Unreal only after complete Ready and in the applicable mode. Every packet contains the full sample. There is no padding, compression or incremental record. Offsets below refer to the payload following the outer eight-byte length. All payload integers and floats use little-endian byte order. `u8`, `u16` and `u32` are unsigned integers; `f32` and `f64` are IEEE 754.

| Byte offset | Field |
| --- | --- |
| 0–3 | ASCII `M2UP` (`4d 32 55 50`). |
| 4 | `layout:u8`, always 1. |
| 5 | `kind:u8`, 1 realtime or 2 cache frame. |
| 6–7 | `object_count:u16`, either 1 or 2. |
| 8–19 | In order, `session_id:u32`, `set_revision:u32`, `space_revision:u32`, each positive int32. |
| 20–23 | `metadata_bytes:u32`, the size of the metadata slice. |
| 24–39 | In order, `maya_frame:f64` and `scene_fps:f64`. Both finite; rate in [1, 60]. |
| 40 onward | The metadata slice, then exactly `object_count` consecutive object records. |

| Kind | Metadata |
| --- | --- |
| 1 | Empty for ordinary realtime. During Sequence follow, exactly 4 bytes holding the active `mode_revision:u32` (positive int32). |
| 2 | Exactly 8 bytes, `upload_id:u32` then `index:u32`. Upload identity is positive int32. The zero-based index increases by one per cache frame. |

Each object starts with four `u32` values in order, `slot`, `snapshot_revision`, `bone_count`, `curve_count`. It then carries `bone_count × 16` `f64` matrix elements and `curve_count` `f32` weights. The record width is exactly `16 + 128 × bone_count + 4 × curve_count` bytes. The negotiated slots are 0 = `character` and 1 = `secondary`, in that order. Every current set packet has precisely those rows, with the snapshot revisions and counts from their init messages. A cache packet has one row, slot 0. Bone-name mappings, accepted Morphs and disabled BlendShape transfer leave the transmitted counts and ordering unchanged. A zero-curve object carries no weight bytes.

Each matrix is Maya's evaluated world matrix at the sampled time, emitted row 0 through 3, and within each row column 0 through 3. Maya uses row-vector multiplication. The last row starts with the three translations in centimetres. The last column is `(0,0,0,1)`. Maya checks each curve's alias values, finiteness and float representability before conversion to single precision. Double precision preserves small but nonzero axes and positions far from the origin through local conversion.

Maya reads back the actual UI frame once per evaluated sample and derives the scene rate as the number of frames in one second in that UI time unit. All objects share this time. Negative frames, subframes and fractional rates such as 23.976 are valid. The UI length unit, wall clock, send-rate cap and Unreal frame counter have no effect on these fields.

### Validation order

1. Validate the outer length and the packet's own fixed header, metadata shape and row boundaries. Use checked 64-bit arithmetic for row widths and section ends. Read each row header and skip its declared matrix and curve bytes. Require exact exhaustion. A missing byte, bad layout or kind, invalid fixed header or metadata shape, or trailing bytes is `INVALID_MESSAGE` and closes the connection. Read individual fields from bytes without alignment or struct layout assumptions.
2. Check any required capability before dispatching the complete packet. Check the session. For realtime, discard packets whose mode revision differs from the current one, treating an absent revision as ordinary realtime. Discard an older set revision within the same session. Neither discard changes the display or generates a reply. Structural errors in a stale packet still close at step 1.
3. For a structurally complete kind-2 packet, check its `upload_id` before comparing its rows with the active upload. Silently drop packets for an already refused `cache_begin`. For any other non-active ID, reply `CACHE_INVALID_STATE` with the packet's `upload_id` and preserve the active upload. Only a packet matching the active upload proceeds to its row, space, index and content checks.

   Compare the packet's object count, slot order, snapshot revisions, bone counts and curve counts with the negotiated state. Realtime current-set mismatch is `INVALID_MESSAGE` and closes. For a matching cache upload it is `CACHE_FRAME_CONTENTS_INVALID` and discards that upload. Check the space revision and applicable cache index before allocating or decoding matrices and curves.
4. Validate decoded values before applying any object. Realtime nonfinite, nonaffine or out-of-output-range values drop the whole sample with an `INVALID_MESSAGE` diagnostic identifying the object and index, keeping the connection. Check each required result in its output type. World matrix elements themselves use the double-precision input range. During source or target pose evaluation, a singular parent required for inversion or a zero local scale axis ends realtime with `BIND_POSE_INVALID`. The source check includes leaf bones. A representable nonzero scale such as `1e-12` is accepted even on a tiny axis. Cache content, order and capacity failures discard the upload and cannot produce `cache_ready`.

## Realtime preview

Maya samples every object once during one main-thread evaluation and sends binary kind 1. It sends the first pose, any changed pose and explicit forced refreshes. Normal realtime suppresses a duplicate based on the complete pose content and snapshot identities. With Sequence follow enabled, a change of the frame or scene rate also sends a pose even with unchanged content. An edit at the same time sends a new packet in either case. A sample whose object invalidates during capture is discarded as a whole.

Unreal may replace an older pending sample with the newest complete valid one. If a component is temporarily unable to display a sample, Unreal keeps the last complete display and retries on later ticks without waiting for Maya. A newer valid sample supersedes it. Each successful display counts once. Mode changes, disconnection or invalidation of the session, set, space, snapshot or target clear affected work in both transport and session.

### Realtime metrics

The optional `realtime_metrics` capability must be negotiated. Unreal starts sending these snapshots after Ready for every object in the set.

While Maya controls time in realtime, Unreal sends the latest snapshot about once a second. The optional snapshot uses one replaceable outgoing slot and yields to control replies. `session_id` and `set_revision` are positive 32-bit JSON integers. `editor_fps` is a nonnegative 32-bit JSON integer counting editor ticks in the last second. `apply_ms` is the latest finite, nonnegative duration in milliseconds for the whole participating set to finish applying a realtime pose. Unreal omits it until such an application completes. An explicit zero is a measurement.

Switching time authority, changing the set, disconnecting or restarting clears the old snapshot and any pending send. Maya ignores a negotiated snapshot with an old session or set revision, or received while another mode owns time or its return to realtime is unconfirmed. A malformed snapshot with the wrong field type or range is `INVALID_MESSAGE`.

## Object set

- A connection negotiates its whole set at the start. Every `init` repeats the same `set_objects`, `set_revision: 1` and `space_revision`. The first object is always `character`; a second one is always `secondary`.
- Each object is paired with its own placed Binding Actor, negotiates its own skeleton and Morph set and drives only its own display components. Same-name bones and Morph Targets of two objects never route to each other; Additional Parts belong to the character composition of their own Binding.
- A target serves one object (`TARGET_ALREADY_PAIRED`), and the second object always needs an explicit pairing (`PAIRING_REQUIRED`).
- Both objects use the primary Actor’s character space. In `level_world`, each object uses its own Maya world root and the Actors may be placed independently. In `binding_origin`, the targets must share one placement at negotiation or Unreal refuses the second object with `ANCHOR_MISMATCH` (see [Space](#space)).
- A two-object set is an Animation workflow set. The Model workflow and Cached Playback keep the single-character contract and refuse a two-object set with `OBJECT_SET_UNSUPPORTED` (Model at negotiation, Cached Playback at `cache_enter`, which does not close the connection).
- Adding an object, removing the primary, a destroyed target, a changed skeleton, Binding or composition, or a replaced object (for example full-body for arms) ends the whole connection; the user connects again with the new set. Only the explicit removal of the second object rebuilds the set inside the connection.

### Removing the second object

The removal is a set transition inside one connection, in any mode:

1. The side that removes closes the old set's submission: Maya stops sending poses of set N once it sends `remove_object`. Unreal cancels pending old-set poses and keeps the primary on its last complete display. After the transition, incoming packets follow [Validation order](#validation-order).
2. Unreal stops driving the removed object's displays. If Sequence follow is active or starting, Unreal ends it, releases the preview's filters and camera lock, and reports the new mode revision. The primary stays connected in ordinary Real-time Preview.
3. Unreal raises its set revision to N + 1 and answers `object_removed` N + 1. When the Unreal user removed the object, the same `object_removed` is unsolicited and Maya adopts it.
4. Maya adopts set N + 1 and samples just the primary.

`remove_object` naming `character`, an object outside the set, or a revision other than current + 1 is refused (`INVALID_MESSAGE`, `SET_REVISION_STALE`) and changes nothing.

## Cached playback

Cached Playback separates transfer from playback; the decision and its playback-segment semantics are in [ADR 0013](../docs/adr/0013-upload-the-cache-before-local-replay.md).

1. `cache_enter` gives the connection to the cache: Unreal holds the current pose and drops live frames.
2. Maya captures an inclusive integer range at a rate frozen at capture start, then uploads it without a real-time deadline: `cache_begin` declares `upload_id`, `revision`, `fps`, `start_frame`, `end_frame`, `frame_count` and `payload_size` (the exact byte count of all kind-2 payloads); kind-2 packets name the upload and sequential zero-based index. The header frame must equal `start_frame + index` and the rate must equal the captured rate. A rate change during capture aborts it and restores Maya time. `cache_end` finishes the upload.
3. Unreal validates the whole upload atomically and answers `cache_ready`. A partial or rejected upload is discarded entirely and never becomes playable; semantic cache validation errors keep the connection.
4. The user plays, pauses, resumes, seeks, loops and stops from the MtoU panel in Unreal. Unreal applies at most one pose per game-thread update on its own monotonic clock, never bursts overdue frames, and stops with `CACHED_PLAYBACK_PERFORMANCE` instead of skipping or stretching. When Play starts an attempt, Unreal sends `cache_playing` before any progress, pause, seek, loop, completion or stop for that attempt.

   A successful seek displays the sampled frame and holds it paused. During an active attempt, `cache_seeked` carries the current `play_id`. Otherwise the seek opens an attempt with a new `play_id` and Unreal sends `cache_seeked` directly, without `cache_playing`. Whether Play or a seek starts the attempt, all later outcomes for it carry the same `play_id`.
5. `cache_clear` with a new `clear_id` releases the cache; Unreal echoes the identities it dropped in `cache_cleared`. Maya waits for the matching acknowledgement before resuming realtime, starting another capture or starting Sequence follow. If the clear cannot be queued or the acknowledgement times out, Maya ends the connection so Unreal releases its cache.

Only recoverable cache errors tied to an existing upload or play attempt carry identities. Each identity must be positive.

| Failure | Identities in the error and effect on the operation |
| --- | --- |
| Unreal refuses `cache_begin` with a valid `upload_id` (`CACHE_METADATA_INVALID`, `CACHE_PAYLOAD_TOO_LARGE`, `CACHE_REVISION_MISMATCH`) | That `upload_id`. Unreal drops subsequent frames and the end of that upload without further replies. |
| Semantic error in a kind-2 packet or `cache_end` for the upload in progress | The current `upload_id`. |
| A complete kind-2 packet names a different upload, except one already refused at `cache_begin` | `CACHE_INVALID_STATE` carries the packet's `upload_id`. The active upload stays intact. Maya ignores the diagnostic if the identity is stale. |
| Refused play start or `CACHED_PLAYBACK_PERFORMANCE` | The attempt's `play_id` and the cache's `upload_id`. |
| Refused pause, resume or seek | The active `play_id` if an attempt exists. Stopping is never refused. |
| Old or repeated `clear_id` in `cache_clear` | `CACHE_METADATA_INVALID` carries **no** identity because the clear belongs to no current operation. Only an accepted clear reports identities in `cache_cleared`. |

A `cache_begin` whose `upload_id` is missing or is not a JSON number exactly representable as a signed 32-bit integer is `INVALID_MESSAGE` without an identity and closes the connection. A zero or negative signed 32-bit `upload_id` is `CACHE_METADATA_INVALID` without an identity and keeps the connection. A truncated kind-2 packet is `INVALID_MESSAGE` without an identity and closes the connection at structural validation.

During upload, Maya acts only on errors whose `upload_id` matches the current upload. While a cache is ready, playing or stopping, Maya acts only on errors whose `play_id` matches the current attempt. In all other cache states it ignores cache errors. An older or missing identity never matches. For example, a stale `cache_clear` refusal cannot fail or clear a new upload.

`cache_complete.scope` is `cache` only when one unbroken segment applied every pose once, in order, from the first frame within the duration bound; after a seek or a completed loop round it is `segment` with that segment's range and count. Unreal alone controls playback. Maya sends no playback commands. Neither `cache_play` nor `cache_stop` is a protocol message.

### Cache record storage and budgets

The exact wire payload per single-object packet is `64 + 128 × bone_count + 4 × curve_count` bytes. Multiply by the inclusive frame count using checked arithmetic before capture and before allocation. The 1,399-bone, 108-curve sample is 179,568 bytes per packet, allowing 5,979 frames under the wire-byte ceiling. The frame limit and the receiver's memory limit are enforced independently. Unreal retains validated binary records and decodes the current playback frame. It does not expand a whole upload into matrices, transforms or JSON.

Maya's local cache format 2 stores JSON metadata (snapshot, inclusive range, captured rate, frame count, fixed record width and completion marker). Its data file uses fixed-width records in index order with little-endian `maya_frame:f64`, `scene_fps:f64`, then the full matrix and curve bytes. The record width is `16 + 128 × bone_count + 4 × curve_count`. Upload wraps the same sample bytes in the current session, upload identity, index and object headers. It stores no session identity between uploads. The cache becomes complete only after its exact size is validated and completion is published atomically. Damage, truncation, an invalid index, cancellation and interruption cannot leave a playable partial cache. Data from an older local format must be recaptured.

## Sequence follow

This optional feature uses `sequence_follow` after all objects are Ready. The message reference lists the required fields in each direction. Session, selection and request identities are positive int32 values. The mode revision is a nonnegative int32. An enabled state requires a positive revision. `enabled` is boolean. `scene_fps` is a finite number in [1, 60]. Text fields are strings. A successful result has empty `code` and `message`. On refusal the code identifies the cause and the message gives the reason.

### Starting and stopping

1. Unreal reports the current selection in `sequence_scene`. Its level, loaded sublevel names, root sequence name and asset path, replacement name and camera digest are read-only context in Maya. Missing text uses empty strings and an empty list represents no loaded sublevels. Publish changes even when following is off. Changing the world, root instance or replacement selection advances `selection_revision`. Opening the same asset again counts as a new instance. A cut or a respawn within an instance keeps its identity.
2. Maya starts with `sequence_control` using the selection and mode revisions it observed. The Unreal button sends `sequence_prompt` for the same action. Maya reserves time control before asking to start. While reserved, ordinary sampling continues and cache entry is refused. An active or clearing cache prevents entry. An unavailable Maya side answers a prompt with `enabled: false`. Simultaneous starts use the same observed revision.
3. Unreal owns `mode_revision`. An obsolete mode request only receives the current state. At the current revision, either acceptance or refusal advances the revision and sends `sequence_state`. An obsolete selection cannot start a different sequence. Stopping remains available when the selection changes. Local cancellation or interruption invalidates pending work by advancing the revision. Maya follows newer decisions in the current session and samples again on entry and exit.
4. Both editors can stop. If the Unreal user scrubs or plays the sequence, Unreal ends following immediately and reports the reason to Maya. Internal evaluation never counts as a user takeover. The ordinary realtime connection remains available. Loss of the sequence or replacement, a rate change or an evaluation failure also ends following. Disconnect, world teardown, shutdown and input restart release the view filter and any camera lock acquired for this preview.

### Optional cache exit preflight

Peers with both `sequence_follow` and `cache` can exchange ignorable [extension notifications](#capabilities-and-optional-notifications) under `sequence_follow`, named `cache_follow_v2`. Each payload contains an `event` and the current `session_id`. Unreal advertises `support` after the first scene description. A supporting Maya also advertises `support`. Both editors require matching v2 support. Older peers (including `cache_follow_v1`) skip the unknown notice and keep the separate manual exit path.

All other events include `set_revision`, `selection_revision`, `mode_revision`, `upload_id`, `play_id` (zero before play or seek), `scene_fps`, `intent_id` and `request_id`. Revisions and identities refer to the current connection and complete acknowledged upload. Intent and request numbers increase independently within a session, use positive int32s when assigned and zero otherwise.

- Unreal can announce an explicit exit-and-follow `intent` using a new intent number, zero request number and the captured rate. Unreal can withdraw that intent with `cancel`.
- For either editor's explicit action, Maya can send `check` with a fresh request number, the intent number (zero for a Maya action) and the current scene rate. Unreal can return `result` echoing all fields except the event, with empty `code` and `message` on success or a nonempty pair on refusal. Maya can retire the check with `cancel` using its request fields.
- A successful `result` grants no exit permission. Maya rechecks the context and echoes its outstanding check as `accept`. Unreal only considers the matching live request. It repeats the read-only checks and echoes the same identity as `confirmed`, using the same success or refusal fields as `result`. A cancellation queued behind an earlier result retires the request before the delayed acceptance can authorize an exit.
- Ignore unknown, incomplete, repeated, expired or obsolete notifications. The check and confirmation together must reach Maya within five seconds of the check. Only successful `confirmed` with the same identities, current context and unexpired request permits Maya to submit ordinary `cache_clear`. Permission is not proof that the cache was cleared. If Maya retires the request before submitting a clear it sends the matching `cancel` and retains the cache.
- Either editor may cancel. Before permission, cancellation leaves time and revisions unchanged. After permission, Unreal's local cancellation also uses the existing disabled `sequence_state` decision with an advanced mode revision to invalidate an in-flight start. If clearing has begun Maya still waits for the matching acknowledgement, returning to realtime on success and taking the ordinary clear failure path otherwise. Without cancellation Maya rechecks the released upload and play identities, selection, mode, object set and rate before using the ordinary start path including Unreal's final editor checks.

### Time and display

The Maya frame is the root display frame, including negative and fractional frames. Convert it to root ticks with the sequence's display rate and tick resolution. Never offset by the playback start. Compare frame rates at entry and during preview to within 0.001 fps to allow rounded fractional rates. For example, 23.976 and 24000/1001 match, while 24 and 24000/1001 differ.

Maya streams the current object set in kind 1 with the active mode revision. Only a successful display of the complete sample in the target world advances the sequence, in that same game-thread update. Pending retries, dropped samples and superseded poses cannot move the sequence. Unreal evaluates the root at this time and follows its native camera cut. Bindings stay in the level. A replacement is a selected level actor or a binding in a particular sequence instance. Resolve generated actors again on evaluation. Filter their primitives in level views while following, preserving authored tracks, visibility and assets. There is no time change, view change, camera edit, playback command or undo operation in Maya as a result of following.

### Camera comparison and explicit update

Maya sends `camera_reference` at Ready and whenever the imported reference changes, including Undo and Redo. A cleared reference has an empty path, two zero dimensions and an empty digest. Otherwise Maya sends a nonempty sequence asset path, positive int32 width and height and the imported `shots_digest`. A digest is exactly 64 lowercase hexadecimal digits.

When the path matches, Unreal compares the current sequence at the supplied dimensions using the [shot fingerprints](#fingerprints). In `sequence_scene`, a valid `shots_digest` requires a nonempty sequence path and the positive int32 pixel dimensions `digest_width` and `digest_height` used for comparison. When the digest is unavailable, send an empty digest and two zeros. A change in dimensions leaves `selection_revision` unchanged.

Show a notice only when the source and dimensions match the current Maya reference and both digests are valid and different. A late comparison for another resolution can still carry current level information. Full-range sampling is tied to comparison, edits and explicit requests. Ordinary timeline movement needs no full-range sampling.

A button click sends `camera_request` with the observed selection and a nonempty sequence path. Only one request may be outstanding. Unreal checks the selected instance and path and returns `camera_package` with matching identities. On success `manifest` is the complete UTF-8 shot manifest as a JSON **string**, with `scene.included` false. With no previous reference, use the camera exporter's default output size. No scene attachment or filesystem path is accepted in place of the manifest. On refusal `manifest` is empty and both diagnostic strings are nonempty. The entire encoded reply must fit the message budget.

Before writing, Maya rechecks the pending request, session, selection, source, imported camera identity, live time unit, output dimensions, aspect and editability. Reject updates during Maya playback or from entry into Cached Playback until the clear is confirmed. Unreal refuses a request while the cache is active. Otherwise run the normal shot-package validation and import transaction. A superseded response cannot replace the current cameras. Failure leaves the existing cameras available and permits a new request. On success publish the updated reference and sample the current pose, skipping intermediate import frames. An explicit import is independent of the follow controls.

## Coordinated restart after an input change

A restart ends the old streaming session and opens a genuinely new TCP connection with a new `session_id` and full negotiation. Pose, cache, sequence and camera traffic stop as soon as ending starts. The old TCP connection remains briefly for coordination. A new client cannot displace it. The listener owns at most one bounded operation and one unconsumed permission. The Maya controller owns one existing connection intent, never a fresh choice of subject. Both sides merge concurrent input changes into that operation. Changing the primary Actor’s character space uses this path, including Undo or Redo. The new connection negotiates the new choice and starts in realtime. The previous cache is cleared and sequence preview resources are released.

| Direction | Message | Required fields |
| --- | --- | --- |
| Maya → Unreal | `restart_request` | `session_id`, `source_revision`, `reason: "input_changed"` |
| Maya → Unreal | `restart_prepared` | `session_id`, `source_revision` |
| Maya → Unreal | `restart_cancel` | `session_id`, `code`, `detail` |
| Unreal → Maya | `restart_state` | `session_id`, `state`, `code`, `detail`; `restart_token` only for `permitted` |

`session_id` and `source_revision` are positive int32 JSON numbers, never booleans or fractional numbers. The revision identifies the latest complete Maya snapshot, not a replacement subject or a deadline reset. `reason` is exactly `input_changed`. `detail` is a diagnostic string, possibly empty. `state` is exactly `ending`, `permitted` or `stopped`. For `ending` and `permitted`, `code` is the empty string; for `stopped` and `restart_cancel`, it is a defined stable rejection code, including `SUBJECT_CHANGED`, `RESTART_TIMEOUT`, `RESTART_CANCELLED`, `PREVIEW_NOT_READY` or `INVALID_BINDING`. Text never determines the category. `permitted` requires a non-empty opaque `restart_token`; other states must omit that known field. Unknown enum values, missing fields, empty identities and wrong JSON types are structural `INVALID_MESSAGE` and close the connection.

1. The first input change synchronously fences old sampling/publication. Maya releases time control, cancels camera requests and captures the latest complete snapshot before `restart_prepared`. Unreal stops accepting the old session's work and releases display and sequence state. A Maya change starts with `restart_request`; an Unreal change may start with `ending`.
2. Unreal sends `permitted` only after its old resources are restored and a matching latest `restart_prepared` has arrived, then closes the old TCP. If Maya cannot restore cached playback state or capture the new snapshot, it cancels the restart with the specific failure code. Unreal cannot grant permission without successful preparation. Explicit Refresh remains a separate stop and requires user action.
3. Permission fixes all old actual subjects, pairing identities, old session and the one new intent. It is consumed once when the new automatic hello is admitted. Unknown, stale, consumed or expired tokens and changed subject references are `SUBJECT_CHANGED` and close; they never fall back to finding the current unique Actor. Manual hello omits `restart_token` and grants no inherited intent.
4. After permission Maya makes exactly one new TCP attempt with the latest snapshot, workflow, BS choice and full set. All objects must become Ready. No rejection, EOF, timeout, protocol failure or failed connect is retried. Subject replacement, manual cancellation, listener exit or failure to restore Maya's cache state revokes any unconsumed permission and takes precedence over later input changes.

Coordination messages name the old session. A structurally valid message from another or already terminated session is harmlessly discarded and never changes the new session. Duplicate request/ending/prepared for the same operation and revision is idempotent; a newer local input revision supersedes preparation until that latest revision is complete. A duplicate permitted may never start another TCP attempt or authorize another init. A prepared message without a live requested operation, permission in an unexpected phase, or a late Ready/capture/recovery callback cannot create authority: discard it. A stopped operation cannot be reopened by any message. More specific observed subject, manual-stop or restoration reasons survive subsequent EOF/timeouts.

Each host establishes immutable local monotonic deadlines at the earliest local input fence/request or receipt of the peer's ending/request, **before** posting deferred capture or game-thread restoration. Old coordination through permission is bounded by **5 seconds**, and the complete operation through all-object Ready by **32 seconds**, even across a new TCP or further genuine input changes after init. Repeated messages, received bytes, changes of revision, reconnect or token consumption do not extend either deadline. Individual sends/waits use the smaller of their phase remainder and the total operation remainder; irrelevant replies do not reset phase time. The total covers coordination 5 + connect 2 + hello send 5 + hello_ack 5 + all init sends 5 + two Ready waits of 5 seconds (`max_set_objects=2`).

Both network workers enforce expiry when receive is idle, send is blocked, and when no TCP exists but a permit remains; neither relies on host-thread callbacks or UI timers. Expiry atomically stops with `RESTART_TIMEOUT`, clears intent/permission, closes the operation's active TCP and releases client occupancy. A cancel/stopped reason is attempted once without blocking; sending it cannot delay shutdown. Local diagnostics keep the timed-out phase and what it awaited. Late work is discarded. Required cleanup still runs when the host thread resumes. A failed cache restoration on Maya still blocks publication. Each host reports only the reason it observed and cannot assume its peer received the same text.

## Space

- Pose translations are in centimetres and Unreal converts the axes using `C(x, y, z) = (x, z, y)`. The Maya API supplies bind and evaluated matrices in centimetres, including the world root and any motion from its parents. `hello.scene.linear_unit` and `unit_scale_cm` describe Maya’s display unit at connection time. Changing that display unit leaves the pose values and negotiated space unchanged.
- `hello_ack.space` declares one `mode`, a positive int32 `space_revision` and a complete `anchor`. The anchor contains three finite numbers each in `location_cm` and `scale`, and finite `roll`, `pitch` and `yaw` in `rotation_deg`. The anchor is a handshake snapshot in Unreal axes.
- `level_world` is the default for existing and newly placed Actors. It declares the identity anchor (`location_cm` and all angles zero, `scale` all ones). The displayed root takes its world position from the converted Maya world root. Its rotation and scale follow the evaluated Maya motion relative to the bind pose, in the target basis described below. The display stays in that world space when an Actor or its parent moves, rotates or scales.
- `binding_origin` declares the primary Actor’s world placement at greeting, including scale. The displayed skeleton uses the historical retargeted root and descendants, under each object’s Binding Actor. The two Actors must share placement (0.01 cm, 0.01° and 1e-4 scale tolerance) at negotiation. A mismatch is `ANCHOR_MISMATCH`. Each object continues to follow its own Actor if moved during realtime preview.
- The mode and revision stay fixed for the session, starting at revision 1. An init or ready revision that differs from the greeting is `INVALID_MESSAGE` and ends the session. Realtime and cache use the same root policy. Imported cameras retain level-world placement.

### Pose conversion

Unreal derives each nonroot source local matrix as `Wchild × inverse(Wparent)` in Maya row-vector order, using the full world matrices. A root uses its own world matrix. Unreal decomposes each local matrix in the Maya basis, dropping shear and preserving Maya's reflection and scale conventions. It maps translation as `(x,z,y)`, rotation as `(-qx,-qz,-qy,qw)` normalized, and exchanges Y/Z scales. It rebuilds current source component matrices from the converted local transforms. The retargeted target component matrix is target reference component × inverse source bind component × current source component. Derive each target local matrix against its evaluated target parent. Required inverses use double precision and preserve finite nonzero axes.

### Level World root correction

Mesh and animation can be imported together or separately. An Unreal import can produce a wrong reference transform for a structural root that carries no skin weight, even when its skinned descendants keep their reference poses. After successful bone mapping and composition validation, Unreal decides once per `level_world` object at init whether the original mesh import corroborates the root correction inferred from skinning. Unreal uses the Maya bind pose already sent in `init` and the Unreal asset reference poses.

- Read direct positive vertex skin weights in every render LOD of the Primary Driver, each enabled Additional Part and, in Model preview, the Generated Preview Skeletal Mesh. Every participating mesh must have readable weights and yield evidence. Ancestors included only to preserve the skeleton's hierarchy do not count as direct influences. A root with positive weight in any participating mesh or LOD is ineligible.
- In Unreal component space and row-vector order, each directly weighted bone contributes `C = R × inverse(B)`, where `R` is that mesh's reference transform for the bone and `B` is the mapped Maya bind transform. Deduplicate the same bone across LODs within a mesh. Keep each mesh's own reference when a bone appears in several meshes. These references each participate in the check, and together must cover at least two distinct mapped Maya bones.
- Use the first weighted bone in the negotiated target skeleton's order as the representative, using the Primary Driver, enabled parts and generated preview order to break a tie. Every candidate must agree with the representative to within 0.01 cm in translation, 0.01° in rotation and `1e-4` relative scale per axis. The candidate matrices and the imported root correction must be finite, invertible and orientation-preserving, with no near-zero scale or shear beyond `1e-4` in the dot products of normalized axes. A reference root whose existing correction already agrees needs no import evidence.
- A candidate requires an independent check of the original FBX. All formal meshes must agree on the root reference and have the same recorded legacy FBX source digest and conversion settings. The editor reads the recorded source in chunks and checks the bytes against that digest before parsing. This applies to ordinary skeletal mesh imports with no explicit frame-zero reference or manual import transform and with a unique root and animation stack. The root poses are compared after the import's axis and unit conversions. Every explicitly saved global bind pose for that root must agree with `C × B[root]`. The file's default pose and animation start must agree with each other and the current Unreal reference root, and differ from the saved bind. Unverified evidence, including a missing or changed file or a shared deadline expiring during init, leaves ordinary retargeting in use and leaves connection admission to the existing checks.
- With this evidence, use the common correction on the evaluated Maya root. Each descendant keeps its own component-space retargeted pose. Derive its published local transform against its evaluated target parent, including the corrected root. Publish the root's world translation directly from Maya in centimetres. This applies to all samples in this space. `binding_origin` uses the historical retargeting for both root and descendants.

## Message reference

Pose packets use the binary kinds defined above. The tables list the JSON controls. Both directions also support `extension` and the `CAPABILITY_NOT_NEGOTIATED` error described under [Capabilities and optional notifications](#capabilities-and-optional-notifications). Other Unreal errors use the row below.

### Maya → Unreal

| `type` | Payload | Notes |
| --- | --- | --- |
| `hello` | `version`, `host`, `maya_version`, `scene{linear_unit, unit_scale_cm, fps}`, `capabilities`, `maya_subject_id`, `space_contract`, `pose_contract`; optional `plugin_version`, `restart_token` | first message of a connection; `plugin_version` is the Maya component's release, shown when a protocol version is refused |
| `restart_request`, `restart_prepared`, `restart_cancel` | see [Coordinated restart](#coordinated-restart-after-an-input-change) | old-session coordination only |
| `init` | `version`, `revision`, `workflow`, `blendshapes_enabled`, `bones[[name, parent_index, bind]]` (see [Bind pose](#bind-pose)), `curves[name]`, `object_id`, `set_revision`, `space_revision`, `set_objects` | One per object in `set_objects` order. Both workflows send the [complete curve manifest](#connection-and-negotiation). An existing pairing must name the placed Binding Actor. |
| `cache_enter` | — | the connection enters cached ownership before capture |
| `cache_begin` | `upload_id`, `revision`, `fps`, `start_frame`, `end_frame`, `frame_count`, `payload_size` | starts one upload |
| `cache_end` | — | finishes the upload |
| `cache_clear` | `clear_id` | releases the cache; answered by `cache_cleared` |
| `sequence_control` | `session_id`, `selection_revision`, `mode_revision`, `enabled`, `scene_fps` | start or stop [Sequence follow](#sequence-follow) |
| `camera_reference` | `session_id`, `sequence_path`, `width`, `height`, `shots_digest` | current imported reference or a cleared reference |
| `camera_request` | `session_id`, `selection_revision`, `request_id`, `sequence_path` | explicit camera update |
| `remove_object` | `session_id`, `object_id`, `set_revision`, `detail` | the user removes the second object; `set_revision` is the new set's revision (current + 1) and `object_id` must be `secondary` |

### Unreal → Maya

| `type` | Payload | Notes |
| --- | --- | --- |
| `restart_state` | see [Coordinated restart](#coordinated-restart-after-an-input-change) | old-session coordination only |
| `hello_ack` | `version`, `session_id`, `source_instance_id`, `pose_contract`, `capabilities`, `targets[{object_id, kind, binding_path, generation}]`, `space{mode, space_revision, anchor{location_cm[3], rotation_deg{roll, pitch, yaw}, scale[3]}}`; optional `ue_host_version`, `ue_plugin_version` | `targets` lists the explicitly paired targets, primary first; empty until the user pairs |
| `realtime_metrics` | `session_id`, `set_revision`, `editor_fps`; optional `apply_ms` | optional negotiated snapshot for realtime preview |
| `ready` | `revision`, `workflow`, `missing_in_unreal`, `missing_in_maya`, `bone_name_remaps`, `target_morph_count`, `accepted_morph_count`, `session_id`, `object_id`, `set_revision`, `space_revision`, `target_instance_id` | negotiation result for one object |
| `error` | `code`, `message`, `details`, optional `kind` (`failure`) | Recoverable cache errors carry `upload_id` and/or `play_id` when applicable. `PROTOCOL_VERSION_MISMATCH` carries `protocol_version` and `plugin_version` as described in [Version pairing](#version-pairing). |
| `cache_ready` | `upload_id`, `revision`, `frame_count` | the complete upload was accepted |
| `cache_playing` | `upload_id`, `play_id`, `loop` | Play started an attempt. This precedes its other outcomes. |
| `cache_progress` | `play_id`, `applied` | bounded progress of applied poses |
| `cache_paused`, `cache_resumed` | `play_id`, `applied_frames`, `source_frame` (omitted before the first applied pose) | |
| `cache_seeked` | `play_id`, `source_frame`, `applied_frames` | The sampled frame is held paused. A seek reuses the active `play_id` or opens a new attempt without a preceding `cache_playing`. |
| `cache_looped` | `play_id`, `round`, `source_frame` | a loop round wrapped |
| `cache_loop_changed` | `play_id`, `loop` | the loop selection changed |
| `cache_complete` | `play_id`, `applied_frame_count`, `elapsed_seconds`, `scope` (`cache` or `segment`), `start_frame`, `end_frame` | |
| `cache_stopped` | `play_id` | the attempt stopped; cache and held pose remain |
| `cache_cleared` | `upload_id`, `play_id`, `clear_id` | echoes the identities that were dropped |
| `sequence_prompt` | `session_id`, `selection_revision`, `mode_revision` | request the same start as the Maya button |
| `sequence_state` | `session_id`, `mode_revision`, `enabled`, `code`, `message` | accepted, refused or interrupted following |
| `sequence_scene` | `session_id`, `selection_revision`, `level`, `sublevels` (array of strings), `sequence_name`, `sequence_path`, `target`, `shots_digest`, `digest_width`, `digest_height` | current scene and comparison |
| `camera_package` | `session_id`, `selection_revision`, `request_id`, `sequence_path`, `manifest`, `code`, `message` | camera-only package or refusal |
| `object_removed` | `session_id`, `object_id`, `set_revision`, `detail` | Unreal confirms the new set after either host removed the secondary object |

## Rejection codes

Codes are stable. Unless stated otherwise, negotiation and structural failures close the connection. A semantic refusal of a sequence, camera, removal or cache request leaves it open. Diagnostic text does not determine the action. An omitted `error.kind` reads as `failure`. Any other value is `INVALID_MESSAGE` and closes the connection.

| Code | Trigger |
| --- | --- |
| `PROTOCOL_VERSION_MISMATCH` | version field or `hello` version differs, or Maya receives a `hello_ack` of another `version`; the `error` Unreal sends names its `protocol_version` and `plugin_version` |
| `INVALID_MESSAGE` | Close on malformed framing, JSON, binary headers, metadata or record boundaries, unknown core types, invalid known fields, greeting declarations or identities, or current realtime row identity or count mismatches. Invalid decoded realtime values drop the sample and keep the connection open. |
| `CAPABILITY_NOT_NEGOTIATED` | a structurally complete known optional message arrived after greeting without its negotiated capability; sends one diagnostic and keeps the connection |
| `SUBJECT_CHANGED` | automatic permission or a fixed subject no longer matches, including an unknown, consumed or expired restart token; closes without fallback target discovery |
| `RESTART_TIMEOUT` | immutable coordination or total restart deadline expired; stops and revokes permission |
| `RESTART_CANCELLED` | explicit user disconnect/cancellation stopped the automatic operation; revokes permission |
| `SECOND_CLIENT_REJECTED` | a second Maya connects while one is connected |
| `NO_BINDING_ACTOR`, `MULTIPLE_BINDING_ACTORS` | no placed Binding Actor, or several without an explicit pairing |
| `INVALID_BINDING` | the selected Actor lacks a usable Binding or character composition, such as an enabled Additional Part with no Skeletal Mesh; the diagnostic identifies the invalid input |
| `SKELETON_MISMATCH` | the Maya bones cannot drive the required Unreal bones of every enabled display |
| `BIND_POSE_INVALID` | the Maya bind pose or Unreal target reference pose fails [bind validation](#bind-pose), or a singular source or target pose ends [realtime evaluation](#validation-order) |
| `PREVIEW_NOT_READY`, `PREVIEW_MORPH_MISMATCH` | Model needs a ready generated preview. Model reports a mismatch only when BlendShape transfer is enabled and a non-empty manifest shares no name with the combined Morphs of the Generated Preview, Primary Driver and enabled Additional Parts. |
| `PAIRING_REQUIRED` | an object needs an explicit target pairing |
| `TARGET_UNKNOWN` | paired target no longer resolves (destroyed, level unloaded) |
| `TARGET_ALREADY_PAIRED` | a second object claims one target |
| `ANCHOR_MISMATCH` | targets in `binding_origin` are at different placements during negotiation |
| `OBJECT_SET_UNSUPPORTED` | the set is larger than `max_set_objects`, or the workflow (Model, Cached Playback) keeps the single-character contract |
| `MODE_CONFLICT` | the requested transition contradicts the current mode or revision |
| `CACHE_NOT_CLEARED` | a cache still owns time when Sequence follow or an online camera update is requested |
| `SET_REVISION_STALE` | `remove_object` names an unexpected set revision |
| `SEQUENCE_RATE_MISMATCH` | the sequence and Maya use different frame rates |
| `SEQUENCE_UNAVAILABLE` | the selected sequence, world or view is unavailable or has changed |
| `SEQUENCE_TARGET_INVALID` | an invalid or ambiguous replacement |
| `SEQUENCE_USER_CONTROL` | user control of Sequencer interrupted following |
| `SEQUENCE_EVALUATION_FAILED` | the frame or its active cut cannot be evaluated |
| `CAMERA_PACKAGE_TOO_LARGE` | the encoded reply would exceed the message limit |
| `RESOURCE_LIMIT` | a control queue or bounded operation exceeds a resource budget. An oversized outer length is structurally invalid |
| `CACHE_METADATA_INVALID` | `cache_begin` declares a nonpositive upload ID or an invalid range, rate, count or size |
| `CACHE_PAYLOAD_TOO_LARGE` | declared or metered payload bytes, frame count or preflighted cache memory exceed the budget |
| `CACHE_FRAME_INDEX_INVALID` | a kind-2 index differs from the next expected index or exceeds the declared range |
| `CACHE_FRAME_CONTENTS_INVALID` | a kind-2 packet has wrong object content, malformed matrix values or time/rate inconsistent with the declared capture |
| `CACHE_INVALID_STATE` | a cache command arrives in a state that cannot accept it or a complete kind-2 packet names an upload other than the active one |
| `CACHE_NOT_READY` | playback requested without a complete cache |
| `CACHE_REVISION_MISMATCH` | the upload names another character revision |
| `CACHE_SEEK_INVALID`, `CACHE_SEEK_FAILED` | the requested source frame was not sampled; the sampled frame could not be displayed |
| `CACHED_PLAYBACK_PERFORMANCE` | a pose missed its window or the run exceeded its duration bound |
| `INTERNAL_ERROR` | an internal Unreal streaming operation cannot be completed |

## Shot package file contract

The versioned file contract `mtou-shot-package/1` is independent of the connection protocol. A package directory contains one UTF-8 `shot_package.json` manifest and, if `scene.included` is true, a nonempty `scene.fbx` sibling. The exporter creates a directory named after the sanitized root sequence under the selected save root. The FBX filename is exactly `scene.fbx`. Absolute paths, parent paths, and path separators are invalid in `scene.fbx_file`. The host importer reads the FBX with Maya's default import settings and preserves its world transforms.

Re-export may replace a validated package for the same `source.sequence_path`. The writer permits one export at a time per package directory and stages the manifest and optional FBX before publishing. A destination that was empty when export began must still be free when the file is published. If manifest publication fails, the writer restores the previous FBX or removes the FBX it just created. A successful camera-only export removes the previous package's FBX only when the user explicitly replaces that same destination. Saving to a new package or cancelling leaves the original package intact. Other files in the directory are outside the writer's ownership.

### Manifest fields

Every listed field is required. Unknown optional fields are ignored at every level, including fields within each camera and gate. Field names and string identities are case-sensitive. Text fields are nonempty Unicode strings without NUL characters. JSON forbids bare `NaN`, `Infinity` and `-Infinity`, including in unknown fields. Known numeric fields must have finite values. Frames and dimensions use signed 32-bit integer values. A frame range is an object with inclusive `start_frame` and `end_frame`, where start does not exceed end. Resolutions and the numerator and denominator of each rate must be positive integers.

| Object | Fields |
| ------- | ------ |
| Manifest | `schema` equals `"mtou-shot-package/1"`. `source` and `scene` are objects. `shots`, `frames` and `approximations` are arrays. |
| `source` | `sequence_name`, `sequence_path` (root Unreal asset path), `exported_at` (UTC ISO 8601), `ue_host_version`, `plugin_version`, `display_rate` and `tick_resolution` (both `{numerator, denominator}`), `playback_range`, `output_resolution` (`{width, height}`), and `shots_digest`. |
| Each `shots` entry | Unique `shot_id`, `display_name`, `camera_name`, `start_frame`, `end_frame`, `ranges` (contiguous runs of frames assigned to this shot, ordered by ascending frame), and `content_digest`. The first and last run delimit the shot's start and end. |
| Each `frames` entry | `display_frame`, declared `shot_id`, `camera`, `gate`, and five `checkpoints` with unique IDs. |
| `camera` | `projection_mode` equals `"perspective"`. `location` is an `{x, y, z}` vector in Unreal world centimeters. `right`, `up` and `forward` are the evaluated camera basis as `{x, y, z}` vectors in Unreal world axes. |
| `camera` optics | Positive `focal_length_mm`, `sensor_width_mm`, `sensor_height_mm`, `sensor_aspect_ratio`, `rendered_aspect_ratio`, `squeeze_factor`, `f_stop`, and `near_clip_cm`. Signed `sensor_horizontal_offset_mm` and `sensor_vertical_offset_mm`. `aspect_axis_constraint` is `"MaintainXFOV"`, `"MaintainYFOV"` or `"MaintainMajorAxisFOV"`. `constrain_aspect_ratio` and `depth_of_field` are booleans. `focus_method` is a string and `focus_distance_cm` is nonnegative. `far_clip_cm` is null or greater than `near_clip_cm`. |
| `gate` | `output_resolution` and `aperture_resolution` are `{x, y}` positive integer dimensions. Output matches `source.output_resolution`, and the centered aperture fits inside it. `pixel_aspect_ratio` is positive and constant across the package. Unreal exports `1.0`. |
| Each `checkpoints` entry | `id`, `world_cm` as `{x, y, z}` in Unreal world centimeters, and `ndc` as `{x, y}` in `[-1, 1]` over the full output canvas, with +Y up. The exporter samples the effective aperture center and four quadrant points at normalized aperture coordinates `(±0.6, ±0.6)`, at depth `max(500 cm, 10 * near_clip_cm)`. |
| `approximations` | String codes. Reporting covers `post_process_and_lens_distortion`, `depth_of_field_look`, `far_clip_default` and, when present, `camera_shake`, `overscan`, `off_center_projection`, `camera_cut_blend` and `constrained_letterbox`. |
| `scene` | Boolean `included`, `fbx_file` (exactly `"scene.fbx"` if included, null otherwise), `object_count` and `triangle_count`. Counts are positive integers no greater than 2⁵³ − 1 when included and zero otherwise. |

`exported_at` uses `YYYY-MM-DDTHH:MM:SS`, optionally followed by a decimal point and one or more digits, then either `Z` or `+00:00`. Use a valid Gregorian date in years `0001` through `9999` and a time from `00:00:00` through `23:59:59`.

### Display frames and shot identity

The root sequence playback range contributes exactly the continuous set of integer display frames whose converted tick lies inside Unreal's playback range. With Unreal's usual left-closed, right-open tick range, a display frame at the upper tick boundary is excluded. The manifest's inclusive range and the ordered `frames` array must cover every contributed frame exactly once. Shot assignments in `frames` determine the exact runs in `shots[].ranges`.

The Unreal exporter builds a `shot_id` as `<subsequence path>/<CameraCutSectionName>:<CameraBindingGuid>`. The path is `root` for a root cut, or the complete root-to-leaf list of `SubTrack.SubSection` instance names joined by `/`. Reusing a camera or a subsequence asset across cuts still yields distinct shot IDs. Editing values and frame bounds preserves the ID while changing the relevant fingerprint.

Maya frame numbers equal `display_frame`. Nested sequence offsets and speed changes are already reflected in the exported root-frame samples. Maya reduces the display rate as an exact rational before mapping to a time unit: `15/1` → `game`, `24/1` → `film`, `25/1` → `pal`, `30/1` → `ntsc`, `48/1` → `show`, `50/1` → `palf`, `60/1` → `ntscf`, and other supported Maya 2024 integer rates map to `<N>fps`. Fractional rates `24000/1001`, `30000/1001`, `48000/1001`, and `60000/1001` map to `23.976fps`, `29.97fps`, `47.952fps`, and `59.94fps` respectively. Rates outside this mapping report `SHOT_IMPORT_UNSUPPORTED_FPS` during Maya import planning. Maya proposes node names from the shot display names using Maya's ASCII node characters. An empty result uses `Shot`. Collisions and reserved names use a deterministic numeric suffix. The shot display name remains available as text.

For a constrained aspect, Maya's Film Fit is Horizontal when the `rendered_aspect_ratio` is at least the device aspect `(width * pixel_aspect_ratio) / height`, and Vertical otherwise. Maya reports the largest checkpoint error across the master and the individual shots. It converts each normalized-coordinate difference to Euclidean pixels as `hypot(width * du / 2, height * dv / 2)`. Values above `2.0 px` are a warning. The report does not reject the import.

### Fingerprints

Each fingerprint is a lowercase hex SHA-256 string. The byte layout below is independent of JSON field ordering, numeric spelling, and whitespace. It uses little-endian signed 32-bit integers, IEEE-754 binary64 numbers with both zero signs normalized to positive zero, and one byte per boolean (0 or 1). Strings are UTF-8 preceded by their byte length as a little-endian 32-bit integer. The field order is part of version 1.

`content_digest` hashes the display rate numerator and denominator, output width and height, the range count and the start and end of each range, then the following data for each frame assigned to the shot in display-frame order:

1. `display_frame` and the vectors `location`, `right`, `up`, `forward`, each in x, y, z order.
2. `focal_length_mm`, `sensor_width_mm`, `sensor_height_mm`, `sensor_aspect_ratio`, `rendered_aspect_ratio`, `squeeze_factor`, `f_stop`, `near_clip_cm`, `sensor_horizontal_offset_mm`, `sensor_vertical_offset_mm`.
3. `aspect_axis_constraint`, `constrain_aspect_ratio`, `focus_method`, `focus_distance_cm`, `depth_of_field`, a boolean registering the presence of `far_clip_cm`, then its value when present.
4. The aperture width and height, then `pixel_aspect_ratio`.

`source.shots_digest` hashes each length-prefixed `shot_id` followed by its 32 raw digest bytes, ordered by the UTF-8 bytes of the IDs. Export timestamps, version strings, display names, scene metadata and checkpoint coordinates do not enter these fingerprints.

### Rejections and conformance

| Code | Condition |
| ---- | --------- |
| `SHOT_PACKAGE_SCHEMA_UNSUPPORTED` | A manifest object has a missing or unsupported `schema`. |
| `SHOT_PACKAGE_MISSING_FIELD` | A required field is absent. |
| `SHOT_PACKAGE_INVALID_FIELD` | Invalid JSON, field type, finite value, range, fingerprint, gate, or file reference. |
| `SHOT_PACKAGE_DUPLICATE_SHOT` | A `shot_id` is repeated in `shots`. |
| `SHOT_PACKAGE_NON_CONTIGUOUS_FRAMES` | The frame list is empty, skips, repeats, or misorders a frame, extends beyond the playback range, or references an undeclared shot. |
| `SHOT_PACKAGE_ORTHOGRAPHIC_CAMERA` | A nonempty string `projection_mode` differs from `"perspective"`. |

`shot_package_cases` in `conformance.json` defines accepted and rejected manifests. A case embeds a manifest or names an earlier case and lists edits. The generator renders the same manifest input for Maya tests and `MtoULiveLinkEditor.ShotPackage.ConformanceCorpus`. Its `--check` mode verifies both generated Unreal test files.

## Conformance corpus

`conformance.json` uses schema 1 and protocol 12. The Maya tests read the source corpus. The Unreal tests read its generated private include. The test files do not ship with either product.

Each accepted `ready` case supplies a test-only `context` for [connection negotiation](#connection-and-negotiation). Maya checks the reply against the greeting and init. Unreal negotiates the Maya curve list against the union of Morph names from the enabled meshes, then compares the encoded fields. Unknown fields are receiver inputs only. Rejected cases identify the failing field and reason. In `ready_set` cases each reply is valid on its own before Maya checks membership, completeness and distinct targets.

- `cases` holds control messages, ordinary framing checks and resource limits. A case gives the operation, its hosts, one of `payload`, `payloads`, `raw_utf8` or `raw_hex`, any pre-state and the expected result including a stable rejection code when applicable. `expected.peer_versions` pins the loaded release Maya displays on version refusal, with `null` for a missing field. A cache error expectation with `upload_id` or `play_id` set to `null` requires that field to be absent from the reply.
- `pose_wire_cases` holds complete wire bytes including the 8-byte length. Literal `wire_hex` examples use spaces only for readability. For a derived case, `base` and `edits` can replace byte ranges, append bytes or truncate a literal to keep the reference bytes visible once. The generator applies these edits directly to bytes. Tests consume the expanded `wire_hex`. Each case states the negotiated identities, row shapes and any cache or Sequence follow state. Expectations state acceptance, connection, display and upload outcome, any reply identity and selected decoded values. `chunk_sizes` gives TCP delivery splits; `eof` closes the input after the listed bytes.
- `wire_scenarios` refers to the same bytes and real control messages for stateful checks. It covers pending display, removing the second object, mode changes, cache upload isolation, and the handshake and capability diagnostics on both sides of a connection.

For binary pose cases, a rejection with a reply names its `error_code`. A silent drop explicitly sets `replies` to zero, leaves the connection open and preserves any active upload. Both keep the display held. Accepted cache packets also hold the display until playback. The generator checks these outcomes together.

The generator's `--check` verifies both Unreal projections, including the independent shot package corpus. The frozen Maya decomposition evidence in [`pose_matrix_reference/`](pose_matrix_reference/) is separate from this wire corpus.

## Changing the protocol

A change to any message shape, meaning, identity rule, limit or code requires a new protocol version. Update this document, the corpus and `protocol_version`, both hosts' version constants and their tests together, then run `python protocol/generate_unreal_corpus.py` and commit the regenerated `.inl`. The pull request adds an `Upgrade notes` entry to the changelog telling users to update both components together.
