// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoULiveLinkSource.h"

#include "MtoULiveLinkActor.h"
#include "MtoUCharacterComposition.h"
#include "MtoULiveLinkBinding.h"
#include "MtoUConnectionNegotiator.h"
#include "MtoUPreviewRemapAsset.h"

#include "Animation/AnimCurveTypes.h"
#include "Animation/AttributesRuntime.h"
#include "Animation/MorphTarget.h"
#include "Components/SkeletalMeshComponent.h"
#include "CoreGlobals.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformProcess.h"
#include "HAL/RunnableThread.h"
#include "ILiveLinkClient.h"
#include "IPAddress.h"
#include "Misc/ScopeLock.h"
#include "ReferenceSkeleton.h"
#include "Roles/LiveLinkAnimationRole.h"
#include "LiveLinkInstance.h"
#include "LiveLinkSourceSettings.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "UObject/UObjectIterator.h"

DEFINE_LOG_CATEGORY_STATIC(LogMtoULiveLinkSource, Log, All);

namespace
{
// Live Link frame metadata key carrying one linkage publication's generation.
const FName MtoULinkageGenerationKey(TEXT("MtoU.LinkageGeneration"));

// Generations are game-thread-only and do not repeat across reconnects or sources.
uint64 GNextRealtimeGeneration = 0;
constexpr double RealtimeRateWindowSeconds = 1.0;
constexpr double StructuralRootEvidenceBudgetSeconds = 1.5;

void TrimRealtimeRateWindow(TRingBuffer<double>& Timestamps, double Now)
{
    while (!Timestamps.IsEmpty() && Timestamps.First() <= Now - RealtimeRateWindowSeconds)
    {
        Timestamps.PopFront();
    }
}

/** Raise a queue peak the worker and the game thread both report to. */
void NoteQueuePeak(TAtomic<int32>& Peak, int32 Value)
{
    int32 Seen = Peak.Load();
    while (Value > Seen && !Peak.CompareExchange(Seen, Value))
    {
    }
}

/**
 * The worker refused a connection over its protocol version. This is the one
 * place that holds both releases: a Maya component of another release may be
 * too old to show Unreal's, so the Output Log names them both. An item the
 * peer did not provide reads "unknown".
 */
void LogVersionRefusal(int32 MayaProtocolVersion, const FString& MayaPluginVersion)
{
    const auto Release = [](const FString& Version)
    {
        return Version.IsEmpty() ? FString(TEXT("unknown")) : Version;
    };
    UE_LOG(LogMtoULiveLinkSource, Warning,
        TEXT("Refused a connection of another protocol version. Maya: plugin %s, protocol %d. "
             "Unreal: plugin %s, protocol %d. Install both components from one release and "
             "restart Maya and Unreal."),
        *Release(MayaPluginVersion), MayaProtocolVersion,
        *Release(FMtoUProtocol::PluginVersionName()), FMtoUProtocol::Version);
}
}

namespace
{
constexpr int32 ReceiveBufferSize = 64 * 1024;
constexpr int32 IdleWaitMilliseconds = 5;
constexpr int32 BindRetryMilliseconds = 100;

void CloseSocket(ISocketSubsystem& SocketSubsystem, FSocket*& Socket)
{
    if (Socket)
    {
        Socket->Close();
        SocketSubsystem.DestroySocket(Socket);
        Socket = nullptr;
    }
}

// A failed send is retried only while the socket cannot take more bytes yet;
// any other error means the peer reset or aborted the connection. The
// connection state cannot tell: it reports a reset socket as connected for
// seconds after its last activity, and again whenever the socket polls ready.
bool SendPacket(
    ISocketSubsystem& SocketSubsystem,
    FSocket& Socket,
    const TArray<uint8>& Packet,
    const TAtomic<bool>& bStopping,
    TFunction<bool()> MayContinue, bool* bTimedOut, bool* bPacketStarted, ESocketErrors& OutSocketError)
{
    int32 Offset = 0;
    const double SendDeadline = FPlatformTime::Seconds() + 5.0;
    while (Offset < Packet.Num() && !bStopping.Load()
        && FPlatformTime::Seconds() < SendDeadline && (!MayContinue || MayContinue()))
    {
        int32 Sent = 0;
        const bool bSent = Socket.Send(Packet.GetData() + Offset,
            FMath::Min(Packet.Num() - Offset, ReceiveBufferSize), Sent);
        if (!bSent)
        {
            OutSocketError = SocketSubsystem.GetLastErrorCode();
            if (OutSocketError != SE_EWOULDBLOCK)
            {
                return false;
            }
        }
        if (bSent && Sent > 0)
        {
            Offset += Sent;
            *bPacketStarted = true;
        }
        else
        {
            Socket.Wait(
                ESocketWaitConditions::WaitForWrite,
                FTimespan::FromMilliseconds(IdleWaitMilliseconds));
        }
    }
    if (bTimedOut) { *bTimedOut = Offset < Packet.Num() && FPlatformTime::Seconds() >= SendDeadline; }
    return Offset == Packet.Num();
}

TWeakPtr<FMtoULiveLinkSource> GActiveSource;
#if WITH_DEV_AUTOMATION_TESTS
// Test-only hold on worker disconnect cleanup (see header). Defaults off, so
// production and ordinary automation never observe it.
TAtomic<bool> GDeferStreamingSessionEndCleanup{false};
// Test-only record of the actors that ask for a session end (see header).
TFunction<void(const AMtoULiveLinkActor&)> GStreamingSessionEndProbe;
#endif
}

FName MtoUSubjectNameForObject(const FString& ObjectId)
{
    // The primary keeps the subject every v9 and v10 display evaluates; the
    // second object of a set publishes under its own name, so no display of
    // one object can read the other's values.
    return ObjectId == FMtoUObjectIds::Secondary
        ? FName(TEXT("MtoU_Secondary"))
        : FName(TEXT("MtoU_Character"));
}

TSharedPtr<FMtoULiveLinkSource> MtoUSetActiveSource(TSharedPtr<FMtoULiveLinkSource> Source)
{
    check(IsInGameThread());
    TSharedPtr<FMtoULiveLinkSource> Previous = GActiveSource.Pin();
    GActiveSource = Source;
    return Previous;
}

TWeakPtr<FMtoULiveLinkSource> MtoUGetActiveLinkageSource()
{
    return GActiveSource;
}

void MtoURequestStreamingSessionEnd(const AMtoULiveLinkActor& Requester, EMtoUSessionEndReason Reason)
{
    check(IsInGameThread());
#if WITH_DEV_AUTOMATION_TESTS
    if (GStreamingSessionEndProbe)
    {
        GStreamingSessionEndProbe(Requester);
    }
#endif
    if (const TSharedPtr<FMtoULiveLinkSource> Source = GActiveSource.Pin())
    {
        Source->RequestStreamingSessionEnd(Requester, Reason);
    }
}
#if WITH_DEV_AUTOMATION_TESTS
void MtoUSetDeferStreamingSessionEndCleanup(bool bDefer)
{
    GDeferStreamingSessionEndCleanup.Store(bDefer);
}

void MtoUSetStreamingSessionEndProbe(TFunction<void(const AMtoULiveLinkActor& Requester)> Probe)
{
    check(IsInGameThread());
    GStreamingSessionEndProbe = MoveTemp(Probe);
}

namespace
{
TFunction<bool(EMtoULinkageApplyStage, const FString&, const FString&)> GLinkageApplyProbe;
}

void MtoUSetLinkageApplyProbe(
    TFunction<bool(EMtoULinkageApplyStage Stage, const FString& ObjectId, const FString& Generation)> Probe)
{
    check(IsInGameThread());
    GLinkageApplyProbe = MoveTemp(Probe);
}
#endif

void MtoUNotifyEditorWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources)
{
    (void)bSessionEnded;
    (void)bCleanupResources;
    // PIE worlds never host a discoverable target and EditorPreview worlds
    // never negotiate a session, so only Editor worlds can end one here.
    if (!World || World->WorldType != EWorldType::Editor)
    {
        return;
    }
    // Each Binding actor of the world asks like any other requester, so a
    // session that streams none of them keeps running.
    for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
    {
        if (!It->HasAnyFlags(RF_ClassDefaultObject) && It->GetWorld() == World)
        {
            MtoURequestStreamingSessionEnd(**It, EMtoUSessionEndReason::SubjectChanged);
        }
    }
}

FMtoULiveLinkSource::FMtoULiveLinkSource(uint16 InPort)
    : ConfiguredPort(InPort)
    , Status(TEXT("Starting listener..."))
{
    CacheSession.SetPublish([this](const FMtoUFrameMessage& Frame) -> bool
    {
        return PublishFrameOnGameThread(Frame);
    });
    CacheSession.SetProgressSink(
        [this](int32 PlayId, int32 AppliedFrames)
    {
        const uint64 SessionId = GameThreadSession;
        if (SessionId == 0 || !IsSessionPublishableOnGameThread(SessionId))
        {
            return;
        }
        FMtoUOutgoing Reply;
        Reply.SessionId = SessionId;
        Reply.Packet = FMtoUProtocol::EncodeCacheProgress(PlayId, AppliedFrames);
        OutgoingReplies.Enqueue(MoveTemp(Reply));
    });
    // The linkage session answers through the same ordered reply queue the
    // cache outcomes use, so one connection never interleaves two writers.
    LinkageSession.SendReply = [this](TArray<uint8>&& Packet, bool bControl)
    {
        SendLinkageControlPacketOnGameThread(MoveTemp(Packet), bControl);
    };
    LinkageSession.DiagnosticSink = [this](int32 SessionId, const FString& Code, const FString& Message,
        const FString& Details)
    {
        const EMtoUDiagnosticSeverity Severity = Code == TEXT("RECOVERY_REFUSED") || Code == TEXT("LINKAGE_APPLY_FAILED")
            ? EMtoUDiagnosticSeverity::Error : EMtoUDiagnosticSeverity::Warning;
        RecordDiagnostic({static_cast<uint64>(SessionId), Code, Message, Details, Severity, TEXT("Linkage")});
    };
    // Every entry, from the editor or from Maya, is refused before any writer
    // is borrowed while Cached Playback holds the connection. Both wire and
    // editor entries reach this guard after Source applies earlier controls.
    LinkageSession.EntryGuard = [this](FString& OutCode, FString& OutError)
    {
        if (CacheSession.GetState() == EMtoUCacheState::Idle)
        {
            return true;
        }
        OutCode = TEXT("CACHE_NOT_CLEARED");
        OutError = TEXT("Cached Playback holds the connection; return to realtime in Maya and wait for the cache to clear.");
        return false;
    };
    StartListener();
}

bool FMtoULiveLinkSource::RequestLinkageEnter(int32 ModeRevision, FString& OutError)
{
    FString ErrorCode;
    return RequestLinkageEnter(ModeRevision, OutError, ErrorCode);
}

bool FMtoULiveLinkSource::RequestLinkageEnter(int32 ModeRevision, FString& OutError, FString& OutCode)
{
    check(IsInGameThread());
    // Revalidate mode and revision AFTER queued peer controls, before starting
    // BeginTakeover. Draining from its guard would reenter an in-progress mode.
    LeavesTakenBeforeUpdate += DrainTimeControlsOnGameThread();
    {
        FScopeLock Lock(&RestartMutex);
        if (Restart.IsActive() || (Restart.Phase == FMtoURestartOperation::EPhase::Stopped
            && Restart.ActiveSession == GameThreadSession))
        {
            OutCode = TEXT("LINKAGE_NOT_ACTIVE");
            OutError = TEXT("The streaming session is ending or reconnecting.");
            return false;
        }
    }
    return LinkageSession.RequestEnter(ModeRevision, OutError, OutCode);
}

bool FMtoULiveLinkSource::RequestLinkageLeave(
    const FString& Target, int32 ModeRevision, FString& OutError, FString& OutCode)
{
    check(IsInGameThread());
    if (LinkageSession.RequestLeave(Target, ModeRevision, OutError, OutCode))
    {
        return true;
    }
    RecordLinkageRefusal(OutCode, OutError);
    return false;
}

FMtoUTimeControlView FMtoULiveLinkSource::GetTimeControlView() const
{
    check(IsInGameThread());
    const FMtoULinkageView Linkage = LinkageSession.GetView();
    FMtoUTimeControlView View;
    View.bConnected = bSourceValid.Load()
        && IsSessionPublishableOnGameThread(GameThreadSession)
        && !SessionObjects.IsEmpty() && SessionObjects.Num() == SetObjects.Num();
    View.bTransitioning = Linkage.bTransitioning;
    View.bTakeoverHeld = Linkage.bTakeoverHeld;
    View.ModeRevision = Linkage.Identity.ModeRevision;
    if (CacheSession.GetState() != EMtoUCacheState::Idle)
    {
        View.Authority = EMtoUTimeAuthority::Cache;
    }
    else if (Linkage.Mode == TEXT("linkage"))
    {
        View.Authority = EMtoUTimeAuthority::Sequence;
    }
    return View;
}

TOptional<FMtoURealtimeMetrics> MtoUGetRealtimeMetrics(const AMtoULiveLinkActor& Actor)
{
    const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin();
    return Source ? Source->GetRealtimeMetrics(Actor) : TOptional<FMtoURealtimeMetrics>();
}

TOptional<FMtoURealtimeMetrics> FMtoULiveLinkSource::GetRealtimeMetrics(const AMtoULiveLinkActor& Actor) const
{
    check(IsInGameThread());
    if (!Actor.IsInLiveLinkSet()
        || !ParticipatingActors.ContainsByPredicate([&Actor](const TWeakObjectPtr<AMtoULiveLinkActor>& Participant)
            { return Participant.Get() == &Actor; }))
    {
        return {};
    }
    return GetSessionRealtimeMetrics();
}

TOptional<FMtoURealtimeMetrics> FMtoULiveLinkSource::GetSessionRealtimeMetrics() const
{
    const FMtoUTimeControlView Time = GetTimeControlView();
    if (!Time.bConnected || Time.bTransitioning || Time.Authority != EMtoUTimeAuthority::Maya
        || !ParticipatingActors.ContainsByPredicate([](const TWeakObjectPtr<AMtoULiveLinkActor>& Participant)
            { const AMtoULiveLinkActor* Actor = Participant.Get(); return Actor && Actor->IsInLiveLinkSet(); }))
    {
        return {};
    }

    FMtoURealtimeTiming Parse;
    {
        FScopeLock Lock(&PendingMutex);
        FScopeLock DiagnosticLock(&DiagnosticMutex);
        if (CurrentWorkerSession != GameThreadSession || PanelPhase != EMtoUSessionPhase::Connected)
        {
            return {};
        }
        Parse = RealtimeParseTiming;
    }
    return FMtoURealtimeMetrics{
        Parse, RealtimeRetargetTiming, RealtimeApplyTiming, EditorFrames,
        RecentApplications.Num(), RecentEditorFrames.Num()};
}

void FMtoULiveLinkSource::ClearRealtimeApplications()
{
    FirstRealtimeGeneration = 0;
    DisplayApplications.Reset();
    RecentApplications.Reset();
    ClearRealtimePeerMetrics();
}

void FMtoULiveLinkSource::ClearRealtimePeerMetrics()
{
    bHaveRealtimeApplySample = false;
    NextRealtimeMetricsSeconds = 0.0;
    FScopeLock Lock(&PendingMutex);
    PendingRealtimeMetrics.Reset();
}

void FMtoULiveLinkSource::UpdateRealtimePeerMetrics(double Now)
{
    if (RealtimeMetricsSession == 0 || RealtimeMetricsSession != GameThreadSession
        || Now < NextRealtimeMetricsSeconds || !CacheSession.AcceptsLiveFrames()
        || bWorkerLinkageActive.Load() || bWorkerLinkageAwaitingPeer.Load())
    {
        return;
    }
    const FMtoUTimeControlView Time = GetTimeControlView();
    if (!Time.bConnected || Time.bTransitioning || Time.Authority != EMtoUTimeAuthority::Maya)
    {
        if (NextRealtimeMetricsSeconds != 0.0)
        {
            ClearRealtimePeerMetrics();
        }
        return;
    }
    // Wait for the first full one-second FPS window of the ready epoch.
    const bool bFirstWindow = NextRealtimeMetricsSeconds == 0.0;
    NextRealtimeMetricsSeconds = Now + RealtimeRateWindowSeconds;
    if (bFirstWindow)
    {
        return;
    }

    RealtimeMetricsModeRevision = Time.ModeRevision;
    FMtoUOutgoing Reply;
    Reply.SessionId = GameThreadSession;
    const TOptional<double> ApplyMs = bHaveRealtimeApplySample
        ? TOptional<double>(RealtimeApplyTiming.LatestSeconds * 1000.0) : TOptional<double>();
    Reply.Packet = FMtoUProtocol::EncodeRealtimeMetrics(static_cast<int32>(GameThreadSession),
        NegotiatedSetRevision, RecentEditorFrames.Num(), ApplyMs);
    FScopeLock Lock(&PendingMutex);
    if (CurrentWorkerSession == GameThreadSession)
    {
        PendingRealtimeMetrics = MoveTemp(Reply);
    }
}

void FMtoULiveLinkSource::NoteRealtimeDisplayApplication(
    USkeletalMeshComponent& Display, uint64 Generation, double StartedSeconds)
{
    check(IsInGameThread());
    if (FirstRealtimeGeneration == 0 || Generation < FirstRealtimeGeneration
        || Generation <= LastAppliedGeneration
        || !ParticipatingActors.Contains(Cast<AMtoULiveLinkActor>(Display.GetOwner())))
    {
        return;
    }

    FDisplayApplication& Application = DisplayApplications.FindOrAdd(&Display);
    if (Application.Generation >= Generation)
    {
        return;
    }
    Application = {Generation, StartedSeconds};

    // The set counts once, when every animation display actually shows this
    // generation. A newer evaluation can supersede any held, incomplete set.
    double FirstStart = StartedSeconds;
    const auto HasApplied = [&](USkeletalMeshComponent* Candidate)
    {
        const FDisplayApplication* Applied = Candidate ? DisplayApplications.Find(Candidate) : nullptr;
        if (!Applied || !Candidate->IsRegistered() || Applied->Generation != Generation)
        {
            return false;
        }
        FirstStart = FMath::Min(FirstStart, Applied->StartedSeconds);
        return true;
    };
    for (const FMtoUSessionObject& Object : SessionObjects)
    {
        const AMtoULiveLinkActor* Actor = Object.Actor.Get();
        if (!Actor || !HasApplied(Actor->GetSkeletalMeshComponent()))
        {
            return;
        }
        for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : Actor->GetCharacterPartComponents())
        {
            if (!HasApplied(Part.Get()))
            {
                return;
            }
        }
    }
    const double Now = FPlatformTime::Seconds();
    LastAppliedGeneration = Generation;
    RealtimeApplyTiming.Add(Now - FirstStart);
    bHaveRealtimeApplySample = true;
    RecentApplications.Add(Now);
}

FMtoULiveLinkSource::~FMtoULiveLinkSource()
{
    StopListener();
}

bool FMtoULiveLinkSource::OwnsActorCache(const AMtoULiveLinkActor& Actor) const
{
    check(IsInGameThread());
    if (!IsSessionPublishableOnGameThread(GameThreadSession))
    {
        return false;
    }
    // Cached Playback keeps the single-character contract: only the primary
    // of a one-object set owns the session's cache.
    return SessionObjects.Num() == 1 && SetObjects.Num() == 1
        && SessionObjects[0].Actor.Get() == &Actor;
}

FMtoUCachePlaybackView FMtoULiveLinkSource::GetActorCachePlaybackView(
    const AMtoULiveLinkActor& Actor) const
{
    FMtoUCachePlaybackView View;
    if (OwnsActorCache(Actor))
    {
        View = CacheSession.GetView();
        View.bConnected = true;
    }
    return View;
}

bool FMtoULiveLinkSource::StartActorCachedPlayback(const AMtoULiveLinkActor& Actor)
{
    if (!GetActorCachePlaybackView(Actor).CanPlay())
    {
        return false;
    }
    const FMtoUCacheTransition Transition = CacheSession.StartLocalPlayback();
    ApplyCacheTransitionOnGameThread(GameThreadSession, Transition);
    return Transition.bAccepted;
}

bool FMtoULiveLinkSource::StopActorCachedPlayback(const AMtoULiveLinkActor& Actor)
{
    if (!GetActorCachePlaybackView(Actor).CanStop())
    {
        return false;
    }
    const FMtoUCacheTransition Transition = CacheSession.StopLocalPlayback();
    ApplyCacheTransitionOnGameThread(GameThreadSession, Transition);
    return Transition.bAccepted;
}

// The interactive actions below exist only on this Binding actor: Maya sends no
// playback command. A refused one therefore stays a local prompt in the actor
// row and is never reported to Maya as a peer outcome.
bool FMtoULiveLinkSource::PauseActorCachedPlayback(const AMtoULiveLinkActor& Actor)
{
    if (!GetActorCachePlaybackView(Actor).CanPause())
    {
        return false;
    }
    const FMtoUCacheTransition Transition = CacheSession.PauseLocalPlayback();
    if (Transition.bAccepted)
    {
        ApplyCacheTransitionOnGameThread(GameThreadSession, Transition);
    }
    return Transition.bAccepted;
}

bool FMtoULiveLinkSource::ResumeActorCachedPlayback(const AMtoULiveLinkActor& Actor)
{
    if (!GetActorCachePlaybackView(Actor).CanResume())
    {
        return false;
    }
    const FMtoUCacheTransition Transition = CacheSession.ResumeLocalPlayback();
    if (Transition.bAccepted)
    {
        ApplyCacheTransitionOnGameThread(GameThreadSession, Transition);
    }
    return Transition.bAccepted;
}

bool FMtoULiveLinkSource::SeekActorCachedPlayback(const AMtoULiveLinkActor& Actor, int32 SourceFrame)
{
    if (!GetActorCachePlaybackView(Actor).CanSeek())
    {
        return false;
    }
    // A refused seek carries its reason in the session's error details, so the
    // actor row can prompt with the requested frame and the sampled range.
    const FMtoUCacheTransition Transition = CacheSession.SeekLocalPlayback(SourceFrame);
    if (Transition.bAccepted)
    {
        // A corrected seek resolves the prior seek warning for this session.
        {
            FScopeLock Lock(&DiagnosticMutex);
            if (LastDiagnostic.SessionId == GameThreadSession && LastDiagnostic.Source == TEXT("Cache")
                && (LastDiagnostic.Code == TEXT("CACHE_SEEK_INVALID") || LastDiagnostic.Code == TEXT("CACHE_SEEK_FAILED")))
            {
                LastDiagnostic = {};
                ++DiagnosticRevision;
            }
        }
        ApplyCacheTransitionOnGameThread(GameThreadSession, Transition);
    }
    else if (!Transition.ErrorCode.IsEmpty())
    {
        RecordDiagnostic({GameThreadSession, Transition.ErrorCode, Transition.Details, {},
            EMtoUDiagnosticSeverity::Warning, TEXT("Cache")});
    }
    return Transition.bAccepted;
}

