// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUDiagnostics.h"

#include "MtoULinkage.h"
#include "MtoUCharacterComposition.h"
#include "MtoUSetupCheck.h"
#include "MtoUShotPackage.h"

#include "Internationalization/Regex.h"

#define LOCTEXT_NAMESPACE "MtoUDiagnostics"

namespace
{
struct FDiagnosticText
{
    FText Title;
    FText Explanation;
    FText NextStep;
};

// Codes remain stable across both hosts. The raw text travels only in the report.
#define MTOU_DIAGNOSTIC(Code, Title, Explanation, Step) \
    {TEXT(#Code), {FText::FromString(TEXT(Title)), FText::FromString(TEXT(Explanation)), FText::FromString(TEXT(Step))}}
const TMap<FString, FDiagnosticText>& DiagnosticTexts()
{
    static const TMap<FString, FDiagnosticText> Texts = {
        MTOU_DIAGNOSTIC(PROTOCOL_VERSION_MISMATCH, "连接失败 · 插件协议版本不匹配",
            "两端无法使用同一传输协议。", "请从同一发行包重新安装两端组件，重启 Maya 和 UE 后连接。"),
        MTOU_DIAGNOSTIC(LISTENER_START_FAILED, "监听启动失败",
            "UE 无法在指定端口接收 Maya 连接。", "请检查监听端口是否被占用，释放端口后重启 UE。"),
        MTOU_DIAGNOSTIC(SOURCE_UNAVAILABLE, "MtoU 监听不可用",
            "UE 尚未开始监听 Maya 连接。", "确认 MtoU_LiveLink 已启用，再重启编辑器。"),
        MTOU_DIAGNOSTIC(CAPABILITY_NOT_NEGOTIATED, "当前连接未启用此功能",
            "当前 Maya 与 Unreal 连接没有启用请求的预览功能。", "确认 Maya 与 Unreal 组件来自同一发布包后再次连接。"),
        MTOU_DIAGNOSTIC(SOURCE_STOPPED, "MtoU 监听已停止",
            "UE 当前无法接收新的连接。", "确认插件仍启用，重启编辑器后重新连接。"),
        MTOU_DIAGNOSTIC(SECOND_CLIENT_REJECTED, "Unreal 已连接另一个 Maya",
            "同一时间只能使用一个 Maya 会话。", "请先断开另一个 Maya 会话，再重新连接。"),
        MTOU_DIAGNOSTIC(INVALID_MESSAGE, "Maya 与 UE 的传输数据无效",
            "接收方无法处理这条消息。", "请确认两端插件版本一致；若仍失败，请复制完整诊断。"),
        MTOU_DIAGNOSTIC(STREAM_INTERRUPTED, "连接已中断，未收到对端结束原因",
            "传输已停止，结束原因未能确认。", "请确认 UE 仍在运行且 Binding Actor 有效，然后重新连接。"),
        MTOU_DIAGNOSTIC(USER_STOPPED, "已结束预览",
            "连接按结束预览请求关闭。", "如需继续预览，请在 Maya 中重新连接。"),
        MTOU_DIAGNOSTIC(SUBJECT_CHANGED, "连接对象已变更，连接已停止",
            "当前角色或 UE 目标已不同于连接时的设置。", "请确认当前 Maya 角色和 UE 目标，然后重新连接。"),
        MTOU_DIAGNOSTIC(RESTART_TIMEOUT, "自动重新连接超时，连接已停止",
            "两端未能在等待时间内恢复预览。", "请点击「复制完整诊断」查看等待阶段，然后手动连接。"),
        MTOU_DIAGNOSTIC(RESTART_CANCELLED, "已取消自动重新连接",
            "自动重连已结束。", "确认当前角色和目标后，可手动连接。"),
        MTOU_DIAGNOSTIC(PREVIEW_REFRESH_STOPPED, "刷新预览已结束连接",
            "当前预览的生成输入已变化。", "等待预览刷新完成后，在 Maya 中重新连接。"),
        MTOU_DIAGNOSTIC(NO_ACTIVE_SESSION, "没有活跃的预览会话",
            "当前操作需要已连接的 Maya 会话。", "请先在 Maya 的 MtoU 面板连接。"),
        MTOU_DIAGNOSTIC(INTERNAL_ERROR, "MtoU_LiveLink 发生内部错误",
            "插件未能完成当前操作。", "请复制完整诊断并重新启动连接。"),
        MTOU_DIAGNOSTIC(NO_BINDING_ACTOR, "UE 关卡中没有 MtoU Binding Actor",
            "当前关卡找不到可供 Maya 驱动的对象。", "请创建 Binding 资产，指定主体骨骼网格并拖入关卡。"),
        MTOU_DIAGNOSTIC(MULTIPLE_BINDING_ACTORS, "UE 关卡中有多个 MtoU Binding Actor",
            "未配对时，单角色连接无法自动确定目标。", "请只保留一个 Binding Actor，或在细节面板的“镜头联动”中配对主角色。"),
        MTOU_DIAGNOSTIC(INVALID_BINDING, "UE Binding 资产无效",
            "目标缺少可用的角色配置。", "请确认 Binding 已指定有效的主体骨骼网格，并检查启用的附加部件。"),
        MTOU_DIAGNOSTIC(SKELETON_MISMATCH, "骨架与 Unreal Skeletal Mesh 不匹配",
            "部分骨骼无法对应到 UE 的角色组成。", "请复制完整诊断，检查首个未映射路径、父级与导入改名候选。"),
        MTOU_DIAGNOSTIC(BIND_POSE_INVALID, "无法读取可靠的 Maya 绑定姿势",
            "绑定矩阵无效或有无法判定的冲突。", "请检查绑定矩阵和角色骨架，再重新连接。"),
        MTOU_DIAGNOSTIC(BLENDSHAPE_MISMATCH, "BlendShape 不完全匹配，连接可用但表情可能不完整",
            "仅两端匹配的名称会驱动表情。", "请复制完整诊断，检查两端缺少的名称并确认服装。"),
        MTOU_DIAGNOSTIC(BONE_NAME_REMAP, "UE 已自动映射重名骨骼",
            "本次连接可使用已确定的骨骼映射。", "可复制完整诊断查看映射，并在后续统一两端骨骼名称。"),
        MTOU_DIAGNOSTIC(PREVIEW_NOT_READY, "预览未就绪",
            "模型预览需要当前输入生成的预览网格。", "在 UE 的 Binding Actor 细节面板点击“刷新预览”，完成后重新连接。"),
        MTOU_DIAGNOSTIC(PREVIEW_MORPH_MISMATCH, "连接出错：预览 Morph 不匹配",
            "Maya 服装与 UE 当前预览没有匹配的表情名称。", "检查连接诊断，然后在 Maya 中重新连接。"),
        MTOU_DIAGNOSTIC(PREVIEW_AMBIGUOUS_GARMENT, "预览生成失败：服装区域匹配冲突",
            "自动识别发现无法可靠区分的候选区域，预览未生成。", "检查候选区段；确认目标材质槽后重新刷新预览。"),
        MTOU_DIAGNOSTIC(PREVIEW_REFRESH_FAILED, "预览生成失败",
            "当前输入未能生成可用的预览网格。", "请点击「复制完整诊断」查看原始详情，修正输入后重新刷新预览。"),
        MTOU_DIAGNOSTIC(PREVIEW_QUALITY_WARNING, "预览已就绪，但存在质量警告",
            "已生成的预览存在变形或表情传递风险。", "预览可用；请点击「复制完整诊断」查看质量警告。"),
        MTOU_DIAGNOSTIC(CONNECTED_BONE_ONLY, "已连接（仅骨骼）",
            "当前预览只传输姿势。", "如需 Morph，请在 Maya 中启用传递 BS 后重新连接。"),
        MTOU_DIAGNOSTIC(CHARACTER_PART_INCOMPATIBLE, "角色附加部件不兼容",
            "至少一个启用的附加部件无法加入角色组成。", "请在 Binding 资产中修正或停用该部件。"),
        MTOU_DIAGNOSTIC(REMOVED_FROM_SET, "已移出对象集合",
            "此副对象已退出当前预览，主角色可以继续。", "如需再次预览副对象，请确认配对并重新连接。"),
        MTOU_DIAGNOSTIC(CACHE_NOT_CLEARED, "缓存播放尚未清除，无法进入镜头联动",
            "当前仍由缓存控制时间。", "请先在 Maya 返回实时预览并等待缓存清除完成。"),
        MTOU_DIAGNOSTIC(CACHE_FRAME_INDEX_INVALID, "缓存源帧编号无效",
            "收到的源帧不在缓存应有的位置。", "请在 Maya 重新捕获并上传缓存。"),
        MTOU_DIAGNOSTIC(CACHE_FRAME_CONTENTS_INVALID, "缓存帧内容无效",
            "收到的骨骼或表情数据无法应用。", "确认 Maya 角色设置后重新捕获并上传缓存。"),
        MTOU_DIAGNOSTIC(CACHE_PLAYBACK_FAILED, "缓存播放操作未完成",
            "UE 未能应用本次播放操作。", "确认缓存已完整上传。若仍失败，请复制完整诊断。"),
        MTOU_DIAGNOSTIC(CACHE_SEEK_INVALID, "无法定位到指定源帧",
            "定位需要缓存已包含的整数 Maya 源帧。", "请根据当前源帧范围输入整数，再点击“定位”。"),
        MTOU_DIAGNOSTIC(PAIRING_REQUIRED, "UE 尚未配对镜头联动目标",
            "当前对象缺少用于连接或联动的配对。", "请在细节面板的“镜头联动”中配对主角色，有副对象时也配对副对象。"),
        MTOU_DIAGNOSTIC(TARGET_ALREADY_PAIRED, "Binding Actor 已用于配对",
            "一个 Binding Actor 只能服务一个对象。", "请解除已有配对，或为该对象选择另一个 Binding Actor。"),
        MTOU_DIAGNOSTIC(TARGET_UNKNOWN, "UE 配对目标已不存在",
            "当前关卡找不到该对象的配对目标。", "请确认 Binding Actor 仍在关卡中，然后重新配对。"),
        MTOU_DIAGNOSTIC(INVALID_OBJECT_ID, "配对对象无效",
            "当前操作无法识别这个 Maya 对象。", "请在细节面板选择“配对为主角色”或“配对为副对象”。"),
        MTOU_DIAGNOSTIC(PAIRING_REFUSED, "无法配对镜头联动目标",
            "当前 Actor 或会话状态不允许这次配对。", "请确认 Actor 已放入关卡并指定有效的绑定资产，再重试。"),
        MTOU_DIAGNOSTIC(WRITER_NOT_ISOLATABLE, "UE 目标的动画来源无法安全隔离",
            "联动无法单独接管目标的动画或轨道。", "请复制完整诊断查看对应轨道或动画，处理后重新进入镜头联动。"),
        MTOU_DIAGNOSTIC(SHARED_WRITER, "UE 目标与其他对象共享动画来源",
            "联动无法接管共享轨道而保持其他对象的动画。", "请解除共享轨道或改用独立目标，再重新进入镜头联动。"),
        MTOU_DIAGNOSTIC(MOVING_SOCKET, "UE 目标挂在会移动的插槽上",
            "父级运动会影响目标的联动位置。", "请把目标改为世界锚定的 Actor 后重试。"),
        MTOU_DIAGNOSTIC(ANCHOR_MISMATCH, "副对象与主角色在 UE 中的放置不一致",
            "以 Binding 为原点时，两个目标需要使用同一位置、朝向和缩放。", "请对齐两个 Binding Actor，或将主目标的角色坐标切换为关卡坐标。"),
        MTOU_DIAGNOSTIC(OBJECT_SET_UNSUPPORTED, "当前操作只支持单个角色",
            "双对象连接无法使用当前工作流或缓存播放。", "请在 Maya 的“连接”页移除副对象后重试。"),
        MTOU_DIAGNOSTIC(MODE_CONFLICT, "镜头联动模式冲突",
            "当前时间控制方或切换状态不允许这个操作。", "请等待切换完成，或先返回实时预览后重试。"),
        MTOU_DIAGNOSTIC(LINKAGE_NOT_ACTIVE, "镜头联动尚未开始",
            "当前会话没有可结束或切换的镜头联动。", "请确认 Maya 已连接，并在细节面板检查镜头联动状态。"),
        MTOU_DIAGNOSTIC(SET_REVISION_STALE, "角色集合修订号不一致",
            "这次操作对应的角色集合已过期。", "请重新连接以建立当前对象集合。"),
        MTOU_DIAGNOSTIC(SPACE_REVISION_STALE, "UE 使用了过期的共同空间",
            "这次操作对应的目标位置已失效。", "请确认目标放置后重新建立会话。"),
        MTOU_DIAGNOSTIC(EVAL_STALE, "UE 已取消该求值目标",
            "该结果已被更新的镜头时间取代。", "无需操作，预览会继续等待最新结果。"),
        MTOU_DIAGNOSTIC(RESOURCE_LIMIT, "镜头联动数据超出资源上限",
            "角色或表情数据量超出当前联动可处理的范围。", "请减少参与联动的骨骼或 BlendShape 后重试。"),
        MTOU_DIAGNOSTIC(RECOVERY_REFUSED, "恢复未完成",
            "部分被接管的动画或轨道无法安全交还。", "请点击「复制完整诊断」查看未恢复的项目，在 Sequencer 中手动恢复，或重新打开关卡。"),
        MTOU_DIAGNOSTIC(CACHED_PLAYBACK_PERFORMANCE, "缓存回放跟不上捕获帧率，已停止",
            "缓存已完整保留。", "请关闭占用性能的程序后在 UE 中再次播放。"),
        MTOU_DIAGNOSTIC(CACHE_INVALID_STATE, "当前状态无法操作缓存",
            "缓存尚未准备好，或正在切换播放状态。", "请确认当前缓存状态，再使用相应的播放控件。"),
        MTOU_DIAGNOSTIC(CACHE_METADATA_INVALID, "缓存描述无效",
            "帧范围、帧率或帧数无法用于播放。", "请检查 Maya 播放范围后重新捕获。"),
        MTOU_DIAGNOSTIC(CACHE_NOT_READY, "缓存尚未就绪",
            "UE 尚未收到完整的缓存帧。", "等待 Maya 捕获并上传完整缓存。"),
        MTOU_DIAGNOSTIC(CACHE_PAYLOAD_TOO_LARGE, "缓存数据量超出上限",
            "本次捕获的帧或角色数据超出缓存容量。", "请缩短 Maya 播放范围后重新捕获。"),
        MTOU_DIAGNOSTIC(CACHE_REVISION_MISMATCH, "缓存已失效",
            "收到的数据与当前缓存不属于同一次捕获。", "请在 Maya 返回实时预览，再重新捕获缓存。"),
        MTOU_DIAGNOSTIC(CACHE_SEEK_FAILED, "缓存源帧定位失败",
            "UE 未能应用指定源帧。", "请确认缓存范围；若仍失败，请复制完整诊断。"),
        MTOU_DIAGNOSTIC(FRAME_DROPPED, "已跳过一个实时预览帧",
            "该帧未能用于更新 UE 预览。", "若持续出现，请复制完整诊断查看原因。"),
        MTOU_DIAGNOSTIC(LINKAGE_APPLY_FAILED, "镜头联动未能应用姿势",
            "UE 未能完整应用 Maya 返回的姿势。", "若持续出现，请复制完整诊断并检查已配对的角色。"),
        MTOU_DIAGNOSTIC(NO_SECONDARY_OBJECT, "当前连接没有副对象",
            "当前对象集合中没有可移除的副对象。", "请检查连接中的对象列表。"),
        MTOU_DIAGNOSTIC(PREVIEW_BONE_ONLY, "已连接（仅骨骼）",
            "当前预览只传输姿势。", "如需 Morph，请在 Maya 中启用传递 BS 后重新连接。"),
        MTOU_DIAGNOSTIC(PREVIEW_PARTIAL_MORPH, "部分预览 Morph 可用",
            "预览仅显示两端匹配的表情。", "请点击「复制完整诊断」查看 Morph 覆盖情况。"),
        MTOU_DIAGNOSTIC(REMOVE_SECONDARY_REFUSED, "无法移除副对象",
            "当前会话状态不允许移除副对象。", "请等待当前操作完成；若仍失败，请复制完整诊断。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_NO_SEQUENCE, "未打开可导出的 Level Sequence",
            "相机包从当前打开的序列读取镜头。", "请在 Sequencer 中打开要导出的 Level Sequence，再打开导出窗口。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_NO_CAMERA_CUT, "序列没有可用的镜头切换",
            "播放范围内没有找到可求值的镜头切换。", "请检查 Camera Cuts 轨道、镜头范围和相机绑定。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_UNCOVERED_FRAMES, "有些帧没有镜头覆盖",
            "播放范围内每个显示帧都需要一个正在生效的镜头。", "请补齐镜头切换轨道的空档，或把播放范围缩到有效镜头内。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_ORTHOGRAPHIC_CAMERA, "有镜头使用正交相机",
            "相机包只支持透视相机。", "请把该镜头改成透视投影，再导出相机包。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_INVALID_CAMERA, "镜头相机参数无效",
            "相机的画幅、镜头或相机绑定无法用于导出。", "请检查镜头切换绑定，以及相机的感光器尺寸、焦距和裁剪设置。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_INVALID_RESOLUTION, "输出分辨率无效",
            "画面宽度和高度都必须是大于零的整数。", "请填入有效的像素尺寸，如 1920 × 1080。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_EVALUATION_UNAVAILABLE, "无法求值当前序列",
            "序列当前没有可用的编辑器关卡或完整的播放范围。", "请确认播放范围有效，并在对应关卡中重新打开序列。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_SCENE_EMPTY, "请勾选要导出的场景对象",
            "已启用「同时导出场景」，目前没有选中的可导出对象。", "请在场景列表勾选对象。仅需镜头时可关闭「同时导出场景」。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_SCENE_CHANGED, "已勾选的场景对象发生变化",
            "已刷新场景列表和三角面数，并保留仍可导出的勾选项。", "请核对已选对象和面数，再点击导出。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_PATH_UNWRITABLE, "无法写入相机包目录",
            "目录不可写，或同名文件夹已被其他内容占用。", "请检查保存目录权限及已有文件，或选择另一个保存根目录。"),
        MTOU_DIAGNOSTIC(SHOT_EXPORT_FBX_FAILED, "场景 FBX 导出失败",
            "Unreal 未能写出所选场景对象的 FBX。", "请确认所选子关卡可编辑、磁盘上有可用空间，再重试。详情可在「复制完整诊断」中查看。"),
        MTOU_DIAGNOSTIC(SHOT_PACKAGE_SCHEMA_UNSUPPORTED, "相机包版本不受支持",
            "当前工具无法识别目录中的相机包版本。", "请选择另一个保存根目录，或使用匹配的插件版本。"),
        MTOU_DIAGNOSTIC(SHOT_PACKAGE_MISSING_FIELD, "相机包缺少必要数据",
            "序列生成的数据缺少相机包所需的信息。", "请检查序列和镜头参数；若仍失败，请复制完整诊断。"),
        MTOU_DIAGNOSTIC(SHOT_PACKAGE_INVALID_FIELD, "相机包中的序列或镜头数据无效",
            "有些帧的镜头、画幅或来源信息无法写入相机包。", "请检查序列和相机参数；若仍失败，请复制完整诊断。"),
        MTOU_DIAGNOSTIC(SHOT_PACKAGE_DUPLICATE_SHOT, "相机包中有重复的镜头身份",
            "当前数据无法将每段镜头与它的相机绑定对应。", "请检查镜头切换片段及其相机绑定；若仍失败，请复制完整诊断。"),
        MTOU_DIAGNOSTIC(SHOT_PACKAGE_NON_CONTIGUOUS_FRAMES, "相机包的帧数据不连续",
            "相机包缺少播放范围中的部分帧。", "请检查播放范围和镜头切换的覆盖情况，再导出。"),
        MTOU_DIAGNOSTIC(SHOT_PACKAGE_ORTHOGRAPHIC_CAMERA, "有镜头使用正交相机",
            "相机包只支持透视相机。", "请把该镜头改成透视投影，再导出相机包。"),
        MTOU_DIAGNOSTIC(BONE_NAME_MAPPING, "UE 已自动映射重名骨骼",
            "本次连接使用已确定的骨骼映射。", "请复制完整诊断查看映射。"),
    };
    return Texts;
}
#undef MTOU_DIAGNOSTIC

FMtoUEditorActionDiagnostic EditorAction;

FMtoUDiagnosticRecord DiagnosticRecord(const FString& Code, const FString& Raw,
    EMtoUDiagnosticSeverity Severity = EMtoUDiagnosticSeverity::Error)
{
    return {0, Code, Raw, {}, Severity, {}};
}

FText DiagnosticText(const FString& Code, const FString& Raw,
    EMtoUDiagnosticSeverity Severity = EMtoUDiagnosticSeverity::Error)
{
    return MtoUFormatDiagnostic(DiagnosticRecord(Code, Raw, Severity)).FormatForDisplay();
}
}

FText FMtoUFormattedDiagnostic::FormatCodeAndTitle() const
{
    return Code.IsEmpty() ? FText::GetEmpty()
        : FText::Format(LOCTEXT("CodeAndTitle", "[{0}] {1}"), FText::FromString(Code), Title);
}

FText FMtoUFormattedDiagnostic::FormatForDisplay() const
{
    return Code.IsEmpty() ? FText::GetEmpty()
        : FText::Format(LOCTEXT("Diagnostic", "{0}\n{1}\n下一步：{2}"), FormatCodeAndTitle(), Explanation, NextStep);
}

FMtoUFormattedDiagnostic MtoUFormatDiagnostic(const FMtoUDiagnosticRecord& Record)
{
    FMtoUFormattedDiagnostic Result;
    if (Record.IsEmpty())
    {
        return Result;
    }
    Result.Code = Record.Code.IsEmpty() ? TEXT("UNKNOWN_DIAGNOSTIC") : Record.Code;
    Result.Severity = Record.Severity;
    Result.RawDetails = Record.RawMessage;
    if (!Record.RawDetails.IsEmpty())
    {
        if (!Result.RawDetails.IsEmpty())
        {
            Result.RawDetails += TEXT("\n");
        }
        Result.RawDetails += Record.RawDetails;
    }
    if (const FDiagnosticText* Texts = DiagnosticTexts().Find(Result.Code))
    {
        Result.Title = Texts->Title;
        Result.Explanation = Texts->Explanation;
        Result.NextStep = Texts->NextStep;
    }
    else
    {
        Result.Title = LOCTEXT("UnknownTitle", "发生未分类诊断");
        Result.Explanation = LOCTEXT("UnknownExplanation", "当前操作产生了尚未分类的结果。");
        Result.NextStep = LOCTEXT("UnknownStep", "请点击「复制完整诊断」查看原始详情。");
    }
    return Result;
}

TArray<FString> MtoUKnownDiagnosticCodes()
{
    TArray<FString> Codes;
    DiagnosticTexts().GenerateKeyArray(Codes);
    Codes.Sort();
    return Codes;
}

void MtoURecordEditorActionDiagnostic(const FString& Code, const FString& RawDetails, EMtoUDiagnosticSeverity Severity)
{
    check(IsInGameThread());
    EditorAction.ActiveRecord = {0, Code, {}, RawDetails, Severity, TEXT("Editor")};
    EditorAction.LastRefusalRecord = EditorAction.ActiveRecord;
    ++EditorAction.Revision;
}

void MtoUDismissEditorActionDiagnostic()
{
    check(IsInGameThread());
    if (!EditorAction.ActiveRecord.IsEmpty())
    {
        EditorAction.ActiveRecord = {};
        ++EditorAction.Revision;
    }
}

void MtoUClearEditorActionDiagnostic()
{
    check(IsInGameThread());
    if (!EditorAction.ActiveRecord.IsEmpty() || !EditorAction.LastRefusalRecord.IsEmpty())
    {
        EditorAction.ActiveRecord = {};
        EditorAction.LastRefusalRecord = {};
        ++EditorAction.Revision;
    }
}

const FMtoUEditorActionDiagnostic& MtoUGetLastEditorActionDiagnostic()
{
    check(IsInGameThread());
    return EditorAction;
}

void MtoUReportEditorActionResult(bool bSucceeded, const FString& Code, const FString& RawDetails)
{
    if (bSucceeded)
    {
        MtoUDismissEditorActionDiagnostic();
    }
    else
    {
        MtoURecordEditorActionDiagnostic(Code, RawDetails);
    }
}

namespace MtoUDiagnostics
{
FText ShotExportSummary(const FMtoUShotPackageData& Package, const FString& Directory)
{
    const FFrameRate Rate = Package.Source.DisplayRate;
    const auto FrameNumber = [](int32 Value) { return FText::AsNumber(Value, &FNumberFormattingOptions::DefaultNoGrouping()); };
    const FText RateText = Rate.Denominator == 1 ? FrameNumber(Rate.Numerator)
        : FText::Format(LOCTEXT("ShotFractionalRate", "{0}/{1}"), FrameNumber(Rate.Numerator), FrameNumber(Rate.Denominator));
    return FText::Format(LOCTEXT("ShotExportSummary", "已导出 {0} 个镜头 · 第 {1}–{2} 帧 · {3} fps · {4}"),
        FText::AsNumber(Package.Shots.Num()), FrameNumber(Package.Source.PlaybackRange.StartFrame),
        FrameNumber(Package.Source.PlaybackRange.EndFrame), RateText, FText::FromString(Directory));
}


FText SessionConnection(const FMtoUPanelSessionView& Session)
{
    switch (Session.Phase)
    {
    case EMtoUSessionPhase::Validating:
        return LOCTEXT("SessionValidating", "连接中");
    case EMtoUSessionPhase::Reconnecting:
        return LOCTEXT("SessionReconnecting", "正在重新连接");
    case EMtoUSessionPhase::Connected:
        return LOCTEXT("SessionConnected", "已连接\n连接期间 UE 在后台保持更新");
    case EMtoUSessionPhase::Ended:
        return LOCTEXT("SessionEnded", "连接已结束");
    case EMtoUSessionPhase::Error:
        return LOCTEXT("SessionError", "连接出错");
    default:
        return LOCTEXT("SessionIdle", "未连接");
    }
}

FText TimeAuthority(const FMtoUTimeControlView& Time)
{
    if (!Time.bConnected)
    {
        return LOCTEXT("TimeNone", "无活跃会话");
    }
    switch (Time.Authority)
    {
    case EMtoUTimeAuthority::Cache:
        return LOCTEXT("TimeCache", "UE 缓存播放");
    case EMtoUTimeAuthority::Sequence:
        return LOCTEXT("TimeSequence", "UE 镜头联动");
    default:
        return LOCTEXT("TimeMaya", "Maya 实时");
    }
}

FText ObjectRole(const FString& Id)
{
    if (Id == TEXT("character"))
    {
        return LOCTEXT("PrimaryRole", "主角色");
    }
    if (Id == TEXT("secondary"))
    {
        return LOCTEXT("SecondaryRole", "副对象");
    }
    return LOCTEXT("Unpaired", "未配对");
}

FText SessionObjects(const FMtoUPanelSessionView& Session)
{
    if (!Session.bConnected || Session.Objects.IsEmpty())
    {
        return LOCTEXT("NoSessionObjects", "无活跃会话对象");
    }
    TArray<FString> Lines;
    for (const FMtoUSessionObjectSummary& Object : Session.Objects)
    {
        const FText Workflow = Object.Workflow == TEXT("model") ? LOCTEXT("Model", "模型预览")
            : Object.Workflow == TEXT("animation") ? LOCTEXT("Animation", "动画预览")
            : LOCTEXT("UnknownWorkflow", "工作流未确认");
        Lines.Add(FText::Format(LOCTEXT("SessionObject", "{0} · {1}\nActor：{2}\n绑定资产：{3}\n{4}"),
            ObjectRole(Object.ObjectId), Workflow, FText::FromString(Object.ActorLabel),
            FText::FromString(Object.BindingName), DisplayText(Object.DisplayTarget)).ToString());
    }
    return FText::FromString(FString::Join(Lines, TEXT("\n\n")));
}

FText Current(const FMtoUPanelSessionView& Session, const FMtoUCachePlaybackView& Cache,
    const FMtoULinkageView& Linkage)
{
    TArray<FString> Lines;
    const auto Add = [&Lines](const FText& Value)
    {
        if (!Value.IsEmpty())
        {
            Lines.AddUnique(Value.ToString());
        }
    };
    Add(MtoUFormatDiagnostic(Session.LastDiagnostic).FormatForDisplay());
    Add(MtoUFormatDiagnostic(Session.LastConnectionRefusal).FormatForDisplay());
    if ((!Session.ListenerErrorCode.IsEmpty() || !Session.ListenerRawError.IsEmpty())
        && (Session.ListenerErrorCode != Session.LastDiagnostic.Code || Session.LastDiagnostic.IsEmpty()))
    {
        Add(DiagnosticText(Session.ListenerErrorCode, Session.ListenerRawError));
    }
    if (!Cache.ErrorDetails.IsEmpty())
    {
        Add(DiagnosticText(TEXT("CACHE_PLAYBACK_FAILED"), Cache.ErrorDetails));
    }
    Add(LinkageErrorText(Linkage));
    Add(LinkageRestoreText(Linkage));
    Add(MtoUFormatDiagnostic(MtoUGetLastEditorActionDiagnostic().ActiveRecord).FormatForDisplay());
    return Lines.IsEmpty() ? LOCTEXT("NoRecentDiagnostic", "暂无诊断")
        : FText::FromString(FString::Join(Lines, TEXT("\n\n")));
}


FText PreviewStageText(EMtoUPreviewBuildStage Stage)
{
    switch (Stage)
    {
    case EMtoUPreviewBuildStage::Preflight:
        return LOCTEXT("Preflight", "检查输入");
    case EMtoUPreviewBuildStage::GeometryConversion:
        return LOCTEXT("GeometryConversion", "转换几何体");
    case EMtoUPreviewBuildStage::WeightTransfer:
        return LOCTEXT("WeightTransfer", "传递权重");
    case EMtoUPreviewBuildStage::SkeletalMeshBuild:
        return LOCTEXT("SkeletalMeshBuild", "构建骨骼网格");
    case EMtoUPreviewBuildStage::Validation:
        return LOCTEXT("Validation", "验证结果");
    default:
        return FText::GetEmpty();
    }
}

FText CacheStateText(const FMtoUCachePlaybackView& View)
{
    if (!View.bConnected)
    {
        return LOCTEXT("CacheDisconnected", "未连接");
    }
    switch (View.State)
    {
    case EMtoUCacheState::Entered:
        return LOCTEXT("CacheEntered", "等待 Maya 捕获");
    case EMtoUCacheState::Receiving:
        return LOCTEXT("CacheReceiving", "正在接收并验证");
    case EMtoUCacheState::Ready:
        return LOCTEXT("CacheReady", "已就绪，等待播放");
    case EMtoUCacheState::Playing:
        return View.bLoopEnabled
            ? FText::Format(
                LOCTEXT("CachePlayingLoop", "正在循环播放（第 {0} 轮）"),
                FText::AsNumber(View.LoopRound + 1))
            : LOCTEXT("CachePlaying", "正在播放");
    case EMtoUCacheState::Paused:
        // A seek shows where it positioned; a pause shows the held pose, and
        // a pause before the first pose names neither.
        if (View.bPositionedBySeek)
        {
            return View.bHasAppliedSourceFrame
                ? FText::Format(
                    LOCTEXT("CacheSeeked", "已定位到源帧 {0}，已暂停"),
                    FText::FromString(FString::FromInt(View.CurrentSourceFrame)))
                : LOCTEXT("CacheSeekedUnknown", "已定位，已暂停");
        }
        return View.bHasAppliedSourceFrame
            ? FText::Format(
                LOCTEXT("CachePaused", "已暂停于源帧 {0}，姿势保留"),
                FText::FromString(FString::FromInt(View.CurrentSourceFrame)))
            : LOCTEXT("CachePausedNoPose", "已暂停，姿势保留");
    case EMtoUCacheState::Stopped:
        return LOCTEXT("CacheStopped", "已停止，缓存保留");
    case EMtoUCacheState::Completed:
        return LOCTEXT("CacheCompleted", "已结束，停在最后一帧");
    case EMtoUCacheState::Failed:
        return LOCTEXT("CacheFailed", "播放失败，缓存保留");
    case EMtoUCacheState::Idle:
    default:
        return LOCTEXT("CacheIdle", "实时预览");
    }
}

FText CacheSummaryText(const FMtoUCachePlaybackView& View)
{
    if (!View.bConnected || View.FrameCount <= 0)
    {
        return LOCTEXT("CacheNoFrames", "缓存：无。请在 Maya 捕获并上传。");
    }
    // The numbers are data, not prose: they keep their exact digits, including
    // negative source frames, while the skeleton around them is localizable.
    const FText AppliedFrame = View.bHasAppliedSourceFrame
        ? FText::FromString(FString::FromInt(View.CurrentSourceFrame))
        : LOCTEXT("NoAppliedFrame", "—");
    return FText::Format(
        LOCTEXT("CacheFrameSummary", "源帧 {0}–{1} · {2} fps · 当前已应用帧 {3} · {4}/{5} 帧"),
        FText::FromString(FString::FromInt(View.StartFrame)),
        FText::FromString(FString::FromInt(View.EndFrame)),
        FText::FromString(FString::Printf(TEXT("%g"), View.Fps)),
        AppliedFrame,
        FText::FromString(FString::FromInt(View.AppliedFrames)),
        FText::FromString(FString::FromInt(View.FrameCount)));
}

namespace
{
using ESeverity = FMtoULiveLinkActorDetails::ESeverity;

FText ReadinessHeadline(const FMtoUPreviewReadiness& Readiness, ESeverity& OutSeverity)
{
    switch (Readiness.State)
    {
    case EMtoUPreviewState::Dirty:
        OutSeverity = ESeverity::Info;
        return LOCTEXT("ReadinessDirty", "需要刷新");
    case EMtoUPreviewState::Building:
        OutSeverity = ESeverity::Info;
        return FText::Format(LOCTEXT("ReadinessBuilding", "正在生成：{0}"), PreviewStageText(Readiness.Stage));
    case EMtoUPreviewState::Ready:
        OutSeverity = ESeverity::Success;
        return LOCTEXT("ReadinessReady", "预览已就绪");
    case EMtoUPreviewState::Warning:
        OutSeverity = ESeverity::Warning;
        return LOCTEXT("ReadinessWarning", "预览已就绪（有警告）");
    case EMtoUPreviewState::Error:
        OutSeverity = ESeverity::Error;
        return LOCTEXT("ReadinessError", "预览生成失败");
    case EMtoUPreviewState::None:
    default:
        OutSeverity = ESeverity::Neutral;
        return LOCTEXT("ReadinessNone", "尚未生成预览");
    }
}

FText ConnectionHeadline(
    EMtoUConnectionState State, EMtoULinkSessionState Session, ESeverity& OutSeverity)
{
    switch (State)
    {
    case EMtoUConnectionState::Reconnecting:
        OutSeverity = ESeverity::Info;
        return LOCTEXT("ConnectionReconnecting", "正在重新连接");
    case EMtoUConnectionState::Validating:
        OutSeverity = ESeverity::Info;
        return LOCTEXT("ConnectionValidating", "连接中");
    case EMtoUConnectionState::PreviewNotReady:
        OutSeverity = ESeverity::Warning;
        return LOCTEXT("ConnectionNotReady", "未连接（预览未就绪）");
    case EMtoUConnectionState::ConnectedPartialMorph:
        OutSeverity = ESeverity::Warning;
        return LOCTEXT("ConnectionPartial", "已连接（部分 Morph）");
    case EMtoUConnectionState::ConnectedBoneOnly:
        OutSeverity = ESeverity::Warning;
        return LOCTEXT("ConnectionBoneOnly", "已连接（仅骨骼）");
    case EMtoUConnectionState::Connected:
        OutSeverity = ESeverity::Success;
        return LOCTEXT("ConnectionConnected", "已连接");
    case EMtoUConnectionState::ConnectedAsSecondObject:
        OutSeverity = ESeverity::Success;
        return LOCTEXT("ConnectionSecondObject", "已连接（副对象）");
    case EMtoUConnectionState::PreviewMorphMismatch:
        OutSeverity = ESeverity::Error;
        return LOCTEXT("ConnectionMorphMismatch", "连接出错（Morph 不匹配）");
    case EMtoUConnectionState::RemovedFromSet:
        OutSeverity = ESeverity::Neutral;
        return LOCTEXT("ConnectionRemovedFromSet", "已移出对象集合");
    case EMtoUConnectionState::Error:
        OutSeverity = ESeverity::Error;
        return LOCTEXT("ConnectionError", "连接出错");
    case EMtoUConnectionState::Disconnected:
    default:
        OutSeverity = ESeverity::Neutral;
        // Every session that ends leaves the actor Disconnected, so only the
        // actor's session lifecycle separates a link that was lost from one
        // that was never established.
        return Session == EMtoULinkSessionState::Ended
            ? LOCTEXT("ConnectionInterrupted", "连接已中断")
            : LOCTEXT("ConnectionDisconnected", "未连接");
    }
}

/**
 * The one ordered problem list the status summary and the next step both
 * follow, from the current blocker down to the link's own progress. A
 * connection that never reached streaming outranks the Preview's non-blocking
 * quality warning, and both texts are read off this single decision.
 */
enum class EStatusIssue : uint8
{
    /** The Generated Preview could not be built. */
    PreviewFailed,
    /** The link reported a blocking failure instead of streaming. */
    ConnectionBlocked,
    /** The Preview streams, but carries quality warnings. */
    QualityWarning,
    /** A Preview build is in flight. */
    Refreshing,
    /** Inputs changed since the usable Preview. */
    StalePreview,
    /** No usable Preview yet. */
    UnconfiguredPreview,
    /** Nothing is wrong; only the link's own phase is left. */
    LinkValidating,
    LinkBoneOnly,
    LinkPartial,
    LinkConnected,
    /** No link activity and no work in flight. */
    Idle
};

EStatusIssue ClassifyIssue(EMtoUConnectionState Connection, const FMtoUPreviewReadiness& Readiness)
{
    if (Readiness.State == EMtoUPreviewState::Error)
    {
        return EStatusIssue::PreviewFailed;
    }
    if (Connection == EMtoUConnectionState::Error
        || Connection == EMtoUConnectionState::PreviewMorphMismatch)
    {
        return EStatusIssue::ConnectionBlocked;
    }
    switch (Readiness.State)
    {
    case EMtoUPreviewState::Building:
        return EStatusIssue::Refreshing;
    case EMtoUPreviewState::Warning:
        return EStatusIssue::QualityWarning;
    case EMtoUPreviewState::Dirty:
        return EStatusIssue::StalePreview;
    case EMtoUPreviewState::None:
        return EStatusIssue::UnconfiguredPreview;
    case EMtoUPreviewState::Ready:
    case EMtoUPreviewState::Error:
    default:
        break;
    }
    switch (Connection)
    {
    case EMtoUConnectionState::Validating:
        return EStatusIssue::LinkValidating;
    case EMtoUConnectionState::ConnectedBoneOnly:
        return EStatusIssue::LinkBoneOnly;
    case EMtoUConnectionState::ConnectedPartialMorph:
        return EStatusIssue::LinkPartial;
    case EMtoUConnectionState::Connected:
    case EMtoUConnectionState::ConnectedAsSecondObject:
        return EStatusIssue::LinkConnected;
    default:
        return EStatusIssue::Idle;
    }
}

FText NextStepText(EStatusIssue Issue)
{
    switch (Issue)
    {
    case EStatusIssue::Refreshing:
        return LOCTEXT("NextStepBuilding", "正在刷新预览，请等待结果。");
    case EStatusIssue::StalePreview:
        return LOCTEXT("NextStepDirty", "输入已改变，请刷新预览。");
    case EStatusIssue::UnconfiguredPreview:
        return LOCTEXT("NextStepNone", "配置绑定资产中的主体和预览网格，然后刷新预览。");
    case EStatusIssue::LinkValidating:
        return LOCTEXT("NextStepValidating", "正在建立连接，请等待结果。");
    case EStatusIssue::LinkConnected:
        return LOCTEXT("NextStepConnected", "预览跟随当前 Maya 会话；修改输入后请重新刷新。");
    case EStatusIssue::PreviewFailed:
    case EStatusIssue::ConnectionBlocked:
    case EStatusIssue::QualityWarning:
    case EStatusIssue::LinkBoneOnly:
    case EStatusIssue::LinkPartial:
    case EStatusIssue::Idle:
    default:
        return LOCTEXT("NextStepReady", "如需实时更新，请在 Maya 中连接模型工作流。");
    }
}

}

FText DisplayText(EMtoUDisplayTarget Target)
{
    switch (Target)
    {
    case EMtoUDisplayTarget::GeneratedPreview:
        return LOCTEXT("DisplayGeneratedPreview", "当前显示：生成的预览网格");
    case EMtoUDisplayTarget::OriginalGarment:
        return LOCTEXT("DisplayOriginalGarment", "当前显示：原始服装与角色其他部分");
    case EMtoUDisplayTarget::Driver:
        return LOCTEXT("DisplayDriver", "当前显示：原始角色");
    case EMtoUDisplayTarget::Hidden:
    default:
        return LOCTEXT("DisplayHidden", "当前未显示网格");
    }
}

bool ParseSeekSourceFrame(const FString& Input, int32& OutFrame)
{
    const FString Text = Input.TrimStartAndEnd();
    int32 Index = 0;
    const bool bNegative = !Text.IsEmpty() && Text[0] == TEXT('-');
    if (!Text.IsEmpty() && (bNegative || Text[0] == TEXT('+')))
    {
        ++Index;
    }
    if (Index == Text.Len())
    {
        return false;
    }

    const int64 Limit = bNegative ? -(static_cast<int64>(MIN_int32)) : MAX_int32;
    int64 Value = 0;
    for (; Index < Text.Len(); ++Index)
    {
        const TCHAR Character = Text[Index];
        if (Character < TEXT('0') || Character > TEXT('9'))
        {
            return false;
        }
        const int64 Digit = Character - TEXT('0');
        if (Value > (Limit - Digit) / 10)
        {
            return false;
        }
        Value = Value * 10 + Digit;
    }
    OutFrame = static_cast<int32>(bNegative ? -Value : Value);
    return true;
}

namespace
{
// The applied lag the panel reports: below it Maya keeps up and the lag row
// stays hidden. Display only; the protocol's convergence window is unchanged.
constexpr double LinkageLagNoticeSeconds = 0.5;

/** True while Maya does not keep up with the Level Sequence time. */
bool LinkageLagging(const FMtoULinkageView& View)
{
    if (View.Mode != TEXT("linkage") || View.bTransitioning || View.bConverged)
    {
        return false;
    }
    // A target waiting past the convergence window, or a slow but complete
    // application, both mean Maya is behind.
    return View.TargetOverdueSeconds > 0.0
        || (!View.AppliedEvalId.IsEmpty() && View.AppliedLagSeconds >= LinkageLagNoticeSeconds);
}

/** The lag in effect: an overdue target has waited longer than the last application took. */
double LinkageBehindSeconds(const FMtoULinkageView& View)
{
    return FMath::Max(View.TargetOverdueSeconds,
        View.AppliedEvalId.IsEmpty() ? 0.0 : View.AppliedLagSeconds);
}

FText LinkageSecondsText(double Seconds)
{
    FNumberFormattingOptions Options;
    Options.MinimumFractionalDigits = Seconds < 10.0 ? 1 : 0;
    Options.MaximumFractionalDigits = Seconds < 10.0 ? 1 : 0;
    return FText::AsNumber(Seconds, &Options);
}

}

FText LinkageStatusText(const FMtoULinkageView& View, const FMtoUTimeControlView& Time)
{
    if (Time.bTransitioning)
    {
        return LOCTEXT("LinkageStatusTransitioning", "正在切换镜头联动，请稍候");
    }
    if (Time.Authority == EMtoUTimeAuthority::Sequence)
    {
        if (LinkageLagging(View))
        {
            return LOCTEXT("LinkageStatusLagging", "镜头联动中 · Unreal 控制时间 · Maya 跟不上");
        }
        return View.AppliedEvalId.IsEmpty()
            ? LOCTEXT("LinkageStatusSyncing", "镜头联动中 · Unreal 控制时间 · 正在同步")
            : LOCTEXT("LinkageStatusSynced", "镜头联动中 · Unreal 控制时间 · 同步正常");
    }
    if (Time.Authority == EMtoUTimeAuthority::Cache)
    {
        return LOCTEXT("LinkageStatusCached", "未进入联动 · 缓存播放中");
    }
    return Time.bTakeoverHeld
        ? LOCTEXT("LinkageStatusHeld", "未进入联动 · 仍接管目标，点击“结束预览”交还原动画")
        : LOCTEXT("LinkageStatusIdle", "未进入联动");
}

FText LinkageLagText(const FMtoULinkageView& View)
{
    if (!LinkageLagging(View))
    {
        return FText::GetEmpty();
    }
    return FText::Format(
        LOCTEXT("LinkageLagValue", "Maya 跟不上，滞后 {0} 秒。可暂停 Sequencer 等待 Maya 追上，或关闭占用性能的程序。"),
        LinkageSecondsText(LinkageBehindSeconds(View)));
}

FText RealtimePerformance(const TOptional<FMtoURealtimeMetrics>& Metrics)
{
    if (!Metrics.IsSet())
    {
        return FText::GetEmpty();
    }
    TArray<FString> Lines;
    FNumberFormattingOptions Milliseconds;
    Milliseconds.MinimumFractionalDigits = 2;
    Milliseconds.MaximumFractionalDigits = 3;
    const auto AddTiming = [&](const FText& Label, const FMtoURealtimeTiming& Timing)
    {
        if (Timing.Count > 0)
        {
            Lines.Add(FText::Format(LOCTEXT("RealtimeStageMs", "{0}（最近一帧）：{1} ms"),
                Label, FText::AsNumber(Timing.LatestSeconds * 1000.0, &Milliseconds)).ToString());
        }
    };
    AddTiming(LOCTEXT("RealtimeParse", "解析与校验"), Metrics->Parse);
    AddTiming(LOCTEXT("RealtimeRetarget", "重定向"), Metrics->Retarget);
    AddTiming(LOCTEXT("RealtimeApply", "实际应用（从开始求值到所有显示组件完成骨骼更新）"), Metrics->Apply);
    if (Metrics->Apply.Count > 0)
    {
        Lines.Add(FText::Format(LOCTEXT("RealtimeAppliedHz", "实际应用频率（最近 1 秒）：{0} Hz"),
            FText::AsNumber(Metrics->AppliedHz)).ToString());
    }
    if (Metrics->EditorFrames > 1)
    {
        Lines.Add(FText::Format(LOCTEXT("RealtimeEditorFPS", "编辑器帧率（最近 1 秒）：{0} FPS"),
            FText::AsNumber(Metrics->EditorFPS)).ToString());
    }
    if (Lines.IsEmpty())
    {
        return FText::GetEmpty();
    }
    Lines.Insert(LOCTEXT("RealtimePerformanceHeading", "实时预览性能").ToString(), 0);
    return FText::FromString(FString::Join(Lines, TEXT("\n")));
}

FText LinkageDiagnosticsText(const FMtoULinkageView& View)
{
    const bool bHasLinkage = View.bPaired || View.Mode != TEXT("realtime") || View.bTakeoverHeld
        || View.bTransitioning || View.Identity.ModeRevision > 0 || !View.TargetEvalId.IsEmpty()
        || !View.AppliedEvalId.IsEmpty() || !View.RecoveryResidual.IsEmpty()
        || !View.Error.IsEmpty() || !View.ErrorCode.IsEmpty() || !View.Detail.IsEmpty()
        || !View.RefusedMessage.IsEmpty() || View.RefusedGroupCount > 0;
    if (!bHasLinkage)
    {
        return FText::GetEmpty();
    }
    // Diagnostic lines keep the protocol's own names and exact values, so a
    // copied report matches both hosts' logs.
    TArray<FString> Lines;
    Lines.Add(TEXT("镜头联动诊断"));
    Lines.Add(FString::Printf(TEXT("控制方：%s · 模式：%s%s"), *View.Control, *View.Mode,
        View.bTransitioning ? TEXT(" · 切换中") : TEXT("")));
    Lines.Add(FString::Printf(TEXT("session %d · set_revision %d · space_revision %d · mode_revision %d"),
        View.Identity.SessionId, View.Identity.SetRevision, View.Identity.SpaceRevision,
        View.Identity.ModeRevision));
    Lines.Add(FString::Printf(TEXT("配对：%s · %s %s"),
        View.bPaired ? *View.PairedObjectId : TEXT("未配对"), *View.TargetKind, *View.TargetPath));
    for (const FMtoULinkageObjectView& Object : View.Objects)
    {
        Lines.Add(FString::Printf(TEXT("对象 %s：%s · %s%s"),
            *Object.ObjectId,
            Object.bPaired ? *Object.TargetPath : TEXT("未配对"),
            Object.bNegotiated ? TEXT("已协商") : TEXT("未协商"),
            Object.ObjectId == TEXT("secondary") && View.bRemovingObject ? TEXT(" · 移除中") : TEXT("")));
    }
    Lines.Add(FString::Printf(TEXT("目标时间：%s · 帧 %s"),
        View.TargetEvalId.IsEmpty() ? TEXT("—") : *View.TargetEvalId,
        *FString::SanitizeFloat(View.TargetDisplayFrame)));
    Lines.Add(FString::Printf(TEXT("最新完整应用时间：%s · 帧 %s · 样本 %d"),
        View.AppliedEvalId.IsEmpty() ? TEXT("—") : *View.AppliedEvalId,
        *FString::SanitizeFloat(View.AppliedDisplayFrame), View.AppliedSampleSerial));
    Lines.Add(FString::Printf(TEXT("滞后：%s 秒（%s）· 目标超时等待 %s 秒"),
        *FString::SanitizeFloat(View.AppliedLagSeconds),
        View.bConverged ? TEXT("已同步") : TEXT("未收敛"),
        *FString::SanitizeFloat(View.TargetOverdueSeconds)));
    Lines.Add(FString::Printf(TEXT("恢复结果：%s"),
        !View.RecoveryResidual.IsEmpty() ? *View.RecoveryResidual
        : View.bWritersRestored ? TEXT("已恢复被接管的 writer") : TEXT("无待处理恢复")));
    Lines.Add(FString::Printf(TEXT("接管中：%s"), View.bTakeoverHeld ? TEXT("是") : TEXT("否")));
    Lines.Add(FString::Printf(TEXT("调度拒绝：%d%s"), View.RefusedGroupCount,
        (View.RefusedCode.IsEmpty() && View.RefusedMessage.IsEmpty()) ? TEXT("")
        : *FString::Printf(TEXT("（%s：%s）"), *View.RefusedCode, *View.RefusedMessage)));
    Lines.Add(FString::Printf(TEXT("详情：%s"), View.Detail.IsEmpty() ? TEXT("—") : *View.Detail));
    if (!View.Error.IsEmpty() || !View.ErrorCode.IsEmpty())
    {
        Lines.Add(FString::Printf(TEXT("错误：%s（%s）"), *View.Error, *View.ErrorCode));
    }
    return FText::FromString(FString::Join(Lines, TEXT("\n")));
}

/** Builds the one status view from an already-read axis snapshot. */
FMtoULiveLinkActorDetails::FStatusView BuildStatusView(
    const AMtoULiveLinkActor& Target, const FMtoUPreviewReadiness& Readiness,
    const FMtoUPanelSessionView& Session)
{
    FMtoULiveLinkActorDetails::FStatusView View;
    const EMtoUConnectionState Connection = Target.GetConnectionState();

    ESeverity ReadinessSeverity = ESeverity::Neutral;
    const FText ReadinessText = ReadinessHeadline(Readiness, ReadinessSeverity);
    ESeverity ConnectionSeverity = ESeverity::Neutral;
    const FText ConnectionText = ConnectionHeadline(
        Connection, Target.GetLinkSessionState(), ConnectionSeverity);

    View.Preview = ReadinessText;
    const bool bConnected = Connection == EMtoUConnectionState::Connected
        || Connection == EMtoUConnectionState::ConnectedAsSecondObject
        || Connection == EMtoUConnectionState::ConnectedPartialMorph
        || Connection == EMtoUConnectionState::ConnectedBoneOnly;
    View.Connection = bConnected
        ? FText::Format(LOCTEXT("ConnectedBackgroundUpdates", "{0}\n连接期间 UE 在后台保持更新"), ConnectionText)
        : ConnectionText;
    View.PreviewSeverity = ReadinessSeverity;
    View.ConnectionSeverity = ConnectionSeverity;
    View.State = FText::Format(LOCTEXT("StatusHeadline", "{0} · {1}"), ReadinessText, ConnectionText);
    View.Severity = ReadinessSeverity > ConnectionSeverity ? ReadinessSeverity : ConnectionSeverity;
    const EStatusIssue Issue = ClassifyIssue(Connection, Readiness);
    View.NextStep = NextStepText(Issue);
    View.Display = DisplayText(Target.GetDisplayTarget());

    const FString& ConnectionCode = Target.GetConnectionErrorCode();
    const FString& ConnectionDetail = Target.GetConnectionDetail();
    const bool bSessionActor = Session.Objects.ContainsByPredicate([&Target](const FMtoUSessionObjectSummary& Object)
    {
        return Object.Actor.Get() == &Target;
    });
    FMtoUDiagnosticRecord Record;
    if (Issue == EStatusIssue::PreviewFailed)
    {
        const bool bAmbiguous = Readiness.Diagnostics.Contains(TEXT("two indistinguishable source regions"));
        Record = DiagnosticRecord(bAmbiguous ? TEXT("PREVIEW_AMBIGUOUS_GARMENT") : TEXT("PREVIEW_REFRESH_FAILED"),
            Readiness.Diagnostics);
        if (bAmbiguous)
        {
            const FRegexPattern RegionPattern(TEXT("\\[([0-9]+) tris in sections? ([0-9/]+)\\]"));
            FRegexMatcher Matcher(RegionPattern, Readiness.Diagnostics);
            TArray<FString> CandidateLines;
            while (Matcher.FindNext())
            {
                CandidateLines.Add(FText::Format(
                    LOCTEXT("GarmentCandidate", "区段 {0}：{1} 个三角面"),
                    FText::FromString(Matcher.GetCaptureGroup(2)),
                    FText::FromString(Matcher.GetCaptureGroup(1))).ToString());
            }
            View.Candidates = FText::FromString(FString::Join(CandidateLines, TEXT("\n")));
        }
    }
    else if (!ConnectionCode.IsEmpty())
    {
        const EMtoUDiagnosticSeverity Severity = ConnectionSeverity == ESeverity::Error
            ? EMtoUDiagnosticSeverity::Error : ConnectionSeverity == ESeverity::Warning
            ? EMtoUDiagnosticSeverity::Warning : EMtoUDiagnosticSeverity::Info;
        Record = DiagnosticRecord(ConnectionCode, ConnectionDetail, Severity);
    }
    else if (Target.GetLinkSessionState() == EMtoULinkSessionState::Ended
        && (Session.Phase == EMtoUSessionPhase::Ended || Session.Phase == EMtoUSessionPhase::Error)
        && !Session.LastEndReason.IsEmpty())
    {
        Record = Session.LastEndReason;
    }
    else if (bSessionActor && Session.LastDiagnostic.SessionId == Session.PrimarySessionId
        && !Session.LastDiagnostic.IsEmpty())
    {
        Record = Session.LastDiagnostic;
    }
    else if (Issue == EStatusIssue::ConnectionBlocked)
    {
        Record = DiagnosticRecord(Connection == EMtoUConnectionState::PreviewMorphMismatch
            ? TEXT("PREVIEW_MORPH_MISMATCH") : TEXT(""), ConnectionDetail);
        if (Record.IsEmpty())
        {
            Record.Code = TEXT("UNKNOWN_DIAGNOSTIC");
        }
    }
    else if (Issue == EStatusIssue::QualityWarning)
    {
        Record = DiagnosticRecord(TEXT("PREVIEW_QUALITY_WARNING"), Readiness.Diagnostics, EMtoUDiagnosticSeverity::Warning);
    }
    else if (Connection == EMtoUConnectionState::PreviewNotReady)
    {
        Record = DiagnosticRecord(TEXT("PREVIEW_NOT_READY"), ConnectionDetail, EMtoUDiagnosticSeverity::Warning);
    }
    else if (Connection == EMtoUConnectionState::RemovedFromSet)
    {
        Record = DiagnosticRecord(TEXT("REMOVED_FROM_SET"), ConnectionDetail, EMtoUDiagnosticSeverity::Info);
    }
    else if (Issue == EStatusIssue::LinkPartial || Issue == EStatusIssue::LinkBoneOnly)
    {
        Record = DiagnosticRecord(Issue == EStatusIssue::LinkPartial ? TEXT("BLENDSHAPE_MISMATCH") : TEXT("CONNECTED_BONE_ONLY"),
            ConnectionDetail, EMtoUDiagnosticSeverity::Warning);
    }
    else if (FMtoUCharacterComposition::HasPrimaryDriver(Target.GetBinding())
        && !Target.GetCharacterPartDiagnostics().IsEmpty())
    {
        Record = DiagnosticRecord(TEXT("CHARACTER_PART_INCOMPATIBLE"), Target.GetCharacterPartDiagnostics());
    }
    else if (!ConnectionDetail.IsEmpty() || !Target.GetModelDiagnostics().IsEmpty())
    {
        Record = DiagnosticRecord({}, ConnectionDetail.IsEmpty() ? Target.GetModelDiagnostics() : ConnectionDetail,
            EMtoUDiagnosticSeverity::Info);
    }

    if (!Record.IsEmpty())
    {
        const FMtoUFormattedDiagnostic Diagnostic = MtoUFormatDiagnostic(Record);
        View.DiagnosticCode = Diagnostic.Code;
        View.Summary = Diagnostic.FormatCodeAndTitle();
        View.Cause = Diagnostic.Explanation;
        View.DiagnosticTooltip = FText::Format(LOCTEXT("ActorDiagnosticTooltip", "{0}\n{1}"), View.Summary, View.Cause);
        View.NextStep = Diagnostic.NextStep;
    }

    // The raw source strings are collected once. Summary and diagnostics often
    // carry the exact same failure, so showing both would duplicate the error.
    TArray<FString> RawMessages;
    auto AddRaw = [&RawMessages](const FString& Message)
    {
        if (!Message.IsEmpty())
        {
            RawMessages.AddUnique(Message);
        }
    };
    AddRaw(Readiness.Diagnostics);
    if (Readiness.Summary != Readiness.Diagnostics)
    {
        AddRaw(Readiness.Summary);
    }
    AddRaw(Target.GetCharacterPartDiagnostics());
    AddRaw(Target.GetModelDiagnostics());
    // The headline names the state; the failure behind an error is the detail.
    AddRaw(Target.GetConnectionDetail());
    View.RawDiagnostics = FText::FromString(FString::Join(RawMessages, TEXT("\n\n")));
    return View;
}

FText LinkageRestoreText(const FMtoULinkageView& View)
{
    return View.RecoveryResidual.IsEmpty() ? FText::GetEmpty()
        : DiagnosticText(TEXT("RECOVERY_REFUSED"), View.RecoveryResidual);
}

FText LinkageErrorText(const FMtoULinkageView& View)
{
    return DiagnosticText(View.ErrorCode, View.Error);
}
}

FString MtoUBuildFullDiagnosticsReport(const FMtoUSetupCheckInput& Input,
    const FMtoUCachePlaybackView& Cache, const FMtoULinkageView& Linkage,
    const TOptional<FMtoURealtimeMetrics>& Metrics)
{
    using namespace MtoUDiagnostics;
    const FMtoUPanelSessionView& Session = Input.Session;
    TArray<FString> Lines;
    Lines.Add(FString::Printf(TEXT("MtoU Live Link\nUE 插件：%s\nMaya 插件：%s\n协议版本：%d"),
        *Session.UnrealPluginVersion,
        Session.MayaPluginVersion.IsEmpty() ? TEXT("未报告") : *Session.MayaPluginVersion,
        Session.ProtocolVersion));
    Lines.Add(TEXT("\n首次设置检查"));
    for (const FMtoUSetupCheckItem& Item : MtoUEvaluateSetupChecks(Input).Items)
    {
        Lines.Add(Item.Title.ToString() + TEXT("：") + Item.StatusText.ToString());
        if (!Item.NextStep.IsEmpty())
        {
            Lines.Add(Item.NextStep.ToString());
        }
    }
    Lines.Add(TEXT("\n连接与会话状态"));
    Lines.Add(SessionConnection(Session).ToString());
    Lines.Add(TEXT("时间控制方：") + TimeAuthority(Session.TimeControl).ToString());
    Lines.Add(SessionObjects(Session).ToString());
    for (const FMtoUSessionObjectSummary& Object : Session.Objects)
    {
        Lines.Add(FString::Printf(TEXT("%s · %s · %s"), *Object.ObjectId, *Object.Workflow, *Object.ActorPath));
    }
    Lines.Add(TEXT("\n最近诊断\n") + Current(Session, Cache, Linkage).ToString());
    Lines.Add(TEXT("\n上次断开或结束原因"));
    Lines.Add(Session.LastEndReason.IsEmpty() ? TEXT("无")
        : MtoUFormatDiagnostic(Session.LastEndReason).FormatForDisplay().ToString());
    Lines.Add(TEXT("\n缓存播放\n") + CacheStateText(Cache).ToString() + TEXT("\n")
        + CacheSummaryText(Cache).ToString());
    const FText Performance = RealtimePerformance(Metrics);
    Lines.Add(Performance.IsEmpty() ? TEXT("\n实时预览性能：暂无读数") : TEXT("\n") + Performance.ToString());
    Lines.Add(TEXT("\n关卡中的 Binding Actor"));
    for (const FMtoULevelBindingEntry& Entry : Input.BindingActors)
    {
        const auto& Status = Entry.StatusView;
        Lines.Add(FString::Printf(TEXT("\n%s · %s\n绑定资产：%s · 主体网格：%s\n%s\n%s\n%s"),
            *Entry.ActorLabel, *Entry.ActorPath, *Entry.BindingName, *Entry.PrimaryMeshName,
            *Status.State.ToString(), *Status.Display.ToString(), *ObjectRole(Entry.PairedRole).ToString()));
        if (!Status.Summary.IsEmpty())
        {
            Lines.Add(Status.Summary.ToString());
            Lines.Add(Status.Cause.ToString());
            Lines.Add(TEXT("下一步：") + Status.NextStep.ToString());
        }
        if (!Status.Candidates.IsEmpty())
        {
            Lines.Add(Status.Candidates.ToString());
        }
        if (!Status.RawDiagnostics.IsEmpty())
        {
            Lines.Add(TEXT("Actor 原始诊断\n") + Status.RawDiagnostics.ToString());
        }
    }

    Lines.Add(TEXT("\n原始技术详情"));
    if (!Session.ListenerErrorCode.IsEmpty() || !Session.ListenerRawError.IsEmpty())
    {
        Lines.Add(FString::Printf(TEXT("监听：[%s] 端口 %d\n%s"),
            *Session.ListenerErrorCode, Session.Port, *Session.ListenerRawError));
    }
    const auto AddRaw = [&Lines](const TCHAR* Label, const FMtoUDiagnosticRecord& Record)
    {
        if (!Record.IsEmpty())
        {
            const FMtoUFormattedDiagnostic Formatted = MtoUFormatDiagnostic(Record);
            Lines.Add(FString::Printf(TEXT("%s：[%s] session %llu · %s\n%s"), Label,
                *Formatted.Code, static_cast<unsigned long long>(Record.SessionId), *Record.Source,
                *Formatted.RawDetails));
        }
    };
    AddRaw(TEXT("会话诊断"), Session.LastDiagnostic);
    AddRaw(TEXT("连接拒绝"), Session.LastConnectionRefusal);
    AddRaw(TEXT("结束原因"), Session.LastEndReason);
    if (!Cache.ErrorDetails.IsEmpty())
    {
        Lines.Add(TEXT("缓存错误\n") + Cache.ErrorDetails);
    }
    const FText LinkageRaw = LinkageDiagnosticsText(Linkage);
    if (!LinkageRaw.IsEmpty())
    {
        Lines.Add(LinkageRaw.ToString());
    }
    AddRaw(TEXT("界面操作拒绝"), MtoUGetLastEditorActionDiagnostic().LastRefusalRecord);
    return FString::Join(Lines, TEXT("\n"));
}

FString MtoUBuildFullDiagnosticsReport(UWorld* World)
{
    return MtoUBuildFullDiagnosticsReport(MtoUCollectSetupCheckInput(World),
        MtoUGetSessionCachePlaybackView(), MtoUGetLinkageView(), MtoUGetSessionRealtimeMetrics());
}

#undef LOCTEXT_NAMESPACE
