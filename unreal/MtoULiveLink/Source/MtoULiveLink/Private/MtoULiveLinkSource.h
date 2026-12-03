// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "Containers/Queue.h"
#include "Containers/RingBuffer.h"
#include "HAL/Runnable.h"
#include "Containers/Ticker.h"
#include "MtoUPoseDisplay.h"
#include "MtoUPoseWire.h"
#include "MtoUCacheCommandQueue.h"
#include "MtoURestartOperation.h"
#include "MtoUCacheSession.h"
#include "MtoULiveLinkActor.h"
#include "MtoULinkageSession.h"
#include "MtoULiveLinkProtocol.h"
#include "MtoUPanelState.h"

class AMtoULiveLinkActor;
class UWorld;
class FRunnableThread;
class FSocket;
struct FReferenceSkeleton;
struct FMtoUAppliedDisplayGroup;

/**
 * Makes `Source` the one the Binding actors and the linkage boundary reach and
 * returns the previous one. Exported so the Editor module's automation can
 * make the source it builds the active one for the length of a test.
 */
MTOULIVELINK_API TSharedPtr<class FMtoULiveLinkSource> MtoUSetActiveSource(
    TSharedPtr<class FMtoULiveLinkSource> Source);

/**
 * The one idempotent session-termination boundary shared by the Live Link
 * source and the Binding actor. A Binding actor asks the active source to end
 * the connection when its Preview revision is invalidated or its lifetime
 * ends, so a new Preview revision can never receive frames negotiated for an
 * older Character snapshot. The source decides which session the request
 * ends: only the worker's current one, and once its object set is negotiated
 * only when `Requester` takes part in it. Requests made while no session is
 * current, or by an actor the negotiated session does not stream, are no-ops;
 * a new connection is always required to stream the newer revision.
 * An explicit Preview refresh ends its actor's session through the same
 * boundary before replacing the display (Issue #39). Game Thread only.
 */
enum class EMtoUSessionEndReason : uint8 { InputChanged, SubjectChanged, UserStop, Refresh, Failure };
void MtoURequestStreamingSessionEnd(const AMtoULiveLinkActor& Requester,
    EMtoUSessionEndReason Reason = EMtoUSessionEndReason::InputChanged);

#if WITH_DEV_AUTOMATION_TESTS
/**
 * Test-only deterministic hold on the worker's disconnect cleanup: while set,
 * the worker keeps serving the pre-refresh socket and session instead of
 * closing on the end request, so automation can prove the Game Thread
 * publish gate refuses old frames before any worker cleanup.
 * Production builds never see this; automation must always release it.
 */
MTOULIVELINK_API void MtoUSetDeferStreamingSessionEndCleanup(bool bDefer);

/**
 * Test-only record of every end request a Binding actor makes, taken before
 * the active source judges it. A test without a session uses it to prove which
 * actor operations ask for one. Production builds never see this; automation
 * must always clear it.
 */
MTOULIVELINK_API void MtoUSetStreamingSessionEndProbe(
    TFunction<void(const AMtoULiveLinkActor& Requester)> Probe);

/** Test-only observations around complete display preparation. */
enum class EMtoULinkageApplyStage : uint8
{
    Preparing,
    Staged,
};

MTOULIVELINK_API void MtoUSetLinkageApplyProbe(
    TFunction<bool(EMtoULinkageApplyStage Stage, const FString& ObjectId, const FString& Generation)> Probe);
#endif

/**
 * The world-unload seam of the same termination boundary: the Editor world
 * that owns the active session's Binding Actor is being cleaned up.
 * UWorld::DestroyWorld and world unloading never call Actor::Destroyed(), so
 * the synchronous FWorldDelegates::OnWorldCleanup broadcast is the
 * authoritative unload seam. Every Binding actor of the world asks the
 * boundary like any other requester; a late BeginDestroy cannot, because it
 * could terminate a newer session.
 */
void MtoUNotifyEditorWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources);