bool FMtoULiveLinkSource::SetActorCachedLoop(const AMtoULiveLinkActor& Actor, bool bEnabled)
{
    if (!GetActorCachePlaybackView(Actor).CanSeek())
    {
        return false;
    }
    const FMtoUCacheTransition Transition = CacheSession.SetLocalLoop(bEnabled);
    if (Transition.bAccepted)
    {
        ApplyCacheTransitionOnGameThread(GameThreadSession, Transition);
    }
    return Transition.bAccepted;
}

void FMtoULiveLinkSource::ReceiveClient(ILiveLinkClient* InClient, FGuid InSourceGuid)
{
    check(IsInGameThread());
    Client = InClient;
    SourceGuid = InSourceGuid;
    for (FMtoUSessionObject& Object : SessionObjects)
    {
        Object.SubjectKey = FLiveLinkSubjectKey(SourceGuid, MtoUSubjectNameForObject(Object.ObjectId));
    }
}

void FMtoULiveLinkSource::InitializeSettings(ULiveLinkSourceSettings* Settings)
{
    if (Settings)
    {
        Settings->Mode = ELiveLinkSourceMode::Latest;
    }
}

void FMtoULiveLinkSource::Update()
{
    check(IsInGameThread());

    // Maya's leave_linkage messages this update takes off the intake queue;
    // the worker drops frames behind them until the mirror below shows what
    // they did.
    int32 LeavesTaken = LeavesTakenBeforeUpdate;
    LeavesTakenBeforeUpdate = 0;
    uint64 DisconnectedSession = 0;
    while (DisconnectedSessions.Dequeue(DisconnectedSession))
    {
        EndStreamingSessionOnGameThread(DisconnectedSession);
    }

    // The greeting is answered before any object is negotiated, so the intake
    // runs ahead of the init handling and the acknowledgement always reaches
    // the peer before a negotiation reply.
    TickRestartOnGameThread();
    DrainLinkageHellosOnGameThread();

    TArray<FMtoUPendingInit> Inits;
    {
        FScopeLock Lock(&PendingMutex);
        Inits = MoveTemp(PendingInits);
        PendingInits.Reset();
    }
    for (FMtoUPendingInit& Init : Inits)
    {
        // An init of a session the worker left, or one an end request already
        // closed (an explicit refresh replaces the display right after it),
        // never negotiates; only a newer session may stream the newer
        // revision.
        if (!IsCurrentSession(Init.SessionId) || Init.SessionId == EndedSession)
        {
            continue;
        }
        GameThreadSession = Init.SessionId;
        // A refused object ends the whole set: the rest of its inits are not
        // negotiated against a connection that is closing.
        if (!HandleInitOnGameThread(MoveTemp(Init.Message)))
        {
            break;
        }
    }
    if (GameThreadSession && !ProtectedSubjects.IsEmpty() && !ValidateSubjectsOnGameThread())
    {
        RequestSessionEndOnGameThread(GameThreadSession, EMtoUSessionEndReason::SubjectChanged);
    }
    ReflectRestartOnGameThread();
    LeavesTaken += DrainTimeControlsOnGameThread();
    TickCacheOnGameThread();

    // A display of the set evaluates only its subject: a Sequencer restoring
    // what a muted track saved before the takeover (an earlier anim instance
    // with its evaluation stopped) would otherwise freeze it on an old frame.
    // Only while the takeover holds the writers: once they are handed back,
    // the restored animation owns the display again.
    if (LinkageSession.GetView().bTakeoverHeld)
    {
        for (const TWeakObjectPtr<AMtoULiveLinkActor>& Actor : ParticipatingActors)
        {
            if (AMtoULiveLinkActor* Participant = Actor.Get())
            {
                if (const int32 Restored = Participant->RestoreLiveLinkEvaluation())
                {
                    UE_LOG(LogMtoULiveLinkSource, Log,
                        TEXT("%s: %d display(s) evaluate the Live Link subject again."),
                        *Participant->GetName(), Restored);
                }
            }
        }
    }

    // Linkage intake and pump: the control messages and the staged pose groups
    // follow the greeting, and the camera/time pump asks the editor for the
    // current target on its bounded cadence.
    {
        // A confirmed removal of the second object runs before any group of
        // the old set is staged, so none of them is published any more.
        FString RemovedObjectId;
        int32 RemovalSetRevision = 0;
        if (LinkageSession.ConsumeRemovalRequest(RemovedObjectId, RemovalSetRevision))
        {
            RemoveSecondaryObjectOnGameThread(RemovedObjectId, RemovalSetRevision);
        }
    }
    IntakeLinkageGroupsOnGameThread();
    // The editor is asked for the current target before published work is
    // resolved, at once while a group waits for its commit: a pause, jump,
    // cut or edit that happened since the group was published cancels it
    // before any display commits it or any evidence confirms it.
    LinkageSession.Tick(FPlatformTime::Seconds(), PendingApplication.IsSet());
    CommitLinkageGroupOnGameThread();
    HoldLinkageDisplaysOnGameThread(
        LinkageSession.GetView().Mode == TEXT("linkage")
        || PendingApplication.IsSet()
        || !RestoreGeneration.IsEmpty());
    // The worker reads this mirror to refuse cache work and live frames that
    // contradict the current time authority.
    bWorkerLinkageActive.Store(LinkageSession.GetView().Mode == TEXT("linkage"));
    bWorkerLinkageAwaitingPeer.Store(LinkageSession.GetView().bTransitioning);
    // Only once the mirror shows what the leaves did may the worker refuse
    // frames again: an applied exit accepts them, a refused one keeps linkage,
    // and a dead session's exit leaves realtime.
    if (LeavesTaken > 0)
    {
        WorkerLinkageLeavesPending -= LeavesTaken;
    }
    if (const int32 FailedRestoreSession = LinkageSession.ConsumeSessionEndRequest())
    {
        // A failed restore ended the session rather than hiding the residual;
        // it ends the session whose restore failed and no other.
        const FMtoULinkageView Linkage = LinkageSession.GetView();
        RequestSessionEndOnGameThread(static_cast<uint64>(FailedRestoreSession),
            EMtoUSessionEndReason::Failure, Linkage.RecoveryResidual.IsEmpty() ? Linkage.Error : Linkage.RecoveryResidual);
    }

    // While a cache owns this session, ordinary live frames must neither
    // mutate the cache nor overwrite local playback; drop them and their
    // stale pending slots silently.
    const double Now = FPlatformTime::Seconds();
    if (GameThreadSession != 0 && GameThreadSession != EndedSession && LastEditorFrame != GFrameCounter)
    {
        LastEditorFrame = GFrameCounter;
        ++EditorFrames;
        RecentEditorFrames.Add(Now);
    }
    TrimRealtimeRateWindow(RecentEditorFrames, Now);
    TrimRealtimeRateWindow(RecentApplications, Now);
    if (FirstRealtimeGeneration != 0 && (!CacheSession.AcceptsLiveFrames() || bWorkerLinkageActive.Load()))
    {
        ClearRealtimeApplications();
    }
    if (CacheSession.AcceptsLiveFrames())
    {
        PublishLatestFrameOnGameThread();
    }
    else
    {
        FScopeLock Lock(&PendingMutex);
        if (PendingFrame.IsSet() && PendingFrame->SessionId == GameThreadSession)
        {
            PendingFrame.Reset();
        }
    }
    UpdateRealtimePeerMetrics(Now);
}

bool FMtoULiveLinkSource::IsSourceStillValid() const
{
    return bSourceValid.Load();
}

bool FMtoULiveLinkSource::RequestSourceShutdown()
{
    StopListener();
    return true;
}

FText FMtoULiveLinkSource::GetSourceType() const
{
    return FText::FromString(TEXT("MtoU_LiveLink"));
}

FText FMtoULiveLinkSource::GetSourceMachineName() const
{
    return FText::FromString(TEXT("127.0.0.1"));
}

FText FMtoULiveLinkSource::GetSourceStatus() const
{
    FScopeLock Lock(&StatusMutex);
    return FText::FromString(Status);
}

bool FMtoULiveLinkSource::StartListener()
{
    if (Thread)
    {
        return true;
    }
    bStopRequested.Store(false);
    bSourceValid.Store(true);
    SetListenerState(EMtoUListenerState::Starting, ConfiguredPort);
    SetStatus(TEXT("Starting listener..."));
    Thread.Reset(FRunnableThread::Create(
        this,
        *FString::Printf(TEXT("MtoULiveLink_%u"), ConfiguredPort),
        0,
        TPri_Normal));
    if (!Thread)
    {
        const FString Error = TEXT("Failed to start the MtoU_LiveLink listener thread.");
        SetListenerState(EMtoUListenerState::Failed, ConfiguredPort, Error);
        SetStatus(Error);
        return false;
    }
    return true;
}

void FMtoULiveLinkSource::Stop()
{
    StopRestart(TEXT("SUBJECT_CHANGED"), TEXT("The Live Link Source stopped."));
    bStopRequested.Store(true);
}

void FMtoULiveLinkSource::StopListener()
{
    Stop();
    if (Thread)
    {
        Thread->WaitForCompletion();
        Thread.Reset();
    }
    bSourceValid.Store(false);
    SetListenerState(EMtoUListenerState::Stopped, 0);
    SetStatus(TEXT("Stopped"));
    if (IsInGameThread())
    {
        // The worker is gone, so no session is current any more: the end
        // contract runs for what the game thread still holds, without any
        // reply and without touching the Live Link client, which may be
        // invalid by now. The editor module has already handed the writers
        // back and cleared its hooks when the editor closes.
        const int32 ClosingGreeting = LinkageSession.GetSessionId();
        EndStreamingSessionOnGameThread(GameThreadSession, true);
        if (ClosingGreeting > 0)
        {
            EndStreamingSessionOnGameThread(static_cast<uint64>(ClosingGreeting), true);
        }
        EndedSession = 0;
        CacheSession.EndSession();
        HoldLinkageDisplaysOnGameThread(false);
        ReflectRestartOnGameThread();
    }
}

bool FMtoULiveLinkSource::RequestEndPreview(FString& OutError, FString& OutErrorCode)
{
    check(IsInGameThread());
    OutError.Reset();
    OutErrorCode.Reset();
    const FMtoULinkageView Linkage = LinkageSession.GetView();
    if (Linkage.Mode == TEXT("linkage") || Linkage.bTakeoverHeld)
    {
        if (Linkage.Identity.ModeRevision == MAX_int32)
        {
            OutError = TEXT("Mode revisions are exhausted; reconnect before changing the preview mode.");
            OutErrorCode = TEXT("MODE_CONFLICT");
            RecordLinkageRefusal(OutErrorCode, OutError);
            return false;
        }
        return RequestLinkageLeave(TEXT("end"), Linkage.Identity.ModeRevision + 1, OutError, OutErrorCode);
    }

    uint64 Target = 0;
    {
        FScopeLock RestartLock(&RestartMutex);
        if (Restart.IsActive())
        {
            const FString Detail = TEXT("Ended preview from Unreal panel.");
            Restart.Stop(TEXT("RESTART_CANCELLED"), Detail);
            RecordSessionEnd({Restart.ActiveSession, TEXT("USER_STOPPED"), Detail, {},
                EMtoUDiagnosticSeverity::Info, TEXT("Disconnect")});
            bRestartStatusDirty = true;
            return true;
        }
        FScopeLock PendingLock(&PendingMutex);
        Target = CurrentWorkerSession != 0 ? CurrentWorkerSession : GameThreadSession;
    }
    if (RequestSessionEndOnGameThread(Target, EMtoUSessionEndReason::UserStop))
    {
        return true;
    }
    OutError = TEXT("No active preview session to end.");
    OutErrorCode = TEXT("NO_ACTIVE_SESSION");
    return false;
}

void FMtoULiveLinkSource::RequestStreamingSessionEnd(const AMtoULiveLinkActor& Requester, EMtoUSessionEndReason Reason)
{
    check(IsInGameThread());
    uint64 Target = 0;
    {
        FScopeLock Lock(&PendingMutex);
        Target = CurrentWorkerSession;
    }
#if WITH_DEV_AUTOMATION_TESTS
    if (RestartTestAfterEndTargetSample) { RestartTestAfterEndTargetSample(Target); }
#endif
    const bool bPinnedParticipant = ProtectedSubjects.ContainsByPredicate(
        [&Requester](const FProtectedSubject& Subject)
        {
            return Subject.Actor.GetEvenIfUnreachable() == &Requester;
        });
    if (HandleProtectedRestartEndRequest(Reason, bPinnedParticipant) || Target == 0) { return; }
    if (GreetedSession == Target && !ProtectedSubjects.IsEmpty() && !bPinnedParticipant)
    {
        return;
    }
    const bool bNegotiated = GameThreadSession == Target
        && !SetObjects.IsEmpty()
        && SessionObjects.Num() == SetObjects.Num();
    if (bNegotiated)
    {
        const bool bParticipates = ParticipatingActors.ContainsByPredicate(
            [&Requester](const TWeakObjectPtr<AMtoULiveLinkActor>& Participant)
            {
                return Participant.GetEvenIfUnreachable() == &Requester;
            });
        if (!bParticipates)
        {
            return;
        }
    }
    RequestSessionEndOnGameThread(Target, Reason);
}

void FMtoULiveLinkSource::NotifyCharacterSpaceChanged(const AMtoULiveLinkActor& Actor)
{
    check(IsInGameThread());
    if (GreetedSession != 0 && GreetedSession == static_cast<uint64>(LinkageSession.GetSessionId())
        && !ProtectedSubjects.IsEmpty() && ProtectedSubjects[0].Actor.Get() == &Actor
        && LinkageSession.GetCharacterSpace().Mode != Actor.GetCharacterSpace())
    {
        RequestStreamingSessionEnd(Actor, EMtoUSessionEndReason::InputChanged);
    }
}

EMtoUCharacterSpace FMtoULiveLinkSource::GetDisplayedCharacterSpace(const AMtoULiveLinkActor& Actor) const
{
    const FMtoULinkagePairing* Secondary = LinkageSession.FindPairing(FMtoUObjectIds::Secondary);
    if (Secondary && Secondary->Actor.Get() == &Actor)
    {
        if (LinkageSession.GetSessionId() != 0
            && GreetedSession == static_cast<uint64>(LinkageSession.GetSessionId()))
        {
            return LinkageSession.GetCharacterSpace().Mode;
        }
        const FMtoULinkagePairing* Primary = LinkageSession.FindPairing(FMtoUObjectIds::Character);
        if (Primary && Primary->Actor.IsValid())
        {
            return Primary->Actor->GetCharacterSpace();
        }
    }
    return Actor.GetCharacterSpace();
}

bool FMtoULiveLinkSource::HandleProtectedRestartEndRequest(
    EMtoUSessionEndReason Reason, bool bPinnedParticipant)
{
    check(IsInGameThread());
    FScopeLock Lock(&RestartMutex);
    if (!Restart.IsActive() || GreetedSession == 0
        || (GreetedSession != Restart.OldSession && GreetedSession != Restart.ActiveSession))
    {
        return false;
    }
    if (!bPinnedParticipant) { return true; }
    if (Reason != EMtoUSessionEndReason::InputChanged)
    {
        // The operation still owns these participants when the old TCP has
        // closed or the replacement has arrived but has no admitted hello.
        ApplySessionEndLocked(Restart.ActiveSession, Reason);
        return true;
    }
    // Before the replacement hello is admitted, its first init can read
    // these edits using the same preparation, permission and deadlines.
    return Restart.Phase != FMtoURestartOperation::EPhase::Reconnecting;
}

bool FMtoULiveLinkSource::RequestSessionEndOnGameThread(
    uint64 SessionId, EMtoUSessionEndReason Reason, const FString& FailureDetail)
{
    check(IsInGameThread());
    FScopeLock RestartLock(&RestartMutex);
    if (!IsCurrentSession(SessionId) || (Restart.IsActive() && Restart.ActiveSession != SessionId))
    {
        return false;
    }
    if (Reason == EMtoUSessionEndReason::UserStop && !GetSessionEndReason(SessionId).IsEmpty())
    {
        return false;
    }
    ApplySessionEndLocked(SessionId, Reason, FailureDetail);
    return true;
}

void FMtoULiveLinkSource::ApplySessionEndLocked(
    uint64 SessionId, EMtoUSessionEndReason Reason, const FString& FailureDetail)
{
    // Record the publication gate before replacing any component or writer.
    EndedSession = SessionId;
    if (RealtimeMetricsSession == SessionId)
    {
        ClearRealtimePeerMetrics();
    }
    if (Reason == EMtoUSessionEndReason::InputChanged && GreetedSession == SessionId)
    {
        if (Restart.Begin(SessionId, RestartNow()))
        {
            SetPanelNegotiationPhase(SessionId, EMtoUSessionPhase::Reconnecting);
        }
    }
    else
    {
        if (!Restart.IsActive()
            && (Restart.Phase != FMtoURestartOperation::EPhase::Stopped || Restart.ActiveSession != SessionId))
        {
            // An ordinary connection without an active restart still uses
            // the same worker termination path and its own session identity.
            Restart = FMtoURestartOperation();
            Restart.ActiveSession = SessionId;
            Restart.OldSession = SessionId;
        }
        if (Reason == EMtoUSessionEndReason::SubjectChanged)
        {
            Restart.Stop(TEXT("SUBJECT_CHANGED"), TEXT("The World, Actor, Binding or pairing instance changed."));
            RecordSessionEnd({SessionId, TEXT("SUBJECT_CHANGED"), Restart.Detail, {},
                EMtoUDiagnosticSeverity::Error, TEXT("Disconnect")});
        }
        else
        {
            Restart.Stop(TEXT("RESTART_CANCELLED"), Reason == EMtoUSessionEndReason::Refresh
                ? TEXT("Explicit Refresh Preview ended the session; connect when it is ready.")
                : TEXT("The streaming session was explicitly ended."));
            if (Reason == EMtoUSessionEndReason::Failure)
            {
                RecordSessionEnd({SessionId, TEXT("RECOVERY_REFUSED"),
                    TEXT("The original linkage writers could not be restored."), FailureDetail,
                    EMtoUDiagnosticSeverity::Error, TEXT("Linkage")});
            }
            else
            {
                const TCHAR* Code = Reason == EMtoUSessionEndReason::UserStop ? TEXT("USER_STOPPED")
                    : Reason == EMtoUSessionEndReason::Refresh ? TEXT("PREVIEW_REFRESH_STOPPED") : TEXT("RESTART_CANCELLED");
                RecordSessionEnd({SessionId, Code, Restart.Detail, {},
                    EMtoUDiagnosticSeverity::Info, TEXT("Disconnect")});
            }
        }
    }
    bRestartStatusDirty = true;
}

void FMtoULiveLinkSource::EndStreamingSessionOnGameThread(uint64 SessionId, bool bListenerStopped)
{
    check(IsInGameThread());
    if (SessionId == 0)
    {
        return;
    }
    const bool bNegotiated = GameThreadSession == SessionId;
    const bool bGreeted = LinkageSession.GetSessionId() == static_cast<int32>(SessionId);
    if (!bNegotiated && !bGreeted)
    {
        return;
    }
    if (RealtimeMetricsSession == SessionId)
    {
        RealtimeMetricsSession = 0;
        RealtimeMetricsModeRevision = 0;
        ClearRealtimePeerMetrics();
    }
    if (EndedSession == SessionId)
    {
        // The worker's disconnect reached the game thread: no message of this
        // session can arrive any more, so the gate it needed is spent.
        EndedSession = 0;
    }

    // The actors that took part, released below. Collected first because the
    // restore result decides what they report.
    const FMtoUDiagnosticRecord EndReason = GetSessionEndReason(SessionId);
    TArray<TWeakObjectPtr<AMtoULiveLinkActor>> Released;
    if (bNegotiated)
    {
        HoldLinkageDisplaysOnGameThread(false);
        RestoreGeneration.Reset();
        PendingApplication.Reset();
        for (FMtoUSessionObject& Object : SessionObjects)
        {
            Released.AddUnique(Object.Actor);
            ReleaseSessionObjectOnGameThread(
                Object, EMtoUConnectionState::Disconnected, !bListenerStopped, EndReason);
        }
        // An actor whose object was refused or is not negotiated yet took part
        // too: it leaves the connection the same way.
        for (const TWeakObjectPtr<AMtoULiveLinkActor>& Participant : ParticipatingActors)
        {
            if (AMtoULiveLinkActor* Actor = Participant.Get())
            {
                if (!Released.Contains(Participant))
                {
                    Released.Add(Participant);
                    Actor->ReleaseLiveLinkSubject();
                    Actor->ReapplyDisplayTarget();
                    const FString Detail = EndReason.RawDetails.IsEmpty() ? EndReason.RawMessage : EndReason.RawDetails;
                    Actor->SetConnectionState(EMtoUConnectionState::Disconnected, Detail, EndReason.Code);
                    Actor->NoteSessionEnded();
                }
            }
        }
        ClearRealtimeApplications();
        LastAppliedGeneration = 0;
        RealtimeRetargetTiming = {};
        RealtimeApplyTiming = {};
        RecentEditorFrames.Reset();
        EditorFrames = 0;
        LastEditorFrame = 0;
        GameThreadSession = 0;
        if (!SessionObjects.IsEmpty())
        {
            NotePanelObjectsChanged(SessionId);
        }
        SessionObjects.Reset();
        ParticipatingActors.Reset();
        SetObjects.Reset();
        NegotiatedSetRevision = 0;
    }

    // Every borrowed writer is restored per resource and the linkage state
    // returns to realtime with no session identity; a new connection
    // negotiates again. A restore that failed leaves its residual in the view.
    LinkageSession.EndSession();
    const FString Residual = LinkageSession.GetView().RecoveryResidual;
    if (!Residual.IsEmpty() && !bListenerStopped)
    {
        const FString Report = FString::Printf(
            TEXT("Disconnected; the linkage takeover could not be restored: %s"), *Residual);
        SetStatus(Report);
        const FMtoUDiagnosticRecord Recovery{SessionId, TEXT("RECOVERY_REFUSED"), Report, Residual,
            EMtoUDiagnosticSeverity::Error, TEXT("Linkage")};
        RecordSessionEnd(Recovery);
        RecordDiagnostic(Recovery);
        for (const TWeakObjectPtr<AMtoULiveLinkActor>& Participant : Released)
        {
            if (AMtoULiveLinkActor* Actor = Participant.Get())
            {
                Actor->SetConnectionState(EMtoUConnectionState::Error, Residual, Recovery.Code);
            }
        }
    }
    if (bNegotiated)
    {
        // The transient cache and its upload/play identity history are
        // scoped to one negotiated streaming session; a newer connection
        // starts its own fresh sequence at 1.
        CacheSession.EndSession();
    }
    { FScopeLock Lock(&RestartMutex);
        if (Restart.IsActive() || Restart.Phase == FMtoURestartOperation::EPhase::Stopped)
        { bRestartStatusDirty = true; }
    }
}

