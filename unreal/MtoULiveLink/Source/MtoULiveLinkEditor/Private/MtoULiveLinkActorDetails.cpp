// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoULiveLinkActorDetails.h"

#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkBinding.h"
#include "MtoULiveLinkPreview.h"

#include "MtoULinkage.h"
#include "MtoUDiagnostics.h"
#include "MtoUPanel.h"
#include "MtoUSetupCheck.h"
#include "MtoULinkageEditor.h"

#include "DetailCategoryBuilder.h"
#include "DetailLayoutBuilder.h"
#include "IDetailPropertyRow.h"
#include "DetailWidgetRow.h"
#include "Engine/SkeletalMesh.h"
#include "Input/Reply.h"
#include "HAL/PlatformApplicationMisc.h"
#include "Misc/ScopedSlowTask.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "PropertyHandle.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Layout/SExpandableArea.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "MtoULiveLinkEditor"

namespace
{
using ESeverity = FMtoULiveLinkActorDetails::ESeverity;

FText CharacterSpaceText(EMtoUCharacterSpace Mode)
{
    return Mode == EMtoUCharacterSpace::BindingOrigin
        ? LOCTEXT("CharacterSpaceBinding", "以 Binding 为原点")
        : LOCTEXT("CharacterSpaceWorld", "关卡坐标");
}

TSharedRef<SButton> MakeOpenPanelButton()
{
    return SNew(SButton)
        .HAlign(HAlign_Center)
        .Text(LOCTEXT("OpenPanel", "打开 MtoU 面板"))
        .OnClicked_Lambda([]()
        {
            FMtoUPanel::OpenPanel();
            return FReply::Handled();
        });
}

FSlateColor SeverityColor(ESeverity Severity)
{
    switch (Severity)
    {
    case ESeverity::Info:
        return FSlateColor(FLinearColor(0.45f, 0.72f, 1.0f));
    case ESeverity::Success:
        return FSlateColor(FLinearColor(0.35f, 0.85f, 0.45f));
    case ESeverity::Warning:
        return FSlateColor(FLinearColor(1.0f, 0.75f, 0.25f));
    case ESeverity::Error:
        return FSlateColor(FLinearColor(1.0f, 0.35f, 0.25f));
    case ESeverity::Neutral:
    default:
        return FSlateColor::UseForeground();
    }
}

FText RefreshPreviewTooltip(TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    return Actor.IsValid()
        ? LOCTEXT("RefreshPreviewTooltip",
            "根据当前绑定输入重新生成预览；会结束当前会话并显示新网格。")
        : LOCTEXT("RefreshPreviewUnavailable",
            "选择绑定 Actor 后刷新预览。");
}

FText DeletePreviewTooltip(TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    return FMtoULiveLinkActorDetails::CanDeletePreview(Actor)
        ? LOCTEXT("DeletePreviewTooltip",
            "删除生成的预览，改为显示主体网格。")
        : LOCTEXT("DeletePreviewUnavailable",
            "生成可用预览后才能删除。");
}

FText GarmentComparisonTooltip(TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    const AMtoULiveLinkActor* Target = Actor.Get();
    if (!Target)
    {
        return LOCTEXT("ComparisonNoActor", "选择绑定 Actor 后比较服装。");
    }
    const FMtoUPreviewReadiness Readiness = Target->GetPreviewReadiness();
    if (!Readiness.IsUsable())
    {
        switch (Readiness.State)
        {
        case EMtoUPreviewState::Error:
            return LOCTEXT("ComparisonFailed", "预览生成失败；查看错误详情，修正输入后刷新预览。");
        case EMtoUPreviewState::Dirty:
            return LOCTEXT("ComparisonDirty", "当前输入尚无可用预览；先刷新预览。");
        case EMtoUPreviewState::Building:
            return LOCTEXT("ComparisonBuilding", "正在生成预览，请等待完成。");
        default:
            return LOCTEXT("ComparisonUnconfigured", "配置主体和预览网格，再刷新预览。");
        }
    }
    if (!Target->CanCompareGarments())
    {
        return LOCTEXT("ComparisonWrongDisplay", "先显示当前生成预览；动画工作流显示的原始角色不参与服装对比。");
    }
    return Target->GetDisplayTarget() == EMtoUDisplayTarget::OriginalGarment
        ? LOCTEXT("ComparisonShowGenerated", "显示生成服装；保持当前会话、姿势和角色部件。")
        : LOCTEXT("ComparisonShowOriginal", "显示原始服装；保持当前会话、姿势和角色部件。");
}

// Longest run without a space one line shows; the row wraps only at spaces,
// so an object path's '/' is no break. An eval_id carries the
// whole camera description and runs to kilobytes; the row keeps both ends of
// each long run and its tooltip keeps the full text.
constexpr int32 LinkageRunLimit = 52;

FText CompactLinkageRuns(const FText& Text)
{
    const FString Full = Text.ToString();
    FString Out;
    Out.Reserve(FMath::Min(Full.Len(), 512));
    int32 Start = 0;
    while (Start < Full.Len())
    {
        int32 End = Start;
        while (End < Full.Len() && Full[End] != TEXT(' ') && Full[End] != TEXT('\n'))
        {
            ++End;
        }
        const int32 Length = End - Start;
        if (Length > LinkageRunLimit)
        {
            const int32 Tail = LinkageRunLimit / 4;
            Out += Full.Mid(Start, LinkageRunLimit - Tail - 1);
            Out += TEXT("…");
            Out += Full.Mid(End - Tail, Tail);
        }
        else
        {
            Out += Full.Mid(Start, Length);
        }
        if (End < Full.Len())
        {
            Out.AppendChar(Full[End]);
        }
        Start = End + 1;
    }
    return FText::FromString(Out);
}

FText LinkageEnterTooltip(TWeakObjectPtr<AMtoULiveLinkActor> Actor, const FMtoULinkageView& View,
    const FMtoUTimeControlView& Time)
{
    if (!Actor.IsValid())
    {
        return LOCTEXT("LinkageEnterNoActor", "选择绑定 Actor 后进入镜头联动。");
    }
    if (Time.bTransitioning)
    {
        return LOCTEXT("LinkageEnterTransitioning", "正在切换镜头联动，请等待 Maya 确认。");
    }
    if (!View.bPaired)
    {
        return LOCTEXT("LinkageEnterUnpaired", "先点击“配对”，把这个角色与 Maya 配对。");
    }
    if (Time.Authority == EMtoUTimeAuthority::Sequence)
    {
        return LOCTEXT("LinkageEnterAlready", "已在镜头联动中：Level Sequence 控制时间和相机。");
    }
    if (Time.Authority == EMtoUTimeAuthority::Cache)
    {
        return LOCTEXT("LinkageEnterCached", "缓存播放中：先在 Maya 返回实时预览，再进入镜头联动。");
    }
    return LOCTEXT("LinkageEnterReady", "进入联动后，由 Level Sequence 控制时间和相机，Maya 跟随显示角色姿势。");
}

FText LinkageRealtimeTooltip(TWeakObjectPtr<AMtoULiveLinkActor> Actor, const FMtoULinkageView& View)
{
    if (!Actor.IsValid())
    {
        return LOCTEXT("LinkageRealtimeNoActor", "选择绑定 Actor 后返回实时。");
    }
    if (View.Mode != TEXT("linkage"))
    {
        return LOCTEXT("LinkageRealtimeWrongMode", "进入镜头联动后可返回实时。");
    }
    return LOCTEXT("LinkageRealtimeReady", "返回实时预览：Maya 恢复自己的时间和视图并暂停；目标仍由预览接管，点击“结束预览”交还。");
}

/**
 * Every Details transition names the next mode revision: the runtime accepts
 * only a revision newer than the one it holds, so passing the current one would
 * be refused as MODE_CONFLICT.
 */
int32 NextLinkageModeRevision(const FMtoULinkageView& View)
{
    return View.Identity.ModeRevision + 1;
}

FText LinkageEndTooltip(TWeakObjectPtr<AMtoULiveLinkActor> Actor, const FMtoULinkageView& View)
{
    if (!Actor.IsValid())
    {
        return LOCTEXT("LinkageEndNoActor", "选择绑定 Actor 后结束预览。");
    }
    if (View.Mode != TEXT("linkage") && !View.bTakeoverHeld)
    {
        return LOCTEXT("LinkageEndNothing", "没有需要结束的镜头联动。");
    }
    return LOCTEXT("LinkageEndReady", "结束预览：交还被接管的动画和轨道，恢复原来的播放；没能恢复的部分会在这里提示。");
}

FString PairedObjectOf(TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    return Actor.IsValid() ? MtoUGetLinkagePairedObject(*Actor) : FString();
}

FText LinkagePairStateText(TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    const FString Paired = PairedObjectOf(Actor);
    if (Paired == TEXT("character"))
    {
        return LOCTEXT("LinkagePairedPrimary", "已配对为主角色");
    }
    if (Paired == TEXT("secondary"))
    {
        return LOCTEXT("LinkagePairedSecondary", "已配对为副对象");
    }
    return LOCTEXT("LinkageUnpairedState", "未配对 Maya 对象");
}

FText LinkagePairTooltip(TWeakObjectPtr<AMtoULiveLinkActor> Actor, const FString& ObjectId)
{
    if (!Actor.IsValid())
    {
        return LOCTEXT("LinkagePairNoActor", "选择绑定 Actor 后配对 Maya 对象。");
    }
    if (!PairedObjectOf(Actor).IsEmpty())
    {
        return LOCTEXT("LinkagePairPaired", "解除配对后，需要重新配对才能进入镜头联动；进行中的连接不受影响。");
    }
    return ObjectId == TEXT("secondary")
        ? LOCTEXT("LinkagePairSecondaryReady",
            "把这个 Actor 配对为 Maya 中的副对象（骨骼道具或第二个角色）。"
            "副对象与主角色放在同一位置，重新连接后一起预览。")
        : LOCTEXT("LinkagePairReady", "把这个角色与 Maya 中连接的角色配对，配对后才能进入镜头联动。");
}

/** The second object's row: what the running set does with it. */
FText LinkageSecondaryText(const FMtoULinkageView& View)
{
    const FMtoULinkageObjectView* Secondary = View.Objects.FindByPredicate(
        [](const FMtoULinkageObjectView& Object) { return Object.ObjectId == TEXT("secondary"); });
    if (!Secondary)
    {
        return FText::GetEmpty();
    }
    if (View.bRemovingObject)
    {
        return LOCTEXT("LinkageSecondaryRemoving", "正在移除副对象，交还它原来的动画…");
    }
    if (Secondary->bNegotiated)
    {
        return LOCTEXT("LinkageSecondaryStreaming", "副对象已连接，随主角色一起预览");
    }
    return LOCTEXT("LinkageSecondaryPaired", "副对象已配对，Maya 重新连接后生效");
}

bool CanRemoveSecondary(const FMtoULinkageView& View)
{
    const FMtoULinkageObjectView* Secondary = View.Objects.FindByPredicate(
        [](const FMtoULinkageObjectView& Object) { return Object.ObjectId == TEXT("secondary"); });
    return Secondary && Secondary->bNegotiated && !View.bRemovingObject && !View.bTransitioning;
}

}

