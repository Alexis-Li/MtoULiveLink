// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUPanelState.h"

#include "MtoULiveLinkBinding.h"
#include "MtoULiveLinkSource.h"
#include "Misc/ScopeLock.h"

namespace
{
bool SameDiagnostic(const FMtoUDiagnosticRecord& A, const FMtoUDiagnosticRecord& B)
{
    return A.SessionId == B.SessionId && A.Code == B.Code && A.RawMessage == B.RawMessage
        && A.RawDetails == B.RawDetails && A.Severity == B.Severity && A.Source == B.Source;
}

TSharedPtr<FMtoULiveLinkSource> GetPanelSource()
{
    check(IsInGameThread());
    return MtoUGetActiveLinkageSource().Pin();
}

AMtoULiveLinkActor* GetCacheActor(const TSharedPtr<FMtoULiveLinkSource>& Source)
{
    // The actor controls apply the existing publication and cache ownership gates.
    return Source ? Source->FindNegotiatedActorOnGameThread(FMtoUObjectIds::Character) : nullptr;
}
}

FMtoUPanelSessionView MtoUGetPanelSessionView()
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource())
    {
        return Source->GetPanelSessionView();
    }
    FMtoUPanelSessionView View;
    View.UnrealPluginVersion = FMtoUProtocol::PluginVersionName();
    View.ProtocolVersion = FMtoUProtocol::Version;
    return View;
}

TOptional<FMtoURealtimeMetrics> MtoUGetSessionRealtimeMetrics()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource();
    return Source ? Source->GetSessionRealtimeMetrics() : TOptional<FMtoURealtimeMetrics>();
}

FMtoUCachePlaybackView MtoUGetSessionCachePlaybackView()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource();
    const AMtoULiveLinkActor* Actor = GetCacheActor(Source);
    return Actor ? Source->GetActorCachePlaybackView(*Actor) : FMtoUCachePlaybackView();
}

bool MtoUStartSessionCachedPlayback()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource();
    const AMtoULiveLinkActor* Actor = GetCacheActor(Source);
    return Actor && Source->StartActorCachedPlayback(*Actor);
}

bool MtoUPauseSessionCachedPlayback()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource();
    const AMtoULiveLinkActor* Actor = GetCacheActor(Source);
    return Actor && Source->PauseActorCachedPlayback(*Actor);
}

bool MtoUResumeSessionCachedPlayback()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource();
    const AMtoULiveLinkActor* Actor = GetCacheActor(Source);
    return Actor && Source->ResumeActorCachedPlayback(*Actor);
}

bool MtoUStopSessionCachedPlayback()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource();
    const AMtoULiveLinkActor* Actor = GetCacheActor(Source);
    return Actor && Source->StopActorCachedPlayback(*Actor);
}

bool MtoUSeekSessionCachedPlayback(int32 SourceFrame)
{
    const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource();
    const AMtoULiveLinkActor* Actor = GetCacheActor(Source);
    return Actor && Source->SeekActorCachedPlayback(*Actor, SourceFrame);
}

bool MtoUSetSessionCachedLoopEnabled(bool bEnabled)
{
    const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource();
    const AMtoULiveLinkActor* Actor = GetCacheActor(Source);
    return Actor && Source->SetActorCachedLoop(*Actor, bEnabled);
}

bool MtoURequestEndPreview(FString& OutError, FString& OutErrorCode)
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = GetPanelSource())
    {
        return Source->RequestEndPreview(OutError, OutErrorCode);
    }
    OutError = TEXT("The MtoU_LiveLink listener is unavailable.");
    OutErrorCode = TEXT("SOURCE_UNAVAILABLE");
    return false;
}