int32 FMtoULiveLinkSource::GetQueuedCacheFrameCount() const
{
    return CacheCommands.GetPendingFrameCount();
}
#if WITH_DEV_AUTOMATION_TESTS
int32 FMtoULiveLinkSource::GetQueuedControlMessageCount() const
{
    return QueuedLinkageControls.Load();
}

int32 FMtoULiveLinkSource::GetPendingLeaveCount() const
{
    return WorkerLinkageLeavesPending.Load();
}
#endif
#if WITH_DEV_AUTOMATION_TESTS
int32 FMtoULiveLinkSource::GetPendingCacheCommandCount() const
{
    return CacheCommands.GetPendingCommandCount(PublishedTimeControlOrder.Load());
}

EMtoUCacheState FMtoULiveLinkSource::GetCacheSessionState() const
{
    return CacheSession.GetState();
}
#endif

uint32 FMtoULiveLinkSource::Run()
{
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    if (!SocketSubsystem)
    {
        const FString Error = TEXT("Socket subsystem is unavailable.");
        SetListenerState(EMtoUListenerState::Failed, ConfiguredPort, Error);
        SetStatus(Error);
        return 1;
    }

    TSharedRef<FInternetAddr> Address = SocketSubsystem->CreateInternetAddr();
    bool bValidAddress = false;
    Address->SetIp(TEXT("127.0.0.1"), bValidAddress);
    Address->SetPort(ConfiguredPort);
    FSocket* ListenSocket = nullptr;
    bool bLoggedBindError = false;
    while (!bStopRequested.Load())
    {
        ListenSocket = SocketSubsystem->CreateSocket(NAME_Stream, TEXT("MtoU_LiveLink listener"));
        if (!ListenSocket)
        {
            const FString Error = TEXT("Failed to create the MtoU_LiveLink listener socket.");
            SetListenerState(EMtoUListenerState::Failed, ConfiguredPort, Error);
            SetStatus(Error);
            return 1;
        }
        if (bValidAddress
            && ListenSocket->Bind(*Address)
            && ListenSocket->Listen(1)
            && ListenSocket->SetNonBlocking(true))
        {
            break;
        }
        const ESocketErrors ErrorCode = SocketSubsystem->GetLastErrorCode();
        const FString Error = FString::Printf(
            TEXT("Failed to bind MtoU_LiveLink to 127.0.0.1:%u: %s"),
            ConfiguredPort,
            SocketSubsystem->GetSocketError(ErrorCode));
        if (!bLoggedBindError || ErrorCode != SE_EADDRINUSE)
        {
            UE_LOG(LogMtoULiveLinkSource, Warning, TEXT("%s"), *Error);
        }
        SetListenerState(EMtoUListenerState::Failed, ConfiguredPort, Error);
        SetStatus(Error);
        CloseSocket(*SocketSubsystem, ListenSocket);
        if (ErrorCode != SE_EADDRINUSE)
        {
            return 1;
        }
        bLoggedBindError = true;
        FPlatformProcess::Sleep(BindRetryMilliseconds / 1000.0f);
    }
    if (!ListenSocket)
    {
        return 0;
    }
    FSocket* ClientSocket = nullptr;

    TSharedRef<FInternetAddr> BoundAddress = SocketSubsystem->CreateInternetAddr();
    ListenSocket->GetAddress(*BoundAddress);
    const int32 ActualPort = BoundAddress->GetPort();
    const FString ListeningStatus = FString::Printf(
        TEXT("Listening on 127.0.0.1:%d"), ActualPort);
    SetListenerState(EMtoUListenerState::Listening, static_cast<uint16>(ActualPort));
    SetStatus(ListeningStatus);

    uint64 ActiveSession = 0;
    FString TransportDetails;
    // Every init of the declared set arrives before any other message.
    bool bHelloReceived = false;
    bool bRealtimeMetricsOffered = false;
    bool bHelloReplySent = false;
    bool bInitReceived = false;
    int32 WorkerInitsExpected = 0;
    int32 WorkerInitsReceived = 0;
    bool bReady = false;
    int32 WorkerExpectedBoneCount = 0;
    int32 WorkerExpectedCurveCount = 0;
    // The negotiated counts of every object of the set beside the primary;
    // a frame of another set is dropped against them.
    TMap<FString, FIntPoint> WorkerObjectCounts;
    FMtoUFrameDecoder Decoder;
    // Upload identity observed at intake; frame/end commands are stamped with
    // it so a rejected, superseded, or cleared upload can be cancelled as a
    // unit and can never affect a newer attempt.
    int32 WorkerCacheUploadId = 0;
    bool bWorkerCacheUploadRejected = false;
    int32 WorkerLastSeenClearId = 0;
    // One raw (never parsed) cache_frame held while the Game Thread drains
    // the bounded intake queue; the sender experiences TCP backpressure
    // until then, so queued parsed ownership stays inside the budget.
    TOptional<TArray<uint8>> HeldCacheFrame;

    auto SendStoppedRestart = [&]()
    {
        if (!ClientSocket) { return; }
        TArray<uint8> Packet;
        {
            FScopeLock Lock(&RestartMutex);
            if (Restart.ActiveSession != ActiveSession || Restart.Phase != FMtoURestartOperation::EPhase::Stopped
                || !Restart.bStatePending)
            {
                return;
            }
            // Before hello_ack reaches the wire, Maya cannot associate a
            // restart_state with this session. A greeting error needs no ID.
            Packet = bHelloReplySent
                ? FMtoUProtocol::EncodeRestartState(static_cast<int32>(Restart.OldSession),
                    TEXT("stopped"), Restart.Code, Restart.Detail)
                : FMtoUProtocol::EncodeError(Restart.Code, Restart.Detail);
            Restart.bStatePending = false;
        }
        // Attempt the reason once without waiting for the peer to read.
        int32 Sent = 0;
        ClientSocket->Send(Packet.GetData(), Packet.Num(), Sent);
    };

    auto SendWorkerPacket = [&](FSocket& Socket, const TArray<uint8>& Packet)
    {
        bool bPhaseTimedOut = false;
        bool bPacketStarted = false;
        ESocketErrors SocketError = SE_NO_ERROR;
        const bool bSent = SendPacket(*SocketSubsystem, Socket, Packet, bStopRequested,
            [this, &ActiveSession]()
            {
                FScopeLock Lock(&RestartMutex);
                ExpireRestartLocked();
                return Restart.Phase != FMtoURestartOperation::EPhase::Stopped
                    || Restart.ActiveSession != ActiveSession;
            }, &bPhaseTimedOut, &bPacketStarted, SocketError);
        if (&Socket == ClientSocket)
        {
            TransportDetails.Reset();
            if (bPhaseTimedOut)
            {
                TransportDetails = TEXT("Timed out sending data to the peer.");
            }
            else if (!bSent && SocketError != SE_NO_ERROR && SocketError != SE_EWOULDBLOCK)
            {
                TransportDetails = FString::Printf(TEXT("Socket send failed: %s"),
                    SocketSubsystem->GetSocketError(SocketError));
            }
        }
        if (bPhaseTimedOut)
        {
            FScopeLock Lock(&RestartMutex);
            if (Restart.IsActive() && Restart.ActiveSession == ActiveSession)
            {
                Restart.Stop(TEXT("RESTART_TIMEOUT"), TEXT("Timed out sending restart or negotiation data to Maya."));
                RecordSessionEnd({ActiveSession, Restart.Code, Restart.Detail, {},
                    EMtoUDiagnosticSeverity::Error, TEXT("Disconnect")});
                bRestartStatusDirty = true;
            }
        }
        // A stop racing an outgoing packet can still report its reason if
        // the peer has not received any bytes of that packet.
        if (!bSent && !bPacketStarted && &Socket == ClientSocket) { SendStoppedRestart(); }
        return bSent;
    };

    auto MarkDisconnected = [&]()
    {
        HeldCacheFrame.Reset();
        WorkerCacheUploadId = 0;
        bWorkerCacheUploadRejected = false;
        WorkerLastSeenClearId = 0;
        // Undelivered linkage intake belongs to the dead session, but the
        // game thread is the only consumer of these single-consumer queues:
        // it discards the dead session's messages and uncounts their leaves
        // and queue slots, so each message is taken exactly once.
        if (ActiveSession != 0)
        {
            // Cancel every queued command of the dead session immediately so
            // disconnect or teardown can never leave parsed frames in flight.
            CacheCommands.CancelSession(ActiveSession);
            {
                FScopeLock RestartLock(&RestartMutex);
                const bool bPermitDelivered = Restart.Phase == FMtoURestartOperation::EPhase::Permitted
                    && Restart.OldSession == ActiveSession && Restart.bPermitDelivered;
                if (Restart.IsActive() && Restart.ActiveSession == ActiveSession && !bPermitDelivered)
                {
                    Restart.Stop(TEXT("RESTART_CANCELLED"), TEXT("The reconnect transport closed unexpectedly; no further attempt will be made."));
                    bRestartStatusDirty = true;
                }
                FScopeLock PendingLock(&PendingMutex);
                if (bStopRequested.Load())
                {
                    RecordSessionEnd({ActiveSession, TEXT("SOURCE_STOPPED"), TEXT("The Unreal listener stopped."),
                        {}, EMtoUDiagnosticSeverity::Info, TEXT("Listener")});
                }
                else if (!bPermitDelivered)
                {
                    RecordSessionEnd({ActiveSession, TEXT("STREAM_INTERRUPTED"),
                        TEXT("The preview connection closed."), TransportDetails,
                        EMtoUDiagnosticSeverity::Warning, TEXT("Disconnect")}, false);
                }
                if (CurrentWorkerSession == ActiveSession)
                {
                    CurrentWorkerSession = 0;
                    PendingInits.Reset();
                    PendingFrame.Reset();
                    PendingRealtimeMetrics.Reset();
                }
            }
            DisconnectedSessions.Enqueue(ActiveSession);
        }
        CloseSocket(*SocketSubsystem, ClientSocket);
        ActiveSession = 0;
        TransportDetails.Reset();
        bHelloReceived = false;
        bRealtimeMetricsOffered = false;
        bHelloReplySent = false;
        bInitReceived = false;
        WorkerInitsExpected = 0;
        WorkerInitsReceived = 0;
        bReady = false;
        WorkerExpectedBoneCount = 0;
        WorkerExpectedCurveCount = 0;
        WorkerObjectCounts.Reset();
        Decoder = FMtoUFrameDecoder();
        if (!bStopRequested.Load())
        {
            FScopeLock Lock(&RestartMutex);
            if (Restart.Phase == FMtoURestartOperation::EPhase::Stopped)
            { SetStatus(Restart.Code + TEXT(": ") + Restart.Detail); }
            else if (Restart.IsActive()) { SetStatus(TEXT("Reconnecting after inputs changed...")); }
            else { SetStatus(ListeningStatus); }
        }
    };

    auto SendErrorAndDisconnect = [&](const FString& Code, const FString& Message)
    {
        RecordSessionEnd({ActiveSession, Code, Message, {}, EMtoUDiagnosticSeverity::Error, TEXT("Connection")});
        if (ClientSocket)
        {
            SendWorkerPacket(*ClientSocket, FMtoUProtocol::EncodeError(Code, Message));
        }
        MarkDisconnected();
    };

    // A linkage refusal that keeps the connection open reports the exact code
    // without the close-after flag an unrecoverable error carries.
    auto SendLinkageError = [&](const FString& Code, const FString& Message)
    {
        RecordDiagnostic({ActiveSession, Code, Message, {}, EMtoUDiagnosticSeverity::Warning, TEXT("Linkage")});
        if (ClientSocket)
        {
            SendWorkerPacket(*ClientSocket, FMtoUProtocol::EncodeError(Code, Message));
        }
    };

    // Bounded linkage intake: the frozen control queue is enforced before a
    // message gains a queue slot, so a peer that never lets the game thread
    // drain is refused instead of backlogged (CanAdmitLinkageControl).

    // Bounded admission enqueue: the producer never blocks the loop for
    // control messages, and a pre-admitted frame is always accepted. Only a
    // shutdown request can abort intake, which keeps disconnect, clear,
    // Editor shutdown, and worker teardown deadlock-free.
    auto EnqueueCacheCommand = [&](FMtoUCacheCommand Command) -> bool
    {
        Command.SessionId = ActiveSession;
        if (Command.Kind == FMtoUCacheCommand::EKind::Frame
            || Command.Kind == FMtoUCacheCommand::EKind::End)
        {
            Command.UploadId = WorkerCacheUploadId;
        }
        {
            FScopeLock Lock(&PendingMutex);
            if (CurrentWorkerSession != ActiveSession)
            {
                return true;
            }
        }
        const uint64 Order = ++NextTimeControlOrder;
        Command.IntakeOrder = Order;
        const bool bEnqueued = CacheCommands.Produce(
            MoveTemp(Command),
            [this, ActiveSession]()
            {
                // Frames never reach this wait (CanAdmitFrame pre-gates them
                // through the non-blocking HeldCacheFrame path), so only a
                // control-message flood can block here; shutdown or a session
                // swap releases it so teardown and disconnect stay responsive.
                if (bStopRequested.Load())
                {
                    return true;
                }
                {
                    FScopeLock Lock(&RestartMutex);
                    ExpireRestartLocked();
                    if (Restart.Phase == FMtoURestartOperation::EPhase::Stopped
                        && Restart.ActiveSession == ActiveSession) { return true; }
                }
                FScopeLock Lock(&PendingMutex);
                return CurrentWorkerSession != ActiveSession;
            });
        if (!bEnqueued)
        {
            MarkDisconnected();
        }
        else
        {
            PublishedTimeControlOrder.Store(Order);
        }
        return bEnqueued;
    };

    // Parse-and-intake one cache_frame payload. Returns false when decoding
    // must stop: a disconnect, or a backpressure hold that keeps the raw
    // payload (never its parsed form) until the Game Thread drains.
    auto HandleCacheFrame = [&](TArray<uint8>&& Payload) -> bool
    {
        if (bWorkerCacheUploadRejected)
        {
            return true;
        }
        if (!CacheCommands.CanAdmitFrame(Payload.Num()))
        {
            HeldCacheFrame = MoveTemp(Payload);
            return false;
        }
        FMtoUCacheCommand Command;
        Command.Kind = FMtoUCacheCommand::EKind::Frame;
        Command.EncodedBytes = Payload.Num();
        FString CacheError;
        FString ErrorCode = TEXT("INVALID_MESSAGE");
        const bool bShapeValid = FMtoUProtocol::ParseCacheFrame(
            Payload,
            WorkerExpectedBoneCount,
            WorkerExpectedCurveCount,
            Command.Index,
            Command.Frame,
            CacheError,
            &ErrorCode);
        // A negative index follows the production cache-session rejection
        // path: the stable code is echoed by the session itself while it
        // atomically discards the partial upload, and the negotiated
        // connection stays open.
        if (!bShapeValid && ErrorCode == TEXT("CACHE_FRAME_INDEX_INVALID"))
        {
            bWorkerCacheUploadRejected = true;
            CacheCommands.CancelUpload(ActiveSession, WorkerCacheUploadId);
            return EnqueueCacheCommand(MoveTemp(Command));
        }
        if (!bShapeValid && ErrorCode == TEXT("CACHE_FRAME_CONTENTS_INVALID"))
        {
            // The cardinality check ran before parsed-frame allocation. Carry
            // one tiny control rejection to the Game Thread, then poison this
            // intake identity so pipelined frame/end data is dropped raw.
            bWorkerCacheUploadRejected = true;
            CacheCommands.CancelUpload(ActiveSession, WorkerCacheUploadId);
            Command.Kind = FMtoUCacheCommand::EKind::Reject;
            Command.UploadId = WorkerCacheUploadId;
            Command.ErrorCode = ErrorCode;
            Command.ErrorDetails = FString::Printf(
                TEXT("Cached frame %d: %s"), Command.Index, *CacheError);
            return EnqueueCacheCommand(MoveTemp(Command));
        }
        if (!bShapeValid)
        {
            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), CacheError);
            return false;
        }
        return EnqueueCacheCommand(MoveTemp(Command));
    };

    while (!bStopRequested.Load())
    {
        bool bDidWork = false;
        bool bSessionEndCleanupDeferred = false;
#if WITH_DEV_AUTOMATION_TESTS
        bSessionEndCleanupDeferred = GDeferStreamingSessionEndCleanup.Load();
#endif
        TArray<uint8> RestartPacket;
        bool bSendingPermit = false;
        bool bStopRestartTransport = false;
        {
            FScopeLock Lock(&RestartMutex);
            ExpireRestartLocked();
            if (Restart.ActiveSession == ActiveSession && ActiveSession != 0)
            {
                const bool bStopped = Restart.Phase == FMtoURestartOperation::EPhase::Stopped;
                const bool bPermitted = Restart.Phase == FMtoURestartOperation::EPhase::Permitted;
                bool bHoldPermit = false;
#if WITH_DEV_AUTOMATION_TESTS
                bHoldPermit = bPermitted && bRestartTestHoldPermit.Load();
#endif
                bStopRestartTransport = bStopped
                    && (!bSessionEndCleanupDeferred || Restart.Code == TEXT("RESTART_TIMEOUT"));
                // Ending and permission require the session identity in
                // hello_ack, even when the game thread has admitted hello.
                if (bHelloReplySent && !bStopped && !bHoldPermit && Restart.bStatePending)
                {
                    const TCHAR* State = Restart.Phase == FMtoURestartOperation::EPhase::Ending
                        ? TEXT("ending") : TEXT("permitted");
                    RestartPacket = FMtoUProtocol::EncodeRestartState(static_cast<int32>(Restart.OldSession),
                        State, Restart.Code, Restart.Detail, Restart.Token);
                    Restart.bStatePending = false;
                    bSendingPermit = bPermitted;
                }
            }
        }
        if (ClientSocket && bStopRestartTransport)
        {
            SendStoppedRestart();
            MarkDisconnected();
            continue;
        }
        if (ClientSocket && !RestartPacket.IsEmpty())
        {
            if (!SendWorkerPacket(*ClientSocket, RestartPacket))
            { MarkDisconnected(); continue; }
            if (bSendingPermit)
            {
                {
                    FScopeLock Lock(&RestartMutex);
                    if (Restart.Phase == FMtoURestartOperation::EPhase::Permitted
                        && Restart.OldSession == ActiveSession && Restart.ActiveSession == ActiveSession)
                    {
                        Restart.bPermitDelivered = true;
                    }
                }
                MarkDisconnected();
                continue;
            }
        }

        // Resolve backpressure first: once the Game Thread has drained the
        // bounded intake queue, admit the held raw frame before touching the
        // socket again. Replies, termination, and shutdown keep being served
        // on every pass while a frame is held.
        if (HeldCacheFrame.IsSet()
            && CacheCommands.CanAdmitFrame(HeldCacheFrame.GetValue().Num()))
        {
            TArray<uint8> Retry = MoveTemp(HeldCacheFrame.GetValue());
            HeldCacheFrame.Reset();
            bDidWork = true;
            HandleCacheFrame(MoveTemp(Retry));
        }

        bool bPendingConnection = false;
        if (ListenSocket->HasPendingConnection(bPendingConnection) && bPendingConnection)
        {
            FSocket* Accepted = ListenSocket->Accept(TEXT("MtoU_LiveLink Maya client"));
            if (Accepted)
            {
                const uint64 AcceptedSession = ++SessionCounter;
                bDidWork = true;
                Accepted->SetNonBlocking(true);
#if WITH_DEV_AUTOMATION_TESTS
                if (const int32 Requested = RestartTestSendBuffer.Load(); Requested > 0)
                {
                    int32 Actual = 0;
                    Accepted->SetSendBufferSize(Requested, Actual);
                }
#endif
                if (ClientSocket)
                {
                    const FMtoUDiagnosticRecord Refusal{AcceptedSession, TEXT("SECOND_CLIENT_REJECTED"),
                        TEXT("MtoU_LiveLink already has a Maya client."), {},
                        EMtoUDiagnosticSeverity::Warning, TEXT("Connection")};
                    RecordDiagnostic(Refusal, true);
                    SendWorkerPacket(*Accepted, FMtoUProtocol::EncodeError(Refusal.Code, Refusal.RawMessage));
                    CloseSocket(*SocketSubsystem, Accepted);
                }
                else
                {
                    ClientSocket = Accepted;
                    ActiveSession = AcceptedSession;
                    bHelloReceived = false;
                    bHelloReplySent = false;
                    bInitReceived = false;
                    WorkerInitsExpected = 0;
                    WorkerInitsReceived = 0;
                    bReady = false;
                    WorkerObjectCounts.Reset();
                    Decoder = FMtoUFrameDecoder();
                    {
                        FScopeLock RestartLock(&RestartMutex);
                        if (Restart.Phase == FMtoURestartOperation::EPhase::Permitted && Restart.bPermitDelivered)
                        { Restart.ActiveSession = ActiveSession; }
                        FScopeLock PendingLock(&PendingMutex);
                        CurrentWorkerSession = ActiveSession;
                        RealtimeParseTiming = {};
                        PendingInits.Reset();
                        PendingFrame.Reset();
                        BeginPanelSession(ActiveSession, Restart.IsActive());
                    }
                    SetStatus(TEXT("Validating Maya character..."));
                }
            }
        }

        if (ClientSocket)
        {
            bool bHoldHelloReply = false;
#if WITH_DEV_AUTOMATION_TESTS
            // Hold the queued acknowledgement while the worker still services restart state.
            bHoldHelloReply = bHelloReceived && !bHelloReplySent && bRestartTestHoldHelloReply.Load();
            if (bHoldHelloReply) { RestartTestHeldHelloPolls.IncrementExchange(); }
#endif
            FMtoUOutgoing Reply;
            while (!bHoldHelloReply && OutgoingReplies.Dequeue(Reply))
            {
                // The slot is returned once the reply leaves the queue, sent
                // or not: a reply of an ended session is dropped here and
                // must not keep a slot of the frozen control queue.
                if (Reply.bControl)
                {
                    ReleaseOutgoingControl();
                }
                if (Reply.SessionId != ActiveSession)
                {
                    continue;
                }
                // The first control reply is the queued hello_ack. It must
                // establish the peer's session identity even if an input
                // changed immediately after greeting. All old-stream replies,
                // especially queued Ready, are discarded behind the fence.
                const bool bGreetingReply = Reply.bControl && !bHelloReplySent;
                if (IsRestartBlocked(ActiveSession) && !bGreetingReply) { continue; }
                bDidWork = true;
                if (!SendWorkerPacket(*ClientSocket, Reply.Packet))
                {
                    MarkDisconnected();
                    break;
                }
                if (bGreetingReply) { bHelloReplySent = true; }
                if (Reply.bCloseAfter)
                {
                    MarkDisconnected();
                    break;
                }
                if (Reply.bReady)
                {
                    if (Reply.ReadyObjectId.IsEmpty()
                        || Reply.ReadyObjectId == FMtoUObjectIds::Character)
                    {
                        WorkerExpectedBoneCount = Reply.ExpectedBoneCount;
                        WorkerExpectedCurveCount = Reply.ExpectedCurveCount;
                    }
                    else
                    {
                        WorkerObjectCounts.Add(Reply.ReadyObjectId,
                            FIntPoint(Reply.ExpectedBoneCount, Reply.ExpectedCurveCount));
                    }
                    // Frames stream only once every object of the set is ready.
                    if (Reply.bSetComplete)
                    {
                        bReady = true;
                        { FScopeLock Lock(&RestartMutex);
                            if (Restart.Phase == FMtoURestartOperation::EPhase::Reconnecting
                                && Restart.ActiveSession == ActiveSession)
                            {
                                if (!ExpireRestartLocked())
                                {
                                    Restart.Phase = FMtoURestartOperation::EPhase::Ready;
                                    Restart.Token.Reset();
                                    bRestartStatusDirty = true;
                                }
                            }
                            NotePanelConnected(ActiveSession, Reply.NegotiationWarning);
                        }
                        SetStatus(TEXT("Connected to Maya"));
                    }
                }
                if (!Reply.RemovedObjectId.IsEmpty())
                {
                    // Maya hears the new set with this packet; its later
                    // frames carry the primary only.
                    WorkerObjectCounts.Remove(Reply.RemovedObjectId);
                }
            }
            if (ClientSocket && bReady && bRealtimeMetricsOffered)
            {
                TOptional<FMtoUOutgoing> Metrics;
                {
                    FScopeLock Lock(&PendingMutex);
                    if (PendingRealtimeMetrics.IsSet() && PendingRealtimeMetrics->SessionId == ActiveSession
                        && OutgoingReplies.IsEmpty()
                        && ClientSocket->Wait(ESocketWaitConditions::WaitForWrite, FTimespan::Zero()))
                    {
                        Metrics = MoveTemp(PendingRealtimeMetrics);
                        PendingRealtimeMetrics.Reset();
                    }
                }
                if (Metrics.IsSet() && !IsRestartBlocked(ActiveSession))
                {
                    bDidWork = true;
                    if (!SendWorkerPacket(*ClientSocket, Metrics->Packet))
                    {
                        MarkDisconnected();
                    }
                }
            }
        }

        // While a cache frame is held for backpressure the socket reader
        // pauses: the sender experiences TCP flow control instead of growing
        // parsed ownership on Unreal's side. Reply delivery, termination
        // requests, and shutdown checks above still run every pass, so no
        // disconnect, clear, Editor shutdown, or teardown can wedge here.
        if (ClientSocket && !HeldCacheFrame.IsSet())
        {
            uint8 ReceiveBuffer[ReceiveBufferSize];
            int32 Read = 0;
            if (!ClientSocket->Recv(ReceiveBuffer, ReceiveBufferSize, Read))
            {
                const ESocketErrors SocketError = SocketSubsystem->GetLastErrorCode();
                if (SocketError != SE_NO_ERROR && SocketError != SE_EWOULDBLOCK)
                {
                    TransportDetails = FString::Printf(TEXT("Socket receive failed: %s"),
                        SocketSubsystem->GetSocketError(SocketError));
                }
                bDidWork = true;
                MarkDisconnected();
            }
            else
            {
                if (Read > 0)
                {
                    bDidWork = true;
                    Decoder.Append(ReceiveBuffer, Read);
                }
                // Drain complete messages whenever any exist, not only when
                // fresh bytes arrive: messages already buffered behind a
                // released backpressure hold must keep flowing immediately.
                while (ClientSocket)
                {
                    TArray<uint8> Payload;
                    FString Error;
                    const EMtoUDecodeResult Result = Decoder.Pop(Payload, Error);
                    if (Result == EMtoUDecodeResult::NeedMore)
                    {
                        break;
                    }
                    if (Result == EMtoUDecodeResult::Error)
                    {
                        SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), Error);
                        break;
                    }

                    const double ParseStart = FPlatformTime::Seconds();
                    FString MessageType;
                    {
                        FString TypeError;
                        if (!FMtoUProtocol::PeekType(Payload, MessageType, TypeError))
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), TypeError);
                            break;
                        }
                    }

                    // Version pairing precedes connection and time-authority
                    // gates. Keep the parsed frame for realtime below; other
                    // parse errors still follow those gates' existing rules.
                    FMtoUFrameMessage Frame;
                    FString FrameErrorCode;
                    const bool bFrameParsed = MessageType == TEXT("frame")
                        && FMtoUProtocol::ParseFrame(Payload, Frame, Error, &FrameErrorCode);
                    if (MessageType == TEXT("frame") && !bFrameParsed
                        && FrameErrorCode == TEXT("PROTOCOL_VERSION_MISMATCH"))
                    {
                        SendErrorAndDisconnect(FrameErrorCode, Error);
                        break;
                    }

                    if (MessageType == TEXT("restart_request") || MessageType == TEXT("restart_prepared")
                        || MessageType == TEXT("restart_cancel"))
                    {
                        FMtoURestartMessage Message;
                        FString RestartError, RestartCode;
                        const bool bParsed = MessageType == TEXT("restart_request")
                            ? FMtoUProtocol::ParseRestartRequest(Payload, Message, RestartError, &RestartCode)
                            : MessageType == TEXT("restart_prepared")
                                ? FMtoUProtocol::ParseRestartPrepared(Payload, Message, RestartError, &RestartCode)
                                : FMtoUProtocol::ParseRestartCancel(Payload, Message, RestartError, &RestartCode);
                        if (!bParsed) { SendErrorAndDisconnect(RestartCode, RestartError); break; }
                        if (static_cast<uint64>(Message.SessionId) != ActiveSession) { continue; }
                        FScopeLock Lock(&RestartMutex);
                        if (MessageType == TEXT("restart_request"))
                        {
                            if (bHelloReceived && Restart.RequestFromMaya(ActiveSession, Message.SourceRevision, RestartNow()))
                            {
                                SetPanelNegotiationPhase(ActiveSession, EMtoUSessionPhase::Reconnecting);
                                bRestartStatusDirty = true;
                            }
                        }
                        else if (MessageType == TEXT("restart_prepared"))
                        {
                            if (Restart.Phase == FMtoURestartOperation::EPhase::Ending
                                && Restart.OldSession == ActiveSession
                                && Message.SourceRevision >= Restart.SourceRevision)
                            { Restart.SourceRevision = Message.SourceRevision; Restart.PreparedRevision = Message.SourceRevision; }
                        }
                        else if (bHelloReceived && (Restart.Phase != FMtoURestartOperation::EPhase::Stopped
                            || Restart.ActiveSession == ActiveSession))
                        {
                            if (!Restart.IsActive())
                            {
                                Restart.OldSession = ActiveSession;
                                Restart.ActiveSession = ActiveSession;
                                Restart.bNeedsCleanup = true;
                            }
                            Restart.Stop(Message.Code, Message.Detail);
                            RecordSessionEnd({ActiveSession, Message.Code, Message.Detail, {},
                                Message.Code == TEXT("RESTART_CANCELLED") || Message.Code == TEXT("USER_STOPPED")
                                    ? EMtoUDiagnosticSeverity::Info : EMtoUDiagnosticSeverity::Error,
                                TEXT("Disconnect")});
                            bRestartStatusDirty = true;
                        }
#if WITH_DEV_AUTOMATION_TESTS
                        RestartTestHandledMessages.IncrementExchange();
#endif
                        continue;
                    }
                    {
                        FScopeLock Lock(&RestartMutex);
                        if (!bSessionEndCleanupDeferred && Restart.ActiveSession == ActiveSession
                            && (Restart.Phase == FMtoURestartOperation::EPhase::Ending
                                || Restart.Phase == FMtoURestartOperation::EPhase::Stopped))
                        { continue; }
                    }
                    if (!bInitReceived)
                    {
                        // The greeting opens a v10 connection. A mismatched
                        // version is refused here, before any target is
                        // discovered or a writer is muted.
                        if (MessageType == TEXT("hello"))
                        {
                            FMtoUHelloMessage Hello;
                            FString HelloError;
                            FString HelloErrorCode;
                            if (!FMtoUProtocol::ParseHello(Payload, Hello, HelloError, &HelloErrorCode))
                            {
                                if (HelloErrorCode == TEXT("PROTOCOL_VERSION_MISMATCH"))
                                {
                                    NotePanelMayaVersion(ActiveSession, Hello.PluginVersion);
                                    LogVersionRefusal(Hello.Version, Hello.PluginVersion);
                                }
                                SendErrorAndDisconnect(HelloErrorCode, HelloError);
                                break;
                            }
                            if (!CanAdmitLinkageControl())
                            {
                                SendLinkageError(
                                    TEXT("RESOURCE_LIMIT"),
                                    TEXT("The linkage control queue is full."));
                                break;
                            }
                            if (!bHelloReceived)
                            {
                                bRealtimeMetricsOffered = Hello.bRealtimeMetrics;
                                NotePanelMayaVersion(ActiveSession, Hello.PluginVersion);
                            }
                            bHelloReceived = true;
                            FMtoUPendingHello Pending;
                            Pending.SessionId = ActiveSession;
                            Pending.Message = MoveTemp(Hello);
                            AdmitLinkageControl();
                            PendingHellos.Enqueue(MoveTemp(Pending));
                            continue;
                        }
                        FMtoUInitMessage Init;
                        FString ErrorCode;
                        if (!FMtoUProtocol::ParseInit(Payload, Init, Error, &ErrorCode))
                        {
                            if (ErrorCode == TEXT("PROTOCOL_VERSION_MISMATCH"))
                            {
                                // An init names no plugin release.
                                LogVersionRefusal(Init.Version, FString());
                            }
                            SendErrorAndDisconnect(ErrorCode, Error);
                            break;
                        }
                        if (!bHelloReceived)
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), TEXT("A hello with maya_subject_id must precede init; update both components together."));
                            break;
                        }
                        // The first init declares the set; one init follows
                        // per object before any other message.
                        if (WorkerInitsReceived == 0)
                        {
                            WorkerInitsExpected = Init.SetObjects.Num();
                        }
                        ++WorkerInitsReceived;
                        bInitReceived = WorkerInitsReceived >= WorkerInitsExpected;
                        FScopeLock Lock(&PendingMutex);
                        PendingInits.Add(FMtoUPendingInit{ActiveSession, MoveTemp(Init)});
                        continue;
                    }
                    if (!bReady)
                    {
                        SendErrorAndDisconnect(
                            TEXT("INVALID_MESSAGE"),
                            TEXT("A frame was received before the init message was accepted."));
                        break;
                    }

                    // A type the protocol does not define, a retired one
                    // included, is refused whatever state the connection is
                    // in; the mode and set checks below see only defined
                    // types, so none of them can answer it with a code that
                    // keeps the connection.
                    if (!FMtoUProtocol::IsDefinedMessageType(MessageType))
                    {
                        SendErrorAndDisconnect(
                            TEXT("INVALID_MESSAGE"),
                            FMtoUProtocol::UndefinedTypeError(MessageType));
                        break;
                    }

                    // Exactly one host owns time in each mode: while linkage
                    // is active, cache work and live frames contradict the
                    // authority statement and are refused with their code.
                    if (bWorkerLinkageActive.Load()
                        && (bWorkerLinkageAwaitingPeer.Load() || WorkerLinkageLeavesPending.Load() > 0)
                        && MessageType == TEXT("frame"))
                    {
                        // Maya has not seen the transition Unreal started yet,
                        // or Maya left linkage and the game thread has not
                        // applied the exit yet; frames in flight are dropped,
                        // not refused. Maya's sampling timer sends the next.
                        continue;
                    }
                    if (bWorkerLinkageActive.Load()
                        && (MessageType == TEXT("frame")
                            || MessageType.StartsWith(TEXT("cache_"))))
                    {
                        SendLinkageError(
                            TEXT("MODE_CONFLICT"),
                            TEXT("Unreal owns the sequence time while linkage is active."));
                        continue;
                    }
                    // Cached Playback keeps the single-character contract: a
                    // two-object set is refused before any cache state exists.
                    if (!WorkerObjectCounts.IsEmpty() && MessageType.StartsWith(TEXT("cache_")))
                    {
                        SendLinkageError(
                            TEXT("OBJECT_SET_UNSUPPORTED"),
                            TEXT("Cached Playback supports one character; remove the second object first."));
                        continue;
                    }

                    if (MessageType == TEXT("mode")
                        || MessageType == TEXT("leave_linkage")
                        || MessageType == TEXT("remove_object"))
                    {
                        // Linkage control work happens on the game thread
                        // because it mutates the takeover and the published
                        // pose; the worker only parses and stages it.
                        if (!CanAdmitLinkageControl())
                        {
                            SendLinkageError(
                                TEXT("RESOURCE_LIMIT"),
                                TEXT("The linkage control queue is full."));
                            break;
                        }
                        FMtoUPendingLinkageControl Control;
                        FString LinkageError;
                        FString LinkageErrorCode = TEXT("INVALID_MESSAGE");
                        bool bValid = true;
                        if (MessageType == TEXT("mode"))
                        {
                            Control.Kind = FMtoUPendingLinkageControl::EKind::Mode;
                            bValid = FMtoUProtocol::ParseMode(
                                Payload, Control.Mode, LinkageError, &LinkageErrorCode);
                        }
                        else if (MessageType == TEXT("leave_linkage"))
                        {
                            Control.Kind = FMtoUPendingLinkageControl::EKind::LeaveLinkage;
                            bValid = FMtoUProtocol::ParseLeaveLinkage(
                                Payload, Control.LeaveLinkage, LinkageError, &LinkageErrorCode);
                        }
                        else
                        {
                            Control.Kind = FMtoUPendingLinkageControl::EKind::RemoveObject;
                            bValid = FMtoUProtocol::ParseRemoveObject(
                                Payload, Control.RemoveObject, LinkageError, &LinkageErrorCode);
                        }
                        if (!bValid)
                        {
                            // A refused linkage control message is a
                            // per-message rejection: the session answers with
                            // its stable code and keeps the connection, so an
                            // operator can correct the action without losing
                            // the streaming session (protocol/README.md, message
                            // tables).
                            SendLinkageError(LinkageErrorCode, LinkageError);
                            continue;
                        }
                        if (Control.Kind == FMtoUPendingLinkageControl::EKind::LeaveLinkage)
                        {
                            // Counted before it is visible to the game thread,
                            // so the drain can never undercount it.
                            WorkerLinkageLeavesPending += 1;
                        }
                        const uint64 Order = ++NextTimeControlOrder;
                        Control.IntakeOrder = Order;
                        AdmitLinkageControl();
                        PendingLinkageControls.Enqueue(MoveTemp(Control));
                        PublishedTimeControlOrder.Store(Order);
                        continue;
                    }
                    if (MessageType == TEXT("group"))
                    {
                        // The group budget meters the whole message, so the
                        // encoded size is checked before any staging.
                        if (!CanAdmitLinkageControl())
                        {
                            SendLinkageError(
                                TEXT("RESOURCE_LIMIT"),
                                TEXT("The linkage control queue is full."));
                            break;
                        }
                        FMtoUPendingPoseGroup Pending;
                        Pending.SessionId = ActiveSession;
                        FString GroupError;
                        FString GroupErrorCode = TEXT("INVALID_MESSAGE");
                        if (!FMtoUProtocol::ParseGroup(
                                Payload, Payload.Num(), Pending.Message, GroupError, &GroupErrorCode))
                        {
                            // An oversized group is refused with the frozen
                            // code and keeps the last complete display; a
                            // malformed one is structurally invalid.
                            if (GroupErrorCode == TEXT("RESOURCE_LIMIT"))
                            {
                                SendLinkageError(TEXT("RESOURCE_LIMIT"), GroupError);
                                continue;
                            }
                            SendErrorAndDisconnect(GroupErrorCode, GroupError);
                            break;
                        }
                        AdmitLinkageControl();
                        PendingPoseGroups.Enqueue(MoveTemp(Pending));
                        continue;
                    }
                    if (MessageType == TEXT("cache_frame"))
                    {
                        // Admission happens before parsing: a held frame
                        // never gains parsed-queue ownership beyond the
                        // frozen budget.
                        if (!HandleCacheFrame(MoveTemp(Payload)))
                        {
                            break;
                        }
                        continue;
                    }
                    if (MessageType == TEXT("cache_enter")
                        || MessageType == TEXT("cache_begin"))
                    {
                        FMtoUCacheCommand Command;
                        Command.EncodedBytes = Payload.Num();
                        FString CacheError;
                        FString ErrorCode = TEXT("INVALID_MESSAGE");
                        bool bShapeValid = true;
                        if (MessageType == TEXT("cache_begin"))
                        {
                            Command.Kind = FMtoUCacheCommand::EKind::Begin;
                            bShapeValid = FMtoUProtocol::ParseCacheBegin(
                                Payload,
                                Command.Begin,
                                CacheError,
                                ErrorCode);
                            // Frozen metadata/identity limits are recoverable:
                            // reject without closing so Maya can recapture.
                            if (!bShapeValid && ErrorCode != TEXT("INVALID_MESSAGE"))
                            {
                                // A structurally valid begin always switches
                                // intake identity. If later metadata fails,
                                // poison that identity so already-pipelined
                                // frame/end messages cannot inherit the prior
                                // upload or gain parsed queue ownership.
                                WorkerCacheUploadId = Command.Begin.UploadId;
                                bWorkerCacheUploadRejected = true;
                                CacheCommands.CancelUpload(
                                    ActiveSession, WorkerCacheUploadId);
                                bDidWork = true;
                                RecordDiagnostic({ActiveSession, ErrorCode, CacheError, {},
                                    EMtoUDiagnosticSeverity::Error, TEXT("Cache")});
                                SendWorkerPacket(*ClientSocket, FMtoUProtocol::EncodeError(
                                        ErrorCode,
                                        CacheError,
                                        CacheError,
                                        Command.Begin.UploadId));
                                continue;
                            }
                            if (bShapeValid)
                            {
                                // Later frame/end commands carry this upload
                                // identity for wholesale cancellation.
                                WorkerCacheUploadId = Command.Begin.UploadId;
                                bWorkerCacheUploadRejected = false;
                            }
                        }
                        else
                        {
                            Command.Kind = FMtoUCacheCommand::EKind::Enter;
                            bShapeValid = FMtoUProtocol::ParseCacheEnter(Payload, CacheError);
                        }
                        if (!bShapeValid)
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), CacheError);
                            break;
                        }
                        EnqueueCacheCommand(MoveTemp(Command));
                        continue;
                    }
                    if (MessageType == TEXT("cache_end"))
                    {
                        if (bWorkerCacheUploadRejected)
                        {
                            continue;
                        }
                        FString CacheError;
                        if (!FMtoUProtocol::ParseCacheEnd(Payload, CacheError))
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), CacheError);
                            break;
                        }
                        FMtoUCacheCommand Command;
                        Command.Kind = FMtoUCacheCommand::EKind::End;
                        EnqueueCacheCommand(MoveTemp(Command));
                        continue;
                    }
                    if (MessageType == TEXT("cache_clear"))
                    {
                        FString CacheError;
                        FMtoUCacheCommand Command;
                        Command.Kind = FMtoUCacheCommand::EKind::Clear;
                        if (!FMtoUProtocol::ParseCacheClear(Payload, Command.ClearId, CacheError))
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), CacheError);
                            break;
                        }
                        if (Command.ClearId > WorkerLastSeenClearId)
                        {
                            WorkerLastSeenClearId = Command.ClearId;
                            WorkerCacheUploadId = 0;
                            bWorkerCacheUploadRejected = false;
                        }
                        EnqueueCacheCommand(MoveTemp(Command));
                        continue;
                    }

                    bool bStructuralError = true;
                    if (!bFrameParsed)
                    {
                        if (MessageType != TEXT("frame"))
                        {
                            // Other defined types that cannot arrive here
                            // retain the parser's structural error response.
                            FMtoUProtocol::ParseFrame(Payload, Frame, Error, &FrameErrorCode);
                        }
                        SendErrorAndDisconnect(FrameErrorCode, Error);
                        break;
                    }
                    if (!FMtoUProtocol::ValidateFrame(
                            Frame,
                            WorkerExpectedBoneCount,
                            WorkerExpectedCurveCount,
                            Error,
                            bStructuralError,
                            &WorkerObjectCounts))
                    {
                        if (bStructuralError)
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), Error);
                            break;
                        }
                        UE_LOG(LogMtoULiveLinkSource, Warning, TEXT("Dropped frame: %s"), *Error);
                        RecordDiagnostic({ActiveSession, TEXT("FRAME_DROPPED"), TEXT("A live frame was dropped."), Error,
                            EMtoUDiagnosticSeverity::Warning, TEXT("Connection")});
                        SetStatus(FString::Printf(TEXT("Dropped frame: %s"), *Error));
                        continue;
                    }

                    const double ParseSeconds = FPlatformTime::Seconds() - ParseStart;
                    {
                        FScopeLock Lock(&PendingMutex);
                        RealtimeParseTiming.Add(ParseSeconds);
                        PendingFrame = FMtoUPendingFrame{ActiveSession, MoveTemp(Frame)};
                    }
                    SetStatus(TEXT("Connected to Maya"));
                }
            }
        }

        if (!bDidWork)
        {
            FPlatformProcess::Sleep(0.005f);
        }
    }

    SendStoppedRestart();
    MarkDisconnected();
    CloseSocket(*SocketSubsystem, ListenSocket);
    return 0;
}

