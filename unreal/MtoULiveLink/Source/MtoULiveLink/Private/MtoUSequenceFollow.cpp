// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUSequenceFollow.h"

#include "MtoULiveLinkSource.h"

FSimpleMulticastDelegate& MtoUOnCacheSwitchChanged()
{
    static FSimpleMulticastDelegate Changed;
    return Changed;
}

void MtoUSetSequenceHooks(const FMtoUSequenceHooks& Hooks)
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin())
    {
        Source->SetSequenceHooks(Hooks);
    }
}

FMtoUTimeControlView MtoUGetTimeControlView()
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin())
    {
        return Source->GetTimeControlView();
    }
    return {};
}

bool MtoURequestSequenceFollow(bool bEnabled, FString& OutError, FString& OutCode, bool bExitCache)
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin())
    {
        return Source->RequestSequenceFollow(bEnabled, OutError, OutCode, bExitCache);
    }
    OutError = TEXT("The MtoU_LiveLink listener is unavailable.");
    OutCode = TEXT("SOURCE_UNAVAILABLE");
    return false;
}

void MtoUStopSequenceFollow(const FString& Error, const FString& Code)
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin())
    {
        Source->StopSequenceFollow(Error, Code);
    }
}

void FMtoULiveLinkSource::SetSequenceHooks(const FMtoUSequenceHooks& Hooks)
{
    check(IsInGameThread());
    StopSequenceFollow(TEXT("The sequence editor closed."), TEXT("SEQUENCE_UNAVAILABLE"));
    SequenceHooks = Hooks;
}

FMtoUTimeControlView FMtoULiveLinkSource::GetTimeControlView() const
{
    check(IsInGameThread());
    FMtoUTimeControlView View;
    View.bConnected = bSourceValid.Load()
        && IsSessionPublishableOnGameThread(GameThreadSession)
        && !SessionObjects.IsEmpty() && SessionObjects.Num() == SetObjects.Num();
    View.bSequenceSupported = View.bConnected && NegotiatedHello.bSequenceFollow;
    View.bTransitioning = Sequence.bPromptPending;
    View.bFollowing = Sequence.bFollowing;
    View.bWaitingForCheck = Sequence.IntentDeadline > 0;
    View.bExitPermitted = Sequence.bExitPermitted;
    View.bSwitchCancelled = Sequence.bSwitchCancelled;
    View.ModeRevision = Sequence.ModeRevision;
    View.Error = Sequence.Error;
    View.ErrorCode = Sequence.Code;
    if (CacheSession.GetState() != EMtoUCacheState::Idle)
    {
        View.Authority = EMtoUTimeAuthority::Cache;
        View.bSwitchCancelled &= Sequence.Intent.UploadId == CacheSession.GetActiveUploadId();
        View.bExitPermitted |= View.bSwitchCancelled && Sequence.bAwaitingDisposition;
        const EMtoUCacheState State = CacheSession.GetState();
        View.bCanSwitchFromCache = Sequence.bPeerSupportsSwitch && SequenceHooks.Preflight
            && (State == EMtoUCacheState::Ready || State == EMtoUCacheState::Playing
                || State == EMtoUCacheState::Paused || State == EMtoUCacheState::Completed
                || State == EMtoUCacheState::Stopped);
    }
    return View;
}

bool FMtoULiveLinkSource::ValidateCommonAnchor(FString& OutReason) const
{
    if (SessionSpace.Mode == EMtoUCharacterSpace::BindingOrigin && SessionObjects.Num() == 2)
    {
        const AMtoULiveLinkActor* Primary = SessionObjects[0].Actor.Get();
        const AMtoULiveLinkActor* Other = SessionObjects[1].Actor.Get();
        FString Difference;
        if (Primary && Other && !MtoUSharesAnchor(Primary->GetActorTransform(), Other->GetActorTransform(), Difference))
        {
            OutReason = FString::Printf(TEXT("The second object stands %s. Align the two targets or choose Level World."),
                *Difference);
            return false;
        }
    }
    return true;
}

