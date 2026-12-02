// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUSetupCheck.h"

#include "MtoUDiagnostics.h"
#include "MtoULinkage.h"
#include "MtoULiveLinkBinding.h"

#include "Editor.h"
#include "Engine/Selection.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Features/IModularFeatures.h"
#include "ILiveLinkClient.h"
#include "Interfaces/IPluginManager.h"

#define LOCTEXT_NAMESPACE "MtoUSetupCheck"

namespace
{
constexpr TCHAR PrimaryId[] = TEXT("character");
constexpr TCHAR SecondaryId[] = TEXT("secondary");

bool IsEditorBinding(const AMtoULiveLinkActor* Actor)
{
    return IsValid(Actor) && !Actor->IsActorBeingDestroyed()
        && Actor->GetWorld() && Actor->GetWorld()->WorldType == EWorldType::Editor;
}

const FMtoUSessionObjectSummary* FindObject(const FMtoUPanelSessionView& Session, const FString& Id)
{
    return Session.Objects.FindByPredicate([&Id](const FMtoUSessionObjectSummary& Object)
    {
        return Object.ObjectId == Id;
    });
}

FText BindingNextStep(const FMtoULevelBindingEntry* Entry)
{
    if (!Entry)
    {
        return LOCTEXT("CreateBinding", "创建 Binding 资产，指定主体骨骼网格，再把资产拖入关卡。");
    }
    TArray<FString> Steps;
    if (!Entry->bHasValidBinding)
    {
        Steps.Add(LOCTEXT("AssignBinding", "在 Binding Actor 的细节面板指定有效的绑定资产。").ToString());
    }
    if (Entry->PrimaryMeshName.IsEmpty())
    {
        Steps.Add(LOCTEXT("AssignPrimary", "在绑定资产中指定有效的主体骨骼网格。").ToString());
    }
    else if (Entry->bHasIncompatibleParts)
    {
        Steps.Add(LOCTEXT("FixParts", "在绑定资产中修正或停用不兼容的附加部件。").ToString());
    }
    return FText::FromString(FString::Join(Steps, TEXT("\n")));
}

FText PairedBindingNextStep(const FMtoUSetupCheckInput& Input, const FString& Id, const FString& PairedPath,
    const FMtoUSessionObjectSummary* Negotiated)
{
    const FString& Path = PairedPath.IsEmpty() && Negotiated ? Negotiated->ActorPath : PairedPath;
    const FMtoULevelBindingEntry* Entry = Input.BindingActors.FindByPredicate(
        [&Path, &Id](const FMtoULevelBindingEntry& Candidate)
        {
            return !Path.IsEmpty() ? Candidate.ActorPath == Path : Candidate.PairedRole == Id;
        });
    const FText Step = Entry ? BindingNextStep(Entry)
        : LOCTEXT("FindPairedActor", "确认可用的 Binding Actor 在当前关卡中，并在细节面板的“镜头联动”中配对。");
    return Step.IsEmpty() ? Step : FText::Format(LOCTEXT("RoleStep", "{0}：{1}"),
        MtoUDiagnostics::ObjectRole(Id), Step);
}

TArray<FMtoULevelBindingEntry> CollectBindings(UWorld* World, const FMtoUPanelSessionView& Session)
{
    TArray<FMtoULevelBindingEntry> Entries;
    if (!World || World->WorldType != EWorldType::Editor)
    {
        return Entries;
    }
    for (TActorIterator<AMtoULiveLinkActor> It(World, AMtoULiveLinkActor::StaticClass(),
            EActorIteratorFlags::SkipPendingKill); It; ++It)
    {
        AMtoULiveLinkActor* Actor = *It;
        if (!IsEditorBinding(Actor))
        {
            continue;
        }
        FMtoULevelBindingEntry& Entry = Entries.AddDefaulted_GetRef();
        Entry.Actor = Actor;
        Entry.ActorLabel = Actor->GetActorNameOrLabel();
        Entry.ActorPath = Actor->GetPathName();
        const UMtoULiveLinkBinding* Binding = Actor->GetBinding();
        Entry.bHasValidBinding = IsValid(Binding);
        if (Entry.bHasValidBinding)
        {
            Entry.BindingName = Binding->GetName();
            if (IsValid(Binding->SkeletalMesh.Get()))
            {
                Entry.PrimaryMeshName = Binding->SkeletalMesh->GetName();
                Entry.bHasIncompatibleParts = !Actor->GetCharacterPartDiagnostics().IsEmpty();
            }
        }
        Entry.PairedRole = MtoUGetLinkagePairedObject(*Actor);
        Entry.bInActiveSession = Session.Objects.ContainsByPredicate([Actor](const FMtoUSessionObjectSummary& Object)
        {
            return Object.Actor.Get() == Actor;
        });
        Entry.StatusView = MtoUDiagnostics::BuildStatusView(*Actor, Actor->GetPreviewReadiness(), Session);
    }
    Entries.Sort([](const FMtoULevelBindingEntry& A, const FMtoULevelBindingEntry& B)
    {
        const int32 ByLabel = A.ActorLabel.Compare(B.ActorLabel);
        return ByLabel != 0 ? ByLabel < 0 : A.ActorPath < B.ActorPath;
    });
    return Entries;
}
}