TSharedRef<IDetailCustomization> FMtoULiveLinkActorDetails::MakeInstance()
{
    return MakeShared<FMtoULiveLinkActorDetails>();
}

FText FMtoULiveLinkActorDetails::FormatCacheSummary(const FMtoUCachePlaybackView& View)
{
    return MtoUDiagnostics::CacheSummaryText(View);
}

FText FMtoULiveLinkActorDetails::CompactLinkageText(const FText& Text)
{
    return CompactLinkageRuns(Text);
}

FText FMtoULiveLinkActorDetails::FormatCacheState(const FMtoUCachePlaybackView& View)
{
    return MtoUDiagnostics::CacheStateText(View);
}

FText FMtoULiveLinkActorDetails::FormatLinkageStatus(
    const FMtoULinkageView& View, const FMtoUTimeControlView& Time)
{
    return MtoUDiagnostics::LinkageStatusText(View, Time);
}

bool FMtoULiveLinkActorDetails::CanEnterLinkage(
    const FMtoULinkageView& View, const FMtoUTimeControlView& Time)
{
    return View.bPaired && !Time.bTransitioning && Time.Authority == EMtoUTimeAuthority::Maya;
}

FText FMtoULiveLinkActorDetails::FormatLinkageLag(const FMtoULinkageView& View)
{
    return MtoUDiagnostics::LinkageLagText(View);
}