void FMtoULiveLinkSource::ResetSequence()
{
    // Invalidate the state before calling the editor. Its cleanup can
    // synchronously broadcast viewport and Sequencer notifications.
    const bool bRelease = Sequence.bFollowing;
    Sequence = {};
    ClearRealtimeApplications();
    if (bRelease)
    {
        SequenceHooks.End();
    }
}

void FMtoULiveLinkSource::PublishSequenceState()
{
    EnqueueControlReplyOnGameThread(GameThreadSession, FMtoUProtocol::EncodeSequenceState(
        static_cast<int32>(GameThreadSession), Sequence.ModeRevision,
        Sequence.bFollowing, Sequence.Code, Sequence.Error));
}

void FMtoULiveLinkSource::ChangeSequenceState(bool bEnabled, const FString& Error, const FString& Code)
{
    const bool bRelease = Sequence.bFollowing && !bEnabled;
    const bool bCompletingSwitch = Sequence.IntentDeadline > 0;
    Sequence.IntentDeadline = 0;
    Sequence.bExitPermitted = false;
    Sequence.bPromptPending = false;
    Sequence.bSwitchCancelled = false;
    Sequence.bFollowing = bEnabled;
    Sequence.Error = Error;
    Sequence.Code = Code;
    if (Sequence.ModeRevision == MAX_int32)
    {
        ResetSequence();
        if (bRelease)
        {
            SequenceHooks.End();
        }
        EnqueueErrorOnGameThread(TEXT("MODE_CONFLICT"), TEXT("Sequence revisions exhausted. Reconnect to continue."));
        return;
    }
    ++Sequence.ModeRevision;
    // Ordinary poses carry no revision. A refused or cancelled start leaves
    // them valid, and Maya will not resend an unchanged stationary pose.
    if (bEnabled || bRelease)
    {
        ClearRealtimeApplications();
    }
    if (bRelease)
    {
        SequenceHooks.End();
    }
    if (bEnabled)
    {
        ClearSequenceDiagnostic(GameThreadSession);
    }
    else if (!Code.IsEmpty())
    {
        RecordSequenceRefusal(Code, Error);
    }
    PublishSequenceState();
    if (bCompletingSwitch) { MtoUOnCacheSwitchChanged().Broadcast(); }
}

void FMtoULiveLinkSource::BeginCacheSwitch(const FMtoUSequenceMessage& Intent)
{
    // Retire previous feedback only when this request owns the switch. A
    // cancellation or a delayed disposition must keep the current failure.
    Sequence.Intent = Intent;
    Sequence.IntentDeadline = FPlatformTime::Seconds() + 5.0;
    Sequence.bSwitchCancelled = false;
    Sequence.bAwaitingDisposition = false;
    Sequence.Error.Reset();
    Sequence.Code.Reset();
    ClearSequenceDiagnostic(GameThreadSession);
}

void FMtoULiveLinkSource::CancelCacheSwitch()
{
    if (Sequence.IntentDeadline <= 0) { return; }
    Sequence.IntentDeadline = 0;
    EnqueueControlReplyOnGameThread(GameThreadSession,
        FMtoUProtocol::EncodeCacheFollowNotice(TEXT("cancel"), Sequence.Intent));
    Sequence.bAwaitingDisposition = Sequence.bExitPermitted;
    if (Sequence.bExitPermitted)
    {
        // A clear acknowledgement and its ordinary start can already be in transit.
        ChangeSequenceState(false);
    }
    Sequence.bSwitchCancelled = true;
    MtoUOnCacheSwitchChanged().Broadcast();
}

void FMtoULiveLinkSource::StopSequenceFollow(const FString& Error, const FString& Code)
{
    check(IsInGameThread());
    if (Sequence.bFollowing || Sequence.bPromptPending)
    {
        ChangeSequenceState(false, Error, Code);
    }
}

