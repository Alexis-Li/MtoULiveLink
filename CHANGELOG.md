# Changelog

Linked issues belong to the [collection tracker](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues) used until 2026-10-30. Bare numbers refer to this repository.

## Unreleased

### Fixed

- Refresh Preview now keeps both candidate sections and triangle counts visible in Actor Details even when the technical wording of a garment conflict changes. (#98)
- Switching from Cached Playback to Sequence follow now completes even if the Maya panel fails to refresh when Unreal confirms the exit. Later switches on the same connection also work. (#96)
- Maya’s connection tooltip now reports an outfit switch only when the visible skinned meshes change, even if the label stays the same. (#97)

## 1.2.2 - 2026-12-30 (unreleased)

### Upgrade notes

- Update both components together for **退出缓存并开始联动**. Without support on both sides, return to **实时** in Maya before starting follow. (#88)

### Changed

- Select one deformation root to connect for the first time. Maya asks before replacing a missing saved character. **只看主角色** keeps the second object's preset for later. (#88)
- Check **上次捕获** before retrying an upload. You can cancel during transfer. Capture again to see edits made since that take. (#88)
- Review camera settings before import. Choose whether to replace geometry and clear Maya history. A camera-only export can keep the previous package with **另存新包**. (#88)
- **刷新预览** shows missing inputs and warns about disconnection. Reconnect manually after refreshing. Check which expressions participate before judging the result. (#88)

### Fixed

- The Maya installer stops before replacing shared or unrecognized module configurations. (#88)
- The displayed frame range now matches capture at fractional endpoints, including negative frames. Status updates preserve frame edits. (#88)

## 1.2.1 - 2026-12-29 (unreleased)

### Fixed

- UE now includes the skeleton path (for example, `[root/cloth]`) when reporting a required bone missing for a character part. (#79)
- Maya restores the previous cache status after **捕获并上传** rejects an over-limit capture. (#79)
- Maya’s **捕获并上传** now explains before sampling whether a single frame, the total cache size or the frame count exceeds its limit and how to fix it. (#78)

## 1.2.0 - 2026-12-29

### Upgrade notes

- Install both components from one release or build, even between v12 builds. Use the complete Maya package on Maya 2024, 64-bit Windows. (#14, #42, #46, #47, #49, #50)
- **Sequence 联动** replaces **镜头联动**. Leave the Binding Actor in the level, outside the sequence. Use **替换角色** for an existing character. Start **Sequence 联动**, then scrub in Maya to drive Unreal. Use **更新相机** for a Maya copy of the cameras. (#50)
- Before upgrading, move Animation Blueprints and tools off `MtoU_Character` and `MtoU_Secondary` to another animation input. Afterwards, recapture old caches in Maya with **缓存播放 > 捕获并上传**. (#49)
- All Binding Actors now default to Maya placement (**关卡坐标**). For the old placement, select **以 Binding 为原点** on the main Actor. Review offsets and scale used to compensate for non-centimetre Maya units. (#41)
- Set the character and any second object per scene in Maya's **连接**. **Follow Scene** limits become 60 fps. (#47)
- Camera packages replace scene reference. Both hosts' scene reference controls and Maya's **MtoU 场景参考** window are gone. You can remove old `MtoU_UE_SceneRef` nodes manually. (#42, #40)

### Added

- Stock Unreal Editor 5.7.4 on 64-bit Windows accepts the precompiled `MtoULiveLink` folder under project `Plugins`. Blueprint-only projects need no compiler. (#52)
- Start or stop follow from either host. Unreal follows Maya frames and cuts, hiding selected originals. Scrub or play in Unreal to return to live poses. (#50)
- Maya's **相机** shows level, sublevels, sequence and **UE 相机有更新** alerts. **更新相机** imports or updates cameras in place. (#50)
- Sequencer and **MtoU Live Link** export the open sequence's cameras at your chosen resolution, optionally with selected geometry as FBX. (#40)
- Unreal's dockable **Tools > MtoU Live Link** panel checks setup, monitors Maya and locates Binding Actors without prior selection. (#48)
- Maya's offline **从文件导入相机…** reads a package folder or JSON. Master and shot cameras and optional geometry save with the scene. Import reports frame rate and resolution changes, approximations and framing differences over 2 px. (#40)
- Both archives include `LICENSE` (GPL-3.0-only) and `NOTICE`. See Maya's **诊断 > 关于** or Unreal's plugin entry. (#7)
- Maya diagnostics show sampling and Unreal application times, send rate, editor FPS and loaded versions. Unreal shows and copies stage timings, pose rate and editor FPS. (#45, #47)
- Maya saves character, second object, workflow, BlendShape, popup, transmission limit and capture settings per scene. (#47)

### Changed

- MtoU previews directly on Binding Actors, independently of Unreal Live Link sources, presets and panel. (#49)
- Unreal cache controls moved to **MtoU Live Link**. The panel and Actor Details show Chinese errors with codes. **复制完整诊断** includes technical details. (#48)
- Maya now groups controls under **连接**, **预览**, **相机** and **诊断**. **预览** offers 15/20/24/30/60 fps limits. **完整诊断** text can be selected and copied. (#47)
- Live preview skips duplicate poses. Sequence follow still sends frame changes during holds. (#45, #50)
- Select only the deformation root for **设置角色**. Visible skinned meshes define the outfit, and Display supplies an optional label. For the same character and targets, changes to the outfit, workflow, **传递 BS**, enabled part set or enabled parts' meshes trigger reconnection. After a stop or failure, click **连接**. (#46)
- Protocol version mismatches show loaded plugin and protocol versions, flag missing values and recommend reinstalling a matched pair. (#34, #39)

### Fixed

- Maya bind and evaluated poses retain size and position across display units. (#41)
- **关卡坐标** corrects misposed unweighted roots when the original FBX and skinned bones confirm the bind pose. Mesh and animation can be imported together or separately. (#41)
- After warnings, **诊断** and **完整诊断** show the latest result and recovery steps while keeping earlier differences. (#47)
- Visible Template and Reference meshes contribute BlendShapes. Hidden meshes, including LOD and visibility overrides, stay excluded. (#46)
- Unreal updates in the background while connected and restores normal behavior on disconnect without changing preferences. (#44)
- Sequence follow requires a cleared cache. Maya's **实时** waits for Unreal to confirm. (#9, #50)
- Unreal reports disconnections once. A rejected operation or cache upload unconfirmed after 60 seconds leaves Maya connected. (#9)
- Opening or creating a scene no longer clears a newly set character or second object. (#9)
- Adding, refreshing or deleting unrelated Binding Actors leaves the connection intact. Removed Actors show 已移出对象集合. Disconnects no longer report false control-queue overflows. (#13)
- Unreal accepts reconnection if Maya quits while Unreal is sending. (#29)
- Undoing or redoing changes to the set of enabled **Additional Parts** or their Skeletal Meshes ends the affected Actor's connection. (#31)

## 1.0.0 - 2026-10-30

### Upgrade notes

- Update both hosts together. Protocol v11 rejects mixed versions before either scene changes. ([#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57), [#58](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/58))
- Drag `install.mel` into a Maya viewport. The first upgrade offers to remove old scripts and keeps the shelf button. ([#78](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/78))
- Control Cached Playback from the Unreal Binding Actor's **预览控制**. Capture and upload in Maya. ([#49](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/49), [#50](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/50))

### Added

- Maya could follow Unreal’s sequence time and camera. Either host could return to live poses or end the preview. ([#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57))
- **对象配对** added a prop or second character to live and Unreal-driven previews. **移除副对象** kept the connection. ([#58](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/58))
- Unreal exported static level references aligned to the Maya character. Failed imports kept the previous reference. ([#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57))
- Cached Playback **暂停**/**继续**, **定位** to sampled frames, **循环**, and Maya **Custom Capture Range**. ([#49](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/49), [#50](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/50))
- **显示原始服装** and **显示生成服装** switching in Model sessions, plus Additional Parts secondary-bone streaming in realtime and Cached Playback. ([#51](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/51), [#55](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/55))

### Changed

- Binding Actors gained **配对为主角色** and **配对为副对象**. ([#58](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/58))
- Redesigned Maya panel and Chinese Unreal Details groups. Repeat warnings appeared once per connection. Long names used tooltips. **诊断详情** and **高级设置与诊断** exposed details with **复制完整诊断**. ([#48](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/48), [#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57), [#71](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/71))
- Documented disabling Auto load for unused plugins when Maya playback lagged behind Unreal. ([#76](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/76))

### Fixed

- Fixed scene references with non-ASCII Actor names and reported or retried refused poses, including after **移除副对象**. ([#56](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/56))
- Moving a target invalidated its scene reference. Updating or removing references protected user objects, and unreadable files left the previous reference intact. ([#59](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/59))
- Repeated failed **刷新预览** clicks no longer leak Unreal editor memory. ([#91](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/91))
- Fixed restore warnings on locked attributes, frozen second objects after loops, lost camera and reference requests, stale poses, scene reference close crashes, sibling bone mapping and disconnect messages. ([#48](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/48), [#55](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/55), [#57](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/57), [#59](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/59), [#80](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/80))

### Removed

- Removed the separate camera follow window and its button. Details moved to **诊断详情**. ([#71](https://github.com/Alexis-Li/Alexis_Script_Plugin_Package/issues/71))

## Pre-1.0.0 history (0.1.0 - 0.5.0)

Full notes for these early milestones are preserved in Git history. This repository also has release tags for `v0.4.0` and `v0.5.0`.

- **0.5.0 (2026-09-22)** — Added Binding **Additional Parts** (Primary Driver + separate parts with own Morphs and Model preview), Maya 2024 workflow support, Topia Engine GUI build wizard, and detailed skeleton mismatch/hash-suffix/tiny-scale/undo-redo fixes.
- **0.4.0 (2026-09-03)** — Added transient **Model** garment preview (**Refresh Preview** / **Delete Preview**, automatic garment surface detection, quality verdicts, **传递 BS**), **Cached Playback** upload/replay, transmission cap, true Maya bind-pose streaming, and protocol v6.
- **0.2.0 (2026-08-12)** — Added Chinese Maya UI with diagnostics, outfit selection via Display Clothes enum, exact scene frame-rate sampling (1–60 fps), numeric-suffix duplicate bone mapping, and protocol v2.
- **0.1.0 (2026-08-11)** — Initial Maya 2022.4 sender and stock UE 5.7.4 Live Link receiver streaming one deformation skeleton and merged BlendShapes without creating assets.
