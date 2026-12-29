# Project Driver Morph Targets during preview refresh

Model preview implements `传递 BS` by projecting the Driver Skeletal Mesh Morph
Target library onto Preview Static Mesh topology during explicit Preview
refresh. The builder computes a reusable Driver-surface triangle and barycentric
mapping, applies Driver Morph deltas to produce Preview-topology morph meshes,
and writes them to the transient Generated Preview Skeletal Mesh through stock
Unreal 5.7.4 public APIs. Maya then streams only BlendShape names and values.
MtoU_LiveLink does not stream garment vertices each frame or add a runtime
surface-wrap/deformer path for V1.

Preview Morph transfer is part of the Model preview acceptance contract.
Refresh runs before Maya supplies curve names for the selected outfit, so it
checks the complete Driver Morph Target library. It projects every Morph whose
affected surface exists on the Preview.

All non-empty Driver Morph projections must succeed. If a projection or
generated Morph build fails, refresh sets the Preview status to `Error`,
discards the partial Generated Preview Skeletal Mesh and restores the bound
Driver for inspection. Model preview remains unavailable.
Connection-time acceptance,
including intentionally empty manifests and bone-only diagnostics, is defined
solely by [ADR 0011](0011-activate-only-current-outfit-morphs.md).

If a Driver Morph affects a local surface absent from the Preview Static
Mesh, no Preview vertex can carry that deformation. Refresh omits that name
from the Generated Preview Morph library and completes with a quality warning.
Omission from the generated mesh does not remove a name
owned by the Primary Driver or an enabled Additional Part from the negotiated
display library. Malformed source Morphs and failures while writing
any non-empty projected Morph remain transactional errors.