void FMtoULiveLinkSource::RefreshSequenceScene()
{
    if (!NegotiatedHello.bSequenceFollow || !GetTimeControlView().bConnected)
    {
        return;
    }
    if (Sequence.IntentDeadline > 0 && FPlatformTime::Seconds() >= Sequence.IntentDeadline)
    {
        CancelCacheSwitch();
        Sequence.Error = TEXT("Maya 未确认切换，请检查缓存状态并重试。");
        Sequence.Code = TEXT("SEQUENCE_UNAVAILABLE");
    }
    const FMtoUCameraReference& Reference = Sequence.Reference;
    FMtoUSequenceScene Scene = SequenceHooks.Scene
        ? SequenceHooks.Scene(Reference) : FMtoUSequenceScene();
    if (!Scene.ShotsDigest.IsEmpty())
    {
        Scene.DigestSize = FIntPoint(Reference.Width, Reference.Height);
    }
    if (!IsSessionPublishableOnGameThread(GameThreadSession))
    {
        return;
    }
    if (Sequence.SelectionRevision == 0 || Scene.SelectionId != Sequence.Scene.SelectionId
        || !Scene.SequencePath.Equals(Sequence.Scene.SequencePath, ESearchCase::CaseSensitive))
    {
        StopSequenceFollow(TEXT("The selected sequence or replacement changed."), TEXT("SEQUENCE_UNAVAILABLE"));
        if (Sequence.SelectionRevision == MAX_int32)
        {
            EnqueueErrorOnGameThread(TEXT("MODE_CONFLICT"), TEXT("Sequence selections exhausted. Reconnect to continue."));
            return;
        }
        ++Sequence.SelectionRevision;
        CancelCacheSwitch();
    }
    else if (Scene == Sequence.Scene)
    {
        return;
    }
    Sequence.Scene = MoveTemp(Scene);
    EnqueueControlReplyOnGameThread(GameThreadSession, FMtoUProtocol::EncodeSequenceScene(
        static_cast<int32>(GameThreadSession), Sequence.SelectionRevision, Sequence.Scene));
    if (!Sequence.bSupportSent && SequenceHooks.Preflight && NegotiatedHello.bCache)
    {
        Sequence.bSupportSent = true;
        FMtoUSequenceMessage Offer;
        Offer.SessionId = static_cast<int32>(GameThreadSession);
        EnqueueControlReplyOnGameThread(GameThreadSession,
            FMtoUProtocol::EncodeCacheFollowNotice(TEXT("support"), Offer));
    }
}

