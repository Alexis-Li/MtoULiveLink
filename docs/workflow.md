# Development workflow

People and agents follow the same workflow from requirements through integration and release. It needs only this repository and `gh` run from its clone. See [AGENTS.md](../AGENTS.md) for runtime contracts and default check commands.

Issues and pull requests up to the repository's extraction (2026-10-30) live in the collection tracker, [Alexis-Li/Alexis_Script_Plugin_Package](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues). A bare issue number in an ADR or roadmap entry of that period refers to that tracker, and the changelog links those numbers to it; new work and new changelog entries use this repository's tracker.

## Design before implementation

- For a local fix or small feature that leaves interfaces and state ownership unchanged, write a short note in the task. Do not create a separate document. Describe the actual call chain, where the change belongs, which behavior it directly affects and how to verify it.
- For a cross-module feature or a change to a public interface or ownership of state or resources, use the existing issue or design record. Identify what to reuse, which modules own each responsibility, how data and state flow, how to recover from failures and what must stay compatible or behave as before. For each acceptance criterion (AC), identify the lowest test level that can verify it and any driver scenario, fixture field or test hook needed for unattended runs. Review the key design once before implementing.
- If an approach depends on an unproven host capability, identify the question that decides the approach and settle it with a minimal prototype or experiment before building further.

If a behavior can only be checked manually, revise the design so a test can observe it, or explicitly mark the check as manual and explain why. Make ordinary implementation choices without asking. The user decides changes to agreed product semantics or important trade-offs. Cite an existing design when it suffices. Write an ADR only for a new long-lived decision.

## Technical decisions and experiments

Preserve a coherent design across contributors and sessions. Another agent's confidence, habits or preferred style is not evidence to change a settled algorithm; review against agreed contracts and observable results.

- Reopen a recorded decision only with new evidence (reproducible failure, changed constraint, or measured improvement absent from its rationale) after reading its rationale and rejected alternatives.
- Scope core algorithm replacement as a separate task, not incidental cleanup; focused corrections within the existing algorithm remain ordinary bug fixes.
- Before an experiment, record baseline, fixed inputs, metrics, success criteria and an effort boundary in the Issue. Compare old and new approaches on identical inputs and environment without moving thresholds; a flawed evaluation needs independent evidence and correction before resuming.
- Select a coherent approach on evidence — do not splice competing algorithms, add preference-driven fallbacks or keep multiple implementations. Retain the current design if no replacement meets the agreed criteria.
- At the experiment boundary, record results and unresolved questions and ask the user before extending investment (applies to exploratory work, not ordinary fix retries). Keep adopted/rejected approaches in the owning Issue and lasting architectural decisions in an ADR; link them from `HANDOFF.md`.
- Use the existing host toolchain unless a demonstrated task requirement justifies the installation, deployment and compatibility costs.
- Ask the user about changes to product behavior, interaction, scope or material trade-offs in Chinese with art-pipeline terms and a recommendation; never ask the user to arbitrate code style. Continue independent work while a product decision is pending.
- For visual acceptance, supply a short Chinese guide, directly usable output and comparison images after inspecting them yourself, noting known limits and keeping production assets local unless authorized.

## Review findings and fixes

- Confirm a finding through the code path, contract or reproduction before editing. Trace other entries into the same state, including Undo, disconnect or either host when relevant. Fix it where that state is owned.
- For a returned or recurring defect, keep a regression check that distinguishes the original failure from success. Show it catching the old behavior or a controlled bad input. If this needs manual observation, record the distinguishing observation and why. A passing retry alone leaves the cause unresolved.
- Never make a failure pass by swallowing errors, deleting assertions, loosening thresholds or rewriting acceptance. Fixes that change an interface or state ownership return to the design step.
- If the same class of problem returns in a third review round, stop stacking patches: diagnose the root cause, narrow the change or redesign it. Confirmed blockers stay blocking; unrelated style or cleanup items go to follow-ups.

## Verification scope

- State briefly what behavior must be shown and the smallest check that proves it. Keep required checks; add more only for uncovered acceptance, an actual failure or evidenced regression risk. Opt-in host procedures live in [testing.md](testing.md).
- For a change of session, target or time control, interrupt the affected transition at a reachable boundary. Try the late or repeated event while the next operation is active. Check the exact reply or expected silence, the first affected output before a later update can mask it, and the next usable operation on the expected connection.
- When writing to a scene or replacing files, identify what the operation owns. Test a similar input it must leave alone. If the input can change during preparation, change it before the first write. If a write can fail partway, verify the previous state survives and retry works.
- Before a long host run, confirm the fixture actually exercises the claim (such as nonzero weights on the intended part). When correcting instructions, check the nearest case where the advice changes, such as a different preview mode or refusal code.
- Do not add tests or defensive branches (retries, compatibility layers, settings, fallbacks) without a real trigger, except targeted guards on reachable paths that could delete assets or damage a project.
- Stop when required checks pass, acceptance is covered and no blocker remains. After a fix, rerun only what it affects.

