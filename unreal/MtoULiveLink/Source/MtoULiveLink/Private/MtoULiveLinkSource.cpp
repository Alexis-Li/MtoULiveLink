// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoULiveLinkSource.h"

#include "MtoUCacheMemory.h"

#include "MtoULiveLinkActor.h"
#include "MtoUCharacterComposition.h"
#include "MtoULiveLinkBinding.h"
#include "MtoUConnectionNegotiator.h"

#include "Animation/MorphTarget.h"
#include "Components/SkeletalMeshComponent.h"
#include "CoreGlobals.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformProcess.h"
#include "HAL/RunnableThread.h"
#include "IPAddress.h"
#include "Misc/ScopeLock.h"
#include "ReferenceSkeleton.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "UObject/UObjectIterator.h"

DEFINE_LOG_CATEGORY_STATIC(LogMtoULiveLinkSource, Log, All);

EMtoUPoseApplyResult FMtoUMeshPoseBinding::BuildBoneProjection(const FReferenceSkeleton& Skeleton,
    const TMap<FName, int32>& CompositionBoneByName, TConstArrayView<int32> CompositionParents, FString& OutReason)
{
    CompositionBones.Reset(MeshBones.Num());
    RefLocals.Reset(MeshBones.Num());
    TMap<int32, int32> MeshToComposition;
    MeshToComposition.Reserve(MeshBones.Num());
    for (const FBoneIndexType MeshBone : MeshBones)
    {
        const int32 ParentBone = Skeleton.GetParentIndex(MeshBone);
        const int32* ParentProjection = MeshToComposition.Find(ParentBone);
        if (ParentBone != INDEX_NONE && !ParentProjection)
        {
            OutReason = TEXT("The display's required bones are missing a parent.");
            return EMtoUPoseApplyResult::Retry;
        }

        const FName BoneName = Skeleton.GetBoneName(MeshBone);
        const int32* CompositionBone = CompositionBoneByName.Find(BoneName);
        const FTransform& RefLocal = Skeleton.GetRefBonePose()[MeshBone];
        if (CompositionBone)
        {
            if ((ParentProjection && *ParentProjection == INDEX_NONE)
                || CompositionParents[*CompositionBone] != (ParentProjection ? *ParentProjection : INDEX_NONE))
            {
                OutReason = FString::Printf(
                    TEXT("Display bone '%s' has a different direct parent in the negotiated composition."),
                    *BoneName.ToString());
                return EMtoUPoseApplyResult::Rejected;
            }
        }
        else
        {
            const FVector Scale = RefLocal.GetScale3D();
            if (!RefLocal.IsValid() || Scale.X == 0.0 || Scale.Y == 0.0 || Scale.Z == 0.0)
            {
                OutReason = FString::Printf(
                    TEXT("Display bone '%s' has an invalid reference transform or a zero scale axis."),
                    *BoneName.ToString());
                return EMtoUPoseApplyResult::Rejected;
            }
        }

        const int32 ProjectionBone = CompositionBone ? *CompositionBone : INDEX_NONE;
        MeshToComposition.Add(MeshBone, ProjectionBone);
        CompositionBones.Add(ProjectionBone);
        RefLocals.Add(RefLocal);
    }
    return EMtoUPoseApplyResult::Applied;
}

void FMtoUMeshPoseBinding::ProjectBones(TConstArrayView<FTransform> CompositionLocals,
    TArray<FTransform>& OutLocals) const
{
    OutLocals.Reset(CompositionBones.Num());
    for (int32 Index = 0; Index < CompositionBones.Num(); ++Index)
    {
        const int32 Bone = CompositionBones[Index];
        OutLocals.Add(Bone == INDEX_NONE ? RefLocals[Index] : CompositionLocals[Bone]);
    }
}

