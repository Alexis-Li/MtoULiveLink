// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUPanel.h"

#include "MtoUDiagnostics.h"
#include "MtoUSequenceFollow.h"
#include "MtoUSequenceEditor.h"
#include "MtoUSetupCheck.h"
#include "MtoUShotExportWindow.h"

#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "HAL/PlatformApplicationMisc.h"
#include "ISequencer.h"
#include "MovieSceneSequence.h"
#include "Styling/AppStyle.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SExpandableArea.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Text/STextBlock.h"
#include "WorkspaceMenuStructure.h"
#include "WorkspaceMenuStructureModule.h"

#define LOCTEXT_NAMESPACE "MtoUPanel"

const FName FMtoUPanel::TabId(TEXT("MtoULiveLinkPanel"));

namespace
{
TWeakPtr<SDockTab> LivePanelTab;
const FText PanelTitle = LOCTEXT("TabTitle", "MtoU Live Link");

TSharedRef<STextBlock> WrappedText(const TAttribute<FText>& Text, bool bHeading = false)
{
    return SNew(STextBlock)
        .Text(Text)
        .AutoWrapText(true)
        .WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
        .Font(FAppStyle::GetFontStyle(bHeading ? TEXT("DetailsView.CategoryFontStyle") : TEXT("NormalFont")));
}

template<typename Getter>
TSharedRef<STextBlock> LiveText(Getter&& Get)
{
    return WrappedText(TAttribute<FText>::CreateLambda(Forward<Getter>(Get)));
}

TSharedRef<SButton> PanelButton(const TAttribute<FText>& Label, const FOnClicked& Clicked)
{
    return SNew(SButton)
        .OnClicked(Clicked)
        [WrappedText(Label)];
}

TSharedRef<SBorder> Section(const TSharedRef<SWidget>& Content)
{
    return SNew(SBorder)
        .BorderImage(FAppStyle::GetBrush(TEXT("Brushes.Panel")))
        .Padding(12.0f)
        [Content];
}

FSlateColor SetupColor(EMtoUSetupCheckStatus Status)
{
    switch (Status)
    {
    case EMtoUSetupCheckStatus::Ready:
        return FSlateColor(FLinearColor(0.45f, 0.84f, 0.54f));
    case EMtoUSetupCheckStatus::InProgress:
        return FSlateColor(FLinearColor(0.50f, 0.73f, 1.0f));
    default:
        return FSlateColor(FLinearColor(1.0f, 0.76f, 0.37f));
    }
}

class SMtoUPanel final : public SCompoundWidget
{
public:
    SLATE_BEGIN_ARGS(SMtoUPanel) {}
#if WITH_DEV_AUTOMATION_TESTS
        SLATE_ARGUMENT(TSharedPtr<FMtoUPanel::FTestState>, TestState)
#endif
    SLATE_END_ARGS()

    void Construct(const FArguments& Args)
    {
#if WITH_DEV_AUTOMATION_TESTS
        TestState = Args._TestState;
#endif
        ReadState();

        ChildSlot
        [
            SNew(SBorder)
            .BorderImage(FAppStyle::GetBrush(TEXT("Brushes.Recessed")))
            .Padding(0.0f)
            [
                SNew(SScrollBox)
                + SScrollBox::Slot().Padding(10.0f, 10.0f, 10.0f, 6.0f)
                [BuildSetupSection()]
                + SScrollBox::Slot().Padding(10.0f, 0.0f, 10.0f, 6.0f)
                [BuildSessionSection()]
                + SScrollBox::Slot().Padding(10.0f, 0.0f, 10.0f, 6.0f)
                [BuildSequenceSection()]
                + SScrollBox::Slot().Padding(10.0f, 0.0f, 10.0f, 6.0f)
                [BuildActionSection()]
                + SScrollBox::Slot().Padding(10.0f, 0.0f, 10.0f, 6.0f)
                [
                    Section(SNew(SVerticalBox)
                        + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 0.0f, 0.0f, 6.0f)
                        [WrappedText(LOCTEXT("BindingActors", "关卡中的 Binding Actor"), true)]
                        + SVerticalBox::Slot().AutoHeight()
                        [SAssignNew(ActorRows, SVerticalBox)])
                ]
                + SScrollBox::Slot().Padding(10.0f, 0.0f, 10.0f, 10.0f)
                [
                    Section(SNew(SVerticalBox)
                        + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 0.0f, 0.0f, 6.0f)
                        [WrappedText(LOCTEXT("Tools", "工具入口"), true)]
                        + SVerticalBox::Slot().AutoHeight()
                        [
                            SNew(SButton).Tag("MtoUOpenShotExport").Text(LOCTEXT("ShotExport", "导出相机到 Maya…"))
                            .OnClicked_Lambda([]()
                            {
                                MtoUShotExportWindow::OpenFromPanel();
                                return FReply::Handled();
                            })
                        ])
                ]
            ]
        ];
        BuildActorRows();
        UpdateSequenceButton();
        MtoUOnCacheSwitchChanged().AddSP(this, &SMtoUPanel::ReadState);
        RegisterActiveTimer(0.25f, FWidgetActiveTimerDelegate::CreateSP(this, &SMtoUPanel::OnRefresh));
    }

