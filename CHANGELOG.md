# Changelog

Linked issue numbers point to the
[collection tracker](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues),
where this product was developed until 2026-10-30. Bare numbers refer to this
repository's issues.

## 1.2.0 - 2026-12-29

### Upgrade notes

- Install both components from the same release or development build, including upgrades between earlier v12 builds. The complete Maya package requires Maya 2024 on 64-bit Windows. (#14, #42, #46, #47, #49, #50)
- **Sequence 联动** replaces **镜头联动**. Keep the Binding Actor in the level and out of the sequence. Use **替换角色** if the character already appears in the shot. Start **Sequence 联动** and scrub in Maya to drive Unreal. Use **更新相机** to keep a copy of the sequence cameras in Maya. (#50)
- Before upgrading, switch any external Animation Blueprint or tool that reads `MtoU_Character` or `MtoU_Secondary` to another animation input. After upgrading, recapture old temporary caches with **缓存播放 > 捕获并上传** in Maya. (#49)
- Existing and newly placed Binding Actors default to **关卡坐标**, so connected characters use their Maya scene placement. To keep earlier origin-based placement, select **以 Binding 为原点** on the primary Binding Actor. Review any Actor offsets or scale that compensated for the old conversion of Maya scenes displayed in metres or other non-centimetre units. (#41)
- Set the character and any second object on Maya's **连接** page for each scene. An earlier **Follow Scene** transmission limit becomes **60** fps. (#47)
- Scene reference has been removed. Use camera packages to import cameras. Unreal no longer has the **场景参考** group, and Maya no longer has the **打开场景参考窗口** button or **MtoU 场景参考** window. You can manually delete any `MtoU_UE_SceneRef` node imported by an earlier version. (#42, #40)

### Added

- On stock Unreal Editor 5.7.4 for 64-bit Windows, install or upgrade by placing the complete precompiled `MtoULiveLink` folder in your project's `Plugins` folder. Blueprint-only projects need no C++ compiler. (#52)
- Both panels can start or stop Sequence follow. Unreal follows the displayed Maya frame through camera cuts and temporarily hides the selected originals. Scrubbing or playing in Unreal returns to Real-time Preview. (#50)
- Maya’s **相机** page shows the current level, sublevels and sequence. **更新相机** imports or updates cameras in place and **UE 相机有更新** flags changes. (#50)
- Export the open Level Sequence from **导出相机到 Maya** in Sequencer or the **MtoU Live Link** panel. Set the output resolution and optionally include checked scene geometry as FBX. (#40)
- Open the dockable **MtoU Live Link** panel from Unreal's **Tools** menu to check setup, monitor Maya, and find Binding Actors without selecting one first. (#48)
- In Maya, use **相机 > 从文件导入相机…** to open a package folder or its JSON offline. The import creates a master camera and shot cameras, reports frame-rate and resolution changes, and highlights framing differences over 2 px. It lists approximate effects such as post-processing, lens distortion and depth of field. Imported cameras and optional scene geometry are saved with the Maya scene. (#40)
- Both archives now include `LICENSE` (GPL-3.0-only) and `NOTICE`, also shown under **关于** on Maya's **诊断** page and in Unreal's plugin entry. (#7)
- In Maya, **完整诊断** shows sampling times, actual send rate and both hosts' loaded versions. During live preview, **诊断** shows measured Unreal pose application time and editor FPS. In Unreal, **实时预览性能** and **复制完整诊断** include stage timings, pose update rate and editor FPS. (#45, #47)
- Maya remembers character, second object, workflow, BlendShape transmission, popups, transmission limit and capture range per saved scene. (#47)

### Changed

- MtoU drives Binding Actor previews directly. Unreal's Live Link panel, sources and presets operate independently of the **MtoU Live Link** panel and connection. (#49)
- Moved Unreal's cache controls to the **MtoU Live Link** panel. The panel and Binding Actor Details show Chinese diagnostics with error codes, and **复制完整诊断** includes the original technical details. (#48)
- Reorganized the Maya panel into **连接**, **预览**, **相机** and **诊断** pages, with 15/20/24/30/60 fps **传输上限** in **预览** and selectable/copyable text in **完整诊断**. (#47)
- Real-time Preview skips duplicate poses. Sequence follow also sends frame changes across held poses. (#45, #50)
- Select only the deformation root for **设置角色**. Visible skinned meshes determine the outfit. Display supplies an optional label. For the same character and targets, MtoU reconnects automatically when you change the outfit, workflow, **传递 BS**, the set of enabled parts or their Skeletal Meshes. After a stop or failure, click **连接**. (#46)
- Protocol mismatches report 连接失败 · 插件协议版本不匹配 with both hosts' loaded plugin and protocol versions (未知（对端未提供） when omitted) and advise reinstalling both from one release. (#34, #39)

### Fixed

- Maya bind poses and evaluated poses keep the same physical size and position when the scene uses metres or other display units. (#41)
- **关卡坐标** corrects an unweighted root imported in the wrong pose when the original FBX and the character’s skinned bones confirm the binding pose. Mesh and animation can be imported together or separately. (#41)
- **诊断** and an open **完整诊断** window keep showing the latest result and recovery steps after a connection warning, while retaining earlier differences. (#47)
- Visible Template and Reference meshes now contribute BlendShapes, while hidden meshes (including LOD and visibility overrides) are excluded. (#46)
- Unreal keeps updating while connected with Maya in the foreground and restores normal background behavior on disconnect without modifying editor preferences. (#44)
- Starting Sequence follow requires a cleared cache. Selecting **实时** in Maya waits for Unreal to confirm the clear. (#9, #50)
- Unreal reports the reason for disconnection once. A single rejected operation or an unconfirmed cache upload after 60 seconds leaves Maya connected. (#9)
- Opening or starting a scene no longer clears a newly set role or second object moments later. (#9)
- Placing, refreshing or deleting an unconnected Binding Actor no longer interrupts an active connection. Removed Actors show 已移出对象集合 instead of 连接状态未知. Disconnecting no longer reports a false control-queue overflow. (#13)
- When Maya quits while Unreal is sending, Unreal detects the loss and accepts a new connection. (#29)
- In Unreal, Undo and Redo for **Additional Parts** now end the affected Binding Actor's current connection when they change which parts are enabled or which Skeletal Meshes those parts use. (#31)

## 1.0.0 - 2026-10-30

### Upgrade notes

- Update Maya and Unreal together: protocol v11 refuses a mixed pair before touching either scene. ([#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57), [#58](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/58))
- Install Maya by dragging `install.mel` into a viewport; first-time upgrade offers to remove old copied scripts while keeping your MtoU shelf button working. ([#78](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/78))
- Cached Playback is now controlled from the Unreal Binding Actor's **预览控制**; Maya only captures and uploads the cache. ([#49](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/49), [#50](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/50))

### Added

- Maya could follow Unreal’s sequence time and camera. Either host could return to live poses or end the preview. ([#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57))
- A skeletal prop or second character could join realtime and Unreal-driven previews through **对象配对**, with **移除副对象** available without reconnecting. ([#58](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/58))
- Export a level from Unreal as static reference geometry and import it into Maya aligned with the character. A failed update keeps the previous reference. ([#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57))
- Cached Playback **暂停**/**继续**, **定位** to sampled frames, **循环**, and Maya **Custom Capture Range**. ([#49](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/49), [#50](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/50))
- **显示原始服装** and **显示生成服装** switching in Model sessions, plus Additional Parts secondary-bone streaming in realtime and Cached Playback. ([#51](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/51), [#55](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/55))

### Changed

- Binding Actors gained **配对为主角色** and **配对为副对象**. ([#58](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/58))
- Redesigned Maya panel and Chinese Unreal Details groups; repeated warnings interrupt once per connection; detailed diagnostics moved to **诊断详情** / **高级设置与诊断** with **复制完整诊断**, and long names use tooltips without widening the panel. ([#48](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/48), [#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57), [#71](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/71))
- Documented turning off Auto load for unused plug-ins when Maya fell behind Unreal during playback. ([#76](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/76))

### Fixed

- Fixed scene references with non-ASCII Actor names and reported or retried refused poses, including after **移除副对象**. ([#56](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/56))
- Moving a target invalidated its scene reference. Updating or removing references protected user objects, and unreadable files left the previous reference intact. ([#59](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/59))
- Repeated failed **刷新预览** clicks no longer leak Unreal editor memory. ([#91](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/91))
- Fixed restore warnings on locked attributes, frozen second objects after loops, lost camera and reference requests, stale poses, scene reference close crashes, sibling bone mapping and disconnect messages. ([#48](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/48), [#55](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/55), [#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57), [#59](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/59), [#80](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/80))

### Removed

- Removed the separate camera follow window and its button. Details moved to **诊断详情**. ([#71](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/71))

## Pre-1.0.0 history (0.1.0 - 0.5.0)

Full notes for these early milestones are preserved in Git history. This repository also has release tags for `v0.4.0` and `v0.5.0`.

- **0.5.0 (2026-09-22)**: Added Binding **Additional Parts** (Primary Driver + separate parts with own Morphs and Model preview), Maya 2024 workflow support, Topia Engine GUI build wizard, and detailed skeleton mismatch/hash-suffix/tiny-scale/undo-redo fixes.
- **0.4.0 (2026-09-03)**: Added transient **Model** garment preview (**Refresh Preview** / **Delete Preview**, automatic garment surface detection, quality verdicts, **传递 BS**), **Cached Playback** upload/replay, transmission cap, true Maya bind-pose streaming, and protocol v6.
- **0.2.0 (2026-08-12)**: Added Chinese Maya UI with diagnostics, outfit selection via Display Clothes enum, exact scene frame-rate sampling (1–60 fps), numeric-suffix duplicate bone mapping, and protocol v2.
- **0.1.0 (2026-08-11)**: Initial Maya 2022.4 sender and stock UE 5.7.4 Live Link receiver streaming one deformation skeleton and merged BlendShapes without creating assets.
