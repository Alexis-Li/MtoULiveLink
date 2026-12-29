# MtoU Live Link

MtoU Live Link connects an evaluated Maya character and its Unreal Binding Actor for editor-time Animation or Model preview. Animation can also display an independent second object.

## Language

**Character scene**:
The captured Maya character consists of one deformation root and the evaluated, visible meshes skinned to its skeleton. Visibility, LOD visibility and enabled visibility overrides determine which meshes belong to the outfit. Template and Reference display styles do not exclude a mesh. The deduplicated set of Maya mesh objects identifies the outfit regardless of labels, names or DAG paths. The optional Display enum supplies only a label. If there is no unambiguous label, sorted mesh names identify the outfit for display.
_Avoid_: Role, Maya selection, character cache

**Character snapshot**:
A stable description of one character scene revision, including its outfit mesh identities and current paths, ordered skeleton, bind-pose inputs, and streamable curve names from those meshes. The skeleton includes every joint below the selected root and the intermediate transforms needed to preserve actual DAG parentage. It excludes branches without joints. Connection negotiation fixes one snapshot for the session. Streaming cannot silently adopt topology changes. A real input change ends the session and requires full negotiation of a new snapshot. Changing only an outfit label or path leaves the input revision unchanged.
_Avoid_: Scene state, init payload, role data

**Streaming session**:
One connection attempt that negotiates each character snapshot with its Unreal target and, if usable, streams evaluated poses until disconnect or failure.
_Avoid_: Worker, socket connection, sender thread

**MtoU listener**:
The Unreal plugin's local service that accepts Maya connections. It lives from module startup to shutdown and can accept a new Streaming session after a level closes or a connection ends.
_Avoid_: Live Link source, panel, Streaming session

**Cached Playback**:
The Animation preview time-control state in which Maya captures an inclusive integer range into a temporary cache and transfers it in full to Unreal. Unreal drives local playback at the captured scene rate until the cache is cleared and Real-time Preview resumes.
_Avoid_: Cache replay, offline playback, sender-paced replay

**Character space**:
The placement rule the primary Binding Actor selects for the connected object set. Level World displays each object at its evaluated Maya world root. Binding Origin uses the historical reference-pose offset and the placement of each Binding Actor. The level saves the Actor’s choice. One streaming session uses one agreed rule, including Real-time Preview, Sequence follow and Cached Playback.
_Avoid_: Camera space, asset import space, retargeting mode

**Connection negotiation**:
The compatibility decision made before pose streaming begins. Negotiation compares one Maya character description with one Unreal target description. The outcome identifies blocking incompatibilities, usable differences and any bone-name mapping the target requires.
_Avoid_: Handshake validation, init handling

**Negotiation outcome**:
The complete result of connection negotiation. It states whether streaming may begin and identifies the target bone names to publish, usable differences, required bone-name mappings or blocking incompatibilities.
_Avoid_: Ready reply, validation result

**Bone-name mapping**:
The unique match between a duplicated Maya short bone name and the name Unreal generated for that bone on import. Only two suffix forms match. The complete short name must be followed by either one or more digits or `_` and exactly 32 hexadecimal digits. Within an already matched parent branch, exact-name sources reserve their required targets first. The remaining rename candidates must allow exactly one assignment of sources to required targets. Two Maya sources with the same parent and short name cannot be split between an exact target and an available suffixed target.
_Avoid_: Bone rename, fuzzy match

**Competing source**:
A second Maya bone with an equal claim to a required Unreal bone. Two sources publishing the same short name under one matched parent are indistinguishable even if a suffixed target is free. Negotiation rejects the connection and reports the exact target, parent and both Maya paths. Exact names take priority. Importer-generated suffix candidates can drive only unclaimed targets, and only if the entire parent scope admits a single assignment of sources to required targets.
_Avoid_: Duplicate bone, ambiguous rename

**Unreached bone**:
An Unreal bone below an unmatched ancestor. Negotiation never examined it because its parent could not be mapped. The report lists it separately from confirmed extra bones and makes no claim that Maya lacks it.
_Avoid_: Missing bone, extra bone

**Morph difference**:
A Morph Target name present only in the Maya character description or only in the Unreal target description. It reduces expression coverage; the selected workflow determines whether that loss is usable.
_Avoid_: Morph error, BlendShape failure

**Pose preview**:
A preview-quality view of garment contour, thickness, intersections, and basic stretch under the current Maya pose. It may include Preview Morph transfer but is not evidence of final deformation quality and excludes cloth and physics.
_Avoid_: Final preview, binding preview, deformation approval

