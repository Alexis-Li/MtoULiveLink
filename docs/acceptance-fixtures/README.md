# Acceptance fixture templates

Placeholder templates of the fixtures in `<fixtures>`
([testing.md](../testing.md#acceptance-fixtures)). Copy one into
`<fixtures>`, replace every `<…>` with the project's own value and point
`maya.driver` at the checkout under test. For streaming workflows, point
`maya.scripts` at the extracted Maya package's `scripts` directory, including
the `mtou_livelink/_maya_pose*.pyd` bundled with that checkout's release.

| Template | Test | Placeholders |
| --- | --- | --- |
| [production-sequence.json](production-sequence.json) | `MtoUOptIn.Editor.Sequence.ProductionSequence`, one object | `<Level>`, `<MainSequence>`, `<ShotSequence>` (the same asset when the sequence binds its characters itself), `<OtherSequenceOfTheSameAct>` (for `switch_sequence`), `<MtoUBindingAsset>`, `<SequenceCharacterBinding>` (the original character binding in the selected sequence instance), `<MayaScene.ma>`, `<CharacterRootJoint>`, `<SkinnedJoint>` (skin-cluster influences that move between the oracle frames) and `<CharacterNamespace>` |
| [workflow-reconnect.json](workflow-reconnect.json) | `MtoUOptIn.Editor.Workflow.GuiRegression` and `tools/verify_editor_restart.py` | Real Maya outfit, visibility and keyed Morph inputs, compatible and incompatible Unreal displays, moving oracle joints and dedicated evidence paths |
| [background-updates.json](background-updates.json) | Ordinary Editor background-update cadence and session exits | `<PrimarySkeletalMesh>`, `<MayaScene.ma>`, `<CharacterRootJoint>`, checkout and host paths, moving oracle bones and explicit measurement limits with their rationale |

The values that are not placeholders are the ones the last acceptance used.
`oracle_frames` must show different poses; `time_control.cache_range` is a
short capture inside the scene's animation. [testing.md](../testing.md#productionsequence)
explains every field and scenario.
