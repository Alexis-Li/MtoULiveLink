# MtoU 产品范围与下一阶段

当前正式版为 [1.2.0](https://github.com/Alexis-Li/MtoULiveLink/releases/tag/v1.2.0)（2026-12-29）。[1.1 里程碑](https://github.com/Alexis-Li/MtoULiveLink/pull/72)随 1.2.0 一起交付，未单独发布。从 1.0.0 升级请参阅[升级说明](../CHANGELOG.md#120---2026-12-29)和[手册](../README_CN.md)。其他资料见[文档目录](README.md)。

## 1.2.0 已发布功能

- **实时预览**　Animation 可在主角色之外再预览一个骨骼道具或副角色。Model 仅支持单角色。Additional Parts 属于同一角色的组成。
- **姿势传输与显示**　实时预览、缓存和 Sequence 联动使用同一套骨骼与表情记录。UE 直接更新 Binding Actor 上的完整姿势，连接独立于引擎 Live Link（[ADR 0016](adr/0016-apply-complete-world-matrix-pose-groups.md)）。
- **角色坐标**　默认让 Maya 的角色世界坐标对齐 UE 关卡。需要沿用旧摆放时，可在主 Binding Actor 选择 **以 Binding 为原点**（[#41](https://github.com/Alexis-Li/MtoULiveLink/issues/41)）。
- **缓存播放**　Maya 捕获并完整上传单角色缓存。在 UE 的 MtoU 面板中可以播放、暂停、定位、循环和停止（[ADR 0013](adr/0013-upload-the-cache-before-local-replay.md)）。
- **服装比较**　同一 Model 会话中切换原始服装与生成服装。
- **Sequence 联动**　在 Maya 拖动或播放，UE 在显示整组姿势时定位当前序列，按原生镜头切换。Binding 在关卡中顶替选定角色。停止跟随、手动操作 UE 时间轴或断开连接时恢复原角色。Maya 可在连接时查看关卡和序列，收到镜头变更提示后手动更新相机（[ADR 0014](adr/0014-one-time-authority-and-staged-pose-groups.md)）。
- **离线相机导入**　通过相机包将 UE Level Sequence 的相机单向导入 Maya，无需角色或连接。相机与可选场景模型使用 UE 关卡世界坐标，导入结果报告画框偏差和近似项。场景模型的导入效果与在 UE「导出选中项」后在 Maya 手动选择「添加」导入一致，可包含材质分配和外部图片路径引用（[#40](https://github.com/Alexis-Li/MtoULiveLink/issues/40)）。
- **Maya 面板**分为连接、预览、相机和诊断四页，按场景记住设置，并提供操作结果、性能和两端版本的诊断信息（[#47](https://github.com/Alexis-Li/MtoULiveLink/issues/47)）。

宿主为 Windows 64 位、Maya 2024 和官方原版 UE 5.7.4，仅编辑器内使用。1.2.0 使用[协议 v12](../protocol/README.md)，两端须来自同一发布版本或同一次开发构建。Unreal 压缩包包含官方原版编辑器的预编译插件和源码，纯蓝图项目无需编译即可安装（[#52](https://github.com/Alexis-Li/MtoULiveLink/issues/52)）。

## 持续约束

- 在 Maya 制作动画，以 UE 场景和镜头为准检查最终效果。沿用既有的导出、导入与 Sequencer 组装流程。产品不在 UE 中创建动画或预览资产。
- 独立道具和不同骨架角色不套用 Additional Parts，也不自动重定向。
- 指定根骨骼即可捕获角色。当前可见的蒙皮网格集合决定服装，Display 枚举仅作可选标签。
- 同一主体的真实输入变化会结束旧流，资源恢复后自动发起新的完整协商。更换主体、手动停止或失败后，用户都需重新发起连接。Model 仍需显式刷新才能达到 Preview readiness（[ADR 0002](adr/0002-end-streaming-when-preview-inputs-change.md)）。
- 预览网格保持瞬态（[ADR 0001](adr/0001-keep-preview-meshes-transient.md)）。

## 已知限制

- 仅从源码编译 UE 插件时，项目路径须全部使用 ASCII 字符。预编译插件可在含中文路径的工程中加载。
- 按真实时间推进的环境特效在倒拖时会继续前进，部分模拟效果跳帧后需要时间追上。
- 1.1 预览工作流联合验收未覆盖交互视口逐帧观察和生产规模下生成预览后的失败内存测量。
- [Sequence 联动 #50](https://github.com/Alexis-Li/MtoULiveLink/issues/50) 已在官方 UE 5.7.4 验证过场切换和[多部件角色的隐藏与恢复](https://github.com/Alexis-Li/MtoULiveLink/issues/67)。[原项目的对话和灯光事件](https://github.com/Alexis-Li/MtoULiveLink/issues/68)未验证，属于[通用版验收范围](testing.md#unreal-acceptance-scope)之外的项目逻辑。

## 发布后维护

截至 2026-12-29，[姿势验收与协议检查](https://github.com/Alexis-Li/MtoULiveLink/pull/77)已合入开发分支，未改变两端产品行为。以下三轮已立项，基础清理已实施，后两轮尚未开始。每轮独立验收，具体范围以工单为准。

1. [基础清理 #78](https://github.com/Alexis-Li/MtoULiveLink/issues/78)　移除无法触发的缓存确认、无调用的接口和无用打包配置，保留容量保护和安装包内容。
2. [连接与角色协商 #79](https://github.com/Alexis-Li/MtoULiveLink/issues/79)　对齐握手样例、骨骼匹配和会话状态检查，验证失败恢复后再移除旧接口。
3. [相机采样与导入 #80](https://github.com/Alexis-Li/MtoULiveLink/issues/80)　清理旧镜头联动的冗余处理，逐帧核对真实镜头的离线导入和在线更新效果。

## 下一阶段候选

[直接驱动关卡角色 #51](https://github.com/Alexis-Li/MtoULiveLink/issues/51) 暂缓调研。以下方向尚未立项。

- 多对象缓存播放，以及由 Sequencer 时间驱动的缓存；
- 更多对象（超过一个副对象）与更广的内容类型支持；
- 生成服装的预览刷新性能优化、固定检查姿势／书签、问题区域可视化；
- 新的动画交付流程或录制 UE 动画；
- PIE／打包运行、跨机器连接；
- 更多宿主版本认证（其他 Maya 版本、UE 版本或第三方引擎分支）。