bool FMtoULiveLinkSource::HandleInitOnGameThread(FMtoUInitMessage&& Message)
{
    check(IsInGameThread());
    const uint64 SessionId = GameThreadSession;
    if (IsRestartBlocked(SessionId)) { return false; }
    // Automatic reconnect requires a permit granted after successful recovery.
    // A manual connection carries the previous recovery report into the new session.
    if (GreetedSession != SessionId || (!ProtectedSubjects.IsEmpty() && !ValidateSubjectsOnGameThread()))
    {
        EnqueueErrorOnGameThread(TEXT("SUBJECT_CHANGED"), TEXT("The greeted target instance changed before init."));
        StopRestart(TEXT("SUBJECT_CHANGED"), TEXT("The greeted target instance changed before init."));
        return false;
    }
    const FMtoUCharacterSpace& CharacterSpace = LinkageSession.GetCharacterSpace();
    if (Message.SpaceRevision != CharacterSpace.Revision)
    {
        EnqueueErrorOnGameThread(TEXT("INVALID_MESSAGE"),
            TEXT("Init must repeat the space revision declared by Unreal in hello_ack."),
            FString::Printf(TEXT("init space revision %d, accepted %d"),
                Message.SpaceRevision, CharacterSpace.Revision));
        return false;
    }

    const bool bPrimary = Message.ObjectId == FMtoUObjectIds::Character;
    if (bPrimary)
    {
        // The primary opens the set; every later init of this connection
        // names the same set, in its order.
        if (!SessionObjects.IsEmpty())
        {
            NotePanelObjectsChanged(SessionId);
        }
        SessionObjects.Reset();
        ParticipatingActors.Reset();
        PendingApplication.Reset();
        RestoreGeneration.Reset();
        SetObjects = Message.SetObjects;
        StructuralRootEvidenceDeadline = FPlatformTime::Seconds() + StructuralRootEvidenceBudgetSeconds;
    }
    else if (SessionObjects.IsEmpty()
        || Message.SetObjects != SetObjects
        || !SetObjects.IsValidIndex(SessionObjects.Num())
        || SetObjects[SessionObjects.Num()] != Message.ObjectId
        || Message.SetRevision != NegotiatedSetRevision)
    {
        EnqueueErrorOnGameThread(
            TEXT("INVALID_MESSAGE"),
            TEXT("An init does not belong to the object set this connection negotiates."),
            FString::Printf(TEXT("init object '%s' of set [%s] at set revision %d"),
                *Message.ObjectId, *FString::Join(Message.SetObjects, TEXT(", ")),
                Message.SetRevision));
        return false;
    }

    // Hello chose the actual primary and protected the paired targets. A
    // single unpaired actor can preview, but an object set needs both pairings.
    const FMtoULinkagePairing* Pairing = LinkageSession.FindPairing(Message.ObjectId);
    const FProtectedSubject* Pinned = ProtectedSubjects.FindByPredicate(
        [&Message](const FProtectedSubject& Subject) { return Subject.ObjectId == Message.ObjectId; });
    if ((!bPrimary || SetObjects.Num() > 1) && (!Pairing || !Pinned))
    {
        EnqueueErrorOnGameThread(
            TEXT("PAIRING_REQUIRED"),
            TEXT("Pair both Binding actors with their Maya objects before connecting the set."),
            FString::Printf(
                TEXT("Maya object '%s' has no valid paired Binding actor; a set of %d objects needs a pairing for each."),
                *Message.ObjectId, SetObjects.Num()));
        return false;
    }
    AMtoULiveLinkActor* Actor = Pinned ? Pinned->Actor.Get() : nullptr;
    if (!Actor)
    {
        EnqueueErrorOnGameThread(TEXT("SUBJECT_CHANGED"), TEXT("The target is not the greeted instance."));
        return false;
    }
    if (!bPrimary)
    {
        const AMtoULiveLinkActor* PrimaryActor = SessionObjects[0].Actor.Get();
        if (PrimaryActor == Actor)
        {
            EnqueueErrorOnGameThread(
                TEXT("TARGET_ALREADY_PAIRED"),
                TEXT("One Binding actor cannot serve two objects of the set."),
                FString::Printf(TEXT("%s already serves the primary character."), *Actor->GetName()));
            return false;
        }
        FString Difference;
        if (CharacterSpace.Mode == EMtoUCharacterSpace::BindingOrigin && PrimaryActor
            && !MtoUSharesAnchor(PrimaryActor->GetActorTransform(), Actor->GetActorTransform(), Difference))
        {
            const FString Details = FString::Printf(
                TEXT("%s stands %s %s; align the two targets or choose Level World."),
                *Actor->GetName(), *Difference, *PrimaryActor->GetName());
            Actor->SetConnectionState(EMtoUConnectionState::Error, Details, TEXT("ANCHOR_MISMATCH"));
            EnqueueErrorOnGameThread(
                TEXT("ANCHOR_MISMATCH"),
                TEXT("Binding Origin requires the second Binding actor to share the primary placement."),
                Details);
            return false;
        }
    }

    ParticipatingActors.Add(Actor);
    bool bAutomaticNegotiation = false;
    {
        FScopeLock Lock(&RestartMutex);
        bAutomaticNegotiation = Restart.Phase == FMtoURestartOperation::EPhase::Reconnecting
            && Restart.ActiveSession == SessionId;
    }
    if (!bAutomaticNegotiation)
    {
        Actor->SetConnectionState(EMtoUConnectionState::Validating);
    }

    // One user-facing text for every invalid-Binding refusal.
    const TCHAR* const InvalidBindingMessage =
        TEXT("The MtoU_LiveLink binding is invalid.");
    UMtoULiveLinkBinding* Binding = Actor->GetBinding();
    if (!Binding)
    {
        const FString Details = FString::Printf(
            TEXT("%s has no MtoU_LiveLink Binding."), *Actor->GetName());
        Actor->SetConnectionState(EMtoUConnectionState::Error, Details, FMtoUCompositionFailures::InvalidBinding);
        EnqueueErrorOnGameThread(
            FMtoUCompositionFailures::InvalidBinding,
            InvalidBindingMessage,
            Details);
        return false;
    }
    // Freeze the required skeleton of every enabled mesh for this session.
    const FMtoUCharacterComposition Composition = FMtoUCharacterComposition::Resolve(Binding);
    if (!Composition.IsUsable())
    {
        const FString Details = FString::Printf(
            TEXT("%s character composition is not usable:\n%s"),
            *Actor->GetName(),
            *Composition.Diagnostics);
        Actor->SetConnectionState(EMtoUConnectionState::Error, Details, Composition.FailureCategory);
        EnqueueErrorOnGameThread(
            Composition.FailureCategory,
            Composition.FailureCategory == FMtoUCompositionFailures::SkeletonMismatch
                ? TEXT("The character has incompatible required skeletal dependencies.")
                : InvalidBindingMessage,
            Details);
        return false;
    }
    USkeletalMesh* DriverMesh = Composition.Parts[0].Mesh;

    const bool bModelWorkflow = Message.Workflow == FMtoUWorkflows::Model;
    const FMtoUPreviewReadiness Readiness = Actor->GetPreviewReadiness();
    if (bModelWorkflow && !Readiness.IsUsable())
    {
        // Model preview must refuse without changing the visible target until
        // an explicit Refresh produces a ready Generated Preview. Negotiation
        // consumes readiness and never modifies it.
        const FString Details = FString::Printf(
            TEXT("%s has no ready Generated Preview Skeletal Mesh. Run Refresh Preview in Unreal before connecting in the Model workflow."),
            *Actor->GetName());
        Actor->SetConnectionState(EMtoUConnectionState::PreviewNotReady, Details, TEXT("PREVIEW_NOT_READY"));
        EnqueueErrorOnGameThread(
            TEXT("PREVIEW_NOT_READY"),
            TEXT("The Model workflow requires a ready Generated Preview Skeletal Mesh."),
            Details);
        return false;
    }

    // Animation drives the bound Primary Driver Skeletal Mesh; Model drives the
    // Generated garment, the original Driver follower, and every enabled part.
    // Either way the streamed library is the composed character's Morph Targets,
    // so a name that only some meshes own still reaches the meshes that have it.
    USkeletalMesh* Mesh = bModelWorkflow ? Readiness.GeneratedPreview : DriverMesh;
    FMtoUTargetDescription Target;
    Target.bAllowUnusedSourceBones = true;
    Target.BoneOwners = Composition.BoneOwners;
    const FReferenceSkeleton& Required = Composition.RequiredSkeleton;
    for (int32 Index = 0; Index < Required.GetNum(); ++Index)
    {
        Target.Bones.Add({Required.GetBoneName(Index), Required.GetParentIndex(Index)});
    }
    for (const TObjectPtr<UMorphTarget>& Morph : Mesh->GetMorphTargets())
    {
        if (Morph) { Target.MorphTargetNames.AddUnique(Morph->GetFName()); }
    }
    Composition.AppendMorphNames(Target.MorphTargetNames);
    const int32 TargetMorphCount = Target.MorphTargetNames.Num();

    FMtoUCharacterDescription Character;
    Character.Bones = Message.Bones;
    Character.CurveNames = Message.Curves;
    FMtoUNegotiationOutcome Outcome =
        FMtoUConnectionNegotiator::Negotiate(Character, Target);
    if (!Outcome.bUsable)
    {
        const FString Details = FString::Printf(
            TEXT("%s skeleton cannot be mapped:\n%s"),
            *Actor->GetName(),
            *Outcome.TechnicalDetails());
        Actor->SetConnectionState(EMtoUConnectionState::Error, Details, Outcome.FailureCategory);
        EnqueueErrorOnGameThread(
            Outcome.FailureCategory,
            bPrimary
                ? TEXT("The Maya and Unreal skeletons do not match.")
                : TEXT("The second object's Maya and Unreal skeletons do not match."),
            Details);
        return false;
    }

    const auto JoinNames = [](const TArray<FName>& Names)
    {
        TArray<FString> Text;
        Text.Reserve(Names.Num());
        for (const FName Name : Names)
        {
            Text.Add(Name.ToString());
        }
        return Text.IsEmpty() ? FString(TEXT("none")) : FString::Join(Text, TEXT(", "));
    };
    // A zero-name manifest declares an intentionally bone-driven outfit: its
    // empty Accepted Preview Morph set is valid even with BS transmission
    // enabled. Only a non-empty manifest with zero accepted names is a failed
    // pairing, so it keeps blocking with PREVIEW_MORPH_MISMATCH.
    const bool bZeroMorphManifest = bModelWorkflow
        && Message.bBlendshapesEnabled
        && Message.Curves.IsEmpty();
    const bool bPartialMorphCoverage = bModelWorkflow
        && Message.bBlendshapesEnabled
        && !bZeroMorphManifest
        && (!Outcome.MayaOnlyMorphNames.IsEmpty() || !Outcome.UnrealOnlyMorphNames.IsEmpty());
    if (bModelWorkflow)
    {
        const int32 AcceptedCount = Message.bBlendshapesEnabled
            ? Outcome.AcceptedCurveNames.Num()
            : 0;
        const bool bEmptyRequiredIntersection = Message.bBlendshapesEnabled
            && !bZeroMorphManifest
            && Outcome.AcceptedCurveIndices.IsEmpty();
        const EMtoUModelDiagnosticLevel DiagnosticLevel = bEmptyRequiredIntersection
            ? EMtoUModelDiagnosticLevel::Error
            : Message.bBlendshapesEnabled
                ? (bPartialMorphCoverage
                    ? EMtoUModelDiagnosticLevel::Partial
                    : EMtoUModelDiagnosticLevel::Full)
                : EMtoUModelDiagnosticLevel::BoneOnly;
        const FString Indicator = bEmptyRequiredIntersection
            ? TEXT("ERROR: No accepted Preview Morphs.")
            : bZeroMorphManifest
                ? TEXT("Bone-driven outfit: the current Maya outfit declares no BlendShapes.")
                : Message.bBlendshapesEnabled
                    ? (bPartialMorphCoverage
                        ? TEXT("YELLOW: Partial Preview Morph coverage.")
                        : TEXT("Full Preview Morph coverage."))
                    : TEXT("ORANGE: Bone-only diagnostic; not valid for model acceptance.");
        Actor->SetModelDiagnostics(
            FString::Printf(
                TEXT("%s\nMaya current BlendShape count: %d\nModel display Morph total: %d\nAccepted count: %d\nMaya-only count: %d (%s)\nUE-only count: %d (%s)"),
                *Indicator,
                Message.Curves.Num(),
                TargetMorphCount,
                AcceptedCount,
                Outcome.MayaOnlyMorphNames.Num(),
                *JoinNames(Outcome.MayaOnlyMorphNames),
                Outcome.UnrealOnlyMorphNames.Num(),
                *JoinNames(Outcome.UnrealOnlyMorphNames)),
            DiagnosticLevel);
    }

    if (bModelWorkflow && Message.bBlendshapesEnabled
        && !bZeroMorphManifest
        && Outcome.AcceptedCurveIndices.IsEmpty())
    {
        // BS transmission with a non-empty manifest and zero accepted Preview
        // Morphs is blocking; the user must fix the pairing or explicitly
        // disable BS transmission.
        const FString Details = FString::Printf(
            TEXT("%s has no Morph Target intersection between Maya and the Model display meshes.\nMaya-only: %d, Unreal-only: %d."),
            *Actor->GetName(),
            Outcome.MayaOnlyMorphNames.Num(),
            Outcome.UnrealOnlyMorphNames.Num());
        Actor->SetConnectionState(EMtoUConnectionState::PreviewMorphMismatch, Details, TEXT("PREVIEW_MORPH_MISMATCH"));
        EnqueueErrorOnGameThread(
            TEXT("PREVIEW_MORPH_MISMATCH"),
            TEXT("Model preview with BS transmission requires at least one accepted Morph Target."),
            Details);
        return false;
    }

    if (!Client || !SourceGuid.IsValid())
    {
        EnqueueErrorOnGameThread(
            TEXT("INTERNAL_ERROR"), TEXT("The Unreal Live Link client is unavailable."));
        return false;
    }
    if (!IsCurrentSession(SessionId) || IsRestartBlocked(SessionId) || !ValidateSubjectsOnGameThread())
    {
        return false;
    }

    FMtoUSessionObject Object;
    Object.ObjectId = Message.ObjectId;
    Object.Workflow = Message.Workflow;
    Object.SubjectKey = FLiveLinkSubjectKey(SourceGuid, MtoUSubjectNameForObject(Message.ObjectId));
    Object.Actor = Actor;
    Object.bPairedAtNegotiation = Pairing != nullptr;
    Object.ExpectedBoneCount = Message.Bones.Num();
    Object.ExpectedCurveCount = Message.Curves.Num();
    Object.NegotiatedRevision = Message.Revision;
    if (bPrimary)
    {
        NegotiatedSetRevision = Message.SetRevision;
        LinkageSession.NegotiateIdentity(Message.ObjectId, NegotiatedSetRevision);
        CacheSession.BeginSession(
            {Object.ExpectedBoneCount, Object.ExpectedCurveCount, Object.NegotiatedRevision});
    }
    else
    {
        LinkageSession.NegotiateObject(Message.ObjectId);
    }
    Object.SourceBoneIndices.Init(INDEX_NONE, Required.GetNum());
    for (int32 MayaIndex = 0; MayaIndex < Outcome.TargetBoneIndices.Num(); ++MayaIndex)
    {
        const int32 TargetIndex = Outcome.TargetBoneIndices[MayaIndex];
        if (TargetIndex != INDEX_NONE) { Object.SourceBoneIndices[TargetIndex] = MayaIndex; }
    }
    Object.SourceBindLocalPose.Reset(Required.GetNum());
    Object.TargetRefLocalPose = Required.GetRefBonePose();
    Object.BoneParents.Reset(Required.GetNum());
    for (int32 Index = 0; Index < Required.GetNum(); ++Index)
    {
        Object.SourceBindLocalPose.Add(Message.SourceBindLocalPose[Object.SourceBoneIndices[Index]]);
        Object.BoneParents.Add(Required.GetParentIndex(Index));
    }
    if (CharacterSpace.Mode == EMtoUCharacterSpace::LevelWorld)
    {
        TArray<FMtoUWeightedBoneReference> Evidence;
        if (Composition.CollectStructuralRootEvidence(bModelWorkflow ? Mesh : nullptr, Evidence))
        {
            Object.StructuralRootCorrection = FMtoUProtocol::FindStructuralRootCorrection(
                Object.SourceBindLocalPose, Object.TargetRefLocalPose[0], Object.BoneParents, Evidence,
                [this, &Composition](FMtoUStructuralRootImportEvidence& Import)
                {
                    return Composition.ReadStructuralRootImportEvidence(StructuralRootEvidenceDeadline, Import);
                });
        }
    }
    // A bone-only session streams no Morph values at all. StaticData, the
    // ready reply, and the per-frame accepted indices must all agree on the
    // empty accepted set even though Maya still sends the full curve manifest.
    const bool bBoneOnlySession = bModelWorkflow && !Message.bBlendshapesEnabled;
    Object.AcceptedCurveIndices = bBoneOnlySession
        ? TArray<int32>()
        : Outcome.AcceptedCurveIndices;
    Object.AcceptedCurveNames = bBoneOnlySession
        ? TArray<FName>()
        : Outcome.AcceptedCurveNames;
    Message.Bones = Target.Bones;
    Object.ExpectedPrimaryMesh = Mesh;
    for (int32 PartIndex = 1; PartIndex < Composition.Parts.Num(); ++PartIndex)
    {
        const FMtoUCharacterPartResolution& Part = Composition.Parts[PartIndex];
        if (Part.bEnabled && Part.Mesh)
        {
            Object.ExpectedDisplayParts.Add({Part.PartId, Part.Mesh, Part.Name});
        }
    }
    Object.TargetBoneNames.Reserve(Target.Bones.Num());
    for (const FMtoUDescriptionBone& Bone : Target.Bones)
    {
        Object.TargetBoneNames.Add(Bone.Name);
    }
    Object.NegotiatedState = bBoneOnlySession
        ? EMtoUConnectionState::ConnectedBoneOnly
        : bPartialMorphCoverage
            ? EMtoUConnectionState::ConnectedPartialMorph
            : bPrimary
                ? EMtoUConnectionState::Connected
                : EMtoUConnectionState::ConnectedAsSecondObject;
    FMtoUDiagnosticRecord& Warning = Object.NegotiationWarning;
    if (bBoneOnlySession || bPartialMorphCoverage || !Outcome.BoneNameMappings.IsEmpty())
    {
        Warning.SessionId = SessionId;
        Warning.Source = TEXT("Connection");
        Warning.Severity = EMtoUDiagnosticSeverity::Warning;
        if (bBoneOnlySession)
        {
            Warning.Code = TEXT("PREVIEW_BONE_ONLY");
            Warning.RawMessage = TEXT("Model preview is using bones only.");
        }
        else if (bPartialMorphCoverage)
        {
            Warning.Code = TEXT("PREVIEW_PARTIAL_MORPH");
            Warning.RawMessage = TEXT("Model preview has partial Morph Target coverage.");
            Warning.RawDetails = FString::Printf(TEXT("Maya-only: %s\nUnreal-only: %s"),
                *JoinNames(Outcome.MayaOnlyMorphNames), *JoinNames(Outcome.UnrealOnlyMorphNames));
        }
        else
        {
            Warning.Code = TEXT("BONE_NAME_MAPPING");
            Warning.RawMessage = TEXT("Negotiation mapped renamed bones.");
        }
        if (!Outcome.BoneNameMappings.IsEmpty())
        {
            if (!Warning.RawDetails.IsEmpty())
            {
                Warning.RawDetails += TEXT("\n");
            }
            Warning.RawDetails += FString::Join(Outcome.BoneNameMappings, TEXT("\n"));
        }
    }
    Client->PushSubjectStaticData_AnyThread(
        Object.SubjectKey,
        ULiveLinkAnimationRole::StaticClass(),
        FMtoUProtocol::MakeStaticData(
            Message,
            bBoneOnlySession ? TArray<FName>() : Outcome.AcceptedCurveNames));

    FMtoUOutgoing Reply;
    Reply.SessionId = SessionId;
    Reply.Packet = FMtoUProtocol::EncodeReady(
        Outcome.MayaOnlyMorphNames,
        Outcome.UnrealOnlyMorphNames,
        Outcome.BoneNameMappings,
        Message.Workflow,
        TargetMorphCount,
        bBoneOnlySession ? 0 : Outcome.AcceptedCurveNames.Num(),
        Object.NegotiatedRevision,
        static_cast<int32>(SessionId),
        Message.ObjectId,
        NegotiatedSetRevision,
        CharacterSpace.Revision,
        Pinned->InstanceId);
    Reply.ExpectedBoneCount = Object.ExpectedBoneCount;
    Reply.ExpectedCurveCount = Object.ExpectedCurveCount;
    Reply.bReady = true;
    Reply.ReadyObjectId = Message.ObjectId;
    SessionObjects.Add(MoveTemp(Object));
    NotePanelObjectsChanged(SessionId);
    Reply.bSetComplete = SessionObjects.Num() == SetObjects.Num();
    if (Reply.bSetComplete)
    {
        for (const FMtoUSessionObject& Negotiated : SessionObjects)
        {
            const FMtoUDiagnosticRecord& ObjectWarning = Negotiated.NegotiationWarning;
            if (ObjectWarning.IsEmpty())
            {
                continue;
            }
            if (Reply.NegotiationWarning.IsEmpty())
            {
                Reply.NegotiationWarning = ObjectWarning;
            }
            else
            {
                Reply.NegotiationWarning.RawDetails += TEXT("\n") + Negotiated.ObjectId + TEXT(": ")
                    + ObjectWarning.RawMessage + TEXT("\n") + ObjectWarning.RawDetails;
            }
        }
        ProtectedSubjects.RemoveAll([this](const FProtectedSubject& Subject)
            { return !SetObjects.Contains(Subject.ObjectId); });
    }
    if (!ValidateSubjectsOnGameThread())
    {
        RequestSessionEndOnGameThread(SessionId, EMtoUSessionEndReason::SubjectChanged);
        return false;
    }
    if (Reply.bSetComplete)
    {
        // Install the displays together after every object validated.
        for (const FMtoUSessionObject& Negotiated : SessionObjects)
        {
            AMtoULiveLinkActor* TargetActor = Negotiated.Actor.Get();
            TargetActor->SetDisplayCharacterSpace(CharacterSpace.Mode);
            TargetActor->SetLiveLinkSubject(Negotiated.SubjectKey.SubjectName);
            if (Negotiated.Workflow == FMtoUWorkflows::Model)
            {
                TargetActor->ShowGeneratedPreview(Negotiated.NegotiatedState == EMtoUConnectionState::ConnectedBoneOnly);
            }
            else
            {
                TargetActor->ShowDriverMesh();
            }
            const FMtoUDiagnosticRecord& ObjectWarning = Negotiated.NegotiationWarning;
            if (bAutomaticNegotiation)
            {
                TargetActor->SetConnectionState(EMtoUConnectionState::Reconnecting,
                    TEXT("Waiting for the complete reconnected object set to become Ready."));
            }
            else
            {
                TargetActor->SetConnectionState(Negotiated.NegotiatedState,
                    ObjectWarning.RawDetails.IsEmpty() ? ObjectWarning.RawMessage
                        : ObjectWarning.RawMessage + TEXT("\n") + ObjectWarning.RawDetails,
                    ObjectWarning.Code);
                TargetActor->NoteSessionStreaming();
            }
        }
    }
    OutgoingReplies.Enqueue(MoveTemp(Reply));
    return true;
}

