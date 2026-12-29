# MtoU_LiveLink

[中文说明](README_CN.md)

MtoU_LiveLink connects Maya and Unreal Editor on the same computer.
[Connect your character](#first-connection) to adjust animation and BlendShapes
in Maya and preview the results in Unreal in real time. As you pose the character
in Maya, you can also [check garment deformation](#garment-model-preview) in Unreal.
When you [drive a Level Sequence from Maya](#drive-a-level-sequence-from-maya),
Unreal follows the frame you scrub or play in Maya and switches cameras at each cut.

To review a section repeatedly, capture it in Maya and [play the cache](#animation-preview)
in Unreal. Cached Playback supports one character only. In the **动画** workflow,
you can preview a [second skeletal object](#second-object) alongside your character
in real-time preview and while a sequence follows Maya. You don't need to
create animation or preview assets.

While connected, click **更新相机** in Maya to [import cameras from Unreal](#import-cameras-from-unreal)
or update previously imported cameras. You can also import a camera package
and optional scene geometry offline.

This guide covers [v1.2.0](CHANGELOG.md#120---2026-12-29).
If you downloaded [v1.0.0](https://github.com/Alexis-Li/MtoULiveLink/releases/tag/v1.0.0),
use the [v1.0.0 guide](https://github.com/Alexis-Li/MtoULiveLink/blob/v1.0.0/README.md).
In that release, Unreal drives Maya's timeline.

## Compatibility

- Windows 64-bit
- Autodesk Maya 2024 with a scene rate of 1–60 fps for live connections
- Stock Unreal Editor 5.7.4
- Editor use only. Play In Editor (PIE) is not supported.

Compatibility with modified or third-party Unreal Engine 5.7 builds is not guaranteed.

## Installation

Download both archives from the [v1.2.0 release](https://github.com/Alexis-Li/MtoULiveLink/releases/tag/v1.2.0)
and install them together for [Maya-driven Sequence playback](#drive-a-level-sequence-from-maya).

- Maya 2024 — `MtoULiveLink-1.2.0.zip`
- Unreal Editor 5.7.4 — `MtoULiveLink-1.2.0-UE5.7.zip`

When working from source,
[build and package the Maya sampler](maya/MtoULiveLink/native/README.md)
and use the Unreal plugin from the same checkout. Development builds can
display the same version number as a release, so avoid mixing components.

**Maya**

1. Extract the complete Maya archive to a folder you will keep. It includes
   the prebuilt sampler for Maya 2024 on 64-bit Windows, ready to use in Maya.
2. Open Maya and drag the folder's `install.mel` into a viewport.
3. Confirm the prompt. Click **MtoU** on the shelf to open the tool. The installer
   keeps the existing button or adds one if needed.

The installer creates `modules/MtoULiveLink.mod` in your Maya user directory
(usually `Documents/maya`). **Keep the extracted folder in place.** If Maya
cannot load the tool directly from that path, the installer copies it to
`modules/MtoULiveLink`. Delete the original folder only if the installation
message explicitly says you can (`解压目录可以删除`).

The installer lists conflicting files and folders, such as `MtoULiveLink.py`
in a Maya scripts directory, and deletes them only after you confirm.
Cancelling leaves them untouched. If the current Maya session has already opened a
different version, restart Maya when prompted. If the installer reports a copy
in use, close all Maya sessions using it, then reopen Maya and drag in the
new `install.mel` before opening MtoU.

**Unreal**

Close Unreal Editor and choose one installation method. Create the project's
`Plugins` folder if needed.

- **Precompiled archive (recommended).** For stock Unreal Editor 5.7.4 on
  64-bit Windows, extract the entire `MtoULiveLink` folder from the Unreal
  archive into `<Project>/Plugins/`. Keep both `Binaries` and `Source`.
  Blueprint-only projects work without a C++ compiler, including in project
  paths with Chinese characters.
- **Build from source.** Use a C++ project with the UE 5.7.4 C++ toolchain.
  Copy `unreal/MtoULiveLink/` from the checkout to
  `<Project>/Plugins/MtoULiveLink/` and build the project's Development Editor
  target for Win64. Only source builds require an ASCII-only project path.

Check that the file is at `<Project>/Plugins/MtoULiveLink/MtoULiveLink.uplugin`.
Open the project, enable **MtoU_LiveLink** under **Edit > Plugins** and restart
Unreal Editor. MtoU runs independently of Unreal's **Live Link** plugin.

**Upgrade, rollback and removal**

Maya and Unreal components upgrade and roll back as a pair. Use both components
from the same release or development build, even when upgrading from an
earlier protocol v12 development build. End the current session first.

- **Before upgrading**, check whether an Animation Blueprint or another tool
  reads the old Live Link subjects `MtoU_Character` or `MtoU_Secondary`. Switch
  those subscriptions to another animation input. MtoU previews directly on
  its Binding Actors.
- **Upgrade.** Close Unreal Editor and replace the entire `MtoULiveLink` plugin
  folder using one method above. The precompiled archive needs no rebuild.
  Reopen the editor. Drag the new Maya component's `install.mel` into Maya and
  follow the installer prompts.
- **After upgrading**, open the Maya panel in each scene and set the character
  and any second object on **连接** before the first connection in that scene.
  An earlier **Follow Scene** transmission limit becomes **60** fps.
  To review animation from an old temporary cache, recapture the range on
  Maya's **预览** page with **缓存播放** and **捕获并上传**.
- **Roll back.** Drag the previous Maya component's `install.mel` into Maya. If
  the previous release has no `install.mel`, first delete the files listed
  under removal, then install it as its instructions describe. Restore the
  previous Unreal plugin build and reconnect.
- **Remove the Maya component.** Close Maya and delete `modules/MtoULiveLink.mod`
  from your Maya user directory. If `modules/MtoULiveLink` contains the
  `.mtou_module_copy` marker, you can also delete that installed copy.
  Reopen Maya and delete the MtoU shelf button.

## Prepare your character

Check the bones that deform each enabled Unreal mesh. Maya needs those bones
and every parent up to the root, including intermediate groups. Names and
parent relationships must match. Unused exported branches do not block a connection.

Maya bones on different branches can share a short name. If Unreal appends
a numeric suffix or `_` followed by exactly 32 hexadecimal digits to the full
short name on import, MtoU looks for a unique match under the matched parent
and reports the mapping. Each Unreal bone can have only one Maya driver.
If two Maya bones under the same parent send the same name, rename one in Maya.

To set the character, select just the deformation root joint. The outfit
consists of the visible meshes skinned to that skeleton. Meshes hidden by
their own visibility, an ancestor, LOD visibility or a visibility override
do not contribute BlendShapes. Visible Template and Reference meshes do.
**选择 Display 控制器** affects only the outfit label. If MtoU recognizes a
single Display enum, the panel uses its label. Otherwise it lists the mesh
names in sorted order.

- For garment preview, prepare a **Preview Static Mesh** aligned with the
  Primary Driver garment. Keep garment and non-garment geometry in separate
  imported material slots.
- To preview BlendShapes, match the Maya BlendShape names to the Unreal Morph
  Target names. **动画** applies matching BlendShapes automatically. For **模型**,
  enable **传递 BS** on Maya's **连接** page.

### Separate character parts

When one character is delivered as several Skeletal Meshes, assign the garment
source as the Primary Driver and add the other meshes under **Additional Parts**
on the Binding. All enabled parts move and appear together over one connection.

- Only the Primary Driver supplies garment resolution, weight transfer, and
  **Preview Morph transfer**.
- Give each part a name, its Skeletal Mesh, and an **Enabled** flag. All meshes
  must share one **Skeleton** asset. Shared bones needed for skinning across
  any LOD, including their ancestors, must agree in hierarchy and reference pose.
  A part's own secondary bones receive Maya animation even when the Primary
  does not contain them. Disabled parts add no bone requirements.
- When you add clothing and secondary bones, import the new clothing and update
  the enabled parts. Update older meshes only if their own bind pose or weights
  changed. A missing required Maya bone or an incompatible shared bone blocks
  the connection. The message identifies the affected part and bone.
- A Morph Target unique to one part still receives animation. Morph Targets
  with the same name on several parts receive the same value.
- Enabling or disabling a part ends the current session. So does adding,
  removing or replacing an enabled part or changing its Skeletal Mesh.
  MtoU reconnects automatically to the same character and targets and keeps
  the generated garment preview. Renaming or reordering parts or editing a
  part that stays disabled leaves the connection open.
- Click **刷新预览** (Refresh Preview) after changing the Primary Driver, the
  Preview Static Mesh, the **Driver Garment Slot Override** or relevant imported data.

## First connection

1. In Unreal, open **Tools > MtoU Live Link**. **首次设置检查** (First setup
   check) shows the MtoU listener, Binding Actors in the level, the Maya
   connection, and what to do for each outstanding step.
2. Create an **MtoU_LiveLink Binding** asset and assign its **Primary Driver
   Skeletal Mesh**. Add any separate meshes under **Additional Parts**.
   Drag the asset from the Content Browser into the level.
3. For a single character, MtoU can choose the Actor automatically if the
   level has only one Binding Actor. If there are several, select the main character's Actor
   and click **配对为主角色** under **Maya 对象配对** in Details. For a second
   object, click **配对为副对象** on its Actor.
4. In Maya, click the **MtoU** shelf button. Select the deformation root joint
   and click **设置角色** on the **连接** page.
5. Switch the workflow to **动画** and click **连接** in the header. Pose, scrub,
   or play in Maya to preview the result in Unreal.

When you finish previewing, click **断开** in the Maya header. Unreal restores
the character's previous animation driver and update settings.

To find a Binding Actor in the level, use **选中** to select it or **定位** to
frame it in Unreal. Maya's **连接** page shows the character, outfit, root path
and counts of bones, BlendShapes and outfit meshes. Hover a shortened name or
path to read it in full. To change the root, select the new root and click
**重设**. You can also use **选择 Display 控制器** or click **选中重名骨骼** when
Maya reports duplicate names. On the same page, the **副对象** section shows
**设为副对象** until you set a second object, then **移除副对象**.

In the primary Binding Actor’s **预览控制 > 角色坐标**, **关卡坐标** is the default.
The character follows its placement in Maya, including animation on parent
groups. Moving, rotating or scaling the Binding Actor leaves the connected
preview in place. Choose **以 Binding 为原点** to preview origin-based animation
at the Actor’s placement, as in earlier releases. The level saves each Binding
Actor's choice separately. During a connection, both the character and any
second object use the primary Actor's setting.

In **关卡坐标**, you can import the mesh and its animation together or import
the mesh in its bind pose and add the animation separately. If Unreal imports
an unweighted root in the wrong pose, MtoU corrects it when the original FBX
and the character's skinned bones both confirm the binding pose. Keep the
original FBX available if you rely on this correction. If MtoU cannot verify it,
the preview uses the Unreal reference orientation.

You can dock, close, and reopen the Unreal panel. Its position is saved with the
editor layout. Closing it leaves the connection and cached playback running.
Use the Binding Actor's Details panel for asset settings, garment comparison,
and refreshing or deleting the generated preview.

The header stays visible on all four pages (**连接**, **预览**, **相机**, **诊断**).
It shows the connection state, who controls time, the character and outfit,
and the scene frame rate or current frame. In live preview, the link from M
(Maya) to U (Unreal) shows how many frames were sent in the last second.
During Cached Playback the header reads **UE 播放**. When the sequence follows
Maya it reads **Maya 控制时间**. Use **连接** or **断开** from any page. Hover a
disabled button to see why it is unavailable.

### Settings per scene

Maya remembers the workflow, **传递 BS**, **出错时弹窗提示**, transmission limit,
capture range and its start/end frames, and the roots and selected Display
controllers for the character and second object. These settings are stored in
your Maya preferences by scene file path. An unnamed scene keeps them for the
current panel session, and the first save or Save As carries them to the new
path. Opening a scene or reopening the panel or Maya restores and checks its
settings. If updating a reference changes a recorded path, check **诊断** and
set the missing root or Display controller again. Saved settings leave the
scene file untouched.

### Diagnostics and performance

Open **诊断** to see **最近一次操作**, with the error code, full message and
recovery steps when available. **此前的连接差异** shows earlier BlendShape
differences or bone-name mappings. **完整诊断** opens a
resizable window with the same latest result at the top and the connection,
character, performance, camera and sequence status below. It refreshes as
results arrive. Scroll long messages and select text to copy it with Ctrl+C.
**出错时弹窗提示** controls popups for connection warnings, failed connections
and unexpected disconnections. Repeated warnings appear once per connection,
and the results are always recorded in **诊断**.

Real-time preview sends new poses when the evaluated pose changes and skips
identical samples while the character is still. Under **性能**, Maya shows
sampling and measured **UE 应用** time beside the scene's time budget per frame.
It also shows the actual send rate, the number of pending frames replaced by
newer ones, and Unreal's editor frame rate. A dash means a reading is
unavailable, for example before Unreal has displayed its first pose.
**完整诊断** shows the host, loaded plugin and protocol versions for each side.
A version or host reading the peer does not supply also appears as a dash.

In Unreal's **MtoU Live Link** panel, recent diagnostics show the error code,
Chinese explanation, next step, and the last reason the connection ended.
When readings are available, **实时预览性能** shows parse, retarget and application
times, pose application rate, and editor frame rate. **复制完整诊断** copies the
plugin and protocol versions, setup checks, current session, and original
technical details. The same button is in the Binding Actor's **高级设置与诊断**.

While connected, Unreal keeps updating in the background, including when Maya
is in front. The running status shows **连接期间 UE 在后台保持更新**. Disconnecting
restores normal background throttling and viewport realtime behavior. Your
**Use Less CPU when in Background** preference and viewport Realtime setting
stay unchanged. A minimized editor does not draw its viewport.

## Changes while connected

Changing only a label, reordering parts or comparing garments keeps the
connection open. Switching Template or Reference display styles also keeps
the connection open if the same meshes remain visible.

**When does MtoU reconnect automatically?**

If you keep the same Maya character and Unreal targets, the following changes
end the old session and start a new connection with the latest settings.

- Change which outfit meshes are visible, switch between **动画** and **模型**
  or change **传递 BS**.
- Change which **Additional Parts** are enabled or which Skeletal Mesh an
  enabled part uses.
- Change **角色坐标** on the primary Actor. Switching coordinates keeps the
  generated garment preview.
- Change or reimport relevant Driver or Preview inputs. The same rules apply
  when you undo or redo any of these changes.

While both hosts show **正在重新连接**, **连接** is disabled. Click **断开** to
cancel. Status and diagnostics show differences that still allow preview
as well as failures. Maya won't ask you to confirm. Preparing the old session
takes up to 5 seconds. The entire operation has a 32-second limit. Further
edits do not extend either limit. A failure or timeout stops the operation
without retries.

Automatic reconnection clears the old cache and stops the sequence from
following Maya. A successful connection returns to real-time preview.
Recapture the animation for Cached Playback or click **开始联动** to resume
following Maya.

**When do I need to reconnect manually?**

- In Maya, clicking **重设** disconnects you first, even if you select the
  same root again. Deleting or unloading the root, opening or creating a scene,
  or closing the Maya panel also ends the connection.
- In Unreal, changing or closing the level, deleting or replacing a connected
  Actor, changing its Binding instance or changing the pairing also ends the
  connection. Recreating an object with the same name won't restore it.
- Further edits won't reconnect you after a manual disconnect, network loss,
  failed reconnection or Unreal restart.

Check the reason in the Maya panel, Unreal's **MtoU Live Link** panel or Actor
Details. Correct the problem and click **连接** in Maya.

For **模型**, click **刷新预览** (Refresh Preview) after changing the Primary
Driver, Preview Static Mesh, **Driver Garment Slot Override** or relevant
imported data. Automatic reconnection stops if the garment preview isn't ready.
MtoU won't refresh it for you. A manual refresh also ends the connection,
so click **连接** when it finishes. **动画** doesn't require a ready garment preview.

## Animation preview

Use **动画** for real-time character preview. On Maya's **预览** page, choose
**实时** and set **传输上限** to 15, 20, 24, 30, or 60 fps. During playback, Maya
uses the lower of this limit and the scene frame rate.

To capture part of an animation, choose **缓存播放** on the same page. Under
**捕获范围**, choose **播放范围** to use Maya's current playback range, or choose
**自定义** and enter integer start and end frames. Click **捕获并上传** and wait
for the cache to show 缓存已就绪. **取消捕获** is available while capture is in
progress. The range includes both endpoints and the scene frame rate is fixed
when capture starts. Capture leaves Maya's playback range as it was. Single
frames and negative start frames are supported. If the scene frame rate changes
during capture, start the capture again at the desired rate.

In Unreal, open **常用操作** in the **MtoU Live Link** panel to see the source
frame range, frame rate, current applied source frame and cache state.

- Click **播放** to start from the first frame. Playback ends on the last frame.
  Click **停止** to end playback early and keep the cache and current pose.
  After playback stops or finishes, click **再次播放** to replay the cache.
- **暂停** holds the current pose and cache for as long as you need. **继续**
  resumes from that pose without replaying the paused time.
- To inspect one frame, enter an integer Maya source frame sampled in this
  capture beside **定位**, then click **定位**. Unreal displays the frame and
  pauses. If the seek fails, check **最近诊断** and retry within the displayed range.
- **循环播放** returns to the first frame after the last and shows the current
  round. Turning it off lets the current round finish. Seeking and looping
  both use the uploaded cache.

Maya's **预览** page shows the cache status during capture, upload, playback,
pause, seek and loop, and when the cache is ready, stopped or failed. A run
that finishes after a seek or a loop round is reported as 播放段完成.

To review a different range, set it in Maya and click **捕获并上传** again.
Unreal ends the old playback before sampling begins. Switch back to **实时**
to clear the Unreal cache and resume live poses. After a connection loss,
reconnect. If Maya still has a complete, compatible local cache, choose
**缓存播放** and click **上传保留缓存**.

A capture has a 20,000-frame limit and a 1 GiB upload limit. Choose a shorter
range if you exceed a limit. Invalid ranges fail before sampling. Sampling or
upload failures return to real-time preview and show the reason. A playback
failure retains the complete UE cache for another attempt.

## Import cameras from Unreal

Use a Maya scene set to centimeters. Update cameras directly while connected.
Use a file to include scene geometry or work offline.

### Update while connected

1. Open the Level Sequence in Unreal. On Maya's **相机** page, check the level
   (**关卡**), loaded sublevels (**子关卡**) and sequence (**序列**). Pause Maya
   playback. If using Cached Playback, select **实时** on the **预览** page and
   wait for Unreal to clear the cache. You can update cameras while a sequence
   follows Maya.
2. Click **更新相机** to get the current sequence's cameras. The first import
   creates them at the default resolution shown in Unreal's export window.
   Subsequent updates from the same sequence reuse the imported resolution,
   update cameras in place and keep any imported geometry. Cameras from another
   sequence are never overwritten. Open their source sequence in Unreal to update them.
3. When shots or cuts in the same sequence change, Maya displays
   **UE 相机有更新**. Click **更新相机** when you want to apply the changes.
   Undoing the edits in Unreal to match the last import clears the notice.
   If you change Maya's frame rate, render resolution or pixel aspect ratio
   while waiting, the update is canceled and your settings are preserved.
   Click **更新相机** again when you want to use the camera package settings.

### Import from a file

1. Open the Level Sequence in Unreal and click **导出相机到 Maya** in Sequencer.
   You can also open **Tools > MtoU Live Link** and click **导出相机到 Maya…**.
   Choose a destination and output resolution. To include scene geometry,
   enable **同时导出场景** and check the objects you want.
2. In Maya, open **相机 > 从文件导入相机…**. Choose the package directory or its
   `shot_package.json`. Keep `scene.fbx` beside the JSON when the package
   includes geometry. You can export and import without a connection or
   Binding Actor.

### Check the result

In Maya, look through `MtoU_MasterCamera` in the `MtoU_Cameras` group to play
through cuts, or choose an individual shot camera. Both import methods use the
Unreal display frame numbers and set the scene frame rate and render resolution
to the package values. Check the before and after values, the largest framing
difference and approximate effects in **相机** or **诊断 > 完整诊断**. Maya
highlights differences above 2 px and still imports the cameras.

Reimport a package from the same Level Sequence to update the existing
cameras in place. The result lists any shots retained from a previous import.
An included FBX adds geometry at its world transforms, as with Maya's
**File > Import** in **Add** mode. Existing objects with matching names are
kept and the incoming objects are renamed. An included FBX replaces the
previously imported geometry. Maya's FBX import clears the existing undo and
redo history. A camera-only package keeps the previously imported geometry.
Use **显示导入场景** or **隐藏导入场景** to switch its visibility, or
**移除导入场景** to remove it after confirming. Save the Maya scene to keep the
imported cameras and geometry.

## Drive a Level Sequence from Maya

Use the Maya timeline to check animation and camera cuts in the Unreal level
viewport. While Unreal follows Maya, Maya keeps its camera, views, resolution
gate, playback state, playback range and undo history unchanged.

1. [Connect the character](#first-connection). Keep the Binding Actor in the level
   and out of the sequence. Open the Level Sequence in Unreal, stop playback
   and scrubbing, and keep a perspective level viewport open with cinematic
   control allowed. Match the Maya frame rate to the sequence display rate.
   After Cached Playback, select **实时** on Maya's **预览** page and wait for
   Unreal to clear the cache.
2. If the character already appears in the shot, open **Maya 对象配对** in
   the Binding Actor's Details. Click **替换角色（可选）** and choose the
   original character from **当前序列中的角色** or **关卡中的角色**. While
   following Maya, the level viewport hides only that character. Choose
   **不替换角色** to keep the original visible. The choice lasts for this
   editor session. It leaves the level, sequence and original tracks unchanged.
3. On Maya's **相机** page, verify the Unreal level, loaded sublevels,
   sequence and character to replace. To compare framing, use **关卡坐标**,
   [import or update the cameras](#import-cameras-from-unreal) and look
   through `MtoU_MasterCamera` in Maya. Compare the area inside the resolution
   gate. If an extra surface appears on one prop in Maya, check whether both
   views show backfaces.
4. Click **开始联动** under **相机 > Sequence 联动** in Maya, or **开始跟随 Maya**
   under **Tools > MtoU Live Link > 序列跟随** in Unreal. When the status reads
   **Maya 控制时间**, scrub or play in Maya. Unreal shows the character pose
   and sequence on the same frame and follows the sequence's camera cuts.
   Frame numbers match directly, including negative and fractional frames.
   There is no offset for the sequence start.
5. Click **结束联动** in Maya or **停止跟随** in Unreal. The original character
   returns to its usual visibility and your Maya character stays in real-time preview.
   Click **断开** in Maya to end the connection.

Scrubbing or playing the sequence in Unreal, or piloting another actor in a
cinematic viewport, shows **已停止跟随，UE 正在控制序列** on both hosts.
Stop the manual operation and click **开始联动** to resume on the same
connection. Switching or closing the sequence or changing the replacement
also stops following. If a subsequence is isolated, return to the root
sequence or turn off isolation before starting again.

## Second object

Choose the **动画** workflow to preview one independent skeletal prop or a
second character alongside the main character in real-time preview and while
the sequence follows Maya.
Without a second object, every workflow stays as described above.

1. Place a second Binding Actor and click **配对为副对象** under **Maya 对象配对** in Details.
   Pair the main character’s Actor with **配对为主角色**. Both use the primary
   Actor’s **角色坐标**. With **关卡坐标**, you can place the two Actors anywhere
   and each object follows its own Maya root. With **以 Binding 为原点**,
   match the two Actors’ location, rotation and scale before connecting.
2. In Maya, select the object's root joint. In **连接**, click **设为副对象**
   under **副对象**. You can select its Display controller with the root to
   supply an outfit label.
3. Connect as usual. Unreal shows both objects on the same Maya frame. To
   replace two original characters in the sequence, choose a different
   **替换角色** for each Binding Actor.
4. To continue with the main character only, click **移除副对象** on Maya's
   **连接** page or in the second Actor's Details. The sequence stops following
   Maya and the main character continues in real-time preview without reconnecting.

Changing the second object ends the entire connection. So does replacing the
Binding instance, changing or clearing the pairing, or deleting either Actor
in the connected set. Click **连接** in Maya to reconnect. Input changes on
the same objects can reconnect automatically as described
under [Changes while connected](#changes-while-connected). Other Binding Actors
in the level do not follow Maya. With **以 Binding 为原点**, each preview
follows its own Actor during regular real-time playback. Keep both Actors at the
same location, rotation and scale before and while the sequence follows Maya.
Cached Playback and the Model workflow support one character. Remove the
second object first.

## Garment model preview

1. On the Unreal Binding, assign the garment **Preview Static Mesh**.
2. Click **刷新预览** (Refresh Preview) on the Binding Actor. Wait for the preview
   status to show ready, warning or failed. The connection has a separate
   status. If the refresh fails, the panel explains why in Chinese. Expand
   **高级设置与诊断** to inspect and copy the original error. The rest of the
   Driver character remains visible.
3. On Maya's **连接** page, select **模型** and check the outfit and **传递 BS**.
   Click **连接** in the header.
4. Pose the character in Maya to inspect garment deformation in Unreal.
5. In the Binding Actor's **预览控制**, click **显示原始服装** and **显示生成服装**
   to compare the same pose under the same actor transform, camera, and light.
   The body and enabled Additional Parts remain visible.

You can compare garments once the Generated Preview is ready. If the buttons
are disabled, check the preview status or hover over a button for instructions
on refreshing or correcting the inputs. If the preview failed or became invalid
and the panel shows 当前显示：原始角色, you can inspect the original character
but cannot compare the two garments.

## Common problems

| Problem | What to do |
| --- | --- |
| Does Unreal keep updating when Maya is in front? | During a connection, Unreal keeps background editor and viewport updates active. You can leave **Use Less CPU when in Background** enabled. Disconnecting restores your normal background behavior without changing that preference or viewport Realtime. A minimized editor does not draw its viewport. |
| Maya reports an incomplete MtoU_LiveLink install | The message names the missing file. Extract the whole Maya component again, drag its `install.mel` into a Maya viewport, then restart Maya. |
| The MtoU button still opens the earlier version after installation | Restart Maya to unload the previous version. |
| Maya reports 连接失败 · 插件协议版本不匹配 | Check **诊断 > 完整诊断** or the popup for the versions loaded on both hosts. Missing values appear as a dash or 未知（对端未提供）. If an older Maya component only says “Maya 与 UE 插件版本不匹配”, search Unreal's Output Log for `another protocol version`. Reinstall both components from the same release or development build, restart both hosts and reconnect. |
| A character appears at a different spot after upgrading | Use **关卡坐标** to match the Maya scene, or switch to **以 Binding 为原点** on the primary Actor to preserve origin-based placement. For a Maya scene whose display units are metres or another non-centimetre unit, review any Actor offsets or scale added to compensate for the old unit conversion. |
| Skeleton mismatch | Click **复制完整诊断** and check the first unmapped Maya bone's full path and parent. The report also lists the counts of blocked Maya descendants and unreached Unreal bones, plus any suggested import rename. If two Maya bones claim the same required Unreal bone, rename one in Maya. Then check the selected Maya root, the hierarchy and whether the Unreal Driver mesh is up to date. |
| An Additional Part is rejected | **复制完整诊断** captures the part and the reason. Check the shared **Skeleton** asset, the reported required bones and their parent chains in Maya, and the shared reference poses. If skin weights cannot be read, rebuild or reimport the mesh with CPU skin data available. |
| Preview refresh fails | Check mesh alignment and separate garment/body material slots. Correct the reported issue and refresh again. |
| Auto garment selection rejects an intentionally reduced mesh | Inspect the source for duplicates or mixed garment/body slots. If the reduction is intentional, set **Driver Garment Slot Override** on the Binding to the garment's separate slots, then refresh and inspect the result. |
| BlendShapes do not appear | Check that the Maya BlendShape and Unreal Morph Target names match. Check the current outfit and the results on **诊断**. **动画** applies matching BlendShapes automatically. Only **模型** needs **传递 BS** enabled on Maya's **连接** page. Click **刷新预览** after changing the Model preview's source assets. |
| The sequence cannot start following Maya or stops on one frame | Match the frame rates, allow cinematic control in a perspective level viewport and confirm the sequence has a camera at this frame. Check the Camera Cuts track and camera binding, then click **开始联动** again. |
| The camera package is too large for **更新相机** | Use **导出相机到 Maya** in Unreal, then [import the package from a file](#import-from-a-file) in Maya. |
| The same character appears twice in Unreal | Choose the original character to replace under **Maya 对象配对** on the Binding Actor, then start following again. See [Drive a Level Sequence from Maya](#drive-a-level-sequence-from-maya). |
| Connection stops after a change | If the character and targets are unchanged, check why automatic reconnection stopped. For **模型**, click **刷新预览** after changing or reimporting garment preview inputs. Click **连接** in Maya after a manual refresh, a change of character or target, a manual disconnect or a failed reconnection. See [Changes while connected](#changes-while-connected). |

Keep the connected Binding Actor in the level and the level loaded during
preview. Deleting the Actor or unloading its level ends the connection. MtoU
won't substitute another Actor when reconnecting. Placing, refreshing or
deleting an unconnected Binding Actor leaves the current targets unchanged.

## License

Copyright (C) 2026 Alexis-Li. MtoU Live Link is free software under the
[GNU General Public License, version 3 only](LICENSE), with the additional
permission and terms in [NOTICE](NOTICE), and comes with no warranty. You may
use and modify it freely, commercially or inside a company. If you give a copy
to anyone else, keep the notices, provide the source, mark your changes and do
not present a modified version as the original. Both archives contain `LICENSE`
and `NOTICE`. The notice is also under **关于** on Maya's **诊断** page and in
the plugin's entry in Unreal's **Edit > Plugins**.

## Further reading

- [Changelog](CHANGELOG.md)
- [Documentation index](docs/README.md)
