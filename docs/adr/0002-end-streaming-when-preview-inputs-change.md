# End streaming when preview inputs change

Each Animation or Model streaming session uses a single revision of its
skeleton, reference pose, transferred weights, curve manifest and displayed
surface. A change to the Driver Skeletal Mesh, Preview Static Mesh, their relevant
imported data, or the captured Maya inputs ends the old session before a new
complete negotiation can begin. The synchronous publication and sampling gates
reject old realtime samples and cache commands while resources are restored.
An accepted session keeps its original inputs.

For the same Maya character and Unreal target instances, an input change may
automatically initiate that new negotiation. Maya's controller retains the user's
connection intent. The Unreal Source authorizes one new connection only after
both hosts have prepared and the old writers and resources have been restored.
Concurrent edits coalesce to the latest inputs within the same bounded operation.
The operation's deadlines, identities, one-use permission and failure semantics
are defined in the [protocol contract](../../protocol/README.md). This is a new
Streaming session. It clears the old cache and returns to Real-time Preview
with Sequence follow off.

Changing workflow, BS transmission or the visible Maya outfit mesh set ends
the session under the same rules. Streaming continues if only a label or path
changes, if a Template/Reference style change leaves the visible set intact,
or if an edit has no effect.

Reconnection also depends on the user's connection intent. Replacing a
character, root, scene, World, Actor, Binding instance, Source or pairing ends
that intent even if the replacement has the same name or path. Manual
disconnect, unexpected transport loss, negotiation refusal, timeout or failed
resource restoration also end it. Later edits cannot reconnect a stopped or
previously disconnected tool. The user must choose Connect again.

Model preview requires a successful explicit refresh of the current Preview
revision before connecting. Input-change coordination never builds a
Preview. It stops with PREVIEW_NOT_READY if readiness is absent.
Animation preview does not depend on Preview readiness.

Explicit Preview refresh ends an active session
before releasing or replacing its display, even when the inputs are unchanged.
On success the disconnected actor displays the Generated Preview.
Failure keeps Error readiness and restores the Driver for inspection.
Both outcomes require the user to connect explicitly.

Character composition is separate from the Preview revision. The old session
ends at the same input-change boundary if the set of enabled Additional
Parts changes or if an enabled part's Skeletal Mesh changes.
This includes enabling or disabling a part, adding
or removing an enabled part, and replacing an enabled part or its mesh.
For unchanged subjects, the hosts may automatically negotiate the new
composition. Old samples and cache commands cannot reach the new composition's
display components. Editing a part that stays disabled leaves the connection
intact.

The Primary Driver and Preview Static Mesh still own garment resolution,
weight transfer and Preview Morph transfer,
so an Additional Part change preserves an already generated garment Preview and
its readiness. Only a Primary Driver, Preview Static Mesh, Garment Slot Override
or related imported-data change invalidates the Preview revision and requires an
explicit refresh before Model preview can connect. Renaming a part or reordering
the list changes neither the session nor the Preview.