namespace
{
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
constexpr int32 ReceiveBufferSize = MtoUCacheMemory::ReceiveChunkBytes;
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
    CacheSession.SetPublish([this](TConstArrayView<uint8> Payload)
    {
        return ApplyCachePoseOnGameThread(Payload);
    });
    PoseDisplay.SetWorldTick([this] { TickDisplayOnGameThread(); });
    CacheSession.SetProgressSink(
        [this](int32 PlayId, int32 AppliedFrames)
    {
        EnqueueControlReplyOnGameThread(GameThreadSession, FMtoUProtocol::EncodeCacheProgress(PlayId, AppliedFrames));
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
    LinkageSession.ReturnPreviewDisplay = [this]
    {
        ClearRealtimeApplications();
        PoseDisplay.ReturnWriters();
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
    if (LinkageSession.GetSessionId() == 0)
    {
        return LinkageSession.RequestEnter(ModeRevision, OutError, OutCode);
    }
    if (!NegotiatedHello.bLinkage)
    {
        OutCode = TEXT("CAPABILITY_NOT_NEGOTIATED");
        OutError = TEXT("This Maya connection does not support Preview Linkage.");
        return false;
    }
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
    if (!LinkageSession.RequestEnter(ModeRevision, OutError, OutCode))
    {
        return false;
    }
    ClearRealtimeApplications();
    return true;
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
    if (!Actor.IsPoseDisplayActive()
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
            { const AMtoULiveLinkActor* Actor = Participant.Get(); return Actor && Actor->IsPoseDisplayActive(); }))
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

void FMtoULiveLinkSource::ClearRealtimeApplications(TOptional<uint64> KeepFromOrder)
{
    PoseDisplay.ClearRealtime();
    {
        FScopeLock Lock(&PendingMutex);
        if (PendingFrame.IsSet() && PendingFrame->SessionId == GameThreadSession
            && (!KeepFromOrder.IsSet() || PendingFrame->PrecedingControlOrder < *KeepFromOrder))
        {
            PendingFrame.Reset();
        }
    }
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
    PendingCacheSeek.Reset();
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
    PendingCacheSeek.Reset();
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
    const FMtoUCachePlaybackView Cache = CacheSession.GetView();
    if (SourceFrame >= Cache.StartFrame && SourceFrame <= Cache.EndFrame)
    {
        PendingCacheSeek = SourceFrame;
        return true;
    }
    const FMtoUCacheTransition Transition = CacheSession.SeekLocalPlayback(SourceFrame);
    RecordCacheSeekDiagnostic({GameThreadSession, Transition.ErrorCode, Transition.Details, {},
        EMtoUDiagnosticSeverity::Warning, TEXT("Cache")});
    return false;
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
    LinkageSession.Tick(FPlatformTime::Seconds(), HeldLinkagePose.IsSet());
    if (SessionObjects.IsEmpty())
    {
        FMtoUPendingPoseGroup Abandoned;
        while (PendingPoseGroups.Dequeue(Abandoned))
        {
            QueuedLinkagePoses.DecrementExchange();
            ReleaseLinkageControl();
        }
    }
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
    const FMtoULinkageView Linkage = LinkageSession.GetView();
    const bool bCurrentlyRealtime = IsSessionPublishableOnGameThread(GameThreadSession)
        && CacheSession.AcceptsLiveFrames() && Linkage.Mode == TEXT("realtime") && !Linkage.bTransitioning;
    if (bRealtimeDisplayAllowed != bCurrentlyRealtime)
    {
        bRealtimeDisplayAllowed = bCurrentlyRealtime;
        if (!bCurrentlyRealtime)
        {
            if (CacheSession.AcceptsLiveFrames())
            {
                ClearRealtimeApplications();
            }
            else
            {
                ClearRealtimeApplications(DrainedTimeControlOrder + 1);
            }
        }
    }
    UpdateRealtimePeerMetrics(Now);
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
    ControlTicker = FTSTicker::GetCoreTicker().AddTicker(
        FTickerDelegate::CreateLambda([this](float)
        {
            Update();
            return true;
        }));
    return true;
}

void FMtoULiveLinkSource::Stop()
{
    StopRestart(TEXT("SUBJECT_CHANGED"), TEXT("The MtoU listener stopped."));
    bStopRequested.Store(true);
}

void FMtoULiveLinkSource::StopListener()
{
    check(IsInGameThread());
    if (ControlTicker.IsValid())
    {
        FTSTicker::RemoveTicker(ControlTicker);
        ControlTicker.Reset();
    }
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
        PendingCacheSeek.Reset();
        HeldLinkagePose.Reset();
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
        PoseDisplay.End();
        bRealtimeDisplayAllowed = false;
        PendingCacheSeek.Reset();
        HeldLinkagePose.Reset();
        RejectedCacheUploadId = 0;
        NegotiatedHello = {};
        for (FMtoUSessionObject& Object : SessionObjects)
        {
            Released.AddUnique(Object.Actor);
            ReleaseSessionObjectOnGameThread(
                Object, EMtoUConnectionState::Disconnected, EndReason);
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
                    Actor->ReapplyDisplayTarget();
                    const FString Detail = EndReason.RawDetails.IsEmpty() ? EndReason.RawMessage : EndReason.RawDetails;
                    Actor->SetConnectionState(EMtoUConnectionState::Disconnected, Detail, EndReason.Code);
                    Actor->NoteSessionEnded();
                }
            }
        }
        ClearRealtimeApplications();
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
    return CacheCommands.GetPendingControlCount();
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
    FSocket* RefusedSocket = nullptr;
    double RefusedSocketDeadline = 0.0;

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
    TArray<FMtoUPoseRowIdentity, TInlineAllocator<2>> WorkerRows;
    int32 WorkerSetRevision = 0;
    int32 WorkerSpaceRevision = 0;
    FMtoUHelloMessage WorkerHello;
    FMtoUFrameDecoder Decoder;
    // Upload identity observed at intake; frame/end commands are stamped with
    // it so a rejected, superseded, or cleared upload can be cancelled as a
    // unit and can never affect a newer attempt.
    int32 WorkerCacheUploadId = 0;
    int32 WorkerLastSeenCacheUploadId = 0;
    bool bWorkerCacheUploadRejected = false;
    int32 WorkerLastSeenClearId = 0;
    // One raw (never parsed) cache_frame held while the Game Thread drains
    // the bounded intake queue; the sender experiences TCP backpressure
    // until then, so queued parsed ownership stays inside the budget.
    TOptional<FMtoUPendingPoseGroup> HeldCacheFrame;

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
        WorkerLastSeenCacheUploadId = 0;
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
        WorkerRows.Reset();
        WorkerSetRevision = 0;
        WorkerSpaceRevision = 0;
        WorkerHello = {};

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

    auto EnqueueCacheCommand = [&](FMtoUCacheCommand Command) -> bool
    {
        Command.SessionId = ActiveSession;
        if (Command.Kind == FMtoUCacheCommand::EKind::End)
        {
            Command.UploadId = WorkerCacheUploadId;
        }
        const uint64 Order = ++NextTimeControlOrder;
        Command.IntakeOrder = Order;
        int32 ControlCount = 0;
        bool bEnqueued;
        {
            FScopeLock Lock(&PendingMutex);
            if (CurrentWorkerSession != ActiveSession)
            {
                return false;
            }
            bEnqueued = CacheCommands.TryEnqueue(MoveTemp(Command), &ControlCount);
            if (bEnqueued)
            {
                PublishedTimeControlOrder.Store(Order);
            }
        }
        if (!bEnqueued)
        {
            // The only producer pre-admits frames before transferring them.
            // Closing on control overflow releases both hosts' cache authority
            // even when the refused control was enter, end, or clear.
            SendErrorAndDisconnect(TEXT("RESOURCE_LIMIT"), TEXT("The incoming cache control queue is full."));
            return false;
        }
        if (ControlCount > 0)
        {
            NoteQueuePeak(IncomingControlPeak, ControlCount);
        }
        return true;
    };

    auto RefuseCapability = [&](const FString& Capability)
    {
        RecordDiagnostic({ActiveSession, TEXT("CAPABILITY_NOT_NEGOTIATED"),
            TEXT("Capability not negotiated"), Capability, EMtoUDiagnosticSeverity::Warning, TEXT("Connection")});
        if (!SendWorkerPacket(*ClientSocket, FMtoUProtocol::EncodeError(
                TEXT("CAPABILITY_NOT_NEGOTIATED"), TEXT("Capability not negotiated"), Capability)))
        {
            MarkDisconnected();
        }
    };
    const auto Allows = [&](const FString& Capability)
    {
        if (Capability == TEXT("cache")) { return WorkerHello.bCache; }
        if (Capability == TEXT("linkage")) { return WorkerHello.bLinkage; }
        if (Capability == TEXT("model")) { return WorkerHello.bModel; }
        if (Capability == TEXT("realtime_metrics")) { return WorkerHello.bRealtimeMetrics; }
        if (Capability == TEXT("linkage_end_ack")) { return WorkerHello.bLinkageEndAck; }
        return true; // Unknown extensions are skipped.
    };
    auto HandleCacheFrame = [&](FMtoUPendingPoseGroup&& Pose)
    {
        if (bWorkerCacheUploadRejected && Pose.Packet.UploadId == WorkerCacheUploadId)
        {
            return true;
        }
        if (!CacheCommands.CanAdmitFrame(Pose.Payload.Num()))
        {
            HeldCacheFrame = MoveTemp(Pose);
            return false;
        }
        FMtoUCacheCommand Command;
        Command.Kind = FMtoUCacheCommand::EKind::Frame;
        Command.EncodedBytes = Pose.Payload.Num();
        Command.UploadId = Pose.Packet.UploadId;
        Command.Index = Pose.Packet.CacheIndex <= MAX_int32 ? static_cast<int32>(Pose.Packet.CacheIndex) : INDEX_NONE;
        Command.PosePacket = MoveTemp(Pose.Packet);
        Command.PosePayload = MoveTemp(Pose.Payload);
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
            && CacheCommands.CanAdmitFrame(HeldCacheFrame->Payload.Num()))
        {
            FMtoUPendingPoseGroup Retry = MoveTemp(HeldCacheFrame.GetValue());
            HeldCacheFrame.Reset();
            bDidWork = true;
            HandleCacheFrame(MoveTemp(Retry));
        }

        if (RefusedSocket)
        {
            // The peer may have immediately sent hello. Keep the read side
            // alive briefly so closing an unread Windows socket cannot
            // replace the already sent refusal with a reset.
            if (FPlatformTime::Seconds() >= RefusedSocketDeadline)
            {
                CloseSocket(*SocketSubsystem, RefusedSocket);
            }
            else if (RefusedSocket->Wait(ESocketWaitConditions::WaitForRead, FTimespan::Zero()))
            {
                uint8 Discard[ReceiveBufferSize];
                int32 Read = 0;
                if (!RefusedSocket->Recv(Discard, UE_ARRAY_COUNT(Discard), Read) || Read <= 0)
                {
                    CloseSocket(*SocketSubsystem, RefusedSocket);
                }
            }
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
                    if (SendWorkerPacket(*Accepted, FMtoUProtocol::EncodeError(Refusal.Code, Refusal.RawMessage))
                        && Accepted->Shutdown(ESocketShutdownMode::Write))
                    {
                        CloseSocket(*SocketSubsystem, RefusedSocket);
                        RefusedSocket = Accepted;
                        RefusedSocketDeadline = FPlatformTime::Seconds() + 0.25;
                    }
                    else
                    {
                        CloseSocket(*SocketSubsystem, Accepted);
                    }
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
                    WorkerRows.Reset();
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
                    WorkerRows.Add(Reply.ReadyRow);
                    WorkerSetRevision = Reply.SetRevision;
                    WorkerSpaceRevision = Reply.SpaceRevision;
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
                    WorkerRows.SetNum(1);
                    WorkerSetRevision = Reply.SetRevision;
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
        if (!HeldCacheFrame.IsSet())
        {
            if (ClientSocket)
            {
                // Drain complete buffered messages before another socket read.
                // Releasing a held frame might free only one slot per pass; taking
                // another 64 KiB first would let unread bytes grow on every pass.
                bool bReadSocket = false;
                while (ClientSocket && !HeldCacheFrame.IsSet())
                {
                    TArray<uint8> Payload;
                    FString Error;
                    const EMtoUDecodeResult Result = Decoder.Pop(Payload, Error);
                    if (Result == EMtoUDecodeResult::NeedMore)
                    {
                        if (bReadSocket || !ClientSocket->Wait(ESocketWaitConditions::WaitForRead, FTimespan::Zero()))
                        {
                            break;
                        }
                        bReadSocket = true;
                        uint8 ReceiveBuffer[ReceiveBufferSize];
                        int32 Read = 0;
                        const bool bReceived = ClientSocket->Recv(ReceiveBuffer, ReceiveBufferSize, Read);
                        if (bReceived && Read > 0)
                        {
                            bDidWork = true;
                            Decoder.Append(ReceiveBuffer, Read);
                            continue;
                        }
                        if (bReceived || SocketSubsystem->GetLastErrorCode() != SE_EWOULDBLOCK)
                        {
                            bDidWork = true;
                            if (Decoder.HasBufferedBytes())
                            {
                                SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), TEXT("The peer ended a partial framed message."));
                            }
                            else
                            {
                                MarkDisconnected();
                            }
                        }
                        break;
                    }
                    if (Result == EMtoUDecodeResult::Error)
                    {
                        SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), Error);
                        break;
                    }

                    const double ParseStart = FPlatformTime::Seconds();
                    if (MtoUPoseWire::HasMagic(Payload))
                    {
                        FMtoUPendingPoseGroup Pose;
                        if (!MtoUPoseWire::Inspect(Payload, Pose.Packet, Error))
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), Error);
                            break;
                        }
                        if (!bHelloReplySent)
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), TEXT("A greeting must precede pose data."));
                            break;
                        }
                        if ((Pose.Packet.Kind == EMtoUPoseKind::Cache && !WorkerHello.bCache)
                            || (Pose.Packet.Kind == EMtoUPoseKind::Linkage && !WorkerHello.bLinkage))
                        {
                            RefuseCapability(Pose.Packet.Kind == EMtoUPoseKind::Cache ? TEXT("cache") : TEXT("linkage"));
                            continue;
                        }
                        if (!bReady)
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), TEXT("A pose arrived before the complete set was Ready."));
                            break;
                        }
                        if (IsRestartBlocked(ActiveSession))
                        {
                            continue;
                        }
                        Pose.SessionId = ActiveSession;
                        Pose.Payload = MoveTemp(Payload);
                        if (Pose.Packet.Kind == EMtoUPoseKind::Cache)
                        {
                            if (!HandleCacheFrame(MoveTemp(Pose))) { break; }
                        }
                        else if (Pose.Packet.Kind == EMtoUPoseKind::Linkage)
                        {
                            if (QueuedLinkagePoses.Load() >= FMtoUProtocol::MaxPendingCameraTargets
                                || !TryAdmitLinkageControl())
                            {
                                const FString Message = TEXT("The linkage pose queue is full.");
                                RecordDiagnostic({ActiveSession, TEXT("RESOURCE_LIMIT"), Message, {},
                                    EMtoUDiagnosticSeverity::Warning, TEXT("Linkage")});
                                if (!SendWorkerPacket(*ClientSocket, FMtoUProtocol::EncodeError(
                                        TEXT("RESOURCE_LIMIT"), Message, {}, INDEX_NONE, INDEX_NONE,
                                        ESendErrorKind::Failure, Pose.Packet.Linkage.EvalId, Pose.Packet.Linkage.SampleSerial)))
                                {
                                    MarkDisconnected();
                                }
                                continue;
                            }
                            QueuedLinkagePoses.IncrementExchange();
                            PendingPoseGroups.Enqueue(MoveTemp(Pose));
                        }
                        else
                        {
                            FMtoUPoseIntake Intake;
                            Intake.SessionId = static_cast<int32>(ActiveSession);
                            Intake.SetRevision = WorkerSetRevision;
                            Intake.SpaceRevision = WorkerSpaceRevision;
                            Intake.Objects = WorkerRows;
                            FMtoUPoseRejection Rejection;
                            if (!MtoUPoseWire::ValidateIdentity(Pose.Packet, Intake, Rejection))
                            {
                                if (Rejection.bClose)
                                {
                                    SendErrorAndDisconnect(Rejection.Code, Rejection.Detail);
                                    break;
                                }
                                continue;
                            }
                            if (bWorkerLinkageActive.Load())
                            {
                                if (!bWorkerLinkageAwaitingPeer.Load() && WorkerLinkageLeavesPending.Load() == 0)
                                {
                                    SendLinkageError(TEXT("MODE_CONFLICT"),
                                        TEXT("Unreal owns the sequence time while linkage is active."));
                                }
                                continue;
                            }
                            FScopeLock Lock(&PendingMutex);
                            if (CurrentWorkerSession == ActiveSession)
                            {
                                RealtimeParseTiming.Add(FPlatformTime::Seconds() - ParseStart);
                                Pose.PrecedingControlOrder = NextTimeControlOrder;
                                PendingFrame = MoveTemp(Pose);
                            }
                        }
                        continue;
                    }
                    FString MessageType;
                    {
                        FString TypeError;
                        if (!FMtoUProtocol::PeekType(Payload, MessageType, TypeError))
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), TypeError);
                            break;
                        }
                    }

                    if (!FMtoUProtocol::IsDefinedMessageType(MessageType))
                    {
                        SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), FMtoUProtocol::UndefinedTypeError(MessageType));
                        break;
                    }
                    if (MessageType == TEXT("error"))
                    {
                        FString Message, Details;
                        if (!bHelloReplySent || !FMtoUProtocol::ParseCapabilityDiagnostic(Payload, Message, Details, Error))
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), TEXT("Unexpected error from Maya."));
                            break;
                        }
                        RecordDiagnostic({ActiveSession, TEXT("CAPABILITY_NOT_NEGOTIATED"), Message,
                            Details, EMtoUDiagnosticSeverity::Warning, TEXT("Connection")});
                        continue;
                    }
                    if (MessageType == TEXT("extension"))
                    {
                        FString Capability;
                        FMtoULinkageEndAck EndAck;
                        if (!bHelloReplySent || !FMtoUProtocol::ParseExtension(Payload, Capability, Error, &EndAck))
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"),
                                Error.IsEmpty() ? TEXT("Extension arrived before hello_ack.") : Error);
                            break;
                        }
                        if (!Allows(Capability))
                        {
                            RefuseCapability(Capability);
                        }
                        else if (EndAck.SessionId > 0)
                        {
                            if (!bReady || EndAck.SessionId != static_cast<int32>(ActiveSession))
                            {
                                SendLinkageError(TEXT("INVALID_MESSAGE"), TEXT("end_ack names no current linkage session."));
                            }
                            else if (!CanAdmitLinkageControl())
                            {
                                SendLinkageError(TEXT("RESOURCE_LIMIT"), TEXT("The linkage control queue is full."));
                                break;
                            }
                            else
                            {
                                const uint64 Order = ++NextTimeControlOrder;
                                FMtoUPendingLinkageControl Control;
                                Control.Kind = FMtoUPendingLinkageControl::EKind::EndAck;
                                Control.IntakeOrder = Order;
                                Control.EndAck = EndAck;
                                AdmitLinkageControl();
                                PendingLinkageControls.Enqueue(MoveTemp(Control));
                                PublishedTimeControlOrder.Store(Order);
                            }
                        }
                        continue;
                    }
                    if (bHelloReplySent)
                    {
                        const FString Capability = MessageType.StartsWith(TEXT("cache_")) ? TEXT("cache")
                            : (MessageType == TEXT("mode") || MessageType == TEXT("leave_linkage")) ? TEXT("linkage")
                            : FString();
                        if (!Capability.IsEmpty() && !Allows(Capability))
                        {
                            if (!FMtoUProtocol::ValidateOptionalControlShape(Payload, MessageType, Error))
                            {
                                SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), Error);
                                break;
                            }
                            RefuseCapability(Capability);
                            continue;
                        }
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
                                NotePanelMayaVersion(ActiveSession, Hello.PluginVersion);
                                if (HelloErrorCode == TEXT("PROTOCOL_VERSION_MISMATCH"))
                                {
                                    LogVersionRefusal(Hello.Version, Hello.PluginVersion);
                                }
                                SendErrorAndDisconnect(HelloErrorCode, HelloError);
                                break;
                            }
                            if (bHelloReceived)
                            {
                                SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), TEXT("Only one hello is permitted per connection."));
                                break;
                            }
                            if (!TryAdmitLinkageControl())
                            {
                                SendLinkageError(
                                    TEXT("RESOURCE_LIMIT"),
                                    TEXT("The linkage control queue is full."));
                                break;
                            }
                            WorkerHello = Hello;
                            bRealtimeMetricsOffered = WorkerHello.bRealtimeMetrics;
                            NotePanelMayaVersion(ActiveSession, Hello.PluginVersion);
                            bHelloReceived = true;
                            FMtoUPendingHello Pending;
                            Pending.SessionId = ActiveSession;
                            Pending.Message = MoveTemp(Hello);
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
                        if (!bHelloReplySent)
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), TEXT("A hello_ack must precede init; update both components together."));
                            break;
                        }
                        if (Init.Workflow == FMtoUWorkflows::Model && !WorkerHello.bModel)
                        {
                            RefuseCapability(TEXT("model"));
                            continue;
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

                    if (WorkerRows.Num() > 1 && MessageType.StartsWith(TEXT("cache_")))
                    {
                        SendLinkageError(TEXT("OBJECT_SET_UNSUPPORTED"),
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
                        if (!TryAdmitLinkageControl())
                        {
                            SendLinkageError(
                                TEXT("RESOURCE_LIMIT"),
                                TEXT("The linkage control queue is full."));
                            break;
                        }
                        if (Control.Kind == FMtoUPendingLinkageControl::EKind::LeaveLinkage)
                        {
                            // Counted before it is visible to the game thread,
                            // so the drain can never undercount it.
                            WorkerLinkageLeavesPending += 1;
                        }
                        const uint64 Order = ++NextTimeControlOrder;
                        Control.IntakeOrder = Order;
                        PendingLinkageControls.Enqueue(MoveTemp(Control));
                        PublishedTimeControlOrder.Store(Order);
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
                                // Only a new attempt can replace the intake
                                // identity. Its pipelined frames/end belong to
                                // the rejected attempt, not the ready cache.
                                if (Command.Begin.UploadId > WorkerLastSeenCacheUploadId
                                    && Command.Begin.UploadId > WorkerCacheUploadId)
                                {
                                    WorkerCacheUploadId = Command.Begin.UploadId;
                                    WorkerLastSeenCacheUploadId = WorkerCacheUploadId;
                                    bWorkerCacheUploadRejected = true;
                                }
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
                            if (bShapeValid && Command.Begin.UploadId > WorkerLastSeenCacheUploadId)
                            {
                                // Later frame/end commands carry this upload
                                // identity for wholesale cancellation.
                                WorkerCacheUploadId = Command.Begin.UploadId;
                                WorkerLastSeenCacheUploadId = WorkerCacheUploadId;
                                bWorkerCacheUploadRejected = false;
                            }
                            else if (bShapeValid)
                            {
                                Command.ErrorCode = TEXT("CACHE_METADATA_INVALID");
                                Command.ErrorDetails = FString::Printf(TEXT("upload_id %d must increase within"
                                    " the streaming session (last seen %d)."), Command.Begin.UploadId,
                                    WorkerLastSeenCacheUploadId);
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
                        FString CacheError;
                        if (!FMtoUProtocol::ParseCacheEnd(Payload, CacheError))
                        {
                            SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"), CacheError);
                            break;
                        }
                        if (bWorkerCacheUploadRejected)
                        {
                            continue;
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

                    SendErrorAndDisconnect(TEXT("INVALID_MESSAGE"),
                        FString::Printf(TEXT("Message type '%s' is not allowed in this phase."), *MessageType));
                    break;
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
    CloseSocket(*SocketSubsystem, RefusedSocket);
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
            EnqueueErrorOnGameThread(TEXT("INVALID_MESSAGE"), TEXT("The primary object was initialized more than once."));
            return false;
        }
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

    if (!IsCurrentSession(SessionId) || IsRestartBlocked(SessionId) || !ValidateSubjectsOnGameThread())
    {
        return false;
    }

    FMtoUSessionObject Object;
    Object.ObjectId = Message.ObjectId;
    Object.Workflow = Message.Workflow;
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
    TArray<int32> Parents;
    Parents.Reserve(Message.Bones.Num());
    for (const FMtoUDescriptionBone& Bone : Message.Bones)
    {
        Parents.Add(Bone.ParentIndex);
    }
    FMtoUPoseMathFailure Failure;
    if (!Object.SourceBinding.Build(Message.SourceBind, Parents, Failure))
    {
        const FString Details = FString::Printf(TEXT("Bone %d: %s"), Failure.BoneIndex, *Failure.Detail);
        Actor->SetConnectionState(EMtoUConnectionState::Error, Details, TEXT("BIND_POSE_INVALID"));
        EnqueueErrorOnGameThread(TEXT("BIND_POSE_INVALID"), TEXT("The Maya bind pose is invalid."), Details);
        return false;
    }
    Object.SourceBoneByComposition.Init(INDEX_NONE, Required.GetNum());
    for (int32 MayaIndex = 0; MayaIndex < Outcome.TargetBoneIndices.Num(); ++MayaIndex)
    {
        const int32 TargetIndex = Outcome.TargetBoneIndices[MayaIndex];
        if (TargetIndex != INDEX_NONE)
        {
            Object.SourceBoneByComposition[TargetIndex] = MayaIndex;
        }
    }
    TArray<int32> RequiredParents;
    RequiredParents.Reserve(Required.GetNum());
    for (int32 Index = 0; Index < Required.GetNum(); ++Index)
    {
        Object.CompositionBoneByName.Add(Required.GetBoneName(Index), Index);
        RequiredParents.Add(Required.GetParentIndex(Index));
    }
    // Bone-only comparison still receives the complete manifest.
    const bool bBoneOnlySession = bModelWorkflow && !Message.bBlendshapesEnabled;
    const TConstArrayView<int32> AcceptedCurveIndices = bBoneOnlySession
        ? TConstArrayView<int32>() : TConstArrayView<int32>(Outcome.AcceptedCurveIndices);
    // Freeze one target reference for the character. All display meshes reuse
    // the same evaluated local transform for every bone in this composition.
    if (!Object.CompositionBinding.Build(Object.SourceBinding, Required.GetRefBonePose(), RequiredParents,
            Object.SourceBoneByComposition, AcceptedCurveIndices, Object.ExpectedCurveCount, Failure))
    {
        const FString Details = FString::Printf(TEXT("Bone %d: %s"), Failure.BoneIndex, *Failure.Detail);
        Actor->SetConnectionState(EMtoUConnectionState::Error, Details, TEXT("BIND_POSE_INVALID"));
        EnqueueErrorOnGameThread(TEXT("BIND_POSE_INVALID"), TEXT("The Unreal reference pose is invalid."), Details);
        return false;
    }
    if (CharacterSpace.Mode == EMtoUCharacterSpace::LevelWorld)
    {
        TArray<FMtoUWeightedBoneReference> Evidence;
        if (Composition.CollectStructuralRootEvidence(bModelWorkflow ? Mesh : nullptr, Evidence))
        {
            for (FMtoUWeightedBoneReference& Bone : Evidence)
            {
                Bone.BoneIndex = Object.SourceBoneByComposition[Bone.BoneIndex];
            }
            Object.StructuralRootCorrection = MtoUFindPoseStructuralRootCorrection(
                Object.SourceBinding, Required.GetRefBonePose()[0], Evidence,
                [this, &Composition](FMtoUStructuralRootImportEvidence& Import)
                {
                    return Composition.ReadStructuralRootImportEvidence(StructuralRootEvidenceDeadline, Import);
                });
        }
    }
    Object.AcceptedCurveNames = bBoneOnlySession
        ? TArray<FName>()
        : Outcome.AcceptedCurveNames;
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
    Reply.ReadyRow = {static_cast<uint32>(SessionObjects.Num()),
        static_cast<uint32>(Object.NegotiatedRevision), static_cast<uint32>(Object.ExpectedBoneCount),
        static_cast<uint32>(Object.ExpectedCurveCount)};
    Reply.SetRevision = NegotiatedSetRevision;
    Reply.SpaceRevision = CharacterSpace.Revision;
    Reply.bReady = true;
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
            if (Negotiated.Workflow == FMtoUWorkflows::Model)
            {
                TargetActor->ShowGeneratedPreview(Negotiated.NegotiatedState == EMtoUConnectionState::ConnectedBoneOnly);
            }
            else
            {
                TargetActor->ShowDriverMesh();
            }
        }
        const TArray<FMtoUDisplayObject> Displays = GetDisplayObjects();
        if (!Actor->GetWorld() || !PoseDisplay.Begin(
                *Actor->GetWorld(), SessionId, ++DisplayEpoch, CharacterSpace.Mode, Displays))
        {
            EnqueueErrorOnGameThread(TEXT("TARGET_UNKNOWN"), TEXT("The complete display set could not be prepared."));
            return false;
        }
        bRealtimeDisplayAllowed = true;
        for (const FMtoUSessionObject& Negotiated : SessionObjects)
        {
            AMtoULiveLinkActor* TargetActor = Negotiated.Actor.Get();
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
                Hello.Message.bLinkageEndAck = NegotiatedHello.bLinkageEndAck;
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
        NegotiatedHello = Hello.Message;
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
    DrainedTimeControlOrder = ThroughOrder;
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
    case FMtoUPendingLinkageControl::EKind::EndAck:
        SessionId = Control.EndAck.SessionId;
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
    case FMtoUPendingLinkageControl::EKind::EndAck:
        if (LinkageSession.NoteEndAck(Control.EndAck))
        {
            // A valid frame after the ACK may already be in the latest slot.
            // Keep it and purge only frames that preceded the ACK on the wire.
            ClearRealtimeApplications(Control.IntakeOrder);
        }
        break;
    }
}

TArray<FMtoUDisplayObject> FMtoULiveLinkSource::GetDisplayObjects() const
{
    TArray<FMtoUDisplayObject> Objects;
    Objects.Reserve(SessionObjects.Num());
    for (const FMtoUSessionObject& Object : SessionObjects)
    {
        Objects.Add({Object.Actor, {Object.ObjectId, Object.NegotiatedRevision}});
    }
    return Objects;
}

FMtoUDisplayGroup FMtoULiveLinkSource::MakeDisplayGroup(const FMtoUPosePacket& Packet)
{
    FMtoUDisplayGroup Group;
    Group.Session = GameThreadSession;
    Group.Epoch = DisplayEpoch;
    Group.Generation = ++DisplayGeneration;
    Group.SampleTime = Packet.MayaFrame;
    Group.SceneFps = Packet.SceneFps;
    for (const FMtoUSessionObject& Object : SessionObjects)
    {
        Group.Rows.Add({Object.ObjectId, Object.NegotiatedRevision});
    }
    return Group;
}

#if WITH_DEV_AUTOMATION_TESTS
const FMtoUAppliedDisplayGroup* FMtoULiveLinkSource::GetLastDisplayedSampleForTest(const FString& ObjectId) const
{
    const FMtoUAppliedDisplayGroup* Applied = PoseDisplay.GetLastApplied();
    return Applied && Applied->Group.Rows.ContainsByPredicate([&ObjectId](const FMtoUDisplayRow& Row)
        { return Row.ObjectId == ObjectId; }) ? Applied : nullptr;
}
#endif

void FMtoULiveLinkSource::RejectPoseOnGameThread(const FMtoUPosePacket& Packet,
    const FMtoUPoseRejection& Rejection)
{
    if (!Rejection.Code)
    {
        return;
    }
    if (Rejection.bClose)
    {
        EnqueueErrorOnGameThread(Rejection.Code, Rejection.Detail);
        return;
    }
    if (Packet.Kind == EMtoUPoseKind::Linkage)
    {
        LinkageSession.RejectPose(Rejection);
        return;
    }
    if (Packet.Kind == EMtoUPoseKind::Cache)
    {
        if (Rejection.bDiscardUpload && CacheSession.GetActiveUploadId() == Rejection.UploadId)
        {
            RejectedCacheUploadId = Rejection.UploadId;
            CacheCommands.CancelUpload(GameThreadSession, Rejection.UploadId);
            FMtoUCacheCommand Rejected;
            Rejected.Kind = FMtoUCacheCommand::EKind::Reject;
            Rejected.UploadId = Rejection.UploadId;
            Rejected.ErrorCode = Rejection.Code;
            Rejected.ErrorDetails = Rejection.Detail;
            ApplyCacheTransitionOnGameThread(GameThreadSession, CacheSession.HandleCommand(Rejected));
        }
        else
        {
            EnqueueControlReplyOnGameThread(GameThreadSession, FMtoUProtocol::EncodeError(
                Rejection.Code, Rejection.Detail, Rejection.Detail, Rejection.UploadId));
        }
        return;
    }
    RecordDiagnostic({GameThreadSession, TEXT("FRAME_DROPPED"), TEXT("A live frame was dropped."),
        Rejection.Detail, EMtoUDiagnosticSeverity::Warning, TEXT("Connection")});
}

bool FMtoULiveLinkSource::AdmitPoseOnGameThread(const FMtoUPosePacket& Packet)
{
    TArray<FMtoUPoseRowIdentity, TInlineAllocator<2>> Rows;
    for (const FMtoUSessionObject& Object : SessionObjects)
    {
        Rows.Add({static_cast<uint32>(Rows.Num()), static_cast<uint32>(Object.NegotiatedRevision),
            static_cast<uint32>(Object.ExpectedBoneCount), static_cast<uint32>(Object.ExpectedCurveCount)});
    }
    const FMtoULinkageView Linkage = LinkageSession.GetView();
    const TOptional<FMtoUPoseCacheIntake> Cache = CacheSession.GetPoseIntake();
    FMtoUPoseIntake Intake;
    Intake.SessionId = static_cast<int32>(GameThreadSession);
    Intake.SetRevision = NegotiatedSetRevision;
    Intake.SpaceRevision = LinkageSession.GetCharacterSpace().Revision;
    Intake.Objects = Rows;
    Intake.bCacheNegotiated = NegotiatedHello.bCache;
    Intake.bLinkageNegotiated = NegotiatedHello.bLinkage;
    Intake.bLinkageActive = Linkage.Mode == TEXT("linkage");
    Intake.bModeTransitioning = Linkage.bTransitioning;
    Intake.ModeRevision = LinkageSession.GetModeRevision();
    Intake.IssuedEvalId = LinkageSession.GetIssuedEvalId();
    Intake.Cache = Cache.IsSet() ? &Cache.GetValue() : nullptr;
    Intake.RejectedCacheUploadId = RejectedCacheUploadId;
    FMtoUPoseRejection Rejection;
    if (!MtoUPoseWire::ValidateIdentity(Packet, Intake, Rejection))
    {
        RejectPoseOnGameThread(Packet, Rejection);
        return false;
    }
    return true;
}

bool FMtoULiveLinkSource::DecodePoseOnGameThread(TConstArrayView<uint8> Payload, const FMtoUPosePacket& Packet,
    FMtoUDecodedPose& OutPose)
{
    FMtoUPoseRejection Rejection;
    if (!MtoUPoseWire::Decode(Payload, Packet, OutPose, Rejection))
    {
        RejectPoseOnGameThread(Packet, Rejection);
        return false;
    }
    return true;
}

EMtoUPoseApplyResult FMtoULiveLinkSource::PrepareDisplayPoses(const FMtoUPosePacket& Packet,
    const FMtoUDecodedPose& Decoded, TConstArrayView<FMtoUDisplayTarget> Targets,
    TArray<FMtoUDisplayPose>& OutPoses, TArray<FMtoUAppliedComponent>* OutEvidence, FString& OutReason)
{
    if (!IsSessionPublishableOnGameThread(static_cast<uint64>(Packet.SessionId))
        || Packet.SetRevision != NegotiatedSetRevision)
    {
        return EMtoUPoseApplyResult::Stale;
    }
    const double Started = FPlatformTime::Seconds();
    TArray<FMtoUTargetPose, TInlineAllocator<2>> CompositionPoses;
    CompositionPoses.SetNum(SessionObjects.Num());
    for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
    {
        const FMtoUSessionObject& Object = SessionObjects[Index];
        const FMtoUDecodedPoseRow& Row = Decoded.Rows[Index];
        FMtoUEvaluatedSourcePose Source;
        FMtoUPoseMathFailure Failure;
        if (!Object.SourceBinding.Evaluate(Row.Worlds, Source, Failure)
            || !Object.CompositionBinding.Evaluate(Source, Row.Curves, LinkageSession.GetCharacterSpace().Mode,
                Object.StructuralRootCorrection, CompositionPoses[Index], Failure))
        {
            const FMtoUPoseRejection Rejection = MtoUPoseWire::RejectPoseMath(Packet, Index, Failure);
            OutReason = Rejection.Detail;
            if (Packet.Kind != EMtoUPoseKind::Cache)
            {
                RejectPoseOnGameThread(Packet, Rejection);
            }
            return EMtoUPoseApplyResult::Stale;
        }
    }

    TArray<TSet<int32>, TInlineAllocator<2>> UsedBones;
    TArray<TSet<FName>, TInlineAllocator<2>> UsedCurves;
    if (OutEvidence)
    {
        OutEvidence->SetNum(SessionObjects.Num());
        UsedBones.SetNum(SessionObjects.Num());
        UsedCurves.SetNum(SessionObjects.Num());
        for (int32 Index = 0; Index < SessionObjects.Num(); ++Index)
        {
            (*OutEvidence)[Index].ObjectId = SessionObjects[Index].ObjectId;
        }
    }

    OutPoses.Reserve(Targets.Num());
    for (const FMtoUDisplayTarget& Target : Targets)
    {
        FMtoUSessionObject& Object = SessionObjects[Target.ObjectIndex];
        const FMtoUTargetPose& CompositionPose = CompositionPoses[Target.ObjectIndex];
        FMtoUDisplayPose& Display = OutPoses.AddDefaulted_GetRef();
        FMtoUMeshPoseBinding* Binding = Object.MeshBindings.FindByPredicate([&Target](const FMtoUMeshPoseBinding& Entry)
            { return Entry.Mesh.Get() == Target.Mesh && Entry.LOD == Target.LOD && Entry.MeshBones == Target.MeshBones; });
        if (!Binding)
        {
            FMtoUMeshPoseBinding Entry;
            Entry.Mesh = Target.Mesh;
            Entry.LOD = Target.LOD;
            Entry.MeshBones = Target.MeshBones;
            for (int32 Index = 0; Index < Object.AcceptedCurveNames.Num(); ++Index)
            {
                const FName Name = Object.AcceptedCurveNames[Index];
                if (Target.Mesh->FindMorphTarget(Name))
                {
                    Entry.CurveNames.Add(Name);
                    Entry.CompositionCurves.Add(Index);
                }
            }
            const EMtoUPoseApplyResult Projection = Entry.BuildBoneProjection(Target.Mesh->GetRefSkeleton(),
                Object.CompositionBoneByName, Object.CompositionBinding.GetParents(), OutReason);
            if (Projection != EMtoUPoseApplyResult::Applied)
            {
                return Projection;
            }
            // A component can rebuild its required-bone selection at the same
            // LOD. Retain one mapping per actual mesh and LOD.
            Object.MeshBindings.RemoveAll([&Target](const FMtoUMeshPoseBinding& Previous)
                { return Previous.Mesh.Get() == Target.Mesh && Previous.LOD == Target.LOD; });
            Binding = &Object.MeshBindings.Add_GetRef(MoveTemp(Entry));
        }
        if (Target.LeaderIndex == INDEX_NONE)
        {
            Binding->ProjectBones(CompositionPose.Locals, Display.Locals);
        }
        for (int32 Index = 0; Index < Binding->CurveNames.Num(); ++Index)
        {
            Display.Morphs.Add(Binding->CurveNames[Index], CompositionPose.Curves[Binding->CompositionCurves[Index]]);
        }
        if (OutEvidence)
        {
            FMtoUAppliedComponent& Evidence = (*OutEvidence)[Target.ObjectIndex];
            ++Evidence.PartCount;
            for (const int32 CompositionBone : Binding->CompositionBones)
            {
                if (CompositionBone != INDEX_NONE)
                {
                    UsedBones[Target.ObjectIndex].Add(Object.SourceBoneByComposition[CompositionBone]);
                }
            }
            for (const auto& Morph : Display.Morphs)
            {
                UsedCurves[Target.ObjectIndex].Add(Morph.Key);
            }
            Evidence.BoneCount = UsedBones[Target.ObjectIndex].Num();
            Evidence.MorphCount = UsedCurves[Target.ObjectIndex].Num();
        }
    }
    if (Packet.Kind == EMtoUPoseKind::Realtime)
    {
        RealtimeRetargetTiming.Add(FPlatformTime::Seconds() - Started);
    }
    return EMtoUPoseApplyResult::Applied;
}

void FMtoULiveLinkSource::QueueLatestRealtimeOnGameThread()
{
    TOptional<FMtoUPendingFrame> Pending;
    {
        FScopeLock Lock(&PendingMutex);
        if (PendingFrame.IsSet() && PendingFrame->PrecedingControlOrder > DrainedTimeControlOrder)
        {
            return;
        }
        Pending = MoveTemp(PendingFrame);
        PendingFrame.Reset();
    }
    if (!Pending.IsSet() || Pending->SessionId != GameThreadSession
        || !AdmitPoseOnGameThread(Pending->Packet))
    {
        return;
    }
    FMtoUDecodedPose Decoded;
    if (!DecodePoseOnGameThread(Pending->Payload, Pending->Packet, Decoded))
    {
        return;
    }
    if (LinkageSession.IsAwaitingEndAck())
    {
        return;
    }
    FMtoUDisplayGroup Group = MakeDisplayGroup(Pending->Packet);
    const TSharedRef<double> ApplyStarted = MakeShared<double>(0.0);
    PoseDisplay.QueueRealtime(MoveTemp(Group),
        [this, Packet = MoveTemp(Pending->Packet), Pose = MoveTemp(Decoded), ApplyStarted](
            TConstArrayView<FMtoUDisplayTarget> Targets, TArray<FMtoUDisplayPose>& OutPoses, FString& OutReason)
        {
            *ApplyStarted = FPlatformTime::Seconds();
            return PrepareDisplayPoses(Packet, Pose, Targets, OutPoses, nullptr, OutReason);
        },
        [this, ApplyStarted](const FMtoUDisplayGroup& Applied, EMtoUPoseApplyResult Result, const FString& Reason)
        {
            if (Result == EMtoUPoseApplyResult::Applied)
            {
                const double Now = FPlatformTime::Seconds();
                RealtimeApplyTiming.Add(Now - *ApplyStarted);
                bHaveRealtimeApplySample = true;
                RecentApplications.Add(Now);
            }
            else if (Result == EMtoUPoseApplyResult::Rejected)
            {
                RecordDiagnostic({Applied.Session, TEXT("FRAME_DROPPED"), TEXT("A live frame was dropped."),
                    Reason, EMtoUDiagnosticSeverity::Warning, TEXT("Connection")});
            }
        });
}

bool FMtoULiveLinkSource::ApplyCachePoseOnGameThread(TConstArrayView<uint8> Payload)
{
    FMtoUPosePacket Packet;
    FMtoUDecodedPose Decoded;
    FString Reason;
    FMtoUPoseRejection Rejection;
    if (!MtoUPoseWire::Inspect(Payload, Packet, Reason) || !MtoUPoseWire::Decode(Payload, Packet, Decoded, Rejection))
    {
        return false;
    }
    return PoseDisplay.TryApply(MakeDisplayGroup(Packet),
        [this, &Packet, &Decoded](TConstArrayView<FMtoUDisplayTarget> Targets,
            TArray<FMtoUDisplayPose>& OutPoses, FString& OutReason)
        {
            return PrepareDisplayPoses(Packet, Decoded, Targets, OutPoses, nullptr, OutReason);
        }, Reason) == EMtoUPoseApplyResult::Applied;
}

void FMtoULiveLinkSource::CommitLinkageGroupOnGameThread()
{
    LinkageSession.NotePoseQueueDepth(QueuedLinkagePoses.Load() + (HeldLinkagePose.IsSet() ? 1 : 0));
    FMtoUPendingPoseGroup Pending;
    while (!HeldLinkagePose.IsSet() && PendingPoseGroups.Dequeue(Pending))
    {
        QueuedLinkagePoses.DecrementExchange();
        ReleaseLinkageControl();
        if (Pending.SessionId == GameThreadSession && AdmitPoseOnGameThread(Pending.Packet))
        {
            HeldLinkagePose = MoveTemp(Pending);
        }
    }
    if (!HeldLinkagePose.IsSet())
    {
        return;
    }
    FMtoUPendingPoseGroup& Pose = HeldLinkagePose.GetValue();
    const FMtoUPosePacket& Packet = Pose.Packet;
    if (!AdmitPoseOnGameThread(Packet))
    {
        HeldLinkagePose.Reset();
        return;
    }
    FMtoUDecodedPose Decoded;
    if (!DecodePoseOnGameThread(Pose.Payload, Packet, Decoded))
    {
        HeldLinkagePose.Reset();
        return;
    }
    FString Reason;
    TArray<FMtoUAppliedComponent> Evidence;
    const EMtoUPoseApplyResult Result = PoseDisplay.TryApply(MakeDisplayGroup(Packet),
        [this, &Packet, &Decoded, &Evidence](TConstArrayView<FMtoUDisplayTarget> Targets,
            TArray<FMtoUDisplayPose>& OutPoses, FString& OutReason)
        {
#if WITH_DEV_AUTOMATION_TESTS
            if (GLinkageApplyProbe)
            {
                const FString Sample = FString::FromInt(Packet.Linkage.SampleSerial);
                for (const FMtoUSessionObject& Object : SessionObjects)
                {
                    if (!GLinkageApplyProbe(EMtoULinkageApplyStage::Preparing, Object.ObjectId, Sample))
                    {
                        return EMtoUPoseApplyResult::Retry;
                    }
                }
            }
#endif
            const EMtoUPoseApplyResult Preparation = PrepareDisplayPoses(Packet, Decoded, Targets, OutPoses, &Evidence, OutReason);
#if WITH_DEV_AUTOMATION_TESTS
            if (GLinkageApplyProbe && Preparation == EMtoUPoseApplyResult::Applied)
            {
                GLinkageApplyProbe(EMtoULinkageApplyStage::Staged, {}, FString::FromInt(Packet.Linkage.SampleSerial));
                if (Targets.ContainsByPredicate([](const FMtoUDisplayTarget& Target)
                        { return !IsValid(Target.Component) || !Target.Component->IsRegistered(); }))
                {
                    OutReason = TEXT("A prepared display left the editor world before submission.");
                    return EMtoUPoseApplyResult::Rejected;
                }
            }
#endif
            return Preparation;
        }, Reason);
    if (Result == EMtoUPoseApplyResult::Applied || Result == EMtoUPoseApplyResult::Rejected)
    {
        const bool bApplied = Result == EMtoUPoseApplyResult::Applied;
        if (!bApplied) { Evidence.Reset(); }
        LinkageSession.NoteGroupApplied(Packet.Linkage.EvalId, Packet.Linkage.SampleSerial, bApplied,
            Packet.Linkage.UeDisplayFrame, Evidence, Reason, FPlatformTime::Seconds());
    }
    if (Result != EMtoUPoseApplyResult::Retry)
    {
        HeldLinkagePose.Reset();
    }
}

void FMtoULiveLinkSource::TickDisplayOnGameThread()
{
    if (!IsSessionPublishableOnGameThread(GameThreadSession))
    {
        PoseDisplay.ClearRealtime();
        return;
    }
    const FMtoULinkageView Linkage = LinkageSession.GetView();
    if (Linkage.Mode != TEXT("realtime") || Linkage.bTransitioning)
    {
        PoseDisplay.ClearRealtime();
        LinkageSession.Tick(FPlatformTime::Seconds(), HeldLinkagePose.IsSet() || !PendingPoseGroups.IsEmpty());
        CommitLinkageGroupOnGameThread();
        return;
    }
    CommitLinkageGroupOnGameThread(); // Answer any late linkage packets even after returning to realtime.
    if (CacheSession.AcceptsLiveFrames() && bRealtimeDisplayAllowed)
    {
        QueueLatestRealtimeOnGameThread();
    }
    else if (PendingCacheSeek.IsSet())
    {
        const int32 Frame = PendingCacheSeek.GetValue();
        PendingCacheSeek.Reset();
        ApplyCacheTransitionOnGameThread(GameThreadSession, CacheSession.SeekLocalPlayback(Frame), true);
    }
    else
    {
        TickCacheOnGameThread();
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
        FMtoUSessionObject Removed = MoveTemp(SessionObjects[Index]);
        SessionObjects.RemoveAt(Index);
        SetObjects.Remove(ObjectId);
        ProtectedSubjects.RemoveAll([&ObjectId](const FProtectedSubject& Subject)
            { return Subject.ObjectId == ObjectId; });
        ParticipatingActors.Remove(Removed.Actor);
        if (!PoseDisplay.SetEpoch(++DisplayEpoch, GetDisplayObjects()))
        {
            Residual = TEXT("The remaining display set could not be retained.");
            PoseDisplay.End();
        }
        ReleaseSessionObjectOnGameThread(Removed, EMtoUConnectionState::RemovedFromSet);
        NotePanelObjectsChanged(GameThreadSession);
    }
    NegotiatedSetRevision = SetRevision;
    LinkageSession.CompleteObjectRemoval(ObjectId, SetRevision, Residual);
    FMtoUOutgoing Reply;
    Reply.SessionId = GameThreadSession;
    Reply.Packet = FMtoUProtocol::EncodeObjectRemoved(
        static_cast<int32>(GameThreadSession), ObjectId, SetRevision, Residual.IsEmpty(),
        Residual.IsEmpty() ? FString(TEXT("the removed target was restored")) : Residual);
    Reply.RemovedObjectId = ObjectId;
    Reply.SetRevision = SetRevision;
    Reply.bControl = true;
    AdmitOutgoingControl();
    OutgoingReplies.Enqueue(MoveTemp(Reply));
    if (Residual.IsEmpty() && HeldLinkagePose.IsSet() && !AdmitPoseOnGameThread(HeldLinkagePose->Packet))
    {
        HeldLinkagePose.Reset();
    }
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
    FMtoUSessionObject& Object, EMtoUConnectionState ActorState, const FMtoUDiagnosticRecord& EndReason)
{
    if (AMtoULiveLinkActor* Actor = Object.Actor.Get())
    {
        Actor->ReapplyDisplayTarget();
        const FString Detail = EndReason.RawDetails.IsEmpty() ? EndReason.RawMessage : EndReason.RawDetails;
        Actor->SetConnectionState(ActorState, Detail, EndReason.Code);
        Actor->NoteSessionEnded();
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

bool FMtoULiveLinkSource::TryAdmitLinkageControl()
{
    const int32 Count = CacheCommands.TryReserveControl();
    if (Count == 0)
    {
        return false;
    }
    NoteQueuePeak(IncomingControlPeak, Count);
    return true;
}

void FMtoULiveLinkSource::ReleaseLinkageControl()
{
    CacheCommands.ReleaseControl();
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
    if (GameThreadSession == static_cast<uint64>(SessionId))
    {
        const int32 ModeRevision = LinkageSession.GetModeRevision();
        if (ModeRevision != RealtimeMetricsModeRevision)
        {
            RealtimeMetricsModeRevision = ModeRevision;
            ClearRealtimeApplications();
        }
    }
    if (bControl)
    {
        EnqueueControlReplyOnGameThread(SessionId, MoveTemp(Packet));
        return;
    }
    FMtoUOutgoing Reply;
    Reply.SessionId = SessionId;
    Reply.Packet = MoveTemp(Packet);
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
        EnqueueControlReplyOnGameThread(Command.SessionId,
            FMtoUProtocol::EncodeError(TEXT("MODE_CONFLICT"),
                TEXT("Unreal owns the sequence time while linkage is active.")));
        return;
    }
    if (Command.Kind == FMtoUCacheCommand::EKind::End
        && Command.UploadId != CacheSession.GetActiveUploadId())
    {
        return;
    }
    if (Command.Kind == FMtoUCacheCommand::EKind::Frame)
    {
        const FMtoUPosePacket& Packet = Command.PosePacket;
        FMtoUDecodedPose Decoded;
        if (!AdmitPoseOnGameThread(Packet) || !DecodePoseOnGameThread(Command.PosePayload, Packet, Decoded))
        {
            return;
        }
        FMtoUPoseMathFailure Failure;
        FMtoUEvaluatedSourcePose Checked;
        if (!SessionObjects[0].SourceBinding.Evaluate(Decoded.Rows[0].Worlds, Checked, Failure))
        {
            RejectPoseOnGameThread(Packet, MtoUPoseWire::RejectPoseMath(Packet, 0, Failure));
            return;
        }
    }
    if (SessionObjects.Num() != 1)
    {
        EnqueueControlReplyOnGameThread(Command.SessionId, FMtoUProtocol::EncodeError(
            TEXT("OBJECT_SET_UNSUPPORTED"), TEXT("Cached Playback supports one character.")));
        return;
    }
    const bool bWasRealtime = CacheSession.AcceptsLiveFrames();
    const int32 PreviousUploadId = CacheSession.GetActiveUploadId();
    TOptional<int64> PlaybackBytes = int64{0};
    if (Command.Kind == FMtoUCacheCommand::EKind::Begin && Command.ErrorCode.IsEmpty())
    {
        const FMtoUSessionObject& Object = SessionObjects[0];
        PlaybackBytes = PoseDisplay.GetCacheMemoryBytes(Object.AcceptedCurveNames);
        if (PlaybackBytes.IsSet())
        {
            const int32 Bones = Object.CompositionBoneByName.Num();
            PlaybackBytes = PlaybackBytes.GetValue() + MtoUCacheMemory::Array<FTransform>(Bones)
                + MtoUCacheMemory::Array<FMatrix>(Bones)
                + MtoUCacheMemory::Array<float>(Object.AcceptedCurveNames.Num());
        }
    }
    const FMtoUCacheTransition Transition = CacheSession.HandleCommand(Command, PlaybackBytes);
    const int32 ActiveUploadId = CacheSession.GetActiveUploadId();
    if (Transition.Kind == FMtoUCacheTransition::EKind::Cleared || ActiveUploadId != PreviousUploadId)
    {
        PendingCacheSeek.Reset();
        ClearCacheSeekDiagnostic(Command.SessionId);
    }
    if (Transition.Kind == FMtoUCacheTransition::EKind::Rejected && Transition.UploadId > 0
        && ActiveUploadId != Transition.UploadId)
    {
        RejectedCacheUploadId = Transition.UploadId;
        CacheCommands.CancelUpload(Command.SessionId, Transition.UploadId);
    }
    if (bWasRealtime && !CacheSession.AcceptsLiveFrames())
    {
        LinkageSession.CancelEndAck();
        ClearRealtimeApplications(Command.IntakeOrder + 1);
    }
    if (Transition.Kind == FMtoUCacheTransition::EKind::Cleared)
    {
        ClearRealtimeApplications(Command.IntakeOrder);
    }
    ApplyCacheTransitionOnGameThread(Command.SessionId, Transition);
}

void FMtoULiveLinkSource::ApplyCacheTransitionOnGameThread(
    uint64 SessionId, const FMtoUCacheTransition& Transition, bool bLocalSeek)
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
            ClearCacheSeekDiagnostic(SessionId);
            SetStatus(TEXT("Cached playback positioned; pose held"));
            Packet = FMtoUProtocol::EncodeCacheSeeked(
                Transition.PlayId, Transition.SourceFrame.GetValue(), Transition.AppliedFrames);
            break;
        case EKind::Looped:
            SetStatus(TEXT("Cached playback looped to the first frame"));
            Packet = FMtoUProtocol::EncodeCacheLooped(
                Transition.PlayId, Transition.LoopRound, Transition.SourceFrame.GetValue());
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
        {
            UE_LOG(LogMtoULiveLinkSource, Warning,
                TEXT("Rejected cache command: %s"), *Transition.Details);
            const FMtoUDiagnosticRecord Diagnostic{SessionId, Transition.ErrorCode, Transition.Details, {},
                EMtoUDiagnosticSeverity::Error, TEXT("Cache")};
            if (bLocalSeek)
            {
                RecordCacheSeekDiagnostic(Diagnostic);
            }
            else
            {
                RecordDiagnostic(Diagnostic);
            }
            Packet = FMtoUProtocol::EncodeError(
                Transition.ErrorCode, Transition.Details, Transition.Details,
                Transition.UploadId, Transition.PlayId);
            break;
        }
        case EKind::None:
            break;
    }
    if (!Packet.IsEmpty())
    {
        EnqueueControlReplyOnGameThread(SessionId, MoveTemp(Packet));
    }
}

void FMtoULiveLinkSource::EnqueueControlReplyOnGameThread(uint64 SessionId, TArray<uint8> Packet)
{
    check(IsInGameThread());
    if (!IsSessionActiveOnGameThread(SessionId))
    {
        return;
    }
    if (!TryAdmitOutgoingControl())
    {
        // Overflow is an error, never an unbounded backlog.
        SetStatus(TEXT("Outgoing control queue overflow."));
        const FMtoUDiagnosticRecord Reason{static_cast<uint64>(SessionId), TEXT("RESOURCE_LIMIT"),
            TEXT("The outgoing control queue overflowed."),
            FString::Printf(TEXT("%d undelivered control messages"), FMtoUProtocol::MaxControlQueue),
            EMtoUDiagnosticSeverity::Error, TEXT("Connection")};
        RecordSessionEnd(Reason);
        EndedSession = SessionId;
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
    Reply.bControl = true;
    OutgoingReplies.Enqueue(MoveTemp(Reply));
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
    EndedSession = GameThreadSession;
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
