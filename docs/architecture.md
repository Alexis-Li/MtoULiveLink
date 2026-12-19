# MtoU 架构导航

本文是当前代码的入口与职责地图。术语由 [CONTEXT](../CONTEXT.md) 定义，
产品范围由 [roadmap](roadmap.md) 维护，任务要求在 Issue 中，完整线上契约在
[protocol](../protocol/README.md)。本文不重复这些定义，也不替代相关 ADR。

## 两端边界

```text
Maya 时间轴 → 主线程采样 → 实时姿势 → UE 主线程更新当前关卡 → 已显示帧驱动当前根序列
             ↳ 捕获并上传缓存 → UE 本地时钟回放
Maya 面板 ⇄ 连接与控制消息 ⇄ UE 监听与会话 ⇄ Editor 面板、角色选择与镜头
Maya 相机导入 ← 在线清单或离线相机包 ← UE 编辑器求值
```

Maya 与 Unreal 分别安装，通过线上协议和离线相机包协作，各自读取共同契约定义的数据。
`protocol/`、`docs/`、`tools/`、`tests/` 不随插件安装。协议语料是双端检查输入，
不是共享运行时。运行时行为与 UE 编辑器专用行为分属两个模块。

## Maya 入口与状态

以下文件位于 `maya/MtoULiveLink/scripts/`：

| 入口 | 职责与排查方向 |
| --- | --- |
| `MtoULiveLink.py` | 用户及工具架启动入口，唤起唯一主窗 |
| `mtou_livelink/controller.py` | 连接与工作流入口，协调场景切换、缓存、序列跟随、显式相机导入和资源释放，向面板提供状态快照 |
| `mtou_livelink/scene.py`、`../native/maya_pose.cpp` | Character scene、角色快照和原生采样。Maya 主线程读取求值后的世界矩阵、曲线及可见性；输入变化时更新对象和属性引用。实时、缓存及联动共用此入口 |
| `mtou_livelink/session.py` | 实时姿势去重、采样与发送统计。跟随期间还比较帧号与帧率。发送线程只使用已采样数据 |
| `mtou_livelink/protocol.py`、`pose_wire.py` | 控制消息与整组姿势的构造和验证；契约正文在 protocol/ |
| `mtou_livelink/cache.py` | 本地临时缓存的捕获、完整性、时间恢复和上传 |
| `mtou_livelink/sequence.py`、`timecontrol.py` | 当前关卡、跟随状态与相机请求，协调缓存和跟随的时间控制权 |
| `mtou_livelink/camera.py`、`shot_package.py` | 无宿主依赖的相机数学、相机包校验、关键帧计划及画框偏差计算 |
| `mtou_livelink/camera_import.py` | Maya 相机包事务、相机和附带场景的持久节点、导入摘要读回、场景显隐和移除 |
| `mtou_livelink/preferences.py` | Maya 用户偏好中的场景设置，按规范化的场景路径分开保存 |
| `mtou_livelink/diagnostics.py`、`strings.py` | 最近操作结果和中文界面、诊断与恢复文案 |
| `mtou_livelink/ui/`、`qt_compat.py` | 原生 Qt 四页主窗和完整诊断窗口，Qt 绑定和 Maya 主窗包装集中在兼容层 |

控制器在换场景前释放旧资源，换完后恢复设置。连接和相机导入变化时向 UE 提供当前来源与摘要。
关闭面板会移除窗口、回调和 scriptJob。导入的相机、附带场景和显示层随 Maya 场景保存。

## Unreal 入口与状态

以下路径相对于 `unreal/MtoULiveLink/Source/`，表内实现文件在模块的 `Private/`：

