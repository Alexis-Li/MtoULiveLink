// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoUDiagnostics.h"
#include "MtoUEditorPoseTest.h"
#include "MtoUGuiAcceptance.h"
#include "MtoUSequenceFollow.h"
#include "MtoUSequenceEditor.h"
#include "MtoULiveLinkBinding.h"
#include "MtoULiveLinkPreviewDetail.h"
#include "Framework/Application/SlateApplication.h"
#include "MtoULiveLinkSource.h"
#include "MtoUPanel.h"
#include "MtoUSetupCheck.h"

#include "Editor.h"
#include "LevelSequence.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Engine/Selection.h"
#include "Engine/World.h"
#include "Framework/Docking/LayoutService.h"
#include "Framework/Docking/TabManager.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "IDetailsView.h"
#include "Interfaces/IMainFrameModule.h"
#include "IPAddress.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "ReferenceSkeleton.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/IToolTip.h"
#include "WorkspaceMenuStructure.h"
#include "WorkspaceMenuStructureModule.h"

namespace
{
using ESetup = EMtoUSetupCheckStatus;

FMtoULevelBindingEntry ValidEntry(const TCHAR* Path)
{
    FMtoULevelBindingEntry Entry;
    Entry.ActorPath = Path;
    Entry.ActorLabel = Path;
    Entry.BindingName = TEXT("Binding");
    Entry.PrimaryMeshName = TEXT("Driver");
    Entry.bHasValidBinding = true;
    return Entry;
}

TArray<TSharedRef<SWidget>> PanelWidgets(const TSharedRef<SWidget>& Root)
{
    TArray<TSharedRef<SWidget>> Widgets{Root};
    for (int32 Index = 0; Index < Widgets.Num(); ++Index)
    {
        if (FChildren* Children = Widgets[Index]->GetChildren())
        {
            for (int32 Child = 0; Child < Children->Num(); ++Child)
            {
                Widgets.Add(Children->GetChildAt(Child));
            }
        }
    }
    return Widgets;
}

TArray<TSharedRef<STextBlock>> PanelTexts(const TSharedRef<SWidget>& Root)
{
    TArray<TSharedRef<STextBlock>> Texts;
    for (const TSharedRef<SWidget>& Widget : PanelWidgets(Root))
    {
        if (Widget->GetType() == FName(TEXT("STextBlock")))
        {
            Texts.Add(StaticCastSharedRef<STextBlock>(Widget));
        }
    }
    return Texts;
}

TSharedPtr<STextBlock> FindText(const TSharedRef<SWidget>& Root, const FString& Fragment)
{
    for (const TSharedRef<STextBlock>& Widget : PanelTexts(Root))
    {
        if (Widget->GetText().ToString().Contains(Fragment))
        {
            return Widget;
        }
    }
    return nullptr;
}

bool ShownInPanel(TSharedPtr<SWidget> Widget)
{
    if (!Widget) { return false; }
    while (Widget)
    {
        if (!Widget->GetVisibility().IsVisible()) { return false; }
        Widget = Widget->GetParentWidget();
    }
    return true;
}

TSharedPtr<SButton> FindButton(const TSharedRef<SWidget>& Root, const FString& Label, FName Tag = NAME_None)
{
    for (const TSharedRef<SWidget>& Widget : PanelWidgets(Root))
    {
        if (Widget->GetType() == FName(TEXT("SButton")) && (Tag == NAME_None || Widget->GetTag() == Tag)
            && PanelTexts(Widget).ContainsByPredicate(
            [&Label](const TSharedRef<STextBlock>& Text) { return Text->GetText().ToString() == Label; }))
        {
            return StaticCastSharedRef<SButton>(Widget);
        }
    }
    return nullptr;
}

TSharedPtr<SDockTab> FindMtoUPanelTab()
{
    return FGlobalTabmanager::Get()->FindExistingLiveTab(FMtoUPanel::TabId);
}

class FPanelSessionFixture
{
public:
    bool Start(FAutomationTestBase& Test)
    {
        if (!Test.TestNotNull(TEXT("editor is available"), GEditor))
        {
            return false;
        }
        Sockets = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
        if (!Test.TestNotNull(TEXT("socket subsystem"), Sockets)) { return false; }

        TestCase = &Test;
        Source = MakeShared<FMtoULiveLinkSource>(0);
        PreviousSource = MtoUSetActiveSource(Source);

        // The pairing registry survives source changes and editor world swaps.
        for (const TCHAR* Role : {TEXT("character"), TEXT("secondary")})
        {
            if (AMtoULiveLinkActor* Actor = MtoUFindPairedActor(Role))
            {
                PreviousPairings.Emplace(FString(Role), Actor);
                MtoUClearTarget(*Actor);
            }
        }

        FWorldContext& Context = GEditor->GetEditorWorldContext();
        PreviousWorld = Context.World();
        World = UWorld::CreateWorld(EWorldType::Editor, false);
        Context.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
        return Test.TestTrue(TEXT("a dedicated loopback listener opens"),
            Wait([]() { return MtoUGetPanelSessionView().ListenerState == EMtoUListenerState::Listening; }));
    }

    ~FPanelSessionFixture()
    {
        Disconnect();
        if (Source)
        {
            Source->StopListener();
            for (const TWeakObjectPtr<AMtoULiveLinkActor>& PairedActor : FixturePairings)
            {
                if (AMtoULiveLinkActor* Actor = PairedActor.Get())
                {
                    MtoUClearTarget(*Actor);
                }
            }
            for (const TPair<FString, TWeakObjectPtr<AMtoULiveLinkActor>>& Pairing : PreviousPairings)
            {
                if (AMtoULiveLinkActor* Actor = Pairing.Value.Get())
                {
                    FString Error, Code;
                    if (!MtoUPairTarget(*Actor, Pairing.Key, Error, Code))
                    {
                        TestCase->AddError(FString::Printf(TEXT("Could not restore pairing for '%s': [%s] %s"),
                            *Pairing.Key, *Code, *Error));
                    }
                }
            }
            MtoUSetActiveSource(PreviousSource);
        }
        if (World)
        {
            if (GEditor->GetSelectedActors()->Num() > 0
                && GEditor->GetSelectedActors()->GetTop<AActor>()
                && GEditor->GetSelectedActors()->GetTop<AActor>()->GetWorld() == World)
            {
                GEditor->SelectNone(true, true);
            }
            GEditor->GetEditorWorldContext().SetCurrentWorld(PreviousWorld);
            World->DestroyWorld(false);
        }
    }

    AMtoULiveLinkActor* SpawnBinding(FAutomationTestBase& Test, const TCHAR* Label, const TCHAR* Role)
    {
        USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
        if (!Test.TestNotNull(TEXT("reference mesh"), Mesh)) { return nullptr; }
        AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
        if (!Test.TestNotNull(TEXT("binding actor is placed"), Actor)) { return nullptr; }
        Actor->SetActorLabel(Label, false);
        UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(World);
        Binding->SkeletalMesh = Mesh;
        Actor->SetBinding(Binding);
        Skeleton = &Mesh->GetRefSkeleton();
        FString Error, Code;
        const bool bPaired = MtoUPairTarget(*Actor, Role, Error, Code);
        if (!Test.TestTrue(FString::Printf(TEXT("binding is paired with '%s' [%s] %s"), Role, *Code, *Error), bPaired))
        {
            return nullptr;
        }
        FixturePairings.Add(Actor);
        return Actor;
    }

    bool Connect(FAutomationTestBase& Test, bool bSecondary = false)
    {
        const FString Set = bSecondary ? TEXT("[\"character\",\"secondary\"]") : TEXT("[\"character\"]");
        Peer = OpenPeer();
        if (!Test.TestNotNull(TEXT("Maya peer connects over loopback"), Peer))
        {
            return false;
        }
        if (!Send(TEXT("{\"type\":\"hello\"," MTOU_SPACE_CONTRACT_FIELD "," MTOU_POSE_CONTRACT_FIELD "," MTOU_PROTOCOL_VERSION_FIELD
            ",\"maya_subject_id\":\"panel-automation\",\"plugin_version\":\"panel-automation\",\"host\":\"maya\","
            "\"maya_version\":\"2024\",\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},"
            "\"capabilities\":{\"cache\":true,\"model\":true,\"realtime_metrics\":true}}")))
        {
            Test.AddError(TEXT("Greeting could not be sent."));
            return false;
        }

        TArray<uint8> GreetingBytes;
        if (!Test.TestTrue(TEXT("the listener acknowledges hello before init"), Wait([this, &GreetingBytes]()
        {
            uint8 Buffer[4096];
            int32 Read = 0;
            if (Peer->Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read) && Read > 0)
            {
                GreetingBytes.Append(Buffer, Read);
            }
            if (GreetingBytes.Num() < 8)
            {
                return false;
            }
            uint64 Size = 0;
            for (int32 Index = 0; Index < 8; ++Index)
            {
                Size = (Size << 8) | GreetingBytes[Index];
            }
            if (Size > static_cast<uint64>(GreetingBytes.Num() - 8))
            {
                return false;
            }
            const FUTF8ToTCHAR Json(reinterpret_cast<const ANSICHAR*>(GreetingBytes.GetData() + 8),
                static_cast<int32>(Size));
            return FString::ConstructFromPtrSize(Json.Get(), Json.Length()).Contains(TEXT("\"type\":\"hello_ack\""));
        }, false)))
        {
            return false;
        }

        const FString Bones = MtoUEditorPoseTest::BonesJson(*Skeleton);
        auto SendInit = [&](const TCHAR* Id)
        {
            return Send(FString::Printf(
                TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"%s\","
                    "\"set_revision\":1,\"space_revision\":1,\"set_objects\":%s,\"workflow\":\"animation\","
                    "\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
                Id, *Set, *Bones));
        };
        return Test.TestTrue(TEXT("init for the complete set is sent"),
                SendInit(TEXT("character")) && (!bSecondary || SendInit(TEXT("secondary"))))
            && Test.TestTrue(TEXT("the expected object set negotiates"), Wait([bSecondary]()
            {
                const FMtoUPanelSessionView Session = MtoUGetPanelSessionView();
                return Session.bConnected && Session.Objects.Num() == (bSecondary ? 2 : 1);
            }));
    }

    FSocket* OpenPeer() const
    {
        TSharedRef<FInternetAddr> Address = Sockets->CreateInternetAddr();
        Address->SetIp(0x7f000001);
        Address->SetPort(MtoUGetPanelSessionView().Port);
        FSocket* Socket = Sockets->CreateSocket(NAME_Stream, TEXT("MtoU Panel automation peer"));
        if (Socket && !Socket->Connect(*Address))
        {
            Sockets->DestroySocket(Socket);
            return nullptr;
        }
        if (Socket) { Socket->SetNonBlocking(true); }
        return Socket;
    }

    void ClosePeer(FSocket* Socket) const
    {
        Socket->Close();
        Sockets->DestroySocket(Socket);
    }

    void Disconnect()
    {
        if (Peer)
        {
            ClosePeer(Peer);
            Peer = nullptr;
        }
    }

