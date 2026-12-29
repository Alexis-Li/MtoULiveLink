# Capture the complete Maya skeleton and project required Unreal bones

Maya capture freezes every joint below the selected root and the intermediate
transforms connecting joints. It excludes branches without joints.
Unreal combines the bones with positive skin influences across all LODs of
all enabled meshes and includes their complete ancestor chains. The Primary
need not contain other parts' secondary branches. Non-required exported
branches do not block connection.

Each required bone must map uniquely under an already mapped parent using
the existing exact/numeric/hash rules. Within each parent scope, exact-name
sources reserve their targets first. The remaining import rename candidates
must yield exactly one assignment of sources to required targets. Neither
sibling capture order nor a longer prefix can break a tie.

Two Maya siblings with the same published short name are ambiguous even if
a suffixed target is free. A rename candidate cannot take a target reserved
by an exact-name source. Equal claims reject the connection and identify the
target, its parent and the competing Maya paths.

The wire snapshot and cached frames remain complete. Unreal freezes a
source-index projection, target reference pose and target hierarchy for the
session. [ADR 0016](0016-apply-complete-world-matrix-pose-groups.md) carries
that projection into world-matrix conversion and direct evaluation against each
display mesh and its current LOD. The Generated Preview
retains the Primary reference skeleton and uses only Primary garment data.
The original Driver can therefore continue following that Generated Preview.
Composition edits and reimports terminate the session before mappings or cached
frames can be reused. A change to the visible Maya outfit set ends the current
session and follows the reconnection rules in
[ADR 0002](0002-end-streaming-when-preview-inputs-change.md).

Complete skeletons can include auxiliary joints with tiny non-zero scales
(such as pupil joints at `1e-12`). These nodes remain in the hierarchy. Pose
validation checks the required inverses and preserves tiny axes during
decomposition. For the distinction between dropping a realtime sample and
ending a session, see the [pose validation rules](../../protocol/README.md#validation-order).
