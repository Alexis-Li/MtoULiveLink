// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoUSequenceCameras.h"
#include "MtoUSequencePreview.h"
#include "MtoUShotPackage.h"
#include "MtoULiveLinkActor.h"

#include "Animation/SkeletalMeshActor.h"
#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Components/ChildActorComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "Engine/World.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "Evaluation/MovieSceneSequenceHierarchy.h"
#include "ISequencer.h"
#include "ISequencerModule.h"
#include "LevelEditorViewport.h"
#include "LevelSequence.h"
#include "LevelSequenceSpawnRegister.h"
#include "Misc/AutomationTest.h"
#include "Misc/LevelSequenceEditorSpawnRegister.h"
#include "MovieScene.h"
#include "MovieScenePossessable.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Sections/MovieSceneBoolSection.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Sections/MovieSceneSubSection.h"
#include "SequencerSettings.h"
#include "Slate/SceneViewport.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Tracks/MovieSceneCameraCutTrack.h"
#include "Tracks/MovieSceneSpawnTrack.h"
#include "Tracks/MovieSceneSubTrack.h"
#include "Tracks/MovieSceneVisibilityTrack.h"
#include "UObject/UnrealType.h"

namespace MtoUSequence::Tests
{
constexpr auto Flags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

struct FFixture
{
    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/MtoUSequence/%s"),
        *FGuid::NewGuid().ToString(EGuidFormats::Digits)));
    TUniquePtr<FLevelEditorViewportClient> Viewport, OtherViewport;
    ULevelSequence* Root = nullptr;
    TSharedPtr<ISequencer> Sequencer;
    ACameraActor* First = nullptr;
    ACameraActor* Second = nullptr;
    UMovieSceneCameraCutSection* CutA = nullptr;
    UMovieSceneCameraCutSection* CutB = nullptr;
    AMtoULiveLinkActor* Primary = nullptr;
    AMtoULiveLinkActor* Secondary = nullptr;
    FTargets Targets;
    FString Error, Code;
    FPreview Preview{Targets, [this](const FString& Message, const FString& Reason)
    {
        Error = Message;
        Code = Reason;
        Preview.End();
    }};

    explicit FFixture(bool bTwoViewports = false)
    {
        GEngine->CreateNewWorldContext(EWorldType::EditorPreview).SetCurrentWorld(World);
        // Real editor viewport clients in an isolated world, without a window or GPU.
        const auto CreateViewport = [this]()
        {
            auto Client = MakeUnique<FLevelEditorViewportClient>(nullptr);
            Client->RemoveReferenceToWorldContext(GEditor->GetEditorWorldContext());
            Client->SetReferenceToWorldContext(GEngine->GetWorldContextFromWorldChecked(World));
            Client->VisibilityDelegate.BindLambda([] { return true; });
            Client->SetViewportType(LVT_Perspective);
            Client->SetAllowCinematicControl(true);
            return Client;
        };
        Viewport = CreateViewport();
        if (bTwoViewports)
        {
            OtherViewport = CreateViewport();
        }
        Root = MakeSequence(TEXT("Root"), -2000, 6000);
        First = World->SpawnActor<ACameraActor>();
        Second = World->SpawnActor<ACameraActor>(FVector(120, 50, 80), FRotator::ZeroRotator);
        Primary = World->SpawnActor<AMtoULiveLinkActor>();
        Secondary = World->SpawnActor<AMtoULiveLinkActor>();
        CutA = AddCut(*Root, *First, -2000, 2000);
        CutB = AddCut(*Root, *Second, 2000, 6000);
    }

    ~FFixture()
    {
        Preview.End();
        Close();
        for (auto* Client : {&OtherViewport, &Viewport})
        {
            if (*Client)
            {
                (*Client)->RemoveReferenceToWorldContext(GEngine->GetWorldContextFromWorldChecked(World));
                (*Client)->SetReferenceToWorldContext(GEditor->GetEditorWorldContext());
                Client->Reset();
            }
        }
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
    }

    ULevelSequence* MakeSequence(FName Name, int32 Start, int32 End)
    {
        auto* Sequence = NewObject<ULevelSequence>(Package, Name);
        Sequence->Initialize();
        auto* Movie = Sequence->GetMovieScene();
        Movie->SetTickResolutionDirectly(FFrameRate(24000, 1));
        Movie->SetDisplayRate(FFrameRate(24, 1));
        Movie->SetPlaybackRange(TRange<FFrameNumber>(Start, End));
        return Sequence;
    }

    FGuid Bind(ULevelSequence& Sequence, AActor& Actor)
    {
        const auto Guid = Sequence.GetMovieScene()->AddPossessable(Actor.GetName(), Actor.GetClass());
        Sequence.BindPossessableObject(Guid, Actor, World);
        return Guid;
    }

    UMovieSceneCameraCutSection* AddCut(ULevelSequence& Sequence, ACameraActor& Actor, int32 Start, int32 End)
    {
        auto* Movie = Sequence.GetMovieScene();
        auto* Track = Cast<UMovieSceneCameraCutTrack>(Movie->GetCameraCutTrack());
        if (!Track)
        {
            Track = CastChecked<UMovieSceneCameraCutTrack>(Movie->AddCameraCutTrack(
                UMovieSceneCameraCutTrack::StaticClass()));
        }
        auto* Cut = CastChecked<UMovieSceneCameraCutSection>(Track->CreateNewSection());
        Cut->SetCameraGuid(Bind(Sequence, Actor));
        Cut->SetRange(TRange<FFrameNumber>(Start, End));
        Track->AddSection(*Cut);
        return Cut;
    }

    UMovieScene3DTransformSection* AddMotion(ULevelSequence& Sequence, FGuid Binding)
    {
        auto* Track = Sequence.GetMovieScene()->AddTrack<UMovieScene3DTransformTrack>(Binding);
        auto* Section = CastChecked<UMovieScene3DTransformSection>(Track->CreateNewSection());
        Section->SetRange(TRange<FFrameNumber>::All());
        auto* X = Section->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
        X->AddLinearKey(0, 20.0);
        X->AddLinearKey(1000, 45.0);
        X->AddLinearKey(2000, 80.0);
        Track->AddSection(*Section);
        return Section;
    }

    void Open()
    {
        FSequencerInitParams Init;
        Init.RootSequence = Root;
        Init.PlaybackContext.BindLambda([this]() -> UObject* { return World; });
        Init.ViewParams.UniqueName = TEXT("MtoUSequenceFollowTests");
        const auto Register = MakeShared<FLevelSequenceEditorSpawnRegister>();
        Init.SpawnRegister = Register;
        Sequencer = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer")).CreateSequencer(Init);
        Register->SetSequencer(Sequencer.ToSharedRef());
        Sequencer->SetPerspectiveViewportCameraCutEnabled(false);
        Sequencer->SetGlobalTime(FFrameTime(0), false);
        Sequencer->ForceEvaluate();
    }

    void Close()
    {
        if (Sequencer)
        {
            Sequencer->Close();
            Sequencer.Reset();
        }
    }

    bool Begin(double Fps = 24.0, bool bCheckOnly = false)
    {
        Error.Reset();
        Code.Reset();
        return Preview.Begin(*Sequencer, *World, {Primary, Secondary}, Fps, Error, Code, bCheckOnly);
    }

    bool Follow(double Frame, double Fps = 24.0)
    {
        return Preview.FollowFrame(Sequencer.Get(), Frame, Fps, Error, Code);
    }

    /** Run only the newly registered world extension, with the engine's actual view object. */
    enum class EView { Level, OtherLevel, Capture, Thumbnail };
    TSet<FPrimitiveComponentId> Exclusions(const TArray<FSceneViewExtensionRef>& Baseline, EView Kind = EView::Level)
    {
        auto* Client = Kind == EView::OtherLevel ? OtherViewport.Get() : Viewport.Get();
        FSceneViewport LevelTarget(Client, nullptr);
        TGuardValue<FViewport*> ActiveTarget(Client->Viewport, &LevelTarget);
        struct FThumbnailTarget final : FRenderTarget
        {
            FIntPoint GetSizeXY() const override { return FIntPoint(128, 128); }
        } Thumbnail;
        const bool bThumbnail = Kind == EView::Thumbnail;
        const FSceneViewExtensionContext Context = bThumbnail
            ? FSceneViewExtensionContext(World->Scene) : FSceneViewExtensionContext(&LevelTarget);
        FRenderTarget* Target = bThumbnail ? static_cast<FRenderTarget*>(&Thumbnail) : &LevelTarget;
        FSceneViewFamilyContext Family(FSceneViewFamily::ConstructionValues(
            Target, World->Scene, FEngineShowFlags(bThumbnail ? ESFIM_Game : ESFIM_Editor)).SetTime(FGameTime()));
        FSceneViewInitOptions Options;
        Options.ViewFamily = &Family;
        Options.SetViewRectangle(FIntRect(0, 0, 128, 128));
        Options.ViewRotationMatrix = FMatrix::Identity;
        Options.ProjectionMatrix = FReversedZPerspectiveMatrix(0.6f, 1.0f, 1.0f, 1.0f);
        Options.bIsSceneCapture = Kind == EView::Capture;
        FSceneView View(Options);
        for (const auto& Extension : GEngine->ViewExtensions->GatherActiveExtensions(Context))
        {
            if (!Baseline.Contains(Extension))
            {
                Extension->SetupView(Family, View);
            }
        }
        return View.HiddenPrimitives;
    }
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPreviewOwnership, "MtoULiveLink.Editor.Sequence.Ownership", Flags)
bool FPreviewOwnership::RunTest(const FString&)
{
    FFixture F;
    auto* Character = F.World->SpawnActor<ASkeletalMeshActor>();
    auto* Other = F.World->SpawnActor<ASkeletalMeshActor>();
    auto* Extra = NewObject<USkeletalMeshComponent>(Character);
    Extra->RegisterComponent();
    F.Open();
    const auto OriginalExtensions = GEngine->ViewExtensions->GatherActiveExtensions(FSceneViewExtensionContext(F.World->Scene));
    auto& Editor = *F.Sequencer;
    const bool bDirtyLevel = F.World->GetPackage()->IsDirty();
    F.Package->SetDirtyFlag(false);
    const auto CharacterId = Character->GetSkeletalMeshComponent()->GetPrimitiveSceneId();
    const auto ExtraId = Extra->GetPrimitiveSceneId();
    const auto OtherId = Other->GetSkeletalMeshComponent()->GetPrimitiveSceneId();
    TestFalse(TEXT("cannot replace a Binding"), F.Targets.Set(*F.Primary, &Editor, FTarget::ForLevel(*F.Secondary), F.Error));
    TestFalse(TEXT("camera is not a character"), F.Targets.Set(*F.Primary, &Editor, FTarget::ForLevel(*F.First), F.Error));
    TestTrue(TEXT("secondary can be the only replacement"), F.Targets.Set(*F.Secondary, &Editor, FTarget::ForLevel(*Character), F.Error));
    TestFalse(TEXT("one original cannot be assigned twice"), F.Targets.Set(*F.Primary, &Editor, FTarget::ForLevel(*Character), F.Error));
    TestFalse(TEXT("preflight rejects the wrong rate"), F.Begin(23.976, true));
    TestFalse(TEXT("24 does not match 23.976"), F.Begin(23.976));
    TestEqual(TEXT("rate reason"), F.Code, FString(TEXT("SEQUENCE_RATE_MISMATCH")));
    TestFalse(TEXT("mismatch borrows nothing"), Editor.IsPerspectiveViewportCameraCutEnabled() || F.Preview.Active());
    F.Viewport->SetAllowCinematicControl(false);
    TestFalse(TEXT("a usable perspective viewport is required"), F.Begin());
    F.Viewport->SetAllowCinematicControl(true);
    F.Viewport->SetActorLock(Other);

    const auto BeforeCheck = Editor.GetGlobalTime();
    TestTrue(TEXT("preflight resolves targets without moving time, locking the camera or hiding actors"),
        F.Begin(24.0, true) && !F.Preview.Active() && !Editor.IsPerspectiveViewportCameraCutEnabled()
        && Editor.GetGlobalTime().Time == BeforeCheck.Time && F.Viewport->GetActorLock().GetLockedActor() == Other);
    if (!TestTrue(TEXT("begin in realtime"), F.Begin()))
    {
        AddError(F.Error);
        return false;
    }
    for (double Frame : {-1.25, 1.0, 2.0, 4.25, 1.0, 1.0})
    {
        if (!TestTrue(TEXT("a displayed frame evaluates once"), F.Follow(Frame)))
        {
            AddError(F.Error);
            return false;
        }
        TestTrue(TEXT("direct root frame, including negative and fractional positions"),
            FMath::IsNearlyEqual(Editor.GetGlobalTime().ConvertTo(Editor.GetRootDisplayRate()).AsDecimal(), Frame, 0.0001));
        ACameraActor* Camera = Frame < 2 ? F.First : F.Second;
        TestTrue(TEXT("camera cut and level viewport agree on that update"),
            F.Preview.GetView().Camera == Camera->GetCameraComponent() && F.Preview.GetView().bCameraLocked
            && F.Viewport->GetCinematicActorLock().GetLockedActor() == Camera);
    }
    const auto Hidden = F.Exclusions(OriginalExtensions);
    TestTrue(TEXT("all parts of the chosen original are excluded from the level view"),
        Hidden.Contains(CharacterId) && Hidden.Contains(ExtraId) && !Hidden.Contains(OtherId));
    TestTrue(TEXT("scene captures do not participate"),
        F.Exclusions(OriginalExtensions, FFixture::EView::Capture).IsEmpty());
    const uint64 BeforeThumbnail = F.Preview.GetView().FilteredViews;
    TestTrue(TEXT("a normal view for a Sequencer thumbnail in the same world retains the actor"),
        F.Exclusions(OriginalExtensions, FFixture::EView::Thumbnail).IsEmpty());
    TestEqual(TEXT("thumbnail drawing does not count as a filtered level view"),
        F.Preview.GetView().FilteredViews, BeforeThumbnail);
    TestFalse(TEXT("editor visibility is untouched"), Character->IsTemporarilyHiddenInEditor() || Character->IsHidden());
    Editor.ForceEvaluate();
    TestTrue(TEXT("same-time notifications are not scrubbing"), F.Preview.Active());
    Editor.SetGlobalTime(FFrameTime(3000));
    TestFalse(TEXT("direct user seek immediately releases"), F.Preview.Active());
    TestEqual(TEXT("seek reason"), F.Code, FString(TEXT("SEQUENCE_USER_CONTROL")));
    TestTrue(TEXT("the user's frame is left alone"), Editor.GetGlobalTime().Time == FFrameTime(3000));
    TestTrue(TEXT("manual lock restored"), F.Viewport->GetActorLock().GetLockedActor() == Other);
    TestFalse(TEXT("our camera lock is released"), Editor.IsPerspectiveViewportCameraCutEnabled());
    TestTrue(TEXT("no hidden primitives after release"), F.Exclusions(OriginalExtensions).IsEmpty());
    TestTrue(TEXT("restart without reconnecting"), F.Begin() && F.Follow(2.0));
    Editor.OnBeginScrubbing();
    TestFalse(TEXT("begin scrubbing releases before a new time arrives"), F.Preview.Active());
    Editor.OnEndScrubbing();
    Editor.SetPlaybackStatus(EMovieScenePlayerStatus::Stopped);
    TestTrue(TEXT("start before native playback"), F.Begin() && F.Follow(1.0));
    Editor.OnPlay(false);
    TestFalse(TEXT("play button releases immediately"), F.Preview.Active());
    TestTrue(TEXT("the user keeps playing"), Editor.GetPlaybackStatus() == EMovieScenePlayerStatus::Playing);
    Editor.SetPlaybackStatus(EMovieScenePlayerStatus::Stopped);
    F.Viewport->SetActorLock(nullptr);
    Editor.SetPerspectiveViewportCameraCutEnabled(true);
    Editor.ForceEvaluate();
    TestTrue(TEXT("start with existing camera lock"), F.Begin() && F.Follow(3.0));
    F.Preview.End();
    F.Preview.End();
    TestTrue(TEXT("an existing camera lock survives repeated cleanup"),
        Editor.IsPerspectiveViewportCameraCutEnabled() && F.Viewport->GetCinematicActorLock().GetLockedActor() == F.Second);
    Editor.SetPerspectiveViewportCameraCutEnabled(false);
    Editor.ForceEvaluate();

    TestTrue(TEXT("restart before unavailable cut"), F.Begin() && F.Follow(1.0));
    TestFalse(TEXT("no active cut fails instead of returning the previous camera"), F.Follow(8.0));
    TestEqual(TEXT("cut gap reason"), F.Code, FString(TEXT("SEQUENCE_EVALUATION_FAILED")));
    F.Preview.End();
    TestTrue(TEXT("restart after cut gap"), F.Begin() && F.Follow(2.0));
    const auto BeforeInvalid = Editor.GetGlobalTime();
    TestFalse(TEXT("reject unrepresentable tick"), F.Follow(1.e10));
    TestTrue(TEXT("failed conversion does not move time"), BeforeInvalid.Time == Editor.GetGlobalTime().Time);
    TestFalse(TEXT("Maya rate change is rejected"), F.Follow(3.0, 30.0));
    F.Preview.End();
    TestTrue(TEXT("restart before viewport disappears"), F.Begin() && F.Follow(1.0));
    F.Viewport->VisibilityDelegate.BindLambda([] { return false; });
    F.Preview.Check(&Editor);
    TestFalse(TEXT("loss of the viewport stops without another Maya frame"), F.Preview.Active());
    F.Viewport->VisibilityDelegate.BindLambda([] { return true; });
    TestTrue(TEXT("restart before closing editor"), F.Begin() && F.Follow(1.0));
    F.Close();
    TestFalse(TEXT("sequence close releases"), F.Preview.Active());
    TestTrue(TEXT("closing releases the view filter"), F.Exclusions(OriginalExtensions).IsEmpty());
    TestFalse(TEXT("does not mark sequence dirty"), F.Package->IsDirty());
    TestEqual(TEXT("level dirty flag is preserved"), F.World->GetPackage()->IsDirty(), bDirtyLevel);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FViewportTakeover, "MtoULiveLink.Editor.Sequence.ViewportTakeover", Flags)