    bool Wait(TFunctionRef<bool()> Predicate, bool bDrainReplies = true)
    {
        const double Deadline = FPlatformTime::Seconds() + 3.0;
        do
        {
            // Keep the source on its normal game-thread path. Drain replies so
            // the test peer can upload without filling its receive buffer.
            Source->Update();
            MtoUEditorPoseTest::Tick(*World);
            if (Peer && bDrainReplies)
            {
                uint8 Buffer[4096];
                int32 Read = 0;
                Peer->Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read);
            }
            if (Predicate()) { return true; }
            FPlatformProcess::Sleep(0.002f);
        }
        while (FPlatformTime::Seconds() < Deadline);
        return false;
    }

    bool SendRealtime() const
    {
        const auto Row = MtoUEditorPoseTest::Row(*Skeleton, 9, FVector(12.0, 0.0, 0.0));
        return Send(MtoUPoseTestPackets::Realtime(MtoUEditorPoseTest::Sample(*Source), MakeArrayView(&Row, 1)));
    }

    bool UploadCache() const
    {
        const auto FirstRow = MtoUEditorPoseTest::Row(*Skeleton, 9, FVector(-20.0, 0.0, 0.0));
        const auto SecondRow = MtoUEditorPoseTest::Row(*Skeleton, 9, FVector(-35.0, 0.0, 0.0));
        const auto First = MtoUEditorPoseTest::Sample(*Source, -2.0, 1.0);
        const auto Second = MtoUEditorPoseTest::Sample(*Source, -1.0, 1.0);
        const int32 Size = MtoUPoseTestPackets::CachePayload(First, FirstRow, 1, 0).Num()
            + MtoUPoseTestPackets::CachePayload(Second, SecondRow, 1, 1).Num();
        return Send(TEXT("{\"type\":\"cache_enter\"}"))
            && Send(FString::Printf(TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":1,"
                "\"start_frame\":-2,\"end_frame\":-1,\"frame_count\":2,\"payload_size\":%d}"), Size))
            && Send(MtoUPoseTestPackets::Cache(First, FirstRow, 1, 0))
            && Send(MtoUPoseTestPackets::Cache(Second, SecondRow, 1, 1))
            && Send(TEXT("{\"type\":\"cache_end\"}"));
    }

    bool Send(const FString& Message) const
    {
        FTCHARToUTF8 Utf8(*Message);
        return Send(MtoUPoseTestPackets::Frame(
            MakeArrayView(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length())));
    }

    bool Send(TConstArrayView<uint8> Bytes) const
    {
        int32 Offset = 0;
        const double Deadline = FPlatformTime::Seconds() + 2.0;
        while (Offset < Bytes.Num() && FPlatformTime::Seconds() < Deadline)
        {
            int32 Sent = 0;
            if (Peer->Send(Bytes.GetData() + Offset, Bytes.Num() - Offset, Sent) && Sent > 0)
            {
                Offset += Sent;
            }
            else
            {
                Peer->Wait(ESocketWaitConditions::WaitForWrite, FTimespan::FromMilliseconds(5));
            }
        }
        return Offset == Bytes.Num();
    }

    TSharedPtr<FMtoULiveLinkSource> Source;
    UWorld* World = nullptr;