FMtoUSetupCheckResult MtoUEvaluateSetupChecks(const FMtoUSetupCheckInput& Input)
{
    using EStatus = EMtoUSetupCheckStatus;
    const FMtoUPanelSessionView& Session = Input.Session;
    FMtoUSetupCheckResult Result;
    auto Add = [&Result](FName Id, const FText& Title, EStatus Status, const FText& State, const FText& Step = FText())
    {
        Result.Items.Add({Id, Title, Status, State, Step});
    };
    const FName LiveLinkId(TEXT("LiveLinkPlugin"));
    const FText LiveLinkTitle = LOCTEXT("LiveLinkTitle", "Live Link 插件与监听");
    if (!Input.bLiveLinkPluginEnabled)
    {
        Add(LiveLinkId, LiveLinkTitle, EStatus::Missing, LOCTEXT("PluginDisabled", "插件未启用"),
            LOCTEXT("EnablePlugin", "在“编辑 > 插件”中启用 Live Link 和 MtoU_LiveLink，然后重启编辑器。"));
    }
    else if (Session.ListenerState == EMtoUListenerState::Failed)
    {
        const FMtoUFormattedDiagnostic Error = MtoUFormatDiagnostic(
            {0, TEXT("LISTENER_START_FAILED"), Session.ListenerRawError, {}, EMtoUDiagnosticSeverity::Error, {}});
        Add(LiveLinkId, LiveLinkTitle, EStatus::Warning, Error.FormatCodeAndTitle(), Error.NextStep);
    }
    else if (!Input.bLiveLinkClientAvailable)
    {
        Add(LiveLinkId, LiveLinkTitle, EStatus::Missing, LOCTEXT("ClientUnavailable", "Live Link 未就绪"),
            LOCTEXT("StartClient", "确认 Live Link 和 MtoU_LiveLink 均已启用，然后重启编辑器。"));
    }
    else if (Session.bSourceActive && Session.ListenerState == EMtoUListenerState::Listening)
    {
        Add(LiveLinkId, LiveLinkTitle, EStatus::Ready,
            FText::Format(LOCTEXT("ListeningPort", "正在监听端口 {0}"),
                FText::FromString(FString::FromInt(Session.Port))));
    }
    else if (Session.bSourceActive && Session.ListenerState == EMtoUListenerState::Starting)
    {
        Add(LiveLinkId, LiveLinkTitle, EStatus::InProgress, LOCTEXT("Starting", "正在启动监听"),
            LOCTEXT("WaitListener", "请等待监听启动。"));
    }
    else
    {
        Add(LiveLinkId, LiveLinkTitle, EStatus::Missing, LOCTEXT("SourceUnavailable", "MtoU 来源未在监听"),
            LOCTEXT("StartSource", "确认 MtoU_LiveLink 已启用，然后重启编辑器并检查监听端口。"));
    }

    const FName BindingId(TEXT("LevelBindingActor"));
    const FText BindingTitle = LOCTEXT("BindingTitle", "关卡中的可用 Binding Actor");
    const FMtoUSessionObjectSummary* NegotiatedSecondary = FindObject(Session, SecondaryId);
    const bool bSecondaryKnown = Input.bSecondaryPaired || !Input.PairedSecondaryPath.IsEmpty()
        || NegotiatedSecondary != nullptr;
    if (Input.bPrimaryPaired || !Input.PairedPrimaryPath.IsEmpty() || bSecondaryKnown)
    {
        TArray<FString> Steps;
        const FText Primary = PairedBindingNextStep(Input, PrimaryId, Input.PairedPrimaryPath,
            NegotiatedSecondary ? FindObject(Session, PrimaryId) : nullptr);
        if (!Primary.IsEmpty()) { Steps.Add(Primary.ToString()); }
        if (bSecondaryKnown)
        {
            const FText Secondary = PairedBindingNextStep(Input, SecondaryId, Input.PairedSecondaryPath, NegotiatedSecondary);
            if (!Secondary.IsEmpty()) { Steps.Add(Secondary.ToString()); }
        }
        if (Steps.IsEmpty())
        {
            Add(BindingId, BindingTitle, EStatus::Ready, bSecondaryKnown
                ? LOCTEXT("BothReady", "主角色和副对象均可用") : LOCTEXT("PrimaryReady", "主角色可用"));
        }
        else
        {
            Add(BindingId, BindingTitle, EStatus::Missing, LOCTEXT("PairedMissing", "配对目标缺失或配置未完成"),
                FText::FromString(FString::Join(Steps, TEXT("\n"))));
        }
    }
    else if (Input.BindingActors.Num() > 1)
    {
        Add(BindingId, BindingTitle, EStatus::Warning, LOCTEXT("Multiple", "关卡中有多个 Binding Actor，尚未配对主角色"),
            LOCTEXT("ChooseOne", "单角色自动发现会被拒绝。请只保留一个 Binding Actor，或在细节面板的“镜头联动”中配对主角色。"));
    }
    else if (Input.BindingActors.IsEmpty())
    {
        Add(BindingId, BindingTitle, EStatus::Missing, LOCTEXT("NoActor", "关卡中没有 Binding Actor"),
            BindingNextStep(nullptr));
    }
    else
    {
        const FText Step = BindingNextStep(&Input.BindingActors[0]);
        Add(BindingId, BindingTitle, Step.IsEmpty() ? EStatus::Ready : EStatus::Missing,
            Step.IsEmpty() ? LOCTEXT("SingleReady", "Binding Actor 可用")
                : LOCTEXT("SingleIncomplete", "Binding Actor 配置未完成"), Step);
    }

    const FName ConnectionId(TEXT("MayaConnection"));
    const FText ConnectionTitle = LOCTEXT("ConnectionTitle", "Maya 连接");
    if (Session.Phase == EMtoUSessionPhase::Connected)
    {
        Add(ConnectionId, ConnectionTitle, EStatus::Ready, LOCTEXT("MayaConnected", "Maya 已连接"));
    }
    else if (Session.Phase == EMtoUSessionPhase::Validating || Session.Phase == EMtoUSessionPhase::Reconnecting)
    {
        Add(ConnectionId, ConnectionTitle, EStatus::InProgress, MtoUDiagnostics::SessionConnection(Session),
            LOCTEXT("WaitConnection", "请等待连接确认。"));
    }
    else
    {
        const bool bHasDiagnostic = !Session.LastEndReason.IsEmpty() || !Session.LastDiagnostic.IsEmpty();
        Add(ConnectionId, ConnectionTitle, EStatus::Missing, MtoUDiagnostics::SessionConnection(Session),
            bHasDiagnostic
            ? LOCTEXT("CheckAndConnect", "请查看下方最近诊断，再到 Maya 的 MtoU 面板“连接”页设置角色并点击“连接”。")
            : LOCTEXT("Connect", "在 Maya 的 MtoU 面板“连接”页设置角色并点击“连接”。"));
    }
    Result.bAllReady = !Result.Items.ContainsByPredicate([](const FMtoUSetupCheckItem& Item)
    {
        return Item.Status != EStatus::Ready;
    });
    return Result;
}