#if WITH_DEV_AUTOMATION_TESTS
    void RefreshForTesting() { ReadState(); }
#endif

private:
    TSharedRef<SWidget> BuildSetupSection()
    {
        const TSharedRef<SVerticalBox> Items = SNew(SVerticalBox);
        for (int32 Index = 0; Index < Setup.Items.Num(); ++Index)
        {
            const TSharedRef<STextBlock> StateLine = LiveText([this, Index]()
            {
                const FMtoUSetupCheckItem& Item = Setup.Items[Index];
                return FText::Format(LOCTEXT("SetupState", "{0}：{1}"), Item.Title, Item.StatusText);
            });
            StateLine->SetColorAndOpacity(TAttribute<FSlateColor>::CreateLambda([this, Index]()
            {
                return SetupColor(Setup.Items[Index].Status);
            }));
            Items->AddSlot().AutoHeight().Padding(0.0f, 6.0f, 0.0f, 0.0f)[StateLine];
            const TSharedRef<STextBlock> NextStep = LiveText([this, Index]() { return Setup.Items[Index].NextStep; });
            NextStep->SetVisibility(TAttribute<EVisibility>::CreateLambda([this, Index]()
            {
                return Setup.Items[Index].NextStep.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
            }));
            Items->AddSlot().AutoHeight().Padding(0.0f, 2.0f, 0.0f, 0.0f)[NextStep];
        }
        return Section(SAssignNew(SetupArea, SExpandableArea)
            .InitiallyCollapsed(Setup.bAllReady)
            .HeaderContent()
            [
                LiveText([this]()
                {
                    return Setup.bAllReady ? LOCTEXT("SetupReady", "首次设置检查 · 全部就绪")
                        : LOCTEXT("Setup", "首次设置检查");
                })
            ]
            .BodyContent()[Items]);
    }

    TSharedRef<SWidget> BuildSessionSection()
    {
        const TSharedRef<STextBlock> PerformanceLine = LiveText([this]() { return Performance; });
        PerformanceLine->SetVisibility(TAttribute<EVisibility>::CreateLambda([this]()
        {
            return Performance.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
        }));
        const TSharedRef<STextBlock> DiagnosticLine = LiveText([this]() { return Diagnostic; });
        DiagnosticLine->SetToolTipText(TAttribute<FText>::CreateLambda([this]() { return Diagnostic; }));
        const TSharedRef<STextBlock> EndReasonLine = LiveText([this]() { return EndReason; });
        EndReasonLine->SetToolTipText(TAttribute<FText>::CreateLambda([this]() { return EndReason; }));
        EndReasonLine->SetVisibility(TAttribute<EVisibility>::CreateLambda([this]()
        {
            return EndReason.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
        }));
        return Section(SNew(SVerticalBox)
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 0.0f, 0.0f, 6.0f)
            [WrappedText(LOCTEXT("Session", "连接与会话状态"), true)]
            + SVerticalBox::Slot().AutoHeight()
            [LiveText([this]() { return Connection; })]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 4.0f, 0.0f, 0.0f)
            [LiveText([this]() { return Authority; })]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 8.0f, 0.0f, 0.0f)
            [LiveText([this]() { return Objects; })]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 8.0f, 0.0f, 0.0f)
            [PerformanceLine]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 8.0f, 0.0f, 0.0f)
            [WrappedText(LOCTEXT("Diagnostic", "最近诊断"), true)]
            + SVerticalBox::Slot().AutoHeight()
            [DiagnosticLine]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 8.0f, 0.0f, 0.0f)
            [EndReasonLine]);
    }

    void UpdateSequenceButton()
    {
        // Slate skips bound enabled and text attributes on collapsed widgets.
        // Apply all three values together, including when an action disappears.
        const FMtoUTimeControlView& Time = Inputs.Session.TimeControl;
        const bool bPending = Time.bTransitioning || Time.bWaitingForCheck;
        const bool bAvailable = Time.bFollowing || bPending || Time.bCanSwitchFromCache
            || (Time.bConnected && Time.bSequenceSupported && Time.Authority == EMtoUTimeAuthority::Maya);
        SequenceButton->SetEnabled(bAvailable);
        SequenceButton->SetVisibility(bAvailable ? EVisibility::Visible : EVisibility::Collapsed);
        SequenceLabel->SetText(bPending ? LOCTEXT("CancelFollow", "取消联动请求")
            : Time.bCanSwitchFromCache ? LOCTEXT("SwitchFollow", "退出缓存并开始联动")
            : Time.bFollowing ? LOCTEXT("StopFollow", "结束联动") : LOCTEXT("StartFollow", "开始联动"));
    }

    TSharedRef<SWidget> BuildSequenceSection()
    {
        SequenceLabel = WrappedText(FText::GetEmpty());
        return Section(SNew(SVerticalBox)
            + SVerticalBox::Slot().AutoHeight()
            [WrappedText(LOCTEXT("Sequence", "序列联动"), true)]
            + SVerticalBox::Slot().AutoHeight().Padding(0, 4, 0, 0)
            [LiveText([this]() { return SequenceStatus; })]
            + SVerticalBox::Slot().AutoHeight().Padding(0, 6, 0, 0)
            [
                SAssignNew(SequenceButton, SButton)
                .Tag("MtoUSequenceFollow")
                .OnClicked_Lambda([this]()
                {
                    const FMtoUTimeControlView& Time = Inputs.Session.TimeControl;
                    FString Error, Code;
                    const bool bSucceeded = MtoURequestSequenceFollow(
                        !Time.bFollowing && !Time.bTransitioning && !Time.bWaitingForCheck,
                        Error, Code, Time.bCanSwitchFromCache);
                    MtoUReportSequenceActionResult(bSucceeded, Code, Error);
                    ReadState();
                    return FReply::Handled();
                })
                [SequenceLabel.ToSharedRef()]
            ]);
    }

    bool ShowCache() const
    {
        return MtoUDiagnostics::ShowCache(Inputs.Session, Cache);
    }

    TSharedRef<SButton> CacheButton(const TAttribute<FText>& Label,
        bool (FMtoUCachePlaybackView::*CanRun)() const, bool (*Run)(), const TCHAR* RawFailure)
    {
        const TSharedRef<SButton> Button = PanelButton(Label, FOnClicked::CreateLambda([this, Run, RawFailure]()
        {
            const bool bSucceeded = Run();
            const FMtoUCachePlaybackView Latest = MtoUGetSessionCachePlaybackView();
            MtoUReportEditorActionResult(bSucceeded, TEXT("CACHE_PLAYBACK_FAILED"),
                Latest.ErrorDetails.IsEmpty() ? FString(RawFailure) : Latest.ErrorDetails);
            ReadState();
            return FReply::Handled();
        }));
        Button->SetVisibility(TAttribute<EVisibility>::CreateLambda([this, CanRun]()
        {
            return ShowCache() && (Cache.*CanRun)() ? EVisibility::Visible : EVisibility::Collapsed;
        }));
        Button->SetEnabled(TAttribute<bool>::CreateLambda([this, CanRun]() { return (Cache.*CanRun)(); }));
        return Button;
    }

    TSharedRef<SWidget> BuildActionSection()
    {
        const TSharedRef<STextBlock> CopyFeedback = LiveText([this]() { return Feedback; });
        CopyFeedback->SetVisibility(TAttribute<EVisibility>::CreateLambda([this]()
        {
            return Feedback.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
        }));
        const TSharedRef<SButton> EndButton = PanelButton(LOCTEXT("EndPreview", "结束预览"),
            FOnClicked::CreateLambda([this]()
            {
                const FReply Reply = FMtoUPanel::EndPreview();
                ReadState();
                return Reply;
            }));
        EndButton->SetEnabled(TAttribute<bool>::CreateLambda([this]() { return CanEndPreview(); }));
        EndButton->SetVisibility(TAttribute<EVisibility>::CreateLambda([this]()
        {
            return CanEndPreview() ? EVisibility::Visible : EVisibility::Collapsed;
        }));
        EndButton->SetToolTipText(LOCTEXT("EndReady", "断开当前 Maya 连接，恢复被替换角色的显示。"));
        const auto CacheLine = LiveText([this]() { return CacheStatus; });
        CacheLine->SetVisibility(TAttribute<EVisibility>::CreateLambda([this]()
        {
            return ShowCache() ? EVisibility::Visible : EVisibility::Collapsed;
        }));
        const auto SummaryLine = LiveText([this]() { return CacheSummary; });
        SummaryLine->SetVisibility(TAttribute<EVisibility>::CreateLambda([this]()
        {
            return ShowCache() && !CacheSummary.IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed;
        }));
        const auto PlaybackVisibility = [this]()
        {
            return ShowCache() && Cache.CanSeek() ? EVisibility::Visible : EVisibility::Collapsed;
        };

        return Section(SNew(SVerticalBox)
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 0.0f, 0.0f, 6.0f)
            [WrappedText(LOCTEXT("Actions", "常用操作"), true)]
            + SVerticalBox::Slot().AutoHeight()
            [CacheLine]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 3.0f, 0.0f, 0.0f)
            [SummaryLine]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 6.0f, 0.0f, 0.0f)
            [
                SNew(SHorizontalBox)
                .Visibility_Lambda(PlaybackVisibility)
                + SHorizontalBox::Slot().FillWidth(1.0f).Padding(0.0f, 0.0f, 4.0f, 0.0f)
                [
                    CacheButton(TAttribute<FText>::CreateLambda([this]()
                    {
                        return Cache.State == EMtoUCacheState::Completed || Cache.State == EMtoUCacheState::Stopped
                            || Cache.State == EMtoUCacheState::Failed
                            ? LOCTEXT("Replay", "再次播放") : LOCTEXT("Play", "播放");
                    }), &FMtoUCachePlaybackView::CanPlay, &MtoUStartSessionCachedPlayback, TEXT("Cached playback start was refused."))
                ]
                + SHorizontalBox::Slot().FillWidth(1.0f).Padding(0.0f, 0.0f, 4.0f, 0.0f)
                [CacheButton(LOCTEXT("Pause", "暂停"), &FMtoUCachePlaybackView::CanPause,
                    &MtoUPauseSessionCachedPlayback, TEXT("Cached playback pause was refused."))]
                + SHorizontalBox::Slot().FillWidth(1.0f).Padding(0.0f, 0.0f, 4.0f, 0.0f)
                [CacheButton(LOCTEXT("Resume", "继续"), &FMtoUCachePlaybackView::CanResume,
                    &MtoUResumeSessionCachedPlayback, TEXT("Cached playback resume was refused."))]
                + SHorizontalBox::Slot().FillWidth(1.0f)
                [CacheButton(LOCTEXT("Stop", "停止播放"), &FMtoUCachePlaybackView::CanStop,
                    &MtoUStopSessionCachedPlayback, TEXT("Cached playback stop was refused."))]
            ]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 6.0f, 0.0f, 0.0f)
            [
                SNew(SCheckBox)
                .Visibility_Lambda(PlaybackVisibility)
                .IsEnabled_Lambda([this]() { return Cache.CanSeek(); })
                .IsChecked_Lambda([this]() { return Cache.bLoopEnabled ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
                .OnCheckStateChanged_Lambda([this](ECheckBoxState State)
                {
                    const bool bSucceeded = MtoUSetSessionCachedLoopEnabled(State == ECheckBoxState::Checked);
                    MtoUReportEditorActionResult(bSucceeded, TEXT("CACHE_PLAYBACK_FAILED"), TEXT("Setting cached playback loop was refused."));
                    ReadState();
                })
                [WrappedText(LOCTEXT("Loop", "循环播放"))]
            ]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 6.0f, 0.0f, 0.0f)
            [
                SNew(SHorizontalBox)
                .Visibility_Lambda(PlaybackVisibility)
                + SHorizontalBox::Slot().FillWidth(1.0f).Padding(0.0f, 0.0f, 6.0f, 0.0f)
                [
                    SAssignNew(SeekBox, SEditableTextBox)
                    .HintText(LOCTEXT("SeekHint", "Maya 源帧"))
                    .IsEnabled_Lambda([this]() { return Cache.CanSeek(); })
                    .OnTextCommitted_Lambda([this](const FText& Text, ETextCommit::Type Method)
                    {
                        if (Method == ETextCommit::OnEnter && Cache.CanSeek())
                        {
                            Seek(Text.ToString());
                        }
                    })
                ]
                + SHorizontalBox::Slot().AutoWidth()
                [
                    SNew(SButton)
                    .Tag(TEXT("MtoUCacheSeek"))
                    .IsEnabled_Lambda([this]() { return Cache.CanSeek(); })
                    .OnClicked_Lambda([this]()
                    {
                        Seek(SeekBox->GetText().ToString());
                        return FReply::Handled();
                    })
                    [WrappedText(LOCTEXT("Seek", "定位"))]
                ]
            ]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 10.0f, 0.0f, 0.0f)
            [
                SNew(SHorizontalBox)
                + SHorizontalBox::Slot().FillWidth(1.0f).Padding(0.0f, 0.0f, 6.0f, 0.0f)
                [EndButton]
                + SHorizontalBox::Slot().FillWidth(1.0f)
                [
                    PanelButton(LOCTEXT("Copy", "复制完整诊断"), FOnClicked::CreateLambda([this]()
                    {
                        ReadState();
                        const FString Report = MtoUBuildFullDiagnosticsReport(Inputs, Cache, Metrics);
                        FPlatformApplicationMisc::ClipboardCopy(*Report);
                        Feedback = LOCTEXT("Copied", "已复制完整诊断");
                        FeedbackUntil = FPlatformTime::Seconds() + 3.0;
                        return FReply::Handled();
                    }))
                ]
            ]
            + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 4.0f, 0.0f, 0.0f)
            [CopyFeedback]);
    }

    void BuildActorRows()
    {
        ActorRows->ClearChildren();
        if (Inputs.BindingActors.IsEmpty())
        {
            ActorRows->AddSlot().AutoHeight()
            [
                WrappedText(LOCTEXT("NoBindings", "当前关卡中没有 Binding Actor。创建绑定资产、指定主体骨骼网格后，把资产拖入关卡。"))
            ];
        }
        for (int32 Index = 0; Index < Inputs.BindingActors.Num(); ++Index)
        {
            const TWeakObjectPtr<AMtoULiveLinkActor> Actor = Inputs.BindingActors[Index].Actor;
            const TSharedRef<STextBlock> Status = LiveText([this, Index]()
            {
                const auto& View = Inputs.BindingActors[Index].StatusView;
                return View.Summary.IsEmpty() ? View.State
                    : FText::Format(LOCTEXT("ActorStateAndDiagnostic", "{0}\n{1}"), View.State, View.Summary);
            });
            Status->SetToolTipText(TAttribute<FText>::CreateLambda([this, Index]()
            {
                return Inputs.BindingActors[Index].StatusView.DiagnosticTooltip;
            }));
            ActorRows->AddSlot().AutoHeight().Padding(0.0f, 2.0f, 0.0f, 8.0f)
            [
                SNew(SBorder)
                .BorderImage(FAppStyle::GetBrush(TEXT("Brushes.Recessed")))
                .Padding(8.0f)
                [
                    SNew(SVerticalBox)
                    + SVerticalBox::Slot().AutoHeight()
                    [LiveText([this, Index]() { return FText::FromString(Inputs.BindingActors[Index].ActorLabel); })]
                    + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 3.0f, 0.0f, 0.0f)
                    [LiveText([this, Index]() { return BindingText(Inputs.BindingActors[Index]); })]
                    + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 5.0f, 0.0f, 2.0f)
                    [FMtoUSequenceEditor::ReplacementPicker(Actor)]
                    + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 3.0f, 0.0f, 0.0f)
                    [Status]
                    + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 3.0f, 0.0f, 0.0f)
                    [LiveText([this, Index]() { return Inputs.BindingActors[Index].StatusView.NextStep; })]
                    + SVerticalBox::Slot().AutoHeight().Padding(0.0f, 5.0f, 0.0f, 0.0f)
                    [
                        SNew(SHorizontalBox)
                        + SHorizontalBox::Slot().AutoWidth().Padding(0.0f, 0.0f, 6.0f, 0.0f)
                        [
                            SNew(SButton)
                            .IsEnabled_Lambda([Actor]() { return Actor.IsValid(); })
                            .OnClicked_Lambda([Actor]()
                            {
                                MtoUSelectBindingActor(Actor.Get());
                                return FReply::Handled();
                            })
                            [WrappedText(LOCTEXT("SelectActor", "选中"))]
                        ]
                        + SHorizontalBox::Slot().AutoWidth()
                        [
                            SNew(SButton)
                            .Tag(TEXT("MtoUFocusBindingActor"))
                            .IsEnabled_Lambda([Actor]() { return Actor.IsValid(); })
                            .OnClicked_Lambda([Actor]()
                            {
                                MtoUFocusBindingActor(Actor.Get());
                                return FReply::Handled();
                            })
                            [WrappedText(LOCTEXT("FocusActor", "定位"))]
                        ]
                    ]
                ]
            ];
        }
    }

    static FText BindingText(const FMtoULevelBindingEntry& Entry)
    {
        const FText Unset = LOCTEXT("Unset", "未指定");
        return FText::Format(LOCTEXT("BindingLine", "绑定资产：{0}\n主体网格：{1}\n配对角色：{2}{3}"),
            Entry.BindingName.IsEmpty() ? Unset : FText::FromString(Entry.BindingName),
            Entry.PrimaryMeshName.IsEmpty() ? Unset : FText::FromString(Entry.PrimaryMeshName),
            MtoUDiagnostics::ObjectRole(Entry.PairedRole),
            Entry.bInActiveSession ? LOCTEXT("InSession", " · 会话中") : FText::GetEmpty());
    }

    bool CanEndPreview() const
    {
        const FMtoUPanelSessionView& Session = Inputs.Session;
        return Session.Phase == EMtoUSessionPhase::Connected || Session.Phase == EMtoUSessionPhase::Validating
            || Session.Phase == EMtoUSessionPhase::Reconnecting;
    }

    void Seek(const FString& Text)
    {
        int32 Frame = 0;
        const bool bParsed = MtoUDiagnostics::ParseSeekSourceFrame(Text, Frame);
        const bool bSucceeded = bParsed && MtoUSeekSessionCachedPlayback(Frame);
        const FMtoUCachePlaybackView Latest = MtoUGetSessionCachePlaybackView();
        const FString Raw = !bParsed
            ? FString::Printf(TEXT("Expected a signed 32-bit Maya source frame, received '%s'."), *Text)
            : FString::Printf(TEXT("Seek to Maya source frame %d was refused. Cached range: %d to %d.\n%s"),
                Frame, Latest.StartFrame, Latest.EndFrame, *Latest.ErrorDetails);
        MtoUReportEditorActionResult(bSucceeded, TEXT("CACHE_SEEK_INVALID"), Raw);
        ReadState();
    }

    void ReadState()
    {
        FMtoUSetupCheckInput NextInputs;
#if WITH_DEV_AUTOMATION_TESTS
        if (TestState)
        {
            NextInputs = TestState->Inputs;
            Cache = TestState->Cache;
            Metrics = TestState->Metrics;
        }
        else
#endif
        {
            NextInputs = MtoUCollectSetupCheckInput(MtoUGetPanelEditorWorld());
            Cache = MtoUGetSessionCachePlaybackView();
            Metrics = MtoUGetSessionRealtimeMetrics();
        }
        bool bRowsChanged = Inputs.BindingActors.Num() != NextInputs.BindingActors.Num();
        for (int32 Index = 0; !bRowsChanged && Index < Inputs.BindingActors.Num(); ++Index)
        {
            const FMtoULevelBindingEntry& A = Inputs.BindingActors[Index];
            const FMtoULevelBindingEntry& B = NextInputs.BindingActors[Index];
            bRowsChanged = A.Actor != B.Actor || A.ActorPath != B.ActorPath;
        }
        Inputs = MoveTemp(NextInputs);
        const bool bWasReady = Setup.bAllReady;
        Setup = MtoUEvaluateSetupChecks(Inputs);
        if (SetupArea && Setup.bAllReady != bWasReady)
        {
            SetupArea->SetExpanded(!Setup.bAllReady);
        }
        if (ActorRows && bRowsChanged)
        {
            BuildActorRows();
        }
        if (SequenceButton)
        {
            UpdateSequenceButton();
        }
        Connection = MtoUDiagnostics::SessionConnection(Inputs.Session);
        Authority = FText::Format(LOCTEXT("Authority", "时间控制方：{0}"), MtoUDiagnostics::TimeAuthority(Inputs.Session.TimeControl));
        Objects = MtoUDiagnostics::SessionObjects(Inputs.Session);
        Performance = MtoUDiagnostics::RealtimePerformance(Metrics);
        const FMtoUTimeControlView& Time = Inputs.Session.TimeControl;
        if (!Time.bConnected)
        {
            SequenceStatus = LOCTEXT("ConnectBeforeFollow", "连接 Maya 后，即可用 Maya 时间轴控制当前序列。");
        }
        else if (!Time.bSequenceSupported)
        {
            SequenceStatus = LOCTEXT("FollowUnsupported", "当前连接不支持序列跟随，请更新两端插件。");
        }
        else if (Time.bExitPermitted)
        {
            SequenceStatus = Time.bSwitchCancelled
                ? LOCTEXT("CheckExit", "已取消联动。若已开始清除，成功后返回实时，否则保留缓存。")
                : LOCTEXT("PermitExit", "已请求退出缓存。取消后不会开始联动，若已开始清除，成功后返回实时，否则保留缓存。");
        }
        else if (Time.bTransitioning || Time.bWaitingForCheck)
        {
            SequenceStatus = LOCTEXT("WaitingForMaya", "正在等待 Maya 确认…");
        }
        else
        {
            // A completed request can outlive the active Sequencer selection.
            FText Result;
            if (Time.bSwitchCancelled)
            {
                Result = Time.Authority == EMtoUTimeAuthority::Cache
                    ? LOCTEXT("SwitchRetained", "未开始联动，保留缓存。")
                    : LOCTEXT("SwitchRealtime", "未开始联动，已返回实时预览。");
            }
            if (!Time.bFollowing && Time.ErrorCode == TEXT("SEQUENCE_USER_CONTROL"))
            {
                Result = LOCTEXT("ManualControl", "已停止跟随，UE 正在控制序列");
            }
            else if (Time.bCanSwitchFromCache && !Time.Error.IsEmpty())
            {
                const FText Error = FText::FromString(Time.Error);
                Result = Result.IsEmpty() ? Error
                    : FText::Format(LOCTEXT("SwitchResultDetail", "{0}{1}"), Result, Error);
            }

            if (Time.Authority == EMtoUTimeAuthority::Cache && !Time.bCanSwitchFromCache)
            {
                SequenceStatus = LOCTEXT("CacheActive", "请先在 Maya 返回实时预览。");
            }
            else
            {
                const TSharedPtr<ISequencer> Editor = FMtoUSequenceEditor::CurrentSequencer();
                const UMovieSceneSequence* Root = Editor ? Editor->GetRootMovieSceneSequence() : nullptr;
                SequenceStatus = !Root ? LOCTEXT("OpenSequence", "请先打开关卡序列。")
                    : Time.bCanSwitchFromCache
                    ? LOCTEXT("ExitCache", "退出后将放弃暂停位置和循环，由 Maya 时间轴控制 UE 序列。")
                    : FText::Format(LOCTEXT("SequenceName", "当前序列：{0}"), FText::FromString(Root->GetName()));
            }
            if (!Result.IsEmpty())
            {
                SequenceStatus = FText::Format(LOCTEXT("SequenceWithResult", "上次联动：{0}\n{1}"), Result, SequenceStatus);
            }
        }
        if (FPlatformTime::Seconds() >= FeedbackUntil)
        {
            Feedback = FText::GetEmpty();
        }
        Diagnostic = MtoUDiagnostics::Current(Inputs.Session, Cache);
        const FMtoUFormattedDiagnostic End = MtoUFormatDiagnostic(Inputs.Session.LastEndReason);
        EndReason = End.Code.IsEmpty() ? FText::GetEmpty()
            : FText::Format(LOCTEXT("LastEnd", "上次断开或结束原因\n{0}"), End.FormatForDisplay());
        CacheStatus = FText::Format(LOCTEXT("CacheState", "缓存播放：{0}"), MtoUDiagnostics::CacheStateText(Cache));
        CacheSummary = MtoUDiagnostics::CacheSummaryText(Cache);
    }

    EActiveTimerReturnType OnRefresh(double, float)
    {
        ReadState();
        return EActiveTimerReturnType::Continue;
    }

    FMtoUSetupCheckInput Inputs;
    FMtoUSetupCheckResult Setup;
    FMtoUCachePlaybackView Cache;
    TOptional<FMtoURealtimeMetrics> Metrics;
    FText Connection;
    FText Authority;
    FText Objects;
    FText Performance;
    FText SequenceStatus;
    FText Diagnostic;
    FText EndReason;
    FText CacheStatus;
    FText CacheSummary;
    FText Feedback;
    double FeedbackUntil = 0.0;
    TSharedPtr<SExpandableArea> SetupArea;
    TSharedPtr<SButton> SequenceButton;
    TSharedPtr<STextBlock> SequenceLabel;
    TSharedPtr<SEditableTextBox> SeekBox;
    TSharedPtr<SVerticalBox> ActorRows;