bool FViewportTakeover::RunTest(const FString&)
{
    FFixture F(true);
    auto* Manual = F.World->SpawnActor<ACameraActor>();
    F.AddMotion(*F.Root, F.Bind(*F.Root, *Manual));
    F.Open();
    auto* Original = F.World->SpawnActor<ASkeletalMeshActor>();
    const auto CharacterId = Original->GetSkeletalMeshComponent()->GetPrimitiveSceneId();
    const auto OriginalExtensions = GEngine->ViewExtensions->GatherActiveExtensions(FSceneViewExtensionContext(F.World->Scene));
    TestTrue(TEXT("choose one character for both views"),
        F.Targets.Set(*F.Primary, F.Sequencer.Get(), FTarget::ForLevel(*Original), F.Error));
    F.OtherViewport->SetActorLock(F.First);
    F.OtherViewport->bLockedCameraView = true;
    if (!TestTrue(TEXT("start following camera B in both viewports"), F.Begin() && F.Follow(3.0)))
    {
        AddError(F.Error);
        return false;
    }
    for (auto* Client : {F.Viewport.Get(), F.OtherViewport.Get()})
    {
        TestTrue(TEXT("the cut temporarily replaces the manual lock"),
            Client->GetCinematicActorLock().GetLockedActor() == F.Second && !Client->GetActorLock().HasValidLockedActor());
    }

    TestTrue(TEXT("both registered level viewports exclude the selected character"),
        F.Exclusions(OriginalExtensions).Contains(CharacterId)
        && F.Exclusions(OriginalExtensions, FFixture::EView::OtherLevel).Contains(CharacterId));

    // LockCameraBinding on a transform track changes the global cut preference but
    // releases the cinematic lock on the active viewport only, without seeking.
    F.Sequencer->SetPerspectiveViewportCameraCutEnabled(false);
    F.Viewport->SetCinematicActorLock(nullptr);
    F.Viewport->SetActorLock(Manual);
    F.Viewport->bLockedCameraView = true;
    F.Viewport->UpdateViewForLockedActor();
    F.Viewport->Invalidate();
    TestTrue(TEXT("the other viewport still has our cut before cleanup"),
        F.OtherViewport->GetCinematicActorLock().GetLockedActor() == F.Second);
    F.Preview.Check(F.Sequencer.Get());
    TestTrue(TEXT("the idle preview stops when the user takes over a viewport"),
        !F.Preview.Active() && F.Code == TEXT("SEQUENCE_USER_CONTROL"));
    TestTrue(TEXT("the new manual lock on C survives"),
        F.Viewport->GetActorLock().GetLockedActor() == Manual && !F.Viewport->IsLockedToCinematic()
        && F.Viewport->bLockedCameraView);
    TestTrue(TEXT("the other viewport returns to its original lock on A"),
        !F.OtherViewport->IsLockedToCinematic() && F.OtherViewport->GetActorLock().GetLockedActor() == F.First
        && F.OtherViewport->bLockedCameraView);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FViewportPilot, "MtoULiveLink.Editor.Sequence.ViewportPilot", Flags)
