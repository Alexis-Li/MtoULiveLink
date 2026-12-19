# Follow displayed Maya samples in the open Level Sequence

Animation work takes place on Maya's timeline. The Level Sequence provides
the final cameras and environment. Sending time through a separate channel
can put a new cut behind a character whose next pose is still waiting to be
displayed. The unit of progress is therefore a complete displayed Maya sample.

## Decision

Maya drives Real-time Preview, including Sequence follow. A change of frame
or rate matters during follow even if every bone and curve holds still.
The editor evaluates the current root at the sample's display frame and
uses its native camera cut in the same update that displays the full pose.
A skipped, deferred or rejected sample cannot move the playhead. Both hosts
agree on the frame rate before starting. See the display contract in
[ADR 0016](0016-apply-complete-world-matrix-pose-groups.md).

Only the Unreal cache clock can drive Cached Playback. Maya reserves time
control while either operation is starting and retains it until the operation
ends. Unreal owns the mode revision. Its selection revision also distinguishes
a reopened root or a changed replacement. These identities prevent a late
start or sample from controlling the wrong preview. Manual Unreal playback,
scrubbing or piloting a viewport releases follow. Evaluating a focused
subsequence in isolation skips parent tracks, so follow requires the full
root evaluation. Reconnecting starts in Real-time Preview with follow off.

The Binding Actor stays in the level. The editor resolves the selected
original by instance and binding, or by live Actor, and excludes its primitives
from the level view. This handles respawns without writing visibility flags,
rebinding the sequence or muting tracks. Stopping removes the filter and
releases any camera lock acquired by this preview.

The camera in Maya comes from a shot package. An explicit connected update
uses the same sampled cameras and framing checks as file import. Maya compares
fingerprints for the same root and output size to avoid stale notices after
a change of resolution. After planning and before the first write, Maya
rechecks the session, selection, import identity, playback and cache state.
Following itself leaves Maya's time, viewport and cameras
under the animator's control.

## Consequences

The [production experiment](https://github.com/Alexis-Li/MtoULiveLink/issues/50#issuecomment-7863502231)
verified frame positioning through nested sequences and cuts, and temporary
filtering across respawns. Other tracks keep Sequencer's native seek behavior.
Effects that advance on elapsed time can continue forward during a backward
seek. A simulation seeking to a target may need further updates to catch up.
