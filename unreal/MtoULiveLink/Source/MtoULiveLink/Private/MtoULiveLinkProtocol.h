// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "Misc/Optional.h"
#include "MtoUPoseMath.h"
#include "MtoUCharacterSpace.h"
#include "MtoUConnectionNegotiator.h"
#include "MtoUSequenceFollow.h"

struct FMtoUWeightedBoneReference;
struct FMtoUStructuralRootImportEvidence;

/**
 * The wire protocol version. A hand-written test message names it through
 * this macro, so a version change needs no edit in the tests.
 */
#define MTOU_PROTOCOL_VERSION 12
#define MTOU_PROTOCOL_VERSION_FIELD_TEXT_(Number) #Number
#define MTOU_PROTOCOL_VERSION_FIELD_TEXT(Number) MTOU_PROTOCOL_VERSION_FIELD_TEXT_(Number)
/** `"version":<current>` as a string literal, for building a JSON message. */
#define MTOU_PROTOCOL_VERSION_FIELD "\"version\":" MTOU_PROTOCOL_VERSION_FIELD_TEXT(MTOU_PROTOCOL_VERSION)
#define MTOU_POSE_CONTRACT_FIELD "\"pose_contract\":\"world_matrix_v1\""
#define MTOU_SPACE_CONTRACT_FIELD "\"space_contract\":\"character_space_v1\""

/** The primary actor's character placement declaration, fixed for one session. */
struct FMtoUCharacterSpace
{
    EMtoUCharacterSpace Mode = EMtoUCharacterSpace::LevelWorld;
    int32 Revision = 1;
    FTransform Anchor = FTransform::Identity;
};

struct FMtoUInitMessage
{
    TArray<FMtoUDescriptionBone> Bones;
    TArray<FMtoURawBind> SourceBind;
    TArray<FName> Curves;
    FString Workflow;
    bool bBlendshapesEnabled = false;
    // Authoritative character snapshot revision established by Maya during
    // connection negotiation; echoed in the ready outcome.
    int32 Revision = 0;
    // The Maya object and the set and space revisions shared by both hosts.
    FString ObjectId;
    int32 SetRevision = 0;
    int32 SpaceRevision = 0;
    // The ordered object ids of the set this connection negotiates,
    // primary first; every init of the set repeats the same list.
    TArray<FString> SetObjects;
    // The protocol version the message declares. It is set before the version
    // check, so a refused message still names it for the log.
    int32 Version = 0;
};

/** The stable object ids of a set: the primary character and the second object. */
struct FMtoUObjectIds
{
    static constexpr TCHAR Character[] = TEXT("character");
    static constexpr TCHAR Secondary[] = TEXT("secondary");
};

/** Connection greeting: version, scene units and declared capabilities. */
struct FMtoUHelloMessage
{
    int32 Version = 0;
    FString Host;
    FString MayaVersion;
    // Required opaque Maya scene/character subject; never a DAG path.
    FString MayaSubjectId;
    // Present only for one permitted automatic connection attempt.
    FString RestartToken;
    // The release of the Maya component, when it names one. It only helps to
    // name both releases when a protocol version is refused; empty when the
    // greeting carries none.
    FString PluginVersion;
    FString LinearUnit;
    double UnitScaleCm = 0.0;
    double Fps = 0.0;
    bool bSequenceFollow = false;
    bool bCache = false;
    bool bModel = false;
    bool bRealtimeMetrics = false;
};

/** Coordination shape only: the Source owns session/phase/token admission. */
struct FMtoURestartMessage
{
    int32 SessionId = 0;
    int32 SourceRevision = 0;
    FString Reason;
    FString Code;
    FString Detail;
    FString State;
    FString RestartToken;
};

/** One of the three optional controls sent by Maya to a Ready session. */
struct FMtoUSequenceMessage
{
    enum class EKind : uint8 { Control, CameraReference, CameraRequest, CacheSupport, CacheCheck, CacheAccept, CacheCancel };
    EKind Kind = EKind::Control;
    int32 SessionId = 0;
    int32 SelectionRevision = 0;
    int32 ModeRevision = 0;
    bool bEnabled = false;
    double SceneFps = 0.0;
    FMtoUCameraReference Reference;
    int32 RequestId = 0;
    int32 IntentId = 0;
    int32 SetRevision = 0;
    int32 UploadId = 0;
    int32 PlayId = 0;
    FString SequencePath;