**Driver Skeletal Mesh**:
The formally bound Skeletal Mesh that supplies its reference skeleton, source skin weights, and Morph Target library. It is either the production full-character mesh containing body, face, hair, and exactly one current outfit, or a garment-only mesh; it never aggregates several outfit variants. Within a character composition it is the Primary Driver and the only source of garment Preview data. It need not contain another part's secondary bones.
_Avoid_: Source mesh, final mesh, binding mesh

**Character composition**:
A Binding describes one character consisting of its Primary Driver and enabled Additional Parts. The meshes pose and display together in one Streaming session, with one pose per character in each Pose sample.
_Avoid_: Multi-character setup, mesh list, attachment list

**Additional Part**:
One Skeletal Mesh of the character composition beside the Primary Driver, with a display name, a Skeletal Mesh, and an enabled state. An enabled part shares the Primary Driver's Skeleton asset. Positive skin influences across every LOD and their complete ancestor chains define its required bones. The composition merges these requirements deterministically; shared names must have compatible parent paths and component-space reference poses. Unique required branches receive the same session's Maya motion independently on each part. An unused branch imposes no dependency and may not claim a required bone. A disabled part participates in neither negotiation nor display. Parts never contribute to garment resolution, weight transfer, or Preview Morph transfer.
_Avoid_: Sub-mesh, attachment, extra mesh, garment part

**Driver garment surface**:
The set of Driver LOD0 triangles that correspond to the selected Preview Static Mesh for one Preview refresh. Automatic resolution uses geometry connectivity and spatial agreement. Imported material-slot identity provides supporting evidence only. The advanced manual Driver Garment Slot Override pins the surface to named imported slots. Manual selections must pass the same geometry coverage and alignment checks. The surface can span several sections and disconnected pieces. It retains the original source-vertex correspondence and never persists as an asset.
_Avoid_: Garment section, source region index, resolved LOD

**Driver Garment Slot Override**:
The Binding's optional advanced list of stable imported Driver material-slot names that manually identifies the garment source when automatic resolution is ambiguous. An empty list keeps automatic resolution. Preflight fails if a name is missing, duplicated or no longer unique, or if any Driver triangle maps to no final material slot. These errors never trigger a silent return to Auto.
_Avoid_: Slot index override, section selection, source mesh picker

**Preview Static Mesh**:
The current modeling iteration of the same garment, aligned to its Driver Skeletal Mesh in reference pose, origin, units, and asset-local import space. It supplies the surface and material appearance shown in Pose preview.
_Avoid_: Target mesh, WIP mesh, preview source

**Generated Preview Skeletal Mesh**:
A non-persistent skeletal representation used only for Pose preview. It combines the Preview Static Mesh surface with the Driver Skeletal Mesh deformation data and is never a formal production asset.
_Avoid_: Preview asset, temporary asset, generated asset

**Animation preview workflow**:
The animator-facing workflow that displays evaluated Maya animation and matching BlendShapes on the formal Driver Skeletal Mesh together with every enabled Additional Part. Its target Morph library is the deduplicated union of the Primary Driver and the enabled parts, so a name only some meshes own still streams and simply drives the meshes that have it.
_Avoid_: Animation mode, Driver mode, legacy mode

**Model preview workflow**:
The modeler-facing workflow that uses the selected Maya outfit as deformation context and displays its modified surface through a Generated Preview Skeletal Mesh under the current pose. With a full-character Driver, the original Driver also remains visible behind it with the resolved garment material slots hidden, preserving body, face, hair, and other non-garment parts without extra inputs; enabled Additional Parts stay displayed beside them. Garment comparison can instead display the original outfit while hiding the Generated Preview, keeping the same Streaming session and Preview readiness. With BS transmission enabled, matching live curves drive Morph Targets on the Generated Preview, the Primary Driver and every part that owns the name in either display selection.
_Avoid_: Model mode, Preview mode, static mode

**Preview revision**:
One coherent combination of the Primary Driver Skeletal Mesh, the imported Preview Static Mesh, and the Driver Garment Slot Override. A relevant change to these inputs or their imported data creates a different revision, including when Undo or Redo restores a different input state. Additional Parts belong to the character composition and do not independently change the Preview revision.
_Avoid_: Cache version, dirty state, preview snapshot

**Preview quality warning**:
A non-blocking indication that a Generated Preview Skeletal Mesh was produced but its transfer risk falls outside the range calibrated with the project's accepted garment examples; it does not identify vertices proven incorrect.
_Avoid_: Transfer error, invalid preview, skin failure

**Preview readiness**:
The condition in which the current Preview revision has a complete Generated Preview Skeletal Mesh suitable for Model preview. A Preview quality warning does not remove readiness.
_Avoid_: Cache validity, connected state, build success

**Preview refresh**:
The explicit request to generate the current Preview revision and establish its Preview readiness.
_Avoid_: Auto rebuild, reconnect refresh, preview update