bool FViewportPilot::RunTest(const FString&)
{
    FFixture F(true);
    auto* Manual = F.World->SpawnActor<ACameraActor>(FVector(250, 40, 20), FRotator::ZeroRotator);
    F.Open();
    auto& Editor = *F.Sequencer;
    F.Viewport->SetActorLock(F.First);
    F.OtherViewport->SetActorLock(F.First);
    for (const bool bIdle : {false, true})
    {
        if (!TestTrue(TEXT("start on B with both original locks temporarily cleared"),
            F.Begin() && F.Follow(3.0) && !F.Viewport->GetActorLock().HasValidLockedActor()
            && !F.OtherViewport->GetActorLock().HasValidLockedActor()))
        {
            AddError(F.Error);
            return false;
        }
        // PilotLevelActor sets only the manual lock. Cinematic B still takes precedence.
        F.Viewport->SetActorLock(Manual);
        TestTrue(TEXT("Pilot leaves B and the camera cut switch in place"),
            Editor.IsPerspectiveViewportCameraCutEnabled() && F.Viewport->GetCinematicActorLock().GetLockedActor() == F.Second
            && !F.Viewport->GetActiveActorLock().IsValid());
        if (bIdle)
        {
            F.Preview.Check(&Editor);
            TestFalse(TEXT("Pilot stops follow even without a new Maya frame"), F.Preview.Active());
        }
        else
        {
            TestFalse(TEXT("Pilot stops the next Maya sample before native cuts can clear C"), F.Follow(1.0));
        }
        TestEqual(TEXT("Pilot is a user takeover"), F.Code, FString(TEXT("SEQUENCE_USER_CONTROL")));
        F.Preview.End();
        TestTrue(TEXT("no seek or borrowed lock after Pilot"),
            Editor.GetGlobalTime().Time == FFrameTime(3000) && !Editor.IsPerspectiveViewportCameraCutEnabled());
        TestTrue(TEXT("the selected camera C drives the viewport after release"),
            F.Viewport->GetActiveActorLock().Get() == Manual && F.Viewport->bLockedCameraView
            && F.Viewport->GetViewLocation().Equals(Manual->GetActorLocation()));
        TestTrue(TEXT("the untouched viewport recovers its original lock"),
            F.OtherViewport->GetActiveActorLock().Get() == F.First);
    }

    F.OtherViewport->SetAllowCinematicControl(false);
    F.OtherViewport->SetActorLock(Manual);
    F.OtherViewport->bLockedCameraView = true;
    TestTrue(TEXT("a non-participating viewport can stay piloted while following"), F.Begin() && F.Follow(3.0));
    F.OtherViewport->SetAllowCinematicControl(true);
    TestFalse(TEXT("enabling cuts on a piloted viewport cannot sacrifice its lock"), F.Follow(1.0));
    TestEqual(TEXT("newly participating manual lock is a takeover"), F.Code, FString(TEXT("SEQUENCE_USER_CONTROL")));
    F.Preview.End();
    TestTrue(TEXT("the second viewport keeps the pilot and the user's cinema preference"),
        F.OtherViewport->GetActiveActorLock().Get() == Manual && F.OtherViewport->bLockedCameraView
        && F.OtherViewport->AllowsCinematicControl() && Editor.GetGlobalTime().Time == FFrameTime(3000));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSubSequenceIsolation, "MtoULiveLink.Editor.Sequence.SubSequenceIsolation", Flags)
