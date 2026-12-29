# Acceptance fixture templates

Copy a template to [the shared fixture directory](../testing.md#acceptance-fixtures).
Replace placeholders with local values. Use the agreed frames and tolerances
and a fresh evidence directory for each run. Keep `maya.driver`
in the checkout under test. For streaming, set `maya.scripts` to the extracted
[Maya build](../../maya/MtoULiveLink/native/README.md) including its native sampler.
The offline camera round trip uses the checkout's scripts directly.

| Template | Test | Placeholders |
| --- | --- | --- |
| [shot-package.json](shot-package.json) | [ShotPackage.RoundTrip](../testing.md#shotpackageroundtrip) | Maya standalone paths. Production mode also needs a map, candidate root sequences and visible geometry labels. |
| [world-alignment.json](world-alignment.json) | [WorldAlignment](../testing.md#worldalignment) | Original character binding, root bone, Maya scene, joint paths and corresponding frame pairs |
| [production-sequence.json](production-sequence.json) | `MtoUOptIn.Editor.Sequence.ProductionSequence`, one object | `<Level>`, `<MainSequence>`, `<ShotSequence>` (the same asset when the sequence binds its characters itself), `<OtherSequenceOfTheSameAct>` (for `switch_sequence`), `<MtoUBindingAsset>`, `<SequenceCharacterBinding>` (the original character binding in the selected sequence instance), `<MayaScene.ma>`, `<CharacterRootJoint>`, `<SkinnedJoint>` (skin-cluster influences that move between the oracle frames) and `<CharacterNamespace>` |
| [workflow-reconnect.json](workflow-reconnect.json) | `MtoUOptIn.Editor.Workflow.GuiRegression` and `tools/verify_editor_restart.py` | Real Maya outfit, visibility and keyed Morph inputs, compatible and incompatible Unreal displays, moving oracle joints and dedicated evidence paths |
| [background-updates.json](background-updates.json) | Ordinary Editor background-update cadence and session exits | `<PrimarySkeletalMesh>`, `<MayaScene.ma>`, `<CharacterRootJoint>`, checkout and host paths, moving oracle bones and explicit measurement limits with their rationale |

For [ProductionSequence](../testing.md#productionsequence), choose
`oracle_frames` with different poses and a short `time_control.cache_range`
inside the animation. Include both sides of camera cuts in `camera_frames`.
