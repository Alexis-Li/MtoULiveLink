# MtoU Live Link

MtoU Live Link connects an evaluated Maya character and its Unreal Binding Actor
for editor-time Animation or Model preview. Animation can also display an
independent second object.

## Language

**Character scene**:
The currently captured Maya character: one deformation root and the evaluated,
visible meshes skinned to its skeleton. Visibility, LOD visibility and enabled
visibility overrides determine membership; Template and Reference display styles
do not exclude a mesh. An optional Display enum supplies an outfit label, not
membership. Without one unambiguous label, sorted mesh names identify the outfit.
The outfit's identity is its deduplicated set of Maya mesh objects, independent
of labels, names or DAG paths.
_Avoid_: Role, Maya selection, character cache

**Character snapshot**:
A stable description of one character scene revision, including its outfit
mesh identities and current paths, ordered skeleton, bind-pose inputs, and
streamable curve names from those meshes. The skeleton
contains every joint below the selected root and the intermediate transform
nodes needed to preserve their real DAG parentage; branches without joints are
excluded. Connection
negotiation uses one snapshot and does not silently adopt topology changes
during streaming. A real input change ends the old session and requires full
negotiation of a new snapshot; an outfit label or path-only change does not
create a new input revision.
_Avoid_: Scene state, init payload, role data

**Streaming session**:
One connection attempt that negotiates each character snapshot with its Unreal
target and, if usable, streams evaluated poses until disconnect or failure.
_Avoid_: Worker, socket connection, sender thread

**MtoU listener**:
The Unreal plugin's local service that accepts Maya connections. It lives from
module startup to shutdown and can accept a new Streaming session after a
level closes or a connection ends.
_Avoid_: Live Link source, panel, Streaming session

**Cached Playback**:
The Animation preview time-control state in which Maya captures an inclusive
integer range into a temporary cache and transfers it in full to Unreal.
Unreal drives local playback at the captured scene rate until the cache is
cleared and Real-time Preview resumes.
_Avoid_: Cache replay, offline playback, sender-paced replay

**Character space**:
The placement rule the primary Binding Actor selects for the connected object set.
Level World displays each object at its evaluated Maya world root. Binding Origin
uses the historical reference-pose offset and the placement of each Binding Actor.
The level saves the Actor’s choice. One streaming session uses one agreed rule,
including realtime preview, Cached Playback and the poses returned during linkage.
_Avoid_: Camera space, asset import space, retargeting mode

**Connection negotiation**:
The compatibility decision between one Maya character description and one Unreal target description before pose streaming begins. Its outcome includes blocking incompatibilities, usable differences, and any bone-name mapping required by the target.
_Avoid_: Handshake validation, init handling

**Negotiation outcome**:
The complete result of connection negotiation: whether streaming may begin, the target bone names to publish, usable differences, required bone-name mappings, or blocking incompatibilities.
_Avoid_: Ready reply, validation result

**Bone-name mapping**:
The unique correspondence from a duplicated Maya short bone name to the name the Unreal import generated for that same bone: either a numeric suffix or the complete short name followed by `_` and exactly 32 hexadecimal digits. It is valid only within an already matched parent branch, after all exact-name sources in that branch have reserved their required targets, and only when the remaining rename candidates resolve to one assignment of sources to required targets. Same-parent, same-name Maya sources cannot be assigned separately to an exact and an available suffixed target.
_Avoid_: Bone rename, fuzzy match

**Competing source**:
A second Maya bone with equal authority for one required Unreal bone. Two sources publishing the same short name below one matched parent are indistinguishable even if a suffixed target is also free; reject the connection and name the exact target, parent, and both Maya paths. Exact names take priority over importer-generated suffix candidates, which may only drive still-unclaimed targets when the whole parent scope has exactly one assignment of sources to required targets.
_Avoid_: Duplicate bone, ambiguous rename

**Unreached bone**:
An Unreal bone below an unmatched ancestor, which negotiation never examined because its parent could not be mapped. It is reported separately from a confirmed extra bone and never claims that Maya lacks that bone.
_Avoid_: Missing bone, extra bone

**Morph difference**:
A Morph Target name present only in the Maya character description or only in
the Unreal target description. It reduces expression coverage; the selected
workflow determines whether that loss is usable.
_Avoid_: Morph error, BlendShape failure

**Pose preview**:
A preview-quality view of garment contour, thickness, intersections, and basic
stretch under the current Maya pose. It may include Preview Morph transfer but
is not evidence of final deformation quality and excludes cloth and physics.
_Avoid_: Final preview, binding preview, deformation approval

**Driver Skeletal Mesh**:
The formally bound Skeletal Mesh that supplies its reference skeleton, source
skin weights, and Morph Target library. It is either the production
full-character mesh containing body, face, hair, and exactly one current
outfit, or a garment-only mesh; it never aggregates several outfit variants.
Within a character composition it is the Primary Driver and the only source
of garment Preview data. It need not contain another part's secondary bones.
_Avoid_: Source mesh, final mesh, binding mesh