bool FSubSequenceIsolation::RunTest(const FString&)
{
    FFixture F;
    auto* Marker = F.World->SpawnActor<ACameraActor>();
    F.AddMotion(*F.Root, F.Bind(*F.Root, *Marker));
    auto* Child = F.MakeSequence(TEXT("IsolatedShot"), 0, 2000);
    auto* Shot = F.World->SpawnActor<ACameraActor>();
    F.CutA->SetRange(TRange<FFrameNumber>(-2000, 0));
    F.AddCut(*Child, *Shot, 0, 2000);
    auto* Section = F.Root->GetMovieScene()->AddTrack<UMovieSceneSubTrack>()->AddSequence(Child, FFrameNumber(0), 2000);
    F.Open();
    auto& Editor = *F.Sequencer;
    auto* Settings = Editor.GetSequencerSettings();
    const bool bOriginal = Settings->ShouldEvaluateSubSequencesInIsolation();
    Settings->SetEvaluateSubSequencesInIsolation(true);
    TestTrue(TEXT("the isolation preference alone is harmless at root"), F.Begin() && F.Follow(0.0));
    F.Preview.End();
    Editor.FocusSequenceInstance(*Section);
    Editor.SetGlobalTime(FFrameTime(1000), false);
    Editor.ForceEvaluate();
    TestTrue(TEXT("native isolation still evaluates a camera but skips the root motion"),
        Editor.GetFocusedMovieSceneSequence() == Child && Editor.GetLastEvaluatedCameraCut().Get() == Shot->GetCameraComponent()
        && !FMath::IsNearlyEqual(Marker->GetActorLocation().X, 45.0));
    TestFalse(TEXT("the isolated shot cannot be reported as a followed root frame"), F.Begin() && F.Follow(1.0));
    TestTrue(TEXT("refuse before borrowing any controls and explain isolation"),
        !F.Preview.Active() && !Editor.IsPerspectiveViewportCameraCutEnabled()
        && F.Code == TEXT("SEQUENCE_UNAVAILABLE") && F.Error.Contains(TEXT("隔离")));
    F.Preview.End();
    TestTrue(TEXT("refusal leaves the user's isolation setting enabled"), Settings->ShouldEvaluateSubSequencesInIsolation());
    Settings->SetEvaluateSubSequencesInIsolation(false);
    TestTrue(TEXT("ordinary child focus follows the whole root at the displayed frame"),
        F.Begin() && F.Follow(1.0) && F.Preview.GetView().Camera == Shot->GetCameraComponent()
        && FMath::IsNearlyEqual(Marker->GetActorLocation().X, 45.0));
    Settings->SetEvaluateSubSequencesInIsolation(true);
    F.Preview.Check(&Editor);
    TestTrue(TEXT("switching to isolation while idle releases follow and explains why"),
        !F.Preview.Active() && !Editor.IsPerspectiveViewportCameraCutEnabled()
        && F.Code == TEXT("SEQUENCE_UNAVAILABLE") && F.Error.Contains(TEXT("隔离")));
    TestTrue(TEXT("stopping leaves the isolated shot selected"),
        Settings->ShouldEvaluateSubSequencesInIsolation() && Editor.GetFocusedMovieSceneSequence() == Child);
    F.Preview.End();
    Settings->SetEvaluateSubSequencesInIsolation(bOriginal);
    TestEqual(TEXT("restore the fixture's Sequencer preference"), Settings->ShouldEvaluateSubSequencesInIsolation(), bOriginal);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FReplacementTargets, "MtoULiveLink.Editor.Sequence.Replacements", Flags)