## Issue and pull request workflow

Use `gh` from this clone so GitHub resolves the repository from its remote. The issue owns requirements, scope, acceptance criteria and product decisions; the PR owns implementation diff, review findings and check results.

### `main` and development branches

- `main` holds only accepted milestones and releases; nothing is committed to it directly (except small direct edits when no development branch is active) and no task PR targets it.
- Active work lands on a development branch `dev/<topic>` (kebab-case English), branched from `main` and merged back only with user agreement on milestone acceptance or release. Check which branch is active before starting.

### From requirement to integration

1. **Define the task.** Read the issue and comments; define observable ACs (`AC-01` etc.), exclusions and dependencies, separating suggested implementation from requirements.
2. **Choose the delivery boundary.** Small wording, typo, link, formatting, rule, workflow, template or `CHANGELOG.md` edits that change no code, tests, tools, CI, packaging, version or product decision go directly on the active development branch (or `main` when none is active), never on a PR branch. Before committing directly, check `git diff --cached --name-status`, including deletions. If the staged changes exceed that exception, move them to a task branch first. All other work goes through a `feature/<topic>` or `fix/<topic>` branch cut from and targeting the active development branch, holding only that PR's change. Concurrent writers use isolated worktrees and clear file ownership.
3. **Deliver a reviewable change.** Record full base/head SHAs, target branch, resulting behavior, checks run and remaining gaps in the PR description, link it from the issue, and report the PR as **待审核**; the implementer stops there.
4. **Review the actual change.** The implementer verifies the affected behavior before requesting review, including after each fix. An independent reviewer reviews the change, confirms the fixes and publishes the review conclusion. Inspect the full diff at the named commits, callers, acceptance, compatibility, failure paths and unrelated changes. Publish one conclusion comment per review round with full base/head SHAs, scope, conclusion, check results and each blocker's trigger, smallest reproduction and completion condition.
5. **Integrate the reviewed result.** Every merge requires a published review of the exact PR head SHA (user merge authorization does not replace it). Recheck head/target drift, run affected checks and merge with `gh pr merge --match-head-commit <reviewed-head>`. After merge, run `git fetch --prune origin` and remove the clean merged local worktree and head branch (leaving dirty/unmerged or active-session worktrees alone). Record the resulting development-branch SHA, PR, covered ACs and pending acceptance in the issue's progress comment; do not add a separate post-merge SHA comment to the PR.
6. **Complete the issue.** Close once agreed acceptance is covered, blockers are resolved and delivery is on the development branch. Consolidate comments into one status comment marked `已关闭` containing final review, integration SHA and acceptance results; do not add a separate closing comment.

Commit, push, PR creation, merge, tracker updates, closure and comment deletion follow the task's authorization. Report the exact state reached: implemented, reviewed, integrated, host-verified or released.

### Review baselines and integration checks

- Approval covers the stated scope and full base..head SHA range; uncommitted work is not a reviewed commit. For uncommitted work, provide a reproducible diff including all relevant untracked inputs, and record the comparison base and working-tree snapshot reviewed. Later changes or target drift/conflict resolutions require incremental review and affected tests.
- Distinguish executed checks, inspected historical results and source-based inference. GitHub CI runs `tools/validate_project.py`, tool tests and system-Python Maya tests; Maya host tests, Unreal builds/Automation and host acceptance need their own evidence.
- Allocate `R-001` finding IDs across the issue and keep each ID through fixes and re-review. Claimed fixes stay **已修复，待复验** until independently rechecked. Classify open work as **已确认缺陷**, **待验证风险**, **验收缺口** or **后续候选** with completion condition and next actor.
- GitHub disallows self-approval; when publishing from the author's account, record the review as a comment (which still does not make it independent).
- Use `Refs #<issue>` in PR descriptions rather than closing keywords, so closing waits for acceptance and comment consolidation.

### Current decisions, comments and status reports

Write documents, issues and comments as current facts, without change notes for removed content. Rewrite outdated decisions in place once the user agrees. Each kind of content has one owner (the reading map in [AGENTS.md](../AGENTS.md)); update the owning document in the same change when code makes it untrue.

| Surface | Content |
| --- | --- |
| Issue body | Requirements, acceptance criteria, dependencies and agreed scope |
| PR description / review | Change range, delivery, code findings and checks |
| Ordinary issue comments | New progress, review, acceptance facts and integration result |
| Status comment (tidying / closure) | Consolidated current state, useful evidence and next actions |
| Project documentation | Current usage, contracts, architecture, roadmap and changelog |

- Edit one's own outdated comments in place; end every new issue comment with a 1–3 line `**当前状态**：…` footer stating the whole issue's status and next actor. Delete earlier comments that a newer progress, review or status comment fully supersedes (by exact comment ID after preserving anything still needed and updating links). Keep a PR's description, final merged-head review and comments still in force.
- **Status comments** (produced only when tidying on request or closing an issue) are generated and validated with `tools/issue_report.py` (which enforces the `<!-- issue-status:v1 issue=<n> -->` marker, required sections, status values, ISO date and portable-path rules):