**Character composition**:
The one character a Binding describes: its Primary Driver together with the
enabled Additional Parts. Its meshes pose and display together under one
Streaming session, with one pose per character in the Pose group.
_Avoid_: Multi-character setup, mesh list, attachment list

**Additional Part**:
One Skeletal Mesh of the character composition beside the Primary Driver, with
a display name, a Skeletal Mesh, and an enabled state. An enabled part shares
the Primary Driver's Skeleton asset. Positive skin influences across every LOD
and their complete ancestor chains define its required bones. The composition
merges these requirements deterministically; shared names must have compatible
parent paths and component-space reference poses. Unique required branches
receive the same session's Maya motion independently on each part. An unused
branch imposes no dependency and may not claim a required bone. A disabled part
participates in neither negotiation nor display. Parts never contribute to
garment resolution, weight transfer, or Preview Morph transfer.
_Avoid_: Sub-mesh, attachment, extra mesh, garment part

**Driver garment surface**:
The transient set of Driver LOD0 triangles selected as corresponding to the
selected Preview Static Mesh for one Preview refresh. Automatic resolution
picks it from geometry connectivity and spatial agreement with imported
material-slot identity as supporting evidence only; the advanced manual Driver
Garment Slot Override pins it to named imported slots instead, and every
manual selection still passes the same geometry coverage and alignment
validation. It may span several sections and disconnected pieces, retains
original source-vertex correspondence, and is never a persistent asset.
_Avoid_: Garment section, source region index, resolved LOD

**Driver Garment Slot Override**:
The Binding's optional advanced list of stable imported Driver material-slot
names that manually identifies the garment source when automatic resolution is
ambiguous. An empty list keeps automatic resolution; a missing, duplicated, or
no-longer-unique name, or a Driver triangle that maps to no final material
slot, is a hard preflight error that never silently returns to Auto.
_Avoid_: Slot index override, section selection, source mesh picker

**Preview Static Mesh**:
The current modeling iteration of the same garment, aligned to its Driver
Skeletal Mesh in reference pose, origin, units, and asset-local import space. It
supplies the surface and material appearance shown in Pose preview.
_Avoid_: Target mesh, WIP mesh, preview source

**Generated Preview Skeletal Mesh**:
A non-persistent skeletal representation used only for Pose preview. It combines
the Preview Static Mesh surface with the Driver Skeletal Mesh deformation data
and is never a formal production asset.
_Avoid_: Preview asset, temporary asset, generated asset

**Animation preview workflow**:
The animator-facing workflow that displays evaluated Maya animation and
matching BlendShapes on the formal Driver Skeletal Mesh together with every
enabled Additional Part. Its target Morph library is the deduplicated union of
the Primary Driver and the enabled parts, so a name only some meshes own still
streams and simply drives the meshes that have it.
_Avoid_: Animation mode, Driver mode, legacy mode

**Model preview workflow**:
The modeler-facing workflow that uses the selected Maya outfit as deformation
context and displays its modified surface through a Generated Preview Skeletal
Mesh under the current pose. With a full-character Driver, the original Driver
also remains visible behind it with the resolved garment material slots hidden,
preserving body, face, hair, and other non-garment parts without extra inputs;
enabled Additional Parts stay displayed beside them. Garment comparison can
instead display the original outfit while hiding the Generated Preview, keeping
the same Streaming session and Preview readiness. Matching live curves drive
Morph Targets on the Generated Preview, the Primary Driver, and every part that
owns the name in either display selection.
_Avoid_: Model mode, Preview mode, static mode

**Preview revision**:
One coherent combination of the Primary Driver Skeletal Mesh, the imported
Preview Static Mesh, and the Driver Garment Slot Override. A relevant change to
these inputs or their imported data creates a different revision, including
when Undo or Redo restores a different input state. Additional Parts belong to
the character composition and do not independently change the Preview revision.
_Avoid_: Cache version, dirty state, preview snapshot

**Preview quality warning**:
A non-blocking indication that a Generated Preview Skeletal Mesh was produced
but its transfer risk falls outside the range calibrated with the project's
accepted garment examples; it does not identify vertices proven incorrect.
_Avoid_: Transfer error, invalid preview, skin failure

**Preview readiness**:
The condition in which the current Preview revision has a complete Generated
Preview Skeletal Mesh suitable for Model preview. A Preview quality warning
does not remove readiness.
_Avoid_: Cache validity, connected state, build success

**Preview refresh**:
The explicit request to generate the current Preview revision and establish its
Preview readiness.
_Avoid_: Auto rebuild, reconnect refresh, preview update

**Preview Morph transfer**:
A preview-only projection of the Driver Skeletal Mesh Morph Targets whose local
surfaces exist on the different topology of the Preview Static Mesh during
Preview refresh. A Driver Morph with no corresponding Preview surface is
omitted with a quality warning. Maya streams only the selected outfit's
BlendShape values to drive the generated Morph Targets; it does not transmit
garment geometry or Morph deltas.
_Avoid_: BS streaming, runtime wrap, Maya mesh transfer

