# Changelog

Linked issue numbers point to the
[collection tracker](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues),
where this product was developed until 2026-10-30; bare numbers refer to this
repository's issues.

## Unreleased

### Upgrade notes

- Install both components from the same release or development build, including upgrades between earlier v12 builds. The complete Maya package requires Maya 2024 on 64-bit Windows. (#14, #42, #46, #47, #49)
- Recapture old temporary caches using **缓存播放 > 捕获并上传** in Maya. If an external Animation Blueprint or tool reads `MtoU_Character` or `MtoU_Secondary`, switch it to another animation input. (#49)
- Existing and newly placed Binding Actors default to **关卡坐标**, so connected characters use their Maya scene placement. To keep earlier origin-based placement, select **以 Binding 为原点** on the primary Binding Actor. Review any Actor offsets or scale that compensated for the old conversion of Maya scenes displayed in metres or other non-centimetre units. (#41)
- Set the character and any second object in Maya's **连接** page for each scene; an earlier **Follow Scene** transmission limit becomes **60** fps. (#47)
- Scene reference is removed: Unreal's **场景参考** group and Maya's **打开场景参考窗口** button / **MtoU 场景参考** window are gone. You may delete any `MtoU_UE_SceneRef` node imported by earlier versions by hand; camera import uses the new camera package workflow below. (#42, #40)

### Added

- Export the open Level Sequence from **导出相机到 Maya** in Sequencer or the **MtoU Live Link** panel. Set the output resolution and optionally include checked scene geometry as FBX. (#40)
- Open the dockable **MtoU Live Link** panel from Unreal's **Tools** menu to check setup, monitor Maya, and find Binding Actors without selecting one first. (#48)
- In Maya, use **相机 > 从文件导入相机…** to open a package folder or its JSON offline. The import creates a master camera and shot cameras, reports frame-rate and resolution changes, and highlights framing differences over 2 px. It lists approximate effects such as post-processing, lens distortion and depth of field. Imported cameras and optional scene geometry are saved with the Maya scene. (#40)
- Both archives now include `LICENSE` (GPL-3.0-only) and `NOTICE`, also shown under **关于** on Maya's **诊断** page and in Unreal's plugin entry. (#7)
- Maya's **完整诊断** reports sampling times, actual send rate and both hosts' loaded versions; **诊断** shows measured Unreal pose application time and editor FPS in live preview; Unreal's **实时预览性能** and **复制完整诊断** include stage timings, pose update rate and editor FPS. (#45, #47)
- Maya remembers character, second object, workflow, BlendShape transmission, popups, transmission limit and capture range per saved scene. (#47)

### Changed

- MtoU drives Binding Actor previews directly. Unreal's Live Link panel, sources and presets operate independently of the **MtoU Live Link** panel and connection. (#49)
- Ending linkage restores the original animation until the pose changes in Maya. **返回实时** immediately displays the current Maya pose. (#49)
- Moved Unreal's cache controls to the **MtoU Live Link** panel. The panel and Binding Actor Details show Chinese diagnostics with error codes, and **复制完整诊断** includes the original technical details. (#48)
- Reorganized the Maya panel into **连接**, **预览**, **相机** and **诊断** pages, with 15/20/24/30/60 fps **传输上限** in **预览** and selectable/copyable text in **完整诊断**. Follow Unreal's Level Sequence from **相机**. (#47)
- Real-time Preview skips duplicate poses while the character is stationary. (#45)
- **设置角色** now needs only the deformation root; visible skinned meshes determine the outfit and Display provides an optional label. Changes to outfit, workflow, **传递 BS** or character parts reconnect automatically for the same targets; after a stop or failure, click **连接**. (#46)
- Protocol mismatches report 连接失败 · 插件协议版本不匹配 with both hosts' loaded plugin and protocol versions (未知（对端未提供） when omitted) and advise reinstalling both from one release. (#34, #39)

### Fixed

- Maya bind poses and evaluated poses keep the same physical size and position when the scene uses metres or other display units. (#41)
- **关卡坐标** corrects an unweighted root imported in the wrong pose when the original FBX and the character’s skinned bones confirm the binding pose. Mesh and animation can be imported together or separately. (#41)
- **诊断** and an open **完整诊断** window keep showing the latest result and recovery steps after a connection warning, while retaining earlier differences. (#47)
- Re-entering linkage right after **结束联动** / **结束预览** keeps both hosts in sync; if Maya cannot restore prior state, it disconnects and lists remaining items in **完整诊断**. (#45)
- Visible Template and Reference meshes now contribute BlendShapes, while hidden meshes (including LOD and visibility overrides) are excluded. (#46)
- Unreal keeps updating while connected with Maya in the foreground and restores normal background behavior on disconnect without modifying editor preferences. (#44)
- Ending linkage during Cached Playback no longer freezes Unreal; selecting **实时** clears the cache first and linkage waits for Unreal's confirmation. During Cached Playback, **进入联动** is disabled (缓存播放中), entry from either host is refused before muting Sequencer tracks, and Unreal second-object removals still reach Maya. (#9)
- Unreal errors display once and consistently across modes, preserving the specific reason on disconnect (including during Cached Playback and linkage), while single-message refusals keep the connection. If a cache upload is not confirmed within 60 seconds, Maya returns to **实时** on the same connection instead of disconnecting. (#9)
- Opening or starting a scene no longer clears a newly set role or second object moments later. (#9)
- Repeated linkage sessions no longer leave Unreal refusing new connections with a full control queue (`RESOURCE_LIMIT`). (#11)
- Leaving linkage no longer reports "恢复残留" for locked output-resolution attributes that linkage never modified. (#12)
- Muted Sequencer tracks are now restored when a connection ends before character connect or when the MtoU listener stops; linkage start after disconnect is refused immediately without muting tracks; failed track restore shows 恢复未完成 in **恢复结果**. (#13)
- Placing, refreshing or deleting an uninvolved Binding Actor no longer ends a running connection; a removed Binding Actor shows 已移出对象集合 instead of 连接状态未知; disconnecting no longer reports a spurious control-queue overflow. (#13)
- When Maya quits or drops while Unreal is sending, Unreal detects it immediately, hands back muted tracks and accepts a new connection. (#29)
- Undoing or redoing an Additional Parts edit in Unreal now always ends the affected Binding Actor's streaming connection. (#31)
- Real linkage conflicts (such as 角色集合修订号不一致) are now reported instead of being counted as cancelled targets. (#14)

## 1.0.0 - 2026-10-30

### Upgrade notes

- Update Maya and Unreal together: protocol v11 refuses a mixed pair before touching either scene. ([#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57), [#58](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/58))
- Install Maya by dragging `install.mel` into a viewport; first-time upgrade offers to remove old copied scripts while keeping your MtoU shelf button working. ([#78](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/78))
- Cached Playback is now controlled from the Unreal Binding Actor's **预览控制**; Maya only captures and uploads the cache. ([#49](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/49), [#50](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/50))

### Added

- Camera linkage (**镜头联动**) following Unreal Level Sequence time and camera in Maya, with **返回实时** / **结束预览** exit from either host. ([#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57))
- Second object preview (**对象配对** / **移除副对象**) for a skeletal prop or second character in realtime preview and linkage without reconnecting. ([#58](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/58))
- Export a level from Unreal as static reference geometry and import it into Maya aligned with the character. A failed update keeps the previous reference. ([#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57))
- Cached Playback **暂停**/**继续**, **定位** to sampled frames, **循环**, and Maya **Custom Capture Range**. ([#49](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/49), [#50](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/50))
- **显示原始服装** and **显示生成服装** switching in Model sessions, plus Additional Parts secondary-bone streaming in realtime and Cached Playback. ([#51](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/51), [#55](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/55))

### Changed

- Binding Actor **镜头联动** pairs with **配对为主角色** or **配对为副对象**. ([#58](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/58))
- Redesigned Maya panel and Chinese Unreal Details groups; repeated warnings interrupt once per connection; detailed diagnostics moved to **诊断详情** / **高级设置与诊断** with **复制完整诊断**, and long names use tooltips without widening the panel. ([#48](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/48), [#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57), [#71](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/71))
- Documented turning off unused Maya plug-ins' Auto load to resolve frequent **Maya 跟不上** during linkage. ([#76](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/76))

### Fixed

- Non-ASCII Unreal actor names in scene references now import; linkage reports 应用失败 and retries on refused poses (including after **移除副对象**). ([#56](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/56))
- Linkage refuses stale scene references after target moves; updating/removing references protects user objects and unreadable files no longer replace the previous reference. ([#59](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/59))
- Repeated failed **刷新预览** clicks no longer leak Unreal editor memory. ([#91](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/91))
- Fixed linkage restore warnings on locked attributes, frozen second objects after Sequence loops, lost linkage/reference requests right after connect, stale poses at target time, title-bar close crashes on **MtoU 场景参考**, sibling-order bone mapping ambiguity, and lost connections showing **未连接** instead of **连接已中断**. ([#48](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/48), [#55](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/55), [#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57), [#59](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/59), [#80](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/80))

### Removed

- The **打开镜头联动窗口** button and window (details moved to **诊断详情**). ([#71](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/71))

## Pre-1.0.0 history (0.1.0 - 0.5.0)

Full notes for these early milestones are preserved in Git history. This repository also has release tags for `v0.4.0` and `v0.5.0`.

- **0.5.0 (2026-09-22)**: Added Binding **Additional Parts** (Primary Driver + separate parts with own Morphs and Model preview), Maya 2024 workflow support, Topia Engine GUI build wizard, and detailed skeleton mismatch/hash-suffix/tiny-scale/undo-redo fixes.
- **0.4.0 (2026-09-03)**: Added transient **Model** garment preview (**Refresh Preview** / **Delete Preview**, automatic garment surface detection, quality verdicts, **传递 BS**), **Cached Playback** upload/replay, transmission cap, true Maya bind-pose streaming, and protocol v6.
- **0.2.0 (2026-08-12)**: Added Chinese Maya UI with diagnostics, outfit selection via Display Clothes enum, exact scene frame-rate sampling (1–60 fps), numeric-suffix duplicate bone mapping, and protocol v2.
- **0.1.0 (2026-08-11)**: Initial Maya 2022.4 sender and stock UE 5.7.4 Live Link receiver streaming one deformation skeleton and merged BlendShapes without creating assets.