**Preview Morph transfer**:
During Preview refresh, the builder projects Driver Skeletal Mesh Morph Targets onto the different topology of the Preview Static Mesh for preview only. If the corresponding local surface is absent, the builder omits that Driver Morph and issues a quality warning. Maya supplies the selected outfit's BlendShape values for the generated Morph Targets. It sends no garment geometry or Morph deltas.
_Avoid_: BS streaming, runtime wrap, Maya mesh transfer

**BS transmission**:
The Model preview setting that controls whether Unreal applies the selected Maya outfit's BlendShape values to the existing Preview Morph library. Maya sends the complete BlendShape manifest and values in either setting. The switch affects neither Animation preview nor Preview Morph transfer.
_Avoid_: BS build, Morph transfer button, live Morph generation

**Accepted Preview Morph set**:
The names Unreal accepts to drive Morph Targets in Model preview. Disabling BS transmission leaves this set empty. With BS transmission enabled, the set contains the selected Maya outfit's BlendShape names that match Morph Targets on the Generated Preview Skeletal Mesh, the Primary Driver or any enabled Additional Part. Each accepted name drives only the meshes that own it. An outfit with no BlendShape names has a valid empty accepted set. With BS transmission enabled, an empty intersection fails pairing only when the manifest is non-empty.
_Avoid_: Full Morph stream, active Morph library, transferred BS list

**Bone-only comparison**:
An explicitly requested Model preview connection with BS transmission disabled. It may help isolate skinning behavior but is not valid evidence for model acceptance. It differs from an intentionally bone-driven outfit whose manifest declares zero BlendShape names while BS transmission stays enabled; that session negotiates Ready.
_Avoid_: Model preview acceptance, Morph fallback, degraded preview

**Protocol contract**:
The versioned wire-level agreement between the Maya and Unreal adapters. It defines framing, message shapes, value limits, stable error categories and connection-closing semantics.
_Avoid_: Protocol implementation, connection negotiation

**Conformance corpus**:
The canonical collection of language-neutral protocol cases that both host adapters must satisfy.
_Avoid_: Protocol fixtures, golden files

**Conformance case**:
One input and its expected protocol outcome. Cases cover successful messages and rejections, including the stable category and connection-closing semantics of each rejection.
_Avoid_: Test vector, sample payload

**Sequence follow**:
The optional Real-time Preview behavior in which Unreal evaluates the open root Level Sequence at each displayed Maya sample's frame, using its camera cuts. Playback and scrubbing originate in Maya. The two hosts must agree on the display rate. The Maya scene's cameras and viewports stay under user control.
_Avoid_: Camera mode, Sequencer streaming, timeline sync

**Replacement target**:
The original character a Binding Actor stands in for during Sequence follow. It is identified by a sequence instance and binding, or by a live level Actor. The editor excludes that character from the level view during preview.
_Avoid_: Replacement mesh, muted track

**Time control authority**:
The host that drives time. Maya drives Real-time Preview including Sequence follow. The Unreal cache clock drives Cached Playback.
_Avoid_: Time owner, master

**Time-control lease**:
The exclusive claim on a Maya connection that prevents Cached Playback and Sequence follow from starting together. Sequence follow keeps realtime sampling active. Cached Playback pauses it and retains the claim until Unreal confirms the clear.
_Avoid_: Mode flag, pause token

**Shot package**:
A versioned description of a Level Sequence's evaluated cameras at every root display frame. A directory can also include scene FBX. A connected camera update sends only the camera manifest. Frame numbers carry directly into Maya, and camera positions use the Unreal level's world space.
_Avoid_: Scene reference, camera FBX

**Shot identity**:
The stable combination of the full nested sequence instance path, camera cut section and camera binding. Reusing one camera across cuts supplies distinct shot identities. Changes to a cut's timing or camera keys change its content fingerprint while retaining its identity.
_Avoid_: Camera name, shot label, content fingerprint

**Master camera**:
The Maya camera that follows the active shot on every display frame of a shot package. At cut boundaries its keyed transform and framing jump together.
_Avoid_: Combined shot

**Checkpoint**:
A world-space point paired with its location on Unreal's output canvas at one display frame. Maya uses the same point on the master and active shot cameras to report the largest framing difference in output pixels.
_Avoid_: Locator, tracking marker, anchor

**Pose sample**:
One evaluated Maya sample with the actual source frame and scene rate, and the complete ordered world matrices and BlendShape values of each participating object. Real-time Preview carries the current set. Cached Playback records the primary character. During Sequence follow a mode revision ties the realtime sample to the current run.
_Avoid_: Frame bundle, batch, multi-frame

**Displayed sample**:
A complete Pose sample whose bones and Morph weights have been checked on every participating component in the same target-world update. This is the point at which Cached Playback can advance or the Level Sequence can follow.
_Avoid_: Receipt, network acknowledgement
