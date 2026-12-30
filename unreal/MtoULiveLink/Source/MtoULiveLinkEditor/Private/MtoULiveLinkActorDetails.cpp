// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoULiveLinkActorDetails.h"

#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkBinding.h"
#include "MtoULiveLinkPreviewDetail.h"

#include "MtoUSequenceFollow.h"
#include "MtoUDiagnostics.h"
#include "MtoUPanel.h"
#include "MtoUSetupCheck.h"
#include "MtoUSequenceEditor.h"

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
    if (!Actor.IsValid())
    {
        return LOCTEXT("RefreshPreviewUnavailable", "选择绑定 Actor 后刷新预览。");
    }
    if (Actor->GetPreviewReadiness().State == EMtoUPreviewState::Building)
    {
        return LOCTEXT("RefreshInProgress", "正在刷新预览，请等待结果。");
    }
    const FMtoUPreviewInputProblem Problem = MtoUCheckPreviewInputs(Actor->GetBinding());
    if (!Problem.Guidance.IsEmpty())
    {
        return Problem.Guidance;
    }
    return LOCTEXT("RefreshPreviewTooltip",
        "刷新会断开此角色所在的整个连接。成功后请在 Maya 点击「连接」。");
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

FString PairedObjectOf(TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    return Actor.IsValid() ? MtoUGetPairedObject(*Actor) : FString();
}

FText PairStateText(TWeakObjectPtr<AMtoULiveLinkActor> Actor)
{
    const FString Paired = PairedObjectOf(Actor);
    if (Paired == TEXT("character"))
    {
        return LOCTEXT("PairedPrimary", "已配对为主角色");
    }
    if (Paired == TEXT("secondary"))
    {
        return LOCTEXT("PairedSecondary", "已配对为副对象");
    }
    return LOCTEXT("PairingUnpairedState", "未配对 Maya 对象");
}

FText PairTooltip(TWeakObjectPtr<AMtoULiveLinkActor> Actor, const FString& ObjectId)
{
    if (!Actor.IsValid())
    {
        return LOCTEXT("PairNoActor", "选择绑定 Actor 后配对 Maya 对象。");
    }
    if (!PairedObjectOf(Actor).IsEmpty())
    {
        return LOCTEXT("PairPaired",
            "解除已连接对象的配对会断开整个连接，需手动重新连接。"
            "只想停止副对象预览并保留主角色时，请用“只看主角色”。");
    }
    return ObjectId == TEXT("secondary")
        ? LOCTEXT("PairSecondaryReady",
            "把这个 Actor 配对为 Maya 中的副对象（骨骼道具或第二个角色）。"
            "使用绑定原点时，副对象与主角色放在同一位置。在 Maya 加入副对象并连接后一起预览。")
        : LOCTEXT("PairReady", "把这个角色与 Maya 中的主角色配对。");
}

bool HasSecondary(const FMtoUPanelSessionView& Session)
{
    return Session.bConnected && Session.Objects.ContainsByPredicate(
        [](const FMtoUSessionObjectSummary& Object) { return Object.ObjectId == TEXT("secondary"); });
}
}

TSharedRef<IDetailCustomization> FMtoULiveLinkActorDetails::MakeInstance()
{
    return MakeShared<FMtoULiveLinkActorDetails>();
}