void FMtoULiveLinkSource::DrainLinkageHellosOnGameThread()
{
    check(IsInGameThread());
    FMtoUPendingHello Hello;
    while (PendingHellos.Dequeue(Hello))
    {
        ReleaseLinkageControl();
        if (Hello.SessionId == 0 || !IsSessionActiveOnGameThread(Hello.SessionId))
        {
            continue;
        }
        bool bAllowed = true;
        const bool bAutomatic = !Hello.Message.RestartToken.IsEmpty();
        if (GreetedSession == Hello.SessionId)
        {
            if (Hello.Message.MayaSubjectId == MayaSubjectId)
            {
                // Duplicate greetings cannot renegotiate a capability.
                Hello.Message.bRealtimeMetrics = RealtimeMetricsSession == Hello.SessionId;
                LinkageSession.NoteHello(Hello.Message, SourceInstanceId);
            }
            else
            {
                RequestSessionEndOnGameThread(Hello.SessionId, EMtoUSessionEndReason::SubjectChanged);
            }
            continue;
        }
        if (bAutomatic)
        {
            const bool bSameSubjects = ValidateSubjectsOnGameThread();
            FScopeLock Lock(&RestartMutex);
            ExpireRestartLocked();
            const bool bReplacement = Restart.ActiveSession == Hello.SessionId && Restart.OldSession != Hello.SessionId;
            bAllowed = bReplacement && Restart.Phase == FMtoURestartOperation::EPhase::Permitted
                && Restart.bPermitDelivered && Restart.Token == Hello.Message.RestartToken
                && Hello.Message.MayaSubjectId == MayaSubjectId && bSameSubjects;
            if (bAllowed)
            {
                Restart.Token.Reset();
                Restart.Phase = FMtoURestartOperation::EPhase::Reconnecting;
            }
            else if (bReplacement)
            {
                Restart.Stop(TEXT("SUBJECT_CHANGED"), TEXT("The automatic reconnect subject changed or its permit was spent."));
                RecordSessionEnd({Hello.SessionId, Restart.Code, Restart.Detail, {},
                    EMtoUDiagnosticSeverity::Error, TEXT("Connection")});
                bRestartStatusDirty = true;
                // The worker delivers the terminal reason in the reply form
                // that matches the state of the greeting.
                continue;
            }
        }
        else
        {
            FScopeLock Lock(&RestartMutex);
            if (Restart.IsActive())
            {
                Restart.Stop(TEXT("RESTART_CANCELLED"), TEXT("An explicit connection replaced the automatic intent."));
            }
            Restart = FMtoURestartOperation();
            SetPanelNegotiationPhase(Hello.SessionId, EMtoUSessionPhase::Validating);
        }
        if (!bAllowed)
        {
            const FMtoUDiagnosticRecord Reason{Hello.SessionId, TEXT("SUBJECT_CHANGED"),
                TEXT("The automatic reconnect subject changed or its permit was spent."), {},
                EMtoUDiagnosticSeverity::Error, TEXT("Connection")};
            RecordSessionEnd(Reason);
            FMtoUOutgoing Refusal;
            Refusal.SessionId = Hello.SessionId;
            Refusal.Packet = FMtoUProtocol::EncodeError(Reason.Code, Reason.RawMessage);
            Refusal.bCloseAfter = true;
            OutgoingReplies.Enqueue(MoveTemp(Refusal));
            continue;
        }
        FMtoUDiagnosticRecord Refusal;
        Refusal.SessionId = Hello.SessionId;
        Refusal.Severity = EMtoUDiagnosticSeverity::Error;
        Refusal.Source = TEXT("Connection");
        if (!bAutomatic && CaptureSubjectsOnGameThread(Refusal))
        {
            MayaSubjectId = Hello.Message.MayaSubjectId;
        }

        FMtoUCharacterSpace CharacterSpace;
        if (Refusal.IsEmpty())
        {
            const AMtoULiveLinkActor* Primary = ProtectedSubjects[0].Actor.Get();
            check(ProtectedSubjects[0].ObjectId == FMtoUObjectIds::Character && Primary);
            CharacterSpace.Mode = Primary->GetCharacterSpace();
            if (CharacterSpace.Mode == EMtoUCharacterSpace::BindingOrigin)
            {
                CharacterSpace.Anchor = Primary->GetActorTransform();
            }
            if ((CharacterSpace.Mode != EMtoUCharacterSpace::LevelWorld
                    && CharacterSpace.Mode != EMtoUCharacterSpace::BindingOrigin)
                || !CharacterSpace.Anchor.IsValid() || CharacterSpace.Anchor.Rotator().ContainsNaN())
            {
                Refusal.Code = TEXT("INVALID_MESSAGE");
                Refusal.RawMessage = TEXT("The primary Binding actor has an invalid character space or placement.");
            }
        }
        if (!Refusal.IsEmpty())
        {
            if (bAutomatic)
            {
                StopRestart(Refusal.Code, Refusal.RawMessage);
                continue;
            }
            RecordSessionEnd(Refusal);
            FMtoUOutgoing Error;
            Error.SessionId = Hello.SessionId;
            Error.Packet = FMtoUProtocol::EncodeError(Refusal.Code, Refusal.RawMessage, Refusal.RawDetails);
            Error.bCloseAfter = true;
            OutgoingReplies.Enqueue(MoveTemp(Error));
            continue;
        }

        GreetedSession = Hello.SessionId;
        RealtimeMetricsSession = Hello.Message.bRealtimeMetrics ? Hello.SessionId : 0;
        if (LinkageSession.GetSessionId() != static_cast<int32>(Hello.SessionId))
        { LinkageSession.BeginSession(static_cast<int32>(Hello.SessionId)); }
        LinkageSession.SetCharacterSpace(CharacterSpace);
        LinkageSession.NoteHello(Hello.Message, SourceInstanceId);
    }
}

