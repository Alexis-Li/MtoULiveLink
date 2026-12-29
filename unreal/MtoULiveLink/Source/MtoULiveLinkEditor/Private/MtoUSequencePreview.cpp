// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUSequencePreview.h"

#include "Camera/CameraComponent.h"
#include "Components/PrimitiveComponent.h"
#include "Editor.h"
#include "Engine/World.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "Framework/Application/SlateApplication.h"
#include "ILevelEditor.h"
#include "ISequencer.h"
#include "Layout/WidgetPath.h"
#include "LevelEditorViewport.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "SequencerSettings.h"
#include "SLevelViewport.h"
#include "TrackInstances/MovieSceneCameraCutTrackInstance.h"
#include "Widgets/SWindow.h"

namespace MtoUSequence
{
namespace
{
constexpr TCHAR UserControlText[] = TEXT("已停止跟随，UE 正在控制序列");
constexpr TCHAR UserControlCode[] = TEXT("SEQUENCE_USER_CONTROL");
constexpr TCHAR Unavailable[] = TEXT("SEQUENCE_UNAVAILABLE");
constexpr TCHAR EvaluationFailed[] = TEXT("SEQUENCE_EVALUATION_FAILED");

bool Fail(FString& Error, FString& Code, const TCHAR* Message, const TCHAR* Reason)
{
    Error = Message;
    Code = Reason;
    return false;
}

bool MatchesRate(const UMovieScene& Movie, double SceneFps, FString& Error, FString& Code)
{
    const FFrameRate DisplayRate = Movie.GetDisplayRate();
    if (!DisplayRate.IsValid() || !Movie.GetTickResolution().IsValid() || !FMath::IsFinite(SceneFps)
        || FMath::Abs(DisplayRate.AsDecimal() - SceneFps) > 0.001)
    {
        Code = TEXT("SEQUENCE_RATE_MISMATCH");
        Error = FString::Printf(TEXT("Maya 帧率 %.6g 与序列显示帧率 %.6g 不一致，请统一后再跟随。"),
            SceneFps, DisplayRate.IsValid() ? DisplayRate.AsDecimal() : 0.0);
        return false;
    }
    return true;
}

bool IsOperating(const ISequencer& Sequencer)
{
    return Sequencer.GetPlaybackStatus() == EMovieScenePlayerStatus::Playing
        || Sequencer.GetPlaybackStatus() == EMovieScenePlayerStatus::Scrubbing;
}

bool CanEvaluateRoot(const ISequencer& Sequencer, FString& Error, FString& Code)
{
    // An isolated shot can report a valid cut while skipping all parent tracks.
    if (Sequencer.GetFocusedTemplateID() != MovieSceneSequenceID::Root
        && Sequencer.GetSequencerSettings()->ShouldEvaluateSubSequencesInIsolation())
    {
        return Fail(Error, Code, TEXT("UE 正在单独预览子序列。请返回根序列或关闭子序列隔离，再开始跟随。"), Unavailable);
    }
    return true;
}

bool IsViewportOpen(const FLevelEditorViewportClient& Client)
{
    if (Client.IsVisible())
    {
        return true;
    }

    // OnBeginFrame runs before Slate. A slow frame can age out the viewport's
    // last tick even though its tab, layout and window are still visible.
    const auto Editor = Client.ParentLevelEditor.Pin();
    const auto Widget = Client.GetEditorViewportWidget();
    if (!Editor || !Widget || Widget->SEditorViewport::IsVisible()
        || !Client.VisibilityDelegate.IsBoundToObject(Widget.Get()) || !FSlateApplication::IsInitialized())
    {
        return false;
    }
    for (const auto& Viewport : Editor->GetViewports())
    {
        if (Viewport == Widget && &Viewport->GetLevelViewportClient() == &Client && Viewport->IsInForegroundTab())
        {
            FWidgetPath Path;
            return FSlateApplication::Get().GeneratePathToWidgetUnchecked(Viewport.ToSharedRef(), Path)
                && Path.GetWindow()->IsVisible() && !Path.GetWindow()->IsWindowMinimized();
        }
    }
    return false;
}

bool HasViewport(UWorld* World, const AActor* Camera = nullptr)
{
    return GEditor && World && GEditor->GetLevelViewportClients().ContainsByPredicate(
        [&](FLevelEditorViewportClient* Viewport)
        {
            return Viewport && Viewport->GetWorld() == World && Viewport->IsPerspective()
                && Viewport->AllowsCinematicControl() && IsViewportOpen(*Viewport)
                && (!Camera || Viewport->GetCinematicActorLock().GetLockedActor() == Camera);
        });
}

void SetCameraLock(ISequencer& Sequencer, bool bEnabled)
{
    Sequencer.SetPerspectiveViewportCameraCutEnabled(bEnabled);
    if (auto* Linker = Sequencer.GetEvaluationTemplate().GetEntitySystemLinker())
    {
        UMovieSceneCameraCutTrackInstance::ToggleCameraCutLock(Linker, bEnabled, true);
    }
}

struct FOriginalLock
{
    FLevelViewportActorLock Actor;
    FLevelViewportActorLock Cinematic;
    bool bCameraView;
};

struct FCharacterFilter final : FWorldSceneViewExtension
{
    FCharacterFilter(const FAutoRegister& Registration, UWorld* World)
        : FWorldSceneViewExtension(Registration, World)
    {
    }

