# Acceptance fixture templates

Copy a template to [the shared fixture directory](../testing.md#acceptance-fixtures).
Replace placeholders with local values. Use the agreed frames and tolerances
and a fresh evidence directory for each run.

Keep `maya.driver` in the checkout under test. For streaming, set `maya.scripts`
to the `scripts` directory of the extracted [Maya build](../../maya/MtoULiveLink/native/README.md)
with its native sampler. The offline camera round trip uses the checkout's
scripts directly.

| Template | Test | Placeholders |
| --- | --- | --- |
| [shot-package.json](shot-package.json) | [ShotPackage.RoundTrip](../testing.md#shotpackageroundtrip) | Maya standalone paths. Production mode also needs a map, candidate root sequences and visible geometry labels. |
| [world-alignment.json](world-alignment.json) | [WorldAlignment](../testing.md#worldalignment) | Original character binding, root bone, Maya scene, joint paths and corresponding frame pairs |
| [production-sequence.json](production-sequence.json) | `MtoUOptIn.Editor.Sequence.ProductionSequence`, one object | Level, sequences, character bindings and Maya inputs listed below |
| [workflow-reconnect.json](workflow-reconnect.json) | `MtoUOptIn.Editor.Workflow.GuiRegression` and `tools/verify_editor_restart.py` | Real Maya outfit, visibility and keyed Morph inputs, compatible and incompatible Unreal displays, moving oracle joints and dedicated evidence paths |
| [background-updates.json](background-updates.json) | Ordinary Editor background-update cadence and session exits | `<PrimarySkeletalMesh>`, `<MayaScene.ma>`, `<CharacterRootJoint>`, checkout and host paths, moving oracle bones and explicit measurement limits with their rationale |

For [ProductionSequence](../testing.md#productionsequence), fill in the following
groups of placeholders.

- Use `<Level>` and `<MainSequence>` for the level and root sequence.
  Set `<ShotSequence>` to the same asset if the root binds its characters
  itself. Supply `<OtherSequenceOfTheSameAct>` for `switch_sequence`.
- Set `<MtoUBindingAsset>` and identify the original character binding in
  the selected sequence instance with `<SequenceCharacterBinding>`.
- Supply `<MayaScene.ma>`, `<CharacterRootJoint>` and `<CharacterNamespace>`.
  For `<SkinnedJoint>`, choose skin-cluster influences that move between
  the oracle frames.

Choose `oracle_frames` with different poses and a short `time_control.cache_range`
inside the animation. Include both sides of camera cuts in `camera_frames`.