int32 FMtoULiveLinkSource::DrainTimeControlsOnGameThread()
{
    check(IsInGameThread());
    const uint64 ThroughOrder = PublishedTimeControlOrder.Load();
    int32 LeavesDrained = 0;
    while (true)
    {
        const FMtoUPendingLinkageControl* Head = PendingLinkageControls.Peek();
        const bool bLinkage = Head && Head->IntakeOrder <= ThroughOrder;
        uint64 CacheOrder = 0;
        const bool bCache = CacheCommands.PeekOrder(CacheOrder) && CacheOrder <= ThroughOrder;
        if (!bLinkage && !bCache)
        {
            break;
        }
        if (bCache && (!bLinkage || CacheOrder < Head->IntakeOrder))
        {
            FMtoUCacheCommand Command;
            // Cancellation may replace the cache head between peek and take.
            // Never take the replacement if it follows the next linkage control.
            if (CacheCommands.TryConsume(Command, bLinkage ? Head->IntakeOrder - 1 : ThroughOrder))
            {
                HandleCacheCommandOnGameThread(Command);
            }
        }
        else
        {
            FMtoUPendingLinkageControl Control;
            if (PendingLinkageControls.Dequeue(Control))
            {
                ReleaseLinkageControl();
                if (Control.Kind == FMtoUPendingLinkageControl::EKind::LeaveLinkage)
                {
                    ++LeavesDrained;
                }
                HandleLinkageControlOnGameThread(Control);
            }
        }
    }
    return LeavesDrained;
}

void FMtoULiveLinkSource::HandleLinkageControlOnGameThread(const FMtoUPendingLinkageControl& Control)
{
    check(IsInGameThread());
    const double NowSeconds = FPlatformTime::Seconds();
    int32 SessionId = INDEX_NONE;
    switch (Control.Kind)
    {
    case FMtoUPendingLinkageControl::EKind::Mode:
        SessionId = Control.Mode.SessionId;
        break;
    case FMtoUPendingLinkageControl::EKind::LeaveLinkage:
        SessionId = Control.LeaveLinkage.SessionId;
        break;
    case FMtoUPendingLinkageControl::EKind::RemoveObject:
        SessionId = Control.RemoveObject.SessionId;
        break;
    }
    if (SessionId == INDEX_NONE || SessionId < 1
        || !IsSessionActiveOnGameThread(static_cast<uint64>(SessionId)))
    {
        return;
    }
    if (LinkageSession.GetSessionId() != SessionId)
    {
        LinkageSession.BeginSession(SessionId);
    }
    switch (Control.Kind)
    {
    case FMtoUPendingLinkageControl::EKind::Mode:
        LinkageSession.NoteMode(Control.Mode, NowSeconds);
        break;
    case FMtoUPendingLinkageControl::EKind::LeaveLinkage:
        LinkageSession.NoteLeaveLinkage(Control.LeaveLinkage, NowSeconds);
        break;
    case FMtoUPendingLinkageControl::EKind::RemoveObject:
        LinkageSession.NoteRemoveObject(Control.RemoveObject);
        break;
    }
}

void FMtoULiveLinkSource::IntakeLinkageGroupsOnGameThread()
{
    check(IsInGameThread());
    const double NowSeconds = FPlatformTime::Seconds();
    FMtoUPendingPoseGroup Pending;
    while (PendingPoseGroups.Dequeue(Pending))
    {
        ReleaseLinkageControl();
        if (Pending.SessionId == 0 || !IsSessionActiveOnGameThread(Pending.SessionId))
        {
            continue;
        }
        if (LinkageSession.GetSessionId() != static_cast<int32>(Pending.SessionId))
        {
            LinkageSession.BeginSession(static_cast<int32>(Pending.SessionId));
        }
        LinkageSession.StagePoseGroup(Pending.Message, NowSeconds);
    }
}

void FMtoULiveLinkSource::CommitLinkageGroupOnGameThread()
{
    check(IsInGameThread());
    // The published group answers first: its evidence follows only once the
    // displays really hold it, and no newer group is published meanwhile, so
    // a display can never mix two generations.
    if (PendingApplication.IsSet())
    {
        const FMtoULinkageView View = LinkageSession.GetView();
        if (View.Mode != TEXT("linkage")
            || View.Identity.ModeRevision != PendingApplication->ModeRevision
            || !LinkageSession.IsIssued(
                PendingApplication->EvalId, PendingApplication->IssueSerial))
        {
            // The mode moved on or the target was cancelled: the group is never
            // confirmed and the display returns to the last complete one.
            PendingApplication.Reset();
            RollBackPendingApplicationOnGameThread();
        }
        else
        {
            bool bApplied = false;
            TArray<FMtoUAppliedComponent> Components;
            FString Reason;
            if (!ResolvePendingApplicationOnGameThread(
                    PendingApplication.GetValue(), bApplied, Components, Reason))
            {
                return;
            }
            // The barrier decided: this is the only place the record is
            // released, so the evidence below always names the group it was.
            const FMtoUPendingApplication Done = MoveTemp(PendingApplication.GetValue());
            PendingApplication.Reset();
            if (!bApplied)
            {
                RollBackPendingApplicationOnGameThread();
            }
            LinkageSession.NoteGroupApplied(
                Done.EvalId,
                Done.SampleSerial,
                bApplied,
                Done.DisplayFrame,
                Components,
                Reason,
                FPlatformTime::Seconds());
            return;
        }
    }
    if (!FinishDisplayRestoreOnGameThread())
    {
        return;
    }

    // One staged group is published per Update() so a burst of answers can
    // never starve the editor tick.
    FMtoUPoseGroupMessage Group;
    if (!LinkageSession.TakeNextStagedGroup(Group))
    {
        return;
    }
    TArray<FMtoUAppliedComponent> Components;
    FString Reason;
    if (!ApplyPoseGroupOnGameThread(Group, Components, Reason))
    {
        LinkageSession.NoteGroupApplied(
            Group.EvalId,
            Group.SampleSerial,
            false,
            Group.UeDisplayFrame,
            Components,
            Reason,
            FPlatformTime::Seconds());
    }
}

void FMtoULiveLinkSource::RemoveSecondaryObjectOnGameThread(
    const FString& ObjectId, int32 SetRevision)
{
    check(IsInGameThread());
    const int32 Index = SessionObjects.IndexOfByPredicate(
        [&ObjectId](const FMtoUSessionObject& Object) { return Object.ObjectId == ObjectId; });
    ClearRealtimeApplications();
    FString Residual;
    if (Index <= 0)
    {
        Residual = FString::Printf(TEXT("object '%s' is not a removable object of the negotiated set"), *ObjectId);
    }
    else
    {
        // 1. The old set's published group is never confirmed: every object
        //    returns to its last complete group.
        if (PendingApplication.IsSet())
        {
            PendingApplication.Reset();
            RollBackPendingApplicationOnGameThread();
        }
        // 2. The object's own writers come back while the primary's stay
        //    muted, so the primary's takeover is never interrupted.
        const FMtoULinkageHooks& Hooks = LinkageSession.GetHooks();
        if (LinkageSession.GetView().bTakeoverHeld && Hooks.RestoreObject)
        {
            FString RestoreError;
            FString RestoreCode;
            if (!Hooks.RestoreObject(ObjectId, RestoreError, RestoreCode))
            {
                Residual = RestoreError.IsEmpty() ? RestoreCode : RestoreError;
            }
        }
        // 3. The object leaves the stream: its subject goes away and its
        //    displays show their own Binding state again.
        FMtoUSessionObject Removed = MoveTemp(SessionObjects[Index]);
        SessionObjects.RemoveAt(Index);
        NotePanelObjectsChanged(GameThreadSession);
        SetObjects.Remove(ObjectId);
        ProtectedSubjects.RemoveAll([&ObjectId](const FProtectedSubject& Subject)
            { return Subject.ObjectId == ObjectId; });
        ParticipatingActors.Remove(Removed.Actor);
        if (AMtoULiveLinkActor* RemovedActor = Removed.Actor.Get())
        {
            for (int32 HeldIndex = HeldDisplays.Num() - 1; HeldIndex >= 0; --HeldIndex)
            {
                USkeletalMeshComponent* Display = HeldDisplays[HeldIndex].Get();
                if (!Display || Display->GetOwner() == RemovedActor)
                {
                    if (Display)
                    {
                        Display->SetComponentTickEnabled(true);
                    }
                    HeldDisplays.RemoveAt(HeldIndex);
                }
            }
        }
        ReleaseSessionObjectOnGameThread(Removed, EMtoUConnectionState::RemovedFromSet);
    }
    NegotiatedSetRevision = SetRevision;
    // 4. The new set is confirmed; the worker stops expecting the object's
    //    frame rows once Maya can see this packet.
    LinkageSession.CompleteObjectRemoval(ObjectId, SetRevision, Residual);
    FMtoUOutgoing Reply;
    Reply.SessionId = GameThreadSession;
    Reply.Packet = FMtoUProtocol::EncodeObjectRemoved(
        static_cast<int32>(GameThreadSession), ObjectId, SetRevision, Residual.IsEmpty(),
        Residual.IsEmpty() ? FString(TEXT("the removed target was restored")) : Residual);
    Reply.RemovedObjectId = ObjectId;
    Reply.bControl = true;
    AdmitOutgoingControl();
    OutgoingReplies.Enqueue(MoveTemp(Reply));
    if (!Residual.IsEmpty())
    {
        // A removal that cannot restore its object ends the whole set rather
        // than continuing with a target nobody can hand back.
        EnqueueErrorOnGameThread(
            TEXT("RECOVERY_REFUSED"),
            TEXT("The second object could not be restored; the connection ended."),
            Residual);
    }
}

AMtoULiveLinkActor* FMtoULiveLinkSource::FindNegotiatedActorOnGameThread(const FString& ObjectId) const
{
    check(IsInGameThread());
    if (GameThreadSession == 0)
    {
        return nullptr;
    }
    for (const FMtoUSessionObject& Object : SessionObjects)
    {
        if (Object.ObjectId == ObjectId)
        {
            return Object.Actor.Get();
        }
    }
    return nullptr;
}

void FMtoULiveLinkSource::NotePairingChangedOnGameThread()
{
    check(IsInGameThread());
    if (!ProtectedSubjects.IsEmpty() && !ValidateSubjectsOnGameThread())
    {
        if (HandleProtectedRestartEndRequest(EMtoUSessionEndReason::SubjectChanged, true)) { return; }
        uint64 Current = 0;
        { FScopeLock Lock(&PendingMutex); Current = CurrentWorkerSession; }
        if (Current)
        {
            RequestSessionEndOnGameThread(Current, EMtoUSessionEndReason::SubjectChanged);
        }
        else
        {
            StopRestart(TEXT("SUBJECT_CHANGED"), TEXT("The explicit target pairing changed."));
        }
        return;
    }
    if (GameThreadSession == 0) { return; }
    for (const FMtoUSessionObject& Object : SessionObjects)
    {
        const FMtoULinkagePairing* Pairing = LinkageSession.FindPairing(Object.ObjectId);
        const AMtoULiveLinkActor* Paired = Pairing ? Pairing->Actor.Get() : nullptr;
        if (Paired == Object.Actor.Get() || (!Paired && !Object.bPairedAtNegotiation))
        {
            continue;
        }
        // The stream would keep driving the negotiated actor while a takeover
        // followed the new pairing; ending the connection restores whatever
        // linkage holds and makes Maya negotiate the set again.
        const AMtoULiveLinkActor* Negotiated = Object.Actor.Get();
        EnqueueErrorOnGameThread(
            TEXT("PAIRING_REQUIRED"),
            TEXT("A paired target of the connected set changed; connect again."),
            FString::Printf(
                TEXT("Maya object '%s' was negotiated with %s and is now %s."),
                *Object.ObjectId,
                Negotiated ? *Negotiated->GetPathName() : TEXT("a removed actor"),
                Paired ? *FString::Printf(TEXT("paired with %s"), *Paired->GetPathName()) : TEXT("unpaired")));
        return;
    }
}

void FMtoULiveLinkSource::ReleaseSessionObjectOnGameThread(
    FMtoUSessionObject& Object, EMtoUConnectionState ActorState, bool bRemoveSubject,
    const FMtoUDiagnosticRecord& EndReason)
{
    check(IsInGameThread());
    if (bRemoveSubject && Client && SourceGuid.IsValid())
    {
        Client->RemoveSubject_AnyThread(Object.SubjectKey);
    }
    if (AMtoULiveLinkActor* Actor = Object.Actor.Get())
    {
        Actor->ReleaseLiveLinkSubject();
        Actor->ReapplyDisplayTarget();
        const FString Detail = EndReason.RawDetails.IsEmpty() ? EndReason.RawMessage : EndReason.RawDetails;
        Actor->SetConnectionState(ActorState, Detail, EndReason.Code);
        Actor->NoteSessionEnded();
    }
}

bool FMtoULiveLinkSource::MakeObjectFrameOnGameThread(
    const FMtoUSessionObject& Object,
    const TArray<FMtoUTransform>& Transforms,
    const TArray<double>& Curves,
    FLiveLinkFrameDataStruct& OutFrame,
    FString& OutError) const
{
    FMtoUFrameMessage RequiredFrame;
    RequiredFrame.Curves = Curves;
    RequiredFrame.Transforms.Reserve(Object.SourceBoneIndices.Num());
    for (const int32 SourceIndex : Object.SourceBoneIndices)
    {
        if (!Transforms.IsValidIndex(SourceIndex))
        {
            OutError = FString::Printf(
                TEXT("object '%s' carries no transform for source bone %d"), *Object.ObjectId, SourceIndex);
            return false;
        }
        RequiredFrame.Transforms.Add(Transforms[SourceIndex]);
    }
    return FMtoUProtocol::MakeRetargetedFrameData(
        RequiredFrame,
        Object.AcceptedCurveIndices,
        Object.SourceBindLocalPose,
        Object.TargetRefLocalPose,
        Object.BoneParents,
        OutFrame,
        OutError,
        LinkageSession.GetCharacterSpace().Mode,
        Object.StructuralRootCorrection);
}