FMtoUPanelSessionView FMtoULiveLinkSource::GetPanelSessionView() const
{
    check(IsInGameThread());
    FMtoUPanelSessionView View;
    View.UnrealPluginVersion = FMtoUProtocol::PluginVersionName();
    View.ProtocolVersion = FMtoUProtocol::Version;
    View.TimeControl = GetTimeControlView();
    bool bShowObjects = false;
    {
        FScopeLock Lock(&DiagnosticMutex);
        View.ListenerState = ListenerState;
        View.bSourceActive = ListenerState != EMtoUListenerState::Stopped;
        View.Port = BoundPort;
        View.ListenerErrorCode = ListenerErrorCode;
        View.ListenerRawError = ListenerRawError;
        View.Phase = PanelPhase;
        View.bConnected = View.bSourceActive && PanelPhase == EMtoUSessionPhase::Connected;
        View.TimeControl.bConnected = View.bConnected;
        View.bEverConnected = bEverConnected;
        View.LastDiagnostic = LastDiagnostic;
        View.LastEndReason = LastEndReason;
        View.MayaPluginVersion = MayaPluginVersion;
        View.DiagnosticRevision = DiagnosticRevision;
        bShowObjects = GameThreadSession == LatestSessionId
            && (View.bConnected || PanelPhase == EMtoUSessionPhase::Validating
                || PanelPhase == EMtoUSessionPhase::Reconnecting);
    }
    if (bShowObjects)
    {
        for (const FMtoUSessionObject& Object : SessionObjects)
        {
            FMtoUSessionObjectSummary& Summary = View.Objects.AddDefaulted_GetRef();
            Summary.ObjectId = Object.ObjectId;
            Summary.Workflow = Object.Workflow;
            Summary.Actor = Object.Actor;
            if (const AMtoULiveLinkActor* Actor = Object.Actor.Get())
            {
                Summary.ActorLabel = Actor->GetActorNameOrLabel();
                Summary.ActorPath = Actor->GetPathName();
                if (const UMtoULiveLinkBinding* Binding = Actor->GetBinding())
                {
                    Summary.BindingName = Binding->GetName();
                }
                Summary.ConnectionState = Actor->GetConnectionState();
                Summary.DisplayTarget = Actor->GetDisplayTarget();
            }
        }
    }
    return View;
}

void FMtoULiveLinkSource::SetListenerState(EMtoUListenerState State, uint16 Port, const FString& Error)
{
    FScopeLock Lock(&DiagnosticMutex);
    if (State == EMtoUListenerState::Stopped)
    {
        Port = BoundPort;
    }
    if (ListenerState == State && BoundPort == Port && ListenerRawError == Error)
    {
        return;
    }
    ListenerState = State;
    BoundPort = Port;
    ListenerErrorCode = State == EMtoUListenerState::Failed ? TEXT("LISTENER_START_FAILED") : TEXT("");
    ListenerRawError = Error;
    if (State == EMtoUListenerState::Failed)
    {
        LastDiagnostic = {0, ListenerErrorCode, Error, {}, EMtoUDiagnosticSeverity::Error, TEXT("Listener")};
    }
    else if (State == EMtoUListenerState::Listening && LastDiagnostic.Code == TEXT("LISTENER_START_FAILED"))
    {
        LastDiagnostic = {};
    }
    ++DiagnosticRevision;
}

void FMtoULiveLinkSource::BeginPanelSession(uint64 SessionId, bool bReconnecting)
{
    FScopeLock Lock(&DiagnosticMutex);
    LatestSessionId = SessionId;
    PanelPhase = bReconnecting ? EMtoUSessionPhase::Reconnecting : EMtoUSessionPhase::Validating;
    MayaPluginVersion.Reset();
    ++DiagnosticRevision;
}

void FMtoULiveLinkSource::NotePanelMayaVersion(uint64 SessionId, const FString& Version)
{
    FScopeLock Lock(&DiagnosticMutex);
    if (SessionId == LatestSessionId && MayaPluginVersion != Version)
    {
        MayaPluginVersion = Version;
        ++DiagnosticRevision;
    }
}