struct FMtoUOutgoing
{
    uint64 SessionId = 0;
    TArray<uint8> Packet;
    FMtoUPoseRowIdentity ReadyRow;
    int32 SetRevision = 0;
    int32 SpaceRevision = 0;
    // Ready supplies a row of the set, with the last one opening pose intake.
    bool bReady = false;
    bool bSetComplete = false;
    FMtoUDiagnosticRecord NegotiationWarning;
    // The object this reply removes from the set; once the packet reached the
    // socket, the worker no longer expects that object's frame rows.
    FString RemovedObjectId;
    bool bCloseAfter = false;
    // Control messages (greeting, mode, camera/time, applied evidence and
    // errors) count against the frozen per-direction
    // control queue; streamed cache outcomes do not.
    bool bControl = false;
};

struct FMtoUPendingHello
{
    uint64 SessionId = 0;
    FMtoUHelloMessage Message;
};

/**
 * One queued linkage control message from the network worker. Only the member
 * named by `Kind` is filled; the small control payloads share one queue so the
 * frozen control-queue budget is enforced in exactly one place.
 */
struct FMtoUPendingLinkageControl
{
    enum class EKind : uint8
    {
        Mode,
        LeaveLinkage,
        RemoveObject,
        EndAck
    };

    uint64 IntakeOrder = 0;
    EKind Kind = EKind::Mode;
    FMtoUModeMessage Mode;
    FMtoULeaveLinkageMessage LeaveLinkage;
    FMtoURemoveObjectMessage RemoveObject;
    FMtoULinkageEndAck EndAck;
};

struct FMtoUPendingPoseGroup
{
    uint64 SessionId = 0;
    FMtoUPosePacket Packet;
    TArray<uint8> Payload;
    uint64 PrecedingControlOrder = 0;
};

struct FMtoUMeshPoseBinding
{
    TWeakObjectPtr<USkeletalMesh> Mesh;
    int32 LOD = INDEX_NONE;
    TArray<FBoneIndexType> MeshBones;
    TArray<int32> CompositionBones;
    TArray<FTransform> RefLocals;
    TArray<FName> CurveNames;
    TArray<int32> CompositionCurves;

    EMtoUPoseApplyResult BuildBoneProjection(const FReferenceSkeleton& Skeleton,
        const TMap<FName, int32>& CompositionBoneByName, TConstArrayView<int32> CompositionParents, FString& OutReason);
    void ProjectBones(TConstArrayView<FTransform> CompositionLocals, TArray<FTransform>& OutLocals) const;
};

/** A member of the negotiated set, with its own source and display mappings. */
struct FMtoUSessionObject
{
    FString ObjectId;
    FString Workflow;
    TWeakObjectPtr<AMtoULiveLinkActor> Actor;
    // The object was negotiated through an explicit pairing, not as the one
    // placed actor of the single-character workflow.
    bool bPairedAtNegotiation = false;
    EMtoUConnectionState NegotiatedState = EMtoUConnectionState::Connected;
    FMtoUDiagnosticRecord NegotiationWarning;
    int32 ExpectedBoneCount = 0;
    int32 ExpectedCurveCount = 0;
    int32 NegotiatedRevision = 0;
    FMtoUSourcePoseBinding SourceBinding;
    FMtoUTargetPoseBinding CompositionBinding;
    TOptional<FMatrix> StructuralRootCorrection;
    TMap<FName, int32> CompositionBoneByName;
    TArray<int32> SourceBoneByComposition;
    TArray<FName> AcceptedCurveNames;
    TArray<FMtoUMeshPoseBinding> MeshBindings;
};

struct FMtoUPendingInit
{
    uint64 SessionId = 0;
    FMtoUInitMessage Message;
};

using FMtoUPendingFrame = FMtoUPendingPoseGroup;