    bool MatchesSwitch(const FMtoUSequenceMessage& Other) const
    {
        return SessionId == Other.SessionId && SetRevision == Other.SetRevision
            && SelectionRevision == Other.SelectionRevision && ModeRevision == Other.ModeRevision
            && UploadId == Other.UploadId && PlayId == Other.PlayId && IntentId == Other.IntentId
            && RequestId == Other.RequestId && SceneFps == Other.SceneFps;
    }
};

/** Maya removes the second object; SetRevision names the new set. */
struct FMtoURemoveObjectMessage
{
    int32 SessionId = 0;
    FString ObjectId;
    int32 SetRevision = 0;
    FString Detail;

    bool Validate(int32 CurrentSession, int32 CurrentRevision, const TArray<FString>& Objects,
        FString& OutCode, FString& OutError) const;
};

/** One explicitly paired target the greeting names. */
struct FMtoUHelloTarget
{
    FString ObjectId;
    FString Kind;
    FString BindingPath;
    FString Generation;
};

struct FMtoUWorkflows
{
    static constexpr TCHAR Animation[] = TEXT("animation");
    static constexpr TCHAR Model[] = TEXT("model");
    static bool IsValid(const FString& Workflow)
    {
        return Workflow == Animation || Workflow == Model;
    }
};

struct FMtoUCacheBeginMessage
{
    int32 UploadId = 0;
    int32 Revision = 0;
    double Fps = 0.0;
    int32 StartFrame = 0;
    int32 EndFrame = 0;
    int32 FrameCount = 0;
    int64 PayloadSize = 0;
};

enum class EMtoUDecodeResult
{
    NeedMore,
    Message,
    Error,
};

class FMtoUFrameDecoder
{
public:
    void Append(const uint8* Data, int32 Num);
    EMtoUDecodeResult Pop(TArray<uint8>& OutPayload, FString& OutError);
    bool HasBufferedBytes() const { return !Buffer.IsEmpty(); }

private:
    TArray<uint8> Buffer;
};

class FMtoUProtocol
{
public:
    static constexpr int32 Version = MTOU_PROTOCOL_VERSION;
    // A set holds the primary character and at most one independent object.
    static constexpr int32 MaxSetObjects = 2;
    // Transient Unreal cache limits, recalibrated with the first real-project
    // capture (320 frames at 30 fps exceeded the original 64 MiB estimate) and
    // aligned with Maya's 1 GiB large-cache confirmation gate. These are the
    // frozen wire values; the single source of truth is the `limits` block of
    // protocol/conformance.json, and both host adapters assert their
    // constants against the corpus. Encoded bytes are metered from the framing
    // boundary; parsed transient memory is preflighted from the negotiated
    // transform and curve counts before any allocation.
    static constexpr int64 MaxCachePayloadBytes = 1024ll * 1024ll * 1024ll;
    static constexpr int64 MaxCacheParsedMemoryBytes = 1536ll * 1024ll * 1024ll;
    static constexpr int32 MaxCacheFrameCount = 20000;
    static constexpr double MinCacheFps = 1.0;
    static constexpr double MaxCacheFps = 60.0;
    // Frozen per-message framing ceiling enforced at the length header by the
    // decoder before any JSON parse or allocation; oversized messages close
    // the connection. Pinned by limits.max_message_bytes in the corpus.
    static constexpr int64 MaxMessageBytes = 32ll * 1024ll * 1024ll;
    // Undelivered control messages per direction; overflow is an error instead
    // of an unbounded backlog.
    static constexpr int32 MaxControlQueue = 16;
    // Bounded admission budget for parsed cache frames queued between the
    // network worker and the Game Thread. A stalled Game Thread can never
    // grow queued parsed-frame ownership beyond these limits; the producer
    // waits (interruptibly) and the sender sees TCP backpressure instead.
    static constexpr int64 MaxQueuedCacheFrames = 512;
    static constexpr int64 MaxQueuedCacheBytes = 64ll * 1024ll * 1024ll;