    TArray<TWeakObjectPtr<AActor>> Actors;
    uint64 FilteredViews = 0;
    int32 HiddenPrimitives = 0;

    void Apply(TSet<FPrimitiveComponentId>& Hidden)
    {
        HiddenPrimitives = 0;
        for (const auto& Weak : Actors)
        {
            if (const AActor* Actor = Weak.Get())
            {
                for (const auto* Component : TInlineComponentArray<UPrimitiveComponent*>(Actor, true))
                {
                    if (IsValid(Component) && Component->IsRegistered() && Component->GetPrimitiveSceneId().IsValid())
                    {
                        Hidden.Add(Component->GetPrimitiveSceneId());
                        ++HiddenPrimitives;
                    }
                }
            }
        }
        ++FilteredViews;
    }

    bool IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const override
    {
        // Sequencer renders ordinary views into thumbnail targets using the
        // same scene. Only editor level viewports should lose the character.
        return IsInGameThread() && GEditor && Context.Viewport
            && FWorldSceneViewExtension::IsActiveThisFrame_Internal(Context)
            && GEditor->GetLevelViewportClients().ContainsByPredicate([&](FLevelEditorViewportClient* Client)
            {
                return Client && Client->Viewport == Context.Viewport;
            });
    }

    void SetupView(FSceneViewFamily& Family, FSceneView& View) override
    {
        if (IsInGameThread() && !View.bIsSceneCapture && !View.bIsReflectionCapture && GetWorld()
            && Family.Scene == GetWorld()->Scene)
        {
            Apply(View.HiddenPrimitives);
        }
    }
};
}

struct FPreview::FState
{
    TWeakPtr<ISequencer> Editor;
    TWeakObjectPtr<ULevelSequence> Root;
    TWeakObjectPtr<UWorld> World;
    FBindings Bindings;
    TArray<FGuid> CheckedSignatures;
    uint64 Revision = 0;
    double SceneFps = 0.0;
    FFrameTime ExpectedTime;
    bool bSawCut = false;
    bool bHasFrame = false;
    bool bAcquired = false;
    bool bClosed = false;
    TSharedPtr<FCharacterFilter, ESPMode::ThreadSafe> Filter;
    TMap<FLevelEditorViewportClient*, FOriginalLock> Locks;
    FDelegateHandle Play, Scrub, Evaluate, Cut, Close;