TArray<FMtoULevelBindingEntry> MtoUCollectLevelBindingActors(UWorld* World)
{
    return CollectBindings(World, MtoUGetPanelSessionView());
}

FMtoUSetupCheckInput MtoUCollectSetupCheckInput(UWorld* World)
{
    FMtoUSetupCheckInput Input;
    const TSharedPtr<IPlugin> LiveLink = IPluginManager::Get().FindPlugin(TEXT("LiveLink"));
    Input.bLiveLinkPluginEnabled = LiveLink && LiveLink->IsEnabled();
    Input.bLiveLinkClientAvailable =
        IModularFeatures::Get().IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName);
    Input.Session = MtoUGetPanelSessionView();
    Input.BindingActors = CollectBindings(World, Input.Session);

    const FMtoULinkageView Linkage = MtoUGetLinkageView();
    Input.bPrimaryPaired = Linkage.bPaired;
    Input.PairedPrimaryPath = Linkage.TargetPath;
    for (const FMtoULinkageObjectView& Object : Linkage.Objects)
    {
        if (!Object.bPaired)
        {
            continue;
        }
        if (Object.ObjectId == PrimaryId)
        {
            Input.bPrimaryPaired = true;
            Input.PairedPrimaryPath = Object.TargetPath;
        }
        else if (Object.ObjectId == SecondaryId)
        {
            Input.bSecondaryPaired = true;
            Input.PairedSecondaryPath = Object.TargetPath;
        }
    }
    return Input;
}

UWorld* MtoUGetPanelEditorWorld()
{
    return GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
}

void MtoUSelectBindingActor(AMtoULiveLinkActor* Actor)
{
    if (GEditor && IsEditorBinding(Actor) && Actor->GetWorld() == MtoUGetPanelEditorWorld()
        && GEditor->CanSelectActor(Actor, true))
    {
        GEditor->SelectNone(false, true);
        GEditor->SelectActor(Actor, true, true);
    }
}

void MtoUFocusBindingActor(AMtoULiveLinkActor* Actor)
{
    MtoUSelectBindingActor(Actor);
    if (GEditor && IsEditorBinding(Actor) && Actor->GetWorld() == MtoUGetPanelEditorWorld()
        && GEditor->GetSelectedActors()->IsSelected(Actor))
    {
        GEditor->MoveViewportCamerasToActor(*Actor, false);
    }
}

#undef LOCTEXT_NAMESPACE