bool FMtoULiveLinkSource::RequestSequenceFollow(bool bEnabled, FString& OutError, FString& OutCode, bool bExitCache)
{
    check(IsInGameThread());
    OutError.Reset();
    OutCode.Reset();
    if (!bEnabled)
    {
        if (Sequence.IntentDeadline > 0)
        {
            CancelCacheSwitch();
            return true;
        }
        // Cancel a pending prompt immediately, including a reply still in transit.
        StopSequenceFollow({}, {});
        return true;
    }
    DrainTimeControlsOnGameThread();
    const auto Refuse = [&](const TCHAR* Code, const TCHAR* Error)
    {
        OutError = Error;
        OutCode = Code;
        RecordSequenceRefusal(OutCode, OutError);
        return false;
    };
    const FMtoUTimeControlView Time = GetTimeControlView();
    if (!Time.bConnected)
    {
        return Refuse(TEXT("NO_ACTIVE_SESSION"), TEXT("Connect Maya before following a sequence."));
    }
    if (!Time.bSequenceSupported)
    {
        return Refuse(TEXT("CAPABILITY_NOT_NEGOTIATED"), TEXT("This connection cannot follow a sequence."));
    }
    if (Time.Authority == EMtoUTimeAuthority::Cache && (!bExitCache || !Time.bCanSwitchFromCache))
    {
        return Refuse(TEXT("CACHE_NOT_CLEARED"), TEXT("Return to realtime in Maya and wait for the cache to clear."));
    }
    RefreshSequenceScene();
    if (Sequence.bFollowing || Sequence.bPromptPending)
    {
        return true;
    }
    if (Sequence.Scene.SequencePath.IsEmpty() || !SequenceHooks.Begin || !SequenceHooks.End
        || !SequenceHooks.FollowFrame || !IsSessionPublishableOnGameThread(GameThreadSession))
    {
        return Refuse(TEXT("SEQUENCE_UNAVAILABLE"), TEXT("Open a Level Sequence before following."));
    }
    if (bExitCache)
    {
        if (!Time.bCanSwitchFromCache || Sequence.LastIntent == MAX_int32)
        {
            return Refuse(TEXT("CACHE_NOT_CLEARED"), TEXT("缓存已变化，请重新检查。"));
        }
        if (Sequence.IntentDeadline > 0) { return true; }
        FMtoUSequenceMessage Intent;
        Intent.SessionId = static_cast<int32>(GameThreadSession);
        Intent.SetRevision = NegotiatedSetRevision;
        Intent.SelectionRevision = Sequence.SelectionRevision;
        Intent.ModeRevision = Sequence.ModeRevision;
        Intent.UploadId = CacheSession.GetActiveUploadId();
        Intent.PlayId = CacheSession.GetActivePlayId();
        Intent.SceneFps = CacheSession.GetView().Fps;
        Intent.IntentId = ++Sequence.LastIntent;
        BeginCacheSwitch(Intent);
        EnqueueControlReplyOnGameThread(GameThreadSession,
            FMtoUProtocol::EncodeCacheFollowNotice(TEXT("intent"), Intent));
        return true;
    }
    // Only Maya can reserve time control. No editor resources are acquired here.
    Sequence.bPromptPending = true;
    EnqueueControlReplyOnGameThread(GameThreadSession, FMtoUProtocol::EncodeSequencePrompt(
        static_cast<int32>(GameThreadSession), Sequence.SelectionRevision, Sequence.ModeRevision));
    return true;
}

