# MtoU 架构导航

术语见 [CONTEXT](../CONTEXT.md)，产品范围见[路线图](roadmap.md)，实时消息和离线相机包格式见[协议](../protocol/README.md)。

## 两端边界

```text
Maya 时间轴 → 主线程采样 → 实时姿势 → UE 主线程更新当前关卡 → 已显示帧驱动当前根序列
             ↳ 捕获并上传缓存 → UE 本地时钟回放
Maya 面板 ⇄ 连接与控制消息 ⇄ UE 监听与会话 ⇄ Editor 面板、角色选择与镜头
Maya 相机导入 ← 在线清单或离线相机包 ← UE 编辑器求值
```

两端分别安装。协议语料供双端测试使用，运行时各自解析消息和相机包。

## Maya 入口与状态

Maya 入口以 `maya/MtoULiveLink/scripts/` 为基准。

| 入口 | 职责与排查方向 |
| --- | --- |
| `MtoULiveLink.py` | 用户及工具架启动入口，唤起唯一主窗 |
| `mtou_livelink/install.py` | 按内容核对模块注册归属，生成安装计划，写入前复核配置 |
| `mtou_livelink/controller.py` | 区分场景保存的角色、副对象预设和本次参与的对象，协调场景切换、缓存、序列跟随、显式相机导入和资源释放，向面板提供状态快照 |
| `mtou_livelink/scene.py`、`../native/maya_pose.cpp` | 捕获 Character scene 并生成角色快照。Maya 主线程通过原生采样器读取求值后的世界矩阵、曲线及可见性。`_refresh_inputs` 在输入变化时更新对象和属性引用，比较新旧快照后把实际输入变化、换装或仅展示更新交给控制器的 `_on_scene_refresh`。实时、缓存及联动共用此入口 |
| `mtou_livelink/session.py` | 实时姿势去重、采样与发送统计。跟随期间还比较帧号与帧率。发送线程按序处理控制消息，待发实时姿势只保留最新一组 |
| `mtou_livelink/timeline.py` | 实时和缓存采样都从这里读取帧号与场景帧率，也可查询播放状态与范围 |
| `mtou_livelink/protocol.py`、`pose_wire.py` | 构造和验证控制消息与整组姿势。契约正文见 `protocol/` |
| `mtou_livelink/cache.py` | 统一捕获帧范围，记录捕获时间，管理临时缓存的完整性、时间恢复、上传与取消。兼容性检查无法识别所有关键帧编辑。`CachedPlayback.leave` 等待匹配的清除确认，释放时间控制权后将实际清除的上传和播放编号交给本次退出请求。面板通知失败会报警，不影响确认交付 |
| `mtou_livelink/sequence.py`、`timecontrol.py` | 当前关卡、跟随状态与相机请求。跟随期间继续实时采样，缓存播放期间暂停采样。控制器的 `_switch_notice` 处理联动预检与许可，`_finish_switch` 仅在原请求仍有效且上下文与清除结果匹配时启动。取消启动意图不撤回已提交的清除。回归见 `test_mtou_mode_flow.py` 和 [MayaSequenceHost](testing.md#productionsequence) |
| `mtou_livelink/camera.py`、`shot_package.py` | 无宿主依赖的相机数学、相机包校验、关键帧计划及画框偏差计算 |
| `mtou_livelink/camera_import.py` | 预览文件、场景设置和历史记录影响，写入前复核。管理 Maya 相机包导入事务和相机、附带场景的持久节点，读回导入摘要，控制场景显隐与移除 |
| `mtou_livelink/preferences.py` | Maya 用户偏好中的场景设置，按规范化的场景路径分开保存 |
| `mtou_livelink/diagnostics.py`、`strings.py` | 最近操作结果和中文界面、诊断与恢复文案 |
| `mtou_livelink/ui/`、`qt_compat.py` | 原生 Qt 四页主窗和完整诊断窗口，Qt 绑定和 Maya 主窗包装集中在兼容层 |

控制器在换场景前释放旧资源，换完后恢复设置。连接和相机导入变化时向 UE 提供当前来源与摘要。关闭面板会移除窗口、回调和 scriptJob。导入的相机、附带场景和显示层随 Maya 场景保存。

## Unreal 入口与状态

以下路径相对于 `unreal/MtoULiveLink/Source/`。实现文件在模块的 `Private/`，跨模块接口在 `Public/`。

| 模块 / 文件 | 职责与排查方向 |
| --- | --- |
| `MtoULiveLink` / `MtoULiveLinkModule.cpp`、`MtoULiveLinkSource.*` | Runtime 模块持有本机监听。网络线程收发、验包并限制排队的数据量，主线程独立于关卡处理控制消息 |
| `MtoULiveLink` / `MtoUPairing.*`、`MtoURestart.cpp`、`MtoURestartOperation.h` | 记录 Maya 对象与 Actor 的配对，复查连接对象身份，管理一次性重连许可、超时和停止原因 |
| `MtoULiveLink` / `MtoUPanelState.*` | 向面板分别提供监听服务状态、当前会话身份和阶段、诊断、缓存控制及结束预览接口。监听服务在连接期间仍可处于 `Listening`，判断旧会话是否结束需核对会话身份和阶段 |
| `MtoULiveLink` / `MtoULiveLinkProtocol.*`、`MtoUPoseWire.*` | UE 端控制消息和二进制姿势组验证 |
| `MtoULiveLink` / `MtoUConnectionNegotiator.*`、`MtoUPoseMath.*` | 根据角色快照和实际网格建立绑定与骨骼映射，在 UE 换算姿势并校核关卡坐标下的结构根 |
| `MtoULiveLink` / `MtoUPoseDisplay.*`、`MtoUPoseAnimInstance.*` | 目标 Editor World 内准备、提交、读回或恢复整组姿势，按实际网格和 LOD 驱动骨骼与 Morph |
| `MtoULiveLink` / `MtoULiveLinkBinding.cpp`、`MtoULiveLinkActor.cpp` | Binding 保存资产配置。关卡 Actor 管理角色坐标选项、摆放根、整组显示节点及恢复过程，并在当前预览就绪状态中保留本次服装冲突候选 |
| `MtoULiveLink` / `MtoUCharacterComposition.cpp` | Primary Driver 与 Additional Parts 的角色组成，提供各实际网格与各 LOD 的根骨骼校核证据 |
| `MtoULiveLink` / `MtoUCacheCommandQueue.*`、`MtoUCacheSession.*`、`MtoUSequenceFollow.*` | 管理缓存命令队列、缓存记录与播放时钟，处理跟随协商和修订号。每组姿势确认显示后才推进相应的时钟或序列 |
| `MtoULiveLinkEditor` / `MtoULiveLinkEditorModule.cpp`、`MtoUBackgroundUpdates.*` | 注册和卸载编辑器回调。连接期间临时阻止后台降频并请求关卡视口实时刷新，不改用户偏好 |
| `MtoULiveLinkEditor` / `MtoUStructuralRootImport.*` | 按网格的导入记录只读核对原始 FBX，提供绑定根、默认根和动作起始根姿势 |
| `MtoULiveLinkEditor` / `MtoULiveLinkPreview.cpp`、`MtoUDriverGarmentSurface.*` | 刷新前检查输入、编辑器预览生成及 Driver garment surface 解析。解析时记录冲突候选的区段和三角面数，供细节面板和完整诊断使用 |
| `MtoULiveLinkEditor` / `MtoUSequenceEditor.*`、`MtoUSequenceTargets.*`、`MtoUSequencePreview.*` | 管理当前序列和临时替换选择，预检联动条件，在视口中排除原角色，处理定位与锁镜。用户接管时结束跟随 |
| `MtoULiveLinkEditor` / `MtoUSequenceCameras.cpp` | 监测镜头编辑，比较同源相机摘要，处理显式更新请求 |
| `MtoULiveLinkEditor` / `MtoUShotPackage.*`、`MtoUSequenceCameraSampler.*` | 在线更新和离线导出共用序列求值、关卡世界坐标采样、校验、指纹和清单。离线发布复核目标和替换范围 |
| `MtoULiveLinkEditor` / `MtoUShotSceneExport.*` | 已加载关卡的几何选择、三角面统计、编辑器选择恢复与场景 FBX 导出 |
| `MtoULiveLinkEditor` / `MtoUShotExportWindow.*` | 从 Sequencer 工具栏或独立面板导出相机包。窗口管理目录、分辨率、场景选项及移除旧场景前的另存、替换与取消选择 |
| `MtoULiveLinkEditor` / `MtoUPanel.*` | 工具菜单和可停靠面板，读会话快照并调用会话级操作 |
| `MtoULiveLinkEditor` / `MtoUSetupCheck.*` | 当前编辑器关卡的 Binding Actor、首次设置判断、选中与定位 |
| `MtoULiveLinkEditor` / `MtoUDiagnostics.*` | 共享状态显示、错误码中文词典、界面操作诊断与完整诊断复制 |
| `MtoULiveLinkEditor` / `MtoULiveLinkActorDetails.*` | Actor 资产配置、角色组成、角色坐标、预览操作、对象配对与替换选择 |

同一角色的输入变化结束旧会话。两端都准备好后才允许新连接。显示层负责归还 Binding 组件原有的动画驱动和更新设置。结束跟随时 Editor 释放视口过滤和借用的锁镜，保持原轨道和角色资产不变。面板和 Actor Details 共读会话状态，关闭 UE 面板不结束连接。

## 设计与验证入口

默认检查见 [AGENTS](../AGENTS.md)，真实宿主与生产夹具验收见 [testing](testing.md)，完整文档与 ADR 索引见 [docs/README](README.md)。
