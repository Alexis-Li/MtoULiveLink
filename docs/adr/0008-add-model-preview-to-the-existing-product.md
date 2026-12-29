# Select Animation or Model preview within one product and binding

Animation and Model preview share the MtoU_LiveLink product, Binding, and
connection machinery instead of requiring separate plugins. Animation displays
the Primary Driver and enabled Additional Parts. Model displays a generated
garment with the remaining character, preserving body, face, hair, and parts.
Garment comparison may select the original garment without changing workflows.

Maya selects the workflow during versioned connection negotiation.
This choice determines target compatibility and display behavior. It is
part of the protocol contract and cannot be treated as optional diagnostic
metadata. Only Model requires the current Preview revision to be
ready. Both components must come from the same release.
The active protocol version, message fields, and rejection cases are maintained
in the [wire protocol](../../protocol/README.md) and its corpus, not duplicated here.
Morph acceptance is defined by [ADR 0011](0011-activate-only-current-outfit-morphs.md).

The product runs one streaming session over localhost. Animation may stream
the primary character and one independently paired skeletal object. Each has
its own Binding Actor and receives poses as defined in
[ADR 0016](0016-apply-complete-world-matrix-pose-groups.md).
Model and Cached Playback keep a single character. Additional Parts remain components
of one character sharing a Skeleton asset. Independent props and targets with
different skeletons must go through pairing and cannot be classified as parts.

Historical full-character display and material-slot design notes are preserved
in Git history. For current module ownership, see
[architecture](../architecture.md).
Generated mesh ownership and garment comparison invariants are defined by
[ADR 0001](0001-keep-preview-meshes-transient.md).
