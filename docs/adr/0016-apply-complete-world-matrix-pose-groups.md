# Send world matrices and publish one complete display update

Large characters spent Maya's preview time on repeated host reads, pose
conversion and encoding. In Unreal, publishing several Live Link updates
gave each display component its own evaluation boundary. Real-time preview,
Cached Playback and camera linkage need the same definition of a complete pose.

## Decision

Maya reads the full hierarchy and BlendShapes on its main thread using the
native sampler. It freezes the actual scene frame and rate with the ordered
world matrices and curve values. The sender works with this immutable sample.
Real-time duplicate detection compares pose content, so moving the playhead
across a held pose does not produce another update.

Use the [binary pose contract](../../protocol/README.md#binary-pose-packets)
for all three modes, with the camera and target identity in the linkage
group. Control messages and negotiation use JSON. Both sides require the
pose contract during the greeting before target discovery, init or scene
takeover. The offline shot package has its own
[file contract](../../protocol/README.md#shot-package-file-contract).

Unreal negotiates the complete hierarchy and freezes bind calculations
and target reference mappings for the session. It derives local matrices
from the Maya parent hierarchy, preserving the existing decomposition and
retargeting conventions and both character spaces. Each actual display mesh
uses its current LOD and its own bone and Morph mapping. In Model preview
the original Driver can still follow the generated garment for bones and
display its own Morph Targets. Independent Additional Parts evaluate their
own required bones.

The Runtime module owns the local listener and network worker for its lifetime.
The worker handles framing and bounded delivery without scene access. The
game-thread control pump handles negotiation, identities and lifecycle
independently of the target world. Only the target Editor World's game-thread
update can submit a pose. The plugin prepares and validates all participating
components, then applies and reads back their bones and Morph weights in the
same update before rendering. A failed partial submission restores the last
complete display, or the state before takeover for the first attempt. A
temporarily unavailable component can defer a complete real-time group;
newer valid data can replace it while it waits. An invalidated session,
object set, space or time authority cannot apply its pending group.

Cached Playback keeps bounded, validated binary records and decodes the
current frame for display. The playback position advances after confirmed display.
Linkage advances its applied target on the same evidence and keeps the
Level Sequence's time authority. Ending preview restores the prior
animation writers, pose and Morph state, and update settings for the
affected components. Cache and linkage release their own time control
and linkage restores its temporary camera and Sequencer resources.

## Consequences

The plugin drives its Binding Actors directly and removes its dependency on
Unreal's Live Link plugin. External consumers of `MtoU_Character` and
`MtoU_Secondary` need a different input. Unreal Live Link sources and
presets are independent of the MtoU listener. Existing Binding asset and
Actor class paths carry forward.

Install a matching pair of Maya and Unreal components and recapture old
temporary caches. The Maya archive supplies the native sampler for Maya 2024
on 64-bit Windows. The [build instructions](../../maya/MtoULiveLink/native/README.md)
describe the SDK and tools used to produce the package.

[ADR 0012](0012-preserve-the-complete-skeleton-for-every-garment.md) governs
required bones and projection, [ADR 0013](0013-upload-the-cache-before-local-replay.md)
governs local replay, and [ADR 0014](0014-one-time-authority-and-staged-pose-groups.md)
governs the exclusive time authority and linkage targets.
