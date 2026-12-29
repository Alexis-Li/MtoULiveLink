# Documentation index

## User manuals

- [README.md](../README.md) / [README_CN.md](../README_CN.md) — First-time installation, workflows, troubleshooting and limits in English and Chinese.
- [CHANGELOG.md](../CHANGELOG.md) — User-visible version history and upgrade notes.

## Development and rules

- [AGENTS.md](../AGENTS.md) — Repository rules, reading map, host contracts, handoff rules, and default check commands.
- [CONTEXT.md](../CONTEXT.md) — Canonical product terminology and exact definitions.
- [architecture.md](architecture.md) — Module map, code entry points, and state ownership across Maya and Unreal.
- [roadmap.md](roadmap.md) — Released features, known limits, [post-release maintenance](roadmap.md#发布后维护) and future candidates.
- [workflow.md](workflow.md) — Design, experiments, review, Issue/PR lifecycle, [local Topia builds](workflow.md#local-builds-for-topia), versioning, changelog, and release rules.
- [testing.md](testing.md) — Opt-in host tests, GUI acceptance procedures, performance baselines, and iteration rules.
- [Maya sampler](../maya/MtoULiveLink/native/README.md) — Build and package the native Maya 2024 component from source.
- [acceptance-fixtures/README.md](acceptance-fixtures/README.md) — Templates with placeholders for opt-in production acceptance fixtures.

## Protocol contract

- [protocol/README.md](../protocol/README.md) — Authoritative Maya ↔ Unreal wire protocol specification and compatibility rules.
- [protocol/conformance.json](../protocol/conformance.json) — Shared cross-host conformance corpus.
- [Pose matrix reference](../protocol/pose_matrix_reference/README.md) — Maya reference samples and comparison tolerances.

## Architecture Decision Records (ADRs)

| ADR | Decision | File |
| --- | --- | --- |
| 0001 | Keep generated previews transient, actor-owned, and explicitly refreshed | [0001](adr/0001-keep-preview-meshes-transient.md) |
| 0002 | End streaming when preview inputs change | [0002](adr/0002-end-streaming-when-preview-inputs-change.md) |
| 0006 | Use only public mesh-processing APIs in Unreal 5.7.4 | [0006](adr/0006-use-only-public-mesh-processing-apis.md) |
| 0008 | Select Animation or Model preview within one product and binding | [0008](adr/0008-add-model-preview-to-the-existing-product.md) |
| 0010 | Project Driver Morph Targets during preview refresh | [0010](adr/0010-project-driver-morphs-during-preview-refresh.md) |
| 0011 | Activate only Morphs accepted for the current outfit | [0011](adr/0011-activate-only-current-outfit-morphs.md) |
| 0012 | Capture the complete Maya skeleton and project required Unreal bones | [0012](adr/0012-preserve-the-complete-skeleton-for-every-garment.md) |
| 0013 | Upload caches before identity-scoped local replay | [0013](adr/0013-upload-the-cache-before-local-replay.md) |
| 0014 | Follow displayed Maya samples in the open Level Sequence | [0014](adr/0014-one-time-authority-and-staged-pose-groups.md) |
| 0015 | GPL notices and section 7 terms, without a license gate | [0015](adr/0015-gpl-notices-without-a-license-gate.md) |
| 0016 | Send world matrices and publish one complete display update | [0016](adr/0016-apply-complete-world-matrix-pose-groups.md) |
