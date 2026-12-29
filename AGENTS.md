# MtoULiveLink development rules

This independent repository owns MtoU Live Link: a Maya component and an Unreal Editor plugin that install separately and release together. It can be cloned alone or mounted as a submodule in a collection. Run Git and `gh` here for product work; the parent owns only its registration and pinned commit. Do not change sibling projects.

## Reading map

Read an existing `HANDOFF.md` first and reconcile it with Git, then read `CONTEXT.md` and the workflow sections relevant to the task. Load only what is needed; do not routinely reread all ADRs.

| Question | Owner |
| --- | --- |
| Full documentation catalog and ADR index | [docs/README.md](docs/README.md) |
| Terms and their exact meaning | [CONTEXT.md](CONTEXT.md) |
| Current modules, state ownership and code entry points | [docs/architecture.md](docs/architecture.md) |
| Current product scope, constraints and future candidates | [docs/roadmap.md](docs/roadmap.md) |
| Task requirements and acceptance | The task Issue and its comments |
| Cross-host messages and compatibility | [protocol/README.md](protocol/README.md) |
| Design, review, experiments, Issue/PR, versioning and release | [docs/workflow.md](docs/workflow.md) |
| Opt-in host tests, GUI acceptance and iteration rules | [docs/testing.md](docs/testing.md) |
| Rationale for a relevant architectural decision | The linked `docs/adr/` entry |

Read the affected code before editing. `docs/architecture.md` is a map, not a second source of protocol definitions or task requirements; update it when module responsibilities or state ownership change.

## Contracts and layout

- `maya/MtoULiveLink/` contains the Maya scripts, installer, [native sampler](maya/MtoULiveLink/native/README.md) and tests. `unreal/MtoULiveLink/` contains the Unreal plugin and Automation tests. The hosts exchange live messages and offline shot packages as defined in [the protocol](protocol/README.md). Neither loads the other's files. Keep the repository's protocol corpus, docs, test suites and development tools out of the runtime. The Maya archive includes sampler rebuild inputs under `source/`.
- **Maya**: `MtoULiveLink.py` is the user-run entry; internals use snake_case modules with one `__version__`. Use Maya's bundled Python/Qt and guard version-specific APIs. Repeated launches must not duplicate windows or callbacks. Closing removes transient nodes, callbacks, scriptJobs and UI. Preserve imported cameras, geometry and display layers. Importing modules runs no Maya commands. Maya 2024 is the dev/verification baseline. `install.mel` handles Maya ignoring a `.mod` path with non-ASCII characters.
- **Unreal**: runtime behavior lives in the runtime module and editor-only behavior in the editor module; public headers expose intentional APIs only. Declare plugin/module dependencies in `.uplugin` and `.Build.cs`.
- **Safety and legal**: modify user scenes/assets only as documented. Never check in caches, `Binaries/`, `Intermediate/`, `Saved/`, `DerivedDataCache/`, `.vs/`, generated IDE projects, archives or production assets. Keep `LICENSE` (GPL), `NOTICE` and the legal header in every shipped source file ([ADR 0015](docs/adr/0015-gpl-notices-without-a-license-gate.md)), add no license gate, and assess third-party reuse separately.

## Session handoff

Keep work resumable at all times from the repository and `HANDOFF.md`:

- Keep `HANDOFF.md` in each worktree root (gitignored; lasting knowledge still goes to the Issue, `docs/roadmap.md` or an ADR).
- Update it at every checkpoint without being asked (step finished and verified, decision made, approach ruled out, or before long runs like a full suite, benchmark, subagent or review round) and commit verified work to the branch allowed by [docs/workflow.md](docs/workflow.md) so it points at a commit. List any uncommitted files with their state.
- Write in Chinese, rewritten in place (never appended), holding only what a fresh session cannot look up in Git, Issues or docs (use pointers, not copies). Exclude merged history, code/protocol descriptions, workflow lessons, secrets and machine paths.
- Sections: `任务` (goal, Issue, branch, last commit SHA, date), `已完成` (unrecorded progress/verification), `进行中` (always present; `无` when idle), `下一步` (concrete ordered actions), `关键决定` (with reasons) and `未验证` (remaining checks including host acceptance); omit other empty sections. Keep within ~40 lines in flight and ~15 lines when idle.
- Record only facts this session observed or verified itself; verify or omit claims from earlier notes or subagents.
- On start, read `HANDOFF.md` first, reconcile with `git status` and recent commits (repository wins), and resume directly from `下一步` in the current session. On delivery, cut it down to branch, last commit and `下一步`.

## Documentation and delivery

- Keep `README.md` and `README_CN.md` aligned for first-time users (no implementation, test counts or dev narratives). Write docs, issues and comments as current state; each kind of content has one owner (reading map) and changes that make a doc untrue update it in the same change.
- `main` holds only accepted milestones and releases; task PRs never target it. Work lands on the active `dev/<topic>` branch (cut from `main` when none is); merging into `main` requires user agreement.
- Follow [docs/workflow.md](docs/workflow.md) for Issue/PR rules, reviews, status comments (`tools/issue_report.py`), versioning, `CHANGELOG.md` and releases. Never publish machine-specific paths, credentials or private assets (use `<Maya2024>`, `<Project.uproject>`, `<scratch>`). Report exact state: implemented, reviewed, merged, host-verified or released.
- Keep local acceptance work in the ignored `.tmp/mtou/` directory at this repository's root. Keep task output in `scratch/<task>/` and remove it after verification. Protect shared inputs, the test project and retained evidence. Follow the [local layout and retention rules](docs/testing.md#acceptance-fixtures).

## Checks

Run commands from the repository root (`<mayapy>` = Maya 2024 `bin/mayapy.exe`; `<project>` = UE 5.7 project loading `unreal/`). Run suites for touched hosts, or both hosts when protocol, shared fixtures or cross-host behavior changes.

| Scope | Command |
| --- | --- |
| Maya, pure Python | `python -m unittest discover -s maya/MtoULiveLink/tests -p "test_*.py"` |
| Maya, host | [Set `MTOU_MAYA_SCRIPTS` to the packaged scripts](docs/testing.md#mayapy-and-peers), then run `<mayapy> -m unittest discover -s maya/MtoULiveLink/tests -p maya_host_tests.py` |
| Protocol corpus | `python protocol/generate_unreal_corpus.py --check` (when `protocol/` or the corpus changes) |
| Unreal | Build stock UE 5.7.4, then `UnrealEditor-Cmd <project> -ExecCmds="Automation RunTests MtoULiveLink; Quit" -unattended -nopause -nosplash -NullRHI -ReportExportPath=<scratch>`. Omit the startup map. The GUI fixture's `/Engine/Maps/Entry` prevents Geometry Script from creating test meshes. |
| Project files | `python tools/validate_project.py` and `python -m unittest discover -s tests` (tools, versions, protocol, CI or repository layout) |

Opt-in host tests (`MtoUOptIn.*`, `maya_gui_window_check.py`, etc.), preference templates, dedicated test ports and iteration rules live in [docs/testing.md](docs/testing.md). Run only the opt-in checks a task affects.