bool FMtoULiveLinkSource::ApplyPoseGroupOnGameThread(
    const FMtoUPoseGroupMessage& Group,
    TArray<FMtoUAppliedComponent>& OutComponents,
    FString& OutReason)
{
    check(IsInGameThread());
    OutComponents.Reset();
    OutReason.Reset();
    if (SessionObjects.IsEmpty() || SessionObjects.Num() != SetObjects.Num())
    {
        OutReason = TEXT("The session has no negotiated object set to apply a group to.");
        return false;
    }
    // The group must answer for exactly the negotiated set, each object once.
    TArray<const FMtoUPoseGroup*> Rows;
    Rows.Init(nullptr, SessionObjects.Num());
    for (const FMtoUPoseGroup& Row : Group.Objects)
    {
        const int32 Index = SessionObjects.IndexOfByPredicate(
            [&Row](const FMtoUSessionObject& Object) { return Object.ObjectId == Row.ObjectId; });
        if (Index == INDEX_NONE)
        {
            OutReason = FString::Printf(
                TEXT("The group names object '%s' instead of the negotiated set."), *Row.ObjectId);
            return false;
        }
        if (Rows[Index])
        {
            OutReason = FString::Printf(TEXT("The group names object '%s' twice."), *Row.ObjectId);
            return false;
        }
        Rows[Index] = &Row;
    }
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        const FMtoUSessionObject& Object = SessionObjects[Index];
        const FMtoUPoseGroup* Row = Rows[Index];
        if (!Row)
        {
            OutReason = FString::Printf(
                TEXT("The group lacks object '%s' of the negotiated set."), *Object.ObjectId);
            return false;
        }
        if (Row->Transforms.Num() != Object.ExpectedBoneCount
            || Row->Curves.Num() != Object.ExpectedCurveCount)
        {
            OutReason = FString::Printf(
                TEXT("Object '%s': the group carries %d bones and %d curves; the session negotiated %d and %d."),
                *Object.ObjectId,
                Row->Transforms.Num(),
                Row->Curves.Num(),
                Object.ExpectedBoneCount,
                Object.ExpectedCurveCount);
            return false;
        }
    }
    if (!Client || !SourceGuid.IsValid()
        || GameThreadSession == 0 || !IsSessionPublishableOnGameThread(GameThreadSession))
    {
        OutReason = TEXT("The group could not be published through the Live Link subjects.");
        return false;
    }

    // Every display every object consists of must be able to show the group
    // before it is published; otherwise nothing is published and the last
    // complete display stays.
    TArray<FMtoULinkageDisplay> Displays;
    if (!CollectLinkageDisplaysOnGameThread(Displays, OutReason))
    {
        return false;
    }

    // Every object is retargeted before any subject receives the group, so a
    // pose one object cannot take publishes nothing at all.
    FMtoUPendingApplication Pending;
    Pending.EvalId = Group.EvalId;
    Pending.SampleSerial = Group.SampleSerial;
    Pending.DisplayFrame = Group.UeDisplayFrame;
    Pending.ModeRevision = Group.ModeRevision;
    Pending.SetRevision = Group.SetRevision;
    Pending.IssueSerial = LinkageSession.GetIssueSerial();
    Pending.Generation = FString::Printf(
        TEXT("%d:%s#%d"), ++LinkageGeneration, *Group.EvalId, Group.SampleSerial);
    Pending.Objects.SetNum(SessionObjects.Num());
    TArray<FLiveLinkFrameDataStruct> Frames;
    Frames.SetNum(SessionObjects.Num());
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        const FMtoUPoseGroup& Row = *Rows[Index];
        TArray<FMtoUTransform> Transforms;
        Transforms.Reserve(Row.Transforms.Num());
        for (const FTransform& Transform : Row.Transforms)
        {
            Transforms.Add({
                Transform.GetTranslation(), Transform.GetRotation(), Transform.GetScale3D()});
        }
        FString RetargetError;
        if (!MakeObjectFrameOnGameThread(
                SessionObjects[Index], Transforms, Row.Curves, Frames[Index], RetargetError))
        {
            // Fail closed exactly like a live frame: a pose transform that
            // cannot be inverted is a content fault the user must fix.
            EnqueueErrorOnGameThread(
                TEXT("BIND_POSE_INVALID"),
                TEXT("A pose transform cannot be inverted; streaming stopped."),
                RetargetError);
            OutReason = TEXT("The group could not be published through the Live Link subjects.");
            return false;
        }
        // The generation travels with each object's frame into its subject,
        // so the completion barrier can tell this publication from the last.
        if (FLiveLinkBaseFrameData* Base = Frames[Index].GetBaseData())
        {
            Base->MetaData.StringMetaData.Add(MtoULinkageGenerationKey, Pending.Generation);
        }
        if (const FLiveLinkAnimationFrameData* Animation =
                Frames[Index].Cast<FLiveLinkAnimationFrameData>())
        {
            Pending.Objects[Index].ExpectedTransforms = Animation->Transforms;
            Pending.Objects[Index].ExpectedCurves = Animation->PropertyValues;
        }
        Pending.Objects[Index].Frame.InitializeWith(Frames[Index]);
    }
    // The displays are held before any subject can hold the group, so none
    // shows it before the whole group is verified.
    HoldLinkageDisplaysOnGameThread(true);
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        Client->PushSubjectFrameData_AnyThread(SessionObjects[Index].SubjectKey, MoveTemp(Frames[Index]));
    }
    Pending.PublishedSeconds = FPlatformTime::Seconds();
    PendingApplication = MoveTemp(Pending);
    return true;
}

namespace
{
// A display holds a published value when it matches within these tolerances:
// centimetres for translation, quaternion components for rotation.
constexpr double MtoUAppliedTransformTolerance = 1.0e-2;
constexpr double MtoUAppliedMorphTolerance = 1.0e-3;

float DisplayedMorphWeight(const USkeletalMeshComponent& Display, const UMorphTarget& Morph)
{
    if (const int32* WeightIndex = Display.ActiveMorphTargets.Find(&Morph))
    {
        return Display.MorphTargetWeights.IsValidIndex(*WeightIndex)
            ? Display.MorphTargetWeights[*WeightIndex]
            : 0.0f;
    }
    return 0.0f;
}

#if WITH_EDITOR
// What one display shows before a commit: its pose buffers and Morph weights.
struct FMtoUShownDisplay
{
    TWeakObjectPtr<USkeletalMeshComponent> Display;
    TArray<FTransform> ComponentSpace;
    TArray<FTransform> BoneSpace;
    FMorphTargetWeightMap ActiveMorphTargets;
    TArray<float> MorphTargetWeights;
};

FMtoUShownDisplay RecordShownDisplay(USkeletalMeshComponent& Display)
{
    FMtoUShownDisplay Shown;
    Shown.Display = &Display;
    Shown.ComponentSpace = Display.GetComponentSpaceTransforms();
    Shown.BoneSpace = Display.GetBoneSpaceTransforms();
    Shown.ActiveMorphTargets = Display.ActiveMorphTargets;
    Shown.MorphTargetWeights = Display.MorphTargetWeights;
    return Shown;
}

// Puts a surviving display back on what it showed, in the calling game-thread
// step, so the frame renders it instead of the commit that failed.
void RestoreShownDisplay(const FMtoUShownDisplay& Shown)
{
    USkeletalMeshComponent* Display = Shown.Display.Get();
    if (!Display || !Display->IsRegistered() || Shown.ComponentSpace.IsEmpty()
        || Display->GetEditableComponentSpaceTransforms().Num() != Shown.ComponentSpace.Num()
        || Display->GetBoneSpaceTransforms().Num() != Shown.BoneSpace.Num())
    {
        return;
    }
    Display->GetEditableComponentSpaceTransforms() = Shown.ComponentSpace;
PRAGMA_DISABLE_DEPRECATION_WARNINGS
    Display->BoneSpaceTransforms = Shown.BoneSpace;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
    Display->ActiveMorphTargets = Shown.ActiveMorphTargets;
    Display->MorphTargetWeights = Shown.MorphTargetWeights;
    Display->ApplyEditedComponentSpaceTransforms();
}
#endif
}

FString FMtoULiveLinkSource::SubjectGenerationOnGameThread(int32 ObjectIndex) const
{
    check(IsInGameThread());
    FLiveLinkSubjectFrameData SubjectFrame;
    if (Client && SourceGuid.IsValid() && SessionObjects.IsValidIndex(ObjectIndex)
        && Client->EvaluateFrameFromSource_AnyThread(
            SessionObjects[ObjectIndex].SubjectKey, ULiveLinkAnimationRole::StaticClass(), SubjectFrame)
        && SubjectFrame.FrameData.GetBaseData())
    {
        return SubjectFrame.FrameData.GetBaseData()->MetaData.StringMetaData
            .FindRef(MtoULinkageGenerationKey);
    }
    return FString();
}

bool FMtoULiveLinkSource::ResolvePendingApplicationOnGameThread(
    const FMtoUPendingApplication& Pending,
    bool& bOutApplied,
    TArray<FMtoUAppliedComponent>& OutComponents,
    FString& OutReason)
{
    check(IsInGameThread());
    bOutApplied = false;
    OutComponents.Reset();
    OutReason.Reset();
    const bool bTimedOut = FPlatformTime::Seconds() - Pending.PublishedSeconds
        > FMtoUProtocol::LinkageConvergenceSeconds;
    if (!Client || !SourceGuid.IsValid())
    {
        OutReason = TEXT("The Unreal Live Link client is unavailable.");
        return true;
    }
    if (Pending.Objects.Num() != SessionObjects.Num())
    {
        OutReason = FString::Printf(
            TEXT("Group %s belongs to another object set."), *Pending.Generation);
        return true;
    }

    // 1. The Live Link client applies a pushed frame on its own tick, so every
    //    object's subject must hold this generation before any display can
    //    show it. The displays are held meanwhile, so none consumes it alone.
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        FString Seen = SubjectGenerationOnGameThread(Index);
#if WITH_DEV_AUTOMATION_TESTS
        if (GLinkageApplyProbe && !GLinkageApplyProbe(
                EMtoULinkageApplyStage::Published, SessionObjects[Index].ObjectId, Pending.Generation))
        {
            Seen = TEXT("a held earlier group");
        }
#endif
        if (Seen != Pending.Generation)
        {
            if (!bTimedOut)
            {
                return false;
            }
            OutReason = SessionObjects.Num() == 1
                ? FString::Printf(
                    TEXT("The Live Link subject never received group %s; it still holds %s."),
                    *Pending.Generation,
                    Seen.IsEmpty() ? TEXT("no linkage group") : *Seen)
                : FString::Printf(
                    TEXT("The Live Link subject of object '%s' never received group %s; it still holds %s."),
                    *SessionObjects[Index].ObjectId,
                    *Pending.Generation,
                    Seen.IsEmpty() ? TEXT("no linkage group") : *Seen);
            return true;
        }
    }

    // 2. Every display of every object is still there and still evaluates
    //    its object's subject.
    TArray<FMtoULinkageDisplay> Displays;
    FString Mismatch;
    if (!CollectLinkageDisplaysOnGameThread(Displays, Mismatch))
    {
        OutReason = FString::Printf(
            TEXT("Group %s was not displayed: %s"), *Pending.Generation, *Mismatch);
        return true;
    }

    // 3. The whole group is verified before anything is shown: each display
    //    evaluates its subject into a scratch pose, and only when every one of
    //    them, of every object, holds exactly the group's bones and Morph
    //    values does any of them commit. A failure here leaves every display
    //    on the previous group.
    if (!StageDisplaysOnGameThread(Pending, Displays, OutComponents, Mismatch))
    {
        OutReason = FString::Printf(
            TEXT("Group %s was not displayed completely: %s"), *Pending.Generation, *Mismatch);
        return true;
    }
#if WITH_DEV_AUTOMATION_TESTS
    if (GLinkageApplyProbe)
    {
        GLinkageApplyProbe(EMtoULinkageApplyStage::Staged, FString(), Pending.Generation);
    }
#endif

    // 4. One commit for the whole set in this game-thread step, before the
    //    frame renders, together with the Model follower's Morph overrides.
    //    What every display showed is kept, so a commit that fails never
    //    reaches a rendered frame.
#if WITH_EDITOR
    TArray<FMtoUShownDisplay> Shown;
    Shown.Reserve(Displays.Num());
    for (const FMtoULinkageDisplay& Entry : Displays)
    {
        Shown.Add(RecordShownDisplay(*Entry.Display));
    }
#endif
    for (const FMtoULinkageDisplay& Entry : Displays)
    {
        Entry.Display->TickAnimation(0.0f, false);
        Entry.Display->RefreshBoneTransforms();
    }
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        if (AMtoULiveLinkActor* Actor = SessionObjects[Index].Actor.Get())
        {
            Actor->ApplyModelMorphCurves(
                SessionObjects[Index].AcceptedCurveNames, Pending.Objects[Index].ExpectedCurves);
        }
    }
    if (!VerifyDisplaysOnGameThread(Pending, Displays, OutComponents, Mismatch))
    {
        // The commit disagrees with the verified evaluation or a display left
        // the world: every surviving display shows again what it showed, and
        // the Model follower the last complete Morphs, before this frame
        // renders. The caller's rollback then gives the subjects the last
        // complete frame, and the held displays follow only once they hold it.
#if WITH_EDITOR
        for (const FMtoUShownDisplay& Entry : Shown)
        {
            RestoreShownDisplay(Entry);
        }
#endif
        for (const FMtoUSessionObject& Object : SessionObjects)
        {
            AMtoULiveLinkActor* Actor = Object.Actor.Get();
            if (Actor && !Object.LastCompleteCurves.IsEmpty())
            {
                Actor->ApplyModelMorphCurves(Object.AcceptedCurveNames, Object.LastCompleteCurves);
            }
        }
        OutReason = FString::Printf(
            TEXT("Group %s was not displayed completely: %s"), *Pending.Generation, *Mismatch);
        return true;
    }
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        SessionObjects[Index].LastCompleteFrame.InitializeWith(Pending.Objects[Index].Frame);
        SessionObjects[Index].LastCompleteCurves = Pending.Objects[Index].ExpectedCurves;
    }
    bOutApplied = true;
    return true;
}

bool FMtoULiveLinkSource::CollectLinkageDisplaysOnGameThread(
    TArray<FMtoULinkageDisplay>& OutDisplays,
    FString& OutReason) const
{
    check(IsInGameThread());
    OutDisplays.Reset();
    OutReason.Reset();
    const bool bSingle = SessionObjects.Num() == 1;
    for (int32 ObjectIndex = 0; ObjectIndex < SessionObjects.Num(); ++ObjectIndex)
    {
        const FMtoUSessionObject& Object = SessionObjects[ObjectIndex];
        // A one-object set keeps the labels it always reported; a set names
        // the object a missing display belongs to.
        const FString Prefix = bSingle
            ? FString()
            : FString::Printf(TEXT("object '%s' "), *Object.ObjectId);
        const auto Ready = [&](USkeletalMeshComponent* Display, const USkeletalMesh* Expected,
            const FString& Label) -> bool
        {
            if (!Display || !Expected || Display->GetSkeletalMeshAsset() != Expected)
            {
                OutReason = FString::Printf(TEXT("%s does not display its Skeletal Mesh"), *Label);
                return false;
            }
            if (!Display->IsRegistered())
            {
                OutReason = FString::Printf(TEXT("%s is not registered"), *Label);
                return false;
            }
            if (!Cast<ULiveLinkInstance>(Display->GetAnimInstance()))
            {
                OutReason = FString::Printf(
                    TEXT("%s does not evaluate the Live Link subject"), *Label);
                return false;
            }
            OutDisplays.Add({ObjectIndex, Display});
            return true;
        };
        AMtoULiveLinkActor* Actor = Object.Actor.Get();
        if (!Actor)
        {
            OutReason = bSingle
                ? FString(TEXT("no participating actor owns this session"))
                : FString::Printf(TEXT("the target of object '%s' is gone"), *Object.ObjectId);
            return false;
        }
        if (!Ready(Actor->GetSkeletalMeshComponent(), Object.ExpectedPrimaryMesh.Get(),
                Prefix + TEXT("the primary display")))
        {
            return false;
        }
        // Every enabled Additional Part of the negotiated character must be
        // on screen; a part whose display went away is a missing part, even
        // when the primary mesh covers all of its bones.
        for (const FMtoUExpectedDisplayPart& Part : Object.ExpectedDisplayParts)
        {
            UMtoUCharacterPartComponent* Display = nullptr;
            for (const TObjectPtr<UMtoUCharacterPartComponent>& Candidate :
                Actor->GetCharacterPartComponents())
            {
                if (Candidate && Candidate->PartId == Part.PartId)
                {
                    Display = Candidate.Get();
                    break;
                }
            }
            if (!Ready(Display, Part.Mesh.Get(),
                    FString::Printf(TEXT("%spart '%s'"), *Prefix, *Part.Name)))
            {
                return false;
            }
        }
    }
    if (SessionObjects.IsEmpty())
    {
        OutReason = TEXT("no participating actor owns this session");
        return false;
    }
    return true;
}

bool FMtoULiveLinkSource::MatchDisplayPose(
    const FMtoUSessionObject& Object,
    const FMtoUPendingObjectApplication& Pending,
    const USkeletalMeshComponent& Display,
    const TArray<FTransform>& Local,
    TFunctionRef<float(const UMorphTarget&, FName)> MorphWeight,
    FMtoUAppliedComponent& InOutComponent,
    TSet<int32>& InOutDisplayedBones,
    FString& OutMismatch) const
{
    const USkeletalMesh* Mesh = Display.GetSkeletalMeshAsset();
    if (!Mesh)
    {
        OutMismatch = FString::Printf(TEXT("display '%s' has no mesh"), *Display.GetName());
        return false;
    }
    const FReferenceSkeleton& Skeleton = Mesh->GetRefSkeleton();
    if (Local.Num() != Skeleton.GetNum())
    {
        OutMismatch = FString::Printf(
            TEXT("display '%s' holds no evaluated pose"), *Display.GetName());
        return false;
    }
    // Each object is compared only with its own bones and Morph Targets, so a
    // name the other object shares can never satisfy this one.
    for (int32 TargetIndex = 0; TargetIndex < Object.TargetBoneNames.Num(); ++TargetIndex)
    {
        const int32 MeshIndex = Skeleton.FindBoneIndex(Object.TargetBoneNames[TargetIndex]);
        if (MeshIndex == INDEX_NONE || !Pending.ExpectedTransforms.IsValidIndex(TargetIndex))
        {
            continue;
        }
        if (!Local[MeshIndex].Equals(
                Pending.ExpectedTransforms[TargetIndex], MtoUAppliedTransformTolerance))
        {
            const FTransform& Expected = Pending.ExpectedTransforms[TargetIndex];
            OutMismatch = FString::Printf(
                TEXT("object '%s' display '%s' shows another pose at bone '%s' "
                     "(shown %s, expected %s)"),
                *Object.ObjectId, *Display.GetName(), *Object.TargetBoneNames[TargetIndex].ToString(),
                *Local[MeshIndex].ToString(), *Expected.ToString());
            return false;
        }
        ++InOutComponent.BoneCount;
        InOutDisplayedBones.Add(TargetIndex);
    }
    for (int32 CurveIndex = 0; CurveIndex < Object.AcceptedCurveNames.Num(); ++CurveIndex)
    {
        const UMorphTarget* Morph = Mesh->FindMorphTarget(Object.AcceptedCurveNames[CurveIndex]);
        if (!Morph || !Pending.ExpectedCurves.IsValidIndex(CurveIndex))
        {
            continue;
        }
        const float Expected = Pending.ExpectedCurves[CurveIndex];
        const float Actual = MorphWeight(*Morph, Object.AcceptedCurveNames[CurveIndex]);
        if (!FMath::IsNearlyEqual(Actual, Expected, MtoUAppliedMorphTolerance))
        {
            OutMismatch = FString::Printf(
                TEXT("display '%s' shows Morph '%s' at %.4f instead of %.4f"),
                *Display.GetName(), *Object.AcceptedCurveNames[CurveIndex].ToString(),
                Actual, Expected);
            return false;
        }
        ++InOutComponent.MorphCount;
    }
    if (Display.IsA<UMtoUCharacterPartComponent>())
    {
        ++InOutComponent.PartCount;
    }
    return true;
}

bool FMtoULiveLinkSource::CoversNegotiatedSkeleton(
    const FMtoUSessionObject& Object, const TSet<int32>& DisplayedBones, FString& OutMismatch) const
{
    for (int32 TargetIndex = 0; TargetIndex < Object.TargetBoneNames.Num(); ++TargetIndex)
    {
        if (!DisplayedBones.Contains(TargetIndex))
        {
            OutMismatch = SessionObjects.Num() == 1
                ? FString::Printf(TEXT("bone '%s' is held by no display component"),
                    *Object.TargetBoneNames[TargetIndex].ToString())
                : FString::Printf(TEXT("bone '%s' of object '%s' is held by no display component"),
                    *Object.TargetBoneNames[TargetIndex].ToString(), *Object.ObjectId);
            return false;
        }
    }
    return true;
}

bool FMtoULiveLinkSource::StageDisplaysOnGameThread(
    const FMtoUPendingApplication& Pending,
    const TArray<FMtoULinkageDisplay>& Displays,
    TArray<FMtoUAppliedComponent>& OutComponents,
    FString& OutMismatch)
{
    check(IsInGameThread());
    OutComponents.Reset();
    OutMismatch.Reset();
#if WITH_EDITOR
    TArray<TSet<int32>> DisplayedBones;
    DisplayedBones.SetNum(SessionObjects.Num());
    OutComponents.SetNum(SessionObjects.Num());
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        OutComponents[Index].ObjectId = SessionObjects[Index].ObjectId;
    }
    for (const FMtoULinkageDisplay& Entry : Displays)
    {
        USkeletalMeshComponent* Display = Entry.Display;
        // The display's anim instance reads its object's subject; the
        // evaluation goes into scratch buffers, so the pose the display shows
        // stays as it is.
        Display->TickAnimation(0.0f, false);
        TArray<FTransform> Space;
        Space.SetNum(Display->GetComponentSpaceTransforms().Num());
        TArray<FTransform> Local;
        FVector RootTranslation = FVector::ZeroVector;
        FBlendedHeapCurve Curves;
        UE::Anim::FMeshAttributeContainer Attributes;
        if (Space.Num() > 0)
        {
            Display->PerformAnimationEvaluation(
                Display->GetSkeletalMeshAsset(), Display->GetAnimInstance(),
                Space, Local, RootTranslation, Curves, Attributes);
        }
        if (!MatchDisplayPose(
                SessionObjects[Entry.ObjectIndex], Pending.Objects[Entry.ObjectIndex],
                *Display, Local,
                [&Curves](const UMorphTarget&, FName Name) { return Curves.Get(Name); },
                OutComponents[Entry.ObjectIndex], DisplayedBones[Entry.ObjectIndex], OutMismatch))
        {
            OutComponents.Reset();
            return false;
        }
    }
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        if (!CoversNegotiatedSkeleton(SessionObjects[Index], DisplayedBones[Index], OutMismatch))
        {
            OutComponents.Reset();
            return false;
        }
    }
    return true;
#else
    (void)Pending;
    (void)Displays;
    OutMismatch = TEXT("linkage display verification needs the Unreal Editor");
    return false;
#endif
}

bool FMtoULiveLinkSource::VerifyDisplaysOnGameThread(
    const FMtoUPendingApplication& Pending,
    const TArray<FMtoULinkageDisplay>& Displays,
    TArray<FMtoUAppliedComponent>& OutComponents,
    FString& OutMismatch) const
{
    check(IsInGameThread());
    OutComponents.Reset();
    OutMismatch.Reset();
    TArray<TSet<int32>> DisplayedBones;
    DisplayedBones.SetNum(SessionObjects.Num());
    OutComponents.SetNum(SessionObjects.Num());
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        OutComponents[Index].ObjectId = SessionObjects[Index].ObjectId;
    }
    for (const FMtoULinkageDisplay& Entry : Displays)
    {
        USkeletalMeshComponent* Display = Entry.Display;
        // A display that left the world after staging shows nothing, whatever
        // pose it still holds.
        if (!Display->IsRegistered())
        {
            OutMismatch = FString::Printf(TEXT("object '%s' display %s is no longer registered"),
                *SessionObjects[Entry.ObjectIndex].ObjectId, *Display->GetName());
            OutComponents.Reset();
            return false;
        }
        if (!MatchDisplayPose(
                SessionObjects[Entry.ObjectIndex], Pending.Objects[Entry.ObjectIndex],
                *Display, Display->GetBoneSpaceTransforms(),
                [Display](const UMorphTarget& Morph, FName)
                {
                    return DisplayedMorphWeight(*Display, Morph);
                },
                OutComponents[Entry.ObjectIndex], DisplayedBones[Entry.ObjectIndex], OutMismatch))
        {
            OutComponents.Reset();
            return false;
        }
    }
    // The whole negotiated skeleton of every object must be on screen.
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        if (!CoversNegotiatedSkeleton(SessionObjects[Index], DisplayedBones[Index], OutMismatch))
        {
            OutComponents.Reset();
            return false;
        }
    }
    return true;
}