bool FReplacementTargets::RunTest(const FString&)
{
    FFixture F;
    ULevelSequence* Child = F.MakeSequence(TEXT("ActorSequence"), 0, 4000);
    auto* Movie = Child->GetMovieScene();
    auto* Template = F.World->SpawnActor<ASkeletalMeshActor>();
    const FGuid Original = Movie->AddSpawnable(TEXT("Original"), *Template);
    auto* Spawn = Movie->AddTrack<UMovieSceneSpawnTrack>(Original);
    auto* Visibility = Movie->AddTrack<UMovieSceneVisibilityTrack>(Original);
    Visibility->SetPropertyNameAndPath(TEXT("bHidden"), TEXT("bHidden"));
    const auto Keys = [](UMovieSceneTrack& Track, int32 Off, int32 On)
    {
        auto* Section = CastChecked<UMovieSceneBoolSection>(Track.CreateNewSection());
        Section->SetRange(TRange<FFrameNumber>::All());
        Section->GetChannel().AddKeys({FFrameNumber(0), FFrameNumber(Off), FFrameNumber(On)}, {true, false, true});
        Track.AddSection(*Section);
    };
    Keys(*Spawn, 2000, 3000);
    Keys(*Visibility, 1000, 3000);
    auto* Track = F.Root->GetMovieScene()->AddTrack<UMovieSceneSubTrack>();
    Track->AddSequence(Child, FFrameNumber(0), 4000);
    Track->AddSequence(Child, FFrameNumber(4000), 4000);
    F.Root->GetMovieScene()->SetPlaybackRange(0, 8000);
    F.CutB->SetRange(TRange<FFrameNumber>(2000, 8000));
    auto* Placed = F.World->SpawnActor<ASkeletalMeshActor>();
    const FGuid PlacedBinding = F.Bind(*F.Root, *Placed);
    auto* Other = F.World->SpawnActor<ASkeletalMeshActor>();
    const FGuid Ambiguous = F.Bind(*F.Root, *Other);
    F.Root->BindPossessableObject(Ambiguous, *Placed, F.World);
    F.Open();

    auto& Editor = *F.Sequencer;
    const auto* Hierarchy = Editor.GetEvaluationTemplate().GetHierarchy();
    if (!TestNotNull(TEXT("compiled sub-sequence hierarchy"), Hierarchy))
    {
        return false;
    }
    FMovieSceneSequenceID First, Second;
    for (const auto& Row : Hierarchy->AllSubSequenceData())
    {
        if (Row.Value.GetLoadedSequence() == Child)
        {
            (Row.Value.RootToSequenceTransform.TransformTime(FFrameTime(0)) == FFrameTime(0) ? First : Second) = Row.Key;
        }
    }
    if (!TestTrue(TEXT("one sequence asset is used twice"), First.IsValid() && Second.IsValid() && First != Second))
    {
        return false;
    }
    const FTarget FirstRole = FTarget::ForSequence(Editor, First, Original);
    const FTarget SecondRole = FTarget::ForSequence(Editor, Second, Original);
    TestTrue(TEXT("a class default without a world has no replacement candidates"),
        F.Targets.Candidates(*GetMutableDefault<AMtoULiveLinkActor>(), &Editor).IsEmpty());
    AActor* WrongWorld = nullptr;
    TestFalse(TEXT("a not-yet-spawned character still belongs to its playback world"),
        SecondRole.Resolve(&Editor, *GEditor->GetEditorWorldContext().World(), WrongWorld));
    const auto Options = F.Targets.Candidates(*F.Primary, &Editor);
    TestTrue(TEXT("picker finds the current and not-yet-spawned instances separately"),
        Options.ContainsByPredicate([&](const FTarget& Item) { return Item.SameChoice(FirstRole); })
        && Options.ContainsByPredicate([&](const FTarget& Item) { return Item.SameChoice(SecondRole); }));
    TestFalse(TEXT("a multi-object binding is ambiguous"), F.Targets.Set(*F.Primary, &Editor,
        FTarget::ForSequence(Editor, MovieSceneSequenceID::Root, Ambiguous), F.Error));
    TestFalse(TEXT("invented instance is rejected"), F.Targets.Set(*F.Primary, &Editor,
        FTarget::ForSequence(Editor, FMovieSceneSequenceID(), Original), F.Error));
    TestTrue(TEXT("level target can be selected through its sequence binding"), F.Targets.Set(*F.Primary, &Editor,
        FTarget::ForSequence(Editor, MovieSceneSequenceID::Root, PlacedBinding), F.Error));
    TestFalse(TEXT("level and binding aliases count as the same actor"), F.Targets.Set(*F.Secondary, &Editor,
        FTarget::ForLevel(*Placed), F.Error));
    TestTrue(TEXT("replace one instance"), F.Targets.Set(*F.Primary, &Editor, FirstRole, F.Error));
    TestTrue(TEXT("replace a different level actor for secondary"), F.Targets.Set(*F.Secondary, &Editor,
        FTarget::ForLevel(*Placed), F.Error));
    const uint64 Revision = F.Targets.GetRevision();
    const auto ViewExtensions = GEngine->ViewExtensions->GatherActiveExtensions(FSceneViewExtensionContext(F.World->Scene));
    const auto PlacedId = Placed->GetSkeletalMeshComponent()->GetPrimitiveSceneId();
    const auto OtherId = Other->GetSkeletalMeshComponent()->GetPrimitiveSceneId();
    F.Package->SetDirtyFlag(false);
    const auto Before = Visibility->GetSignature();
    if (!TestTrue(TEXT("start with two replacements"), F.Begin()))
    {
        AddError(F.Error);
        return false;
    }
    TWeakObjectPtr<AActor> FirstLife;
    for (int32 Frame : {0, 1, 2, 3, 4, 5, 0})
    {
        if (!TestTrue(TEXT("moving through spawn and visibility channels is valid"), F.Follow(Frame)))
        {
            AddError(F.Error);
            return false;
        }
        const auto View = F.Preview.GetView();
        const auto Hidden = F.Exclusions(ViewExtensions);
        TestTrue(TEXT("only the selected level actor is excluded each frame"),
            Hidden.Contains(PlacedId) && !Hidden.Contains(OtherId));
        TestEqual(TEXT("a different instance is not hidden, nor is an absent spawn"),
            View.HiddenActors.Num(), (Frame < 4 && Frame != 2) ? 2 : 1);
        AActor* Bound = nullptr;
        const bool bResolved = (Frame < 4 ? FirstRole : SecondRole).Resolve(&Editor, *F.World, Bound);
        TestTrue(TEXT("an inactive spawn binding retains its identity"), bResolved);
        if (Frame == 2)
        {
            TestNull(TEXT("spawn track removed this instance"), Bound);
        }
        else if (TestNotNull(TEXT("named sequence character is alive"), Bound))
        {
            const bool bAuthoredHidden = (Frame % 4) == 1;
            TestEqual(TEXT("the authored visibility channel still controls the actor"), Bound->IsHidden(), bAuthoredHidden);
            TestEqual(TEXT("editor visibility follows the same channel"), Bound->IsTemporarilyHiddenInEditor(), bAuthoredHidden);
            auto* Skin = Bound->FindComponentByClass<USkeletalMeshComponent>();
            TestTrue(TEXT("only the requested hierarchy instance is filtered"),
                Skin && Hidden.Contains(Skin->GetPrimitiveSceneId()) == (Frame < 4));
            if (Frame == 0) { FirstLife = Bound; }
            if (Frame == 3) { TestTrue(TEXT("new actor is resolved after respawning"), FirstLife.Get() != Bound); }
        }
        TestEqual(TEXT("time and spawn do not change selection"), F.Targets.GetRevision(), Revision);
        TestTrue(TEXT("visibility track is left enabled"), !Visibility->IsLocalEvalDisabled() && !Spawn->IsLocalEvalDisabled());
    }
    TestEqual(TEXT("visibility section was not edited"), Visibility->GetSignature(), Before);
    TestFalse(TEXT("neither sequence acquired unsaved changes"), F.Package->IsDirty());
    F.Targets.Clear(*F.Primary);
    F.Preview.Check(&Editor);
    TestFalse(TEXT("changing a replacement ends the current follow"), F.Preview.Active());
    TestTrue(TEXT("selected originals return"), F.Exclusions(ViewExtensions).IsEmpty());
    TestTrue(TEXT("restart with just the level target"), F.Begin() && F.Follow(0));
    F.World->DestroyActor(Placed);
    F.Preview.Check(&Editor);
    TestTrue(TEXT("deletion of a level character releases the view"),
        !F.Preview.Active() && F.Code == TEXT("SEQUENCE_TARGET_INVALID"));
    F.Targets.Clear(*F.Secondary);
    TestTrue(TEXT("restore the authored spawn selection"), F.Targets.Set(*F.Primary, &Editor, FirstRole, F.Error));
    TestTrue(TEXT("can begin again"), F.Begin() && F.Follow(0));
    Movie->RemoveSpawnable(Original);
    F.Preview.Check(&Editor);
    TestTrue(TEXT("loss of the authored binding is not an inactive spawn"),
        !F.Preview.Active() && F.Code == TEXT("SEQUENCE_TARGET_INVALID"));
    F.Targets.Clear(*F.Primary);
    TestTrue(TEXT("both replacements are optional"), F.Begin() && F.Follow(0));
    F.World->DestroyActor(F.Secondary);
    F.Preview.Check(&Editor);
    TestTrue(TEXT("deleting a session Binding ends the preview"),
        !F.Preview.Active() && F.Exclusions(ViewExtensions).IsEmpty());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSpawnedChildMesh, "MtoULiveLink.Editor.Sequence.SpawnedChildMesh", Flags)