#if WITH_DEV_AUTOMATION_TESTS
    TSharedPtr<FMtoUPanel::FTestState> TestState;
#endif
};

TSharedRef<SDockTab> SpawnPanel(const FSpawnTabArgs&)
{
    const TSharedRef<SDockTab> Tab = SNew(SDockTab)
        .TabRole(ETabRole::NomadTab)
        .Label(PanelTitle)
        [FMtoUPanel::CreateWidget()];
    LivePanelTab = Tab;
    return Tab;
}

}

void FMtoUPanel::Register()
{
    FGlobalTabmanager::Get()->RegisterNomadTabSpawner(TabId, FOnSpawnTab::CreateStatic(&SpawnPanel))
        .SetDisplayName(PanelTitle)
        .SetTooltipText(LOCTEXT("MenuTooltip", "查看 Maya 连接、设置检查、序列跟随与缓存播放。"))
        .SetGroup(WorkspaceMenu::GetMenuStructure().GetToolsCategory());
}

void FMtoUPanel::Unregister()
{
    if (!IsEngineExitRequested())
    {
        if (const TSharedPtr<SDockTab> Tab = LivePanelTab.Pin())
        {
            Tab->RequestCloseTab();
        }
    }
    LivePanelTab.Reset();
    FGlobalTabmanager::Get()->UnregisterNomadTabSpawner(TabId);
}

void FMtoUPanel::OpenPanel()
{
    if (FSlateApplication::IsInitialized())
    {
        FGlobalTabmanager::Get()->TryInvokeTab(TabId);
    }
}

TSharedRef<SWidget> FMtoUPanel::CreateWidget()
{
    return SNew(SMtoUPanel);
}

FReply FMtoUPanel::EndPreview()
{
    FString Error, Code;
    const bool bSucceeded = MtoURequestEndPreview(Error, Code);
    MtoUReportEditorActionResult(bSucceeded, Code, Error);
    return FReply::Handled();
}

#if WITH_DEV_AUTOMATION_TESTS
TSharedRef<SWidget> FMtoUPanel::CreateWidgetForTesting(const TSharedRef<FTestState>& State)
{
    return SNew(SMtoUPanel).TestState(State);
}

void FMtoUPanel::RefreshWidgetForTesting(SWidget& Widget)
{
    static_cast<SMtoUPanel&>(Widget).RefreshForTesting();
}
#endif

#undef LOCTEXT_NAMESPACE