FText FMtoULiveLinkActorDetails::FormatLinkageRecovery(const FMtoULinkageView& View)
{
    return MtoUDiagnostics::LinkageRestoreText(View);
}

FText FMtoULiveLinkActorDetails::FormatLinkageDiagnostics(const FMtoULinkageView& View)
{
    return MtoUDiagnostics::LinkageDiagnosticsText(View);
}

bool FMtoULiveLinkActorDetails::bExpandAllGroups = false;

bool FMtoULiveLinkActorDetails::ParseSeekSourceFrame(const FString& Input, int32& OutFrame)
{
    return MtoUDiagnostics::ParseSeekSourceFrame(Input, OutFrame);
}

void FMtoULiveLinkActorDetails::CustomizeDetails(IDetailLayoutBuilder& DetailBuilder)
{
    TArray<TWeakObjectPtr<UObject>> Objects;
    DetailBuilder.GetObjectsBeingCustomized(Objects);
    TWeakObjectPtr<AMtoULiveLinkActor> Actor;
    for (const TWeakObjectPtr<UObject>& Object : Objects)
    {
        if (AMtoULiveLinkActor* Candidate = Cast<AMtoULiveLinkActor>(Object.Get()))
        {
            Actor = Candidate;
            break;
        }
    }

    // Curated rows own all status text.
    DetailBuilder.HideProperty(FName(TEXT("ConnectionState")));
    DetailBuilder.HideProperty(FName(TEXT("ConnectionDetail")));
    const TSharedRef<IPropertyHandle> CharacterSpace = DetailBuilder.GetProperty(FName(TEXT("CharacterSpace")));
    DetailBuilder.HideProperty(CharacterSpace);
    const TSharedRef<FStatusPresenter> Status = MakeShared<FStatusPresenter>(Actor);

    IDetailCategoryBuilder& Runtime = DetailBuilder.EditCategory(
        "MtoU Runtime", LOCTEXT("RuntimeCategory", "MtoU · 运行状态"),
        ECategoryPriority::Important);
    Runtime.InitiallyCollapsed(false);
    Runtime.AddCustomRow(LOCTEXT("RuntimeFilter", "预览 连接 状态"))
        .WholeRowContent()
        [
            SNew(SVerticalBox)
            + SVerticalBox::Slot().AutoHeight()
            [
                SNew(STextBlock)
                .AutoWrapText(true)
                .ColorAndOpacity_Lambda([Status]() { return SeverityColor(Status->Get().PreviewSeverity); })
                .Text_Lambda([Status]()
                {
                    return FText::Format(LOCTEXT("PreviewStateLine", "预览：{0}"), Status->Get().Preview);
                })
            ]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 3.0f, 0.0f, 0.0f)
            [
                SNew(STextBlock)
                .AutoWrapText(true)
                .ColorAndOpacity_Lambda([Status]() { return SeverityColor(Status->Get().ConnectionSeverity); })
                .Text_Lambda([Status]()
                {
                    return FText::Format(LOCTEXT("ConnectionStateLine", "连接：{0}"), Status->Get().Connection);
                })
            ]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 5.0f, 0.0f, 0.0f)
            [
                SNew(STextBlock)
                .AutoWrapText(true)
                .ColorAndOpacity_Lambda([Status]() { return SeverityColor(Status->Get().Severity); })
                .WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
                .Text_Lambda([Status]() { return Status->Get().Summary; })
                .ToolTipText_Lambda([Status]() { return Status->Get().DiagnosticTooltip; })
                .Visibility_Lambda([Status]()
                {
                    return Status->Get().Summary.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
                })
            ]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 3.0f, 0.0f, 0.0f)
            [
                SNew(STextBlock)
                .AutoWrapText(true)
                .ColorAndOpacity(FSlateColor::UseSubduedForeground())
                .Text_Lambda([Status]() { return Status->Get().NextStep; })
            ]
        ];

    Runtime.AddCustomRow(LOCTEXT("OpenPanel", "打开 MtoU 面板"))
        .WholeRowContent()[MakeOpenPanelButton()];

    IDetailCategoryBuilder& Character = DetailBuilder.EditCategory(
        "MtoU Character", LOCTEXT("CharacterCategory", "角色组成"),
        ECategoryPriority::Important);
    Character.InitiallyCollapsed(false);
    Character.AddCustomRow(LOCTEXT("PrimaryFilter", "主体"))
        .WholeRowContent()
        [
            SNew(STextBlock)
            .AutoWrapText(true)
            .Text_Lambda([Actor]()
            {
                const UMtoULiveLinkBinding* Binding = Actor.IsValid() ? Actor->GetBinding() : nullptr;
                const USkeletalMesh* Mesh = Binding ? Binding->SkeletalMesh.Get() : nullptr;
                return FText::Format(LOCTEXT("PrimaryValue", "主体：{0}"),
                    Mesh ? FText::FromString(Mesh->GetName()) : LOCTEXT("NoPrimary", "未指定"));
            })
            .ToolTipText_Lambda([Actor]()
            {
                const UMtoULiveLinkBinding* Binding = Actor.IsValid() ? Actor->GetBinding() : nullptr;
                const USkeletalMesh* Mesh = Binding ? Binding->SkeletalMesh.Get() : nullptr;
                return Mesh ? FText::FromString(Mesh->GetPathName()) : FText::GetEmpty();
            })
        ];
    Character.AddCustomRow(LOCTEXT("AdditionalPartsFilter", "附加部件"))
        .WholeRowContent()
        [
            SNew(SExpandableArea)
            .InitiallyCollapsed(!bExpandAllGroups)
            .HeaderContent()
            [
                SNew(STextBlock)
                .Text_Lambda([Actor]()
                {
                    const UMtoULiveLinkBinding* Binding = Actor.IsValid() ? Actor->GetBinding() : nullptr;
                    return FText::Format(LOCTEXT("AdditionalPartsCount", "附加部件：{0} 个"),
                        FText::AsNumber(Binding ? Binding->AdditionalParts.Num() : 0));
                })
            ]
            .BodyContent()
            [
                SNew(STextBlock)
                .AutoWrapText(true)
                .Text_Lambda([Actor]()
                {
                    const UMtoULiveLinkBinding* Binding = Actor.IsValid() ? Actor->GetBinding() : nullptr;
                    if (!Binding || Binding->AdditionalParts.IsEmpty())
                    {
                        return LOCTEXT("NoAdditionalParts", "无附加部件");
                    }
                    TArray<FString> Lines;
                    for (const FMtoUCharacterPart& Part : Binding->AdditionalParts)
                    {
                        // The asset name stays verbatim; only the two states the
                        // panel adds are user-facing text.
                        const FText Name = Part.SkeletalMesh
                            ? FText::FromString(Part.SkeletalMesh->GetName())
                            : LOCTEXT("NoPartMesh", "未指定网格");
                        Lines.Add(Part.bEnabled
                            ? Name.ToString()
                            : FText::Format(LOCTEXT("PartDisabled", "{0}（已停用）"), Name).ToString());
                    }
                    return FText::FromString(FString::Join(Lines, TEXT("\n")));
                })
                .ToolTipText_Lambda([Actor]()
                {
                    const UMtoULiveLinkBinding* Binding = Actor.IsValid() ? Actor->GetBinding() : nullptr;
                    TArray<FString> Paths;
                    if (Binding)
                    {
                        for (const FMtoUCharacterPart& Part : Binding->AdditionalParts)
                        {
                            if (Part.SkeletalMesh)
                            {
                                Paths.Add(Part.SkeletalMesh->GetPathName());
                            }
                        }
                    }
                    return FText::FromString(FString::Join(Paths, TEXT("\n")));
                })
            ]
        ];

    IDetailCategoryBuilder& Controls = DetailBuilder.EditCategory(
        "MtoU Preview Controls", LOCTEXT("ControlsCategory", "预览控制"),
        ECategoryPriority::Important);
    Controls.InitiallyCollapsed(false);
    Controls.AddProperty(DetailBuilder.GetProperty(FName(TEXT("Binding"))))
        .DisplayName(LOCTEXT("BindingAsset", "绑定资产"));
    Controls.AddProperty(DetailBuilder.GetProperty(FName(TEXT("GeneratedPreviewMesh"))))
        .DisplayName(LOCTEXT("GeneratedPreviewMesh", "生成的预览网格"));
    Controls.AddCustomRow(LOCTEXT("CharacterSpace", "角色坐标"))
        .NameContent()[SNew(STextBlock).Text(LOCTEXT("CharacterSpace", "角色坐标"))]
        .ValueContent()
        [
            SNew(SComboButton)
            .IsEnabled_Lambda([Actor, bSingleActor = Objects.Num() == 1]()
            {
                return bSingleActor && Actor.IsValid() && PairedObjectOf(Actor) != TEXT("secondary");
            })
            .ToolTipText(LOCTEXT("CharacterSpaceTooltip",
                "关卡坐标沿用 Maya 中的角色摆放。以 Binding 为原点使用关卡中 Binding Actor 的摆放。切换主角色坐标会重新连接。"))
            .ButtonContent()
            [
                SNew(STextBlock)
                .Text_Lambda([Actor]()
                {
                    if (!Actor.IsValid())
                    {
                        return FText::GetEmpty();
                    }
                    const FText Mode = CharacterSpaceText(Actor->GetDisplayedCharacterSpace());
                    return PairedObjectOf(Actor) == TEXT("secondary")
                        ? FText::Format(LOCTEXT("CharacterSpaceSecondary", "{0}（由主角色设置）"), Mode)
                        : Mode;
                })
            ]
            .OnGetMenuContent_Lambda([Actor, CharacterSpace]()
            {
                FMenuBuilder Menu(true, nullptr);
                for (const EMtoUCharacterSpace Mode : {EMtoUCharacterSpace::LevelWorld,
                         EMtoUCharacterSpace::BindingOrigin})
                {
                    Menu.AddMenuEntry(CharacterSpaceText(Mode), FText::GetEmpty(), FSlateIcon(),
                        FUIAction(FExecuteAction::CreateLambda([Actor, CharacterSpace, Mode]()
                        {
                            if (Actor.IsValid() && PairedObjectOf(Actor) != TEXT("secondary")
                                && Actor->GetCharacterSpace() != Mode)
                            {
                                CharacterSpace->SetValue(static_cast<uint8>(Mode));
                            }
                        })));
                }
                return Menu.MakeWidget();
            })
        ];
    Controls.AddCustomRow(LOCTEXT("DisplayFilter", "当前显示"))
        .WholeRowContent()
        [
            SNew(STextBlock)
            .AutoWrapText(true)
            .ColorAndOpacity(FSlateColor::UseSubduedForeground())
            .Text_Lambda([Status]() { return Status->Get().Display; })
        ];
    Controls.AddCustomRow(LOCTEXT("GarmentComparisonFilter", "服装对比"))
        .WholeRowContent()
        [
            SNew(SButton)
            .Text_Lambda([Actor]()
            {
                return Actor.IsValid()
                    && Actor->GetDisplayTarget() == EMtoUDisplayTarget::OriginalGarment
                    ? LOCTEXT("ShowGeneratedGarment", "显示生成服装")
                    : LOCTEXT("ShowOriginalGarment", "显示原始服装");
            })
            .ToolTipText_Lambda([Actor]() { return GarmentComparisonTooltip(Actor); })
            .IsEnabled_Lambda([Actor]() { return Actor.IsValid() && Actor->CanCompareGarments(); })
            .OnClicked_Lambda([Actor]() { return HandleGarmentComparisonClicked(Actor); })
        ];
    Controls.AddCustomRow(LOCTEXT("PreviewActionsFilter", "预览操作"))
        .WholeRowContent()
        [
            SNew(SHorizontalBox)
            + SHorizontalBox::Slot().AutoWidth().Padding(0.0f, 0.0f, 8.0f, 0.0f)
            [
                SNew(SButton)
                .Text(LOCTEXT("RefreshPreview", "刷新预览"))
                .ToolTipText_Lambda([Actor]() { return RefreshPreviewTooltip(Actor); })
                .IsEnabled_Lambda([Actor]() { return Actor.IsValid(); })
                .OnClicked_Lambda([Actor]() { return HandleRefreshPreviewClicked(Actor); })
            ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SButton)
                .Text(LOCTEXT("DeletePreview", "删除预览"))
                .ToolTipText_Lambda([Actor]() { return DeletePreviewTooltip(Actor); })
                .IsEnabled_Lambda([Actor]() { return CanDeletePreview(Actor); })
                .OnClicked_Lambda([Actor]()
                {
                    if (AMtoULiveLinkActor* Target = Actor.Get())
                    {
                        Target->NotifyGeneratedPreviewDeleted();
                    }
                    return FReply::Handled();
                })
            ]
        ];

    IDetailCategoryBuilder& Linkage = DetailBuilder.EditCategory(
        "MtoU Linkage", LOCTEXT("LinkageCategory", "镜头联动"), ECategoryPriority::Important);
    Linkage.InitiallyCollapsed(false);

    // Every linkage row reads MtoUGetLinkageView() through a Slate attribute, so a
    // row that is not invalidated keeps the text it was last painted with. Each row
    // therefore registers itself with the editor module, which invalidates the
    // registered rows whenever the runtime publishes a new view.
    auto AddLinkageRow = [&Linkage](const FText& FilterText, TSharedRef<SWidget> Widget)
    {
        FDetailWidgetRow& Row = Linkage.AddCustomRow(FilterText);
        Row.WholeRowContent()[Widget];
        FMtoULinkageEditor::RegisterLinkagePanelWidget(Row.WholeRowWidget.Widget);
    };
    // The protocol pairs the primary character ("character") and at most one
    // second object ("secondary"); each actor of the set serves one of them,
    // so the row names the role instead of asking for an id.
    const auto PairAs = [Actor](const FString& ObjectId)
    {
        AMtoULiveLinkActor* Target = Actor.Get();
        if (!Target)
        {
            return FReply::Handled();
        }
        FString Error, Code;
        const bool bPaired = MtoUPairLinkageTarget(*Target, ObjectId, Error, Code);
        if (bPaired && ObjectId == TEXT("character"))
        {
            FMtoULinkageEditor::SetObservedLinkageActor(Target);
        }
        MtoUReportEditorActionResult(bPaired, Code, Error);
        return FReply::Handled();
    };
    const auto UnpairedVisibility = [Actor]()
    {
        return PairedObjectOf(Actor).IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed;
    };
    AddLinkageRow(LOCTEXT("LinkagePairingFilter", "配对 Maya 对象"),
        SNew(SHorizontalBox)
            + SHorizontalBox::Slot().FillWidth(1.0f).VAlign(VAlign_Center).Padding(0.0f, 0.0f, 8.0f, 0.0f)
            [
                SNew(STextBlock)
                .AutoWrapText(true)
                .Text_Lambda([Actor]() { return LinkagePairStateText(Actor); })
            ]
            + SHorizontalBox::Slot().AutoWidth().Padding(0.0f, 0.0f, 4.0f, 0.0f)
            [
                SNew(SButton)
                .Text(LOCTEXT("LinkagePair", "配对为主角色"))
                .ToolTipText_Lambda([Actor]() { return LinkagePairTooltip(Actor, TEXT("character")); })
                .Visibility_Lambda(UnpairedVisibility)
                .IsEnabled_Lambda([Actor]() { return Actor.IsValid(); })
                .OnClicked_Lambda([PairAs]() { return PairAs(TEXT("character")); })
            ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SButton)
                .Text(LOCTEXT("LinkagePairSecondary", "配对为副对象"))
                .ToolTipText_Lambda([Actor]() { return LinkagePairTooltip(Actor, TEXT("secondary")); })
                .Visibility_Lambda(UnpairedVisibility)
                .IsEnabled_Lambda([Actor]() { return Actor.IsValid(); })
                .OnClicked_Lambda([PairAs]() { return PairAs(TEXT("secondary")); })
            ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SButton)
                .Text(LOCTEXT("LinkageClearPair", "解除配对"))
                .ToolTipText_Lambda([Actor]() { return LinkagePairTooltip(Actor, FString()); })
                .Visibility_Lambda([Actor]()
                {
                    return PairedObjectOf(Actor).IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
                })
                .OnClicked_Lambda([Actor]()
                {
                    AMtoULiveLinkActor* Target = Actor.Get();
                    if (!Target)
                    {
                        return FReply::Handled();
                    }
                    if (PairedObjectOf(Actor) == TEXT("character"))
                    {
                        FMtoULinkageEditor::SetObservedLinkageActor(nullptr);
                    }
                    MtoUClearLinkageTarget(*Target);
                    MtoUDismissEditorActionDiagnostic();
                    return FReply::Handled();
                })
            ]
        );

    AddLinkageRow(LOCTEXT("LinkageSecondaryFilter", "副对象"),
        SNew(SHorizontalBox)
            .Visibility_Lambda([]()
            {
                return LinkageSecondaryText(MtoUGetLinkageView()).IsEmpty()
                    ? EVisibility::Collapsed : EVisibility::Visible;
            })
            + SHorizontalBox::Slot().FillWidth(1.0f).VAlign(VAlign_Center).Padding(0.0f, 0.0f, 8.0f, 0.0f)
            [
                SNew(STextBlock)
                .AutoWrapText(true)
                .Text_Lambda([]() { return LinkageSecondaryText(MtoUGetLinkageView()); })
            ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SButton)
                .Text(LOCTEXT("LinkageRemoveSecondary", "移除副对象"))
                .ToolTipText(LOCTEXT("LinkageRemoveSecondaryTooltip",
                    "在当前连接内移除副对象：交还它原来的动画和轨道，主角色继续预览，不需要重新连接。"))
                .IsEnabled_Lambda([]() { return CanRemoveSecondary(MtoUGetLinkageView()); })
                .OnClicked_Lambda([]()
                {
                    FString Error, Code;
                    const bool bSucceeded = MtoURequestRemoveSecondaryObject(Error, Code);
                    MtoUReportEditorActionResult(bSucceeded, Code, Error);
                    return FReply::Handled();
                })
            ]
        );

    AddLinkageRow(LOCTEXT("LinkageActionsFilter", "联动操作"),
        SNew(SHorizontalBox)
            + SHorizontalBox::Slot().AutoWidth().Padding(0.0f, 0.0f, 8.0f, 0.0f)
            [
                SNew(SButton)
                .Text(LOCTEXT("LinkageEnter", "进入联动"))
                .ToolTipText_Lambda([Actor]()
                {
                    return LinkageEnterTooltip(Actor, MtoUGetLinkageView(), MtoUGetTimeControlView());
                })
                .IsEnabled_Lambda([Actor]()
                {
                    return Actor.IsValid() && FMtoULiveLinkActorDetails::CanEnterLinkage(
                        MtoUGetLinkageView(), MtoUGetTimeControlView());
                })
                .OnClicked_Lambda([Actor]()
                {
                    if (!Actor.IsValid())
                    {
                        return FReply::Handled();
                    }
                    const FMtoULinkageView View = MtoUGetLinkageView();
                    FString Error, Code;
                    const bool bSucceeded = MtoURequestLinkageEnter(NextLinkageModeRevision(View), Error, Code);
                    MtoUReportEditorActionResult(bSucceeded, Code, Error);
                    return FReply::Handled();
                })
            ]
            + SHorizontalBox::Slot().AutoWidth().Padding(0.0f, 0.0f, 8.0f, 0.0f)
            [
                SNew(SButton)
                .Text(LOCTEXT("LinkageRealtime", "返回实时"))
                .ToolTipText_Lambda([Actor]()
                {
                    return LinkageRealtimeTooltip(Actor, MtoUGetLinkageView());
                })
                .IsEnabled_Lambda([Actor]()
                {
                    const FMtoULinkageView View = MtoUGetLinkageView();
                    return Actor.IsValid() && View.Mode == TEXT("linkage") && !View.bTransitioning;
                })
                .OnClicked_Lambda([Actor]()
                {
                    if (!Actor.IsValid())
                    {
                        return FReply::Handled();
                    }
                    const FMtoULinkageView View = MtoUGetLinkageView();
                    FString Error, Code;
                    const bool bSucceeded = MtoURequestLinkageLeave(TEXT("realtime"), NextLinkageModeRevision(View), Error, Code);
                    MtoUReportEditorActionResult(bSucceeded, Code, Error);
                    return FReply::Handled();
                })
            ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SButton)
                .Text(LOCTEXT("LinkageEnd", "结束预览"))
                .ToolTipText_Lambda([Actor]()
                {
                    return LinkageEndTooltip(Actor, MtoUGetLinkageView());
                })
                .IsEnabled_Lambda([Actor]()
                {
                    const FMtoULinkageView View = MtoUGetLinkageView();
                    return Actor.IsValid()
                        && (View.Mode == TEXT("linkage") || View.bTakeoverHeld) && !View.bTransitioning;
                })
                .OnClicked_Lambda([Actor]()
                {
                    if (!Actor.IsValid())
                    {
                        return FReply::Handled();
                    }
                    const FMtoULinkageView View = MtoUGetLinkageView();
                    FString Error, Code;
                    const bool bSucceeded = MtoURequestLinkageLeave(TEXT("end"), NextLinkageModeRevision(View), Error, Code);
                    MtoUReportEditorActionResult(bSucceeded, Code, Error);
                    return FReply::Handled();
                })
            ]
        );

    AddLinkageRow(LOCTEXT("LinkageStatusRow", "联动状态"),
        SNew(STextBlock)
            .AutoWrapText(true)
            .Text_Lambda([]()
            {
                return MtoUDiagnostics::LinkageStatusText(MtoUGetLinkageView(), MtoUGetTimeControlView());
            })
        );

    AddLinkageRow(LOCTEXT("LinkageLagRow", "滞后"),
        SNew(STextBlock)
            .AutoWrapText(true)
            .ColorAndOpacity(FSlateColor(FLinearColor(1.0f, 0.75f, 0.25f)))
            .Text_Lambda([]() { return MtoUDiagnostics::LinkageLagText(MtoUGetLinkageView()); })
            .Visibility_Lambda([]()
            {
                return MtoUDiagnostics::LinkageLagText(MtoUGetLinkageView()).IsEmpty()
                    ? EVisibility::Collapsed : EVisibility::Visible;
            })
        );

    AddLinkageRow(LOCTEXT("LinkageRecoveryRow", "恢复结果"),
        SNew(STextBlock)
            .AutoWrapText(true)
            .ColorAndOpacity(FSlateColor(FLinearColor(1.0f, 0.75f, 0.25f)))
            .Text_Lambda([]() { return MtoUDiagnostics::LinkageRestoreText(MtoUGetLinkageView()); })
            .ToolTipText_Lambda([]() { return MtoUDiagnostics::LinkageRestoreText(MtoUGetLinkageView()); })
            .Visibility_Lambda([]()
            {
                return MtoUDiagnostics::LinkageRestoreText(MtoUGetLinkageView()).IsEmpty()
                    ? EVisibility::Collapsed : EVisibility::Visible;
            })
        );

    const auto LinkageError = []()
    {
        const FMtoUEditorActionDiagnostic& Action = MtoUGetLastEditorActionDiagnostic();
        return Action.ActiveRecord.IsEmpty() ? MtoUDiagnostics::LinkageErrorText(MtoUGetLinkageView())
            : MtoUFormatDiagnostic(Action.ActiveRecord).FormatForDisplay();
    };
    AddLinkageRow(LOCTEXT("LinkageDiagnosticsRow", "错误"),
        SNew(STextBlock)
            .AutoWrapText(true)
            .WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
            .ColorAndOpacity(FSlateColor(FLinearColor(1.0f, 0.35f, 0.25f)))
            .Text_Lambda(LinkageError)
            .ToolTipText_Lambda(LinkageError)
            .Visibility_Lambda([LinkageError]()
            {
                return LinkageError().IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
            })
        );

    IDetailCategoryBuilder& Advanced = DetailBuilder.EditCategory(
        "MtoU Advanced", LOCTEXT("AdvancedCategory", "高级设置与诊断"),
        ECategoryPriority::Default);
    Advanced.InitiallyCollapsed(!bExpandAllGroups);
    Advanced.AddCustomRow(LOCTEXT("GarmentOverrideFilter", "服装材质槽覆盖"))
        .WholeRowContent()
        [
            SNew(STextBlock)
            .AutoWrapText(true)
            .Text_Lambda([Actor]()
            {
                const UMtoULiveLinkBinding* Binding = Actor.IsValid() ? Actor->GetBinding() : nullptr;
                if (!Binding)
                {
                    return LOCTEXT("OverrideNeedsBinding", "服装材质槽覆盖：请先指定绑定资产。");
                }
                if (Binding->DriverGarmentSlotOverride.IsEmpty())
                {
                    return LOCTEXT("OverrideAutomatic", "服装材质槽覆盖：自动识别。可在绑定资产的 Driver Garment Slot Override 中指定已确认的材质槽。");
                }
                TArray<FString> Slots;
                for (const FName Slot : Binding->DriverGarmentSlotOverride)
                {
                    Slots.Add(Slot.ToString());
                }
                return FText::Format(LOCTEXT("OverrideManual", "服装材质槽覆盖：{0}（在绑定资产中编辑）"),
                    FText::FromString(FString::Join(Slots, TEXT(", "))));
            })
        ];
    Advanced.AddCustomRow(LOCTEXT("GarmentCandidatesFilter", "候选区段"))
        .WholeRowContent()
        [
            SNew(STextBlock)
            .AutoWrapText(true)
            .Text_Lambda([Status]() { return Status->Get().Candidates; })
            .Visibility_Lambda([Status]()
            {
                return Status->Get().Candidates.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
            })
        ];
    Advanced.AddCustomRow(LOCTEXT("OpenPanel", "打开 MtoU 面板"))
        .WholeRowContent()[MakeOpenPanelButton()];
    Advanced.AddCustomRow(LOCTEXT("CopyDiagnostics", "复制完整诊断"))
        .WholeRowContent()
        [
            SNew(SButton)
            .HAlign(HAlign_Center)
            .Text(LOCTEXT("CopyDiagnostics", "复制完整诊断"))
            .OnClicked_Lambda([Actor]()
            {
                const AMtoULiveLinkActor* Target = Actor.Get();
                const FString Report = MtoUBuildFullDiagnosticsReport(Target ? Target->GetWorld() : MtoUGetPanelEditorWorld());
                FPlatformApplicationMisc::ClipboardCopy(*Report);
                return FReply::Handled();
            })
        ];
}