bool FSpawnedChildMesh::RunTest(const FString&)
{
    FFixture F;
    auto* Movie = F.Root->GetMovieScene();
    auto* Template = NewObject<AActor>(Movie);
    auto* Part = NewObject<UChildActorComponent>(Template);
    Template->AddInstanceComponent(Part);
    Template->SetRootComponent(Part);
    Part->SetChildActorClass(ASkeletalMeshActor::StaticClass());
    const FGuid Id = Movie->AddSpawnable(TEXT("Child mesh only"), *Template);
    auto* Spawn = Movie->AddTrack<UMovieSceneSpawnTrack>(Id);
    auto* Section = CastChecked<UMovieSceneBoolSection>(Spawn->CreateNewSection());
    Section->SetRange(TRange<FFrameNumber>::All());
    Section->GetChannel().AddKeys({FFrameNumber(0), FFrameNumber(1000), FFrameNumber(2000)}, {true, false, true});
    Spawn->AddSection(*Section);
    F.Open();
    const auto Role = FTarget::ForSequence(*F.Sequencer, MovieSceneSequenceID::Root, Id);
    const auto Extensions = GEngine->ViewExtensions->GatherActiveExtensions(FSceneViewExtensionContext(F.World->Scene));
    F.Package->SetDirtyFlag(false);
    if (!TestTrue(TEXT("select the spawned parent whose mesh belongs to a child actor"),
        F.Targets.Set(*F.Primary, F.Sequencer.Get(), Role, F.Error) && F.Begin()))
    {
        AddError(F.Error);
        return false;
    }
    for (int32 Frame : {0, 1, 2})
    {
        AActor* Parent = nullptr;
        if (!TestTrue(TEXT("retain the character across the spawn gap"),
            F.Follow(Frame) && Role.Resolve(F.Sequencer.Get(), *F.World, Parent)))
        {
            AddError(F.Error);
            return false;
        }
        const auto Hidden = F.Exclusions(Extensions);
        if (Frame == 1)
        {
            TestTrue(TEXT("no instance or hidden mesh at the gap"), !Parent && Hidden.IsEmpty());
            continue;
        }
        const auto* Child = Parent ? Parent->FindComponentByClass<UChildActorComponent>() : nullptr;
        const auto* Mesh = Child ? Cast<ASkeletalMeshActor>(Child->GetChildActor()) : nullptr;
        TestTrue(TEXT("only the child provides the excluded mesh"),
            Mesh && !Parent->FindComponentByClass<USkeletalMeshComponent>()
            && Hidden.Contains(Mesh->GetSkeletalMeshComponent()->GetPrimitiveSceneId()));
    }
    F.Preview.End();
    TestTrue(TEXT("release restores the child without editing the sequence"),
        F.Exclusions(Extensions).IsEmpty() && !F.Package->IsDirty());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FInSequenceRefusal, "MtoULiveLink.Editor.Sequence.BindingMustStayInLevel", Flags)