void FMtoULiveLinkSource::HandleSequenceMessage(const FMtoUSequenceMessage& Message)
{
    if (!NegotiatedHello.bSequenceFollow || Message.SessionId != static_cast<int32>(GameThreadSession)
        || !GetTimeControlView().bConnected)
    {
        return;
    }
    using EKind = FMtoUSequenceMessage::EKind;
    if (Message.Kind == EKind::CacheSupport)
    {
        Sequence.bPeerSupportsSwitch = Sequence.bSupportSent;
        return;
    }
    if (Message.Kind == EKind::CacheCancel)
    {
        if ((Sequence.IntentDeadline > 0 || Sequence.bSwitchCancelled) && Sequence.Intent.MatchesSwitch(Message))
        {
            Sequence.IntentDeadline = 0;
            Sequence.bExitPermitted = false;
            Sequence.bSwitchCancelled = true;
            Sequence.bAwaitingDisposition = false;
            MtoUOnCacheSwitchChanged().Broadcast();
        }
        return;
    }
    if (Message.Kind == FMtoUSequenceMessage::EKind::CameraReference)
    {
        Sequence.Reference = Message.Reference;
        RefreshSequenceScene();
        return;
    }
    // A client can have observed a different root even at the same path.
    // Re-read the editor selection before granting access to it.
    RefreshSequenceScene();
    if (!IsSessionPublishableOnGameThread(GameThreadSession))
    {
        return;
    }
    const bool bCurrentSelection = Message.SelectionRevision == Sequence.SelectionRevision
        && !Sequence.Scene.SequencePath.IsEmpty();
    FString Error, Code;
    if (Message.Kind == EKind::CacheCheck || Message.Kind == EKind::CacheAccept)
    {
        const bool bAccept = Message.Kind == EKind::CacheAccept;
        if (!Sequence.bPeerSupportsSwitch || Sequence.bExitPermitted) { return; }
        const bool bCurrentContext = Message.SelectionRevision == Sequence.SelectionRevision
            && Message.ModeRevision == Sequence.ModeRevision && Message.SetRevision == NegotiatedSetRevision
            && Message.UploadId == CacheSession.GetActiveUploadId() && Message.PlayId == CacheSession.GetActivePlayId();
        if (bAccept)
        {
            if (Sequence.IntentDeadline <= 0 || !Sequence.Intent.MatchesSwitch(Message)) { return; }
        }
        else
        {
            if (Message.RequestId <= Sequence.LastCacheCheck
                || (Message.IntentId && (Message.IntentId != Sequence.Intent.IntentId
                    || Sequence.IntentDeadline <= 0 || Sequence.Intent.RequestId != 0)))
            {
                return;
            }
            // A nonzero intent passed the ownership guard above. Even if playback
            // changed, its check must finish the pending UE request with a refusal.
            if (!bCurrentContext && Message.IntentId == 0)
            {
                // Answer the old peer request without replacing the current result or intent.
                EnqueueControlReplyOnGameThread(GameThreadSession, FMtoUProtocol::EncodeCacheFollowNotice(
                    TEXT("result"), Message, TEXT("SEQUENCE_UNAVAILABLE"), TEXT("序列、对象或缓存已更改，请检查后重试。")));
                return;
            }
            Sequence.LastCacheCheck = Message.RequestId;
            BeginCacheSwitch(Message);
        }
        if (!bCurrentContext || !bCurrentSelection || !GetTimeControlView().bCanSwitchFromCache
            || !SequenceHooks.Begin || !SequenceHooks.End || !SequenceHooks.FollowFrame)
        {
            Error = TEXT("序列、对象或缓存已更改，请检查后重试。");
            Code = TEXT("SEQUENCE_UNAVAILABLE");
        }
        else if (!ValidateCommonAnchor(Error))
        {
            Code = TEXT("ANCHOR_MISMATCH");
        }
        else if (!SequenceHooks.Preflight(Message.SceneFps, Error, Code))
        {
            if (Error.IsEmpty()) { Error = TEXT("当前序列无法联动，请检查后重试。"); }
            if (Code.IsEmpty()) { Code = TEXT("SEQUENCE_UNAVAILABLE"); }
        }
        else
        {
            RefreshSequenceScene();
            if (Message.SelectionRevision != Sequence.SelectionRevision)
            {
                Error = TEXT("序列或替换对象已更改，仍保留缓存。");
                Code = TEXT("SEQUENCE_UNAVAILABLE");
            }
        }
        if (!Sequence.Intent.MatchesSwitch(Message) || Sequence.IntentDeadline <= 0) { return; }
        Sequence.Error = Error;
        Sequence.Code = Code;
        if (!Code.IsEmpty()) { Sequence.IntentDeadline = 0; }
        else if (bAccept)
        {
            Sequence.bExitPermitted = true;
            Sequence.IntentDeadline = FPlatformTime::Seconds() + 5.0;
        }
        EnqueueControlReplyOnGameThread(GameThreadSession,
            FMtoUProtocol::EncodeCacheFollowNotice(bAccept ? TEXT("confirmed") : TEXT("result"), Message, Code, Error));
        MtoUOnCacheSwitchChanged().Broadcast();
        return;
    }
    if (Message.Kind == FMtoUSequenceMessage::EKind::CameraRequest)
    {
        FString Manifest;
        if (!bCurrentSelection || !SequenceHooks.ExportCamera
            || !Message.SequencePath.Equals(Sequence.Scene.SequencePath, ESearchCase::CaseSensitive)
            || (!Sequence.Reference.SequencePath.IsEmpty()
                && !Message.SequencePath.Equals(Sequence.Reference.SequencePath, ESearchCase::CaseSensitive)))
        {
            Code = TEXT("SEQUENCE_UNAVAILABLE");
            Error = TEXT("Select the same open sequence as the camera in Maya.");
        }
        else if (CacheSession.GetState() != EMtoUCacheState::Idle)
        {
            Code = TEXT("CACHE_NOT_CLEARED");
            Error = TEXT("Return to realtime before updating the camera.");
        }
        else if (!SequenceHooks.ExportCamera(Sequence.Reference, Message.SequencePath, Manifest, Error, Code)
            || Manifest.IsEmpty())
        {
            Manifest.Reset();
            if (Code.IsEmpty()) { Code = TEXT("SEQUENCE_EVALUATION_FAILED"); }
            if (Error.IsEmpty()) { Error = TEXT("The camera could not be exported."); }
        }
        if (!Manifest.IsEmpty())
        {
            // Evaluation can synchronously change the root or replacement.
            // Publish that change first and never return the old manifest.
            RefreshSequenceScene();
            if (Message.SelectionRevision != Sequence.SelectionRevision)
            {
                Manifest.Reset();
                Code = TEXT("SEQUENCE_UNAVAILABLE");
                Error = TEXT("The selected sequence changed during export.");
            }
        }
        if (!IsSessionPublishableOnGameThread(static_cast<uint64>(Message.SessionId)))
        {
            return;
        }
        EnqueueControlReplyOnGameThread(GameThreadSession,
            FMtoUProtocol::EncodeCameraPackage(Message, Manifest, Code, Error));
        return;
    }
    if (Message.ModeRevision != Sequence.ModeRevision)
    {
        PublishSequenceState();
        return;
    }
    if (!Message.bEnabled)
    {
        if (Sequence.bPromptPending && CacheSession.GetState() != EMtoUCacheState::Idle)
        {
            ChangeSequenceState(false, TEXT("Cached Playback already owns time control."), TEXT("CACHE_NOT_CLEARED"));
        }
        else
        {
            ChangeSequenceState(false);
        }
        return;
    }
    if (CacheSession.GetState() != EMtoUCacheState::Idle)
    {
        ChangeSequenceState(false, TEXT("Return to realtime in Maya and wait for the cache to clear."),
            TEXT("CACHE_NOT_CLEARED"));
    }
    else if (!bCurrentSelection || !SequenceHooks.Begin || !SequenceHooks.End || !SequenceHooks.FollowFrame)
    {
        ChangeSequenceState(false, TEXT("Open or reselect the Level Sequence."), TEXT("SEQUENCE_UNAVAILABLE"));
    }
    else if (!ValidateCommonAnchor(Error))
    {
        ChangeSequenceState(false, Error, TEXT("ANCHOR_MISMATCH"));
    }
    else if (!Sequence.bFollowing && !SequenceHooks.Begin(Message.SceneFps, Error, Code))
    {
        ChangeSequenceState(false, Error.IsEmpty() ? TEXT("Unable to follow this sequence.") : Error,
            Code.IsEmpty() ? TEXT("SEQUENCE_UNAVAILABLE") : Code);
    }
    else if (!IsSessionPublishableOnGameThread(GameThreadSession))
    {
        SequenceHooks.End();
    }
    else
    {
        ChangeSequenceState(true);
    }
}

void FMtoULiveLinkSource::FollowDisplayedFrame(const FMtoUDisplayGroup& Displayed, int32 ModeRevision)
{
    if (ModeRevision == 0 || !Sequence.bFollowing || ModeRevision != Sequence.ModeRevision
        || !IsSessionPublishableOnGameThread(Displayed.Session))
    {
        return;
    }
    FString Error, Code;
    if (!SequenceHooks.FollowFrame(Displayed.SampleTime, Displayed.SceneFps, Error, Code))
    {
        StopSequenceFollow(Error.IsEmpty() ? TEXT("The sequence could not display this frame.") : Error,
            Code.IsEmpty() ? TEXT("SEQUENCE_EVALUATION_FAILED") : Code);
    }
}