| 模块 / 文件 | 职责与排查方向 |
| --- | --- |
| `MtoULiveLink` / `MtoULiveLinkModule.cpp`、`MtoULiveLinkSource.*` | Runtime 模块持有本机监听。网络线程收发、验包并限制排队的数据量，主线程独立于关卡处理控制消息。会话协调双方身份、对象集合、时间权与一次性重连许可，记录终止原因 |
| `MtoULiveLink` / `MtoUPanelState.*` | Runtime 的公开面板快照与会话级缓存、结束预览接口 |
| `MtoULiveLink` / `MtoULiveLinkProtocol.*`、`MtoUPoseWire.*` | UE 端控制消息和二进制姿势组验证 |
| `MtoULiveLink` / `MtoUConnectionNegotiator.*`、`MtoUPoseMath.*` | 从角色快照和实际网格建立绑定及骨骼映射，在 UE 换算姿势、校核关卡坐标结构根 |
| `MtoULiveLink` / `MtoUPoseDisplay.*`、`MtoUPoseAnimInstance.*` | 目标 Editor World 内准备、提交、读回或恢复整组姿势，按实际网格和 LOD 驱动骨骼与 Morph |
| `MtoULiveLinkEditor` / `MtoUStructuralRootImport.*` | 按网格的导入记录只读核对原始 FBX，提供绑定根、默认根和动作起始根姿势 |
| `MtoULiveLink` / `MtoULiveLinkBinding.cpp`、`MtoULiveLinkActor.cpp` | Binding 资产配置，以及关卡 Actor 的角色坐标选项、摆放根、整组显示节点和恢复生命周期 |
| `MtoULiveLink` / `MtoUCharacterComposition.cpp` | Primary Driver 与 Additional Parts 的角色组成，提供各实际网格与各 LOD 的根骨骼校核证据 |
| `MtoULiveLink` / `MtoUCacheSession.*`、`MtoUSequenceFollow.*` | 缓存记录与播放时钟、跟随协商和修订号。每组姿势确认显示后才推进相应的时钟或序列 |
| `MtoULiveLinkEditor` / `MtoULiveLinkPreview.cpp`、`MtoUDriverGarmentSurface.*` | 编辑器预览生成及 Driver garment surface 解析 |
| `MtoULiveLinkEditor` / `MtoUSequenceEditor.*`、`MtoUSequenceTargets.*`、`MtoUSequencePreview.*` | 当前序列、临时替换选择、视口中排除原角色、定位与锁镜，用户接管时结束跟随 |
| `MtoULiveLinkEditor` / `MtoUSequenceCameras.cpp` | 监测镜头编辑，比较同源相机摘要，处理显式更新请求 |
| `MtoULiveLinkEditor` / `MtoUShotPackage.*`、`MtoUSequenceCameraSampler.*` | 线上、离线相机共用的序列求值、关卡世界坐标采样、校验、指纹和清单 |
| `MtoULiveLinkEditor` / `MtoUShotSceneExport.*` | 已加载关卡的几何选择、三角面统计、编辑器选择恢复与场景 FBX 导出 |
| `MtoULiveLinkEditor` / `MtoUShotExportWindow.*` | Sequencer 工具栏和独立面板的相机包导出入口；窗口管理目录、分辨率和场景选项 |
| `MtoULiveLinkEditor` / `MtoUPanel.*` | 工具菜单和可停靠面板，读会话快照并调用会话级操作 |
| `MtoULiveLinkEditor` / `MtoUSetupCheck.*` | 当前编辑器关卡的 Binding Actor、首次设置判断、选中与定位 |
| `MtoULiveLinkEditor` / `MtoUDiagnostics.*` | 共享状态显示、错误码中文词典、界面操作诊断与完整诊断复制 |
| `MtoULiveLinkEditor` / `MtoULiveLinkActorDetails.*` | Actor 资产配置、角色组成、角色坐标、预览操作、对象配对与替换选择 |

同一角色的输入变化结束旧会话。两端都准备好后才允许新连接。显示层负责归还
Binding 组件原有的动画驱动和更新设置。结束跟随时 Editor 释放视口过滤和借用的锁镜，
保持原轨道和角色资产不变。面板和 Actor Details 共读会话状态，关闭 UE 面板不结束连接。

## 常用决定与验证入口

- 预览网格保持瞬态：[ADR 0001](adr/0001-keep-preview-meshes-transient.md)。
- 输入变化结束流：[ADR 0002](adr/0002-end-streaming-when-preview-inputs-change.md)。
- 网格处理仅使用公开 API：[ADR 0006](adr/0006-use-only-public-mesh-processing-apis.md)。
- Preview Morph transfer：[ADR 0010](adr/0010-project-driver-morphs-during-preview-refresh.md)。
- 缓存完整上传后播放：[ADR 0013](adr/0013-upload-the-cache-before-local-replay.md)。
- Maya 时间轴与序列跟随：[ADR 0014](adr/0014-one-time-authority-and-staged-pose-groups.md)。
- 世界矩阵传输与整组显示：[ADR 0016](adr/0016-apply-complete-world-matrix-pose-groups.md)。

默认检查见 [AGENTS](../AGENTS.md)，真实宿主与生产夹具验收见
[testing](testing.md)，完整文档与 ADR 索引见 [docs/README](README.md)。