class MTOULIVELINK_API FMtoULiveLinkSource final : public FRunnable,
                                  public TSharedFromThis<FMtoULiveLinkSource>
{
public:
    explicit FMtoULiveLinkSource(uint16 InPort = 54321);
    virtual ~FMtoULiveLinkSource() override;

    void Update();
    FText GetSourceStatus() const;

    virtual uint32 Run() override;
    virtual void Stop() override;

    bool StartListener();
    void StopListener();
    /**
     * A Binding actor asks the connection to end (see
     * `MtoURequestStreamingSessionEnd`); Game Thread only.
     */
    void RequestStreamingSessionEnd(const AMtoULiveLinkActor& Requester,
        EMtoUSessionEndReason Reason = EMtoUSessionEndReason::InputChanged);
    void NotifyCharacterSpaceChanged(const AMtoULiveLinkActor& Actor);
    EMtoUCharacterSpace GetDisplayedCharacterSpace(const AMtoULiveLinkActor& Actor) const;
    FMtoUCachePlaybackView GetActorCachePlaybackView(const AMtoULiveLinkActor& Actor) const;
    bool StartActorCachedPlayback(const AMtoULiveLinkActor& Actor);
    bool StopActorCachedPlayback(const AMtoULiveLinkActor& Actor);
    bool PauseActorCachedPlayback(const AMtoULiveLinkActor& Actor);
    bool ResumeActorCachedPlayback(const AMtoULiveLinkActor& Actor);
    bool SeekActorCachedPlayback(const AMtoULiveLinkActor& Actor, int32 SourceFrame);
    bool SetActorCachedLoop(const AMtoULiveLinkActor& Actor, bool bEnabled);
    // Admission intake gauge used by automation to prove a stalled Game Thread
    // cannot grow queued parsed-cache ownership beyond the frozen budget.
    int32 GetQueuedCacheFrameCount() const;

    /** The one linkage boundary this source owns; Game Thread only. */
    FMtoULinkageSession& GetLinkageSession() { return LinkageSession; }
    /** Peak undelivered linkage control messages in each direction. */
    void GetControlQueuePeaks(int32& OutOutgoing, int32& OutIncoming) const
    {
        OutOutgoing = OutgoingControlPeak.Load();
        OutIncoming = IncomingControlPeak.Load();
    }
    void ResetControlQueuePeaks()
    {
        OutgoingControlPeak.Store(QueuedOutgoingControls.Load());
        IncomingControlPeak.Store(CacheCommands.GetPendingControlCount());
    }
    const FMtoULinkageSession& GetLinkageSession() const { return LinkageSession; }
    /**
     * Who drives time on this connection, merged from the cache session and
     * the linkage session; Game Thread only.
     */
    FMtoUTimeControlView GetTimeControlView() const;
    FMtoUPanelSessionView GetPanelSessionView() const;
    TOptional<FMtoURealtimeMetrics> GetRealtimeMetrics(const AMtoULiveLinkActor& Actor) const;
    TOptional<FMtoURealtimeMetrics> GetSessionRealtimeMetrics() const;
    bool RequestEndPreview(FString& OutError, FString& OutErrorCode);
    void RecordLinkageRefusal(const FString& Code, const FString& Error);
    // Editor entry processes received controls before validating the request.
    bool RequestLinkageEnter(int32 ModeRevision, FString& OutError);
    // The same entry, with the refusal's wire code (such as CACHE_NOT_CLEARED).
    bool RequestLinkageEnter(int32 ModeRevision, FString& OutError, FString& OutCode);
    bool RequestLinkageLeave(const FString& Target, int32 ModeRevision, FString& OutError, FString& OutCode);
    /**
     * The actor the connected session streams one object into, or null when
     * the session did not negotiate that object. Takeover and publishing use
     * this one identity.
     */
    AMtoULiveLinkActor* FindNegotiatedActorOnGameThread(const FString& ObjectId) const;
    /**
     * A pairing changed: when it replaced or dropped a target of the connected
     * set, the connection ends, as any other change of the set does.
     */
    void NotePairingChangedOnGameThread();

#if WITH_DEV_AUTOMATION_TESTS
    // Automation gauges for the linkage state: undelivered control messages
    // in each direction and the shape of the current view. Production never
    // reads them; they exist so the behaviour tests need no wider
    // production-type exports.
    int32 GetQueuedControlMessageCount() const;
    // Maya exits the worker staged that the game thread has not yet
    // reflected in the mirror; never negative.
    int32 GetPendingLeaveCount() const;
#endif

#if WITH_DEV_AUTOMATION_TESTS
    // Automation-only gauges for the explicit-refresh critical window
    // (Issue #39): fully published queued cache commands and the transient cache
    // state, read without disturbing the session. Production never calls
    // these; they exist so the Editor integration test needs no wider
    // production-type exports.
    int32 GetPendingCacheCommandCount() const;
    // Coordinate a complete mixed-control batch without advancing Update.
    uint64 GetReceivedTimeControlOrder() const { return PublishedTimeControlOrder.Load(); }
    EMtoUCacheState GetCacheSessionState() const;
    const FMtoUAppliedDisplayGroup* GetLastDisplayedSampleForTest(const FString& ObjectId) const;
#endif

private:
#if WITH_DEV_AUTOMATION_TESTS
    friend class FMtoUSessionIsolationTestAccess;
    friend class FMtoUControlBudgetTestAccess;
    friend class FMtoUSessionEndTestAccess;
    friend class FMtoURestartTestAccess;
    friend class FMtoUPanelStateTestAccess;
    // Editor integration coverage for explicit refresh during a session.
    friend class FMtoURefreshEndsSessionTestAccess;
#endif
    // Negotiates one object of the set; false when it refused the object and
    // the connection ends.
    bool HandleInitOnGameThread(FMtoUInitMessage&& Message);
    void TickCacheOnGameThread();
    void HandleCacheCommandOnGameThread(const FMtoUCacheCommand& Command);
    // Merges one completely published receive prefix of the two bounded queues.
    // Returns consumed leave messages, counted until Update mirrors their result.
    int32 DrainTimeControlsOnGameThread();
    // Linkage intake and pump. The greeting is answered before any object is
    // negotiated; control messages and staged groups are applied on the game
    // thread and only then reported back to Maya.
    void DrainLinkageHellosOnGameThread();
    void HandleLinkageControlOnGameThread(const FMtoUPendingLinkageControl& Control);
    void TickDisplayOnGameThread();
    void CommitLinkageGroupOnGameThread();
    void QueueLatestRealtimeOnGameThread();
    bool ApplyCachePoseOnGameThread(TConstArrayView<uint8> Payload);
    bool DecodePoseOnGameThread(TConstArrayView<uint8> Payload, const FMtoUPosePacket& Packet,
        FMtoUDecodedPose& OutPose);
    EMtoUPoseApplyResult PrepareDisplayPoses(const FMtoUPosePacket& Packet, const FMtoUDecodedPose& Decoded,
        TConstArrayView<FMtoUDisplayTarget> Targets, TArray<FMtoUDisplayPose>& OutPoses,
        TArray<FMtoUAppliedComponent>* OutEvidence, FString& OutReason);
    bool AdmitPoseOnGameThread(const FMtoUPosePacket& Packet);
    void RejectPoseOnGameThread(const FMtoUPosePacket& Packet, const FMtoUPoseRejection& Rejection);
    FMtoUDisplayGroup MakeDisplayGroup(const FMtoUPosePacket& Packet);
    TArray<FMtoUDisplayObject> GetDisplayObjects() const;
    void RemoveSecondaryObjectOnGameThread(const FString& ObjectId, int32 SetRevision);
    void SendLinkageControlPacketOnGameThread(TArray<uint8> Packet, bool bControl);
    // The two control budgets are shared between the worker and the game
    // thread, so every change is one atomic step. A slot is taken before its
    // message becomes visible to the consumer and returned exactly once by
    // the consumer that takes the message, whether it acts on it or drops it;
    // the count then never dips below the messages still queued.
    //
    // Reply direction (game thread produces, worker consumes). Takes a slot
    // unless the frozen control queue is full.
    bool TryAdmitOutgoingControl();
    // Takes a slot beyond the limit: the refusal that ends a connection that
    // overflowed needs a slot of its own to be delivered.
    void AdmitOutgoingControl();
    void ReleaseOutgoingControl();
    // Intake direction (worker produces, game thread consumes). The worker is
    // the only producer, so a check made before the slot is taken can only
    // become more permissive: the consumer never adds.
    bool TryAdmitLinkageControl();
    void ReleaseLinkageControl();
    // The one place a streaming session ends on the Game Thread, whatever
    // ended it: the worker's disconnect, a requested end, a failed restore, the
    // source being removed (`bListenerStopped`) or the editor closing. A
    // session id can be held by only some owners (the greeting phase only by
    // the linkage session), so each owner clears what it holds; when neither
    // holds the id, nothing happens. The intake queues are never emptied here:
    // their drains drop what belongs to an ended session and return its
    // budget, which keeps a newer connection's greeting.
    void EndStreamingSessionOnGameThread(uint64 SessionId, bool bListenerStopped = false);
    // The end request for one worker session: the target the worker closes and
    // every later message, init and frame of it is refused. A session the
    // worker no longer holds is left alone.
    bool RequestSessionEndOnGameThread(uint64 SessionId,
        EMtoUSessionEndReason Reason = EMtoUSessionEndReason::Failure,
        const FString& FailureDetail = FString());
    // Returns true when the operation handled the request or the requester is
    // outside its protected subjects. An admitted stream can negotiate again.
    bool HandleProtectedRestartEndRequest(EMtoUSessionEndReason Reason, bool bPinnedParticipant);
    void ApplySessionEndLocked(uint64 SessionId, EMtoUSessionEndReason Reason,
        const FString& FailureDetail = FString());
    void TickRestartOnGameThread();
    bool IsRestartBlocked(uint64 SessionId);
    void StopRestart(const FString& Code, const FString& Detail);
    bool ExpireRestartLocked();
    bool ValidateSubjectsOnGameThread() const;
    bool CaptureSubjectsOnGameThread(FMtoUDiagnosticRecord& OutReason);
    void ReflectRestartOnGameThread();
    void ReleaseSessionObjectOnGameThread(
        FMtoUSessionObject& Object, EMtoUConnectionState ActorState,
        const FMtoUDiagnosticRecord& EndReason = FMtoUDiagnosticRecord());
    bool IsSessionActiveOnGameThread(uint64 SessionId) const;
    void ApplyCacheTransitionOnGameThread(uint64 SessionId, const FMtoUCacheTransition& Transition,
        bool bLocalSeek = false);
    void EnqueueControlReplyOnGameThread(uint64 SessionId, TArray<uint8> Packet);
    void EnqueueErrorOnGameThread(
        const FString& Code,
        const FString& Message,
        const FString& Details = FString());
    bool IsCurrentSession(uint64 SessionId) const;
    bool OwnsActorCache(const AMtoULiveLinkActor& Actor) const;
    // True only while the session still owns GameThread publication: the
    // worker still considers it current and no end has been requested for it
    // since negotiation. An end request records the session before the
    // display is replaced, so old queued frames and cached commands fail this
    // gate synchronously without waiting for the worker to close.
    bool IsSessionPublishableOnGameThread(uint64 SessionId) const;
    void SetStatus(const FString& InStatus);
    void SetListenerState(EMtoUListenerState State, uint16 Port, const FString& Error = FString());
    void BeginPanelSession(uint64 SessionId, bool bReconnecting);
    void NotePanelMayaVersion(uint64 SessionId, const FString& Version);
    void SetPanelNegotiationPhase(uint64 SessionId, EMtoUSessionPhase Phase);
    void NotePanelConnected(uint64 SessionId, const FMtoUDiagnosticRecord& Warning);
    void NotePanelObjectsChanged(uint64 SessionId);
    void RecordDiagnostic(const FMtoUDiagnosticRecord& Record, bool bRejectedSecondary = false);
    void RecordCacheSeekDiagnostic(const FMtoUDiagnosticRecord& Record);
    void ClearCacheSeekDiagnostic(uint64 SessionId);
    void RecordSessionEnd(const FMtoUDiagnosticRecord& Record, bool bExplicit = true);
    FMtoUDiagnosticRecord GetSessionEndReason(uint64 SessionId) const;

    struct FProtectedSubject
    {
        FString ObjectId;
        TWeakObjectPtr<AMtoULiveLinkActor> Actor;
        TWeakObjectPtr<UMtoULiveLinkBinding> Binding;
        TWeakObjectPtr<UWorld> World;
        FString PairingGeneration;
        FString InstanceId;
    };
    TArray<FProtectedSubject> ProtectedSubjects;
    uint64 GreetedSession = 0;
    FString MayaSubjectId;
    const FString SourceInstanceId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
    // Acquire before PendingMutex when changing worker and operation identity together.
    mutable FCriticalSection RestartMutex;
    FMtoURestartOperation Restart;
    bool bRestartStatusDirty = false;
#if WITH_DEV_AUTOMATION_TESTS
    TAtomic<double> RestartTestClock{-1.0};
    TAtomic<int32> RestartTestSendBuffer{0};
    TAtomic<bool> bRestartTestHoldHelloReply{false};
    TAtomic<int32> RestartTestHeldHelloPolls{0};
    TAtomic<bool> bRestartTestHoldPermit{false};
    TAtomic<int32> RestartTestHandledMessages{0};
    TFunction<void(uint64)> RestartTestAfterEndTargetSample;
#endif
    double RestartNow() const
    {
#if WITH_DEV_AUTOMATION_TESTS
        const double Override = RestartTestClock.Load();
        if (Override >= 0) { return Override; }
#endif
        return FPlatformTime::Seconds();
    }
    const uint16 ConfiguredPort;
    TAtomic<bool> bStopRequested{false};
    TAtomic<bool> bSourceValid{true};
    TUniquePtr<FRunnableThread> Thread;
    uint64 SessionCounter = 0; // Worker only, including across listener restarts.

    // Leaf lock: never take RestartMutex or PendingMutex while holding it.
    mutable FCriticalSection DiagnosticMutex;
    EMtoUListenerState ListenerState = EMtoUListenerState::Starting;
    uint16 BoundPort = 0;
    FString ListenerErrorCode;
    FString ListenerRawError;
    EMtoUSessionPhase PanelPhase = EMtoUSessionPhase::Idle;
    FString MayaPluginVersion;
    bool bEverConnected = false;
    uint64 DiagnosticRevision = 0;
    uint64 LatestSessionId = 0; // Only attempts that own the primary socket.
    FMtoUDiagnosticRecord LastDiagnostic;
    FMtoUDiagnosticRecord CacheSeekDiagnostic;
    FMtoUDiagnosticRecord LastConnectionRefusal;
    FMtoUDiagnosticRecord LastEndReason;
    uint64 LastEndReasonSessionId = 0;
    bool bLastEndReasonExplicit = false;

    mutable FCriticalSection StatusMutex;
    FString Status;

    mutable FCriticalSection PendingMutex;
    uint64 CurrentWorkerSession = 0;
    // The set's inits in arrival order; the game thread negotiates each.
    TArray<FMtoUPendingInit> PendingInits;
    TOptional<FMtoUPendingFrame> PendingFrame;
    FMtoURealtimeTiming RealtimeParseTiming; // Worker-owned, under PendingMutex.
    TQueue<uint64, EQueueMode::Spsc> DisconnectedSessions;
    TQueue<FMtoUOutgoing, EQueueMode::Spsc> OutgoingReplies;
    // An optional snapshot may be replaced. The worker drains controls first.
    TOptional<FMtoUOutgoing> PendingRealtimeMetrics; // Under PendingMutex.
    // Linkage intake: the greeting, the control messages and the staged pose
    // groups the worker parsed. The game thread drains every one of them, so
    // the editor hooks and the published pose stay on one thread.
    TQueue<FMtoUPendingHello, EQueueMode::Spsc> PendingHellos;
    TQueue<FMtoUPendingLinkageControl, EQueueMode::Spsc> PendingLinkageControls;
    TQueue<FMtoUPendingPoseGroup, EQueueMode::Spsc> PendingPoseGroups;
    TAtomic<int32> QueuedLinkagePoses{0};
    // Undelivered linkage control messages in the intake direction; a peer
    // that never lets the game thread drain is refused instead of backlogged.
    // Undelivered control messages in the reply direction, returned by the
    // worker as it takes each reply: sent, or dropped because its session
    // ended.
    TAtomic<int32> QueuedOutgoingControls{0};
    // Peaks of both control queues for the scheduling measurement.
    TAtomic<int32> OutgoingControlPeak{0};
    TAtomic<int32> IncomingControlPeak{0};
    // Game-thread mirror of the linkage mode the worker reads to refuse work
    // that contradicts the current time authority.
    TAtomic<bool> bWorkerLinkageActive{false};
    // True while an Unreal-started transition waits for Maya to confirm: the
    // live frames Maya sent before it saw the transition are still arriving.
    TAtomic<bool> bWorkerLinkageAwaitingPeer{false};
    // Maya's leave_linkage messages the worker staged that the game thread has
    // not yet reflected in the mirror: Maya resumes live frames right behind
    // its exit, and those frames are dropped, not refused, until it applies.
    TAtomic<int32> WorkerLinkageLeavesPending{0};
    FMtoUCacheCommandQueue CacheCommands;
    // One producer across both queues; publish only AFTER a complete enqueue.
    // The game thread never consumes beyond the published prefix. Sequence
    // gaps from cancelled uploads/sessions do not change the remaining order.
    uint64 NextTimeControlOrder = 0;
    TAtomic<uint64> PublishedTimeControlOrder{0};
    uint64 DrainedTimeControlOrder = 0;
    // Editor entry can consume leaves before Update refreshes the worker mirror.
    int32 LeavesTakenBeforeUpdate = 0;

    FTSTicker::FDelegateHandle ControlTicker;
    FMtoUPoseDisplay PoseDisplay;
    uint64 DisplayEpoch = 0;
    uint64 DisplayGeneration = 0;
    uint64 GameThreadSession = 0;
    bool bRealtimeDisplayAllowed = false;
    TOptional<FMtoUPendingPoseGroup> HeldLinkagePose;
    TOptional<int32> PendingCacheSeek;
    FMtoUHelloMessage NegotiatedHello;
    int32 RejectedCacheUploadId = 0;

    FMtoURealtimeTiming RealtimeRetargetTiming;
    FMtoURealtimeTiming RealtimeApplyTiming;
    TRingBuffer<double> RecentApplications;
    TRingBuffer<double> RecentEditorFrames;
    uint64 EditorFrames = 0;
    uint64 LastEditorFrame = 0;

    uint64 RealtimeMetricsSession = 0;
    double NextRealtimeMetricsSeconds = 0.0;
    int32 RealtimeMetricsModeRevision = 0;
    bool bHaveRealtimeApplySample = false;

    void ClearRealtimeApplications(TOptional<uint64> KeepFromOrder = {});
    void ClearRealtimePeerMetrics();
    void UpdateRealtimePeerMetrics(double Now);
    // The worker session an end request closed, until the worker's disconnect
    // reaches EndStreamingSessionOnGameThread. Later messages, inits and
    // frames of it fail closed even before the worker closes the socket.
    // Worker session ids only grow, so an older id is excluded by
    // IsCurrentSession and one field is enough.
    uint64 EndedSession = 0;
    // Identity of the negotiated session: the declared object set, its
    // revision and the common space both adapters must match.
    TArray<FString> SetObjects;
    int32 NegotiatedSetRevision = 0;
    // Shared deadline for optional import evidence across both init objects.
    double StructuralRootEvidenceDeadline = 0.0;
    // The objects negotiated so far, primary first; streaming starts once it
    // holds every object of SetObjects.
    TArray<FMtoUSessionObject> SessionObjects;
    TArray<TWeakObjectPtr<AMtoULiveLinkActor>> ParticipatingActors;
    // Game-thread-only transient cache owner scoped to GameThreadSession.
    FMtoUCacheSession CacheSession;

    // Game-thread-only linkage owner: pairing, mode transitions, the
    // desired/issued/applied target triple and the staged pose groups. The
    // worker never touches it; it queues parsed messages for Update().
    FMtoULinkageSession LinkageSession;
};