```powershell
python tools/issue_report.py template --issue 65 --output "$scratch/issue-65-status.md"
python tools/issue_report.py check "$scratch/issue-65-status.md" --json
```

**Publishing safely**

Use repository-relative paths or placeholders (`<Maya2024>`, `<Project.uproject>`, `<scratch>`) in all issue/PR bodies, reviews and comments. Never include local drive paths, user directories or secrets.

Serialize writes per issue. Before writing, paginate through all comments. Match the status marker and edit by exact numeric comment ID. Never use `--edit-last` on a shared account.

- To create a comment, use `gh issue comment <n> --body-file <draft.md>`.
- Before editing, verify `issue_url`, ownership, body, marker and `updated_at`. Apply the edit with `gh api --method PATCH repos/{owner}/{repo}/issues/comments/<id> --input <payload.json>` and re-read the comment after writing.

**Closure / tidying**

1. Inventory comments, evidence and scratch files.
2. Move lasting knowledge to the appropriate ADR, README or other maintained documentation.
3. Save and verify a single validated status comment. Use `已关闭` on closure.
4. Publish the maintained evidence within the task's authorization. Verify its links before deleting source comments. If publication is unavailable, retain the comments that depend on it and report what remains.
5. Delete superseded comments by exact ID and clean up task-owned scratch files. Preserve `<fixtures>` and keep the templates in `docs/acceptance-fixtures/` current.
6. Paginate through the comments to verify that one status comment remains. For closure, close the issue without posting a separate comment.

**Tracker navigation**

Use `gh issue view <n> --comments`, `gh pr view <n> --comments`, `gh pr diff <n>` and `gh issue list --state open` to inspect the tracker. Use `--body-file` for multiline text. When authorized, run `gh issue edit <n> --add-assignee @me` before tracker writes.

## Local builds for Topia

Use this Windows helper when a project uses a shared, customized Topia engine whose settings must stay unchanged. Topia builds are local to that project and excluded from release packaging.

Install the plugin source under `Plugins/MtoULiveLink` in the project and close the editor using it. On a machine with the engine's C++ build tools, run [`build_mtou_topia_gui.cmd`](../tools/build_mtou_topia_gui.cmd), select the `.uproject` and Topia's `Engine/Binaries/Win64/UnrealEditor.exe`, then confirm the destination. The helper builds in a temporary project, checks the engine build ID and installs the DLLs, symbols and module manifest in the plugin's `Binaries/Win64`. Engine and project source and settings stay unchanged.

For command-line use, [`build_mtou_topia.ps1`](../tools/build_mtou_topia.ps1) takes `-EngineRoot` (the directory containing `Engine`) and `-ProjectFile` (the `.uproject`). It checks inputs by default. Add `-Apply` to build and install.

## Versions, changelog and release

- **Versions**: the product version (Maya `__version__`, Unreal `VersionName` and `Version`) changes only in the release change via `python tools/version.py <version> --apply`; other PRs never change it. The protocol version changes with the wire contract; the PR that changes it adds an `Upgrade notes` entry under `## Unreleased` instead of bumping the product version.
- **Changelog**: write `CHANGELOG.md` for users upgrading. Every PR with a user-visible change adds its entry under `## Unreleased`; the release change only renames that heading to the version and date. Group entries under `### Upgrade notes`, `### Added`, `### Changed`, `### Fixed` and `### Removed` (in that order, omitting empty groups). Upgrade notes state required user actions (update both hosts, reinstall, redo a setting, replace a removed control). Keep each entry 1–2 lines in panel terms ending with its issue, leaving out implementation, review IDs, tests, tooling and prototypes. When rewriting a released version, preserve what it shipped and add nothing it did not ship:

```markdown
- Long root and outfit names no longer widen the Maya panel; the full name is in the tooltip. (#71)
```

- **Maya sampler**: from a Visual Studio 2022 x64 Native Tools Command Prompt, run `python tools/build_maya_sampler.py --maya "<Maya2024>" --stage "<scratch>"` with the Maya 2024 SDK and its Python 3.10 and Qt development files. Commit the sampler source and build script before preparing a release so the build can verify both inputs against the source commit.
- **Unreal and paired archives**: use the stock Windows installation of UE 5.7.4 (CL 51494982) and its C++ build tools. Set `--ue-root` to the folder containing `Engine`. A dry run or Maya-only package needs no Unreal installation.

  ```text
  python tools/package.py --maya-native-stage "<scratch>" --ue-root "<UE5.7.4>" --apply
  ```

  This builds the Win64 Development Editor plugin and writes `MtoULiveLink-<version>.zip` (Maya) and `MtoULiveLink-<version>-UE<engine>.zip` (Unreal, including source) to `releases/`. Before publishing, install both archives and connect Maya to a Blueprint-only project without compiling the plugin. Release tags use `v<version>`. A collection updates its pin only to a published, reviewed commit.
