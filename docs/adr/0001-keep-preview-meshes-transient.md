# Keep generated previews transient, actor-owned, and explicitly refreshed

Generated meshes are disposable views of modeling iterations. They must never
become production dependencies, so normal Pose preview must not create a
Content Browser asset or `.uasset`. MtoU_LiveLink provides no save or export
path for Generated Preview Skeletal Meshes and does not fall back to hidden
temporary assets. A host that cannot build, render, retain, and safely discard the mesh in memory is
unsupported rather than weakening this boundary.

The Binding asset stores Preview inputs and settings. Each placed Binding
Actor owns readiness, diagnostics, the refresh action, and the generated mesh.
Disposable state therefore shares the displaying actor's world and lifetime.
Only an explicit **Refresh Preview** request generates the current revision.
Synchronous editor mesh generation may outlast connection negotiation.
Placement, level loading, reimport and connection may invalidate or report
readiness but never trigger generation.

A dirty revision releases the previous generated mesh and hides the preview.
A failed refresh discards stale or partial results, keeps Error readiness, and
restores the Driver for inspection. Displaying the Driver does not establish
Model readiness. A disconnected actor may retain an unchanged generated mesh
in reference pose for reuse. A new revision, actor destruction, world unload,
or editor shutdown ends that lifetime. Session invalidation is defined in
[ADR 0002](0002-end-streaming-when-preview-inputs-change.md).

Garment comparison changes only which garment is displayed. Both selections
must receive the same negotiated pose and accepted Morph values, retain the
body and enabled Additional Parts, and preserve readiness and the session.
Invalidation releases the generated mesh in either selection. Display and pose
evaluation details and the original visual acceptance notes are preserved in
Git history and the owning issue (#51 in the collection tracker).