void FMtoULiveLinkSource::RollBackPendingApplicationOnGameThread()
{
    check(IsInGameThread());
    if (!Client || !SourceGuid.IsValid())
    {
        return;
    }
    // A fresh copy of every object's last complete frame, with a current time
    // and one restore generation, so each subject's latest frame is the
    // complete one again and the displays are evaluated once every subject
    // holds exactly this copy.
    const FString Generation = FString::Printf(TEXT("restore:%d"), ++LinkageGeneration);
    bool bPushed = false;
    for (FMtoUSessionObject& Object : SessionObjects)
    {
        if (!Object.LastCompleteFrame.IsValid())
        {
            continue;
        }
        FLiveLinkFrameDataStruct Restore;
        Restore.InitializeWith(Object.LastCompleteFrame);
        if (FLiveLinkBaseFrameData* Base = Restore.GetBaseData())
        {
            Base->WorldTime = FLiveLinkWorldTime();
            Base->MetaData.StringMetaData.Add(MtoULinkageGenerationKey, FString::Printf(
                TEXT("%s|%s"),
                *Base->MetaData.StringMetaData.FindRef(MtoULinkageGenerationKey),
                *Generation));
        }
        Client->PushSubjectFrameData_AnyThread(Object.SubjectKey, MoveTemp(Restore));
        bPushed = true;
    }
    if (bPushed)
    {
        RestoreGeneration = Generation;
        RestoreSeconds = FPlatformTime::Seconds();
    }
}

bool FMtoULiveLinkSource::FinishDisplayRestoreOnGameThread()
{
    check(IsInGameThread());
    if (RestoreGeneration.IsEmpty())
    {
        return true;
    }
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        if (!SessionObjects[Index].LastCompleteFrame.IsValid())
        {
            continue;
        }
        if (!SubjectGenerationOnGameThread(Index).EndsWith(TEXT("|") + RestoreGeneration))
        {
            if (FPlatformTime::Seconds() - RestoreSeconds <= FMtoUProtocol::LinkageConvergenceSeconds)
            {
                return false;
            }
            // A subject never took the restored frame: evaluating now would
            // show whatever it holds, so the displays keep what they show.
            RestoreGeneration.Reset();
            return true;
        }
    }
    RestoreGeneration.Reset();
    // Every display, also one re-initialized meanwhile, shows the last
    // complete group again, and the Model follower's overrides follow it.
    for (const FMtoUSessionObject& Object : SessionObjects)
    {
        AMtoULiveLinkActor* Actor = Object.Actor.Get();
        if (!Actor)
        {
            continue;
        }
        TArray<USkeletalMeshComponent*> Displays;
        Displays.Add(Actor->GetSkeletalMeshComponent());
        for (const TObjectPtr<UMtoUCharacterPartComponent>& Part :
            Actor->GetCharacterPartComponents())
        {
            Displays.Add(Part.Get());
        }
        for (USkeletalMeshComponent* Display : Displays)
        {
            if (Display && Display->IsRegistered() && Display->GetSkeletalMeshAsset()
                && Cast<ULiveLinkInstance>(Display->GetAnimInstance()))
            {
                Display->TickAnimation(0.0f, false);
                Display->RefreshBoneTransforms();
            }
        }
        if (!Object.LastCompleteCurves.IsEmpty())
        {
            Actor->ApplyModelMorphCurves(Object.AcceptedCurveNames, Object.LastCompleteCurves);
        }
    }
    return true;
}

void FMtoULiveLinkSource::HoldLinkageDisplaysOnGameThread(bool bHold)
{
    check(IsInGameThread());
    if (!bHold)
    {
        for (const TWeakObjectPtr<USkeletalMeshComponent>& Held : HeldDisplays)
        {
            if (USkeletalMeshComponent* Display = Held.Get())
            {
                Display->SetComponentTickEnabled(true);
            }
        }
        HeldDisplays.Reset();
        return;
    }
    // Only the tick is held, never a saved property, so nothing of the hold
    // reaches the level; a display registered again is held again here.
    const auto Hold = [this](USkeletalMeshComponent* Display)
    {
        if (Display && Display->IsComponentTickEnabled())
        {
            Display->SetComponentTickEnabled(false);
            HeldDisplays.AddUnique(Display);
        }
    };
    for (const TWeakObjectPtr<AMtoULiveLinkActor>& WeakActor : ParticipatingActors)
    {
        if (AMtoULiveLinkActor* Actor = WeakActor.Get())
        {
            Hold(Actor->GetSkeletalMeshComponent());
            for (const TObjectPtr<UMtoUCharacterPartComponent>& Part :
                Actor->GetCharacterPartComponents())
            {
                Hold(Part.Get());
            }
        }
    }
}

bool FMtoULiveLinkSource::TryAdmitOutgoingControl()
{
    int32 Queued = QueuedOutgoingControls.Load();
    while (Queued < FMtoUProtocol::MaxControlQueue)
    {
        if (QueuedOutgoingControls.CompareExchange(Queued, Queued + 1))
        {
            NoteQueuePeak(OutgoingControlPeak, Queued + 1);
            return true;
        }
    }
    return false;
}

void FMtoULiveLinkSource::AdmitOutgoingControl()
{
    NoteQueuePeak(OutgoingControlPeak, QueuedOutgoingControls.IncrementExchange() + 1);
}

void FMtoULiveLinkSource::ReleaseOutgoingControl()
{
    QueuedOutgoingControls.DecrementExchange();
}

bool FMtoULiveLinkSource::CanAdmitLinkageControl() const
{
    return QueuedLinkageControls.Load() < FMtoUProtocol::MaxControlQueue;
}

void FMtoULiveLinkSource::AdmitLinkageControl()
{
    NoteQueuePeak(IncomingControlPeak, QueuedLinkageControls.IncrementExchange() + 1);
}

void FMtoULiveLinkSource::ReleaseLinkageControl()
{
    QueuedLinkageControls.DecrementExchange();
}

void FMtoULiveLinkSource::SendLinkageControlPacketOnGameThread(TArray<uint8> Packet, bool bControl)
{
    check(IsInGameThread());
    if (Packet.IsEmpty())
    {
        return;
    }
    const int32 SessionId = LinkageSession.GetSessionId() != 0
        ? LinkageSession.GetSessionId()
        : static_cast<int32>(GameThreadSession);
    // A reply for a session that is over, or that an end request already
    // closed, has nobody to receive it: it is dropped here, before it can take
    // a slot of the frozen control queue that no worker will ever return while
    // nobody is connected. The greeting acknowledgement is answered before the
    // session is negotiated, so the gate is the active session, not the
    // publishable one.
    if (SessionId <= 0 || !IsSessionActiveOnGameThread(static_cast<uint64>(SessionId)))
    {
        return;
    }
    if (RealtimeMetricsSession == static_cast<uint64>(SessionId))
    {
        const int32 ModeRevision = LinkageSession.GetModeRevision();
        if (ModeRevision != RealtimeMetricsModeRevision)
        {
            RealtimeMetricsModeRevision = ModeRevision;
            ClearRealtimeApplications();
        }
    }
    if (bControl && !TryAdmitOutgoingControl())
    {
        // Overflow is an error, never an unbounded backlog.
        SetStatus(TEXT("Linkage control queue overflow."));
        const FMtoUDiagnosticRecord Reason{static_cast<uint64>(SessionId), TEXT("RESOURCE_LIMIT"),
            TEXT("The linkage control queue overflowed."),
            FString::Printf(TEXT("%d undelivered control messages"), FMtoUProtocol::MaxControlQueue),
            EMtoUDiagnosticSeverity::Error, TEXT("Linkage")};
        RecordSessionEnd(Reason);
        FMtoUOutgoing Reply;
        Reply.SessionId = SessionId;
        Reply.Packet = FMtoUProtocol::EncodeError(Reason.Code, Reason.RawMessage, Reason.RawDetails);
        Reply.bCloseAfter = true;
        Reply.bControl = true;
        AdmitOutgoingControl();
        OutgoingReplies.Enqueue(MoveTemp(Reply));
        return;
    }
    FMtoUOutgoing Reply;
    Reply.SessionId = SessionId;
    Reply.Packet = MoveTemp(Packet);
    Reply.bControl = bControl;
    OutgoingReplies.Enqueue(MoveTemp(Reply));
}

bool FMtoULiveLinkSource::IsSessionActiveOnGameThread(uint64 SessionId) const
{
    check(IsInGameThread());
    if (SessionId == 0 || SessionId == EndedSession)
    {
        return false;
    }
    if (SessionId == GameThreadSession)
    {
        return IsSessionPublishableOnGameThread(SessionId);
    }
    // The greeting phase precedes negotiation: the worker still owns the
    // socket and no end has been requested for this session yet.
    return IsCurrentSession(SessionId);
}

void FMtoULiveLinkSource::TickCacheOnGameThread()
{
    check(IsInGameThread());

    // Advance playback only once per Update, never from an entry guard.
    // The synchronous epoch gate stays in the source: a replaced session
    // neither advances cached replay nor applies a transition's side effects.
    if (IsSessionPublishableOnGameThread(GameThreadSession))
    {
        ApplyCacheTransitionOnGameThread(GameThreadSession, CacheSession.Tick());
    }
}

void FMtoULiveLinkSource::HandleCacheCommandOnGameThread(const FMtoUCacheCommand& Command)
{
    check(IsInGameThread());
    if (Command.SessionId != GameThreadSession || GameThreadSession == 0
        || !IsSessionPublishableOnGameThread(Command.SessionId))
    {
        return;
    }
    // Evaluate authority at this command's receive position: a valid earlier
    // exit has already applied, but a later or refused exit cannot release it.
    // This also covers editor takeovers not yet mirrored to the worker.
    if (LinkageSession.GetView().Mode == TEXT("linkage"))
    {
        EnqueueReplyPacketOnGameThread(Command.SessionId,
            FMtoUProtocol::EncodeError(TEXT("MODE_CONFLICT"),
                TEXT("Unreal owns the sequence time while linkage is active.")), false);
        return;
    }
    if ((Command.Kind == FMtoUCacheCommand::EKind::Frame
         || Command.Kind == FMtoUCacheCommand::EKind::End)
        && Command.UploadId != CacheSession.GetActiveUploadId())
    {
        // Rejected, superseded, or cleared upload: discard every pending
        // command of that identity at once. They can never produce a
        // flood of stale errors or touch a newer upload attempt.
        CacheCommands.CancelUpload(Command.SessionId, Command.UploadId);
        return;
    }
    const bool bWasRealtime = CacheSession.AcceptsLiveFrames();
    const FMtoUCacheTransition Transition = CacheSession.HandleCommand(Command);
    if (bWasRealtime && !CacheSession.AcceptsLiveFrames())
    {
        ClearRealtimeApplications();
    }
    ApplyCacheTransitionOnGameThread(Command.SessionId, Transition);
}

void FMtoULiveLinkSource::ApplyCacheTransitionOnGameThread(
    uint64 SessionId, const FMtoUCacheTransition& Transition)
{
    check(IsInGameThread());
    if (!IsSessionPublishableOnGameThread(SessionId))
    {
        return;
    }

    // This adapter only formats status and encodes semantic outcomes. Cache
    // command/state interpretation and identity capture belong to the session.
    TArray<uint8> Packet;
    using EKind = FMtoUCacheTransition::EKind;
    switch (Transition.Kind)
    {
        case EKind::Entered:
            SetStatus(TEXT("Cached Playback entry; holding recent pose"));
            break;
        case EKind::Receiving:
            SetStatus(FString::Printf(
                TEXT("Receiving animation cache (%d frames)..."), Transition.FrameCount));
            break;
        case EKind::Ready:
            SetStatus(TEXT("Cached animation ready"));
            Packet = FMtoUProtocol::EncodeCacheReady(
                Transition.UploadId, Transition.Revision, Transition.FrameCount);
            break;
        case EKind::Playing:
            SetStatus(TEXT("Playing cached animation locally"));
            Packet = FMtoUProtocol::EncodeCachePlaying(
                Transition.UploadId, Transition.PlayId, Transition.bLoopEnabled);
            break;
        case EKind::Paused:
            SetStatus(TEXT("Cached playback paused; current pose held"));
            Packet = FMtoUProtocol::EncodeCachePaused(
                Transition.PlayId, Transition.AppliedFrames, Transition.SourceFrame);
            break;
        case EKind::Resumed:
            SetStatus(TEXT("Cached playback resumed from the held pose"));
            Packet = FMtoUProtocol::EncodeCacheResumed(
                Transition.PlayId, Transition.AppliedFrames, Transition.SourceFrame);
            break;
        case EKind::Seeked:
            SetStatus(TEXT("Cached playback positioned; pose held"));
            Packet = FMtoUProtocol::EncodeCacheSeeked(
                Transition.PlayId, Transition.SourceFrame, Transition.AppliedFrames);
            break;
        case EKind::Looped:
            SetStatus(TEXT("Cached playback looped to the first frame"));
            Packet = FMtoUProtocol::EncodeCacheLooped(
                Transition.PlayId, Transition.LoopRound, Transition.SourceFrame);
            break;
        case EKind::LoopChanged:
            SetStatus(Transition.bLoopEnabled
                ? TEXT("Cached playback will loop")
                : TEXT("Cached playback completes the current round"));
            Packet = FMtoUProtocol::EncodeCacheLoopChanged(
                Transition.PlayId, Transition.bLoopEnabled);
            break;
        case EKind::Stopped:
            SetStatus(TEXT("Cached playback stopped; last applied frame held"));
            if (Transition.PlayId > 0)
            {
                Packet = FMtoUProtocol::EncodeCacheStopped(Transition.PlayId);
            }
            break;
        case EKind::Cleared:
            ClearRealtimeApplications();
            SetStatus(TEXT("Connected to Maya"));
            Packet = FMtoUProtocol::EncodeCacheCleared(
                Transition.UploadId, Transition.PlayId, Transition.ClearId);
            break;
        case EKind::Completed:
            SetStatus(Transition.bWholeCacheScope
                ? TEXT("Cached playback complete; final frame held")
                : TEXT("Cached playback segment complete; final frame held"));
            Packet = FMtoUProtocol::EncodeCacheComplete(
                Transition.PlayId,
                Transition.FrameCount,
                Transition.ElapsedSeconds,
                Transition.bWholeCacheScope,
                Transition.StartFrame,
                Transition.EndFrame);
            break;
        case EKind::PerformanceFailed:
            SetStatus(TEXT("Cached playback missed the captured scene rate"));
            RecordDiagnostic({SessionId, Transition.ErrorCode,
                TEXT("Local playback fell behind the captured scene rate."), Transition.Details,
                EMtoUDiagnosticSeverity::Error, TEXT("Cache")});
            Packet = FMtoUProtocol::EncodeError(
                Transition.ErrorCode,
                TEXT("Local playback fell behind the captured scene rate."),
                Transition.Details, Transition.UploadId, Transition.PlayId);
            break;
        case EKind::Rejected:
            UE_LOG(LogMtoULiveLinkSource, Warning,
                TEXT("Rejected cache command: %s"), *Transition.Details);
            RecordDiagnostic({SessionId, Transition.ErrorCode, Transition.Details, {},
                EMtoUDiagnosticSeverity::Error, TEXT("Cache")});
            Packet = FMtoUProtocol::EncodeError(
                Transition.ErrorCode, Transition.Details, Transition.Details,
                Transition.UploadId, Transition.PlayId);
            break;
        case EKind::None:
            break;
    }
    if (!Packet.IsEmpty())
    {
        EnqueueReplyPacketOnGameThread(SessionId, MoveTemp(Packet), false);
    }
}

void FMtoULiveLinkSource::EnqueueReplyPacketOnGameThread(uint64 SessionId, TArray<uint8> Packet, bool bCloseAfter)
{
    check(IsInGameThread());
    if (!IsSessionPublishableOnGameThread(SessionId))
    {
        return;
    }
    FMtoUOutgoing Reply;
    Reply.SessionId = SessionId;
    Reply.Packet = MoveTemp(Packet);
    Reply.bCloseAfter = bCloseAfter;
    OutgoingReplies.Enqueue(MoveTemp(Reply));
}

void FMtoULiveLinkSource::PublishLatestFrameOnGameThread()
{
    check(IsInGameThread());
    TOptional<FMtoUPendingFrame> Frame;
    {
        FScopeLock Lock(&PendingMutex);
        if (PendingFrame.IsSet())
        {
            Frame = MoveTemp(PendingFrame);
            PendingFrame.Reset();
        }
    }
    if (!Frame.IsSet()
        || Frame->SessionId != GameThreadSession
        || !IsSessionPublishableOnGameThread(Frame->SessionId)
        || !Client
        || !SourceGuid.IsValid())
    {
        return;
    }
    PublishFrameOnGameThread(Frame->Message, !bWorkerLinkageActive.Load());
}

bool FMtoULiveLinkSource::PublishFrameOnGameThread(const FMtoUFrameMessage& Frame, bool bMeasureRealtime)
{
    check(IsInGameThread());
    if (!Client || !SourceGuid.IsValid())
    {
        return false;
    }
    if (GameThreadSession == 0 || !IsSessionPublishableOnGameThread(GameThreadSession)
        || SessionObjects.IsEmpty())
    {
        return false;
    }
    const double RetargetStart = bMeasureRealtime ? FPlatformTime::Seconds() : 0.0;
    // Every object of the set is retargeted first and only then pushed, so a
    // frame one object cannot take changes no display: Unreal never shows the
    // two objects at two Maya times.
    TArray<FLiveLinkFrameDataStruct> Frames;
    Frames.SetNum(SessionObjects.Num());
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        const FMtoUSessionObject& Object = SessionObjects[Index];
        const TArray<FMtoUTransform>* Transforms = &Frame.Transforms;
        const TArray<double>* Curves = &Frame.Curves;
        if (Index > 0)
        {
            const FMtoUFrameObject* Row = Frame.Objects.FindByPredicate(
                [&Object](const FMtoUFrameObject& Candidate)
                {
                    return Candidate.ObjectId == Object.ObjectId;
                });
            if (!Row)
            {
                // A frame of another set (before Maya adopted a removal)
                // changes nothing.
                return false;
            }
            Transforms = &Row->Transforms;
            Curves = &Row->Curves;
        }
        FString RetargetError;
        if (!MakeObjectFrameOnGameThread(Object, *Transforms, *Curves, Frames[Index], RetargetError))
        {
            // Fail closed: publishing a partially wrong pose is worse than
            // refusing the frame, and silently dropping the pose instead would
            // hide a deterministic content fault that the user must fix, so the
            // session stops with an actionable diagnostic.
            EnqueueErrorOnGameThread(
                TEXT("BIND_POSE_INVALID"),
                TEXT("A pose transform cannot be inverted; streaming stopped."),
                RetargetError);
            return false;
        }
    }
    FString RealtimeStamp;
    if (bMeasureRealtime)
    {
        RealtimeRetargetTiming.Add(FPlatformTime::Seconds() - RetargetStart);
        const uint64 Generation = ++GNextRealtimeGeneration;
        if (FirstRealtimeGeneration == 0)
        {
            FirstRealtimeGeneration = Generation;
        }
        RealtimeStamp = LexToString(Generation);
    }
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        FMtoUSessionObject& Object = SessionObjects[Index];
        // A live frame is complete as soon as it is shown; it is what a
        // linkage group that fails returns to.
        Object.LastCompleteFrame.InitializeWith(Frames[Index]);
        if (FLiveLinkAnimationFrameData* Animation = Frames[Index].Cast<FLiveLinkAnimationFrameData>())
        {
            Object.LastCompleteCurves = Animation->PropertyValues;
            if (AMtoULiveLinkActor* Actor = Object.Actor.Get())
            {
                Actor->ApplyModelMorphCurves(Object.AcceptedCurveNames, Animation->PropertyValues);
            }
            if (bMeasureRealtime)
            {
                Animation->MetaData.StringMetaData.Add(UMtoUPreviewRemapAsset::RealtimeFrameKey, RealtimeStamp);
            }
        }
        Client->PushSubjectFrameData_AnyThread(Object.SubjectKey, MoveTemp(Frames[Index]));
    }
    return true;
}

void FMtoULiveLinkSource::EnqueueErrorOnGameThread(
    const FString& Code,
    const FString& Message,
    const FString& Details)
{
    check(IsInGameThread());
    {
        FScopeLock Lock(&RestartMutex);
        if (!IsCurrentSession(GameThreadSession) || GameThreadSession == EndedSession)
        {
            return;
        }
        RecordSessionEnd({GameThreadSession, Code, Message, Details,
            EMtoUDiagnosticSeverity::Error, TEXT("Connection")});
        if (Restart.IsActive())
        {
            Restart.Stop(Code, Details.IsEmpty() ? Message : Details);
            bRestartStatusDirty = true;
        }
    }
    SetStatus(Code + TEXT(": ") + Message);
    FMtoUOutgoing Reply;
    Reply.SessionId = GameThreadSession;
    Reply.Packet = FMtoUProtocol::EncodeError(Code, Message, Details);
    Reply.bCloseAfter = true;
    OutgoingReplies.Enqueue(MoveTemp(Reply));
}

bool FMtoULiveLinkSource::IsCurrentSession(uint64 SessionId) const
{
    FScopeLock Lock(&PendingMutex);
    return SessionId != 0 && CurrentWorkerSession == SessionId;
}

bool FMtoULiveLinkSource::IsSessionPublishableOnGameThread(uint64 SessionId) const
{
    check(IsInGameThread());
    if (SessionId == 0 || SessionId != GameThreadSession || SessionId == EndedSession)
    {
        return false;
    }
    {
        FScopeLock Lock(&RestartMutex);
        if ((Restart.IsActive()
                && (Restart.Phase == FMtoURestartOperation::EPhase::Ending
                    || Restart.Phase == FMtoURestartOperation::EPhase::Reconnecting)
                && Restart.ActiveSession == SessionId)
            || (Restart.Phase == FMtoURestartOperation::EPhase::Stopped && Restart.ActiveSession == SessionId))
        { return false; }
    }
    return ValidateSubjectsOnGameThread() && IsCurrentSession(SessionId);
}

void FMtoULiveLinkSource::SetStatus(const FString& InStatus)
{
    FScopeLock Lock(&StatusMutex);
    Status = InStatus;
}
