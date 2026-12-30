# Opt-in test procedure

The default checks and their commands are in [AGENTS.md](../AGENTS.md). This document covers the opt-in tests, host checks and iteration rules that the default run leaves out. [workflow.md](workflow.md) defines how much verification a change needs.

Maya 2024 is the supported Maya host and the development/verification baseline. The commands and fixtures use these paths.

| Placeholder | Location |
| --- | --- |
| `<Maya2024>` | Maya 2024 installation |
| `<project>` | Stock UE 5.7.4 project loading `unreal/` |
| `<scratch>` | Task scratch directory |
| `<fixtures>` | Shared acceptance fixtures |
| `<evidence>` | Run-record directory named by a Maya GUI fixture |

## Unreal acceptance scope

Use stock UE 5.7.4 as the acceptance baseline for MtoU. Use production scenes to verify the required workflows under real working conditions. Custom engine extensions and game-specific behavior are outside the release criteria unless the task explicitly requires them.

When a project dependency is missing, record the original test result and which MtoU behaviors were observed. If the dependency prevents a required check, mark that check as unverified. For example, switching sequences and restoring a character can be verified even when a game's dialogue event fails to load. That failure remains in the test report.

## General and iteration rules

- Run only the opt-in checks a task affects. A test started without its required arguments fails and names them. Report any missing prerequisite (real Maya, fixture, preference template) as missing; never substitute a stand-in (such as an empty preference directory) or skip and claim a pass.
- For any change to how Unreal updates the viewport or displayed poses, run the affected workflow at least once with Maya in front and a visible, rendering Unreal Editor in the background, without `-unattended`. Record the observed updates and recovery after disconnect. See [Ordinary Editor background updates](#ordinary-editor-background-updates).
- Apply the [Real-time Preview performance](#real-time-preview-performance) gate from #45 on the C04 reference setup. Check both Maya sends and Unreal pose applications during motion and after the pose settles.
- The Maya GUI tests (`MtoUOptIn.Editor.Sequence.ProductionSequence`, `MtoUOptIn.Editor.Sequence.WorldAlignment`, `MtoUOptIn.Editor.Workflow.GuiRegression`) fail on any unexpected Maya dialog. Record visible modal dialogs and message boxes once per appearance. Only MtoU diagnostic notifications with an acceptance button are acknowledged automatically. Leave native recovery dialogs and destructive confirmations untouched. Add a new expected dialog to the stage's list rather than skipping it.
- Give Maya GUI tests `maya.app_dir_template` (never a reused `maya.app_dir`) and compare throughput only between runs with the same `pluginPrefs.mel` SHA-256 recorded in the test log.
- After changing window or panel lifecycle, run `maya_gui_window_check.py` twice: default quit and `--quit title-bar`.
- A test editor running beside a person's own uses `-MtoULiveLinkPort=<n>` so it never takes 54321; the Maya GUI tests forward it to Maya, and any other Maya gets the same port via `MTOU_LIVELINK_PORT`.
- After a failure, rerun only the failing Unreal test (for example `Automation RunTests MtoULiveLink.Sequence.ObjectSet`) or Python module, then rerun each affected default suite once the change stabilizes.
- Inspect new Unreal warnings; declare intentional test warnings with `AddExpectedMessagePlain` so only unexpected warnings appear in the report.
- Wait on the reply or state a test needs rather than a fixed read timeout per step; only a protocol window under test may set the duration.

## Opt-in tests

`MtoUOptIn.*` tests are excluded from the default run because they need a real Maya process, a rendering editor, a separate fixture, saved production assets or a long measurement. Use `Automation RunTests <name>` with the fixture arguments and rendering mode specified below. Omit `-NullRHI` for tests that inspect rendered views.

| Test | Use |
| --- | --- |
| `MtoUOptIn.Actor.CharacterPartsAsset`, `.LoadedCharacterParts`, `.LoadedCharacterPartTransactions` | Split-character composition of a production Binding, and part transactions in a saved, loaded map |
| `MtoUOptIn.Editor.Actor.LegacyBlueprintPlacement` | [Absolute placement on an upgraded Binding Blueprint](#legacyblueprintplacement) |
| `MtoUOptIn.Editor.Panel.VisualRender` | Render panel images with `-MtoUPanelVisualOut=<scratch>` and rendering enabled |
| `MtoUOptIn.Editor.Panel.LayoutPersistSave`, `.LayoutPersistVerify` | [Restore the docked panel after restarting the editor](#panel-layout) |
| `MtoUOptIn.Runtime.PoseMath.MayaReference` | Compare pose conversion with the [Maya reference cases](../protocol/pose_matrix_reference/README.md) |
| `MtoUOptIn.Source.MayaCacheReconnect`, `.MayaInteractivePlayback`, `.MayaCharacterPartsHost`, `.MayaSequenceHost` | Cross-host acceptance of cache, playback, character parts and Sequence follow |
| `MtoUOptIn.Editor.Preview.MayaRefreshPeer`, `.CharacterAcceptance` | Real Maya Preview refresh and complete-character acceptance |
| `MtoUOptIn.Editor.Sequence.ProductionSequence` | [Maya-driven production sequence](#productionsequence) or [Real-time Preview performance](#real-time-preview-performance) through a real Maya GUI |
| `MtoUOptIn.Editor.ShotExport.WindowEntries` | [Both Level Sequence camera export buttons](#shotexportwindowentries) in a rendering editor |
| `MtoUOptIn.Editor.ShotPackage.RoundTrip` | [Offline camera and scene round trip through Maya 2024](#shotpackageroundtrip) |
| `MtoUOptIn.Editor.Sequence.WorldAlignment` | [Native Sequencer and live Maya world alignment](#worldalignment) with original character tracks |
| `MtoUOptIn.Editor.Workflow.GuiRegression` | Real-time, cached playback, Model/Refresh/garment comparison and Animation after Model through the same Maya GUI driver; start the editor on `/Engine/Maps/Entry` |
| `MtoUOptIn.Editor.Preview.RefreshBenchmark` | Preview refresh performance changes; `-MtoUBenchmarkCase=<case>` measures one case in a fresh process |

### Panel layout

Use two separate editor processes with the same fresh directory outside the platform user settings folder.

1. Before the first launch, write `{}` to `<scratch>/layout/EditorLayout.json` so the editor reads the isolated file at startup.
2. Run `LayoutPersistSave`. Keep both saved layout files intact.
3. Run `LayoutPersistVerify` in the second process.

Pass `-UserDir=<scratch>`, `-MtoUPanelLayoutUserDir=<scratch>`, `-EditorLayoutIni=<scratch>/EditorLayout.ini` and `"-InjectionSandbox=<user layout directory>;<scratch>/layout"` on both launches. The source is the editor's user settings directory containing `EditorLayout.json`.

### LegacyBlueprintPlacement

In an isolated project using the old plugin, save a Binding Actor Blueprint whose inherited skeletal mesh root uses absolute location, rotation and scale. Copy the still-legacy Blueprint and its dependencies to the test project. The check loads the Blueprint and verifies that all three flags move to its new placement root and that its mesh inherits the display root.

```powershell
& '<UE>/Engine/Binaries/Win64/UnrealEditor-Cmd.exe' '<Project.uproject>' '/Engine/Maps/Entry' `
  '-ExecCmds=Automation RunTests MtoUOptIn.Editor.Actor.LegacyBlueprintPlacement; Quit' `
  -unattended -nopause -nosplash -NullRHI '-MtoULiveLinkPort=<dedicated-test-port>' `
  '-MtoULegacyAbsoluteBlueprint=/Game/<folder>/<Blueprint>.<Blueprint>' `
  '-ReportExportPath=<scratch>/report'
```

### ShotExport.WindowEntries

Run this check in a rendering editor to open the actual Level Sequence editor and use both Unreal entry points. On Windows, `-RenderOffscreen` runs it without displaying the editor. Keep the rendering device enabled.

```powershell
& '<UE>/Engine/Binaries/Win64/UnrealEditor-Cmd.exe' '<Project.uproject>' `
  '-ExecCmds=Automation RunTests MtoUOptIn.Editor.ShotExport.WindowEntries; Quit' `
  -unattended -nopause -nosplash -RenderOffscreen '-MtoULiveLinkPort=<dedicated-test-port>' `
  '-ReportExportPath=<scratch>/report'
```

Pass `-MtoUShotExportScreenshot=<scratch>/shot-export.png` to save the populated export window after a successful write. Check both entry points with an existing package containing geometry. Cancel and save-as must preserve its manifest and FBX. Explicit replacement must leave no stale FBX. The default `ShotExport.Window` check exercises the same form and file output without opening native windows.

### ShotPackage.RoundTrip

Run the Unreal editor and Maya 2024 from an isolated local checkout that contains both the exporter and importer. Copy [shot-package.json](acceptance-fixtures/shot-package.json) to `<fixtures>`, fill the local Maya paths, and choose a fresh `evidence` directory for each run. Use `mode: "generated"` for the short temporary sequences. This checks landscape and square canvases, ordinary perspective with MaintainMajorAxisFOV, a constrained cropped Cine Camera, cuts between the two camera types, and animated movement and zoom at 23.976 fps.

Run a second copy with `mode: "production"`. Use a copy of the production map and list real Level Sequence assets in candidate order, with the preferred root sequence first. If the range has a genuine uncovered frame, unsupported orthographic camera or no camera cuts, the test records the rejection and tries the next registered sequence. Choose one or more uniquely labeled, visible geometry Actors in that map from the Outliner, ideally objects visible near a frame edge or a cut. Set their exact labels in `scene_actor_labels`. Keep the filled fixture, outliner labels, packages and images local. The check saves no production map or sequence.

```powershell
& '<UE>/Engine/Binaries/Win64/UnrealEditor-Cmd.exe' '<Project.uproject>' '/Engine/Maps/Entry' `
  '-ExecCmds=Automation RunTests MtoUOptIn.Editor.ShotPackage.RoundTrip; Quit' `
  -unattended -nopause -nosplash -NullRHI '-MtoULiveLinkPort=<dedicated-test-port>' `
  '-MtoUShotPackageRoundTripFixture=<fixtures>/shot-package.json' '-ReportExportPath=<scratch>/report'
```

For production, pass the fixture's `level` as the startup map in place of `/Engine/Maps/Entry`. Keep the raw editor startup log with the test evidence. A copied project may still report dependencies from the production assets.

Unreal writes packages through the same services used by the export window. Maya 2024 imports them in a fresh standalone process and evaluates every exported frame. The verifier reads Maya's actual render frustum and camera DAG matrix for the master camera and the active shot camera. Both must stay within 2 pixels of the Unreal checkpoints. The production run also exports the same selection through Unreal's native **File > Export Selected** path with the same FBX 2020 settings. The verifier imports that FBX with Maya's default FBX importer in a separate clean scene. It compares each geometry path, instance, mesh topology count and world matrix with the packaged scene result.

The run writes `maya-roundtrip.json`, `mayapy.log` and the input packages under `evidence`. The report lists the worst frame for each camera type and the production geometry comparison.

For a production visual comparison, add `visual_frames` with display-frame numbers inside the exported range. Include frames before and after a cut and the start and end of a representative zoom. Choose a frame where a selected object reaches the edge. Use `-RenderOffscreen` in place of `-NullRHI` and open `evidence/frames/index.html`. The left thumbnail uses the native Unreal sequence camera. The right uses the imported Maya master camera. The thumbnails focus on the selected geometry with simplified shading. Inspect picture placement and silhouettes within the frame. If a backface appears in only one view, keep the original pair and compare again with matching sidedness on a disposable copy. Keep the camera and geometry fixed. An empty frame cannot verify the placement of an off-screen object. Keep this evidence local.

### ProductionSequence

`MtoUOptIn.Editor.Sequence.ProductionSequence` uses a real Maya 2024 window and an open Level Sequence in a disposable copy of the production project. Copy [production-sequence.json](acceptance-fixtures/production-sequence.json). Point `maya.driver` to `maya_gui_driver.py`, `maya.scripts` to the extracted package, and `evidence` to a fresh directory. Start on the fixture's own level. Use `main_sequence` for the root, `shot_sequence` for the sequence that binds the original, and `target_binding` for its unambiguous name or GUID. The test places transient Binding Actors in the level and uses the replacement selector. Keep the original tracks, visibility and assets intact.

```powershell
& '<UE5.7>/Engine/Binaries/Win64/UnrealEditor-Cmd.exe' '<Project.uproject>' '<Level>' `
  '-ExecCmds=Automation RunTests MtoUOptIn.Editor.Sequence.ProductionSequence; Quit' `
  '-MtoUSequenceProductionFixture=<local.json>' '-MtoULiveLinkPort=<test-port>' `
  -unattended -RenderOffscreen -nopause -nosplash -nocef '-ReportExportPath=<scratch>/report'
```

Run the applicable `scenarios`. Use a separate copy of the fixture for camera edits and for the standalone measurements below.

- `sequence` compares the actual display against Maya at `oracle_frames`. Choose distinct animated poses, joints skinned by the target meshes and the correct `morph_namespace`. For added keys, avoid a whole multiple of `2 * maya.key_step` between frames. With `secondary`, set both Maya roots, both mesh specifications and two different original bindings. Both objects must share a displayed sample. `set_refusals`, `arms`, `remove_secondary`, `ue_remove_secondary` and `destroy_secondary` exercise pairing, the arm-only target, removal from each host and deletion. The arms fixture specifies `arms.chains` and `arms.unstreamed`.
- `camera` requests the current root's cameras through the Maya button. The driver also clicks **应用设置并更新相机** if the settings or redo warning requires it. Set `camera_frames` to include the frames before and after cuts and a return jump. Set `minimum_cameras` to the distinct cameras expected, at least two for the nested multi-camera case. Compare the locked cut to Maya's imported master using independent checkpoints and any in-frame oracle joints. Require both the two-pixel limit and `screen_tolerance_ndc`. After the first comparison, a 350 ms editor stall must expire the viewport's native refresh check without releasing the cut. Verify `stale_viewport_with_lock`, the original connection and the remaining cuts in the same run. With `-MtoUSequencePictures` inspect `native_`, `framing_` and `restored_` images at the same frames.
- `camera_edit` changes a camera key in memory on the disposable copy, requests an in-place update, restores the key and updates again. Check the same `import_session_*` on both hosts throughout all three updates, stable master camera and shape identities, and the return to the initial digest. Never save the map or sequence.
- `playback` runs Maya playback for `play_seconds`.
- `conflict` exercises both Unreal scrubbing and playback, verifies the reason on both sides and starts again.
- The single-character `level_replacement` scenario places a temporary character using the target mesh and selects it in the Binding Details menu. It checks that only this level actor is hidden during follow, then verifies its placement, mesh, visibility and both sequence signatures after stopping. Look for `restored_level_character` in the evidence.
- The single-character `time_control` scenario uploads the inclusive `time_control.cache_range`. Wait for both hosts to offer explicit cache exit. A direct follow request without that choice must leave the cache playable. After a manual exit, verify two ordinary poses with the Unreal playhead paused. Upload again for each host's **退出缓存并开始联动** action. Check the first displayed sample on the same connection, stop from the opposite host and verify the originals, camera lock and Maya interaction state recover.
- `disconnect`, `close_sequencer`, `switch_sequence`, `destroy_target` and `close_world` exercise release. Supply `switch_sequence` with another original sequence. Open it directly while following, check the new root on both hosts, then resume on the first root.
- `lifecycle` checks callbacks, script jobs, threads, sockets, nodes and windows across `lifecycle.cycles` connections and when closing the panel and changing Maya scenes during follow. Add `lifecycle_check` after the Unreal exit scenarios to repeat the counts. Keep `close_world` last.

For `conflict`, `time_control`, `composition_swaps`, `composition_reconnect`, `arms` and `character_space_switch`, supply distinct moving poses at the first two `oracle_frames`. Confirm that ordinary preview displays new poses without moving a paused Unreal playhead. For composition changes see the reconnection checks below.

For the ordinary editor check use a fresh fixture with `playback` and `disconnect`. Run in a dedicated process with Maya in front, the visible Unreal level viewport behind it and background throttling enabled. The explicit command runs the same steps on ordinary editor frames and exits. Use a separate run with `editor_exit` as the sole scenario to request a normal editor shutdown while the cut is locked and the selected original is excluded. Verify `following_at_quit` and `released_on_exit`, the editor's exit code and the same assets after reopening the project.

```powershell
& '<UE5.7>/Engine/Binaries/Win64/UnrealEditor.exe' '<Project.uproject>' '<Level>' `
  -windowed -nop4 -nosplash -NoSaveConfig -NoAutoSave -MtoUSequenceOrdinary `
  '-ini:EditorSettings:[/Script/UnrealEd.EditorPerformanceSettings]:bThrottleCPUWhenNotForeground=True' `
  '-MtoUSequenceProductionFixture=<local.json>' '-MtoULiveLinkPort=<test-port>' `
  '-ExecCmds=MtoU.RunOrdinarySequence' '-AbsLog=<scratch>/ordinary.log'
```

Check `progress.log`, `maya-result.json`, `ue-run.json` and the editor log. Verify that the volume of displayed samples is nonzero, Maya and root frames match, the correct cut is locked, only selected originals are excluded, and scene state, package dirty flags and camera locks recover. The ordinary run requires `unattended` and `automation` both false, `background_throttling` true and multiple distinct playback frames with the Maya process in front (`maya_foreground`) while Unreal lacks focus. Report content errors separately.

The smaller `MtoUOptIn.Source.MayaSequenceHost` test requires `-MtoUMayapy=<Maya2024>/bin/mayapy.exe`, `-MtoUMayaSequencePeer=<checkout>/maya/MtoULiveLink/tests/maya_sequence_peer.py`, `-MtoUSequenceFixture=<local.json>` and `-MtoUEvidence=<scratch>/sequence-peer`. Set `MTOU_MAYA_SCRIPTS` as described below. Use `{"fps":30,"frames":[1,5,5.5,24,3],"timeout_seconds":120}` to check both cache exits in one session. The peer raises once in the first realtime notification after a looped cache exits. Add `"inject_switch_fault":false` for the control. Run each with a fresh evidence directory.

`sequence-peer.json` records the warning and ordered messages for both requests. A cancelled first start can trigger a diagnostic retry to exercise the next paused exit on an older build. That retry always fails acceptance. The disposable child joint has a distinct offset for each follow revision, so the first displayed pose must be fresh even at the same frame. `sequence-host-report.json` records the displayed samples and first-pose checks against Maya for all bones and negotiated Morphs. This test uses Sequence callbacks. Use ProductionSequence for the real editor.

This peer also seeks the endpoints of −2 through 10 and checks that a closed sequence or rate mismatch preserves the paused frame and loop. It changes the target during the switch, starts follow from looping and paused playback on separate attempts, compares the first displayed poses and withholds a clear acknowledgement to force a timeout. The connection, cache and pose display are live. Controlled Unreal hooks supply sequence state and preflight results. Use `ProductionSequence` for actual Sequencer cuts, viewport locks and restoration of the original characters.

### WorldAlignment

Before placing or connecting a transient MtoU Binding Actor, this check reads the original bound character from a native Level Sequence player. It loads the project's original character tracks and their real objects without editing or rebinding them. Work in a local copy of the test project and keep its assets, images and measurements out of the repository.

Copy [world-alignment.json](acceptance-fixtures/world-alignment.json) locally and fill the original level, root Level Sequence, character binding name or GUID, and source Maya scene and joint paths. Replace the example frames with the fixed Maya-to-root-display-frame map for the actual animation. Use a source scene with its real references and no fixture keys or pose edits. The Maya driver opens it with script node execution disabled. The transient Binding uses the native character's Skeletal Mesh. To use an existing Binding of the same mesh, add `binding` with its asset path. If the original character has more than one skeletal component with the root bone, set `reference_component` to the exact component name. For a character bound in a subsequence, set `binding_sequence` to that asset and, if used more than once, set `sequence_instance_section_path` to the compiled subsection path within the root evaluation hierarchy.

Use a new evidence directory, a dedicated port and a rendering editor. Run this PowerShell example from the repository root.

```powershell
& '<UE5.7>/Engine/Binaries/Win64/UnrealEditor-Cmd.exe' '<Project.uproject>' /Engine/Maps/Entry `
  '-ExecCmds=Automation RunTests MtoUOptIn.Editor.Sequence.WorldAlignment; Quit' `
  '-MtoUWorldAlignmentFixture=<local-world-alignment.json>' '-MtoULiveLinkPort=<test-port>' `
  -unattended -nopause -nosplash -RenderOffscreen '-ReportExportPath=<scratch>/world-alignment-report'
```

At the one frame marked `move_binding`, the test moves and turns the Binding with Maya stopped, checks the applied pose count and reads the display again. Subsequent frames keep the moved placement. For requested `picture` frames, set one fixed camera in the fixture, or remove `camera` to use the original Sequencer camera. Compare `view-<frame>-original.png` with `view-<frame>-live.png` and, at the movement frame, `view-<frame>-moved.png`. These use the same camera and display only the measured character in each picture.

The report `world-alignment.json` keeps each original, Maya and live sample, raw world matrices and axes, Binding placement and the difference for each landmark. Compare positions directly in centimetres. Orientation checks depend on which samples are being compared.

- Both Unreal displays use the same imported skeleton, so their absolute bone orientations must match.
- For Maya and Unreal, compare changes in world rotation relative to each host's first sample to account for fixed bone-axis differences.

For the structural root regression, run the same source scene, mapped frames and landmarks against two native Unreal imports. In one, import the mesh in its bind pose and then import the animation onto that skeleton. In the other, import mesh and animation together. Use a case where the bind-to-reference correction differs between the imported root and its directly skinned descendants. Keep the mixed import's original FBX at the location Unreal records and verify the saved FBX bind differs from the default and first animation poses. Use each native sequence as the reference and keep separate evidence directories. Check the held-frame Binding move and the same position, rotation and image comparisons in both cases. Save the mixed mesh and map, then repeat the comparison from a new editor process with the saved assets.

### Full pose evidence

Set `"pose_evidence": true` in a local ProductionSequence, WorldAlignment or GuiRegression fixture. Omit the field or set it to `false` for the normal fixture workflow. Use the same Maya scene, preferences, imported assets, frame order, placement, part settings and displayed LOD for each build. Use a fresh evidence directory for every run.

Each pair of files records the sampled Maya frame and the displayed components.

- `maya-*.json` keeps the ordered source hierarchy, evaluated world matrices, original curve values and bind input. Current builds save the raw bind matrices and the corresponding archived bind-local projection.
- Alongside the JSON, current builds save the binary payloads actually sent as `.m2up` files. Separate hashes cover the full payload and the pose content across repeated frames.
- `ue-*.json` keeps the full skeleton, both transform spaces, actual Morph weights and the bones required at each LOD.

ProductionSequence offers `pose_reference_realtime` and `pose_reference_sequence` over `oracle_frames`. Include adjacent repeated frames and a return to an earlier frame.

The real-time reference invokes the ordinary sampler after each time change has finished evaluating. Each sample records the completed Maya send, Unreal's matching applied generation across all components, and the readback time. A repeated pose identifies the prior sample whose display it reuses. Set `pose_realtime_test_delay` in seconds to delay the second sample's send when checking the measurement. For an additional LOD run, set the zero-based `pose_force_lod`.

The sequence case uses normal follow notifications and checks both objects, every negotiated Morph and the native cut in the same displayed frame. Record the first stop already established on entry. An extra evaluation can change stateful rig joints. Preserve every requested repeat and return jump. The references use Binding Origin so they can be compared with the same Maya input in the archived real-time samples. Regular production scenarios retain their level-world placement.

The standalone `pose_reference_cache` scenario uses the same production Binding and Maya capture panel on an empty level. Specify the inclusive integer `pose_cache_range` and keep the saved Maya playback and animation ranges in the input record. The cache export measures the payload from completed socket writes and the actual sizes of both Maya cache files. It keeps the actual binary payload at the first, middle and last source frame and reads the displayed pose after seeking to each one.

Use `python tools/compare_pose_evidence.py <old-evidence> <new-evidence>` on complete directories. Each run must pair Maya and Unreal at the same requested frame, except for archived Unreal-led linkage with its own time mapping. Binary realtime and Sequence references also check delivery and display against the saved packet. Reusing a realtime pose retains its original packet time. A comparison of saved stops cannot detect an earlier incorrect send that the recording missed. For first-send regressions, capture every send per visit, including returns to the same frame.

For expression coverage, add `--require-active-morph character/part/0` for the first Additional Part, or use `character/primary` or `secondary/primary`. Repeat for each required component. The report's `active_morph_rows` counts matching Morph names on that visible component with absolute weights above the comparison tolerance in both runs at the same sample. A zero count fails only for a requested component. Check any specifically required curve, pose or deformation separately.

The comparison checks source hierarchy, world matrices, bind inputs and curves before calculating display errors. Archived runs supply a legacy bind-local projection. Cache checks cover installed length and the first, middle and last source frames in `maya-cache.json`, counting raw matrix matches and legacy transform matches separately. Keep unredacted exports and input hashes local.

### Real-time Preview performance

For the Maya-only synthetic benchmark, run the driver from the checkout against each revision's `scripts` directory on Maya 2024. Use the extracted package for the native sampler (1,399 bones, 108 curves, 16 warmup and 120 measured samples per case). Read `sample_total` (sampling through submission, excluding `maya_time_change` and async socket send) and `received_frames` (loopback delivery; stationary delivers the initial pose once):

```powershell
& '<Maya2024>/bin/mayapy.exe' 'maya/MtoULiveLink/tests/maya_realtime_benchmark.py' `
  --scripts '<maya-install>/scripts' --bones 1399 --curves 108 --samples 120 --warmup 16
```

**Recorded baselines (#45):**

The Maya 2024 synthetic comparison used 1,399 bones and 108 curves. The stationary run at `415e007f` skipped 119 duplicate poses.

| Pose | Revision | Mean (ms) | p95 (ms) | Loopback packets |
| --- | --- | ---: | ---: | ---: |
| Changing | `a735a3e8` | 13.735 | 15.300 | 102 |
| Changing | `415e007f` | 7.562 | 8.474 | 57 |
| Stationary | `a735a3e8` | 14.997 | 33.117 | 92 |
| Stationary | `415e007f` | 0.652 | 0.821 | 1 |

The C04 cross-host calibration on 2026-11-19 used product `5b5b188c`, Maya 2024 and stock UE 5.7.4 CL 51494982 with `-NullRHI`. It covered frames 120–400 with 10 s of motion and ≥2 s stationary. The `maya-prefs-minimal` template had `pluginPrefs.mel` SHA-256 `6aa456abf66e689a0fe584fa4344ed0d7ccb3082048088c75961276693132fa0`.

| Run | Maya sends (Hz) | Unreal pose applications (Hz) |
| --- | ---: | ---: |
| Calibration 1 | 3.823 | 3.823 |
| Calibration 2 | 3.645 | 3.743 |
| Verification | 5.171 | 5.170 |

The **2.9 Hz** floor is 80% of the lower calibration rate rounded down to 0.1 Hz. Verification passed. The editor ran at ~119.2–119.5 FPS during calibration and 119.50 FPS during verification. Stationary counts (sends / pose applications) were 0/0 in calibration and 0/0 in verification.

Checking Maya's evaluated character input took 63.4–69.4 ms of the 78.4–85.1 ms per sample through submission. It was the longest stage and the primary target for #49.

For the cross-host gate, use the same C04 production character, scene and Binding in Animation with native Maya playback over frames 120–400 on Maya 2024 and stock UE 5.7.4 (CL 51494982) with `-NullRHI`. Copy [production-sequence.json](acceptance-fixtures/production-sequence.json), set `maya.driver` and `maya.scripts`, keep `oracle_frames` at `[120, 260, 400]`, use a fresh editor on a dedicated port, a new `evidence` directory and a `maya.app_dir_template` matching the calibration `pluginPrefs.mel` SHA-256:

```powershell
& '<UE>/Engine/Binaries/Win64/UnrealEditor-Cmd.exe' '<Project.uproject>' `
  '-ExecCmds=Automation RunTests MtoUOptIn.Editor.Sequence.ProductionSequence; Quit' `
  '-TestExit=Automation Test Queue Empty' '-MtoUSequenceProductionFixture=<fixtures>/production-sequence.json' `
  -MtoURealtimePerformance -MtoURealtimePerformanceSeconds=10 '-MtoULiveLinkPort=<dedicated-test-port>' `
  -unattended -nopause -nosplash -NoSound -nocef -NullRHI '-ReportExportPath=<scratch>/report'
```

Read `<evidence>/realtime-performance.json` and `ue-run.json` after Automation passes, and apply the numeric gate (scoped to this C04 reference setup):

- Motion (`motion_start` → `motion_end`): **≥ 2.9 Hz** Maya sends (`Δmaya.metrics.sent_frames / Δmaya.seconds`) and **≥ 2.9 Hz** Unreal pose applications (`Δapply.count / Δue_seconds`).
- Stationary (`idle_start` → `idle_end`, ≥ 2 s after settle): **0** additional sends and **0** additional applications; all four snapshots share one `session_id`.
- Record editor FPS (`Δeditor_frames / Δue_seconds`) separately from send and application rates. Compute stage means as `Δaccumulated_ms / Δcount` (Maya: `mean_ms * count`; Unreal: `total_ms`) and keep sample counts.

## Ordinary Editor background updates

`tools/background_updates_acceptance.py` runs a rendered `UnrealEditor.exe` and real Maya GUI in a disposable stock UE 5.7.4 host. Enable `PythonScriptPlugin` for the launcher and Unreal's `LiveLink` for the preset isolation step. Keep copies of fixture assets separate from production projects and point `AdditionalPluginDirectories` at `unreal/`. Use the paired Maya archive's extracted `scripts` for `maya.scripts`.

Copy [background-updates.json](acceptance-fixtures/background-updates.json) to `<fixtures>` and fill in the paths and assets. Keep the same fixture and preference-template hash when comparing runs.

- Map each visible display to moving streamed bones in `display_bones`. If supplying `parts`, enable all of them and check their identity and count.
- Use distinct `oracle_frames` and consecutive `motion_frames`.
- Set explicit `thresholds` and give a `rationale`. The `connected_min_hz` threshold must exceed both the 3 Hz engine throttle cap and `baseline_max_hz`. Also set `reference_ratio_min`, `producer_min_hz`, `pose_ratio_min` and `recovery_ratio_max`.

Run from the repository root with system Python, a new `--evidence` directory and `--seconds` ≥ 8 (default 12):

```powershell
python tools/background_updates_acceptance.py --editor '<UE>/Engine/Binaries/Win64/UnrealEditor.exe' --project '<scratch-host>/<Project.uproject>' --fixture '<fixtures>/background-updates.json' --evidence '<scratch>/background-exits' --port 55444
python tools/background_updates_acceptance.py --editor '<UE>/Engine/Binaries/Win64/UnrealEditor.exe' --project '<scratch-host>/<Project.uproject>' --fixture '<fixtures>/background-updates.json' --evidence '<scratch>/background-editor-exit' --port 55444 --scenario editor_exit
```

- The launcher overrides the process background-CPU preference, copies `maya.app_dir_template` per peer, writes the next required foreground PID to `summary.json` and waits passively (`--foreground-timeout`, default 90 s) without injecting input. Real Maya-foreground and Editor-foreground states must occur externally with the Editor visible and restored; no Automation or `-unattended` flag runs.
- Maya evaluates the configured frames in order on its main thread, at a target 10 Hz for the controlled input. Each producer file contains the full evaluated-frame trace. Producer Hz counts the recorded evaluations inside the Editor's start and stop timestamps and divides by the full stage time.
- `summary.json` records thresholds, product SHA, input/settings hashes, frame/pose-change Hz, durations, producer sample counts, stable-pose errors (cm) and exit codes. Per-stage files keep transforms and C++ snapshots (checking ordinary-editor flags, preserved `EditorPerformanceSettings`, owned CPU registration count, throttle decision and viewport realtime recovery). Exit 0 and `ok=true` require all checks.
- The default scenario tests reconnect/recovery across malformed protocol frame, participating Actor deletion, world replacement (unsaved blank map), and real Maya exit. It also applies an empty Unreal Live Link preset while Maya is connected and checks that the same connection continues displaying both controlled motion and the expected stopped poses. The `editor_exit` scenario closes the Editor while connected. Inspect visible viewport and minimize/restore behavior separately in the real GUI.

Use a separate disposable host with `LiveLink` disabled to verify that MtoU starts its listener and streams to a Binding Actor. In the enabled host, use Unreal's Live Link panel to check source and preset changes while MtoU remains connected, and reconnect Maya after the same operations while disconnected.

## Maya GUI tests

`ProductionSequence`, `WorldAlignment` and `GuiRegression` use a real Maya window.

### Character coordinates in the GUI

Run `GuiRegression` twice with local copies of the same fixture, setting `character_space` to `level_world` and then `binding_origin`. Keep the garment, at least one enabled Additional Part, and a cache range long enough to play and pause it. Use a new evidence directory for each run and render with `-RenderOffscreen`. The fixture starts with the Binding placed away from the Maya character. The checks read the displayed bones in real time, after seeking the uploaded cache, after returning to real time, and while comparing original and generated garments. The Model checks read the generated mesh, its original Driver follower and the enabled parts. The Details menu is also used to switch while a cache is Ready, then Undo and Redo. The run records both session IDs, cleared cache state and whether the generated asset was retained.

The reconnect fixture clicks Cancel while waiting for cache clearance, after the first sample and during upload. Each cancellation must restore the original Maya frame on return to real time. The run then explicitly retries the last complete capture. Check `cancel_cache` and `cancel_cleanup` in the final Maya result for all three stages and zero remaining callbacks, script jobs, tool windows or open sessions.

To change character space during Sequence follow, run ProductionSequence with a two-object fixture, `scenarios` set to `["character_space_switch"]` and `details_widths` set to `[500]`. Check that the secondary follows the primary's choice from Binding Origin to Level World, the view is released and both objects display in one new realtime session.

### Rendering and expected dialogs

- **Rendering**: Binding Actor Details render at `details_widths` only with `-RenderOffscreen` (instead of `-NullRHI`), plus `-nocef` when a production level starts the web browser. Every MtoU group expands so all rows are checked.
- **Expected dialogs**: The driver tags each dialog with the active `stage`; expected codes per stage are `BLENDSHAPE_MISMATCH` on manual initial connects and `STREAM_INTERRUPTED` on `destroy_target`, `close_world` and Refresh Preview in `GuiRegression`. The reconnect fixture also requires exactly one `CACHED_PLAYBACK_FRAME_LIMIT` at `cache-limit`, with no sampling and the prior panel status restored before the valid capture. Automatic input-change negotiation must have an empty expected-dialog list.

### Input-change acceptance

Use real Maya 2024 GUI edits and Unreal Binding transactions (including Undo/Redo), recording old/new session IDs, attempt counts and state events. Do not click Connect to complete an automatic-negotiation case; verify at least two distinct oracle poses on actual display components. Explicit Refresh still ends streaming and requires manual Connect.

Cover root-only characters, visibility/LOD/override edits, visible Template/Reference meshes, same-subject input changes during Sequence follow (old follow stops and the preview releases resources before a new realtime session) and subject replacement/failure (no extra connect attempts until explicit Connect).

- **GuiRegression**: run with `-MtoUGuiWorkflowFixture=<fixtures>/workflow-reconnect.json` on `/Engine/Maps/Entry`. Set `oracle_frames`, compatible `part_name`, `incompatible_mesh`, `failure_code`, `visibility_cases` (with `edits`, `present`/`absent`, `restarts`), `outfit_cases` (repeated via Maya Undo/Redo) and `legacy_outfit` under `reconnect`. Set `legacy_display`, `legacy_enum`, `initial_edits`, `secondary_root` and `keyed_morphs` under `maya` (use `"new_joint"` as `maya.secondary_root` to create a disposable skinned root). The test also clears `part_name`'s mesh in an unsaved transaction and verifies `INVALID_BINDING` on both hosts before undoing.
  - For per-component checks use the template's optional `component_morphs`. Set `garment_mesh` to the Maya transform shown by the last outfit Redo. In `probes` list nonzero keyed aliases for `driver`, `generated` and each part name. Include the garment alias on both driver and generated. Use an empty array only for a mesh with no Morph Targets. The test requires the selected garment in Model and checks each alias against current mesh membership, including Undo/Redo.
  - In each `pose-*.json`, compare `maya_snapshot.objects.character.morph_agreement` (current manifest, raw inputs and Ready) with `component_oracle` (visibility, common bones, effective curves and displayed weights). BS-off keeps the source manifest and mesh libraries but clears all effective weights. An empty part library still requires a visible component following the pose.
- **ProductionSequence**: supply a non-empty `composition_swaps` array in a two-object fixture. Use `composition_swaps` to check each change, and `composition_reconnect` to apply the first change during Sequence follow while leaving and revisiting the Connection page. Verify the released view, unchanged Maya interaction state and two new poses on the reconnected displays. For swaps and arms, check `swap_packets` in the final Maya result. Every send for a tested stop must match its fully evaluated source, including the first send. Compare each visit separately. Check the active meshes against the current negotiated weights and require unused targets to remain zero. `destroy_target` and `close_world` cover subject exits.
- **Editor exit and relaunch**: keeps the original Maya open across both Editor processes and verifies stop reason and unchanged Maya attempt count. Set `maya.scripts` in the fixture to the extracted Maya package's `scripts` directory, which contains `mtou_livelink/_maya_pose*.pyd`.

```powershell
python tools/verify_editor_restart.py --editor '<UnrealEditor-Cmd>' --project '<Project.uproject>' --fixture '<fixtures>/workflow-reconnect.json' --evidence '<scratch>/editor-restart' --port '<dedicated-test-port>'
```

Keep production scenes and assets unsaved; record fixture hash, Maya preference hash, automation report, pose comparisons and connection events under evidence.

### Maya preferences

Set `maya.app_dir_template` for all three GUI tests. Each run copies the template to `<evidence>/mayaapp`. For `ProductionSequence` and `GuiRegression`, check the preference source, SHA-256, autoload count and loaded plug-ins (`maya_prefs` in `ProductionSequence`'s `ue-run.json`). Create `<fixtures>` first. The generator requires a new output directory.

```powershell
python maya/MtoULiveLink/tests/maya_prefs_template.py --maya '<Maya2024>/bin/maya.exe' --kind minimal --out '<fixtures>/maya-prefs-minimal'
```

- `minimal` (only `modelingToolkit`) is the comparable throughput baseline.
- `maya-default` measures a default Maya install (loaded count varies while Maya autoloads during playback).

Templates hold `pluginPrefs.mel` and a `userPrefs.mel` with Maya's one-time plug-in load markers; compare throughput only between runs with the same SHA-256.

## Maya GUI checks

Run both launchers with system Python and pass the verified native sampler stage as `--maya-native-stage`. Each builds the local Maya archive and starts Maya with a copy of `--app-dir-template` in the new `--evidence` directory.

- **Install check** (`maya/MtoULiveLink/tests/maya_gui_install_check.py`): tests `install.mel` upgrade from 0.9.0 single-file (`--old-entry` from `git show 6512f3e^:maya/MtoULiveLink/scripts/MtoULiveLink.py`), Chinese and ASCII paths, reinstall/update while open, missing parts, rollback, clean install and shelf-button reuse; writes `summary.json` and exits 1 on failure.
- **Window check** (`maya/MtoULiveLink/tests/maya_gui_window_check.py`): verifies repeated entry, native title-bar closes, complete diagnostics ownership/cycles, workflow changes and scene replacement against actual Qt windows, scriptJobs, callbacks, tool nodes, clean exit and Script Editor history. The default `shot_package` scenario imports a synthetic FBX and a package from the shared corpus using the Maya **相机** page. It exercises both pickers, visibility, cancel and confirm on removal, persistence across panel close and reopen, and restoration from a saved scene. It saves `camera-import.png` and `camera-import-warning.png` for result and warning inspection. Run all default scenarios after lifecycle changes with default quit and with `--quit title-bar`.
- **Outfit refresh** (`--step outfit_refresh`): run the window check below with this step alone. Compare the visible outfit label, full label, connection tooltip, mesh paths and input revision in `outfit_refresh.json` and the panel PNGs. Only mesh switches (including Undo and Redo) should report an outfit change. With nothing selected, the Display button triggers `DISPLAY_SELECTION_REQUIRED`. After switching meshes, editing the label must replace the switch notice without losing that diagnostic or increasing the input revision. The role button with an empty selection then triggers `INVALID_CHARACTER_ROOT`. Editing the label must leave that active error visible. Expect only these two dialogs. Use [Input-change acceptance](#input-change-acceptance) for connected behavior.
- **Panel visuals and scene settings**:

```powershell
python maya/MtoULiveLink/tests/maya_gui_window_check.py --maya '<Maya2024>/bin/maya.exe' --maya-native-stage '<scratch>/maya-native-stage' --app-dir-template '<fixtures>/maya-prefs-minimal' --evidence '<scratch>/maya-panel' --step panel_visuals --step scene_settings
```

`panel_visuals` captures all five views at default size against a local peer (connection, BlendShape difference, Sequence follow, long error, elided names/tooltips, disabled system animation beam, scrolling/copying and before/after diagnostics comparison). Inspect all five PNGs at the default panel size for layout, typography, color, buttons and visible text. Check the four `header-*.png` captures for the correct time owner and complete readout after repeated mode switches. `scene_settings` runs two Maya processes on one isolated preference copy to verify per-scene restoration across scene switches, panel reopen, restart and path-matched rig replacement without modifying scene files. Check that a partially typed negative frame survives a status update without losing focus. The connection checks cover empty, single and multiple root selections. Verify that cancelling a replacement keeps the missing root and that switching to the main character alone preserves the secondary preset.

## Acceptance fixtures

The [local MtoU directory](../AGENTS.md#documentation-and-delivery) is `.tmp/mtou/` relative to the root of the MtoULiveLink checkout. Git ignores all four folders below.

| Folder | Contents |
| --- | --- |
| `fixtures/` (`<fixtures>`) | Shared JSON inputs and [Maya preference templates](#maya-preferences). Preserve the original scene references. |
| `host/` | Isolated stock UE test project, including its content, configuration and required plugins. |
| `evidence/<issue>-<topic>/` | Final local comparisons and measurements needed to reproduce a finding or verify a regression. |
| `scratch/<task>/` (`<scratch>`) | Temporary builds, fixture copies, logs and a fresh `<evidence>` output directory for each run. |

Create missing inputs from the [templates](acceptance-fixtures/README.md) on demand. Update the matching placeholder template in the same change, without private assets or machine paths. Set paths in the run copy for the checkout and package under test. Keep the original project untouched.

At closeout, retain only the files needed to interpret or repeat the check. For example, keep matched frames when they show framing, occlusion or character restoration that numerical checks cannot establish. Preserve the comparison page's relative links and the relevant measurements. Check that the page and inputs still resolve before removing superseded captures, test copies and build caches. Check directory junctions before cleanup and keep their shared targets intact. Record the conclusion in the issue. Keep private evidence local.

## mayapy and peers

Set `$env:MTOU_MAYA_SCRIPTS` to the extracted Maya package's `scripts` directory before running `maya_host_tests.py` or launching an Editor host check that starts a `maya_*_peer.py` streaming driver. Both load the packaged native sampler.

`mayapy` has no idle loop: the tool queues main-thread work in batch mode, so a host loop (`maya_*_peer.py`) must call `mayaapi.drain_deferred()` on its own thread.