void FMtoULiveLinkSource::SetPanelNegotiationPhase(uint64 SessionId, EMtoUSessionPhase Phase)
{
    FScopeLock Lock(&DiagnosticMutex);
    if (SessionId == LatestSessionId && SessionId != LastEndReasonSessionId && PanelPhase != Phase)
    {
        PanelPhase = Phase;
        ++DiagnosticRevision;
    }
}

void FMtoULiveLinkSource::NotePanelConnected(uint64 SessionId, const FMtoUDiagnosticRecord& Warning)
{
    FScopeLock Lock(&DiagnosticMutex);
    if (SessionId != LatestSessionId || LastEndReasonSessionId == SessionId)
    {
        return;
    }
    PanelPhase = EMtoUSessionPhase::Connected;
    bEverConnected = true;
    LastEndReason = {};
    LastEndReasonSessionId = 0;
    bLastEndReasonExplicit = false;
    if (LastDiagnostic.SessionId <= SessionId)
    {
        if (!Warning.IsEmpty())
        {
            LastDiagnostic = Warning;
        }
        else if (LastDiagnostic.SessionId < SessionId
            && LastDiagnostic.Severity == EMtoUDiagnosticSeverity::Error)
        {
            LastDiagnostic = {};
        }
    }
    ++DiagnosticRevision;
}

void FMtoULiveLinkSource::NotePanelObjectsChanged(uint64 SessionId)
{
    FScopeLock Lock(&DiagnosticMutex);
    if (SessionId == LatestSessionId)
    {
        ++DiagnosticRevision;
    }
}

void FMtoULiveLinkSource::RecordDiagnostic(const FMtoUDiagnosticRecord& Record, bool bRejectedSecondary)
{
    FScopeLock Lock(&DiagnosticMutex);
    if ((bRejectedSecondary || Record.SessionId == LatestSessionId)
        && Record.SessionId >= LastDiagnostic.SessionId && !SameDiagnostic(Record, LastDiagnostic))
    {
        LastDiagnostic = Record;
        ++DiagnosticRevision;
    }
}

void FMtoULiveLinkSource::RecordSessionEnd(const FMtoUDiagnosticRecord& Record, bool bExplicit)
{
    FScopeLock Lock(&DiagnosticMutex);
    // Keep the first concrete reason. An explicit report may still replace
    // the transport fallback if the worker closed before cleanup finished.
    if (Record.SessionId == 0 || Record.SessionId != LatestSessionId
        || Record.SessionId < LastEndReasonSessionId
        || (Record.SessionId == LastEndReasonSessionId && (bLastEndReasonExplicit || !bExplicit)))
    {
        return;
    }
    LastEndReason = Record;
    LastEndReasonSessionId = Record.SessionId;
    bLastEndReasonExplicit = bExplicit;
    PanelPhase = Record.Severity == EMtoUDiagnosticSeverity::Error
        ? EMtoUSessionPhase::Error : EMtoUSessionPhase::Ended;
    // A refused second client may be the newest diagnostic even while the
    // main client still owns the phase and its own end reason.
    if (Record.SessionId >= LastDiagnostic.SessionId)
    {
        LastDiagnostic = Record;
    }
    ++DiagnosticRevision;
}

FMtoUDiagnosticRecord FMtoULiveLinkSource::GetSessionEndReason(uint64 SessionId) const
{
    FScopeLock Lock(&DiagnosticMutex);
    return LastEndReasonSessionId == SessionId ? LastEndReason : FMtoUDiagnosticRecord();
}

void FMtoULiveLinkSource::RecordLinkageRefusal(const FString& Code, const FString& Error)
{
    check(IsInGameThread());
    const uint64 SessionId = static_cast<uint64>(LinkageSession.GetSessionId());
    RecordDiagnostic({SessionId, Code, Error, {}, EMtoUDiagnosticSeverity::Warning, TEXT("Linkage")});
}