**BS transmission**:
The Model preview choice to include the selected Maya outfit's BlendShape names
and values in a streaming session. It drives an existing Preview Morph library
and is distinct from Preview Morph transfer.
_Avoid_: BS build, Morph transfer button, live Morph generation

**Accepted Preview Morph set**:
The name intersection between the selected Maya outfit's BlendShapes and the
Morph Targets the Model preview displays: the Generated Preview Skeletal Mesh,
the Primary Driver, and the enabled Additional Parts. Only this set receives
streamed values, and each name drives the meshes that own it. An outfit that
declares no BlendShape names has a valid empty accepted set; only a non-empty
manifest with an empty intersection is a failed pairing.
_Avoid_: Full Morph stream, active Morph library, transferred BS list

**Bone-only comparison**:
An explicitly requested Model preview connection with BS transmission disabled.
It may help isolate skinning behavior but is not valid evidence for model
acceptance. It differs from an intentionally bone-driven outfit whose manifest
declares zero BlendShape names while BS transmission stays enabled; that
session negotiates Ready.
_Avoid_: Model preview acceptance, Morph fallback, degraded preview

**Protocol contract**:
The versioned wire-level agreement shared by the Maya and Unreal adapters: framing, message shapes, value limits, stable error categories, and connection-closing semantics.
_Avoid_: Protocol implementation, connection negotiation

**Conformance corpus**:
The canonical collection of language-neutral protocol cases that both host adapters must satisfy.
_Avoid_: Protocol fixtures, golden files

**Conformance case**:
One input and its expected protocol outcome, including successful messages and rejected messages with their stable category and connection-closing semantics.
_Avoid_: Test vector, sample payload

**Preview linkage**:
The third time-control state, beside realtime preview and Cached Playback, in
which Unreal owns the Level Sequence time and the evaluated camera and Maya
follows: Maya sets its time, applies the camera, samples the complete object set
and answers with one pose group per target. It is not a fourth preview workflow
and it does not replace the realtime pose stream.
_Avoid_: Camera mode, Sequencer streaming, timeline sync

**Time control authority**:
The one host that currently drives time. Realtime preview and Cached Playback
name Maya and the Unreal cache clock; linkage names Unreal. The authority is
stated by both adapters and refuses work that contradicts it.
_Avoid_: Time owner, clock owner, master

**Time-control lease**:
On the Maya side, the claim Cached Playback or linkage holds on one connection's
time control. While it is held, live sampling pauses, delivery is ordered and
the results of that state reach the holder; only the holder's release returns
to realtime. Linkage is refused while the cache holds the connection, which
lasts until Unreal confirms the clear that released the cache's lease.
_Avoid_: Mode flag, pause token

**Camera/time target**:
One evaluated request from Unreal: the sequence time, the cut, the evaluated
camera and the output gate, identified by an evaluation identity that changes
with time, cut or camera content. Heartbeats repeat an unchanged target.
_Avoid_: Camera frame, sync packet, keyframe

**Shot package**:
A versioned directory containing one Unreal Level Sequence's evaluated cameras
at every root display frame and an optional scene FBX. The frame numbers carry
directly into Maya, and camera positions use the Unreal level's world space.
_Avoid_: Scene reference, camera FBX, linkage cache

**Shot identity**:
The stable combination of the full nested sequence instance path, camera cut
section and camera binding. Reusing one camera across cuts supplies distinct
shot identities. Changes to a cut's timing or camera keys change its content
fingerprint while retaining its identity.
_Avoid_: Camera name, shot label, content fingerprint

**Master camera**:
The Maya camera that follows the active shot on every display frame of a shot
package. At cut boundaries its keyed transform and framing jump together.
_Avoid_: Linkage camera, combined shot

**Checkpoint**:
A world-space point paired with its location on Unreal's output canvas at one
display frame. Maya uses the same point on the master and active shot cameras
to report the largest framing difference in output pixels.
_Avoid_: Locator, tracking marker, anchor

**Pose group**:
One evaluated Maya sample with the actual source frame and scene rate, and
the complete ordered world matrices and BlendShape values of each participating
object. Real-time Preview carries the current set. Cached Playback records the
primary character. Preview linkage carries the current set and the camera
and target identity in the same group.
_Avoid_: Frame bundle, batch, multi-frame

**Applied evidence**:
Confirmation from the displayed bones and Morph weights of every participating
component in one update of the target Unreal world. This records a complete
Pose group on the game thread and advances playback or linkage when active.
_Avoid_: Acknowledgement, receipt, publish confirmation

**Convergence**:
The state in which nothing is in flight, no newer target waits, and the last
group was applied. Lagging but complete groups are shown as lagging and are not
convergence.
_Avoid_: Sync, lock, in-step