bool FInSequenceRefusal::RunTest(const FString&)
{
    FFixture F;
    const FGuid Binding = F.Bind(*F.Root, *F.Primary);
    F.AddMotion(*F.Root, Binding);
    F.Open();
    F.Package->SetDirtyFlag(false);
    TestFalse(TEXT("preflight rejects the same invalid Binding"), F.Begin(24.0, true));
    TestFalse(TEXT("a Binding owned by a sequence is rejected"), F.Begin());
    TestEqual(TEXT("actionable target refusal"), F.Code, FString(TEXT("SEQUENCE_TARGET_INVALID")));
    TestFalse(TEXT("nothing borrowed"), F.Preview.Active() || F.Sequencer->IsPerspectiveViewportCameraCutEnabled());
    TestFalse(TEXT("the rejected track remains unmodified"), F.Package->IsDirty());
    F.Close();
    F.Root->GetMovieScene()->RemovePossessable(Binding);
    auto* Child = F.MakeSequence(TEXT("LateBinding"), 0, 1000);
    F.Bind(*Child, *F.Secondary);
    F.Root->GetMovieScene()->AddTrack<UMovieSceneSubTrack>()->AddSequence(Child, FFrameNumber(3000), 1000);
    F.Open();
    TestFalse(TEXT("a secondary bound by an inactive child sequence is also rejected"), F.Begin());
    TestEqual(TEXT("nested binding refusal"), F.Code, FString(TEXT("SEQUENCE_TARGET_INVALID")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCameraUpdates, "MtoULiveLink.Editor.Sequence.CameraUpdates", Flags)
bool FCameraUpdates::RunTest(const FString&)
{
    FFixture F;
    auto* Other = F.World->SpawnActor<ASkeletalMeshActor>();
    auto* Unrelated = F.AddMotion(*F.Root, F.Bind(*F.Root, *Other));
    ULevelSequence* Child = F.MakeSequence(TEXT("CameraShot"), 0, 3000);
    auto* CameraRig = F.World->SpawnActor<AActor>();
    auto* Rail = NewObject<USceneComponent>(CameraRig);
    CameraRig->SetRootComponent(Rail);
    Rail->RegisterComponent();
    const FGuid RigBinding = F.Bind(*Child, *CameraRig);
    auto* RigMotion = F.AddMotion(*Child, RigBinding);
    const auto AddArm = [&](USceneComponent* Arm)
    {
        Arm->SetupAttachment(Rail);
        Arm->RegisterComponent();
        UMovieScene* Movie = Child->GetMovieScene();
        const FGuid Id = Movie->AddPossessable(Arm->GetName(), Arm->GetClass());
        Child->BindPossessableObject(Id, *Arm, CameraRig);
        Movie->FindPossessable(Id)->SetParent(RigBinding, Movie);
        return F.AddMotion(*Child, Id);
    };
    auto* CameraArm = NewObject<USceneComponent>(CameraRig);
    auto* ArmMotion = AddArm(CameraArm);
    auto* SiblingMotion = AddArm(NewObject<USceneComponent>(CameraRig));
    auto* CloseUp = F.World->SpawnActor<ACameraActor>();
    CloseUp->AttachToComponent(CameraArm, FAttachmentTransformRules::KeepRelativeTransform);
    auto* Cut = F.AddCut(*Child, *CloseUp, 0, 3000);
    auto* Motion = F.AddMotion(*Child, Cut->GetCameraBindingID().GetGuid());
    auto* Track = F.Root->GetMovieScene()->AddTrack<UMovieSceneSubTrack>();
    Track->AddSequence(Child, FFrameNumber(2000), 3000);
    F.Open();
    FCameras Cameras;
    FMtoUCameraReference Reference;
    auto& Editor = *F.Sequencer;
    const FString Path = F.Root->GetPathName();
    FString Manifest;
    auto Digest = [&]() { return Cameras.Digest(Editor, Reference); };

    TestTrue(TEXT("no import, no background sampling"), Digest().IsEmpty() && Cameras.Samples() == 0);
    TestFalse(TEXT("request cannot select a different sequence"), Cameras.Export(Editor, Reference,
        Child->GetPathName(), Manifest, F.Error, F.Code));
    TestTrue(TEXT("nothing exported for a different path"), Manifest.IsEmpty() && Cameras.Samples() == 0);
    if (!TestTrue(TEXT("explicit first camera export"), Cameras.Export(Editor, Reference, Path, Manifest, F.Error, F.Code)))
    {
        AddError(F.Code + TEXT(" ") + F.Error);
        return false;
    }
    FMtoUShotPackageData First;
    FMtoUShotPackageError Failure;
    if (!TestTrue(TEXT("first package passes the normal importer"), FMtoUShotPackage::Parse(Manifest, First, Failure)))
    {
        AddError(Failure.Detail);
        return false;
    }
    TestFalse(TEXT("no scene attachment"), First.Scene.bIncluded);
    TestEqual(TEXT("first export uses the shot window default"), First.Source.OutputResolution, FIntPoint(1920, 1080));
    Reference = {Path, 1920, 1080, First.Source.ShotsDigest};
    TestEqual(TEXT("same digest as the validated export"), Digest(), Reference.ShotsDigest);
    // Change the child shot before it has ever played in the open editor.
    // A private transaction exercises real undo without disturbing editor history.
    const auto BeforeArm = Cameras.Samples();
    FTransaction UndoArm(TEXT("MtoU camera arm"));
    UndoArm.BeginOperation();
    UndoArm.SaveObject(ArmMotion);
    ArmMotion->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0)->GetData().GetValues()[1].Value = 85.0;
    ArmMotion->MarkAsChanged();
    UndoArm.Finalize();
    UndoArm.EndOperation();
    const FString ArmDigest = Digest();
    FMtoUShotPackageData MovedArm;
    if (!TestTrue(TEXT("independent full export with the arm moved"),
        FCameras().Export(Editor, Reference, Path, Manifest, F.Error, F.Code)
        && FMtoUShotPackage::Parse(Manifest, MovedArm, Failure)))
    {
        AddError(F.Error + TEXT(" ") + Failure.Detail);
        return false;
    }
    const int32 Middle = 3 - First.Source.PlaybackRange.StartFrame;
    if (!TestTrue(TEXT("both exports cover the middle key"),
        First.Frames.IsValidIndex(Middle) && MovedArm.Frames.IsValidIndex(Middle)))
    {
        return false;
    }
    TestEqual(TEXT("the arm moves the exported camera at the middle key"),
        MovedArm.Frames[Middle].Camera.LocationCm.X - First.Frames[Middle].Camera.LocationCm.X, 40.0);
    TestTrue(TEXT("the exported content changed"), MovedArm.Source.ShotsDigest != Reference.ShotsDigest);
    TestEqual(TEXT("the update notification matches the actual arm edit"), ArmDigest, MovedArm.Source.ShotsDigest);
    TestEqual(TEXT("one sample for the arm edit"), Cameras.Samples(), BeforeArm + 1);
    UndoArm.BeginOperation();
    UndoArm.Apply();
    UndoArm.EndOperation();
    TestEqual(TEXT("undoing the arm edit clears the notification"), Digest(), Reference.ShotsDigest);
    TestEqual(TEXT("undo resamples the restored camera once"), Cameras.Samples(), BeforeArm + 2);

    const auto InitialSamples = Cameras.Samples();
    SiblingMotion->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0)->GetData().GetValues()[1].Value = 165.0;
    SiblingMotion->MarkAsChanged();
    TestEqual(TEXT("a sibling arm does not drive this camera"), Digest(), Reference.ShotsDigest);
    TestEqual(TEXT("no resampling for a sibling on the same rig"), Cameras.Samples(), InitialSamples);
    for (const int32 Tick : {-1000, 0, 2000, 4000, 1000})
    {
        Editor.SetGlobalTime(FFrameTime(Tick));
        TestEqual(TEXT("scrubbing alone is not a camera edit"), Digest(), Reference.ShotsDigest);
    }
    Unrelated->MarkAsChanged();
    TestEqual(TEXT("unrelated track does not change cameras"), Digest(), Reference.ShotsDigest);
    TestEqual(TEXT("no full resampling for playback or unrelated track edits"), Cameras.Samples(), InitialSamples);
    CloseUp->SetActorLabel(TEXT("Editorial name only"), false);
    TestEqual(TEXT("camera label does not affect the digest"), Digest(), Reference.ShotsDigest);

    const auto BeforeKeyEdit = Cameras.Samples();
    auto* Channel = Motion->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
    Channel->GetData().GetValues()[1].Value = 180.0;
    Motion->MarkAsChanged();
    Motion->MarkAsChanged();
    const FString Edited = Digest();
    TestTrue(TEXT("an interior camera key in a child instance is detected"),
        !Edited.IsEmpty() && Edited != Reference.ShotsDigest);
    TestEqual(TEXT("successive changes are coalesced into one evaluation"), Cameras.Samples(), BeforeKeyEdit + 1);
    TestEqual(TEXT("digest stays cached until the next edit"), Digest(), Edited);
    Channel->GetData().GetValues()[1].Value = 45.0;
    Motion->MarkAsChanged();
    TestEqual(TEXT("restoring that key clears the notification"), Digest(), Reference.ShotsDigest);

    auto* ParentX = RigMotion->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
    ParentX->GetData().GetValues()[1].Value = 55.0;
    RigMotion->MarkAsChanged();
    const FString ParentEdit = Digest();
    TestTrue(TEXT("a camera driven by an animated parent changes with its parent's keys"),
        !ParentEdit.IsEmpty() && ParentEdit != Reference.ShotsDigest);
    ParentX->GetData().GetValues()[1].Value = 45.0;
    RigMotion->MarkAsChanged();
    TestEqual(TEXT("restoring the rig clears the notification"), Digest(), Reference.ShotsDigest);

    F.CutA->SetRange(TRange<FFrameNumber>(-2000, 1000));
    F.CutB->SetRange(TRange<FFrameNumber>(1000, 6000));
    F.CutA->MarkAsChanged();
    F.CutB->MarkAsChanged();
    const FString NewCut = Digest();
    TestTrue(TEXT("moving the cut boundary changes the digest"), !NewCut.IsEmpty() && NewCut != Reference.ShotsDigest);
    F.CutA->SetRange(TRange<FFrameNumber>(-2000, 2000));
    F.CutB->SetRange(TRange<FFrameNumber>(2000, 6000));
    F.CutA->MarkAsChanged();
    F.CutB->MarkAsChanged();
    TestEqual(TEXT("original cuts restore content"), Digest(), Reference.ShotsDigest);

    const FVector Before = F.First->GetActorLocation();
    F.First->SetActorLocation(Before + FVector(20, 30, 40));
    GEditor->BroadcastEndObjectMovement(*F.First);
    const FString Moved = Digest();
    TestTrue(TEXT("editing a placed camera itself is detected"), !Moved.IsEmpty() && Moved != Reference.ShotsDigest);
    F.First->SetActorLocation(Before);
    GEditor->BroadcastEndObjectMovement(*F.First);
    TestEqual(TEXT("returning the camera restores content"), Digest(), Reference.ShotsDigest);

    auto* Lens = F.First->GetCameraComponent();
    const float PreviousFov = Lens->FieldOfView;
    const auto EditLens = [Lens](float Fov)
    {
        FProperty* Property = UCameraComponent::StaticClass()->FindPropertyByName(
            GET_MEMBER_NAME_CHECKED(UCameraComponent, FieldOfView));
        Lens->PreEditChange(Property);
        Lens->SetFieldOfView(Fov);
        FPropertyChangedEvent Event(Property);
        Lens->PostEditChangeProperty(Event);
    };
    EditLens(PreviousFov - 10.0f);
    const FString EditedLens = Digest();
    TestTrue(TEXT("editing the camera component changes the digest without moving the actor"),
        !EditedLens.IsEmpty() && EditedLens != Reference.ShotsDigest);
    EditLens(PreviousFov);
    TestEqual(TEXT("restoring the lens clears the notification"), Digest(), Reference.ShotsDigest);

    Reference.SequencePath = Child->GetPathName();
    TestTrue(TEXT("unrelated imports show no notification"), Digest().IsEmpty());
    TestFalse(TEXT("an unrelated import cannot be updated"), Cameras.Export(Editor, Reference, Path, Manifest, F.Error, F.Code));
    TestTrue(TEXT("failed export clears previous data"), Manifest.IsEmpty() && F.Code == TEXT("SEQUENCE_UNAVAILABLE"));
    Reference = {Path, 2048, 858, First.Source.ShotsDigest};
    if (!TestTrue(TEXT("follow while updating"), F.Begin() && F.Follow(-1.0)))
    {
        AddError(F.Error);
        return false;
    }
    const auto Time = Editor.GetGlobalTime();
    TestTrue(TEXT("explicit update for an existing gate"), Cameras.Export(Editor, Reference, Path, Manifest, F.Error, F.Code));
    FMtoUShotPackageData Updated;
    TestTrue(TEXT("update remains a complete package"), FMtoUShotPackage::Parse(Manifest, Updated, Failure));
    TestEqual(TEXT("preserves the imported gate"), Updated.Source.OutputResolution, FIntPoint(2048, 858));
    TestEqual(TEXT("computed digest respects the gate"), Digest(), Updated.Source.ShotsDigest);
    TestTrue(TEXT("isolated sampling leaves time, camera and ownership alone"),
        F.Preview.Active() && F.Preview.GetView().bCameraLocked && Editor.GetGlobalTime().Time == Time.Time
        && F.Preview.GetView().Camera == F.First->GetCameraComponent());
    F.Preview.End();
    F.CutA->SetRange(TRange<FFrameNumber>(-2000, 0));
    F.CutA->MarkAsChanged();
    TestTrue(TEXT("a gap yields no usable digest"), Digest().IsEmpty());
    const auto AfterFailure = Cameras.Samples();
    TestTrue(TEXT("a broken sequence is not continuously sampled"), Digest().IsEmpty() && Cameras.Samples() == AfterFailure);
    TestFalse(TEXT("a broken export is rejected"), Cameras.Export(Editor, Reference, Path, Manifest, F.Error, F.Code));
    TestTrue(TEXT("no partial manifest on failure"), Manifest.IsEmpty() && F.Code == TEXT("SHOT_EXPORT_UNCOVERED_FRAMES"));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPreviewRate, "MtoULiveLink.Editor.Sequence.Rate", Flags)
bool FPreviewRate::RunTest(const FString&)
{
    FFixture F;
    F.Root->GetMovieScene()->SetDisplayRate(FFrameRate(24000, 1001));
    F.Open();
    TestTrue(TEXT("rounded Maya NTSC rate"), F.Begin(23.976) && F.Follow(1.0, 23.976));
    TestTrue(TEXT("one display frame uses 1001 ticks at this rate"),
        F.Sequencer->GetGlobalTime().Time == FFrameTime(1001));
    F.Root->GetMovieScene()->SetDisplayRate(FFrameRate(24, 1));
    F.Preview.Check(F.Sequencer.Get());
    TestTrue(TEXT("a changed UE rate ends the follow even with Maya idle"),
        !F.Preview.Active() && F.Code == TEXT("SEQUENCE_RATE_MISMATCH"));
    return true;
}
}
#endif
