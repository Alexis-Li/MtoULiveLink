# MtoU 架构导航

本文是当前代码的入口与职责地图。术语由 [CONTEXT](../CONTEXT.md) 定义，
产品范围由 [roadmap](roadmap.md) 维护，任务要求在 Issue 中，完整线上契约在
[protocol](../protocol/README.md)。本文不重复这些定义，也不替代相关 ADR。

## 两端边界

```text
Maya 场景与面板 → 角色快照、整组姿势 → Streaming session
                                          ↕ 线上协议
MtoU 监听与会话 → 连接协商 → Binding / Actor → 当前关卡整组显示
                               ↕
                     Editor 预览生成与 Sequencer 联动
```

Maya 与 Unreal 分别安装，通过线上协议和离线相机包协作，各自读取共同契约定义的数据。
`protocol/`、`docs/`、`tools/`、`tests/` 不随插件安装。协议语料是双端检查输入，
不是共享运行时。运行时行为与 UE 编辑器专用行为分属两个模块。

## Maya 入口与状态

以下文件位于 `maya/MtoULiveLink/scripts/`：

| 入口 | 职责与排查方向 |
| --- | --- |
| `MtoULiveLink.py` | 用户及工具架启动入口，唤起唯一主窗 |
| `mtou_livelink/controller.py` | 无窗口的 Maya 操作入口。协调场景、连接、缓存、联动、离线相机导入和资源释放，向面板提供状态快照 |
| `mtou_livelink/scene.py`、`../native/maya_pose.cpp` | Character scene、角色快照和原生采样。Maya 主线程读取求值后的世界矩阵、曲线及可见性；输入变化时更新对象和属性引用。实时、缓存及联动共用此入口 |
| `mtou_livelink/session.py` | Streaming session、实时内容去重和采样统计。发送线程只处理已采样数据、会话协议和截止时间，记录实际发送 |
| `mtou_livelink/protocol.py`、`pose_wire.py` | 控制消息与整组姿势的构造和验证；契约正文在 protocol/ |
| `mtou_livelink/cache.py` | 本地临时缓存的捕获、完整性、时间恢复和上传 |
| `mtou_livelink/linkage.py`、`timecontrol.py`、`link_host.py`、`link_camera.py` | 联动会话、时间控制与临时联动相机的宿主管理 |
| `mtou_livelink/camera.py`、`shot_package.py` | 无宿主依赖的相机数学、相机包校验、关键帧计划及画框偏差计算 |
| `mtou_livelink/camera_import.py` | Maya 相机包事务、相机和附带场景的持久节点、导入摘要读回、场景显隐和移除 |
| `mtou_livelink/preferences.py` | Maya 用户偏好中的场景设置，按规范化的场景路径分开保存 |
| `mtou_livelink/diagnostics.py`、`strings.py` | 最近操作结果和中文界面、诊断与恢复文案 |
| `mtou_livelink/ui/`、`qt_compat.py` | 原生 Qt 四页主窗和完整诊断窗口，Qt 绑定和 Maya 主窗包装集中在兼容层 |

排查时从面板动作追到控制器、对应会话及场景资源的所有者。控制器在换场景前释放旧资源，在换完后恢复设置。
控制器在启动和换场景后读取当前场景的相机导入摘要，并在显式导入或管理附带场景后刷新。
关闭面板时释放窗口、回调、scriptJob 与联动临时资源。离线导入的相机、附带场景和显示层随 Maya 场景保存。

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
| `MtoULiveLink` / `MtoUCacheSession.*`、`MtoULinkageSession.*` | 缓存会话持有已验证记录和本地播放时钟；联动会话调度镜头时间目标与对应回传。两者均以组件实际显示为完成依据 |
| `MtoULiveLinkEditor` / `MtoULiveLinkPreview.cpp`、`MtoUDriverGarmentSurface.*` | 编辑器预览生成及 Driver garment surface 解析 |
| `MtoULiveLinkEditor` / `MtoULinkageEditor.*` | 编辑器联动边界和临时联动相机按主 Actor 实际摆放的换算 |
| `MtoULiveLinkEditor` / `MtoUShotPackage.*` | 离线相机包的结构、指纹、序列化、校验和文件写入 |
| `MtoULiveLinkEditor` / `MtoUSequenceCameraSampler.*` | 序列求值、逐帧镜头和关卡世界相机采样，供相机包导出与联动共用 |
| `MtoULiveLinkEditor` / `MtoUShotSceneExport.*` | 已加载关卡的几何选择、三角面统计、编辑器选择恢复与场景 FBX 导出 |
| `MtoULiveLinkEditor` / `MtoUShotExportWindow.*` | Sequencer 工具栏和独立面板的相机包导出入口；窗口管理目录、分辨率和场景选项 |
| `MtoULiveLinkEditor` / `MtoUPanel.*` | 工具菜单和可停靠面板，读会话快照并调用会话级操作 |
| `MtoULiveLinkEditor` / `MtoUSetupCheck.*` | 当前编辑器关卡的 Binding Actor、首次设置判断、选中与定位 |
| `MtoULiveLinkEditor` / `MtoUDiagnostics.*` | 共享状态显示、错误码中文词典、界面操作诊断与完整诊断复制 |
| `MtoULiveLinkEditor` / `MtoULiveLinkActorDetails.*` | Actor 资产配置、角色组成、角色坐标、预览操作与镜头联动配对 |

修改状态前核对调用者、线程边界和资源所有者；不要在面板或下游显示处复制会话
状态或绕过统一终止路径。Actor/Binding 分类输入变化与主体更换并请求终止；
缓存与联动各自恢复资源，当前会话在两端准备完成后才授权新连接。主线程在
目标关卡每个引擎帧最多尝试一次整组显示。结束接管时，显示层归还组件原先的
动画驱动和更新设置，联动按其资源所有权归还时间与轨道。UE 独立面板和
Actor Details 共用 Actor 状态显示与诊断格式。面板只观察会话并向 Runtime 请求操作，
关闭时由编辑器管理窗口布局，Runtime 继续持有连接、缓存与配对。Editor 保存最近一次
界面操作拒绝，完整诊断从 Runtime 快照和这条界面结果取原文。Public 头文件仅承载有意提供的接口。

## 常用决定与验证入口

- 预览网格保持瞬态：[ADR 0001](adr/0001-keep-preview-meshes-transient.md)。
- 输入变化结束流：[ADR 0002](adr/0002-end-streaming-when-preview-inputs-change.md)。
- 网格处理仅使用公开 API：[ADR 0006](adr/0006-use-only-public-mesh-processing-apis.md)。
- Preview Morph transfer：[ADR 0010](adr/0010-project-driver-morphs-during-preview-refresh.md)。
- 缓存完整上传后播放：[ADR 0013](adr/0013-upload-the-cache-before-local-replay.md)。
- 单一时间权威与整组姿势：[ADR 0014](adr/0014-one-time-authority-and-staged-pose-groups.md)。
- 世界矩阵传输与整组显示：[ADR 0016](adr/0016-apply-complete-world-matrix-pose-groups.md)。

默认检查见 [AGENTS](../AGENTS.md)，真实宿主与生产夹具验收见
[testing](testing.md)，完整文档与 ADR 索引见 [docs/README](README.md)。