    /**
     * The release of this plugin as the engine loaded its descriptor
     * (`VersionName`). The module sets it once on the game thread, before the
     * source's listener thread exists; every reader afterwards, the network
     * worker included, only reads it. Empty when the descriptor is not
     * available, and then no message names a release.
     */
    static void SetPluginVersionName(const FString& InPluginVersionName);
    static const FString& PluginVersionName();

    static bool ParseInit(
        const TArray<uint8>& Payload,
        FMtoUInitMessage& OutMessage,
        FString& OutError,
        FString* OutErrorCode = nullptr);
    // The connection greeting. A differing version is refused with
    // PROTOCOL_VERSION_MISMATCH before any target is touched,
    // because the greeting is the first message of a connection. The check
    // comes first: the optional `plugin_version` is validated only for
    // a greeting of this version, and read (when it is a string) only to name
    // the release in the log of a refused one.
    static bool ParseHello(
        const TArray<uint8>& Payload,
        FMtoUHelloMessage& OutMessage,
        FString& OutError,
        FString* OutErrorCode = nullptr);
    // Coordination fields are mandatory and exact; these parsers grant no
    // permit. The caller matches the old session, phase and operation deadline.
    static bool ParseRestartRequest(const TArray<uint8>& Payload,
        FMtoURestartMessage& OutMessage, FString& OutError, FString* OutErrorCode = nullptr);
    static bool ParseRestartPrepared(const TArray<uint8>& Payload,
        FMtoURestartMessage& OutMessage, FString& OutError, FString* OutErrorCode = nullptr);
    static bool ParseRestartCancel(const TArray<uint8>& Payload,
        FMtoURestartMessage& OutMessage, FString& OutError, FString* OutErrorCode = nullptr);
    static bool ParseRestartState(const TArray<uint8>& Payload,
        FMtoURestartMessage& OutMessage, FString& OutError, FString* OutErrorCode = nullptr);
    static bool IsRestartStopCode(const FString& Code);
    // Empty return for invalid state/code/token combinations. permitted alone
    // carries a non-empty token; ending/permitted use an empty code.
    static TArray<uint8> EncodeRestartState(int32 SessionId, const FString& State,
        const FString& Code, const FString& Detail, const FString& RestartToken = FString());
    static bool IsSequenceMessageType(const FString& Type);
    static bool ParseSequenceMessage(const TArray<uint8>& Payload, const FString& Type,
        FMtoUSequenceMessage& OutMessage, FString& OutError);
    static bool ParseRemoveObject(
        const TArray<uint8>& Payload,
        FMtoURemoveObjectMessage& OutMessage,
        FString& OutError,
        FString* OutErrorCode = nullptr);
    static bool PeekType(const TArray<uint8>& Payload, FString& OutType, FString& OutError);
    /**
     * True for a `type` Maya may send to Unreal. Any other type, a retired one
     * included, is refused with INVALID_MESSAGE and the connection closes,
     * whatever state the connection is in.
     */
    static bool IsDefinedMessageType(const FString& Type);
    static bool ReadCacheFollowNotice(const TArray<uint8>& Payload, FMtoUSequenceMessage& Out);
    static TArray<uint8> EncodeCacheFollowNotice(const TCHAR* Event, const FMtoUSequenceMessage& Message,
        const FString& Code = {}, const FString& Error = {});
    static bool ParseExtension(const TArray<uint8>& Payload, FString& OutCapability, FString& OutError);
    static bool ParseCapabilityDiagnostic(const TArray<uint8>& Payload,
        FString& OutMessage, FString& OutDetails, FString& OutError);
    /** The diagnostic for a `type` that is not defined. */
    static bool ValidateOptionalControlShape(const TArray<uint8>& Payload,
        const FString& Type, FString& OutError);
    static FString UndefinedTypeError(const FString& Type);
    static bool ParseCacheEnter(const TArray<uint8>& Payload, FString& OutError);
    static bool ParseCacheBegin(
        const TArray<uint8>& Payload,
        FMtoUCacheBeginMessage& OutMessage,
        FString& OutError,
        FString& OutErrorCode);
    static bool ParseCacheEnd(const TArray<uint8>& Payload, FString& OutError);
    static bool ParseCacheClear(const TArray<uint8>& Payload, int32& OutClearId, FString& OutError);
    static TArray<uint8> EncodeReady(
        const TArray<FName>& MissingInUnreal,
        const TArray<FName>& MissingInMaya,
        const TArray<FString>& BoneNameRemaps,
        const FString& Workflow,
        int32 TargetMorphCount,
        int32 AcceptedMorphCount,
        int32 NegotiatedRevision,
        int32 SessionId,
        const FString& ObjectId,
        int32 SetRevision,
        int32 SpaceRevision,
        const FString& TargetInstanceId);
    // Answer to the greeting: the session identity, the declared capabilities,
    // the explicitly selected target (empty until the user pairs) and the
    // common space each sample must match.
    static TArray<uint8> EncodeHelloAck(
        int32 SessionId,
        bool bSequenceFollow,
        bool bCache,
        bool bModel,
        const TArray<FMtoUHelloTarget>& Targets,
        const FMtoUCharacterSpace& CharacterSpace,
        const FString& SourceInstanceId = FString(),
        bool bRealtimeMetrics = false);
    static TArray<uint8> EncodeRealtimeMetrics(
        int32 SessionId, int32 SetRevision, int32 EditorFPS, TOptional<double> ApplyMs);
    /** Unreal removed the second object and confirms the new set revision. */
    static TArray<uint8> EncodeObjectRemoved(
        int32 SessionId,
        const FString& ObjectId,
        int32 SetRevision,
        const FString& Detail);
    static TArray<uint8> EncodeSequencePrompt(int32 SessionId, int32 SelectionRevision, int32 ModeRevision);
    static TArray<uint8> EncodeSequenceState(int32 SessionId, int32 ModeRevision,
        bool bEnabled, const FString& Code, const FString& Message);
    static TArray<uint8> EncodeSequenceScene(int32 SessionId, int32 SelectionRevision,
        const FMtoUSequenceScene& Scene);
    static TArray<uint8> EncodeCameraPackage(const FMtoUSequenceMessage& Request,
        const FString& Manifest, const FString& Code, const FString& Message);
    static TArray<uint8> EncodeCacheReady(int32 UploadId, int32 NegotiatedRevision, int32 FrameCount);
    static TArray<uint8> EncodeCachePlaying(int32 UploadId, int32 PlayId, bool bLoopEnabled);
    static TArray<uint8> EncodeCacheProgress(int32 PlayId, int32 AppliedFrames);
    // Paused and resumed carry no source frame while the attempt has not
    // applied a pose yet; INDEX_NONE omits the field instead of inventing one.
    static TArray<uint8> EncodeCachePaused(int32 PlayId, int32 AppliedFrames, TOptional<int32> SourceFrame);
    static TArray<uint8> EncodeCacheResumed(int32 PlayId, int32 AppliedFrames, TOptional<int32> SourceFrame);
    static TArray<uint8> EncodeCacheSeeked(int32 PlayId, int32 SourceFrame, int32 AppliedFrames);
    static TArray<uint8> EncodeCacheLooped(int32 PlayId, int32 Round, int32 SourceFrame);
    static TArray<uint8> EncodeCacheLoopChanged(int32 PlayId, bool bLoopEnabled);
    // Only a whole-cache segment may claim ScopeCache: a seek or a loop round
    // completes a segment and never the attempt's single sequential replay.
    static TArray<uint8> EncodeCacheComplete(
        int32 PlayId,
        int32 AppliedFrameCount,
        double ElapsedSeconds,
        bool bWholeCacheScope,
        int32 StartFrame,
        int32 EndFrame);
    static TArray<uint8> EncodeCacheStopped(int32 PlayId);
    // Cleared echoes the owning identity of the cache ownership that was
    // dropped so Maya can discard late outcomes from older operations.
    static TArray<uint8> EncodeCacheCleared(int32 UploadId, int32 PlayId, int32 ClearId);
    /**
     * PROTOCOL_VERSION_MISMATCH also names this side's release: its
     * `protocol_version`, and its `plugin_version` when the plugin's version is
     * known (see PluginVersionName).
     */
    static TArray<uint8> EncodeError(
        const FString& Code,
        const FString& Message,
        const FString& Details = FString(),
        int32 UploadId = INDEX_NONE,
        int32 PlayId = INDEX_NONE);
};