FMtoULiveLinkActorDetails::FStatusView FMtoULiveLinkActorDetails::MakeStatusView(
    TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    if (AMtoULiveLinkActor* Target = Actor.Get())
    {
        return MtoUDiagnostics::BuildStatusView(*Target, Target->GetPreviewReadiness(), MtoUGetPanelSessionView());
    }
    FStatusView View;
    View.Preview = LOCTEXT("StatusNoActor", "未选择绑定 Actor");
    View.Connection = LOCTEXT("ConnectionIdle", "未连接");
    View.State = View.Preview;
    View.NextStep = LOCTEXT("NextStepNoActor",
        "选择绑定 Actor 后刷新或删除预览。");
    return View;
}

FMtoULiveLinkActorDetails::FStatusView FMtoULiveLinkActorDetails::MakeStatusViewForReadiness(
    TWeakObjectPtr<AMtoULiveLinkActor> Actor, const FMtoUPreviewReadiness& Readiness)
{
    return Actor.IsValid() ? MtoUDiagnostics::BuildStatusView(*Actor.Get(), Readiness, MtoUGetPanelSessionView())
        : MakeStatusView(Actor);
}

FMtoULiveLinkActorDetails::FStatusPresenter::FStatusPresenter(TWeakObjectPtr<AMtoULiveLinkActor> InActor)
    : Actor(InActor)
{
}