private:
    UWorld* PreviousWorld = nullptr;
    TSharedPtr<FMtoULiveLinkSource> PreviousSource;
    TMap<FString, TWeakObjectPtr<AMtoULiveLinkActor>> PreviousPairings;
    TArray<TWeakObjectPtr<AMtoULiveLinkActor>> FixturePairings;
    FAutomationTestBase* TestCase = nullptr;
    ISocketSubsystem* Sockets = nullptr;
    FSocket* Peer = nullptr;
    const FReferenceSkeleton* Skeleton = nullptr;
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelSetupCheck, "MtoULiveLink.Editor.Panel.SetupCheck",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelSetupCheck::RunTest(const FString&)
{
    FMtoUSetupCheckInput Input;
    auto Check = [this, &Input](int32 Index, ESetup Status, const TCHAR* Expected)
    {
        const FMtoUSetupCheckResult Result = MtoUEvaluateSetupChecks(Input);
        const TCHAR* Ids[] = {TEXT("MtoUListener"), TEXT("LevelBindingActor"), TEXT("MayaConnection")};
        if (TestEqual(TEXT("always three setup items"), Result.Items.Num(), 3))
        {
            const FMtoUSetupCheckItem& Item = Result.Items[Index];
            TestEqual(TEXT("fixed item id"), Item.Id, FName(Ids[Index]));
            TestTrue(TEXT("setup item status"), Item.Status == Status);
            TestTrue(FString::Printf(TEXT("setup item shows '%s'"), Expected),
                (Item.StatusText.ToString() + Item.NextStep.ToString()).Contains(Expected));
        }
    };

    Check(0, ESetup::Missing, TEXT("MtoU 未在监听"));
    Input.Session.bSourceActive = true;
    Input.Session.ListenerState = EMtoUListenerState::Starting;
    Check(0, ESetup::InProgress, TEXT("正在启动"));
    Input.Session.ListenerState = EMtoUListenerState::Failed;
    Input.Session.ListenerRawError = TEXT("Address already in use");
    Check(0, ESetup::Warning, TEXT("[LISTENER_START_FAILED]"));
    Check(0, ESetup::Warning, TEXT("端口是否被占用"));
    Input.Session.ListenerState = EMtoUListenerState::Stopped;
    Check(0, ESetup::Missing, TEXT("未在监听"));
    Input.Session.ListenerState = EMtoUListenerState::Listening;
    Input.Session.Port = 54322;
    Check(0, ESetup::Ready, TEXT("54322"));

    Check(1, ESetup::Missing, TEXT("创建 Binding 资产"));
    Input.BindingActors.AddDefaulted();
    Check(1, ESetup::Missing, TEXT("指定有效的绑定资产"));
    Input.BindingActors[0].bHasValidBinding = true;
    Check(1, ESetup::Missing, TEXT("指定有效的主体骨骼网格"));
    Input.BindingActors[0] = ValidEntry(TEXT("Hero"));
    Input.BindingActors[0].bHasIncompatibleParts = true;
    Check(1, ESetup::Missing, TEXT("停用不兼容的附加部件"));
    Input.BindingActors[0].bHasIncompatibleParts = false;
    Check(1, ESetup::Ready, TEXT("Binding Actor 可用"));
    Input.BindingActors.AddDefaulted();
    Check(1, ESetup::Warning, TEXT("Maya 对象配对"));
    Check(1, ESetup::Warning, TEXT("配对为主角色"));
    const FString Guidance = MtoUEvaluateSetupChecks(Input).Items[1].NextStep.ToString();
    TestFalse(TEXT("pairing never asks artists to remove other actors"),
        Guidance.Contains(TEXT("删除")) || Guidance.Contains(TEXT("只保留")));
    Input.bPrimaryPaired = true;
    Input.PairedPrimaryPath = TEXT("Gone");
    Check(1, ESetup::Missing, TEXT("主角色"));
    Input.PairedPrimaryPath = TEXT("Hero");
    Check(1, ESetup::Ready, TEXT("主角色可用"));
    Input.bSecondaryPaired = true;
    Input.PairedSecondaryPath = TEXT("Prop");
    Check(1, ESetup::Missing, TEXT("副对象"));
    Input.BindingActors[1].ActorPath = TEXT("Prop");
    Check(1, ESetup::Missing, TEXT("指定有效的绑定资产"));
    Input.BindingActors[1] = ValidEntry(TEXT("Prop"));
    Check(1, ESetup::Ready, TEXT("主角色和副对象均可用"));
    Input.bPrimaryPaired = false;
    Input.PairedPrimaryPath.Reset();
    Input.Session.Objects.SetNum(1);
    Input.Session.Objects[0].ObjectId = TEXT("character");
    Input.Session.Objects[0].ActorPath = TEXT("Hero");
    Check(1, ESetup::Missing, TEXT("主角色："));
    Input.bSecondaryPaired = false;
    Input.PairedSecondaryPath.Reset();
    Input.Session.Objects.SetNum(2);
    Input.Session.Objects[1].ObjectId = TEXT("secondary");
    Input.Session.Objects[1].ActorPath = TEXT("Prop");
    Check(1, ESetup::Ready, TEXT("主角色和副对象均可用"));
    Input.BindingActors[0].bHasIncompatibleParts = true;
    Input.BindingActors[1].PrimaryMeshName.Reset();
    Check(1, ESetup::Missing, TEXT("主角色："));
    Check(1, ESetup::Missing, TEXT("副对象："));
    Input.BindingActors = {ValidEntry(TEXT("Hero")), ValidEntry(TEXT("Prop"))};

    Check(2, ESetup::Missing, TEXT("首次连接只需选中一个变形根骨骼"));
    Input.Session.Phase = EMtoUSessionPhase::Validating;
    Check(2, ESetup::InProgress, TEXT("连接中"));
    Input.Session.Phase = EMtoUSessionPhase::Reconnecting;
    Check(2, ESetup::InProgress, TEXT("正在重新连接"));
    Input.Session.Phase = EMtoUSessionPhase::Connected;
    Check(2, ESetup::Ready, TEXT("Maya 已连接"));
    TestTrue(TEXT("all three ready make the compact summary available"), MtoUEvaluateSetupChecks(Input).bAllReady);
    Input.Session.Phase = EMtoUSessionPhase::Ended;
    Input.Session.LastEndReason.Code = TEXT("STREAM_INTERRUPTED");
    Check(2, ESetup::Missing, TEXT("下方最近诊断"));
    Input.Session.Phase = EMtoUSessionPhase::Error;
    Input.Session.LastEndReason = {};
    Input.Session.LastDiagnostic.Code = TEXT("INVALID_MESSAGE");
    Check(2, ESetup::Missing, TEXT("下方最近诊断"));
    TestFalse(TEXT("an ended session is not all ready"), MtoUEvaluateSetupChecks(Input).bAllReady);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelSessionLifecycle, "MtoULiveLink.Editor.Panel.SessionAndLifecycle",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelSessionLifecycle::RunTest(const FString&)
{
    if (!TestTrue(TEXT("the panel tab spawner is registered"), FGlobalTabmanager::Get()->HasTabSpawner(FMtoUPanel::TabId)))
    {
        return false;
    }
    const auto& Tools = WorkspaceMenu::GetMenuStructure().GetToolsCategory()->GetChildItems();
    TestTrue(TEXT("the Tools group contains the visible standalone panel entry"),
        Tools.ContainsByPredicate([](const TSharedRef<FWorkspaceItem>& Item)
        {
            const TSharedPtr<FTabSpawnerEntry> Entry = Item->AsSpawnerEntry();
            return Entry && Entry->GetTabType() == FMtoUPanel::TabId && !Entry->IsHidden();
        }));
    // Closing a floating tab asks its window for dimensions, which NullRHI cannot provide.
    const bool bCanUseLiveTab = FApp::CanEverRender() && !FParse::Param(FCommandLine::Get(), TEXT("NullRHI"));
    FPanelSessionFixture Fixture;
    if (!Fixture.Start(*this)) { return false; }
    MtoUClearEditorActionDiagnostic();
    ON_SCOPE_EXIT { MtoUClearEditorActionDiagnostic(); };
    bool bWasOpen = false;
    if (bCanUseLiveTab)
    {
        if (const TSharedPtr<SDockTab> Existing = FindMtoUPanelTab())
        {
            if (!TestTrue(TEXT("existing panel can be closed for the test"), Existing->RequestCloseTab())) { return false; }
            bWasOpen = true;
        }
    }
    ON_SCOPE_EXIT
    {
        if (bCanUseLiveTab)
        {
            if (const TSharedPtr<SDockTab> Open = FindMtoUPanelTab()) { Open->RequestCloseTab(); }
            if (bWasOpen) { FMtoUPanel::OpenPanel(); }
        }
    };
    TArray<TWeakObjectPtr<AActor>> Selection;
    for (FSelectionIterator It(*GEditor->GetSelectedActors()); It; ++It)
    {
        Selection.Add(Cast<AActor>(*It));
    }
    GEditor->SelectNone(true, true);
    ON_SCOPE_EXIT
    {
        GEditor->SelectNone(false, true);
        for (const TWeakObjectPtr<AActor>& Actor : Selection)
        {
            if (Actor.IsValid()) { GEditor->SelectActor(Actor.Get(), true, false); }
        }
        GEditor->NoteSelectionChange();
    };

    TSharedPtr<SDockTab> Tab;
    TSharedPtr<SWidget> Panel;
    const auto OpenPanel = [&](const TCHAR* Expectation)
    {
        if (bCanUseLiveTab)
        {
            FMtoUPanel::OpenPanel();
            Tab = FindMtoUPanelTab();
            Panel.Reset();
            if (Tab) { Panel = Tab->GetContent(); }
        }
        else
        {
            Panel = FMtoUPanel::CreateWidget();
        }
        return TestTrue(Expectation, Panel.IsValid());
    };
    if (!OpenPanel(bCanUseLiveTab ? TEXT("standalone tab opens without a binding")
        : TEXT("panel widget is created without a binding"))) { return false; }
    TestTrue(TEXT("empty panel explains missing setup"),
        FindText(Panel.ToSharedRef(), TEXT("无活跃会话对象")).IsValid()
            && FindText(Panel.ToSharedRef(), TEXT("当前关卡中没有 Binding Actor")).IsValid());

    AMtoULiveLinkActor* Hero = Fixture.SpawnBinding(*this, TEXT("Panel Hero"), TEXT("character"));
    if (!Hero || !Fixture.Connect(*this)) { return false; }
    auto Refresh = [&Panel]()
    {
        FMtoUPanel::RefreshWidgetForTesting(*Panel);
        Panel->SlatePrepass(1.0f);
    };
    Refresh();
    TestTrue(TEXT("connected readout is independent of selection"),
        GEditor->GetSelectedActors()->Num() == 0
            && FindText(Panel.ToSharedRef(), TEXT("连接期间 UE 在后台保持更新")).IsValid()
            && FindText(Panel.ToSharedRef(), TEXT("Maya 实时")).IsValid()
            && FindText(Panel.ToSharedRef(), TEXT("主角色 · 动画预览")).IsValid()
            && FindText(Panel.ToSharedRef(), TEXT("Panel Hero")).IsValid());

    const uint64 SessionBeforeRefresh = MtoUGetPanelSessionView().PrimarySessionId;
    const FMtoUPreviewReadiness BeforeRefresh = Hero->GetPreviewReadiness();
    TestTrue(TEXT("animation is not blocked on an optional model preview"),
        FindText(Panel.ToSharedRef(), TEXT("动画预览跟随 Maya")).IsValid());
    const FMtoUPreviewReadiness Rejected = FMtoUPreviewPreparation::RefreshActor(*Hero);
    TestTrue(TEXT("missing preview mesh rejects refresh but preserves readiness and live session"),
        Rejected.State == EMtoUPreviewState::Error && Rejected.Stage == EMtoUPreviewBuildStage::Preflight
            && Rejected.Summary.Contains(TEXT("预览静态网格"))
            && Hero->GetPreviewReadiness().State == BeforeRefresh.State
            && Hero->GetPreviewReadiness().GeneratedPreview == BeforeRefresh.GeneratedPreview
            && MtoUGetPanelSessionView().PrimarySessionId == SessionBeforeRefresh
            && MtoUGetPanelSessionView().bConnected);
    TestTrue(TEXT("realtime frame sent"), Fixture.SendRealtime());
    TestTrue(TEXT("the source measures and shows the realtime pose"), Fixture.Wait([&Fixture, Hero]()
    {
        const TOptional<FMtoURealtimeMetrics> Metrics = MtoUGetSessionRealtimeMetrics();
        FVector Root;
        return Metrics.IsSet() && Metrics->Parse.Count > 0 && Metrics->Retarget.Count > 0
            && Metrics->Apply.Count > 0 && MtoUEditorPoseTest::DisplayedRoot(*Fixture.Source, *Hero, Root)
            && FMath::IsNearlyEqual(Root.X, 12.0, 0.01);
    }));
    Refresh();
    TestTrue(TEXT("the connected panel shows measured realtime timings"),
        FindText(Panel.ToSharedRef(), TEXT("解析与校验")).IsValid()
            && FindText(Panel.ToSharedRef(), TEXT("重定向")).IsValid());

    const auto Reopen = [&]()
    {
        const TWeakPtr<SWidget> ClosedPanel = Panel;
        Panel.Reset();
        if (bCanUseLiveTab)
        {
            TestTrue(TEXT("the tab closes"), Tab->RequestCloseTab());
            Tab.Reset();
            TestFalse(TEXT("the closed tab is no longer live"), FindMtoUPanelTab().IsValid());
        }
        else
        {
            TestTrue(TEXT("the closed panel widget was destroyed"), !ClosedPanel.IsValid());
        }
        TestTrue(TEXT("closing the panel leaves the session connected"), MtoUGetPanelSessionView().bConnected);
        return OpenPanel(TEXT("the panel reopens"));
    };
    if (!Reopen()) { return false; }
    TestTrue(TEXT("paired target survives reopening"), MtoUGetPairedObject(*Hero) == TEXT("character"));
    TestTrue(TEXT("cache upload sent"), Fixture.UploadCache());
    if (!TestTrue(TEXT("session receives the cache"), Fixture.Wait([]()
        {
            return MtoUGetSessionCachePlaybackView().State == EMtoUCacheState::Ready;
        })))
    {
        return false;
    }
    Refresh();
    TestTrue(TEXT("cache owner and source frames read without selection"),
        FindText(Panel.ToSharedRef(), TEXT("UE 缓存播放")).IsValid()
        && FindText(Panel.ToSharedRef(), TEXT("源帧 -2–-1")).IsValid());
    {
        const TSharedPtr<SButton> Seek = FindButton(Panel.ToSharedRef(), TEXT("定位"), TEXT("MtoUCacheSeek"));
        const TArray<TSharedRef<SWidget>> Controls = PanelWidgets(Panel.ToSharedRef());
        const TSharedRef<SWidget>* SeekField = Controls.FindByPredicate([](const TSharedRef<SWidget>& Widget)
        {
            return Widget->GetType() == FName(TEXT("SEditableTextBox"));
        });
        if (!TestTrue(TEXT("seek controls are available for a complete cache"), Seek && SeekField)) { return false; }
        const TSharedPtr<SButton> Play = FindButton(Panel.ToSharedRef(), TEXT("播放"));
        if (!TestTrue(TEXT("playing uses the panel control"), Play.IsValid() && Play->IsEnabled())) { return false; }
        Play->SimulateClick();
        TestTrue(TEXT("the session is playing"), MtoUGetSessionCachePlaybackView().State == EMtoUCacheState::Playing);

        const TSharedRef<SEditableTextBox> SeekInput = StaticCastSharedRef<SEditableTextBox>(*SeekField);
        SeekInput->SetText(FText::FromString(TEXT("-")));
        if (bCanUseLiveTab)
        {
            FSlateApplication::Get().SetKeyboardFocus(SeekInput, EFocusCause::SetDirectly);
        }
        Refresh();
        TestEqual(TEXT("refresh preserves an incomplete frame edit"), SeekInput->GetText().ToString(), FString(TEXT("-")));
        if (bCanUseLiveTab)
        {
            TestTrue(TEXT("refresh leaves keyboard focus in the frame field"),
                SeekInput->HasKeyboardFocus() || SeekInput->HasFocusedDescendants());
        }
        SeekInput->SetText(FText::FromString(TEXT("999")));
        Seek->SimulateClick();
        Panel->SlatePrepass(1.0f);
        const FString SeekRefusalRaw = TEXT("Seek to Maya source frame 999 was refused. Cached range: -2 to -1.\n"
            "CACHE_SEEK_INVALID: source frame 999 is not a sampled frame of the current cache (-2..-1).");
        TestTrue(TEXT("out-of-range seek has localized and copyable diagnostics"),
            FindText(Panel.ToSharedRef(), TEXT("[CACHE_SEEK_INVALID] 无法定位到指定源帧")).IsValid()
                && MtoUBuildFullDiagnosticsReport(Fixture.World).Contains(SeekRefusalRaw));

        SeekInput->SetText(FText::FromString(TEXT("-2")));
        Seek->SimulateClick();
        Panel->SlatePrepass(1.0f);
        TestTrue(TEXT("the target world shows the sought cache pose"), Fixture.Wait([&Fixture, Hero]()
        {
            FVector Root;
            return MtoUEditorPoseTest::DisplayedRoot(*Fixture.Source, *Hero, Root)
                && FMath::IsNearlyEqual(Root.X, -20.0, 0.01);
        }));
        Refresh();
        const FMtoUCachePlaybackView Positioned = MtoUGetSessionCachePlaybackView();
        TestTrue(TEXT("the valid seek holds the requested cached pose"),
            Positioned.State == EMtoUCacheState::Paused && Positioned.bPositionedBySeek
                && Positioned.bHasAppliedSourceFrame && Positioned.CurrentSourceFrame == -2);
        TestTrue(TEXT("the successful seek dismisses the editor action refusal"),
            MtoUGetLastEditorActionDiagnostic().ActiveRecord.IsEmpty());
        const FString DiagnosticCode = MtoUGetPanelSessionView().LastDiagnostic.Code;
        TestFalse(FString::Printf(TEXT("the successful seek keeps no visible refusal (current session diagnostic: %s)"),
            *DiagnosticCode), FindText(Panel.ToSharedRef(), TEXT("[CACHE_SEEK_INVALID]")).IsValid());
        const FString Report = MtoUBuildFullDiagnosticsReport(Fixture.World);
        const int32 RefusalPosition = Report.Find(SeekRefusalRaw, ESearchCase::CaseSensitive);
        TestTrue(TEXT("the report retains the complete original seek refusal once"),
            RefusalPosition != INDEX_NONE
                && RefusalPosition == Report.Find(SeekRefusalRaw, ESearchCase::CaseSensitive, ESearchDir::FromEnd));

        const TSharedPtr<SButton> Resume = FindButton(Panel.ToSharedRef(), TEXT("继续"));
        if (!TestTrue(TEXT("the held pose can resume"), Resume.IsValid() && Resume->IsEnabled())) { return false; }
        Resume->SimulateClick();
    }
    if (!Reopen()) { return false; }
    TestTrue(TEXT("reopening retains the active cache"),
        MtoUGetSessionCachePlaybackView().State == EMtoUCacheState::Playing
            && MtoUGetSessionCachePlaybackView().FrameCount == 2
            && FindText(Panel.ToSharedRef(), TEXT("正在播放")).IsValid());

    Fixture.Disconnect();
    if (!TestTrue(TEXT("unexplained transport close reports its end reason"), Fixture.Wait([]()
        {
            return MtoUGetPanelSessionView().LastEndReason.Code == TEXT("STREAM_INTERRUPTED");
        })))
    {
        return false;
    }
    Refresh();
    TestTrue(TEXT("listener still accepts connections and the panel shows the end reason"),
        MtoUGetPanelSessionView().ListenerState == EMtoUListenerState::Listening
            && FindText(Panel.ToSharedRef(), TEXT("上次断开或结束原因\n[STREAM_INTERRUPTED] 连接已中断，未收到对端结束原因")).IsValid());

    AMtoULiveLinkActor* Prop = Fixture.SpawnBinding(*this, TEXT("Panel Prop"), TEXT("secondary"));
    if (!Prop || !Fixture.Connect(*this, true)) { return false; }
    Refresh();
    TestTrue(TEXT("the second negotiated object appears without a selected actor"),
        GEditor->GetSelectedActors()->Num() == 0
            && FindText(Panel.ToSharedRef(), TEXT("副对象 · 动画预览")).IsValid()
            && FindText(Panel.ToSharedRef(), TEXT("Panel Prop")).IsValid());
    const TArray<FMtoULevelBindingEntry> Entries = MtoUCollectLevelBindingActors(Fixture.World);
    TestEqual(TEXT("both placed bindings appear in the level list"), Entries.Num(), 2);
    TestTrue(TEXT("level list marks the primary's role"),
        Entries.ContainsByPredicate([Hero](const FMtoULevelBindingEntry& Entry)
        {
            return Entry.Actor.Get() == Hero && Entry.PairedRole == TEXT("character")
                && Entry.bHasValidBinding && Entry.bInActiveSession;
        }));

    const TSharedPtr<SButton> Select = FindButton(Panel.ToSharedRef(), TEXT("选中"));
    const TSharedPtr<SButton> Focus = FindButton(Panel.ToSharedRef(), TEXT("定位"), TEXT("MtoUFocusBindingActor"));
    if (!TestTrue(TEXT("actor rows expose select and focus"), Select.IsValid() && Focus.IsValid())) { return false; }
    Select->SimulateClick();
    TestTrue(TEXT("select button selects the listed actor"), GEditor->GetSelectedActors()->IsSelected(Hero));
    GEditor->SelectNone(true, true);
    Focus->SimulateClick();
    TestTrue(TEXT("focus button selects the actor before framing it"), GEditor->GetSelectedActors()->IsSelected(Hero));
    const TWeakObjectPtr<AMtoULiveLinkActor> Removed = Prop;
    Prop->Destroy();
    TestFalse(TEXT("a destroyed binding is no longer usable through its weak pointer"), Removed.IsValid());
    MtoUSelectBindingActor(Removed.Get());
    MtoUFocusBindingActor(Removed.Get());
    Refresh();
    TestEqual(TEXT("the destroyed actor disappears from collection"), MtoUCollectLevelBindingActors(Fixture.World).Num(), 1);
    return true;
}



IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelConsistency, "MtoULiveLink.Editor.Panel.ConsistencyWithDetails",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelConsistency::RunTest(const FString&)
{
    FPanelSessionFixture Fixture;
    if (!Fixture.Start(*this)) { return false; }
    AMtoULiveLinkActor* Actor = Fixture.SpawnBinding(*this, TEXT("Consistent Hero"), TEXT("character"));
    if (!Actor || !Fixture.Connect(*this)) { return false; }
    const TSharedRef<SWidget> Panel = FMtoUPanel::CreateWidget();
    FMtoULiveLinkActorDetails::FStatusPresenter Details(Actor);
    FSocket* Second = Fixture.OpenPeer();
    if (!TestNotNull(TEXT("a second peer reaches the active listener"), Second)) { return false; }
    const bool bRefused = Fixture.Wait([]()
    {
        return MtoUGetPanelSessionView().LastConnectionRefusal.Code == TEXT("SECOND_CLIENT_REJECTED");
    });
    Fixture.ClosePeer(Second);
    if (!TestTrue(TEXT("the listener reports the second peer refusal"), bRefused)) { return false; }

    const FMtoUPanelSessionView AfterRefusal = MtoUGetPanelSessionView();
    const FMtoULiveLinkActorDetails::FStatusView Connected = FMtoULiveLinkActorDetails::MakeStatusView(Actor);
    TestTrue(TEXT("the refused connection is not attributed to the connected actor"),
        AfterRefusal.bConnected && Actor->GetConnectionState() == EMtoUConnectionState::Connected
            && Connected.DiagnosticCode != TEXT("SECOND_CLIENT_REJECTED")
            && !Connected.Summary.ToString().Contains(TEXT("SECOND_CLIENT_REJECTED")));

    const auto CheckBoth = [&](const TCHAR* Code)
    {
        FMtoUPanel::RefreshWidgetForTesting(Panel.Get());
        const auto& D = Details.Get();
        TestEqual(TEXT("presenter reads the expected code"), D.DiagnosticCode, FString(Code));
        const TArray<FMtoULevelBindingEntry> Actors = MtoUCollectLevelBindingActors(Fixture.World);
        if (TestEqual(TEXT("exactly one actor in this editor world"), Actors.Num(), 1))
        {
            const auto& Entry = Actors[0].StatusView;
            TestTrue(TEXT("list and Details share preview and connection"),
                D.Preview.EqualTo(Entry.Preview) && D.Connection.EqualTo(Entry.Connection));
            TestTrue(TEXT("list and Details share diagnostic code, title, explanation and next step"),
                D.DiagnosticCode == Entry.DiagnosticCode && D.Summary.EqualTo(Entry.Summary)
                    && D.Cause.EqualTo(Entry.Cause) && D.NextStep.EqualTo(Entry.NextStep));
        }
        TestTrue(TEXT("the existing panel shows the same headline and next step"),
            FindText(Panel, D.Summary.ToString()).IsValid() && FindText(Panel, D.NextStep.ToString()).IsValid());
    };

    const FString Raw(TEXT("opaque technical error, unchanged across diagnostic code updates"));
    Actor->SetConnectionState(EMtoUConnectionState::Error, Raw, TEXT("SKELETON_MISMATCH"));
    CheckBoth(TEXT("SKELETON_MISMATCH"));
    {
        FDetailsViewArgs Args;
        Args.bHideSelectionTip = true;
        Args.bLockable = false;
        Args.bUpdatesFromSelection = false;
        FPropertyEditorModule& PropertyEditor =
            FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
        const TSharedRef<IDetailsView> DetailsView = PropertyEditor.CreateDetailView(Args);
        DetailsView->SetObject(Actor);
        DetailsView->SlatePrepass(1.0f);

        // Generate the visible table rows without painting or opening a window.
        const FGeometry Geometry = FGeometry::MakeRoot(FVector2D(640.0, 2048.0), FSlateLayoutTransform());
        const double Time = FPlatformTime::Seconds();
        DetailsView->Tick(Geometry, Time, 1.0f / 60.0f);
        for (const TSharedRef<SWidget>& Widget : PanelWidgets(DetailsView))
        {
            if (Widget->GetType() == FName(TEXT("SDetailTree")))
            {
                Widget->Tick(Geometry, Time, 1.0f / 60.0f);
                break;
            }
        }

        const FString Heading = TEXT("[SKELETON_MISMATCH] 骨架与 Unreal Skeletal Mesh 不匹配");
        const FString Explanation = TEXT("部分骨骼无法对应到 UE 的角色组成。");
        const auto CheckTooltip = [&](const TSharedRef<SWidget>& Root, const TCHAR* Surface)
        {
            const TSharedPtr<STextBlock> Status = FindText(Root, Heading);
            const TSharedPtr<IToolTip> Tip = Status ? Status->GetToolTip() : nullptr;
            TestTrue(FString::Printf(TEXT("%s actor status hover contains the coded Chinese title and explanation"), Surface),
                Tip && FindText(Tip->GetContentWidget(), Heading)
                    && FindText(Tip->GetContentWidget(), Explanation));
            TestTrue(FString::Printf(TEXT("%s actor status hover hides the original technical detail"), Surface),
                Tip && !FindText(Tip->GetContentWidget(), Raw));
        };
        CheckTooltip(Panel, TEXT("Standalone panel"));
        CheckTooltip(DetailsView, TEXT("Details view"));
        const TSharedPtr<SButton> RefreshButton = FindButton(DetailsView, TEXT("刷新预览"));
        TestTrue(TEXT("missing model input is explained beside a disabled refresh"),
            RefreshButton && !RefreshButton->IsEnabled()
            && FindText(DetailsView, TEXT("请在绑定资产中指定预览静态网格")));

        const TSharedPtr<SButton> Unpair = FindButton(DetailsView, TEXT("解除配对"));
        const TSharedPtr<IToolTip> UnpairTip = Unpair ? Unpair->GetToolTip() : nullptr;
        TestTrue(TEXT("the visible unpair action warns about disconnection and reconnecting"),
            Unpair && Unpair->GetVisibility().IsVisible() && UnpairTip
                && FindText(UnpairTip->GetContentWidget(), TEXT("断开"))
                && FindText(UnpairTip->GetContentWidget(), TEXT("重新连接")));
    }
    const FText FirstTitle = Details.Get().Summary;
    const FText FirstNextStep = Details.Get().NextStep;
    Actor->SetConnectionState(EMtoUConnectionState::Error, Raw, TEXT("INVALID_BINDING"));
    CheckBoth(TEXT("INVALID_BINDING"));
    TestTrue(TEXT("changing only actor code refreshes the localized title and next step"),
        !FirstTitle.EqualTo(Details.Get().Summary) && !FirstNextStep.EqualTo(Details.Get().NextStep));

    Actor->SetConnectionState(EMtoUConnectionState::Connected);
    Fixture.Source->RecordSequenceRefusal(TEXT("SEQUENCE_RATE_MISMATCH"), Raw);
    CheckBoth(TEXT("SEQUENCE_RATE_MISMATCH"));
    const uint64 PreviousRevision = MtoUGetPanelSessionView().DiagnosticRevision;
    Fixture.Source->RecordSequenceRefusal(TEXT("MODE_CONFLICT"), Raw);
    CheckBoth(TEXT("MODE_CONFLICT"));
    const FString RefusalTitle = TEXT("[SECOND_CLIENT_REJECTED] Unreal 已连接另一个 Maya");
    const TSharedPtr<STextBlock> Recent = FindText(Panel, RefusalTitle);
    const TSharedPtr<IToolTip> RecentTip = Recent ? Recent->GetToolTip() : nullptr;
    TestTrue(TEXT("the panel recent diagnostics show both the main diagnosis and the localized second client refusal"),
        Recent && Recent->GetText().ToString().Contains(TEXT("[MODE_CONFLICT]"))
            && RecentTip && FindText(RecentTip->GetContentWidget(), RefusalTitle)
            && FindText(RecentTip->GetContentWidget(), TEXT("同一时间只能使用一个 Maya 会话。"))
            && !FindText(RecentTip->GetContentWidget(), AfterRefusal.LastConnectionRefusal.RawMessage));
    const FString Report = MtoUBuildFullDiagnosticsReport(Fixture.World);
    TestTrue(TEXT("the complete report preserves both original messages"),
        Report.Contains(TEXT("会话诊断：[MODE_CONFLICT]")) && Report.Contains(Raw)
            && Report.Contains(TEXT("连接拒绝：[SECOND_CLIENT_REJECTED]"))
            && !AfterRefusal.LastConnectionRefusal.RawMessage.IsEmpty()
            && Report.Contains(AfterRefusal.LastConnectionRefusal.RawMessage));
    TestTrue(TEXT("runtime report revision advanced while actor state and detail stayed the same"),
        MtoUGetPanelSessionView().DiagnosticRevision > PreviousRevision
            && Actor->GetConnectionState() == EMtoUConnectionState::Connected
            && Actor->GetConnectionDetail().IsEmpty() && Actor->GetConnectionErrorCode().IsEmpty());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelDiagnosticsLocalization, "MtoULiveLink.Editor.Panel.DiagnosticsLocalization",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelDiagnosticsLocalization::RunTest(const FString&)
{
    const FString Raw(TEXT("Injected English technical detail, do not display."));
    const TArray<FString> Known = MtoUKnownDiagnosticCodes();
    TestTrue(TEXT("required categories are represented"), Known.Num() >= 49);
    for (const FString& Code : Known)
    {
        const FMtoUFormattedDiagnostic Item = MtoUFormatDiagnostic(
            {0, Code, Raw, {}, EMtoUDiagnosticSeverity::Warning, {}});
        const FString Display = Item.FormatForDisplay().ToString();
        bool bChinese = false;
        for (TCHAR Character : Item.Title.ToString())
        {
            bChinese |= Character >= 0x4e00 && Character <= 0x9fff;
        }
        TestTrue(FString::Printf(TEXT("%s has a coded Chinese title, explanation and next step"), *Code),
            bChinese && Display.StartsWith(TEXT("[") + Code + TEXT("] "))
                && !Item.Explanation.IsEmpty() && !Item.NextStep.IsEmpty());
        TestFalse(TEXT("formatted diagnostic hides original details"), Display.Contains(Raw));
        TestEqual(TEXT("original is retained separately"), Item.RawDetails, Raw);
    }
    for (const FString& Code : {FString(TEXT("A_FUTURE_CODE")), FString()})
    {
        const FMtoUFormattedDiagnostic Unknown = MtoUFormatDiagnostic(
            {0, Code, Raw, {}, EMtoUDiagnosticSeverity::Error, {}});
        TestEqual(TEXT("unknown diagnostic keeps its code or canonical fallback"), Unknown.Code,
            Code.IsEmpty() ? FString(TEXT("UNKNOWN_DIAGNOSTIC")) : Code);
        TestEqual(TEXT("unknown diagnostic title is localized"), Unknown.Title.ToString(),
            FString(TEXT("发生未分类诊断")));
        TestTrue(TEXT("unknown next step points to the clipboard report"),
            Unknown.NextStep.ToString().Contains(TEXT("复制完整诊断")));
        TestFalse(TEXT("unknown diagnostic hides raw details"), Unknown.FormatForDisplay().ToString().Contains(Raw));
    }

    FPanelSessionFixture Fixture;
    if (!Fixture.Start(*this)) { return false; }
    MtoUClearEditorActionDiagnostic();
    ON_SCOPE_EXIT { MtoUClearEditorActionDiagnostic(); };
    const uint64 PreviousRevision = MtoUGetLastEditorActionDiagnostic().Revision;
    FMtoUPanel::EndPreview();
    const auto& Refusal = MtoUGetLastEditorActionDiagnostic();
    const FString RefusalRaw = Refusal.ActiveRecord.RawDetails;
    TestEqual(TEXT("end preview with no connection records the source refusal"), Refusal.ActiveRecord.Code,
        FString(TEXT("NO_ACTIVE_SESSION")));
    TestTrue(TEXT("editor action has original details and advances the revision"),
        !RefusalRaw.IsEmpty() && Refusal.Revision > PreviousRevision);

    AMtoULiveLinkActor* Hero = Fixture.SpawnBinding(*this, TEXT("Diagnostic Hero"), TEXT("character"));
    if (!Hero) { return false; }
    const FString SequenceError = TEXT("unavailable camera in editor viewport");
    const TSharedRef<FMtoUPanel::FTestState> State = MakeShared<FMtoUPanel::FTestState>();
    State->Inputs = MtoUCollectSetupCheckInput(Fixture.World);
    State->Inputs.Session.TimeControl.ErrorCode = TEXT("SEQUENCE_EVALUATION_FAILED");
    State->Inputs.Session.TimeControl.Error = SequenceError;
    const TSharedRef<SWidget> Panel = FMtoUPanel::CreateWidgetForTesting(State);
    const TSharedPtr<STextBlock> FromPanel = FindText(Panel, TEXT("[SEQUENCE_EVALUATION_FAILED] 无法显示 Maya 当前帧的镜头"));
    if (TestTrue(TEXT("panel shows the localized camera diagnosis"), FromPanel.IsValid()))
    {
        const FString Display = FromPanel->GetText().ToString();
        TestTrue(TEXT("panel shows the end-preview action refusal"), Display.Contains(TEXT("[NO_ACTIVE_SESSION] 没有活跃的预览会话")));
        TestFalse(TEXT("panel body hides both original texts"), Display.Contains(RefusalRaw) || Display.Contains(SequenceError));
        const TSharedPtr<IToolTip> Tip = FromPanel->GetToolTip();
        TestTrue(TEXT("hover contains both Chinese coded diagnostics"),
            Tip && FindText(Tip->GetContentWidget(), TEXT("[SEQUENCE_EVALUATION_FAILED] 无法显示 Maya 当前帧的镜头"))
                && FindText(Tip->GetContentWidget(), TEXT("[NO_ACTIVE_SESSION] 没有活跃的预览会话")));
        TestTrue(TEXT("hover hides both technical messages"), Tip
            && !FindText(Tip->GetContentWidget(), RefusalRaw) && !FindText(Tip->GetContentWidget(), SequenceError));
    }
    State->Inputs.Session.ListenerRawError = TEXT("original listener failure");
    State->Inputs.Session.LastDiagnostic = {1, TEXT("INVALID_MESSAGE"), Raw, TEXT("extra wire details"),
        EMtoUDiagnosticSeverity::Error, TEXT("Connection")};
    State->Inputs.Session.LastEndReason = {1, TEXT("STREAM_INTERRUPTED"), TEXT("original end reason"), {},
        EMtoUDiagnosticSeverity::Info, TEXT("Disconnect")};
    State->Inputs.BindingActors[0].StatusView.RawDiagnostics = FText::FromString(TEXT("original actor diagnostics"));
    State->Cache.ErrorDetails = TEXT("original cache failure");
    const FString Report = MtoUBuildFullDiagnosticsReport(State->Inputs, State->Cache, State->Metrics);
    for (const FString& Expected : {RefusalRaw, SequenceError, Raw, FString(TEXT("extra wire details")),
             FString(TEXT("original listener failure")), FString(TEXT("original end reason")),
             FString(TEXT("original actor diagnostics")), FString(TEXT("original cache failure"))})
    {
        TestTrue(FString::Printf(TEXT("clipboard preserves '%s'"), *Expected), Report.Contains(Expected));
    }
    const FString Missing = TEXT("Open a Level Sequence before following.");
    Fixture.Source->RecordSequenceRefusal(TEXT("SEQUENCE_UNAVAILABLE"), Missing);
    MtoUReportSequenceActionResult(false, TEXT("SEQUENCE_UNAVAILABLE"), Missing);
    TestTrue(TEXT("a source-owned refusal has one current record and retains editor history"),
        MtoUGetLastEditorActionDiagnostic().ActiveRecord.IsEmpty()
        && MtoUGetLastEditorActionDiagnostic().LastRefusalRecord.RawDetails == Missing
        && MtoUDiagnostics::Current(MtoUGetPanelSessionView(), {}).ToString().Contains(TEXT("[SEQUENCE_UNAVAILABLE]")));
    TestTrue(TEXT("retiring the source result clears current text but preserves the copied refusal"),
        !MtoUDiagnostics::Current({}, {}).ToString().Contains(TEXT("[SEQUENCE_UNAVAILABLE]"))
        && MtoUBuildFullDiagnosticsReport(State->Inputs, State->Cache, State->Metrics).Contains(Missing));
    MtoUReportSequenceActionResult(false, TEXT("SEQUENCE_UNAVAILABLE"), Raw);
    TestEqual(TEXT("a distinct editor refusal stays active"), MtoUGetLastEditorActionDiagnostic().ActiveRecord.RawDetails, Raw);
    return true;
}

namespace
{
bool RenderPanel(FAutomationTestBase& Test, const TSharedRef<SWidget>& Panel, const FString& Path)
{
    constexpr int32 Width = 420;
    constexpr int32 MaxHeight = 8192;
    int32 Height = 1100;
    UTextureRenderTarget2D* Target = nullptr;
    FWidgetRenderer Renderer(true, true);
    int32 PaintedCount = 0;
    for (;;)
    {
        const FVector2D Size(Width, Height);
        Target = FWidgetRenderer::CreateTargetFor(Size, TF_Bilinear, true);
        for (int32 Pass = 0; Pass < 8; ++Pass)
        {
            Renderer.DrawWidget(Target, Panel, Size, 1.0f / 30.0f);
        }
        const TSharedPtr<STextBlock> LastText = FindText(Panel, TEXT("导出相机到 Maya"));
        if (LastText && LastText->GetPaintSpaceGeometry().GetLocalSize().Y > 0.0f
            && LastText->GetPaintSpaceGeometry().GetAbsolutePosition().Y
                + LastText->GetPaintSpaceGeometry().GetLocalSize().Y < Height)
        {
            break;
        }
        if (Height >= MaxHeight)
        {
            Test.AddError(TEXT("Full panel was not painted at 420 px."));
            return false;
        }
        Height = FMath::Min(Height * 2, MaxHeight);
    }
    for (const TSharedRef<STextBlock>& Text : PanelTexts(Panel))
    {
        const FVector2D Painted = Text->GetPaintSpaceGeometry().GetLocalSize();
        if (Text->GetVisibility().IsVisible() && !Text->GetText().IsEmpty() && Painted.X > 0.0f)
        {
            ++PaintedCount;
            const FVector2D Needed = Text->GetDesiredSize();
            Test.TestTrue(FString::Printf(TEXT("text fits at 420 px: %s"), *Text->GetText().ToString().Left(80)),
                Needed.X <= Painted.X + 1.0f && Needed.Y <= Painted.Y + 1.0f);
        }
    }
    Test.TestTrue(TEXT("panel render measured visible text"), PaintedCount > 15);
    FlushRenderingCommands();
    TArray<FColor> Pixels;
    return Test.TestTrue(TEXT("panel PNG was written"),
        Target->GameThread_GetRenderTargetResource()->ReadPixels(Pixels)
            && Pixels.Num() == Width * Height
            && FImageUtils::SaveImageByExtension(*Path, FImageView(Pixels.GetData(), Width, Height)));
}

TSharedPtr<FTabManager::FStack> FindLayoutStack(const TSharedRef<FTabManager::FLayoutNode>& Node, FName TabId)
{
    if (const TSharedPtr<FTabManager::FStack> Stack = Node->AsStack())
    {
        for (const FTabManager::FTab& Tab : Stack->GetTabs())
        {
            if (Tab.TabId.TabType == TabId) { return Stack; }
        }
    }
    if (const TSharedPtr<FTabManager::FSplitter> Splitter = Node->AsSplitter())
    {
        for (const TSharedRef<FTabManager::FLayoutNode>& Child : Splitter->GetChildNodes())
        {
            if (const TSharedPtr<FTabManager::FStack> Result = FindLayoutStack(Child, TabId))
            {
                return Result;
            }
        }
    }
    return nullptr;
}

bool GetLayoutFixtureFiles(FAutomationTestBase& Test, FString& IniPath, FString& JsonPath)
{
    const TCHAR* CommandLine = FCommandLine::Get();
    FString UserDir;
    if (!FParse::Value(CommandLine, TEXT("-MtoUPanelLayoutUserDir="), UserDir) || UserDir.IsEmpty())
    {
        Test.AddError(TEXT("The layout fixture requires -MtoUPanelLayoutUserDir=<scratch directory>."));
        return false;
    }
    FString EditorUserDir;
    if (!FParse::Value(CommandLine, TEXT("-UserDir="), EditorUserDir) || EditorUserDir.IsEmpty())
    {
        Test.AddError(TEXT("The layout fixture requires -UserDir=<scratch directory>."));
        return false;
    }
    const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
    UserDir = FPaths::ConvertRelativePathToFull(ProjectDir, UserDir);
    EditorUserDir = FPaths::ConvertRelativePathToFull(ProjectDir, EditorUserDir);
    FPaths::NormalizeDirectoryName(UserDir);
    FPaths::NormalizeDirectoryName(EditorUserDir);
    if (!Test.TestTrue(TEXT("-UserDir must match -MtoUPanelLayoutUserDir"),
            FPaths::IsSamePath(EditorUserDir, UserDir)))
    {
        return false;
    }
    const FString UserSettingsDir = FPlatformProcess::UserSettingsDir();
    if (!Test.TestTrue(TEXT("the scratch directory is outside the platform user settings directory"),
            !FPaths::IsUnderDirectory(UserDir, UserSettingsDir)))
    {
        return false;
    }

    IFileManager& Files = IFileManager::Get();
    IniPath = Files.ConvertToAbsolutePathForExternalAppForWrite(*GEditorLayoutIni);
    if (!Test.TestTrue(TEXT("set -EditorLayoutIni=<scratch directory>/EditorLayout.ini"),
            FPaths::IsUnderDirectory(GEditorLayoutIni, UserDir) && FPaths::IsUnderDirectory(IniPath, UserDir)))
    {
        return false;
    }

    // UE 5.7 loads the layout JSON before the INI, and the sandbox falls back
    // to the original path if the mapped file cannot be opened at startup.
#ifdef UE_SAVED_DIR_OVERRIDE
    const FString ProductDir = TEXT(PREPROCESSOR_TO_STRING(UE_SAVED_DIR_OVERRIDE));
#else
    const FString ProductDir = FApp::GetEpicProductIdentifier();
#endif
    const FString UserJson = FPaths::Combine(UserSettingsDir, ProductDir, TEXT("Editor"),
        FPaths::GetBaseFilename(GEditorLayoutIni) + TEXT(".json"));
    JsonPath = Files.ConvertToAbsolutePathForExternalAppForWrite(*UserJson);
    if (!Test.TestTrue(TEXT("map the user layout directory with -InjectionSandbox=<source>;<scratch target>"),
            !FPaths::IsSamePath(JsonPath, UserJson) && FPaths::IsUnderDirectory(JsonPath, UserDir)))
    {
        return false;
    }
    FString JsonContents;
    return Test.TestTrue(TEXT("seed the mapped layout JSON with {} before the save process starts"),
        FPaths::IsSamePath(Files.ConvertToAbsolutePathForExternalAppForRead(*UserJson), JsonPath)
            && FFileHelper::LoadFileToString(JsonContents, *JsonPath) && !JsonContents.IsEmpty());
}

bool CheckSavedPanelLayout(FAutomationTestBase& Test, const FString& IniPath, const FString& JsonPath)
{
    const FString TabId = FMtoUPanel::TabId.ToString();
    bool bSavedToDisk = true;
    for (const FString& Path : {IniPath, JsonPath})
    {
        FString Saved;
        bSavedToDisk &= Test.TestTrue(FString::Printf(TEXT("isolated %s contains the panel tab"),
            *FPaths::GetCleanFilename(Path)),
            FFileHelper::LoadFileToString(Saved, *Path) && Saved.Contains(TabId, ESearchCase::CaseSensitive));
    }
    return bSavedToDisk;
}

bool IsPanelDockedWithLevelEditor(const FGlobalTabmanager& Tabs)
{
    const TSharedPtr<SDockTab> Panel = Tabs.FindExistingLiveTab(FMtoUPanel::TabId);
    const TSharedPtr<SDockTab> LevelEditor = Tabs.FindExistingLiveTab(FName(TEXT("LevelEditor")));
    return Panel && LevelEditor && Panel->GetParentWindow() == Tabs.GetRootWindow()
        && Panel->GetParentDockTabStack().IsValid()
        && Panel->GetParentDockTabStack() == LevelEditor->GetParentDockTabStack();
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelSequenceStatus, "MtoULiveLink.Editor.Sequence.Panel",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelSequenceStatus::RunTest(const FString&)
{
    const auto State = MakeShared<FMtoUPanel::FTestState>();
    const auto Panel = FMtoUPanel::CreateWidgetForTesting(State);
    auto& Time = State->Inputs.Session.TimeControl;
    const auto Check = [&](const TCHAR* Label, bool bEnabled)
    {
        FMtoUPanel::RefreshWidgetForTesting(*Panel);
        Panel->SlatePrepass(1.0f);
        const auto Button = FindButton(Panel, Label, TEXT("MtoUSequenceFollow"));
        return Button && Button->IsEnabled() == bEnabled && ShownInPanel(Button) == bEnabled;
    };
    TestTrue(TEXT("disconnected"), Check(TEXT("开始联动"), false)
        && ShownInPanel(FindText(Panel, TEXT("连接 Maya 后"))));
    Time.bConnected = true;
    TestTrue(TEXT("no optional capability"), Check(TEXT("开始联动"), false)
        && ShownInPanel(FindText(Panel, TEXT("当前连接不支持序列跟随"))));
    Time.bSequenceSupported = true;
    TestTrue(TEXT("ready"), Check(TEXT("开始联动"), true));
    Time.Authority = EMtoUTimeAuthority::Cache;
    TestTrue(TEXT("cache owns time"), Check(TEXT("开始联动"), false)
        && ShownInPanel(FindText(Panel, TEXT("请先在 Maya 返回实时预览"))));
    Time.bCanSwitchFromCache = true;
    TestTrue(TEXT("switch names the loss of cache"), Check(TEXT("退出缓存并开始联动"), true));
    Time.bCanSwitchFromCache = false;
    TestTrue(TEXT("losing switch capability disables and resets the hidden action"), Check(TEXT("开始联动"), false));
    Time.bCanSwitchFromCache = true;
    TestTrue(TEXT("switch recovers on the same panel"), Check(TEXT("退出缓存并开始联动"), true));
    Time.bWaitingForCheck = true;
    TestTrue(TEXT("cancel before clearing"), Check(TEXT("取消联动请求"), true));
    Time.bExitPermitted = true;
    MtoUOnCacheSwitchChanged().Broadcast();
    Panel->SlatePrepass(1.0f);
    TestTrue(TEXT("grant refreshes immediately without promising a clear"),
        ShownInPanel(FindText(Panel, TEXT("否则保留缓存"))));
    Time.bSwitchCancelled = true;
    Time.bWaitingForCheck = false;
    TestTrue(TEXT("unresolved cancellation explains both outcomes"), Check(TEXT("退出缓存并开始联动"), true)
        && ShownInPanel(FindText(Panel, TEXT("否则保留缓存"))));
    Time.bExitPermitted = false;
    TestTrue(TEXT("failed final check retains cache"), Check(TEXT("退出缓存并开始联动"), true)
        && ShownInPanel(FindText(Panel, TEXT("未开始联动，保留缓存"))));
    const bool bOpen = FMtoUSequenceEditor::CurrentSequencer().IsValid();
    TestTrue(TEXT("cancellation does not obscure the next action"),
        ShownInPanel(FindText(Panel, bOpen ? TEXT("放弃暂停位置和循环") : TEXT("请先打开关卡序列"))));
    Time.Authority = EMtoUTimeAuthority::Maya;
    Time.bCanSwitchFromCache = false;
    TestTrue(TEXT("cleared cancellation reports realtime"), Check(TEXT("开始联动"), true)
        && ShownInPanel(FindText(Panel, TEXT("已返回实时预览"))));
    TestTrue(TEXT("realtime cancellation still provides sequence guidance"),
        ShownInPanel(FindText(Panel, bOpen ? TEXT("当前序列：") : TEXT("请先打开关卡序列"))));
    Time.bSwitchCancelled = false;
    Time.bTransitioning = true;
    TestTrue(TEXT("can cancel pending prompt"), Check(TEXT("取消联动请求"), true));
    Time.bTransitioning = false;
    Time.bFollowing = true;
    TestTrue(TEXT("Maya stays in charge"), Check(TEXT("结束联动"), true)
        && FindText(Panel, TEXT("Maya 控制时间")).IsValid());
    Time.bFollowing = false;
    Time.ErrorCode = TEXT("SEQUENCE_USER_CONTROL");
    TestTrue(TEXT("manual control explains the interruption and offers restart"),
        Check(TEXT("开始联动"), true) && FindText(Panel, TEXT("已停止跟随，UE 正在控制序列")).IsValid());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelExpressionFeedback, "MtoULiveLink.Editor.Panel.ExpressionFeedback",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelExpressionFeedback::RunTest(const FString&)
{
    FMtoUSetupCheckInput Inputs;
    Inputs.Session.bConnected = true;
    auto& Object = Inputs.Session.Objects.AddDefaulted_GetRef();
    Object.Workflow = TEXT("model");
    Object.ConnectionState = EMtoUConnectionState::ConnectedBoneOnly;
    const auto Read = [&Inputs]() { return MtoUDiagnostics::SessionObjects(Inputs.Session).ToString(); };
    TestTrue(TEXT("BS disabled excludes model acceptance"), Read().Contains(TEXT("不能用于模型验收")));
    Object.ConnectionState = EMtoUConnectionState::Connected;
    auto Coverage = MakeShared<FMtoUExpressionCoverage>();
    Object.Expressions = Coverage;
    TestTrue(TEXT("a bone-driven outfit has no false warning"),
        Read().Contains(TEXT("没有表情曲线")) && !Read().Contains(TEXT("未完全匹配")));
    Coverage->MayaCount = 2;
    Coverage->AcceptedCount = 1;
    Coverage->MayaOnly.Add(FName(TEXT("Blink")));
    Coverage->UnrealOnly.Add(FName(TEXT("Jaw")));
    TestTrue(TEXT("partial coverage links to missing names"),
        Read().Contains(TEXT("未完全匹配")) && Read().Contains(TEXT("复制完整诊断")));
    Object.Workflow = TEXT("animation");
    const FString Report = MtoUBuildFullDiagnosticsReport(Inputs, {}, {});
    TestTrue(TEXT("animation differences survive in the report for this object"),
        Read().Contains(TEXT("未完全匹配")) && Report.Contains(TEXT("仅 Maya 有：Blink"))
        && Report.Contains(TEXT("仅 UE 有：Jaw")));
    Inputs.Session.bConnected = false;
    TestFalse(TEXT("disconnect clears current coverage"), Read().Contains(TEXT("未完全匹配")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelPlaybackVisibility, "MtoULiveLink.Editor.Panel.PlaybackVisibility",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelPlaybackVisibility::RunTest(const FString&)
{
    const auto State = MakeShared<FMtoUPanel::FTestState>();
    auto& Session = State->Inputs.Session;
    auto& Cache = State->Cache;
    const auto Panel = FMtoUPanel::CreateWidgetForTesting(State);
    const auto Refresh = [&]()
    {
        FMtoUPanel::RefreshWidgetForTesting(*Panel);
        Panel->SlatePrepass(1.0f);
    };
    const auto Visible = [&](const TCHAR* Label) { return ShownInPanel(FindButton(Panel, Label)); };
    const auto SeekVisible = [&]() { return ShownInPanel(FindButton(Panel, TEXT("定位"), TEXT("MtoUCacheSeek"))); };
    const auto CacheVisible = [&]() { return ShownInPanel(FindText(Panel, TEXT("缓存播放："))); };
    Refresh();
    TestTrue(TEXT("no session keeps diagnostics without playback or upload prompts"),
        Visible(TEXT("复制完整诊断")) && !Visible(TEXT("结束预览")) && !SeekVisible() && !CacheVisible()
        && !MtoUBuildFullDiagnosticsReport(State->Inputs, Cache, {}).Contains(TEXT("捕获并上传")));
    Session.Phase = EMtoUSessionPhase::Validating;
    Refresh();
    TestTrue(TEXT("validation can still be ended"), Visible(TEXT("结束预览")));
    Session.Phase = EMtoUSessionPhase::Connected;
    Session.bConnected = Cache.bConnected = true;
    Session.Objects.AddDefaulted_GetRef().Workflow = TEXT("animation");
    Refresh();
    TestTrue(TEXT("realtime hides cache actions"), Visible(TEXT("结束预览")) && !CacheVisible() && !SeekVisible());
    Cache.State = EMtoUCacheState::Entered;
    Refresh();
    TestTrue(TEXT("waiting explains the Maya action without unusable controls"),
        CacheVisible() && ShownInPanel(FindText(Panel, TEXT("捕获并上传"))) && !SeekVisible());
    Cache.State = EMtoUCacheState::Receiving;
    Cache.FrameCount = 2;
    Refresh();
    TestTrue(TEXT("receiving shows progress without offering playback"),
        CacheVisible() && !Visible(TEXT("播放")) && !SeekVisible());
    Cache.State = EMtoUCacheState::Ready;
    Refresh();
    TestTrue(TEXT("complete cache offers play, loop and seek"),
        Visible(TEXT("播放")) && ShownInPanel(FindText(Panel, TEXT("循环播放"))) && SeekVisible()
        && !Visible(TEXT("继续")) && !Visible(TEXT("停止播放")));
    Cache.State = EMtoUCacheState::Playing;
    Refresh();
    TestTrue(TEXT("playing offers pause and stop"), Visible(TEXT("暂停")) && Visible(TEXT("停止播放"))
        && SeekVisible() && !Visible(TEXT("播放")));
    Cache.State = EMtoUCacheState::Paused;
    Refresh();
    TestTrue(TEXT("paused offers resume and stop"), Visible(TEXT("继续")) && Visible(TEXT("停止播放"))
        && SeekVisible() && !Visible(TEXT("暂停")));
    Cache.State = EMtoUCacheState::Failed;
    Refresh();
    TestTrue(TEXT("retained failed playback can retry"), Visible(TEXT("再次播放")) && SeekVisible());
    Session.Objects[0].Workflow = TEXT("model");
    Refresh();
    TestTrue(TEXT("model cannot offer stale animation actions"), !CacheVisible() && !SeekVisible());
    Session.bConnected = false;
    Session.Phase = EMtoUSessionPhase::Ended;
    Refresh();
    TestTrue(TEXT("end clears actions and preserves copy"), !Visible(TEXT("结束预览"))
        && !SeekVisible() && Visible(TEXT("复制完整诊断")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelVisualRender, "MtoUOptIn.Editor.Panel.VisualRender",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelVisualRender::RunTest(const FString&)
{
    if (!FApp::CanEverRender() || FParse::Param(FCommandLine::Get(), TEXT("NullRHI"))
        || !FSlateApplication::IsInitialized())
    {
        AddInfo(TEXT("Panel PNG check skipped: a real rendering interface is required."));
        return true;
    }
    FString Directory;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUPanelVisualOut="), Directory) || Directory.IsEmpty())
    {
        AddError(TEXT("The panel render requires -MtoUPanelVisualOut=<scratch directory>."));
        return false;
    }
    IFileManager::Get().MakeDirectory(*Directory, true);
    const TSharedRef<FMtoUPanel::FTestState> Idle = MakeShared<FMtoUPanel::FTestState>();
    RenderPanel(*this, FMtoUPanel::CreateWidgetForTesting(Idle), FPaths::Combine(Directory, TEXT("panel-idle-420.png")));

    const TSharedRef<FMtoUPanel::FTestState> Active = MakeShared<FMtoUPanel::FTestState>();
    auto& Session = Active->Inputs.Session;
    Session.bSourceActive = Session.bConnected = true;
    Active->Cache.bConnected = true;
    Session.ListenerState = EMtoUListenerState::Listening;
    Session.Phase = EMtoUSessionPhase::Connected;
    Session.TimeControl.bConnected = true;
    Session.TimeControl.bSequenceSupported = true;
    Session.Port = 54321;
    Session.LastDiagnostic = {3, TEXT("SKELETON_MISMATCH"), TEXT("must not appear on screen"), {},
        EMtoUDiagnosticSeverity::Warning, TEXT("Visual fixture")};
    FMtoUSessionObjectSummary& Object = Session.Objects.AddDefaulted_GetRef();
    Object.ObjectId = TEXT("character");
    Object.Workflow = TEXT("animation");
    Object.ActorLabel = TEXT("MorphHeavyCharacter_WithAnUnusuallyLongNameThatMustWrap");
    Object.BindingName = TEXT("Binding_A_VeryLongBindingAssetName_WithoutAnyBreaks0123456789");
    Object.DisplayTarget = EMtoUDisplayTarget::Driver;
    FMtoULevelBindingEntry& Entry = Active->Inputs.BindingActors.Add_GetRef(ValidEntry(TEXT("预览角色")));
    Entry.StatusView.State = FText::FromString(TEXT("预览已就绪 · 已连接"));
    const FMtoUFormattedDiagnostic Error = MtoUFormatDiagnostic(Session.LastDiagnostic);
    Entry.StatusView.Summary = Error.FormatCodeAndTitle();
    Entry.StatusView.NextStep = Error.NextStep;
    Active->Metrics.Emplace();
    Active->Metrics->Parse.Add(0.0002);
    Active->Metrics->Retarget.Add(0.0008);
    Active->Metrics->Apply.Add(0.002);
    Active->Metrics->AppliedHz = 24;
    Active->Metrics->EditorFrames = 60;
    Active->Metrics->EditorFPS = 60;
    const TSharedRef<SWidget> ActivePanel = FMtoUPanel::CreateWidgetForTesting(Active);
    ActivePanel->SlatePrepass(1.0f);
    TestTrue(TEXT("connected fixture shows real-time ownership without cache actions"),
        ShownInPanel(FindText(ActivePanel, TEXT("Maya 实时")))
        && !ShownInPanel(FindText(ActivePanel, TEXT("缓存播放：")))
        && !ShownInPanel(FindButton(ActivePanel, TEXT("定位"), TEXT("MtoUCacheSeek"))));
    RenderPanel(*this, ActivePanel, FPaths::Combine(Directory, TEXT("panel-connected-diagnostic-420.png")));

    Session.TimeControl.Authority = EMtoUTimeAuthority::Cache;
    Session.LastDiagnostic = {};
    Entry.StatusView.Summary = FText::GetEmpty();
    Entry.StatusView.NextStep = FText::GetEmpty();
    Active->Metrics.Reset();
    Active->Cache.State = EMtoUCacheState::Ready;
    Active->Cache.StartFrame = -2;
    Active->Cache.EndFrame = 10;
    Active->Cache.FrameCount = 13;
    Active->Cache.Fps = 24;
    FMtoUPanel::RefreshWidgetForTesting(*ActivePanel);
    ActivePanel->SlatePrepass(1.0f);
    TestTrue(TEXT("the same panel exposes the completed cache"),
        ShownInPanel(FindButton(ActivePanel, TEXT("播放")))
        && ShownInPanel(FindButton(ActivePanel, TEXT("定位"), TEXT("MtoUCacheSeek"))));
    RenderPanel(*this, ActivePanel, FPaths::Combine(Directory, TEXT("panel-cache-ready-420.png")));

    // Exercise the same Slate instance across actual editor close and reopen.
    UAssetEditorSubsystem* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
    TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(
        CreatePackage(*(TEXT("/Temp/MtoUPanelRetry_") + FGuid::NewGuid().ToString())), TEXT("MtoUPanelRetry"), RF_Transient));
    Sequence->Initialize();
    ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(Sequence.Get()); };
    if (!TestTrue(TEXT("open temporary sequence"), Editors->OpenEditorForAsset(Sequence.Get()))) { return false; }
    auto& Time = Session.TimeControl;
    Time.bCanSwitchFromCache = true;
    Active->Cache.State = EMtoUCacheState::Paused;
    Active->Cache.bLoopEnabled = true;
    Active->Cache.CurrentSourceFrame = 2;
    Active->Cache.AppliedFrames = 5;
    Active->Cache.bHasAppliedSourceFrame = true;
    const auto CheckRetry = [&](const TCHAR* File, const TCHAR* Result, bool bOpen)
    {
        FMtoUPanel::RefreshWidgetForTesting(*ActivePanel);
        ActivePanel->SlatePrepass(1.0f);
        const auto Button = FindButton(ActivePanel, TEXT("退出缓存并开始联动"), TEXT("MtoUSequenceFollow"));
        TestTrue(TEXT("retry remains available"), Button && ShownInPanel(Button) && Button->IsEnabled());
        const auto Feedback = FindText(ActivePanel, TEXT("上次联动"));
        TestTrue(TEXT("prior result is visible"), ShownInPanel(Feedback) && Feedback->GetText().ToString().Contains(Result));
        TestTrue(TEXT("loss of pause and loop is clear when open"),
            ShownInPanel(FindText(ActivePanel, TEXT("放弃暂停位置和循环"))) == bOpen);
        TestTrue(TEXT("guide to open only when closed"),
            ShownInPanel(FindText(ActivePanel, TEXT("请先打开关卡序列"))) == !bOpen);
        RenderPanel(*this, ActivePanel, FPaths::Combine(Directory, File));
    };
    Time.bWaitingForCheck = Time.bExitPermitted = true;
    FMtoUPanel::RefreshWidgetForTesting(*ActivePanel);
    ActivePanel->SlatePrepass(1.0f);
    TestTrue(TEXT("no completed result before the disposition"),
        ShownInPanel(FindButton(ActivePanel, TEXT("取消联动请求"), TEXT("MtoUSequenceFollow")))
        && ShownInPanel(FindText(ActivePanel, TEXT("否则保留缓存")))
        && !ShownInPanel(FindText(ActivePanel, TEXT("上次联动"))));
    RenderPanel(*this, ActivePanel, FPaths::Combine(Directory, TEXT("panel-cancel-pending-420.png")));
    Time.bWaitingForCheck = Time.bExitPermitted = false;
    Time.bSwitchCancelled = true;
    CheckRetry(TEXT("panel-cancel-420.png"), TEXT("未开始联动，保留缓存"), true);
    Editors->CloseAllEditorsForAsset(Sequence.Get());
    CheckRetry(TEXT("panel-cancel-closed-420.png"), TEXT("未开始联动，保留缓存"), false);
    if (!TestTrue(TEXT("reopen temporary sequence"), Editors->OpenEditorForAsset(Sequence.Get()))) { return false; }
    CheckRetry(TEXT("panel-cancel-reopened-420.png"), TEXT("未开始联动，保留缓存"), true);
    Time.ErrorCode = TEXT("SEQUENCE_UNAVAILABLE");
    Time.Error = TEXT("Maya 未确认切换，请检查缓存状态并重试。");
    CheckRetry(TEXT("panel-timeout-420.png"), *Time.Error, true);
    TestTrue(TEXT("timeout keeps both the outcome and reason"),
        ShownInPanel(FindText(ActivePanel, TEXT("未开始联动，保留缓存"))));
    Time.bSwitchCancelled = false;
    Time.ErrorCode = TEXT("SEQUENCE_RATE_MISMATCH");
    Time.Error = TEXT("Maya 帧率 24 与序列显示帧率 30 不一致，请统一后再跟随。");
    CheckRetry(TEXT("panel-refused-420.png"), *Time.Error, true);
    Editors->CloseAllEditorsForAsset(Sequence.Get());
    CheckRetry(TEXT("panel-refused-closed-420.png"), *Time.Error, false);
    Time.ErrorCode = TEXT("SEQUENCE_UNAVAILABLE");
    Time.Error = TEXT("Maya 未确认切换，请检查缓存状态并重试。");
    CheckRetry(TEXT("panel-timeout-closed-420.png"), *Time.Error, false);

    Time.Error.Reset();
    Time.ErrorCode.Reset();
    Time.bWaitingForCheck = true;
    if (!TestTrue(TEXT("reopen for a fresh check"), Editors->OpenEditorForAsset(Sequence.Get()))) { return false; }
    FMtoUPanel::RefreshWidgetForTesting(*ActivePanel);
    ActivePanel->SlatePrepass(1.0f);
    TestTrue(TEXT("the pending retry hides the old reason and offers cancellation"),
        ShownInPanel(FindText(ActivePanel, TEXT("正在等待 Maya 确认")))
        && ShownInPanel(FindButton(ActivePanel, TEXT("取消联动请求"), TEXT("MtoUSequenceFollow")))
        && !FindText(ActivePanel, TEXT("上次联动")).IsValid());
    Time.bWaitingForCheck = false;
    Time.bSwitchCancelled = true;
    CheckRetry(TEXT("panel-retry-cancel-420.png"), TEXT("未开始联动，保留缓存"), true);
    TestTrue(TEXT("this cancellation has no stale rate, timeout or takeover"),
        !FindText(ActivePanel, TEXT("帧率")).IsValid() && !FindText(ActivePanel, TEXT("未确认切换")).IsValid()
        && !FindText(ActivePanel, TEXT("已停止跟随")).IsValid());
    Editors->CloseAllEditorsForAsset(Sequence.Get());
    Time.Authority = EMtoUTimeAuthority::Maya;
    Time.bCanSwitchFromCache = false;
    Active->Cache = FMtoUCachePlaybackView();
    if (!TestTrue(TEXT("open temporary sequence in realtime"), Editors->OpenEditorForAsset(Sequence.Get()))) { return false; }
    FMtoUPanel::RefreshWidgetForTesting(*ActivePanel);
    ActivePanel->SlatePrepass(1.0f);
    TestTrue(TEXT("cancel after clearing names the current sequence"),
        ShownInPanel(FindText(ActivePanel, TEXT("已返回实时预览")))
        && ShownInPanel(FindText(ActivePanel, TEXT("当前序列：MtoUPanelRetry")))
        && !ShownInPanel(FindText(ActivePanel, TEXT("放弃暂停位置和循环"))));
    RenderPanel(*this, ActivePanel, FPaths::Combine(Directory, TEXT("panel-cancel-realtime-420.png")));
    Editors->CloseAllEditorsForAsset(Sequence.Get());

    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    if (!TestNotNull(TEXT("preview feedback fixture world"), World)) { return false; }
    ON_SCOPE_EXIT { World->DestroyWorld(false); };
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
    if (!TestNotNull(TEXT("preview feedback fixture actor"), Actor)) { return false; }
    Session = FMtoUPanelSessionView();
    Session.bSourceActive = Session.bEverConnected = true;
    Session.Port = 54321;
    Session.Phase = EMtoUSessionPhase::Ended;
    Session.ListenerState = EMtoUListenerState::Listening;
    Session.LastEndReason = {3, TEXT("PREVIEW_REFRESH_STOPPED"), {}, {},
        EMtoUDiagnosticSeverity::Info, TEXT("Disconnect")};
    Active->Cache = FMtoUCachePlaybackView();
    Actor->SetConnectionState(EMtoUConnectionState::Disconnected, {}, Session.LastEndReason.Code);
    FMtoUPreviewReadiness Readiness;
    const auto RenderState = [&](EMtoUPreviewState State, const TCHAR* Expected, const TCHAR* File)
    {
        Readiness.State = State;
        Entry.StatusView = MtoUDiagnostics::BuildStatusView(*Actor, Readiness, Session);
        const TSharedRef<SWidget> Panel = FMtoUPanel::CreateWidgetForTesting(Active);
        Panel->SlatePrepass(1.0f);
        TestTrue(TEXT("refresh leaves listener ready without disconnected cache or end controls"),
            ShownInPanel(FindText(Panel, TEXT("正在监听端口 54321")))
            && !ShownInPanel(FindButton(Panel, TEXT("结束预览")))
            && !ShownInPanel(FindText(Panel, TEXT("捕获并上传")))
            && !ShownInPanel(FindButton(Panel, TEXT("定位"), TEXT("MtoUCacheSeek"))));
        TestTrue(TEXT("refresh result has relevant guidance"),
            Entry.StatusView.NextStep.ToString().Contains(Expected) && FindText(Panel, Expected));
        RenderPanel(*this, Panel, FPaths::Combine(Directory, File));
    };
    Readiness.Stage = EMtoUPreviewBuildStage::WeightTransfer;
    RenderState(EMtoUPreviewState::Building, TEXT("正在刷新预览"), TEXT("panel-refreshing-420.png"));
    RenderState(EMtoUPreviewState::Error, TEXT("修正输入"), TEXT("panel-refresh-failed-420.png"));
    Readiness.Stage = EMtoUPreviewBuildStage::Validation;
    RenderState(EMtoUPreviewState::Ready, TEXT("回到 Maya 点击「连接」"), TEXT("panel-refresh-ready-420.png"));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelLayoutPersistSave, "MtoUOptIn.Editor.Panel.LayoutPersistSave",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelLayoutPersistSave::RunTest(const FString&)
{
    FString IniPath, JsonPath;
    if (!GetLayoutFixtureFiles(*this, IniPath, JsonPath)) { return false; }
    const TSharedRef<FGlobalTabmanager> Tabs = FGlobalTabmanager::Get();
    const TSharedRef<FTabManager::FLayout> Layout = Tabs->PersistLayout();
    const TSharedPtr<FTabManager::FArea> Area = Layout->GetPrimaryArea().Pin();
    const FName LevelEditor(TEXT("LevelEditor"));
    const TSharedPtr<FTabManager::FStack> Dock = Area ? FindLayoutStack(Area.ToSharedRef(), LevelEditor) : nullptr;
    if (!TestTrue(TEXT("the main editor dock is present"), Dock.IsValid())) { return false; }
    if (!FindLayoutStack(Area.ToSharedRef(), FMtoUPanel::TabId))
    {
        // Give the ordinary Nomad spawner a docked slot before opening, just
        // as if the user had previously dragged the panel next to Level Editor.
        Dock->AddTab(FMtoUPanel::TabId, ETabState::ClosedTab);
        FLayoutSaveRestore::SaveToConfig(GEditorLayoutIni, Layout);
        GConfig->Flush(false, GEditorLayoutIni);
        IMainFrameModule& MainFrame = FModuleManager::LoadModuleChecked<IMainFrameModule>(TEXT("MainFrame"));
        MainFrame.RecreateDefaultMainFrame(false, false);
    }
    FMtoUPanel::OpenPanel();
    if (!TestTrue(TEXT("panel is docked with Level Editor in the main window"), IsPanelDockedWithLevelEditor(*Tabs)))
    {
        return false;
    }
    Tabs->SaveAllVisualState();
    FLayoutSaveRestore::SaveToConfig(GEditorLayoutIni, Tabs->PersistLayout());
    GConfig->Flush(false, GEditorLayoutIni);
    return CheckSavedPanelLayout(*this, IniPath, JsonPath);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelLayoutPersistVerify, "MtoUOptIn.Editor.Panel.LayoutPersistVerify",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelLayoutPersistVerify::RunTest(const FString&)
{
    FString IniPath, JsonPath;
    if (!GetLayoutFixtureFiles(*this, IniPath, JsonPath) || !CheckSavedPanelLayout(*this, IniPath, JsonPath))
    {
        return false;
    }
    const TSharedRef<FGlobalTabmanager> Tabs = FGlobalTabmanager::Get();
    return TestTrue(TEXT("editor startup restored the panel into the saved main-window dock without invoking it"),
        IsPanelDockedWithLevelEditor(*Tabs));
}

#endif
