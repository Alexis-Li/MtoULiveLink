# MtoU 产品范围与下一阶段

当前正式发布为 [1.0.0](https://github.com/Alexis-Li/MtoULiveLink/releases/tag/v1.0.0)
（2026-10-30）。该版本的用法和协议见
[发布版手册](https://github.com/Alexis-Li/MtoULiveLink/blob/v1.0.0/README_CN.md)及
[协议 v11](https://github.com/Alexis-Li/MtoULiveLink/blob/v1.0.0/protocol/README.md)。
1.1 已验收并合入 `main`，跳过单独发布。1.2 从该里程碑继续，开发分支为
`dev/maya-led-preview`。当前用法、未发布变更和文档索引分别见
[手册](../README_CN.md)、[CHANGELOG](../CHANGELOG.md#unreleased)和[文档目录](README.md)。

## 1.2 开发范围

- **实时预览**：Animation 与 Model 两种工作流，单角色或主角色加一个独立
  骨骼对象（道具或副角色），Additional Parts 属于同一角色的组成。
- **姿势传输与显示**　实时预览、缓存和 Sequence 联动使用同一套骨骼与表情记录。
  UE 直接更新 Binding Actor 上的完整姿势，连接独立于引擎 Live Link
  （[ADR 0016](adr/0016-apply-complete-world-matrix-pose-groups.md)）。
- **角色坐标**：默认让 Maya 的角色世界坐标对齐 UE 关卡。需要沿用旧摆放时，
  可在主 Binding Actor 选择 **以 Binding 为原点**（[#41](https://github.com/Alexis-Li/MtoULiveLink/issues/41)）。
- **缓存播放**：Maya 捕获并完整上传单角色缓存。在 UE 的 MtoU 面板中可以播放、
  暂停、定位、循环和停止（[ADR 0013](adr/0013-upload-the-cache-before-local-replay.md)）。
- **服装比较**：同一 Model 会话中切换原始服装与生成服装。
- **Sequence 联动**　在 Maya 拖动或播放，UE 在显示整组姿势时定位当前序列，按原生镜头切换。
  Binding 在关卡中顶替选定角色。停止跟随、手动操作 UE 时间轴或断开连接时恢复原角色。
  Maya 可在连接时查看关卡和序列，收到镜头变更提示后手动更新相机
  （[ADR 0014](adr/0014-one-time-authority-and-staged-pose-groups.md)）。
- **离线相机导入**：UE 的 Level Sequence 通过相机包单向导入 Maya，独立于角色和连接。
  相机与可选场景模型使用 UE 关卡世界坐标，导入结果报告画框偏差和近似项。
  场景与 UE「导出选中项」后在 Maya 以「添加」方式手动导入一致，可含材质
  分配及外部图片路径引用（[#40](https://github.com/Alexis-Li/MtoULiveLink/issues/40)）。
- **Maya 面板**分为连接、预览、相机和诊断四页，按场景记住设置，并提供操作结果、
  性能和两端版本的诊断信息（[#47](https://github.com/Alexis-Li/MtoULiveLink/issues/47)）。

宿主为 Windows 64 位、Maya 2024 和官方原版 UE 5.7.4，仅编辑器内使用。
开发使用尚未发布的[协议 v12](../protocol/README.md)，两端须来自同一构建。

## 持续约束

- 最终效果以 UE 场景和镜头为准，动画在 Maya 制作；沿用既有导出、导入与
  Sequencer 组装流程，产品不在 UE 中创建动画或预览资产。
- 独立道具和不同骨架角色不套用 Additional Parts，也不自动重定向。
- 根骨骼即可捕获角色；衣服由当前可见的蒙皮网格集合确定，Display 枚举仅作可选标签。
- 同一主体的真实输入变化结束旧流，在恢复资源后自动发起新的完整协商；主体更换、
  手动停止或失败均需用户明确连接。Model 仍需显式刷新建立 Preview readiness
  （[ADR 0002](adr/0002-end-streaming-when-preview-inputs-change.md)）。
- 预览网格保持瞬态（[ADR 0001](adr/0001-keep-preview-meshes-transient.md)）。

## 已知限制

- 从含中文的路径编译 UE 插件源码会失败（MSVC 无法打开 PCH），属于工具链
  限制；已编译的插件可在此类工程中加载。
- 按真实时间推进的环境特效在倒拖时会继续前进，部分模拟效果跳帧后需要时间追上。
- 1.1 预览工作流联合验收未覆盖交互视口逐帧观察和生产规模下生成预览后的失败内存测量。

## 1.2 开发计划

[Sequence 联动 #50](https://github.com/Alexis-Li/MtoULiveLink/issues/50) 已合入开发分支，尚未发布。
已在官方 UE 5.7.4 验证过场切换和[多部件角色的隐藏与恢复](https://github.com/Alexis-Li/MtoULiveLink/issues/67)。
[原项目的对话和灯光事件](https://github.com/Alexis-Li/MtoULiveLink/issues/68)未验证，属于[通用版验收范围](testing.md#unreal-acceptance-scope)之外的项目逻辑。
[交付收尾 #52](https://github.com/Alexis-Li/MtoULiveLink/issues/52) 涵盖官方引擎预编译安装包和配套文档。
[直接驱动关卡角色 #51](https://github.com/Alexis-Li/MtoULiveLink/issues/51) 属于 1.2 之后的调研。
各项需求与依赖见[产品方向总工单 #43](https://github.com/Alexis-Li/MtoULiveLink/issues/43)。

## 下一阶段候选

以下方向尚未立项，排序和取舍由下一阶段的需求讨论决定：

- 多对象缓存播放，以及由 Sequencer 时间驱动的缓存；
- 更多对象（超过一个副对象）与更广的内容类型支持；
- 生成服装的预览刷新性能优化、固定检查姿势／书签、问题区域可视化；
- 新的动画交付流程或录制 UE 动画；
- PIE／打包运行、跨机器连接；
- 更多宿主版本认证（其他 Maya 版本、UE 版本或第三方引擎分支）。