const FMtoULiveLinkActorDetails::FStatusView& FMtoULiveLinkActorDetails::FStatusPresenter::Get()
{
    AMtoULiveLinkActor* Target = Actor.Get();
    if (!Target)
    {
        // A destroyed actor drops its cached view instead of presenting the
        // state it had while it was alive.
        if (!bHasView || CachedKey.bHasActor)
        {
            CachedKey = FKey();
            View = FMtoULiveLinkActorDetails::MakeStatusView(TWeakObjectPtr<AMtoULiveLinkActor>());
            bHasView = true;
        }
        return View;
    }

    // The change key reads each axis once: readiness state and stage, the
    // connection state and its detail, the display selection. Readiness is read
    // through the actor's one coherent snapshot and only formatted when the key
    // moved.
    const FMtoUPreviewReadiness Readiness = Target->GetPreviewReadiness();
    const EMtoUConnectionState Connection = Target->GetConnectionState();
    const FString& ConnectionDetail = Target->GetConnectionDetail();
    const FString& ConnectionErrorCode = Target->GetConnectionErrorCode();
    const FMtoUPanelSessionView SessionView = MtoUGetPanelSessionView();
    const bool bInSession = SessionView.Objects.ContainsByPredicate([Target](const FMtoUSessionObjectSummary& Object)
    {
        return Object.Actor.Get() == Target;
    });
    const EMtoUDisplayTarget Display = Target->GetDisplayTarget();
    const EMtoULinkSessionState Session = Target->GetLinkSessionState();
    if (bHasView
        && CachedKey.bHasActor
        && CachedKey.State == Readiness.State
        && CachedKey.Stage == Readiness.Stage
        && CachedKey.Display == Display
        && CachedKey.Session == Session
        && CachedKey.PreviewDiagnostics == Readiness.Diagnostics
        && CachedKey.PreviewSummary == Readiness.Summary
        && CachedKey.Connection == Connection
        && CachedKey.ConnectionDetail == ConnectionDetail
        && CachedKey.ConnectionErrorCode == ConnectionErrorCode
        && CachedKey.SessionDiagnosticRevision == SessionView.DiagnosticRevision
        && CachedKey.SessionPhase == SessionView.Phase
        && CachedKey.SessionDiagnosticCode == SessionView.LastDiagnostic.Code
        && CachedKey.SessionEndCode == SessionView.LastEndReason.Code
        && CachedKey.bInSession == bInSession
        && CachedKey.ModelDiagnostics == Target->GetModelDiagnostics()
        && CachedKey.CharacterDiagnostics == Target->GetCharacterPartDiagnostics())
    {
        return View;
    }

    View = MtoUDiagnostics::BuildStatusView(*Target, Readiness, SessionView);
    CachedKey.bHasActor = true;
    CachedKey.State = Readiness.State;
    CachedKey.Stage = Readiness.Stage;
    CachedKey.PreviewDiagnostics = Readiness.Diagnostics;
    CachedKey.PreviewSummary = Readiness.Summary;
    CachedKey.Display = Display;
    CachedKey.Session = Session;
    CachedKey.Connection = Connection;
    CachedKey.ConnectionDetail = ConnectionDetail;
    CachedKey.ConnectionErrorCode = ConnectionErrorCode;
    CachedKey.SessionDiagnosticRevision = SessionView.DiagnosticRevision;
    CachedKey.SessionPhase = SessionView.Phase;
    CachedKey.SessionDiagnosticCode = SessionView.LastDiagnostic.Code;
    CachedKey.SessionEndCode = SessionView.LastEndReason.Code;
    CachedKey.bInSession = bInSession;
    CachedKey.ModelDiagnostics = Target->GetModelDiagnostics();
    CachedKey.CharacterDiagnostics = Target->GetCharacterPartDiagnostics();
    bHasView = true;
    return View;
}

bool FMtoULiveLinkActorDetails::CanDeletePreview(TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    return Actor.IsValid() && Actor->GetPreviewReadiness().IsUsable();
}

FReply FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(
    TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    if (AMtoULiveLinkActor* Target = Actor.Get())
    {
        if (Target->GetDisplayTarget() == EMtoUDisplayTarget::OriginalGarment)
        {
            Target->RestoreGeneratedGarment();
        }
        else
        {
            Target->ShowOriginalGarment();
        }
    }
    return FReply::Handled();
}

FReply FMtoULiveLinkActorDetails::HandleRefreshPreviewClicked(TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    if (AMtoULiveLinkActor* Target = Actor.Get())
    {
        FScopedSlowTask Progress(5.0f, LOCTEXT(
            "PreparingPreview", "正在生成预览网格"));
        Progress.MakeDialogDelayed(0.25f);
        FMtoUPreviewPreparation::RefreshActor(
            *Target,
            [&Progress](EMtoUPreviewBuildStage Stage)
            {
                Progress.EnterProgressFrame(1.0f, MtoUDiagnostics::PreviewStageText(Stage));
            });
    }
    return FReply::Handled();
}

#undef LOCTEXT_NAMESPACE
