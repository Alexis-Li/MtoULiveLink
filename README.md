# MtoU_LiveLink

[中文说明](README_CN.md)

Pose a character, adjust BlendShapes or play animation in Maya and see the result in Unreal Editor on the same computer. You don't need to create animation or preview assets. Once you [connect a character](#first-connection), you can [drive a Level Sequence from Maya](#drive-a-level-sequence-from-maya) or [compare garment deformation](#garment-model-preview). You can also [import Unreal cameras](#import-cameras-from-unreal) offline.

This guide covers the development build. For v1.2.0, see the [release guide](https://github.com/Alexis-Li/MtoULiveLink/blob/v1.2.0/README.md). For [v1.0.0](https://github.com/Alexis-Li/MtoULiveLink/releases/tag/v1.0.0), use the [older guide](https://github.com/Alexis-Li/MtoULiveLink/blob/v1.0.0/README.md). In that version, Unreal controls time.

## Compatibility

Use 64-bit Windows, Maya 2024 (scene rate of 1–60 fps while connected) and stock Unreal Editor 5.7.4. Preview works in the editor only, outside Play In Editor (PIE). Compatibility with modified or third-party UE 5.7 builds is not guaranteed.

## Installation

Download both archives from the [v1.2.0 release](https://github.com/Alexis-Li/MtoULiveLink/releases/tag/v1.2.0). If you already use MtoU, read the [upgrade instructions](#upgrade-rollback-and-removal) first.

1. Extract all of [`MtoULiveLink-1.2.0.zip`](https://github.com/Alexis-Li/MtoULiveLink/releases/download/v1.2.0/MtoULiveLink-1.2.0.zip). Drag `install.mel` into a Maya viewport and confirm. Look for **MtoU** on the shelf.
2. Close Unreal Editor. Extract the entire `MtoULiveLink` folder from [`MtoULiveLink-1.2.0-UE5.7.zip`](https://github.com/Alexis-Li/MtoULiveLink/releases/download/v1.2.0/MtoULiveLink-1.2.0-UE5.7.zip) into `<Project>/Plugins/`, including `Binaries` and `Source`. Blueprint-only projects need no compiler. Chinese characters in the project path are fine.
3. Check for `<Project>/Plugins/MtoULiveLink/MtoULiveLink.uplugin`. Open the project, enable **MtoU_LiveLink** under **Edit > Plugins** and restart the editor. The built-in **Live Link** plugin is optional.

**Keep the extracted Maya folder in place.** If Maya cannot load that path directly, the installer copies the tool to `modules/MtoULiveLink` in your Maya user directory. Delete the extracted folder only if the installer says you can (解压目录可以删除).

To build from source, [build and package the Maya sampler](maya/MtoULiveLink/native/README.md). Copy `unreal/MtoULiveLink/` from the same checkout to `<Project>/Plugins/MtoULiveLink/` and build Win64 Development Editor with UE 5.7.4 C++ tools. This requires a C++ project with an ASCII-only path.

## Prepare your character

Maya must match the names and hierarchy of every bone used for skinning at any LOD on enabled Unreal meshes, including all ancestors up to the root and intermediate groups. Bones on separate branches may share a name.

Visible Maya meshes skinned to this skeleton determine the outfit. Hidden meshes contribute no BlendShapes. Visible Template and Reference meshes count. The Display controller only supplies a label. When disconnected, hover over the connection status to check for an outfit change. Switching meshes counts even when the label stays the same.

### Separate character parts

For multiple Skeletal Meshes, use the mesh that supplies garment data as Primary Driver and put the others under **Additional Parts**. Enabled meshes must share one **Skeleton** asset. Shared required bones and their ancestors need matching hierarchies and reference poses. Bones and Morphs unique to a part also receive animation. Morphs with the same name share a value.

## First connection

1. In Unreal, open **Tools > MtoU Live Link** and check **首次设置检查** for missing steps.
2. Create a **MtoU_LiveLink Binding** asset, set its **Primary Driver Skeletal Mesh** and add any parts. Drag the asset from the Content Browser into the level.
3. A single Binding Actor is selected automatically. If there are several, select the main character's Actor and click **配对为主角色** under **Maya 对象配对** in Details.
4. In Maya, click **MtoU** on the shelf and choose **动画**. For the first connection, select just one deformation root and click **连接** at the top.
5. Pose or scrub in Maya and watch the character in Unreal. Click **断开** in Maya to restore the previous animation driver. Closing the Unreal panel leaves the connection active. Closing the Maya tool disconnects and releases temporary resources.

Under **预览控制 > 角色坐标** on the main Actor, the default **关卡坐标** follows Maya placement and parent group animation. Choose **以 Binding 为原点** to preview origin-based animation at the Actor's location as in earlier versions.

### Settings per scene

Maya stores character, workflow and preview settings in user preferences by scene path, leaving the scene file untouched. Closing the panel loses settings for an unnamed scene.

**连接** uses the saved character even if you select another. If the root is missing, cancel and restore the reference, or select a new root and click **改用…并连接**. This saves the new character even if the connection fails. Use **设置角色** to change characters offline.

## Animation preview

For real-time preview, adjust **传输上限** under **预览 > 实时** in Maya (15, 20, 24, 30 or 60 fps). Playback transmission also respects the scene frame rate.

In **动画**, you can set the range while disconnected. To review a clip repeatedly, connect only the main character.

1. In Maya, choose **播放范围** or **自定义** under **预览 > 缓存播放**. Check the endpoints and count, then click **捕获并上传**. Both endpoints count. Negative frames and single frames work. Fractional endpoints round to the nearest integer, ties to even. −1.75 to 9.75 captures −2 through 10 (13 frames) without changing the scene playback range.
2. Once ready, click **播放** under **MtoU Live Link > 常用操作** in Unreal to start playback. For repeats, check **循环播放** first. To jump to a frame without starting playback, enter a sampled integer Maya source frame and click **定位**. Unreal displays that frame and pauses.
3. **停止播放** in Unreal keeps the cache. Switching to **实时** in Maya clears the Unreal cache and resumes live poses. Use **取消捕获** while sampling or **取消上传并返回实时** during transfer.

**Capture again after editing keys.** Check the time, range and frame rate under **上次捕获**. If Maya still has a complete, compatible temporary copy, **重传上次捕获** uploads that earlier motion without later edits.

Each frame is limited to 32 MiB and each capture to 20,000 frames and 1 GiB. Shorten the range if necessary. Recapture if the frame rate changes during sampling. After a playback failure, replay the same cache.

## Import cameras from Unreal

Use a Maya scene in centimetres. Cameras from the same sequence update in place. Review changes to the frame rate, render resolution and pixel aspect ratio before import. **Even a camera-only update clears existing redo history. A failed write may also lose it.**

### Update while connected

Open the Level Sequence in Unreal and pause Maya playback. If using a cache, switch to **实时** and wait for Unreal to clear it. Check the sequence on Maya's **相机** page and click **更新相机**. If settings would change or you have redo history, review the preview and click **应用设置并更新相机** or cancel. This also works during follow. **UE 相机有更新** is a reminder. Click update again to import the changes.

### Import from a file

Use a file when offline, when a package is too large for a live update or when you want scene geometry. No Binding Actor is required.

When exporting cameras over a package with geometry, **另存新包** and **取消** preserve the original. **替换并移除旧场景** removes the original `scene.fbx` on successful camera-only export.

1. Open the Level Sequence in Unreal. Click **导出相机到 Maya** on the Sequencer toolbar and choose the resolution and destination. For geometry, check **同时导出场景** and the objects to include.
2. In Maya, use **相机 > 从文件导入相机…** to select the package folder or `shot_package.json`. Keep any `scene.fbx` beside the JSON.
3. Review settings in the file picker. A camera-only package updates cameras directly and leaves geometry in place. With an FBX, **仅更新相机，保留现有布景** may show old geometry with new cameras. **更新相机并导入场景** replaces previously imported geometry and **clears undo and redo history, which cannot be restored even if the import fails**. Existing user objects keep their names. Incoming objects are renamed on conflict.

### Check the result

Look through `MtoU_MasterCamera` under `MtoU_Cameras` to see the cuts. Check **相机** for approximate effects and framing differences. Differences over 2 pixels are highlighted. Save the Maya scene to keep the cameras and geometry.

## Drive a Level Sequence from Maya

1. [Connect your character](#first-connection). Keep the Binding Actor in the level and out of the sequence. Open the Level Sequence in Unreal, stop playback and scrubbing, and keep a perspective level viewport available for cinematic control. Exit subsequence isolation and match Maya's frame rate to the sequence display rate.
2. If the character already appears in the shot, select the original under **Maya 对象配对 > 替换角色（可选）** on the Binding Actor. The level viewport hides it during follow without editing its tracks.
3. Click **开始联动** under **相机 > Sequence 联动** in Maya or **Tools > MtoU Live Link > 序列联动** in Unreal. Scrub or play in Maya. Unreal follows cuts at the same frame numbers, with no sequence start offset.
4. Click **结束联动** on either side to restore the original character's visibility and keep the Maya character live.

**Switching from cache to follow** hands time control from Unreal to Maya. When both sides support it, click **退出缓存并开始联动**. Cancelling during checks or failing a check keeps the cache. Clearing it discards the paused position and loop setting. If you cancel or the target changes during clearing, you return to real-time preview once Unreal confirms the cache is clear. On older builds without this shortcut, switch to **实时** in Maya first and wait for Unreal to clear the cache before starting follow.

To compare framing, use **关卡坐标**, [import cameras](#import-cameras-from-unreal) and compare the view inside the Maya master camera's resolution gate. Follow itself leaves the Maya camera unchanged.

Playing or scrubbing in Unreal, locking to another object, switching sequences or changing the replacement stops follow. Stop interacting and click **开始联动** again. If follow stops at a specific frame, check its camera cut track and camera binding.

## Second object

Real-time preview and Sequence follow in **动画** support one extra skeletal prop or character.

1. Add a second Binding Actor in Unreal. Under **Maya 对象配对** on each Actor, use **配对为主角色** for the main character and **配对为副对象** for the other. Both use the main Actor's coordinate mode. With **以 Binding 为原点**, match their position, rotation and scale before connecting and keep them aligned during follow.
2. While disconnected in **动画**, select the second root in Maya, click **连接 > 副对象 > 设为副对象** and connect. To replace two characters during follow, select a different original for each.
3. Before using a cache or **模型**, choose **只看主角色** (during follow, **停止联动，只看主角色**). The main character stays live and Maya keeps the preset.
4. A saved preset can be inactive. In **动画** real-time preview, end follow and click **加入并重连**. While disconnected, choose **下次连接时加入**. Connecting rechecks the Unreal pairing. Use **清除预设** to forget the second object.

## Garment model preview

1. Set **Preview Static Mesh** on the Unreal Binding to a garment aligned with the Primary Driver garment. Use separate imported material slots for clothing and other geometry such as the body.
2. Resolve missing inputs on the Binding Actor before clicking **刷新预览**. **Refresh disconnects the entire session for that character. Reconnect manually in Maya after it succeeds.** For a garment conflict, check both candidates’ section numbers and triangle counts under **高级设置与诊断** for duplicate surfaces. Section numbers only locate the surfaces. If intentional polygon reduction prevents detection, rule out duplicate geometry and shared slots. Use **Driver Garment Slot Override** to enter the imported names of the dedicated garment slots and refresh.
3. Once ready, choose **模型** on Maya's **连接** page, enable **传递 BS** if needed, connect and pose.
4. Switch between **显示原始服装** and **显示生成服装** under the Actor's **预览控制** to compare deformation in the same pose. An invalid preview shows only the original character.

## Changes while connected

**Automatic reconnection** requires the same Maya character and Unreal targets. These changes end the old connection and trigger a new one.

- Changing visible outfit meshes, the skeleton, bind pose inputs or the list of BlendShape names. Editing only the Display label or a mesh path keeps the connection.
- Changing workflow, **传递 BS** or the main Actor's **角色坐标**.
- Changing the set of enabled parts or swapping an enabled part's Skeletal Mesh. Renaming, reordering or editing parts that stay disabled keeps the connection.
- Editing or reimporting Driver or Preview inputs. In **模型**, reconnection stops if the preview isn't ready.

Automatic reconnection clears the cache and stops follow. Success returns to real-time preview. Recapture or click **开始联动** as needed. Click **断开** to cancel.

**Reconnect manually** by resolving the problem and clicking **连接** in Maya in these cases.

- In **模型**, click **刷新预览** first after changing the Primary Driver, Preview Static Mesh, garment slot override or related import data. Manual refresh disconnects.
- Check the character and target after resetting or losing the root, closing the Maya panel or changing scenes or levels.
- Check that the target is in the level after removing or replacing a participating Actor, changing the Binding instance or changing pairing.
- A dropped connection, Unreal restart, failed reconnection or timeout requires a manual retry.

## Upgrade, rollback and removal

Disconnect first. Use both components from the same release or development build, even if two builds show the same version or both use protocol v12. Before upgrading, switch any Animation Blueprint or tool subscribed to `MtoU_Character` or `MtoU_Secondary` to another animation input.

- **Upgrade** by replacing the entire plugin folder with Unreal Editor closed. Drag the new `install.mel` into Maya. The installer asks before deleting listed conflicts. It stops if an affected `.mod` file is shared or its ownership is unclear. Keep the other tools' settings, remove only the old MtoU registration and give other tools a filename other than `MtoULiveLink.mod` before retrying. If a copy is in use, close all Maya sessions using it, reopen Maya and install before opening MtoU. Restart Maya when prompted if an older version was loaded.
- When upgrading from v1.0.0, in each scene, set the character and any [second object](#second-object) again on **连接** and [recapture old caches](#animation-preview). The old Follow Scene limit becomes 60 fps. In non-centimetre scenes, review Actor offsets and scale used to compensate for the old unit conversion.
- **Roll back** by dragging in the older `install.mel`. If that version has no installer, remove the Maya component as described below and follow the older guide. Restore the matching Unreal plugin and reconnect.
- **Remove the Maya component** by closing Maya and locating `modules/MtoULiveLink.mod` in your Maya user directory (usually `Documents/maya`). Delete this file only if it registers MtoU alone. Delete the `modules/MtoULiveLink` copy only if it contains `.mtou_module_copy`. Reopen Maya and remove the MtoU shelf button.

## Common problems

- **Incomplete installation.** Extract the entire Maya archive, drag in `install.mel` again and restart Maya.
- **Version mismatch.** Check the loaded versions in Maya's **诊断 > 完整诊断**, reinstall matching components and restart both hosts.
- **Facial expressions do not move.** Check the outfit. **动画** applies matches automatically. For partial matches, compare Maya BlendShape and Unreal Morph Target names in **完整诊断**. With **传递 BS** off in **模型**, you can compare bones only and cannot sign off on the model. Bone-only motion is normal for garments without curves.
- **Skeleton mismatch.** Use **复制完整诊断** in Unreal to check the first unmatched bone's full path and parent. If two Maya bones point to one required Unreal bone, rename one.
- **Unreadable part weights.** Rebuild or reimport with CPU skinning data retained.
- **Incorrect unweighted root orientation.** Keep the original FBX. **关卡坐标** corrects the root only when the file and skinned bones confirm the bind pose. Otherwise it uses Unreal's reference orientation.

### Diagnostics and performance

Check **诊断** in Maya for the latest result and recovery steps. For slow preview, compare Maya sampling time with Unreal pose application time. Unreal keeps updating in the background while connected without preference changes. A minimized editor does not draw the viewport.

## License

Copyright (C) 2026 Alexis-Li. MtoU Live Link is free software under the [GNU General Public License, version 3 only](LICENSE), with the additional permission and terms in [NOTICE](NOTICE), and comes with no warranty. You may use and modify it freely, commercially or inside a company. When distributing copies, keep the notices, provide the source, mark your changes and do not present a modified version as the original.

Both archives include `LICENSE` and `NOTICE`. The notices also appear in Maya's **诊断 > 关于** and Unreal's plugin entry under **Edit > Plugins**. The legal texts govern.

## Further reading

[Changelog](CHANGELOG.md) · [Documentation index](docs/README.md)