    bool HasNewPilot(FLevelEditorViewportClient* Viewport) const
    {
        if (!Viewport || Viewport->GetWorld() != World.Get() || !Viewport->GetActorLock().HasValidLockedActor())
        {
            return false;
        }
        // The original manual lock remains in place until the first native cut.
        // After that even piloting the same actor again is a user takeover.
        const auto* Original = Locks.Find(Viewport);
        return bHasFrame || !Original || Original->Actor.GetLockedActor() != Viewport->GetActorLock().GetLockedActor();
    }

    void ReleasePilotedViewports() const
    {
        if (!GEditor || !World.IsValid())
        {
            return;
        }
        // Level viewport Pilot leaves the cut above the new manual lock.
        // Clear that cut first so native restore skips the user's camera view.
        for (auto* Viewport : GEditor->GetLevelViewportClients())
        {
            if (HasNewPilot(Viewport) && Viewport->IsLockedToCinematic())
            {
                Viewport->SetCinematicActorLock(nullptr);
                Viewport->UpdateViewForLockedActor();
            }
        }
    }

    bool CameraLocked(ISequencer& Sequencer) const
    {
        const UCameraComponent* Camera = Sequencer.GetLastEvaluatedCameraCut().Get();
        return Camera && Camera->GetOwner() && Sequencer.IsPerspectiveViewportCameraCutEnabled()
            && HasViewport(World.Get(), Camera->GetOwner());
    }
};

FPreview::FPreview(const FTargets& InTargets, FStop InStop) : Targets(InTargets), Stop(MoveTemp(InStop)) {}
FPreview::~FPreview() { End(); }

bool FPreview::Begin(ISequencer& Sequencer, UWorld& World, FBindings Bindings, double SceneFps,
    FString& Error, FString& Code, bool bCheckOnly)
{
    auto* Root = Cast<ULevelSequence>(Sequencer.GetRootMovieSceneSequence());
    if (!Root || !Root->GetMovieScene() || World.bIsTearingDown || !Sequencer.GetPlaybackContext()
        || Sequencer.GetPlaybackContext()->GetWorld() != &World || !HasViewport(&World))
    {
        return Fail(Error, Code, TEXT("请打开当前关卡的序列和允许电影控制的透视视口。"), Unavailable);
    }
    if (Active() || IsOperating(Sequencer))
    {
        return Fail(Error, Code, TEXT("请先停止操作 UE 序列，再开始跟随。"), TEXT("MODE_CONFLICT"));
    }
    if (!CanEvaluateRoot(Sequencer, Error, Code) || !MatchesRate(*Root->GetMovieScene(), SceneFps, Error, Code))
    {
        return false;
    }
    TArray<TWeakObjectPtr<AActor>> Hidden;
    TArray<FGuid> Checked;
    if (!FTargets::CheckBindings(Sequencer, Bindings, Checked, Error)
        || !Targets.Resolve(Sequencer, World, Bindings, Hidden, Error))
    {
        Code = TEXT("SEQUENCE_TARGET_INVALID");
        return false;
    }

    if (bCheckOnly) { return true; }
    State = MakeUnique<FState>();
    State->World = &World;
    State->Root = Root;
    State->Editor = Sequencer.AsShared();
    State->ExpectedTime = Sequencer.GetGlobalTime().Time;
    State->Bindings = MoveTemp(Bindings);
    State->CheckedSignatures = MoveTemp(Checked);
    State->Revision = Targets.GetRevision();
    State->SceneFps = SceneFps;
    State->Filter = FSceneViewExtensions::NewExtension<FCharacterFilter>(&World);
    State->Filter->Actors = MoveTemp(Hidden);
    State->bAcquired = !Sequencer.IsPerspectiveViewportCameraCutEnabled();
    if (State->bAcquired)
    {
        // Native camera cuts also clear a viewport's manual actor lock.
        for (auto* Viewport : GEditor->GetLevelViewportClients())
        {
            if (Viewport && Viewport->GetWorld() == &World && Viewport->AllowsCinematicControl())
            {
                State->Locks.Add(Viewport, FOriginalLock{Viewport->GetActorLock(),
                    Viewport->GetCinematicActorLock(), Viewport->bLockedCameraView});
            }
        }
        SetCameraLock(Sequencer, true);
    }
    State->Play = Sequencer.OnPlayEvent().AddRaw(this, &FPreview::UserControl);
    State->Scrub = Sequencer.OnBeginScrubbingEvent().AddRaw(this, &FPreview::UserControl);
    State->Evaluate = Sequencer.OnGlobalTimeChanged().AddLambda([this]()
    {
        if (State && !bEvaluating)
        {
            const auto Pinned = State->Editor.Pin();
            Check(Pinned.Get());
        }
    });
    State->Cut = Sequencer.OnCameraCut().AddLambda([this](UObject* Camera, bool)
    {
        if (State && bEvaluating && Camera)
        {
            State->bSawCut = true;
        }
    });
    State->Close = Sequencer.OnCloseEvent().AddLambda([this](TSharedRef<ISequencer>)
    {
        State->bClosed = true;
        Stop(TEXT("序列已关闭，已停止跟随。"), Unavailable);
    });
    return true;
}

bool FPreview::Validate(ISequencer* Current, double SceneFps, FString& Error, FString& Code)
{
    if (!State || !Current || Current != State->Editor.Pin().Get() || !State->Root.IsValid()
        || Current->GetRootMovieSceneSequence() != State->Root.Get() || !State->Root->GetMovieScene()
        || !State->World.IsValid() || State->World->bIsTearingDown || !Current->GetPlaybackContext()
        || Current->GetPlaybackContext()->GetWorld() != State->World.Get() || !HasViewport(State->World.Get()))
    {
        return Fail(Error, Code, TEXT("关卡、当前序列或透视视口已变化，已停止跟随。"), Unavailable);
    }
    if (!CanEvaluateRoot(*Current, Error, Code))
    {
        return false;
    }
    if (IsOperating(*Current) || Current->GetGlobalTime().Time != State->ExpectedTime
        || !Current->IsPerspectiveViewportCameraCutEnabled()
        || GEditor->GetLevelViewportClients().ContainsByPredicate([this](FLevelEditorViewportClient* Viewport)
        {
            return State->HasNewPilot(Viewport) && Viewport->AllowsCinematicControl();
        }))
    {
        return Fail(Error, Code, UserControlText, UserControlCode);
    }
    if (Targets.GetRevision() != State->Revision)
    {
        return Fail(Error, Code, TEXT("替换角色已变化，请重新开始跟随。"), TEXT("SEQUENCE_TARGET_INVALID"));
    }
    if (!FTargets::CheckBindings(*Current, State->Bindings, State->CheckedSignatures, Error))
    {
        Code = TEXT("SEQUENCE_TARGET_INVALID");
        return false;
    }
    return MatchesRate(*State->Root->GetMovieScene(), SceneFps, Error, Code);
}

bool FPreview::RefreshActors(ISequencer& Sequencer, FString& Error, FString& Code)
{
    if (!Targets.Resolve(Sequencer, *State->World, State->Bindings, State->Filter->Actors, Error))
    {
        Code = TEXT("SEQUENCE_TARGET_INVALID");
        return false;
    }
    if (State->bHasFrame && !State->CameraLocked(Sequencer))
    {
        return Fail(Error, Code, TEXT("当前帧没有可用的镜头，已停止跟随。"), EvaluationFailed);
    }
    return true;
}

bool FPreview::FollowFrame(ISequencer* Current, double Frame, double SceneFps, FString& Error, FString& Code)
{
    if (!Validate(Current, SceneFps, Error, Code))
    {
        return false;
    }
    const FFrameRate Display = Current->GetRootDisplayRate();
    const FFrameRate Ticks = Current->GetRootTickResolution();
    const double Tick = Frame * Ticks.AsDecimal() / Display.AsDecimal();
    if (!FMath::IsFinite(Frame) || Frame < MIN_int32 || Frame > MAX_int32
        || !FMath::IsFinite(Tick) || Tick < MIN_int32 || Tick > MAX_int32)
    {
        return Fail(Error, Code, TEXT("Maya 当前帧超过序列可表示的范围。"), EvaluationFailed);
    }
    const FFrameTime Time = FFrameRate::TransformTime(FFrameTime::FromDecimal(Frame), Display, Ticks);
    State->bSawCut = false;
    {
        TGuardValue<bool> Guard(bEvaluating, true);
        Current->SetGlobalTime(Time, false);
        Current->ForceEvaluate();
    }
    if (!State || !State->World.IsValid() || !State->Root.IsValid())
    {
        return Fail(Error, Code, TEXT("当前序列已关闭，已停止跟随。"), Unavailable);
    }
    State->ExpectedTime = Current->GetGlobalTime().Time;
    State->bHasFrame = true;
    if (!State->bSawCut || FMath::Abs(Current->GetGlobalTime().ConvertTo(Display).AsDecimal() - Frame) > 0.0001)
    {
        return Fail(Error, Code, TEXT("当前序列未能在 Maya 对应帧显示镜头。"), EvaluationFailed);
    }
    return RefreshActors(*Current, Error, Code);
}

void FPreview::Check(ISequencer* Current)
{
    if (!State || bEvaluating)
    {
        return;
    }
    FString Error, Code;
    if (!Validate(Current, State->SceneFps, Error, Code) || !RefreshActors(*Current, Error, Code))
    {
        Stop(Error, Code);
    }
}

void FPreview::UserControl()
{
    if (State && !bEvaluating)
    {
        Stop(UserControlText, UserControlCode);
    }
}

void FPreview::End()
{
    if (!State)
    {
        return;
    }
    const auto Previous = MoveTemp(State);
    Previous->Filter->Actors.Reset();
    if (const auto Pinned = Previous->Editor.Pin())
    {
        Pinned->OnPlayEvent().Remove(Previous->Play);
        Pinned->OnBeginScrubbingEvent().Remove(Previous->Scrub);
        Pinned->OnGlobalTimeChanged().Remove(Previous->Evaluate);
        Pinned->OnCameraCut().Remove(Previous->Cut);
        Pinned->OnCloseEvent().Remove(Previous->Close);
        if (Previous->bAcquired)
        {
            if (Previous->bClosed)
            {
                Pinned->SetPerspectiveViewportCameraCutEnabled(false);
            }
            else
            {
                Previous->ReleasePilotedViewports();
                SetCameraLock(*Pinned, false);
            }
        }
    }
    if (GEditor)
    {
        for (auto* Viewport : GEditor->GetLevelViewportClients())
        {
            const auto* Saved = Previous->Locks.Find(Viewport);
            if (!Saved || !Viewport || !Previous->World.IsValid() || Viewport->GetWorld() != Previous->World.Get()
                || Viewport->GetActorLock().HasValidLockedActor() || Viewport->IsLockedToCinematic())
            {
                continue;
            }
            if (Saved->Actor.HasValidLockedActor() || Saved->Cinematic.HasValidLockedActor())
            {
                Viewport->SetActorLock(Saved->Actor);
                Viewport->SetCinematicActorLock(Saved->Cinematic);
                Viewport->bLockedCameraView = Saved->bCameraView;
                Viewport->UpdateViewForLockedActor();
            }
        }
        GEditor->RedrawLevelEditingViewports();
    }
}

FMtoUSequenceEditorView FPreview::GetView() const
{
    FMtoUSequenceEditorView View;
    if (State)
    {
        View.bFollowing = true;
        View.HiddenActors = State->Filter->Actors;
        View.HiddenPrimitives = State->Filter->HiddenPrimitives;
        View.FilteredViews = State->Filter->FilteredViews;
        if (const auto Pinned = State->Editor.Pin())
        {
            View.Camera = Pinned->GetLastEvaluatedCameraCut();
            View.bCameraLocked = State->CameraLocked(*Pinned);
        }
    }
    return View;
}

}