bool FMtoULiveLinkActorDetails::bExpandAllGroups = false;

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
                .IsEnabled_Lambda([Actor]()
                {
                    return Actor.IsValid() && Actor->GetPreviewReadiness().State != EMtoUPreviewState::Building
                        && MtoUCheckPreviewInputs(Actor->GetBinding()).Diagnostics.IsEmpty();
                })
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

    Controls.AddCustomRow(LOCTEXT("RefreshGuidance", "刷新预览"))
        .WholeRowContent()
        [
            SNew(STextBlock)
            .AutoWrapText(true)
            .Text_Lambda([Actor]() { return RefreshPreviewTooltip(Actor); })
        ];

    IDetailCategoryBuilder& Pairing = DetailBuilder.EditCategory(
        "MtoU Pairing", LOCTEXT("PairingCategory", "Maya 对象配对"), ECategoryPriority::Important);
    Pairing.InitiallyCollapsed(false);

    auto AddPairingRow = [&Pairing](const FText& FilterText, TSharedRef<SWidget> Widget)
    {
        Pairing.AddCustomRow(FilterText).WholeRowContent()[Widget];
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
        const bool bPaired = MtoUPairTarget(*Target, ObjectId, Error, Code);
        MtoUReportEditorActionResult(bPaired, Code, Error);
        return FReply::Handled();
    };
    const auto UnpairedVisibility = [Actor]()
    {
        return PairedObjectOf(Actor).IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed;
    };
    AddPairingRow(LOCTEXT("PairingFilter", "配对 Maya 对象"),
        SNew(SHorizontalBox)
            + SHorizontalBox::Slot().FillWidth(1.0f).VAlign(VAlign_Center).Padding(0.0f, 0.0f, 8.0f, 0.0f)
            [
                SNew(STextBlock)
                .AutoWrapText(true)
                .Text_Lambda([Actor]() { return PairStateText(Actor); })
            ]
            + SHorizontalBox::Slot().AutoWidth().Padding(0.0f, 0.0f, 4.0f, 0.0f)
            [
                SNew(SButton)
                .Text(LOCTEXT("Pair", "配对为主角色"))
                .ToolTipText_Lambda([Actor]() { return PairTooltip(Actor, TEXT("character")); })
                .Visibility_Lambda(UnpairedVisibility)
                .IsEnabled_Lambda([Actor]() { return Actor.IsValid(); })
                .OnClicked_Lambda([PairAs]() { return PairAs(TEXT("character")); })
            ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SButton)
                .Text(LOCTEXT("PairSecondary", "配对为副对象"))
                .ToolTipText_Lambda([Actor]() { return PairTooltip(Actor, TEXT("secondary")); })
                .Visibility_Lambda(UnpairedVisibility)
                .IsEnabled_Lambda([Actor]() { return Actor.IsValid(); })
                .OnClicked_Lambda([PairAs]() { return PairAs(TEXT("secondary")); })
            ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SButton)
                .Text(LOCTEXT("PairingClearPair", "解除配对"))
                .ToolTipText_Lambda([Actor]() { return PairTooltip(Actor, FString()); })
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
                    MtoUClearTarget(*Target);
                    MtoUDismissEditorActionDiagnostic();
                    return FReply::Handled();
                })
            ]
        );

    AddPairingRow(LOCTEXT("PairingSecondaryFilter", "副对象"),
        SNew(SHorizontalBox)
            .Visibility_Lambda([]()
            {
                return HasSecondary(MtoUGetPanelSessionView()) ? EVisibility::Visible : EVisibility::Collapsed;
            })
            + SHorizontalBox::Slot().FillWidth(1.0f).VAlign(VAlign_Center).Padding(0.0f, 0.0f, 8.0f, 0.0f)
            [
                SNew(STextBlock)
                .AutoWrapText(true)
                .Text(LOCTEXT("SecondaryConnected", "副对象已连接，随主角色一起预览"))
            ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SButton)
                .Text_Lambda([]()
                {
                    return MtoUGetPanelSessionView().TimeControl.bFollowing
                        ? LOCTEXT("PairingStopFollowSecondary", "停止联动，只看主角色")
                        : LOCTEXT("PairingRemoveSecondary", "只看主角色");
                })
                .ToolTipText(LOCTEXT("PairingRemoveSecondaryTooltip",
                    "停止联动，主角色继续实时预览。副对象仍保留在 Maya 预设中，需主动加入并重连。"))
                .IsEnabled_Lambda([]()
                {
                    const FMtoUPanelSessionView Session = MtoUGetPanelSessionView();
                    return HasSecondary(Session) && !Session.TimeControl.bTransitioning;
                })
                .OnClicked_Lambda([]()
                {
                    FString Error, Code;
                    const bool bSucceeded = MtoURequestRemoveSecondaryObject(Error, Code);
                    MtoUReportEditorActionResult(bSucceeded, Code, Error);
                    return FReply::Handled();
                })
            ]
        );

    if (Objects.Num() == 1 && Actor.IsValid() && !Actor->IsTemplate())
    {
        AddPairingRow(LOCTEXT("ReplacementFilter", "替换角色"), FMtoUSequenceEditor::ReplacementPicker(Actor));
    }

    const auto PairingError = []()
    {
        const FMtoUEditorActionDiagnostic& Action = MtoUGetLastEditorActionDiagnostic();
        return Action.ActiveRecord.IsEmpty() ? FText::GetEmpty()
            : MtoUFormatDiagnostic(Action.ActiveRecord).FormatForDisplay();
    };
    AddPairingRow(LOCTEXT("PairingDiagnosticsRow", "错误"),
        SNew(STextBlock)
            .AutoWrapText(true)
            .WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
            .ColorAndOpacity(FSlateColor(FLinearColor(1.0f, 0.35f, 0.25f)))
            .Text_Lambda(PairingError)
            .ToolTipText_Lambda(PairingError)
            .Visibility_Lambda([PairingError]()
            {
                return PairingError().IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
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
        && CachedKey.GarmentConflict == Readiness.GarmentConflict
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
    CachedKey.GarmentConflict = Readiness.GarmentConflict;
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
    if (AMtoULiveLinkActor* Target = Actor.Get(); Target
        && Target->GetPreviewReadiness().State != EMtoUPreviewState::Building
        && MtoUCheckPreviewInputs(Target->GetBinding()).Diagnostics.IsEmpty())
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
