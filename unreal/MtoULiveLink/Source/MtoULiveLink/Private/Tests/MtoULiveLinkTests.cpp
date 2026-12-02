// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkBinding.h"
#include "MtoUCacheCommandQueue.h"
#include "MtoUConnectionNegotiator.h"
#include "MtoUCharacterComposition.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "MtoULiveLinkProtocol.h"
#include "MtoULiveLinkSource.h"
#include "MtoULiveLinkTestAnimInstance.h"
#include "MtoULinkage.h"
#include "MtoULinkageSession.h"
#include "MtoUPanelState.h"

#include "Animation/MorphTarget.h"
#include "Animation/Skeleton.h"
#include "Async/Async.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Features/IModularFeatures.h"
#include "HAL/PlatformProcess.h"
#include "HAL/ThreadSafeCounter.h"
#include "ILiveLinkClient.h"
#include "IPAddress.h"
#include "Interfaces/IPluginManager.h"
#include "LiveLinkInstance.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/OutputDevice.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "ReferenceSkeleton.h"
#include "Roles/LiveLinkAnimationRole.h"
#include "Roles/LiveLinkAnimationTypes.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "Tests/EnsureScope.h"
#include "UObject/GarbageCollection.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UObjectThreadContext.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

#if WITH_EDITOR
#include "Editor.h"
#include "LevelEditorViewport.h"
#include "Editor/Transactor.h"
#endif

namespace
{
FThreadSafeCounter GMtoUConflictingPostProcessEvaluations;
FThreadSafeCounter GMtoUConflictingPostProcessInitializations;
}

void UMtoULiveLinkConflictingPostProcess::NativeInitializeAnimation()
{
    GMtoUConflictingPostProcessInitializations.Increment();
    Super::NativeInitializeAnimation();
}

void UMtoULiveLinkConflictingPostProcess::NativeUpdateAnimation(float DeltaSeconds)
{
    (void)DeltaSeconds;
    GMtoUConflictingPostProcessEvaluations.Increment();
}

#include "MtoUConformanceCorpus.inl"

/**
 * Development-only test seam. It drives the Binding actor's real private
 * refresh transition path so Runtime tests can establish readiness without
 * exposing production mutation methods (Issue #25).
 */
class FMtoUPreviewReadinessTestAccess
{
public:
    static bool Begin(AMtoULiveLinkActor& Actor)
    {
        return Actor.BeginPreviewBuild();
    }
    static void SetStage(AMtoULiveLinkActor& Actor, EMtoUPreviewBuildStage Stage)
    {
        Actor.SetPreviewBuildStage(Stage);
    }
    static bool Commit(AMtoULiveLinkActor& Actor, USkeletalMesh* Mesh, bool bWarning,
        const FString& Diagnostics, const FString& Summary = FString(),
        const TArray<int32>& DriverGarmentMaterialSlots = {})
    {
        return Actor.CompletePreviewBuild(
            Mesh, bWarning, Diagnostics, Summary, DriverGarmentMaterialSlots);
    }
    static bool Fail(AMtoULiveLinkActor& Actor, EMtoUPreviewBuildStage Stage,
        const FString& Diagnostics)
    {
        return Actor.FailPreviewBuild(Stage, Diagnostics);
    }
    static void Release(AMtoULiveLinkActor& Actor)
    {
        Actor.ReleaseGeneratedPreview();
    }
};

// Deliver delayed A envelopes through the real queues after B negotiates.
// Operation IDs collide deliberately; assertions inspect wire replies and poses.
class FMtoUSessionIsolationTestAccess
{
public:
    static void ObserveApplied(FMtoULiveLinkSource& Source,
        TFunction<void(uint64, const FMtoUFrameMessage&)> Observer)
    {
        Source.CacheSession.SetPublish([&Source, Observer = MoveTemp(Observer)](
            const FMtoUFrameMessage& Frame)
        {
            const bool bApplied = Source.PublishFrameOnGameThread(Frame);
            if (bApplied)
            {
                Observer(Source.GameThreadSession, Frame);
            }
            return bApplied;
        });
    }

    static uint64 Session(const FMtoULiveLinkSource& Source)
    {
        return Source.GameThreadSession;
    }

    static void DeliverDelayed(FMtoULiveLinkSource& Source, uint64 OldSession)
    {
        FMtoUCacheCommand Frame;
        Frame.SessionId = OldSession;
        Frame.UploadId = 1;
        Frame.Kind = FMtoUCacheCommand::EKind::Frame;
        Frame.Index = 1;
        Frame.Frame.Transforms.Add({FVector(777), FQuat::Identity, FVector::OneVector});
        Frame.Frame.Transforms.Add({FVector::ZeroVector, FQuat::Identity, FVector::OneVector});
        Frame.Frame.Curves.Add(0);
        Frame.EncodedBytes = 200;
        Source.CacheCommands.Produce(MoveTemp(Frame), [] { return false; });
        for (const auto Kind : {FMtoUCacheCommand::EKind::End,
                FMtoUCacheCommand::EKind::Play, FMtoUCacheCommand::EKind::Clear})
        {
            FMtoUCacheCommand Command;
            Command.SessionId = OldSession;
            Command.UploadId = 1;
            Command.PlayId = 1;
            Command.Kind = Kind;
            Source.CacheCommands.Produce(MoveTemp(Command), [] { return false; });
        }
        TArray<FMtoUOutgoing> Delayed;
        FMtoUOutgoing Ready;
        Ready.Packet = FMtoUProtocol::EncodeCacheReady(1, 9, 2);
        Delayed.Add(MoveTemp(Ready));
        FMtoUOutgoing Progress;
        Progress.Packet = FMtoUProtocol::EncodeCacheProgress(1, 777);
        Delayed.Add(MoveTemp(Progress));
        FMtoUOutgoing Complete;
        Complete.Packet = FMtoUProtocol::EncodeCacheComplete(1, 777, 0.5, true, 1000, 1776);
        Delayed.Add(MoveTemp(Complete));
        FMtoUOutgoing Error;
        Error.Packet = FMtoUProtocol::EncodeError(TEXT("CACHE_NOT_READY"), TEXT("delayed session A"));
        Error.bCloseAfter = true;
        Delayed.Add(MoveTemp(Error));
        for (FMtoUOutgoing& Reply : Delayed)
        {
            Reply.SessionId = OldSession;
            Source.OutgoingReplies.Enqueue(MoveTemp(Reply));
        }
    }
};

// The two control budgets of the linkage transport: the replies waiting for
// the worker and the intake messages waiting for the game thread.
class FMtoUControlBudgetTestAccess
{
public:
    // The path every control reply of the editor takes.
    static void SendControl(FMtoULiveLinkSource& Source, const TArray<uint8>& Packet)
    {
        Source.SendLinkageControlPacketOnGameThread(Packet, true);
    }
    static int32 OutgoingQueued(const FMtoULiveLinkSource& Source)
    {
        return Source.QueuedOutgoingControls.Load();
    }
    static void SetOutgoingQueued(FMtoULiveLinkSource& Source, int32 Count)
    {
        Source.QueuedOutgoingControls.Store(Count);
    }
    static int32 IncomingQueued(const FMtoULiveLinkSource& Source)
    {
        return Source.QueuedLinkageControls.Load();
    }
    // A control reply that was queued while its session still lived and that
    // the worker has not taken yet when the session ends.
    static void QueueReplyOfSession(
        FMtoULiveLinkSource& Source, uint64 SessionId, const TArray<uint8>& Packet)
    {
        FMtoUOutgoing Reply;
        Reply.SessionId = SessionId;
        Reply.Packet = Packet;
        Reply.bControl = true;
        Source.AdmitOutgoingControl();
        Source.OutgoingReplies.Enqueue(MoveTemp(Reply));
    }
    static bool TryAdmitOutgoing(FMtoULiveLinkSource& Source) { return Source.TryAdmitOutgoingControl(); }
    static void AdmitOutgoing(FMtoULiveLinkSource& Source) { Source.AdmitOutgoingControl(); }
    static void ReleaseOutgoing(FMtoULiveLinkSource& Source) { Source.ReleaseOutgoingControl(); }
    static bool CanAdmitIncoming(const FMtoULiveLinkSource& Source) { return Source.CanAdmitLinkageControl(); }
    static void AdmitIncoming(FMtoULiveLinkSource& Source) { Source.AdmitLinkageControl(); }
    static void ReleaseIncoming(FMtoULiveLinkSource& Source) { Source.ReleaseLinkageControl(); }
};

namespace
{
FString FromUtf8(const TArray<uint8>& Bytes);

TArray<uint8> Utf8(const FString& Text)
{
    FTCHARToUTF8 Converted(*Text);
    TArray<uint8> Bytes;
    Bytes.Append(reinterpret_cast<const uint8*>(Converted.Get()), Converted.Length());
    return Bytes;
}

bool JsonObjectFromBytes(const TArray<uint8>& Bytes, TSharedPtr<FJsonObject>& OutObject)
{
    const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(FromUtf8(Bytes));
    return FJsonSerializer::Deserialize(Reader, OutObject) && OutObject.IsValid();
}

TArray<uint8> JsonBytes(const TSharedPtr<FJsonValue>& Value)
{
    FString Text;
    if (!Value.IsValid())
    {
        // A case that carries its input as raw text or hex has no JSON value;
        // serializing an invalid pointer asserts inside the engine.
        return Utf8(Text);
    }
    const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Text);
    FJsonSerializer::Serialize(Value, TEXT(""), Writer);
    return Utf8(Text);
}


TArray<uint8> HexBytes(const FString& Text)
{
    TArray<uint8> Bytes;
    for (int32 Index = 0; Index + 1 < Text.Len(); Index += 2)
    {
        Bytes.Add(static_cast<uint8>(FCString::Strtoi(*Text.Mid(Index, 2), nullptr, 16)));
    }
    return Bytes;
}

/**
 * The bytes of one corpus case, whichever input source it declares
 * (`raw_utf8`, `payload`, the first of `payloads`, or `raw_hex`). The corpus
 * generator allows exactly one source per case; a case with none is reported
 * instead of serializing an invalid value.
 */
bool CaseBytes(const TSharedPtr<FJsonObject>& Case, TArray<uint8>& OutBytes,
    FString& OutError)
{
    if (Case->HasField(TEXT("raw_utf8")))
    {
        OutBytes = Utf8(Case->GetStringField(TEXT("raw_utf8")));
        return true;
    }
    if (Case->HasField(TEXT("raw_hex")))
    {
        OutBytes = HexBytes(Case->GetStringField(TEXT("raw_hex")));
        return true;
    }
    if (Case->HasField(TEXT("payload")))
    {
        OutBytes = JsonBytes(Case->GetField<EJson::Object>(TEXT("payload")));
        return true;
    }
    if (Case->HasField(TEXT("payloads")))
    {
        const TArray<TSharedPtr<FJsonValue>>& Payloads =
            Case->GetArrayField(TEXT("payloads"));
        if (Payloads.Num() == 0)
        {
            OutError = TEXT("case declares an empty payloads array");
            return false;
        }
        OutBytes = JsonBytes(Payloads[0]);
        return true;
    }
    OutError = TEXT("case declares no input source");
    return false;
}

bool ContainsKeywords(const FString& Diagnostic, const TArray<TSharedPtr<FJsonValue>>& Keywords)
{
    for (const TSharedPtr<FJsonValue>& Keyword : Keywords)
    {
        if (!Diagnostic.Contains(Keyword->AsString(), ESearchCase::IgnoreCase))
        {
            return false;
        }
    }
    return true;
}

FString FromUtf8(const TArray<uint8>& Bytes)
{
    FUTF8ToTCHAR Converted(reinterpret_cast<const ANSICHAR*>(Bytes.GetData()), Bytes.Num());
    return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
}

/**
 * The plugin version the engine loaded from the descriptor, read here on its
 * own so that a version a message names is compared with the descriptor and
 * not with the module's own copy of it.
 */
FString LoadedPluginVersionName()
{
    const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("MtoULiveLink"));
    return Plugin.IsValid() ? Plugin->GetDescriptor().VersionName : FString();
}

TArray<uint8> Prefix(uint64 Length)
{
    TArray<uint8> Bytes;
    Bytes.SetNumUninitialized(8);
    for (int32 Index = 0; Index < 8; ++Index)
    {
        Bytes[Index] = static_cast<uint8>(Length >> ((7 - Index) * 8));
    }
    return Bytes;
}

TArray<uint8> Packet(const FString& Text)
{
    TArray<uint8> Payload = Utf8(Text);
    TArray<uint8> Bytes = Prefix(Payload.Num());
    Bytes.Append(Payload);
    return Bytes;
}

FString TransformJson(const FTransform& Transform)
{
    const FVector Translation = Transform.GetTranslation();
    const FQuat Rotation = Transform.GetRotation();
    const FVector Scale = Transform.GetScale3D();
    return FString::Printf(
        TEXT("[%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g]"),
        Translation.X,
        Translation.Y,
        Translation.Z,
        Rotation.X,
        Rotation.Y,
        Rotation.Z,
        Rotation.W,
        Scale.X,
        Scale.Y,
        Scale.Z);
}

FString ReferenceSkeletonBonesJson(const FReferenceSkeleton& Skeleton)
{
    FString Bones;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        if (Index > 0)
        {
            Bones += TEXT(",");
        }
        Bones += FString::Printf(
            TEXT("[\"%s\",%d,%s]"),
            *Skeleton.GetBoneName(Index).ToString(),
            Skeleton.GetParentIndex(Index),
            *TransformJson(Skeleton.GetRefBonePose()[Index]));
    }
    return Bones;
}

bool AddUniformMorph(USkeletalMesh& Mesh, FName Name, const FVector3f& PositionDelta)
{
    UMorphTarget* Morph = NewObject<UMorphTarget>(&Mesh, Name, RF_Transient);
    FMorphTargetLODModel& LODModel = Morph->GetMorphLODModels().AddDefaulted_GetRef();
    FMorphTargetDelta& Delta = LODModel.Vertices.AddDefaulted_GetRef();
    Delta.SourceIdx = 0;
    Delta.PositionDelta = PositionDelta;
    LODModel.NumVertices = 1;
    LODModel.NumBaseMeshVerts = 1;
    LODModel.SectionIndices.Add(0);
    const bool bRegistered = Mesh.RegisterMorphTarget(Morph, false);
    Mesh.InitMorphTargets();
    return bRegistered;
}

TSharedRef<FInternetAddr> LoopbackAddress(ISocketSubsystem& SocketSubsystem, uint16 Port)
{
    TSharedRef<FInternetAddr> Address = SocketSubsystem.CreateInternetAddr();
    bool bValid = false;
    Address->SetIp(TEXT("127.0.0.1"), bValid);
    check(bValid);
    Address->SetPort(Port);
    return Address;
}

void DestroySocket(ISocketSubsystem& SocketSubsystem, FSocket*& Socket)
{
    if (Socket)
    {
        Socket->Close();
        SocketSubsystem.DestroySocket(Socket);
        Socket = nullptr;
    }
}

bool PollUntil(TFunctionRef<bool()> Predicate, double TimeoutSeconds = 1.0)
{
    const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
    do
    {
        if (Predicate())
        {
            return true;
        }
        FPlatformProcess::Sleep(0.005f);
    }
    while (FPlatformTime::Seconds() < Deadline);
    return Predicate();
}

bool WaitForStatus(const TSharedRef<FMtoULiveLinkSource>& Source, const FString& Text)
{
    return PollUntil([&]()
    {
        const FString Status = Source->GetSourceStatus().ToString();
        return Status.Contains(Text) || (Text == TEXT("Listening on")
            && (Status.Contains(TEXT("RESTART_")) || Status.Contains(TEXT("SUBJECT_CHANGED"))));
    });
}

int32 ListeningPort(const TSharedRef<FMtoULiveLinkSource>& Source)
{
    const FString Status = Source->GetSourceStatus().ToString();
    int32 Separator = INDEX_NONE;
    return Status.FindLastChar(TEXT(':'), Separator)
        ? FCString::Atoi(*Status.Mid(Separator + 1))
        : 0;
}

FSocket* BindLoopback(ISocketSubsystem& SocketSubsystem, uint16 Port, bool bListen)
{
    FSocket* Socket = SocketSubsystem.CreateSocket(NAME_Stream, TEXT("MtoULiveLink automation socket"));
    if (!Socket || !Socket->Bind(*LoopbackAddress(SocketSubsystem, Port))
        || (bListen && !Socket->Listen(1)))
    {
        DestroySocket(SocketSubsystem, Socket);
    }
    return Socket;
}

FSocket* ConnectLoopback(ISocketSubsystem& SocketSubsystem, uint16 Port)
{
    FSocket* Socket = SocketSubsystem.CreateSocket(NAME_Stream, TEXT("MtoULiveLink automation client"));
    if (!Socket || !Socket->Connect(*LoopbackAddress(SocketSubsystem, Port)))
    {
        DestroySocket(SocketSubsystem, Socket);
        return nullptr;
    }
    Socket->SetNonBlocking(true);
    return Socket;
}

bool SendBytes(FSocket& Socket, const uint8* Data, int32 Num)
{
    int32 Offset = 0;
    const double Deadline = FPlatformTime::Seconds() + 1.0;
    while (Offset < Num && FPlatformTime::Seconds() < Deadline)
    {
        int32 Sent = 0;
        if (Socket.Send(Data + Offset, Num - Offset, Sent) && Sent > 0)
        {
            Offset += Sent;
        }
        else
        {
            Socket.Wait(ESocketWaitConditions::WaitForWrite, FTimespan::FromMilliseconds(5));
        }
    }
    return Offset == Num;
}

FSocket* ConnectGreetedLoopback(
    ISocketSubsystem& SocketSubsystem, uint16 Port, bool bRealtimeMetrics = false)
{
    FSocket* Socket = ConnectLoopback(SocketSubsystem, Port);
    if (Socket)
    {
        const TArray<uint8> Hello = Packet(FString::Printf(TEXT("{\"type\":\"hello\"," MTOU_PROTOCOL_VERSION_FIELD
            ",\"maya_subject_id\":\"automation-subject\",\"host\":\"maya\",\"maya_version\":\"2024\","
            "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},"
            "\"capabilities\":{\"linkage\":true,\"cache\":true,\"model\":true%s}}"),
            bRealtimeMetrics ? TEXT(",\"realtime_metrics\":true") : TEXT("")));
        if (!SendBytes(*Socket, Hello.GetData(), Hello.Num())) { DestroySocket(SocketSubsystem, Socket); }
    }
    return Socket;
}

bool ReceivePacket(
    FSocket& Socket,
    TArray<uint8>& OutPayload,
    TFunctionRef<void()> Pump = []() {}, bool bIncludeHello = false,
    FMtoUFrameDecoder* DecoderForMetrics = nullptr)
{
    FMtoUFrameDecoder LocalDecoder;
    FMtoUFrameDecoder& Decoder = DecoderForMetrics ? *DecoderForMetrics : LocalDecoder;
    FString Error;
    return PollUntil([&]()
    {
        Pump();
        uint8 Buffer[65536];
        int32 Read = 0;
        if (Socket.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read) && Read > 0)
        {
            Decoder.Append(Buffer, Read);
        }
        while (Decoder.Pop(OutPayload, Error) == EMtoUDecodeResult::Message)
        {
            FString Type, TypeError;
            if (!FMtoUProtocol::PeekType(OutPayload, Type, TypeError))
            {
                return true;
            }
            if ((!bIncludeHello && Type == TEXT("hello_ack"))
                || (DecoderForMetrics && Type == TEXT("realtime_metrics")))
            {
                continue;
            }
            return true;
        }
        return false;
    });
}

bool WaitForClose(FSocket& Socket)
{
    return PollUntil([&]()
    {
        uint8 Buffer[1024];
        int32 Read = 0;
        return !Socket.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read);
    }, 6.0);
}

AMtoULiveLinkActor* AddBoundActor(UWorld& World)
{
    USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
    Binding->SkeletalMesh = Mesh;
    AMtoULiveLinkActor* Actor = World.SpawnActor<AMtoULiveLinkActor>();
    if (Actor)
    {
        Actor->SetBinding(Binding);
    }
    return Actor;
}

/**
 * Records which Binding actors ask for a streaming session end, for tests that
 * run without a session: what an actor operation asks for is observable here
 * without a source. The probe is global, so the record lives exactly as long
 * as this object.
 */
struct FMtoUSessionEndProbe
{
    TArray<TWeakObjectPtr<const AMtoULiveLinkActor>> Requesters;

    FMtoUSessionEndProbe()
    {
        MtoUSetStreamingSessionEndProbe([this](const AMtoULiveLinkActor& Requester)
        {
            Requesters.Add(&Requester);
        });
    }
    ~FMtoUSessionEndProbe()
    {
        MtoUSetStreamingSessionEndProbe(nullptr);
    }
    FMtoUSessionEndProbe(const FMtoUSessionEndProbe&) = delete;
    FMtoUSessionEndProbe& operator=(const FMtoUSessionEndProbe&) = delete;

    /** How many requests were made so far; a mark for RequestedSince. */
    int32 Count() const { return Requesters.Num(); }
    /** True when the actor asked after the mark. */
    bool RequestedSince(int32 Mark, const AMtoULiveLinkActor& Actor) const
    {
        for (int32 Index = Mark; Index < Requesters.Num(); ++Index)
        {
            if (Requesters[Index].Get() == &Actor)
            {
                return true;
            }
        }
        return false;
    }
};

/** Explicit v10 pairing of one Binding actor with one Maya object id. */
bool PairLinkageTarget(AMtoULiveLinkActor* Actor, const FString& ObjectId = TEXT("character"))
{
    if (!Actor)
    {
        return false;
    }
    FString Error;
    return MtoUPairLinkageTarget(*Actor, ObjectId, Error);
}

FMtoUFrameMessage FrameFromPose(const TArray<FTransform>& Pose)
{
    FMtoUFrameMessage Frame;
    for (const FTransform& Transform : Pose)
    {
        Frame.Transforms.Add({
            Transform.GetTranslation(), Transform.GetRotation(), Transform.GetScale3D()});
    }
    return Frame;
}

TArray<FTransform> RetargetPose(
    const TArray<FTransform>& CurrentPose,
    const TArray<FTransform>& SourceBindPose,
    const TArray<FTransform>& TargetRefPose,
    const TArray<int32>& BoneParents)
{
    FLiveLinkFrameDataStruct FrameData;
    FString Error;
    const bool bBuilt = FMtoUProtocol::MakeRetargetedFrameData(
        FrameFromPose(CurrentPose), {}, SourceBindPose, TargetRefPose, BoneParents,
        FrameData, Error);
    ensureMsgf(bBuilt, TEXT("shared retarget test input rejected: %s"), *Error);
    const FLiveLinkAnimationFrameData* Animation = FrameData.Cast<FLiveLinkAnimationFrameData>();
    return Animation ? Animation->Transforms : TArray<FTransform>();
}
}

namespace
{
FMtoUCacheCommand MakeCacheBeginCommand(int32 Revision, int32 FrameCount,
    double Fps = 30.0, int32 UploadId = 1)
{
    FMtoUCacheCommand Command;
    Command.Kind = FMtoUCacheCommand::EKind::Begin;
    Command.Begin.UploadId = UploadId;
    Command.Begin.Revision = Revision;
    Command.Begin.Fps = Fps;
    Command.Begin.StartFrame = 1001;
    Command.Begin.EndFrame = 1001 + FrameCount - 1;
    Command.Begin.FrameCount = FrameCount;
    Command.Begin.PayloadSize = 64ll * FrameCount;
    return Command;
}

FMtoUCacheCommand MakeCachedFrameCommand(int32 Index, float Value,
    int64 EncodedBytes = 64, int32 CurveCount = 0)
{
    FMtoUCacheCommand Command;
    Command.Kind = FMtoUCacheCommand::EKind::Frame;
    Command.Index = Index;
    Command.EncodedBytes = EncodedBytes;
    FMtoUTransform Transform;
    Transform.Translation = FVector(Value, 0.0, 0.0);
    Command.Frame.Transforms.Add(Transform);
    for (int32 Curve = 0; Curve < CurveCount; ++Curve)
    {
        Command.Frame.Curves.Add(0.5);
    }
    return Command;
}

FMtoUCacheCommand MakeSimpleCacheCommand(FMtoUCacheCommand::EKind Kind)
{
    FMtoUCacheCommand Command;
    Command.Kind = Kind;
    return Command;
}

/** Editor-side seam stub: the hooks the runtime asks the editor to run. */
struct FMtoULinkageTestHooks
{
    FMtoULinkageHooks Hooks;
    int32 PlannedTargets = 0;
    int32 SentTargets = 0;
    double Frame = 1.0;
    int32 TakeOverCalls = 0;
    int32 RestoreCalls = 0;
    bool bTakeOverSucceeds = true;
    // The editor cannot hand the writers back: the restore reports this.
    bool bRestoreSucceeds = true;
    FString RestoreResidual = TEXT("BP_SequencePlayer transform track: still muted");
    FString TakeOverErrorCode = TEXT("WRITER_NOT_ISOLATABLE");
    int32 ViewChanges = 0;
    FMtoULinkageView LastView;
    // The next synthetic target comes from a discrete event (pause, jump,
    // camera edit) instead of advancing playback.
    bool bNextDiscontinuous = false;
    // The next synthetic target repeats the previous evaluation (an event
    // that keeps the time, such as a pause exactly on it).
    bool bNextRepeatsPrevious = false;
    // False once the takeover's sequence, world or target went away.
    bool bTakeoverValid = true;
    int32 ValidateCalls = 0;
    // The takeover's common anchor every linkage mode_state names.
    FTransform Anchor = FTransform::Identity;

    void Install()
    {
        Hooks.EvaluateCameraTime = [this](FMtoUCameraTimeTarget& OutTarget) -> bool
        {
            if (SentTargets >= PlannedTargets)
            {
                return false;
            }
            ++SentTargets;
            const bool bRepeat = bNextRepeatsPrevious;
            bNextRepeatsPrevious = false;
            const double TargetFrame = bRepeat ? Frame - 1.0 : Frame;
            OutTarget.EvalId = FString::Printf(TEXT("seq@%d+0"), static_cast<int32>(TargetFrame));
            OutTarget.EvalSerial = SentTargets;
            OutTarget.DisplayFrame = TargetFrame;
            OutTarget.Seconds = TargetFrame / 24.0;
            OutTarget.PlaybackRangeStart = 1;
            OutTarget.PlaybackRangeEnd = 240;
            OutTarget.DisplayRateNumerator = 24;
            OutTarget.DisplayRateDenominator = 1;
            OutTarget.TickNumerator = 24000;
            OutTarget.TickDenominator = 1;
            OutTarget.CutStage = TEXT("root");
            OutTarget.CutName = TEXT("shotA");
            OutTarget.bDiscontinuous = bNextDiscontinuous;
            bNextDiscontinuous = false;
            // The synthetic target carries the same fields the editor adapter
            // writes, so the Maya side maps a complete payload instead of
            // reporting a missing filmback or basis.
            OutTarget.Camera = MakeShared<FJsonObject>();
            OutTarget.Camera->SetNumberField(TEXT("focal_length_mm"), 35.0);
            OutTarget.Camera->SetNumberField(TEXT("sensor_width_mm"), 36.0);
            OutTarget.Camera->SetNumberField(TEXT("sensor_height_mm"), 20.25);
            OutTarget.Camera->SetArrayField(TEXT("location"),
                {MakeShared<FJsonValueNumber>(0.0), MakeShared<FJsonValueNumber>(120.0),
                 MakeShared<FJsonValueNumber>(240.0)});
            OutTarget.Camera->SetArrayField(TEXT("right"),
                {MakeShared<FJsonValueNumber>(1.0), MakeShared<FJsonValueNumber>(0.0),
                 MakeShared<FJsonValueNumber>(0.0)});
            OutTarget.Camera->SetArrayField(TEXT("up"),
                {MakeShared<FJsonValueNumber>(0.0), MakeShared<FJsonValueNumber>(0.0),
                 MakeShared<FJsonValueNumber>(1.0)});
            OutTarget.Camera->SetArrayField(TEXT("forward"),
                {MakeShared<FJsonValueNumber>(0.0), MakeShared<FJsonValueNumber>(1.0),
                 MakeShared<FJsonValueNumber>(0.0)});
            OutTarget.Gate = MakeShared<FJsonObject>();
            OutTarget.Gate->SetNumberField(TEXT("output_width"), 1920);
            OutTarget.Gate->SetNumberField(TEXT("output_height"), 1080);
            if (!bRepeat)
            {
                Frame += 1.0;
            }
            return true;
        };
        Hooks.TakeOverTarget = [this](FString& OutError, FString& OutErrorCode) -> bool
        {
            ++TakeOverCalls;
            if (!bTakeOverSucceeds)
            {
                OutError = TEXT(
                    "The target's writers cannot be muted without touching unrelated tracks.");
                OutErrorCode = TakeOverErrorCode;
                return false;
            }
            return true;
        };
        Hooks.RestoreTarget = [this](FString& OutError, FString& OutErrorCode) -> bool
        {
            ++RestoreCalls;
            OutError.Reset();
            OutErrorCode.Reset();
            if (!bRestoreSucceeds)
            {
                OutError = RestoreResidual;
                OutErrorCode = TEXT("RECOVERY_REFUSED");
                return false;
            }
            return true;
        };
        Hooks.ValidateTakeover = [this](FString& OutReason) -> bool
        {
            ++ValidateCalls;
            if (!bTakeoverValid)
            {
                OutReason = TEXT("the Level Sequence 'Shot' was closed in the editor");
                return false;
            }
            return true;
        };
        Hooks.OnViewChanged = [this](const FMtoULinkageView& View)
        {
            ++ViewChanges;
            LastView = View;
        };
        Hooks.GetAnchor = [this](FTransform& OutAnchor) -> bool
        {
            OutAnchor = Anchor;
            return true;
        };
    }
};

/**
 * One linkage session the corpus group cases run against. It is a bare
 * session over placed, paired Binding actors, entered through the same
 * Maya-started `mode` statement the product handles, with the evaluation the
 * case answers issued by the editor hook and every reply captured. Pairings
 * live in a global table, so Finish clears them and destroys the world.
 */
class FMtoUCorpusGroupHarness
{
public:
    FMtoUCorpusGroupHarness() = default;
    FMtoUCorpusGroupHarness(const FMtoUCorpusGroupHarness&) = delete;
    FMtoUCorpusGroupHarness& operator=(const FMtoUCorpusGroupHarness&) = delete;
    ~FMtoUCorpusGroupHarness() { Finish(); }

    /** Who starts the linkage entry the case runs against. */
    enum class EEntry : uint8
    {
        /** Maya's `mode` statement: the pose gate is open at once. */
        MayaStarted,
        /** The editor's request: the gate stays closed until Maya confirms. */
        EditorStarted
    };

    bool Begin(FAutomationTestBase& Test, const FString& CaseId, int32 SessionId,
        int32 ModeRevision, const TArray<FString>& InSetObjects, const FString& EvalId,
        EEntry Entry = EEntry::MayaStarted)
    {
        SetObjects = InSetObjects;
        World = UWorld::CreateWorld(EWorldType::Editor, false);
        if (!World || !GEngine)
        {
            Test.AddError(FString::Printf(TEXT("%s editor world is not created"), *CaseId));
            return false;
        }
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
        for (const FString& ObjectId : SetObjects)
        {
            AMtoULiveLinkActor* Actor = AddBoundActor(*World);
            if (!Actor)
            {
                Test.AddError(FString::Printf(TEXT("%s binding actor for '%s' is not created"),
                    *CaseId, *ObjectId));
                return false;
            }
            Actor->PostRegisterAllComponents();
            Actors.Add(Actor);
        }
        Session.SendReply = [this](TArray<uint8>&& Packet, bool)
        {
            FMtoUFrameDecoder Decoder;
            Decoder.Append(Packet.GetData(), Packet.Num());
            TArray<uint8> Payload;
            FString DecodeError;
            TSharedPtr<FJsonObject> Reply;
            if (Decoder.Pop(Payload, DecodeError) == EMtoUDecodeResult::Message
                && JsonObjectFromBytes(Payload, Reply))
            {
                Replies.Add(Reply);
            }
        };
        Hooks.PlannedTargets = 1;
        Hooks.Install();
        // The editor offers the evaluation the case answers.
        const TFunction<bool(FMtoUCameraTimeTarget&)> Synthetic = Hooks.Hooks.EvaluateCameraTime;
        Hooks.Hooks.EvaluateCameraTime = [Synthetic, EvalId](FMtoUCameraTimeTarget& OutTarget)
        {
            if (!Synthetic(OutTarget))
            {
                return false;
            }
            OutTarget.EvalId = EvalId;
            return true;
        };
        Session.SetHooks(Hooks.Hooks);
        for (int32 Index = 0; Index < SetObjects.Num(); ++Index)
        {
            FString PairError;
            FString PairCode;
            if (!Session.PairTarget(*Actors[Index], SetObjects[Index], PairError, PairCode))
            {
                Test.AddError(FString::Printf(TEXT("%s pairing '%s' failed: %s"),
                    *CaseId, *SetObjects[Index], *PairError));
                return false;
            }
        }
        Session.BeginSession(SessionId);
        Session.NegotiateIdentity(SetObjects[0], SetRevision, SpaceRevision);
        for (int32 Index = 1; Index < SetObjects.Num(); ++Index)
        {
            Session.NegotiateObject(SetObjects[Index]);
        }
        bool bEntered = false;
        if (Entry == EEntry::MayaStarted)
        {
            FMtoUModeMessage Statement;
            Statement.SessionId = SessionId;
            Statement.ModeRevision = ModeRevision;
            Statement.Mode = TEXT("linkage");
            Statement.Control = TEXT("unreal");
            Statement.Transition = TEXT("ready");
            Session.NoteMode(Statement, 0.0);
            Session.Tick(FPlatformTime::Seconds(), true);
            const FMtoULinkageView View = Session.GetView();
            bEntered = View.Mode == TEXT("linkage") && !View.bTransitioning
                && View.TargetEvalId == EvalId;
            Test.TestTrue(*FString::Printf(
                TEXT("%s enters linkage and issues its own evaluation"), *CaseId), bEntered);
        }
        else
        {
            FString EnterError;
            FString EnterCode;
            bEntered = Session.RequestEnter(ModeRevision, EnterError, EnterCode)
                && Session.GetView().bTransitioning;
            Test.TestTrue(*FString::Printf(
                TEXT("%s enters linkage and waits for Maya"), *CaseId), bEntered);
        }
        // The entry statements are not under judgement; the group replies are.
        Replies.Reset();
        return bEntered;
    }

    /** The last error the session sent, or null. */
    TSharedPtr<FJsonObject> LastError() const
    {
        for (int32 Index = Replies.Num() - 1; Index >= 0; --Index)
        {
            if (Replies[Index]->GetStringField(TEXT("type")) == TEXT("error"))
            {
                return Replies[Index];
            }
        }
        return nullptr;
    }

    void Finish()
    {
        if (!World)
        {
            return;
        }
        Session.EndSession();
        Session.SetHooks(FMtoULinkageHooks());
        Session.SendReply = nullptr;
        for (const TWeakObjectPtr<AMtoULiveLinkActor>& Actor : Actors)
        {
            if (Actor.IsValid())
            {
                Session.ClearTarget(*Actor);
            }
        }
        Actors.Reset();
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        World = nullptr;
        CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    }

    FMtoULinkageSession Session;
    FMtoULinkageTestHooks Hooks;
    TArray<TSharedPtr<FJsonObject>> Replies;
    /** The revisions the connection negotiates; set before Begin. */
    int32 SetRevision = 1;
    int32 SpaceRevision = 1;

private:
    UWorld* World = nullptr;
    TArray<TWeakObjectPtr<AMtoULiveLinkActor>> Actors;
    TArray<FString> SetObjects;
};
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUConformanceCorpusTest,
    "MtoULiveLink.Protocol.ConformanceCorpus",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUConformanceCorpusTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    TArray<uint8> CorpusBytes;
    CorpusBytes.Append(GMtoUConformanceCorpus, UE_ARRAY_COUNT(GMtoUConformanceCorpus));
    TSharedPtr<FJsonObject> Corpus;
    if (!JsonObjectFromBytes(CorpusBytes, Corpus))
    {
        AddError(TEXT("Generated conformance corpus must be valid JSON."));
        return false;
    }

    // The corpus `limits` block is the single source of truth for the frozen
    // wire ceilings both hosts hardcode independently. Pin the Unreal
    // constants against it so any one-sided edit fails here and in Maya.
    const TSharedPtr<FJsonObject> Limits = Corpus->GetObjectField(TEXT("limits"));
    if (Limits.IsValid())
    {
        TestEqual(TEXT("framing ceiling matches the shared corpus limit"),
            FMtoUProtocol::MaxMessageBytes,
            static_cast<int64>(Limits->GetNumberField(TEXT("max_message_bytes"))));
        TestEqual(TEXT("cache payload ceiling matches the shared corpus limit"),
            FMtoUProtocol::MaxCachePayloadBytes,
            static_cast<int64>(Limits->GetNumberField(TEXT("max_cache_payload_bytes"))));
        TestEqual(TEXT("cache frame ceiling matches the shared corpus limit"),
            FMtoUProtocol::MaxCacheFrameCount,
            static_cast<int32>(Limits->GetNumberField(TEXT("max_cache_frame_count"))));
        // v10 budgets. A corpus that predates them simply leaves them unpinned
        // rather than failing the run on a field it never declared.
        const auto PinLimit64 = [&](const TCHAR* Name, int64 Value)
        {
            if (Limits->HasField(Name))
            {
                TestEqual(*FString::Printf(TEXT("%s matches the shared corpus limit"), Name),
                    Value, static_cast<int64>(Limits->GetNumberField(Name)));
            }
        };
        const auto PinLimit32 = [&](const TCHAR* Name, int32 Value)
        {
            if (Limits->HasField(Name))
            {
                TestEqual(*FString::Printf(TEXT("%s matches the shared corpus limit"), Name),
                    Value, static_cast<int32>(Limits->GetNumberField(Name)));
            }
        };
        PinLimit64(TEXT("max_linkage_group_bytes"), FMtoUProtocol::MaxLinkageGroupBytes);
        PinLimit32(TEXT("max_control_queue"), FMtoUProtocol::MaxControlQueue);
        PinLimit32(TEXT("max_pending_camera_targets"), FMtoUProtocol::MaxPendingCameraTargets);
    }
    else
    {
        AddError(TEXT("Conformance corpus must define a limits block."));
    }

    // Both adapters declare the same protocol version. A corpus generated for
    // another version is a generator lag, not a runtime failure: the pinned
    // limits above still hold and the case execution is skipped with the
    // reason instead of failing every mixed-version case twice.
    int32 CorpusVersion = INDEX_NONE;
    double CorpusVersionNumber = 0.0;
    if (Corpus->TryGetNumberField(TEXT("protocol_version"), CorpusVersionNumber))
    {
        CorpusVersion = static_cast<int32>(CorpusVersionNumber);
    }
    if (CorpusVersion != INDEX_NONE && CorpusVersion != FMtoUProtocol::Version)
    {
        AddInfo(FString::Printf(
            TEXT("Embedded corpus is protocol v%d while FMtoUProtocol is v%d; "
                 "regenerate with protocol/generate_unreal_corpus.py. "
                 "Limits were pinned; case execution skipped."),
            CorpusVersion,
            FMtoUProtocol::Version));
        return true;
    }

    int32 ApplicableCount = 0;
    int32 GroupCaseCount = 0;
    int32 GroupSessionJudgedCount = 0;
    int32 GroupParseRefusedCount = 0;
    const TArray<TSharedPtr<FJsonValue>>& Cases = Corpus->GetArrayField(TEXT("cases"));
    // The corpus's own accepted group case declares the current linkage
    // identity; the identity cases that follow are judged against it.
    int32 GroupCurrentModeRevision = 0;
    for (const TSharedPtr<FJsonValue>& CaseValue : Cases)
    {
        const TSharedPtr<FJsonObject> Case = CaseValue->AsObject();
        if (Case->GetStringField(TEXT("operation")) != TEXT("group")
            || !Case->GetObjectField(TEXT("expected"))->GetBoolField(TEXT("accepted")))
        {
            continue;
        }
        if (Case->HasField(TEXT("payloads")))
        {
            const TArray<TSharedPtr<FJsonValue>> Payloads = Case->GetArrayField(TEXT("payloads"));
            if (Payloads.Num() > 0)
            {
                GroupCurrentModeRevision = FMath::Max(GroupCurrentModeRevision,
                    static_cast<int32>(Payloads[0]->AsObject()->GetNumberField(TEXT("mode_revision"))));
            }
        }
        else
        {
            GroupCurrentModeRevision = FMath::Max(GroupCurrentModeRevision,
                static_cast<int32>(Case->GetObjectField(TEXT("payload"))->GetNumberField(TEXT("mode_revision"))));
        }
    }
    TMap<FString, int32> GroupAppliedSamples;
    // A refused protocol version is answered with an error that names this
    // side's release: the protocol it implements and the plugin version the
    // engine loaded from the descriptor. Every init, hello, frame and cache_begin case
    // that expects PROTOCOL_VERSION_MISMATCH has the error its refusal sends
    // encoded and judged here; a counter shows that none was only executed.
    const FString DescriptorVersion = LoadedPluginVersionName();
    TestTrue(TEXT("the loaded plugin has a descriptor version"), !DescriptorVersion.IsEmpty());
    int32 VersionRefusalCases = 0;
    int32 VersionRefusalsJudged = 0;
    const auto JudgeVersionRefusal = [&](const FString& Id, const FString& ErrorCode,
        const FString& Error)
    {
        ++VersionRefusalsJudged;
        TestEqual(*FString::Printf(TEXT("%s refusal code"), *Id),
            ErrorCode, FString(TEXT("PROTOCOL_VERSION_MISMATCH")));
        const TArray<uint8> PacketBytes = FMtoUProtocol::EncodeError(ErrorCode, Error);
        FMtoUFrameDecoder Decoder;
        TArray<uint8> Reply;
        FString DecodeError;
        Decoder.Append(PacketBytes.GetData(), PacketBytes.Num());
        TSharedPtr<FJsonObject> Encoded;
        if (!TestTrue(*FString::Printf(TEXT("%s refusal is one JSON error"), *Id),
                Decoder.Pop(Reply, DecodeError) == EMtoUDecodeResult::Message
                && JsonObjectFromBytes(Reply, Encoded) && Encoded.IsValid()))
        {
            return;
        }
        TestEqual(*FString::Printf(TEXT("%s refusal names the protocol it implements"), *Id),
            static_cast<int32>(Encoded->GetNumberField(TEXT("protocol_version"))),
            static_cast<int32>(MTOU_PROTOCOL_VERSION));
        TestEqual(*FString::Printf(TEXT("%s refusal names the loaded plugin version"), *Id),
            Encoded->GetStringField(TEXT("plugin_version")), DescriptorVersion);
    };
    for (const TSharedPtr<FJsonValue>& CaseValue : Cases)
    {
        const TSharedPtr<FJsonObject> Case = CaseValue->AsObject();
        bool bApplies = false;
        for (const TSharedPtr<FJsonValue>& Host : Case->GetArrayField(TEXT("applies_to")))
        {
            bApplies |= Host->AsString() == TEXT("unreal");
        }
        if (!bApplies)
        {
            continue;
        }
        ++ApplicableCount;
        const FString Id = Case->GetStringField(TEXT("id"));
        const FString Operation = Case->GetStringField(TEXT("operation"));
        const TSharedPtr<FJsonObject> Expected = Case->GetObjectField(TEXT("expected"));
        const bool bExpectedAccepted = Expected->GetBoolField(TEXT("accepted"));
        const bool bExpectedClose = Expected->GetBoolField(TEXT("close"));
        const TArray<TSharedPtr<FJsonValue>>* Keywords = nullptr;
        Expected->TryGetArrayField(TEXT("keywords"), Keywords);
        FString ExpectedErrorCode;
        Expected->TryGetStringField(TEXT("error_code"), ExpectedErrorCode);
        if (ExpectedErrorCode == TEXT("PROTOCOL_VERSION_MISMATCH")
            && (Operation == TEXT("init") || Operation == TEXT("hello")
                || Operation == TEXT("frame") || Operation == TEXT("cache_begin")))
        {
            ++VersionRefusalCases;
        }

        if (Operation == TEXT("resource_limit"))
        {
            // A frozen budget is exceeded. The corpus names the budget, the
            // measured value and the limit; Unreal pins its own constants
            // against them so a one-sided edit fails here and in Maya.
            const TSharedPtr<FJsonObject> Budget = Case->GetObjectField(TEXT("payload"));
            const FString BudgetName = Budget->GetStringField(TEXT("budget"));
            const int64 Measured = static_cast<int64>(Budget->GetNumberField(TEXT("measured")));
            const int64 Limit = static_cast<int64>(Budget->GetNumberField(TEXT("limit")));
            TestEqual(*FString::Printf(TEXT("%s measured exceeds the limit"), *Id),
                Measured > Limit, true);
            if (BudgetName == TEXT("max_linkage_group_bytes"))
            {
                TestEqual(*FString::Printf(TEXT("%s pins the group budget"), *Id),
                    FMtoUProtocol::MaxLinkageGroupBytes, Limit);
                // The runtime refuses an oversized group before it gains any
                // staged ownership.
                FString Error;
                FString ErrorCode;
                FMtoUPoseGroupMessage Group;
                const TArray<uint8> Oversized = JsonBytes(Case->TryGetField(TEXT("payload")));  // payload-only cases
                const bool bAccepted = FMtoUProtocol::ParseGroup(
                    Oversized, Measured, Group, Error, &ErrorCode);
                TestFalse(*FString::Printf(TEXT("%s the oversized group is refused"), *Id),
                    bAccepted);
                TestEqual(*FString::Printf(TEXT("%s names the frozen code"), *Id),
                    ErrorCode, Expected->GetStringField(TEXT("error_code")));
            }
            else if (BudgetName == TEXT("max_control_queue"))
            {
                TestEqual(*FString::Printf(TEXT("%s pins the control queue"), *Id),
                    static_cast<int64>(FMtoUProtocol::MaxControlQueue), Limit);
            }
            else
            {
                AddError(*FString::Printf(TEXT("%s names an unknown budget %s"), *Id, *BudgetName));
            }
            if (Keywords)
            {
                // A resource case names the frozen budget it exceeds; the
                // budget name is the keyword the case pins.
                TestTrue(*FString::Printf(TEXT("%s diagnostic keywords"), *Id),
                    ContainsKeywords(BudgetName, *Keywords));
            }
            continue;
        }

        if (Operation == TEXT("remove_object"))
        {
            // Maya's removal of the second object: the parser checks the shape
            // and the session judges it against the negotiated set and revision.
            TArray<uint8> Bytes;
            {
                FString CaseError;
                if (!CaseBytes(Case, Bytes, CaseError))
                {
                    AddError(FString::Printf(TEXT("%s %s"), *Id, *CaseError));
                    continue;
                }
            }
            FMtoURemoveObjectMessage Message;
            FString Error;
            FString ErrorCode;
            bool bAccepted = FMtoUProtocol::ParseRemoveObject(Bytes, Message, Error, &ErrorCode);
            if (bAccepted)
            {
                const TSharedPtr<FJsonObject> Linkage = Case->GetObjectField(TEXT("linkage"));
                FMtoULinkageSession Session;
                Session.SendReply = [](TArray<uint8>&&, bool) {};
                Session.BeginSession(static_cast<int32>(Linkage->GetNumberField(TEXT("session_id"))));
                Session.NegotiateIdentity(TEXT("character"),
                    static_cast<int32>(Linkage->GetNumberField(TEXT("set_revision"))),
                    static_cast<int32>(Linkage->GetNumberField(TEXT("space_revision"))));
                for (const TSharedPtr<FJsonValue>& Object : Case->GetArrayField(TEXT("negotiated_set")))
                {
                    Session.NegotiateObject(Object->AsString());
                }
                Session.NoteRemoveObject(Message);
                FString RemovedObject;
                int32 RemovedRevision = 0;
                bAccepted = Session.ConsumeRemovalRequest(RemovedObject, RemovedRevision);
                if (bAccepted)
                {
                    TestEqual(*FString::Printf(TEXT("%s removes the named object"), *Id),
                        RemovedObject, Message.ObjectId);
                    TestEqual(*FString::Printf(TEXT("%s names the next set"), *Id),
                        RemovedRevision, Message.SetRevision);
                }
                else
                {
                    ErrorCode = Session.GetView().ErrorCode;
                    Error = Session.GetView().Error + TEXT(" ") + Session.GetView().Detail;
                }
            }
            TestEqual(*FString::Printf(TEXT("%s acceptance"), *Id), bAccepted, bExpectedAccepted);
            TestEqual(*FString::Printf(TEXT("%s close classification"), *Id), false, bExpectedClose);
            if (!bAccepted)
            {
                TestEqual(*FString::Printf(TEXT("%s stable error code"), *Id),
                    ErrorCode, Expected->GetStringField(TEXT("error_code")));
            }
            continue;
        }

        if (Operation == TEXT("object_removed"))
        {
            const TSharedPtr<FJsonObject> Source = Case->GetObjectField(TEXT("payload"));
            const TArray<uint8> PacketBytes = FMtoUProtocol::EncodeObjectRemoved(
                static_cast<int32>(Source->GetNumberField(TEXT("session_id"))),
                Source->GetStringField(TEXT("object_id")),
                static_cast<int32>(Source->GetNumberField(TEXT("set_revision"))),
                Source->GetBoolField(TEXT("restored")),
                Source->GetStringField(TEXT("detail")));
            FMtoUFrameDecoder Decoder;
            TArray<uint8> Reply;
            FString Error;
            Decoder.Append(PacketBytes.GetData(), PacketBytes.Num());
            TSharedPtr<FJsonObject> Encoded;
            TestTrue(*FString::Printf(TEXT("%s encodes one JSON reply"), *Id),
                Decoder.Pop(Reply, Error) == EMtoUDecodeResult::Message
                && JsonObjectFromBytes(Reply, Encoded));
            if (Encoded.IsValid())
            {
                TestEqual(*FString::Printf(TEXT("%s reply type"), *Id),
                    Encoded->GetStringField(TEXT("type")), Operation);
                TestEqual(*FString::Printf(TEXT("%s object"), *Id),
                    Encoded->GetStringField(TEXT("object_id")), Source->GetStringField(TEXT("object_id")));
                TestEqual(*FString::Printf(TEXT("%s set revision"), *Id),
                    static_cast<int32>(Encoded->GetNumberField(TEXT("set_revision"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("set_revision"))));
                TestEqual(*FString::Printf(TEXT("%s restored"), *Id),
                    Encoded->GetBoolField(TEXT("restored")), Source->GetBoolField(TEXT("restored")));
                TestEqual(*FString::Printf(TEXT("%s detail"), *Id),
                    Encoded->GetStringField(TEXT("detail")), Source->GetStringField(TEXT("detail")));
            }
            continue;
        }

        if (Operation == TEXT("framing"))
        {
            FMtoUFrameDecoder Decoder;
            TArray<uint8> Payload;
            FString Error;
            if (Case->HasField(TEXT("raw_hex")))
            {
                const TArray<uint8> Raw = HexBytes(Case->GetStringField(TEXT("raw_hex")));
                Decoder.Append(Raw.GetData(), Raw.Num());
                const EMtoUDecodeResult Result = Decoder.Pop(Payload, Error);
                TestTrue(*FString::Printf(TEXT("%s acceptance"), *Id),
                    (Result != EMtoUDecodeResult::Error) == bExpectedAccepted);
                TestEqual(*FString::Printf(TEXT("%s close classification"), *Id),
                    Result == EMtoUDecodeResult::Error, bExpectedClose);
                if (Keywords)
                {
                    TestTrue(*FString::Printf(TEXT("%s diagnostic keywords"), *Id),
                        ContainsKeywords(Error, *Keywords));
                }
                continue;
            }
            TArray<uint8> Stream;
            for (const TSharedPtr<FJsonValue>& PayloadValue : Case->GetArrayField(TEXT("payloads")))
            {
                const TArray<uint8> Bytes = JsonBytes(PayloadValue);
                Stream.Append(Prefix(Bytes.Num()));
                Stream.Append(Bytes);
            }
            int32 Offset = 0;
            if (Case->HasField(TEXT("chunk_sizes")))
            {
                for (const TSharedPtr<FJsonValue>& Size : Case->GetArrayField(TEXT("chunk_sizes")))
                {
                    const int32 Count = FMath::Min(static_cast<int32>(Size->AsNumber()), Stream.Num() - Offset);
                    Decoder.Append(Stream.GetData() + Offset, Count);
                    Offset += Count;
                }
            }
            if (Offset < Stream.Num())
            {
                Decoder.Append(Stream.GetData() + Offset, Stream.Num() - Offset);
            }
            int32 MessageCount = 0;
            while (Decoder.Pop(Payload, Error) == EMtoUDecodeResult::Message)
            {
                ++MessageCount;
            }
            TestEqual(*FString::Printf(TEXT("%s decoded message count"), *Id),
                MessageCount, static_cast<int32>(Expected->GetNumberField(TEXT("message_count"))));
            continue;
        }

        if (Operation == TEXT("init"))
        {
            TArray<uint8> Bytes;
            {
                FString CaseError;
                if (!CaseBytes(Case, Bytes, CaseError))
                {
                    AddError(FString::Printf(TEXT("%s %s"), *Id, *CaseError));
                    continue;
                }
            }
            FMtoUInitMessage Message;
            FString Error;
            FString ErrorCode;
            const bool bAccepted = FMtoUProtocol::ParseInit(Bytes, Message, Error, &ErrorCode);
            TestEqual(*FString::Printf(TEXT("%s acceptance"), *Id), bAccepted, bExpectedAccepted);
            TestEqual(*FString::Printf(TEXT("%s close classification"), *Id), !bAccepted, bExpectedClose);
            if (!bAccepted)
            {
                TestEqual(*FString::Printf(TEXT("%s stable error code"), *Id),
                    ErrorCode, Expected->GetStringField(TEXT("error_code")));
                if (Keywords)
                {
                    TestTrue(*FString::Printf(TEXT("%s diagnostic keywords"), *Id),
                        ContainsKeywords(Error, *Keywords));
                }
                if (ErrorCode == TEXT("PROTOCOL_VERSION_MISMATCH"))
                {
                    JudgeVersionRefusal(Id, ErrorCode, Error);
                }
            }
            continue;
        }

        if (Operation == TEXT("hello"))
        {
            TArray<uint8> Bytes;
            {
                FString CaseError;
                if (!CaseBytes(Case, Bytes, CaseError))
                {
                    AddError(FString::Printf(TEXT("%s %s"), *Id, *CaseError));
                    continue;
                }
            }
            FMtoUHelloMessage Message;
            FString Error;
            FString ErrorCode;
            const bool bAccepted = FMtoUProtocol::ParseHello(Bytes, Message, Error, &ErrorCode);
            TestEqual(*FString::Printf(TEXT("%s acceptance"), *Id), bAccepted, bExpectedAccepted);
            TestEqual(*FString::Printf(TEXT("%s close classification"), *Id), !bAccepted, bExpectedClose);
            if (bAccepted)
            {
                // The Maya release the greeting names, when it names one.
                FString PayloadPluginVersion;
                const TSharedPtr<FJsonObject> Greeting = Case->GetObjectField(TEXT("payload"));
                Greeting->TryGetStringField(TEXT("plugin_version"), PayloadPluginVersion);
                bool bRealtimeMetrics = false;
                Greeting->GetObjectField(TEXT("capabilities"))->TryGetBoolField(
                    TEXT("realtime_metrics"), bRealtimeMetrics);
                TestEqual(*(Id + TEXT(" reads realtime metrics support")),
                    Message.bRealtimeMetrics, bRealtimeMetrics);
                TestEqual(*FString::Printf(TEXT("%s reads the plugin version"), *Id),
                    Message.PluginVersion, PayloadPluginVersion);
            }
            else
            {
                TestEqual(*FString::Printf(TEXT("%s stable error code"), *Id),
                    ErrorCode, Expected->GetStringField(TEXT("error_code")));
                if (Keywords)
                {
                    TestTrue(*FString::Printf(TEXT("%s diagnostic keywords"), *Id),
                        ContainsKeywords(Error, *Keywords));
                }
                if (ErrorCode == TEXT("PROTOCOL_VERSION_MISMATCH"))
                {
                    JudgeVersionRefusal(Id, ErrorCode, Error);
                }
            }
            continue;
        }

        if (Operation.StartsWith(TEXT("restart_")))
        {
            TArray<uint8> Bytes;
            FString Error, ErrorCode;
            if (!CaseBytes(Case, Bytes, Error)) { AddError(Error); continue; }
            FMtoURestartMessage Message;
            bool bAccepted = false;
            if (Operation == TEXT("restart_request"))
                bAccepted = FMtoUProtocol::ParseRestartRequest(Bytes, Message, Error, &ErrorCode);
            else if (Operation == TEXT("restart_prepared"))
                bAccepted = FMtoUProtocol::ParseRestartPrepared(Bytes, Message, Error, &ErrorCode);
            else if (Operation == TEXT("restart_cancel"))
                bAccepted = FMtoUProtocol::ParseRestartCancel(Bytes, Message, Error, &ErrorCode);
            else if (Operation == TEXT("restart_state"))
                bAccepted = FMtoUProtocol::ParseRestartState(Bytes, Message, Error, &ErrorCode);
            TestEqual(*(Id + TEXT(" acceptance")), bAccepted, bExpectedAccepted);
            TestEqual(*(Id + TEXT(" close classification")), !bAccepted, bExpectedClose);
            if (!bAccepted)
            {
                TestEqual(*(Id + TEXT(" stable error code")), ErrorCode, Expected->GetStringField(TEXT("error_code")));
                if (Keywords) TestTrue(*(Id + TEXT(" diagnostic")), ContainsKeywords(Error, *Keywords));
            }
            else if (Operation == TEXT("restart_state"))
            {
                const TArray<uint8> Packet = FMtoUProtocol::EncodeRestartState(
                    Message.SessionId, Message.State, Message.Code, Message.Detail, Message.RestartToken);
                FMtoUFrameDecoder Decoder;
                Decoder.Append(Packet.GetData(), Packet.Num());
                TArray<uint8> RoundTrip;
                TestTrue(*(Id + TEXT(" encoded state")), Decoder.Pop(RoundTrip, Error) == EMtoUDecodeResult::Message);
                FMtoURestartMessage Decoded;
                TestTrue(*(Id + TEXT(" round trip")), FMtoUProtocol::ParseRestartState(RoundTrip, Decoded, Error));
                TestEqual(*(Id + TEXT(" code")), Decoded.Code, Message.Code);
                TestEqual(*(Id + TEXT(" detail")), Decoded.Detail, Message.Detail);
                TestEqual(*(Id + TEXT(" token")), Decoded.RestartToken, Message.RestartToken);
            }
            continue;
        }

        if (Operation == TEXT("unknown_type"))
        {
            // A type the protocol does not define, a retired one included. The
            // worker consults the same table before any mode or set check, so
            // the connection ends with INVALID_MESSAGE in every state; the
            // socket-level test pins that for realtime, linkage and a
            // two-object set.
            TArray<uint8> Bytes;
            {
                FString CaseError;
                if (!CaseBytes(Case, Bytes, CaseError))
                {
                    AddError(FString::Printf(TEXT("%s %s"), *Id, *CaseError));
                    continue;
                }
            }
            FString Type;
            FString TypeError;
            TestTrue(*FString::Printf(TEXT("%s names its type"), *Id),
                FMtoUProtocol::PeekType(Bytes, Type, TypeError));
            const bool bDefined = FMtoUProtocol::IsDefinedMessageType(Type);
            TestEqual(*FString::Printf(TEXT("%s acceptance"), *Id), bDefined, bExpectedAccepted);
            TestEqual(*FString::Printf(TEXT("%s close classification"), *Id), !bDefined, bExpectedClose);
            if (!bDefined)
            {
                TestEqual(*FString::Printf(TEXT("%s stable error code"), *Id),
                    FString(TEXT("INVALID_MESSAGE")), Expected->GetStringField(TEXT("error_code")));
                if (Keywords)
                {
                    TestTrue(*FString::Printf(TEXT("%s diagnostic keywords"), *Id),
                        ContainsKeywords(FMtoUProtocol::UndefinedTypeError(Type), *Keywords));
                }
            }
            continue;
        }

        if (Operation == TEXT("group"))
        {
            // A group is judged by a real linkage session: the identity checks
            // (mode, set and space revisions, the negotiated object set, the
            // issued evaluation) belong to the session, not the parser. The
            // case enters linkage over placed, paired Binding actors, answers
            // the evaluation the editor issued and captures what the session
            // sends, so the refusal the peer hears (its code, its kind and the
            // refused sample) is the one asserted.
            ++GroupCaseCount;
            TArray<TArray<uint8>> PayloadBytes;
            if (Case->HasField(TEXT("payloads")))
            {
                for (const TSharedPtr<FJsonValue>& PayloadValue : Case->GetArrayField(TEXT("payloads")))
                {
                    PayloadBytes.Add(JsonBytes(PayloadValue));
                }
            }
            else
            {
                TArray<uint8> Bytes;
                FString CaseError;
                if (!CaseBytes(Case, Bytes, CaseError))
                {
                    AddError(FString::Printf(TEXT("%s %s"), *Id, *CaseError));
                    continue;
                }
                PayloadBytes.Add(MoveTemp(Bytes));
            }
            FString Error;
            FString ErrorCode = TEXT("INVALID_MESSAGE");
            FString ErrorKind = TEXT("failure");
            bool bAccepted = false;
            FMtoUPoseGroupMessage Judged;
            TSharedPtr<FJsonObject> Refusal;
            FMtoUPoseGroupMessage First;
            bool bParseRefused = false;
            if (!FMtoUProtocol::ParseGroup(PayloadBytes[0], PayloadBytes[0].Num(), First, Error, &ErrorCode))
            {
                // The parser refused the message before any session saw it:
                // the worker answers with the default kind and no group
                // identity, because there is no parsed group to name.
                bParseRefused = true;
                const TArray<uint8> Wire = FMtoUProtocol::EncodeError(ErrorCode, Error);
                FMtoUFrameDecoder Decoder;
                Decoder.Append(Wire.GetData(), Wire.Num());
                TArray<uint8> WirePayload;
                FString DecodeError;
                TSharedPtr<FJsonObject> Reply;
                if (Decoder.Pop(WirePayload, DecodeError) == EMtoUDecodeResult::Message
                    && JsonObjectFromBytes(WirePayload, Reply))
                {
                    ErrorKind = Reply->GetStringField(TEXT("kind"));
                    TestFalse(*FString::Printf(TEXT("%s a parser refusal names no group"), *Id),
                        Reply->HasField(TEXT("eval_id")) || Reply->HasField(TEXT("sample_serial")));
                }
            }
            else
            {
                TArray<FString> SetObjects;
                if (Case->HasField(TEXT("negotiated_set")))
                {
                    for (const TSharedPtr<FJsonValue>& Object : Case->GetArrayField(TEXT("negotiated_set")))
                    {
                        SetObjects.Add(Object->AsString());
                    }
                }
                else
                {
                    SetObjects.Add(TEXT("character"));
                }
                FMtoUCorpusGroupHarness Harness;
                // The corpus's current mode revision is the one its accepted
                // group names; an older one is the stale-mode case.
                if (!Harness.Begin(*this, Id, First.SessionId, 4, SetObjects, First.EvalId))
                {
                    continue;
                }
                for (int32 Index = 0; Index < PayloadBytes.Num(); ++Index)
                {
                    FMtoUPoseGroupMessage Group;
                    if (Index == 0)
                    {
                        Group = First;
                    }
                    else if (!FMtoUProtocol::ParseGroup(
                            PayloadBytes[Index], PayloadBytes[Index].Num(), Group, Error, &ErrorCode))
                    {
                        AddError(FString::Printf(TEXT("%s payload %d is not parseable: %s"),
                            *Id, Index, *Error));
                        break;
                    }
                    Harness.Replies.Reset();
                    Harness.Session.StagePoseGroup(Group, FPlatformTime::Seconds());
                    FMtoUPoseGroupMessage Taken;
                    bAccepted = Harness.Session.TakeNextStagedGroup(Taken);
                    if (bAccepted && Index + 1 < PayloadBytes.Num())
                    {
                        // An earlier publication of the case was applied: the
                        // display confirms it, which closes the issue, so a
                        // repeat of that sample meets a cancelled target.
                        Harness.Session.NoteGroupApplied(Taken.EvalId, Taken.SampleSerial, true,
                            Taken.UeDisplayFrame, TArray<FMtoUAppliedComponent>(),
                            FString(), FPlatformTime::Seconds());
                        continue;
                    }
                    if (bAccepted)
                    {
                        Judged = MoveTemp(Taken);
                        break;
                    }
                    Refusal = Harness.LastError();
                    TestTrue(*FString::Printf(TEXT("%s the refusal reaches the peer"), *Id),
                        Refusal.IsValid());
                    if (Refusal.IsValid())
                    {
                        ErrorCode = Refusal->GetStringField(TEXT("code"));
                        ErrorKind = Refusal->GetStringField(TEXT("kind"));
                        Error = Refusal->GetStringField(TEXT("message")) + TEXT(" ")
                            + Refusal->GetStringField(TEXT("details"));
                        // The refusal names the sample it refused, so Maya
                        // frees exactly that slot.
                        TestEqual(*FString::Printf(TEXT("%s names the refused evaluation"), *Id),
                            Refusal->GetStringField(TEXT("eval_id")), Group.EvalId);
                        TestEqual(*FString::Printf(TEXT("%s names the refused sample"), *Id),
                            static_cast<int32>(Refusal->GetNumberField(TEXT("sample_serial"))),
                            Group.SampleSerial);
                    }
                    break;
                }
            }
            ++(bParseRefused ? GroupParseRefusedCount : GroupSessionJudgedCount);
            TestEqual(*FString::Printf(TEXT("%s acceptance"), *Id), bAccepted, bExpectedAccepted);
            // Every case of the group family is a per-message rejection: the
            // session answers with its stable code and keeps the connection
            // (protocol/README.md), so a refusal here never carries the
            // close-after flag.
            TestEqual(*FString::Printf(TEXT("%s close classification"), *Id), false, bExpectedClose);
            if (!bAccepted)
            {
                TestEqual(*FString::Printf(TEXT("%s stable error code"), *Id),
                    ErrorCode, Expected->GetStringField(TEXT("error_code")));
                if (Expected->HasField(TEXT("kind")))
                {
                    TestEqual(*FString::Printf(TEXT("%s error kind"), *Id),
                        ErrorKind, Expected->GetStringField(TEXT("kind")));
                }
                else
                {
                    AddError(FString::Printf(TEXT("%s is a rejected group case without an expected kind"), *Id));
                }
                if (Keywords)
                {
                    TestTrue(*FString::Printf(TEXT("%s diagnostic keywords"), *Id),
                        ContainsKeywords(Error, *Keywords));
                }
            }
            else if (Case->HasField(TEXT("expected_counts")))
            {
                const TSharedPtr<FJsonObject> Counts = Case->GetObjectField(TEXT("expected_counts"));
                TestEqual(*FString::Printf(TEXT("%s object row count"), *Id),
                    Judged.Objects.Num(),
                    static_cast<int32>(Counts->GetNumberField(TEXT("objects"))));
                if (Judged.Objects.Num() > 0)
                {
                    TestEqual(*FString::Printf(TEXT("%s first row transform count"), *Id),
                        Judged.Objects[0].Transforms.Num(),
                        static_cast<int32>(Counts->GetNumberField(TEXT("transforms"))));
                    TestEqual(*FString::Printf(TEXT("%s first row curve count"), *Id),
                        Judged.Objects[0].Curves.Num(),
                        static_cast<int32>(Counts->GetNumberField(TEXT("curves"))));
                }
            }
            continue;
        }

        if (Operation == TEXT("mode")
            || Operation == TEXT("leave_linkage"))
        {
            TArray<uint8> Bytes;
            {
                FString CaseError;
                if (!CaseBytes(Case, Bytes, CaseError))
                {
                    AddError(FString::Printf(TEXT("%s %s"), *Id, *CaseError));
                    continue;
                }
            }
            FString Error;
            FString ErrorCode = TEXT("INVALID_MESSAGE");
            bool bAccepted = false;
            FMtoUModeMessage Mode;
            FMtoULeaveLinkageMessage LeaveLinkage;
            if (Operation == TEXT("mode"))
            {
                bAccepted = FMtoUProtocol::ParseMode(Bytes, Mode, Error, &ErrorCode);
            }
            else
            {
                bAccepted = FMtoUProtocol::ParseLeaveLinkage(Bytes, LeaveLinkage, Error, &ErrorCode);
            }
            TestEqual(*FString::Printf(TEXT("%s acceptance"), *Id), bAccepted, bExpectedAccepted);
            // Every case of the mode and leave families is a per-message
            // rejection: the session answers with its stable code and keeps
            // the connection (protocol/README.md), so a refusal here never
            // carries the close-after flag.
            TestEqual(*FString::Printf(TEXT("%s close classification"), *Id), false, bExpectedClose);
            if (!bAccepted)
            {
                TestEqual(*FString::Printf(TEXT("%s stable error code"), *Id),
                    ErrorCode, Expected->GetStringField(TEXT("error_code")));
                if (Keywords)
                {
                    TestTrue(*FString::Printf(TEXT("%s diagnostic keywords"), *Id),
                        ContainsKeywords(Error, *Keywords));
                }
            }
            continue;
        }

        if (Operation == TEXT("frame"))
        {
            TArray<uint8> Bytes;
            {
                FString CaseError;
                if (!CaseBytes(Case, Bytes, CaseError))
                {
                    AddError(FString::Printf(TEXT("%s %s"), *Id, *CaseError));
                    continue;
                }
            }
            FMtoUFrameMessage Message;
            FString Error;
            FString ErrorCode;
            bool bStructural = true;
            bool bAccepted = FMtoUProtocol::ParseFrame(Bytes, Message, Error, &ErrorCode);
            if (bAccepted && Case->HasField(TEXT("expected_counts")))
            {
                const TSharedPtr<FJsonObject> Counts = Case->GetObjectField(TEXT("expected_counts"));
                TMap<FString, FIntPoint> ObjectCounts;
                const TSharedPtr<FJsonObject>* Objects = nullptr;
                if (Counts->TryGetObjectField(TEXT("objects"), Objects))
                {
                    for (const TPair<FString, TSharedPtr<FJsonValue>>& Object : (*Objects)->Values)
                    {
                        const TSharedPtr<FJsonObject> Row = Object.Value->AsObject();
                        ObjectCounts.Add(Object.Key, FIntPoint(
                            static_cast<int32>(Row->GetNumberField(TEXT("transforms"))),
                            static_cast<int32>(Row->GetNumberField(TEXT("curves")))));
                    }
                }
                bAccepted = FMtoUProtocol::ValidateFrame(
                    Message,
                    static_cast<int32>(Counts->GetNumberField(TEXT("transforms"))),
                    static_cast<int32>(Counts->GetNumberField(TEXT("curves"))),
                    Error,
                    bStructural,
                    &ObjectCounts);
            }
            TestEqual(*FString::Printf(TEXT("%s acceptance"), *Id), bAccepted, bExpectedAccepted);
            TestEqual(*FString::Printf(TEXT("%s close classification"), *Id),
                !bAccepted && bStructural, bExpectedClose);
            if (!bAccepted)
            {
                TestEqual(*FString::Printf(TEXT("%s stable error code"), *Id),
                    ErrorCode, Expected->GetStringField(TEXT("error_code")));
                if (ErrorCode == TEXT("PROTOCOL_VERSION_MISMATCH"))
                {
                    JudgeVersionRefusal(Id, ErrorCode, Error);
                }
                if (Keywords)
                {
                    TestTrue(*FString::Printf(TEXT("%s diagnostic keywords"), *Id),
                        ContainsKeywords(Error, *Keywords));
                }
            }
            continue;
        }

        if (Operation == TEXT("hello_ack") || Operation == TEXT("ready") || Operation == TEXT("error")
            || Operation == TEXT("cache_ready") || Operation == TEXT("cache_playing")
            || Operation == TEXT("cache_progress")
            || Operation == TEXT("cache_complete") || Operation == TEXT("cache_stopped")
            || Operation == TEXT("cache_paused") || Operation == TEXT("cache_resumed")
            || Operation == TEXT("cache_seeked") || Operation == TEXT("cache_looped")
            || Operation == TEXT("cache_loop_changed")
            || Operation == TEXT("cache_cleared") || Operation == TEXT("realtime_metrics"))
        {
            const TSharedPtr<FJsonObject> Source = Case->GetObjectField(TEXT("payload"));
            TArray<uint8> PacketBytes;
            if (Operation == TEXT("ready"))
            {
                auto Names = [&](const TCHAR* Field)
                {
                    TArray<FName> Result;
                    for (const TSharedPtr<FJsonValue>& Value : Source->GetArrayField(Field))
                    {
                        Result.Add(FName(*Value->AsString()));
                    }
                    return Result;
                };
                TArray<FString> Remaps;
                for (const TSharedPtr<FJsonValue>& Value : Source->GetArrayField(TEXT("bone_name_remaps")))
                {
                    Remaps.Add(Value->AsString());
                }
                PacketBytes = FMtoUProtocol::EncodeReady(
                    Names(TEXT("missing_in_unreal")),
                    Names(TEXT("missing_in_maya")),
                    Remaps,
                    Source->GetStringField(TEXT("workflow")),
                    static_cast<int32>(Source->GetNumberField(TEXT("target_morph_count"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("accepted_morph_count"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("revision"))),
                    Source->HasField(TEXT("session_id"))
                        ? static_cast<int32>(Source->GetNumberField(TEXT("session_id")))
                        : INDEX_NONE,
                    Source->HasField(TEXT("object_id"))
                        ? Source->GetStringField(TEXT("object_id"))
                        : FString(),
                    Source->HasField(TEXT("set_revision"))
                        ? static_cast<int32>(Source->GetNumberField(TEXT("set_revision")))
                        : INDEX_NONE,
                    Source->HasField(TEXT("space_revision"))
                        ? static_cast<int32>(Source->GetNumberField(TEXT("space_revision")))
                        : INDEX_NONE,
                    Source->GetStringField(TEXT("target_instance_id")));
            }
            else if (Operation == TEXT("hello_ack"))
            {
                // The greeting answer carries the session identity, the
                // declared capabilities, the explicitly selected target and
                // the common space both sides must match.
                const TSharedPtr<FJsonObject> Capabilities =
                    Source->GetObjectField(TEXT("capabilities"));
                TArray<FMtoUHelloTarget> Targets;
                for (const TSharedPtr<FJsonValue>& Value : Source->GetArrayField(TEXT("targets")))
                {
                    const TSharedPtr<FJsonObject> Row = Value->AsObject();
                    FMtoUHelloTarget& Target = Targets.AddDefaulted_GetRef();
                    Target.ObjectId = Row->GetStringField(TEXT("object_id"));
                    Target.Kind = Row->GetStringField(TEXT("kind"));
                    Target.BindingPath = Row->GetStringField(TEXT("binding_path"));
                    Target.Generation = Row->GetStringField(TEXT("generation"));
                }
                const TSharedPtr<FJsonObject> Space = Source->GetObjectField(TEXT("space"));
                const auto Capability = [&](const TCHAR* Name)
                {
                    return !Capabilities.IsValid() || !Capabilities->HasField(Name)
                        || Capabilities->GetBoolField(Name);
                };
                bool bRealtimeMetrics = false;
                Capabilities->TryGetBoolField(TEXT("realtime_metrics"), bRealtimeMetrics);
                PacketBytes = FMtoUProtocol::EncodeHelloAck(
                    static_cast<int32>(Source->GetNumberField(TEXT("session_id"))),
                    Capability(TEXT("linkage")),
                    Capability(TEXT("cache")),
                    Capability(TEXT("model")),
                    Targets,
                    Space.IsValid()
                        ? static_cast<int32>(Space->GetNumberField(TEXT("space_revision")))
                        : 1,
                    Space.IsValid() ? Space->GetObjectField(TEXT("anchor")) : nullptr,
                    Source->GetStringField(TEXT("source_instance_id")), bRealtimeMetrics);
            }
            else if (Operation == TEXT("realtime_metrics"))
            {
                double ApplyMs = 0.0;
                const bool bHasApplication = Source->TryGetNumberField(TEXT("apply_ms"), ApplyMs);
                PacketBytes = FMtoUProtocol::EncodeRealtimeMetrics(
                    static_cast<int32>(Source->GetNumberField(TEXT("session_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("set_revision"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("editor_fps"))),
                    bHasApplication ? TOptional<double>(ApplyMs) : TOptional<double>());
            }
            else if (Operation == TEXT("mode_state"))
            {
                const TSharedPtr<FJsonObject>* Anchor = nullptr;
                PacketBytes = FMtoUProtocol::EncodeModeState(
                    static_cast<int32>(Source->GetNumberField(TEXT("session_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("mode_revision"))),
                    Source->GetStringField(TEXT("mode")),
                    Source->GetStringField(TEXT("control")),
                    Source->GetStringField(TEXT("detail")),
                    Source->TryGetObjectField(TEXT("anchor"), Anchor) ? *Anchor : nullptr);
            }
            else if (Operation == TEXT("camera_time"))
            {
                FMtoUCameraTimeTarget Target;
                Target.EvalId = Source->GetStringField(TEXT("eval_id"));
                Target.EvalSerial = static_cast<int32>(Source->GetNumberField(TEXT("eval_serial")));
                Target.TransportSerial =
                    static_cast<int32>(Source->GetNumberField(TEXT("transport_serial")));
                Target.FrameSerial = static_cast<int32>(Source->GetNumberField(TEXT("frame_serial")));
                const TSharedPtr<FJsonObject> Time = Source->GetObjectField(TEXT("time"));
                if (Time.IsValid())
                {
                    Target.DisplayFrame = Time->GetNumberField(TEXT("display_frame"));
                    Target.Seconds = Time->HasField(TEXT("seconds"))
                        ? Time->GetNumberField(TEXT("seconds"))
                        : 0.0;
                    const TSharedPtr<FJsonObject> DisplayRate =
                        Time->GetObjectField(TEXT("display_rate"));
                    const TSharedPtr<FJsonObject> TickResolution =
                        Time->GetObjectField(TEXT("tick_resolution"));
                    const TSharedPtr<FJsonObject> PlaybackRange =
                        Time->GetObjectField(TEXT("playback_range"));
                    if (DisplayRate.IsValid())
                    {
                        Target.DisplayRateNumerator =
                            static_cast<int32>(DisplayRate->GetNumberField(TEXT("numerator")));
                        Target.DisplayRateDenominator =
                            static_cast<int32>(DisplayRate->GetNumberField(TEXT("denominator")));
                    }
                    if (TickResolution.IsValid())
                    {
                        Target.TickNumerator =
                            static_cast<int32>(TickResolution->GetNumberField(TEXT("numerator")));
                        Target.TickDenominator =
                            static_cast<int32>(TickResolution->GetNumberField(TEXT("denominator")));
                    }
                    if (PlaybackRange.IsValid())
                    {
                        Target.PlaybackRangeStart =
                            static_cast<int32>(PlaybackRange->GetNumberField(TEXT("start")));
                        Target.PlaybackRangeEnd =
                            static_cast<int32>(PlaybackRange->GetNumberField(TEXT("end")));
                    }
                }
                const TSharedPtr<FJsonObject> Cut = Source->GetObjectField(TEXT("cut"));
                if (Cut.IsValid())
                {
                    Target.CutStage = Cut->GetStringField(TEXT("stage"));
                    Target.CutName = Cut->GetStringField(TEXT("name"));
                }
                Target.Camera = Source->GetObjectField(TEXT("camera"));
                Target.Gate = Source->GetObjectField(TEXT("gate"));
                PacketBytes = FMtoUProtocol::EncodeCameraTime(
                    static_cast<int32>(Source->GetNumberField(TEXT("session_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("set_revision"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("mode_revision"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("space_revision"))),
                    Target);
            }
            else if (Operation == TEXT("applied"))
            {
                TArray<FMtoUAppliedComponent> Components;
                for (const TSharedPtr<FJsonValue>& Value : Source->GetArrayField(TEXT("components")))
                {
                    const TSharedPtr<FJsonObject> Row = Value->AsObject();
                    if (!Row)
                    {
                        continue;
                    }
                    FMtoUAppliedComponent& Component = Components.AddDefaulted_GetRef();
                    Component.ObjectId = Row->GetStringField(TEXT("object_id"));
                    Component.BoneCount = static_cast<int32>(Row->GetNumberField(TEXT("bones")));
                    Component.MorphCount = static_cast<int32>(Row->GetNumberField(TEXT("morphs")));
                    Component.PartCount = static_cast<int32>(Row->GetNumberField(TEXT("parts")));
                }
                PacketBytes = FMtoUProtocol::EncodeApplied(
                    static_cast<int32>(Source->GetNumberField(TEXT("session_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("mode_revision"))),
                    Source->GetStringField(TEXT("eval_id")),
                    static_cast<int32>(Source->GetNumberField(TEXT("sample_serial"))),
                    Source->GetBoolField(TEXT("applied")),
                    Source->GetNumberField(TEXT("applied_display_frame")),
                    Source->GetNumberField(TEXT("lag_seconds")),
                    Components,
                    Source->HasField(TEXT("reason")) ? Source->GetStringField(TEXT("reason")) : FString());
            }
            else if (Operation == TEXT("cache_ready"))
            {
                PacketBytes = FMtoUProtocol::EncodeCacheReady(
                    static_cast<int32>(Source->GetNumberField(TEXT("upload_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("revision"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("frame_count"))));
            }
            else if (Operation == TEXT("cache_playing"))
            {
                PacketBytes = FMtoUProtocol::EncodeCachePlaying(
                    static_cast<int32>(Source->GetNumberField(TEXT("upload_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("play_id"))),
                    Source->GetBoolField(TEXT("loop")));
            }
            else if (Operation == TEXT("cache_progress"))
            {
                PacketBytes = FMtoUProtocol::EncodeCacheProgress(
                    static_cast<int32>(Source->GetNumberField(TEXT("play_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("applied"))));
            }
            else if (Operation == TEXT("cache_paused") || Operation == TEXT("cache_resumed"))
            {
                // A pose-less pause omits the source frame instead of naming one.
                const int32 SourceFrame = Source->HasField(TEXT("source_frame"))
                    ? static_cast<int32>(Source->GetNumberField(TEXT("source_frame")))
                    : INDEX_NONE;
                const int32 PlayId = static_cast<int32>(Source->GetNumberField(TEXT("play_id")));
                const int32 AppliedFrames =
                    static_cast<int32>(Source->GetNumberField(TEXT("applied_frames")));
                PacketBytes = Operation == TEXT("cache_paused")
                    ? FMtoUProtocol::EncodeCachePaused(PlayId, AppliedFrames, SourceFrame)
                    : FMtoUProtocol::EncodeCacheResumed(PlayId, AppliedFrames, SourceFrame);
            }
            else if (Operation == TEXT("cache_seeked"))
            {
                PacketBytes = FMtoUProtocol::EncodeCacheSeeked(
                    static_cast<int32>(Source->GetNumberField(TEXT("play_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("source_frame"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("applied_frames"))));
            }
            else if (Operation == TEXT("cache_looped"))
            {
                PacketBytes = FMtoUProtocol::EncodeCacheLooped(
                    static_cast<int32>(Source->GetNumberField(TEXT("play_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("round"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("source_frame"))));
            }
            else if (Operation == TEXT("cache_loop_changed"))
            {
                PacketBytes = FMtoUProtocol::EncodeCacheLoopChanged(
                    static_cast<int32>(Source->GetNumberField(TEXT("play_id"))),
                    Source->GetBoolField(TEXT("loop")));
            }
            else if (Operation == TEXT("cache_complete"))
            {
                PacketBytes = FMtoUProtocol::EncodeCacheComplete(
                    static_cast<int32>(Source->GetNumberField(TEXT("play_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("applied_frame_count"))),
                    Source->GetNumberField(TEXT("elapsed_seconds")),
                    Source->GetStringField(TEXT("scope")) == TEXT("cache"),
                    static_cast<int32>(Source->GetNumberField(TEXT("start_frame"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("end_frame"))));
            }
            else if (Operation == TEXT("cache_stopped"))
            {
                PacketBytes = FMtoUProtocol::EncodeCacheStopped(
                    static_cast<int32>(Source->GetNumberField(TEXT("play_id"))));
            }
            else if (Operation == TEXT("cache_cleared"))
            {
                PacketBytes = FMtoUProtocol::EncodeCacheCleared(
                    static_cast<int32>(Source->GetNumberField(TEXT("upload_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("play_id"))),
                    static_cast<int32>(Source->GetNumberField(TEXT("clear_id"))));
            }
            else
            {
                // Cache-operation errors may echo the owning identity; the
                // encoder forwards it so the corpus pins the scoped shape.
                const int32 EchoUploadId = Source->HasField(TEXT("upload_id"))
                    ? static_cast<int32>(Source->GetNumberField(TEXT("upload_id")))
                    : INDEX_NONE;
                const int32 EchoPlayId = Source->HasField(TEXT("play_id"))
                    ? static_cast<int32>(Source->GetNumberField(TEXT("play_id")))
                    : INDEX_NONE;
                // `kind` is optional in the payload and reads as a failure; a
                // refused group repeats its evaluation and sample.
                FString PayloadKind;
                const ESendErrorKind PayloadErrorKind =
                    Source->TryGetStringField(TEXT("kind"), PayloadKind)
                        && PayloadKind == TEXT("scheduling")
                    ? ESendErrorKind::Scheduling
                    : ESendErrorKind::Failure;
                PacketBytes = FMtoUProtocol::EncodeError(
                    Source->GetStringField(TEXT("code")),
                    Source->GetStringField(TEXT("message")),
                    Source->GetStringField(TEXT("details")),
                    EchoUploadId,
                    EchoPlayId,
                    PayloadErrorKind,
                    Source->HasField(TEXT("eval_id"))
                        ? Source->GetStringField(TEXT("eval_id"))
                        : FString(),
                    Source->HasField(TEXT("sample_serial"))
                        ? static_cast<int32>(Source->GetNumberField(TEXT("sample_serial")))
                        : INDEX_NONE);
            }
            FMtoUFrameDecoder Decoder;
            TArray<uint8> Reply;
            FString Error;
            Decoder.Append(PacketBytes.GetData(), PacketBytes.Num());
            TestTrue(*FString::Printf(TEXT("%s encoder produces one framed reply"), *Id),
                Decoder.Pop(Reply, Error) == EMtoUDecodeResult::Message);
            TSharedPtr<FJsonObject> Encoded;
            TestTrue(*FString::Printf(TEXT("%s encoder produces JSON"), *Id),
                JsonObjectFromBytes(Reply, Encoded));
            if (Encoded.IsValid())
            {
                TestEqual(*FString::Printf(TEXT("%s reply type"), *Id),
                    Encoded->GetStringField(TEXT("type")), Operation);
                TArray<const TCHAR*> RequiredFields;
                if (Operation == TEXT("ready"))
                {
                    RequiredFields = {
                        TEXT("revision"),
                        TEXT("missing_in_unreal"), TEXT("missing_in_maya"),
                        TEXT("bone_name_remaps"), TEXT("workflow"),
                        TEXT("target_morph_count"), TEXT("accepted_morph_count"),
                        TEXT("object_id"), TEXT("target_instance_id")};
                }
                else if (Operation == TEXT("error"))
                {
                    RequiredFields = {
                        TEXT("code"), TEXT("message"), TEXT("details"), TEXT("kind")};
                }
                else if (Operation == TEXT("cache_cleared"))
                {
                    RequiredFields = {TEXT("upload_id"), TEXT("play_id"), TEXT("clear_id")};
                }
                else if (Operation == TEXT("cache_playing"))
                {
                    RequiredFields = {TEXT("upload_id"), TEXT("play_id"), TEXT("loop")};
                }
                else if (Operation == TEXT("cache_progress"))
                {
                    RequiredFields = {TEXT("play_id"), TEXT("applied")};
                }
                else if (Operation == TEXT("cache_paused") || Operation == TEXT("cache_resumed"))
                {
                    RequiredFields = {TEXT("play_id"), TEXT("applied_frames")};
                }
                else if (Operation == TEXT("cache_seeked"))
                {
                    RequiredFields = {TEXT("play_id"), TEXT("source_frame"), TEXT("applied_frames")};
                }
                else if (Operation == TEXT("cache_looped"))
                {
                    RequiredFields = {TEXT("play_id"), TEXT("round"), TEXT("source_frame")};
                }
                else if (Operation == TEXT("cache_loop_changed"))
                {
                    RequiredFields = {TEXT("play_id"), TEXT("loop")};
                }
                else if (Operation == TEXT("cache_complete"))
                {
                    RequiredFields = {TEXT("play_id"), TEXT("applied_frame_count"),
                        TEXT("elapsed_seconds"), TEXT("scope"), TEXT("start_frame"),
                        TEXT("end_frame")};
                }
                else if (Operation == TEXT("cache_stopped"))
                {
                    RequiredFields = {TEXT("play_id")};
                }
                else if (Operation == TEXT("hello_ack"))
                {
                    RequiredFields = {TEXT("source_instance_id"), TEXT("version"), TEXT("session_id"), TEXT("capabilities"),
                        TEXT("targets"), TEXT("space"), TEXT("ue_host_version"), TEXT("ue_plugin_version")};
                }
                else if (Operation == TEXT("realtime_metrics"))
                {
                    RequiredFields = {TEXT("session_id"), TEXT("set_revision"), TEXT("editor_fps")};
                    for (const TCHAR* Field : RequiredFields)
                    {
                        TestEqual(*(Id + TEXT(" encodes ") + Field),
                            Encoded->GetNumberField(Field), Source->GetNumberField(Field));
                    }
                    double ApplyMs = 0.0;
                    const bool bHasApplication = Encoded->TryGetNumberField(TEXT("apply_ms"), ApplyMs);
                    TestEqual(*(Id + TEXT(" application sample presence")),
                        bHasApplication, Source->HasField(TEXT("apply_ms")));
                    if (bHasApplication)
                    {
                        TestEqual(*(Id + TEXT(" application sample")),
                            ApplyMs, Source->GetNumberField(TEXT("apply_ms")));
                    }
                }
                else if (Operation == TEXT("mode_state"))
                {
                    RequiredFields = {TEXT("session_id"), TEXT("mode_revision"), TEXT("mode"),
                        TEXT("control"), TEXT("detail")};
                }
                else if (Operation == TEXT("camera_time"))
                {
                    RequiredFields = {TEXT("session_id"), TEXT("set_revision"),
                        TEXT("mode_revision"), TEXT("space_revision"), TEXT("eval_id"),
                        TEXT("eval_serial"), TEXT("transport_serial"), TEXT("frame_serial"),
                        TEXT("time"), TEXT("camera"), TEXT("gate")};
                }
                else if (Operation == TEXT("applied"))
                {
                    RequiredFields = {TEXT("session_id"), TEXT("mode_revision"), TEXT("eval_id"),
                        TEXT("sample_serial"), TEXT("applied"), TEXT("applied_display_frame"),
                        TEXT("lag_seconds"), TEXT("components"), TEXT("reason")};
                }
                else
                {
                    RequiredFields = {TEXT("upload_id"), TEXT("revision"), TEXT("frame_count")};
                }
                for (const TCHAR* Field : RequiredFields)
                {
                    TestTrue(*FString::Printf(TEXT("%s required field %s"), *Id, Field),
                        Encoded->HasField(Field));
                }
                if (Operation == TEXT("ready")
                    || Operation == TEXT("cache_ready"))
                {
                    TestEqual(*FString::Printf(TEXT("%s echoes the negotiated revision"), *Id),
                        static_cast<int32>(Encoded->GetNumberField(TEXT("revision"))),
                        static_cast<int32>(Source->GetNumberField(TEXT("revision"))));
                }
                if (Operation == TEXT("ready"))
                {
                    TestEqual(*(Id + TEXT(" actual target identity")),
                        Encoded->GetStringField(TEXT("target_instance_id")),
                        Source->GetStringField(TEXT("target_instance_id")));
                    // v10 echoes the negotiated identity so a peer can refuse
                    // a reply that belongs to another session or object set.
                    for (const TCHAR* IdentityField : {TEXT("session_id"), TEXT("set_revision"),
                            TEXT("space_revision")})
                    {
                        if (Source->HasField(IdentityField))
                        {
                            TestEqual(
                                *FString::Printf(TEXT("%s echoes %s"), *Id, IdentityField),
                                static_cast<int32>(Encoded->GetNumberField(IdentityField)),
                                static_cast<int32>(Source->GetNumberField(IdentityField)));
                        }
                    }
                    if (Source->HasField(TEXT("object_id")))
                    {
                        TestEqual(*FString::Printf(TEXT("%s echoes object_id"), *Id),
                            Encoded->GetStringField(TEXT("object_id")),
                            Source->GetStringField(TEXT("object_id")));
                    }
                }
                if (Operation == TEXT("hello_ack"))
                {
                    const TSharedPtr<FJsonObject> Capabilities = Encoded->GetObjectField(TEXT("capabilities"));
                    bool bExpectedMetrics = false;
                    Source->GetObjectField(TEXT("capabilities"))->TryGetBoolField(
                        TEXT("realtime_metrics"), bExpectedMetrics);
                    bool bActualMetrics = false;
                    Capabilities->TryGetBoolField(TEXT("realtime_metrics"), bActualMetrics);
                    TestEqual(*(Id + TEXT(" sends the negotiated capability")),
                        bActualMetrics, bExpectedMetrics);
                    TestEqual(*(Id + TEXT(" reports the running editor version")),
                        Encoded->GetStringField(TEXT("ue_host_version")), FEngineVersion::Current().ToString());
                    TestEqual(*(Id + TEXT(" reports the loaded plugin version")),
                        Encoded->GetStringField(TEXT("ue_plugin_version")), FMtoUProtocol::PluginVersionName());
                    TestEqual(*(Id + TEXT(" Source instance identity")),
                        Encoded->GetStringField(TEXT("source_instance_id")),
                        Source->GetStringField(TEXT("source_instance_id")));
                    TestEqual(*FString::Printf(TEXT("%s declares the adapter version"), *Id),
                        static_cast<int32>(Encoded->GetNumberField(TEXT("version"))),
                        FMtoUProtocol::Version);
                    const TArray<TSharedPtr<FJsonValue>>& Targets =
                        Encoded->GetArrayField(TEXT("targets"));
                    const TArray<TSharedPtr<FJsonValue>>& SourceTargets =
                        Source->GetArrayField(TEXT("targets"));
                    TestEqual(*FString::Printf(TEXT("%s target count"), *Id),
                        Targets.Num(), SourceTargets.Num());
                    for (int32 Index = 0; Index < FMath::Min(Targets.Num(), SourceTargets.Num()); ++Index)
                    {
                        for (const TCHAR* Field : {TEXT("object_id"), TEXT("kind"),
                                TEXT("binding_path"), TEXT("generation")})
                        {
                            TestEqual(*FString::Printf(TEXT("%s echoes target %d %s"), *Id, Index, Field),
                                Targets[Index]->AsObject()->GetStringField(Field),
                                SourceTargets[Index]->AsObject()->GetStringField(Field));
                        }
                    }
                    TestEqual(*FString::Printf(TEXT("%s echoes the space revision"), *Id),
                        static_cast<int32>(
                            Encoded->GetObjectField(TEXT("space"))->GetNumberField(TEXT("space_revision"))),
                        static_cast<int32>(
                            Source->GetObjectField(TEXT("space"))->GetNumberField(TEXT("space_revision"))));
                }
                if (Operation == TEXT("mode_state") && Source->HasField(TEXT("anchor")))
                {
                    const TArray<TSharedPtr<FJsonValue>>& Location =
                        Encoded->GetObjectField(TEXT("anchor"))->GetArrayField(TEXT("location_cm"));
                    const TArray<TSharedPtr<FJsonValue>>& SourceLocation =
                        Source->GetObjectField(TEXT("anchor"))->GetArrayField(TEXT("location_cm"));
                    TestEqual(*FString::Printf(TEXT("%s names the anchor location"), *Id),
                        Location.Num(), SourceLocation.Num());
                    for (int32 Index = 0; Index < FMath::Min(Location.Num(), SourceLocation.Num()); ++Index)
                    {
                        TestEqual(*FString::Printf(TEXT("%s anchor location %d"), *Id, Index),
                            Location[Index]->AsNumber(), SourceLocation[Index]->AsNumber());
                    }
                    const TSharedPtr<FJsonObject> Rotation =
                        Encoded->GetObjectField(TEXT("anchor"))->GetObjectField(TEXT("rotation_deg"));
                    const TSharedPtr<FJsonObject> SourceRotation =
                        Source->GetObjectField(TEXT("anchor"))->GetObjectField(TEXT("rotation_deg"));
                    for (const TCHAR* Field : {TEXT("roll"), TEXT("pitch"), TEXT("yaw")})
                    {
                        TestEqual(*FString::Printf(TEXT("%s anchor %s"), *Id, Field),
                            Rotation->GetNumberField(Field), SourceRotation->GetNumberField(Field));
                    }
                }
                if (Operation == TEXT("camera_time"))
                {
                    const TSharedPtr<FJsonObject> Time = Encoded->GetObjectField(TEXT("time"));
                    const TSharedPtr<FJsonObject> SourceTime =
                        Source->GetObjectField(TEXT("time"));
                    TestEqual(*FString::Printf(TEXT("%s carries the display frame"), *Id),
                        Time->GetNumberField(TEXT("display_frame")),
                        SourceTime->GetNumberField(TEXT("display_frame")));
                    TestEqual(*FString::Printf(TEXT("%s carries the playback range start"), *Id),
                        static_cast<int32>(
                            Time->GetObjectField(TEXT("playback_range"))->GetNumberField(TEXT("start"))),
                        static_cast<int32>(
                            SourceTime->GetObjectField(TEXT("playback_range"))->GetNumberField(TEXT("start"))));
                    TestEqual(*FString::Printf(TEXT("%s echoes the evaluation identity"), *Id),
                        Encoded->GetStringField(TEXT("eval_id")),
                        Source->GetStringField(TEXT("eval_id")));
                }
                if (Operation == TEXT("applied"))
                {
                    TestEqual(*FString::Printf(TEXT("%s echoes the evaluation identity"), *Id),
                        Encoded->GetStringField(TEXT("eval_id")),
                        Source->GetStringField(TEXT("eval_id")));
                    TestEqual(*FString::Printf(TEXT("%s reports the applied flag"), *Id),
                        Encoded->GetBoolField(TEXT("applied")),
                        Source->GetBoolField(TEXT("applied")));
                    const TArray<TSharedPtr<FJsonValue>>& Components =
                        Encoded->GetArrayField(TEXT("components"));
                    const TArray<TSharedPtr<FJsonValue>>& SourceComponents =
                        Source->GetArrayField(TEXT("components"));
                    TestEqual(*FString::Printf(TEXT("%s component row count"), *Id),
                        Components.Num(), SourceComponents.Num());
                    if (Components.Num() > 0 && SourceComponents.Num() > 0)
                    {
                        const TSharedPtr<FJsonObject> Row = Components[0]->AsObject();
                        const TSharedPtr<FJsonObject> SourceRow = SourceComponents[0]->AsObject();
                        // A component row mixes string and numeric fields.
                        const auto RowText = [](const TSharedPtr<FJsonObject>& Object,
                            const TCHAR* Field)
                        {
                            const TSharedPtr<FJsonValue> Value = Object->TryGetField(Field);
                            if (!Value.IsValid())
                            {
                                return FString(TEXT("<missing>"));
                            }
                            return Value->Type == EJson::String
                                ? Value->AsString()
                                : FString::Printf(TEXT("%.0f"), Value->AsNumber());
                        };
                        for (const TCHAR* Field : {TEXT("object_id"), TEXT("bones"),
                                TEXT("morphs"), TEXT("parts")})
                        {
                            TestEqual(*FString::Printf(TEXT("%s first row %s"), *Id, Field),
                                RowText(Row, Field), RowText(SourceRow, Field));
                        }
                    }
                }
                if (Operation == TEXT("error"))
                {
                    for (const TCHAR* IdentityField : {TEXT("upload_id"), TEXT("play_id")})
                    {
                        if (Source->HasField(IdentityField))
                        {
                            TestEqual(
                                *FString::Printf(TEXT("%s echoes %s"), *Id, IdentityField),
                                static_cast<int32>(Encoded->GetNumberField(IdentityField)),
                                static_cast<int32>(Source->GetNumberField(IdentityField)));
                        }
                    }
                    // Every error names its kind: the payload's, or a failure
                    // when the payload names none.
                    FString ExpectedKind = TEXT("failure");
                    Source->TryGetStringField(TEXT("kind"), ExpectedKind);
                    FString EncodedKind;
                    TestTrue(*FString::Printf(TEXT("%s names its kind"), *Id),
                        Encoded->TryGetStringField(TEXT("kind"), EncodedKind));
                    TestEqual(*FString::Printf(TEXT("%s kind"), *Id), EncodedKind, ExpectedKind);
                    // The refused group's identity travels with the error.
                    for (const TCHAR* GroupField : {TEXT("eval_id"), TEXT("sample_serial")})
                    {
                        TestEqual(
                            *FString::Printf(TEXT("%s carries %s only when the payload does"), *Id, GroupField),
                            Encoded->HasField(GroupField), Source->HasField(GroupField));
                    }
                    if (Source->HasField(TEXT("eval_id")))
                    {
                        TestEqual(*FString::Printf(TEXT("%s echoes eval_id"), *Id),
                            Encoded->GetStringField(TEXT("eval_id")),
                            Source->GetStringField(TEXT("eval_id")));
                    }
                    if (Source->HasField(TEXT("sample_serial")))
                    {
                        TestEqual(*FString::Printf(TEXT("%s echoes sample_serial"), *Id),
                            static_cast<int32>(Encoded->GetNumberField(TEXT("sample_serial"))),
                            static_cast<int32>(Source->GetNumberField(TEXT("sample_serial"))));
                    }
                }
            }
            continue;
        }

        if (Operation.StartsWith(TEXT("cache_")))
        {
            TArray<uint8> Bytes;
            {
                FString CaseError;
                if (!CaseBytes(Case, Bytes, CaseError))
                {
                    AddError(FString::Printf(TEXT("%s %s"), *Id, *CaseError));
                    continue;
                }
            }
            FString Error;
            FString ErrorCode = TEXT("INVALID_MESSAGE");
            bool bAccepted = false;

            FMtoUCacheCommand Command;
            bool bCommandKnown = true;
            if (Operation == TEXT("cache_enter"))
            {
                Command.Kind = FMtoUCacheCommand::EKind::Enter;
                bAccepted = FMtoUProtocol::ParseCacheEnter(Bytes, Error);
            }
            else if (Operation == TEXT("cache_begin"))
            {
                Command.Kind = FMtoUCacheCommand::EKind::Begin;
                bAccepted = FMtoUProtocol::ParseCacheBegin(Bytes, Command.Begin, Error, ErrorCode);
            }
            else if (Operation == TEXT("cache_frame"))
            {
                Command.Kind = FMtoUCacheCommand::EKind::Frame;
                bAccepted = FMtoUProtocol::ParseCacheFrame(
                    Bytes,
                    INDEX_NONE,
                    INDEX_NONE,
                    Command.Index,
                    Command.Frame,
                    Error,
                    &ErrorCode);
            }
            else if (Operation == TEXT("cache_end"))
            {
                Command.Kind = FMtoUCacheCommand::EKind::End;
                bAccepted = FMtoUProtocol::ParseCacheEnd(Bytes, Error);
            }
            else if (Operation == TEXT("cache_clear"))
            {
                Command.Kind = FMtoUCacheCommand::EKind::Clear;
                bAccepted = FMtoUProtocol::ParseCacheClear(Bytes, Command.ClearId, Error);
            }
            else
            {
                bCommandKnown = false;
            }

            // State-sensitive cases run against a seeded transient cache
            // session so the corpus pins Unreal's session semantics too.
            const FString SessionMode = Case->HasField(TEXT("session"))
                ? Case->GetStringField(TEXT("session"))
                : FString();
            if (bCommandKnown && !SessionMode.IsEmpty())
            {
                double FakeNow = 100.0;
                FMtoUCacheSession Session;
                Session.SetClock([&FakeNow]() { return FakeNow; });
                Session.BeginSession({1, 0, Case->HasField(TEXT("negotiated_revision"))
                    ? static_cast<int32>(Case->GetNumberField(TEXT("negotiated_revision")))
                    : 7});
                if (SessionMode == TEXT("uploaded"))
                {
                    FMtoUCacheCommand SeedBegin;
                    SeedBegin.Kind = FMtoUCacheCommand::EKind::Begin;
                    SeedBegin.Begin.UploadId = 1;
                    SeedBegin.Begin.Revision = SessionMode == TEXT("uploaded")
                        ? (Case->HasField(TEXT("negotiated_revision"))
                            ? static_cast<int32>(Case->GetNumberField(TEXT("negotiated_revision")))
                            : 7)
                        : 7;
                    SeedBegin.Begin.Fps = 30.0;
                    SeedBegin.Begin.StartFrame = 0;
                    SeedBegin.Begin.EndFrame = 0;
                    SeedBegin.Begin.FrameCount = 1;
                    SeedBegin.Begin.PayloadSize = 96;
                    FMtoUCacheCommand SeedFrame =
                        MakeCachedFrameCommand(0, 1.0f, 64);
                    FMtoUCacheCommand SeedEnd;
                    SeedEnd.Kind = FMtoUCacheCommand::EKind::End;
                    TestTrue(*FString::Printf(TEXT("%s seeds an uploaded session"), *Id),
                        Session.HandleCommand(SeedBegin).bAccepted
                        && Session.HandleCommand(SeedFrame).bAccepted
                        && Session.HandleCommand(SeedEnd).bAccepted);
                }
                ErrorCode = TEXT("");
                const FMtoUCacheTransition Result = Session.HandleCommand(Command);
                bAccepted = Result.bAccepted;
                ErrorCode = Result.ErrorCode;
                Error = Result.Details;
                if (!bAccepted && ErrorCode.IsEmpty())
                {
                    ErrorCode = TEXT("INVALID_MESSAGE");
                }
            }
            else if (Operation == TEXT("cache_frame") && bAccepted
                && Case->HasField(TEXT("expected_counts")))
            {
                // Cached frames never close the connection over value
                // problems; they reject the whole upload with a stable code.
                const TSharedPtr<FJsonObject> Counts = Case->GetObjectField(TEXT("expected_counts"));
                bool bStructural = false;
                FString ValidationError;
                if (!FMtoUProtocol::ValidateFrame(
                        Command.Frame,
                        static_cast<int32>(Counts->GetNumberField(TEXT("transforms"))),
                        static_cast<int32>(Counts->GetNumberField(TEXT("curves"))),
                        ValidationError,
                        bStructural))
                {
                    bAccepted = false;
                    ErrorCode = TEXT("CACHE_FRAME_CONTENTS_INVALID");
                    Error = ValidationError;
                }
            }

            TestEqual(*FString::Printf(TEXT("%s acceptance"), *Id), bAccepted, bExpectedAccepted);
            TestEqual(*FString::Printf(TEXT("%s close classification"), *Id),
                !bAccepted && ErrorCode == TEXT("INVALID_MESSAGE"), bExpectedClose);
            if (!bAccepted)
            {
                TestEqual(*FString::Printf(TEXT("%s stable error code"), *Id),
                    ErrorCode, Expected->GetStringField(TEXT("error_code")));
                if (Keywords)
                {
                    TestTrue(*FString::Printf(TEXT("%s diagnostic keywords"), *Id),
                        ContainsKeywords(Error, *Keywords));
                }
                if (Operation == TEXT("cache_begin") && ErrorCode == TEXT("PROTOCOL_VERSION_MISMATCH"))
                {
                    JudgeVersionRefusal(Id, ErrorCode, Error);
                }
            }
            continue;
        }
    }
    TestTrue(TEXT("Unreal exercised canonical conformance cases"), ApplicableCount > 0);
    TestTrue(TEXT("the corpus refuses a protocol version in init, hello and cache_begin"),
        VersionRefusalCases > 0);
    TestEqual(TEXT("every protocol version refusal had its error judged"),
        VersionRefusalsJudged, VersionRefusalCases);
    // A group case is judged by a session or refused by the parser before any
    // session sees it; none is skipped.
    TestEqual(TEXT("every group case was judged by a session or refused by the parser"),
        GroupSessionJudgedCount + GroupParseRefusedCount, GroupCaseCount);
    AddInfo(FString::Printf(
        TEXT("Conformance corpus: %d cases apply to Unreal; %d group cases: %d judged by a linkage session, %d refused at the parse layer."),
        ApplicableCount, GroupCaseCount, GroupSessionJudgedCount, GroupParseRefusedCount));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCacheSessionTest,
    "MtoULiveLink.CachedPlayback.CacheSession",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCacheSessionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Expected: the rejection paths below log their refusal by design.
    AddExpectedMessagePlain(TEXT("Rejected cache"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 0);
    // Expected: the missed-window cases log the stop they cause.
    AddExpectedMessagePlain(TEXT("Cached playback stopped without dropping frames"),
        ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 0);
    auto MakeSession = [](double& Clock, TArray<float>& Applied, TArray<int32>& ProgressPlays)
    {
        TSharedRef<FMtoUCacheSession> Session = MakeShared<FMtoUCacheSession>();
        Session->SetClock([&Clock]() { return Clock; });
        Session->BeginSession({1, 0, 7});
        Session->SetPublish([&Applied](const FMtoUFrameMessage& Frame) -> bool
        {
            Applied.Add(static_cast<float>(Frame.Transforms[0].Translation.X));
            return true;
        });
        Session->SetProgressSink([&ProgressPlays](int32 PlayId, int32 AppliedFrames)
        {
            ProgressPlays.Add(PlayId * 100000 + AppliedFrames);
        });
        return Session;
    };
    const auto UploadFrames = [](FMtoUCacheSession& Session, int32 Revision,
                                 int32 UploadId, const TArray<float>& Values,
                                 FMtoUCacheTransition& Result)
    {
        bool bOk = (Result = Session.HandleCommand(
            MakeCacheBeginCommand(Revision, Values.Num(), 30.0, UploadId))).bAccepted;
        for (int32 Index = 0; Index < Values.Num() && bOk; ++Index)
        {
            bOk = (Result = Session.HandleCommand(
                MakeCachedFrameCommand(Index, Values[Index], 64))).bAccepted;
        }
        if (bOk)
        {
            bOk = (Result = Session.HandleCommand(
                MakeSimpleCacheCommand(FMtoUCacheCommand::EKind::End))).bAccepted;
        }
        return bOk;
    };

    double Clock = 100.0;
    TArray<float> Applied;
    TArray<int32> ProgressPlays;
    TSharedRef<FMtoUCacheSession> Session = MakeSession(Clock, Applied, ProgressPlays);
    FMtoUCacheTransition Result;

    // Authoritative revision: the negotiated snapshot wins over client claims.
    TestFalse(TEXT("cache_begin for a foreign revision is rejected"),
        (Result = Session->HandleCommand(MakeCacheBeginCommand(6, 3, 30.0, 1))).bAccepted);
    TestEqual(TEXT("authoritative revision code"),
        Result.ErrorCode, FString(TEXT("CACHE_REVISION_MISMATCH")));
    TestEqual(TEXT("foreign-revision upload retains no frames"),
        Session->GetBufferedFrameCount(), 0);
    TestFalse(TEXT("a rejected upload identity is still consumed"),
        (Result = Session->HandleCommand(MakeCacheBeginCommand(6, 3, 30.0, 1))).bAccepted);
    TestEqual(TEXT("rejected upload identity reuse code"),
        Result.ErrorCode, FString(TEXT("CACHE_METADATA_INVALID")));

    // Upload identity must increase within the streaming session.
    TestTrue(TEXT("first upload identity is accepted"),
        (Result = Session->HandleCommand(MakeCacheBeginCommand(7, 2, 30.0, 4))).bAccepted);
    TestFalse(TEXT("reused upload identity is rejected"),
        (Result = Session->HandleCommand(MakeCacheBeginCommand(7, 2, 30.0, 4))).bAccepted);
    TestEqual(TEXT("reused upload identity code"),
        Result.ErrorCode, FString(TEXT("CACHE_METADATA_INVALID")));
    TestTrue(TEXT("increasing upload identity is accepted"),
        (Result = Session->HandleCommand(MakeCacheBeginCommand(7, 2, 30.0, 5))).bAccepted);

    // Actual encoded bytes are metered against the frozen limit with
    // overflow-safe accumulation.
    FMtoUCacheCommand HugeFrame = MakeCachedFrameCommand(0, 10.0f, 64);
    HugeFrame.EncodedBytes = (1ll << 40);
    TestFalse(TEXT("overflow-safe byte metering rejects the upload"),
        (Result = Session->HandleCommand(HugeFrame)).bAccepted);
    TestEqual(TEXT("metering code"),
        Result.ErrorCode, FString(TEXT("CACHE_PAYLOAD_TOO_LARGE")));
    TestEqual(TEXT("metered upload retains no frames"),
        Session->GetBufferedFrameCount(), 0);

    FMtoUCacheCommand UnderdeclaredBegin =
        MakeCacheBeginCommand(7, 2, 30.0, 6);
    UnderdeclaredBegin.Begin.PayloadSize = 8;
    TestTrue(TEXT("underdeclared upload begins"),
        (Result = Session->HandleCommand(UnderdeclaredBegin)).bAccepted);
    TestTrue(TEXT("frame within declaration is accepted"),
        (Result = Session->HandleCommand(MakeCachedFrameCommand(0, 11.0f, 8))).bAccepted);
    TestFalse(TEXT("actual bytes above the declared size reject the upload"),
        (Result = Session->HandleCommand(MakeCachedFrameCommand(1, 12.0f, 8))).bAccepted);
    TestEqual(TEXT("low-declared-size code"),
        Result.ErrorCode, FString(TEXT("CACHE_PAYLOAD_TOO_LARGE")));

    // Parsed-memory preflight from negotiated counts, before any allocation.
    // With the production counts of this session the prediction stays inside
    // the budget, so begin must succeed.
    TestTrue(TEXT("production-count begin stays within the parsed budget"),
        (Result = Session->HandleCommand(MakeCacheBeginCommand(7, 20000, 30.0, 7))).bAccepted);
    double BudgetClock = 50.0;
    TArray<float> BudgetApplied;
    TArray<int32> BudgetProgress;
    TSharedRef<FMtoUCacheSession> BudgetSession =
        MakeSession(BudgetClock, BudgetApplied, BudgetProgress);
    BudgetSession->BeginSession({10000, 5000, 7});
    FMtoUCacheCommand HugeBegin = MakeCacheBeginCommand(7, 20000, 30.0, 1);
    TestFalse(TEXT("predicted parsed memory above the budget rejects the upload"),
        (Result = BudgetSession->HandleCommand(HugeBegin)).bAccepted);
    TestEqual(TEXT("memory preflight code"),
        Result.ErrorCode, FString(TEXT("CACHE_PAYLOAD_TOO_LARGE")));
    TestFalse(TEXT("memory-rejected upload identity is still consumed"),
        (Result = BudgetSession->HandleCommand(HugeBegin)).bAccepted);
    TestEqual(TEXT("memory-rejected upload identity reuse code"),
        Result.ErrorCode, FString(TEXT("CACHE_METADATA_INVALID")));

    // A documented large production Character (701 bones, 500 BlendShapes)
    // stays supported at the maximum frozen frame count within the fixed
    // parsed-memory budget.
    double ProductionClock = 10.0;
    TArray<float> ProductionApplied;
    TArray<int32> ProductionProgress;
    TSharedRef<FMtoUCacheSession> ProductionSession =
        MakeSession(ProductionClock, ProductionApplied, ProductionProgress);
    ProductionSession->BeginSession({701, 500, 7});
    TestTrue(TEXT("a 701-bone production character at the maximum frame count"
                  " stays inside the fixed cache budget"),
        (Result = ProductionSession->HandleCommand(
            MakeCacheBeginCommand(7, 20000, 30.0, 1))).bAccepted);

    // Atomic Ready then identity-matched playback.
    TestTrue(TEXT("complete upload becomes Ready"),
        UploadFrames(*Session, 7, 8, {50.0f, 51.0f, 52.0f}, Result));
    TestEqual(TEXT("complete upload is Ready"),
        Session->GetState(), EMtoUCacheState::Ready);

    // A reused play identity cannot start a second attempt even after stop.
    FMtoUCacheCommand FirstPlay;
    FirstPlay.Kind = FMtoUCacheCommand::EKind::Play;
    FirstPlay.PlayId = 1;
    TestTrue(TEXT("initial play request is accepted"),
        (Result = Session->HandleCommand(FirstPlay)).bAccepted);
    TestTrue(TEXT("stop holds the attempt"),
        (Result = Session->HandleCommand(
            MakeSimpleCacheCommand(FMtoUCacheCommand::EKind::Stop))).bAccepted);
    TestEqual(TEXT("stopped state"),
        Session->GetState(), EMtoUCacheState::Stopped);
    TestFalse(TEXT("a reused play identity cannot start a second attempt"),
        (Result = Session->HandleCommand(FirstPlay)).bAccepted);
    TestEqual(TEXT("play-identity reuse code"),
        Result.ErrorCode, FString(TEXT("CACHE_METADATA_INVALID")));

    // Replay with deterministic windows: one pose per update at most, and
    // every pose - including the first - published by a later Tick.
    FMtoUCacheCommand Play;
    Play.Kind = FMtoUCacheCommand::EKind::Play;
    Play.PlayId = 2;
    const double Interval = 1.0 / 30.0;
    TestTrue(TEXT("matching play attempt starts local playback"),
        (Result = Session->HandleCommand(Play)).bAccepted);
    TestEqual(TEXT("playback state"),
        Session->GetState(), EMtoUCacheState::Playing);
    TestEqual(TEXT("cache_play only initializes the attempt"),
        Session->GetAppliedFrameCount(), 0);

    Clock += Interval / 2.0;
    TestEqual(TEXT("first cached pose is published by a later tick"),
        Session->Tick().AppliedFramesThisTick, 1);
    Clock += Interval / 2.0;
    TestEqual(TEXT("second pose applies in its own window"), Session->Tick().AppliedFramesThisTick, 1);
    Clock += Interval * 3.0;
    const int32 PosesBeforeLateTick = Applied.Num();
    Session->Tick();
    TestEqual(TEXT("delayed tick fails before any catch-up burst"),
        Applied.Num(), PosesBeforeLateTick);
    TestEqual(TEXT("late tick state"),
        Session->GetState(), EMtoUCacheState::Failed);
    TestTrue(TEXT("failure names the stable performance code"),
        Session->GetErrorDetails().Contains(TEXT("CACHED_PLAYBACK_PERFORMANCE")));

    // Retry on the retained cache: new identity, replay from zero.
    FMtoUCacheCommand RetryPlay;
    RetryPlay.Kind = FMtoUCacheCommand::EKind::Play;
    RetryPlay.PlayId = 9;
    TestTrue(TEXT("retry after failure reuses the uploaded cache"),
        (Result = Session->HandleCommand(RetryPlay)).bAccepted);
    Clock += Interval;
    Session->Tick();
    Clock += Interval;
    Session->Tick();
    Clock += Interval;
    Session->Tick();
    TestEqual(TEXT("retry applies every frame exactly once in order"),
        Session->GetAppliedFrameCount(), 3);
    TestEqual(TEXT("completion state"),
        Session->GetState(), EMtoUCacheState::Completed);
    TestEqual(TEXT("final pose held"),
        Session->GetLastAppliedIndex(), 2);
    TestTrue(TEXT("progress reported for the current attempt only"),
        !ProgressPlays.Contains(100001) && ProgressPlays.Contains(900001)
        && ProgressPlays.Contains(900002) && ProgressPlays.Contains(900003));

    FMtoUCachePlaybackView View = Session->GetView();
    View.bConnected = true;
    TestTrue(TEXT("complete cache can be played again from Unreal"), View.CanPlay());
    TestEqual(TEXT("view uses the source frame number"), View.CurrentSourceFrame, 1003);
    TestEqual(TEXT("view preserves the source range start"), View.StartFrame, 1001);
    TestEqual(TEXT("view preserves the source range end"), View.EndFrame, 1003);
    TestTrue(TEXT("Unreal action starts a new attempt"),
        (Result = Session->StartLocalPlayback()).bAccepted);
    TestEqual(TEXT("Unreal action allocates the next session play identity"), Result.PlayId, 10);
    TestEqual(TEXT("starting again applies no pose synchronously"),
        Session->GetAppliedFrameCount(), 0);
    TestTrue(TEXT("Unreal action stops and retains the cache"),
        (Result = Session->StopLocalPlayback()).bAccepted);
    View = Session->GetView();
    View.bConnected = true;
    TestEqual(TEXT("stopped action retains the last applied source frame"),
        View.CurrentSourceFrame, 1003);
    TestTrue(TEXT("stopped cache can be played again"), View.CanPlay());
    TestFalse(TEXT("stopped cache cannot be stopped again"), View.CanStop());

    // Publication refusal must not advance applied evidence or complete.
    TSharedRef<FMtoUCacheSession> RefusingSession =
        MakeSession(Clock, Applied, ProgressPlays);
    RefusingSession->SetPublish([](const FMtoUFrameMessage&) -> bool
    {
        return false;
    });
    TestTrue(TEXT("refusing session accepts its upload"),
        UploadFrames(*RefusingSession, 7, 3, {70.0f, 71.0f}, Result));
    FMtoUCacheCommand RefusingPlay;
    RefusingPlay.Kind = FMtoUCacheCommand::EKind::Play;
    RefusingPlay.PlayId = 4;
    TestTrue(TEXT("refusing session accepts play"),
        (Result = RefusingSession->HandleCommand(RefusingPlay)).bAccepted);
    Clock += Interval / 2.0;
    RefusingSession->Tick();
    TestEqual(TEXT("refused publication advances no applied evidence"),
        RefusingSession->GetAppliedFrameCount(), 0);
    Clock += Interval * 5.0;
    RefusingSession->Tick();
    TestEqual(TEXT("sustained refusal ends as a performance failure"),
        RefusingSession->GetState(), EMtoUCacheState::Failed);

    double SingleClock = 25.0;
    TArray<float> SingleApplied;
    TArray<int32> SingleProgress;
    TSharedRef<FMtoUCacheSession> SingleSession =
        MakeSession(SingleClock, SingleApplied, SingleProgress);
    TestTrue(TEXT("one-frame upload reaches Ready"),
        UploadFrames(*SingleSession, 7, 1, {75.0f}, Result));
    TestTrue(TEXT("one-frame play starts from the actor action"),
        SingleSession->StartLocalPlayback().bAccepted);
    const FMtoUCacheTransition SingleCompletion = SingleSession->Tick();
    TestEqual(TEXT("one-frame play completes on its first update"),
        SingleCompletion.Kind, FMtoUCacheTransition::EKind::Completed);
    TestEqual(TEXT("one-frame play may report zero elapsed seconds"),
        SingleCompletion.ElapsedSeconds, 0.0);
    TestEqual(TEXT("one-frame play applies its only pose"), SingleApplied.Num(), 1);

    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCacheSegmentTest,
    "MtoULiveLink.CachedPlayback.Segments",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCacheSegmentTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const double Interval = 1.0 / 30.0;
    // Every scheduled pose is applied half an interval after its due time:
    // inside the one-interval window with room for floating-point noise.
    const double SlotMargin = Interval / 2.0;

    // One session per scenario: each keeps its own deterministic clock, pose
    // journal, and progress journal so a scenario can never inherit another's
    // attempt, segment, or loop state.
    struct FScenario
    {
        double Clock = 10.0;
        TArray<float> Applied;
        TArray<int32> Progress;
        FMtoUCacheSession Session;

        void Setup(int32 FrameCount, int32 UploadId = 1)
        {
            Session.SetClock([this]() { return Clock; });
            Session.BeginSession({1, 0, 7});
            Session.SetPublish([this](const FMtoUFrameMessage& Frame) -> bool
            {
                Applied.Add(static_cast<float>(Frame.Transforms[0].Translation.X));
                return true;
            });
            Session.SetProgressSink([this](int32 PlayId, int32 AppliedFrames)
            {
                Progress.Add(PlayId * 100000 + AppliedFrames);
            });
            FMtoUCacheCommand Begin = MakeCacheBeginCommand(7, FrameCount, 30.0, UploadId);
            Begin.Begin.StartFrame = 100;
            Begin.Begin.EndFrame = 100 + FrameCount - 1;
            check(Session.HandleCommand(Begin).bAccepted);
            for (int32 Index = 0; Index < FrameCount; ++Index)
            {
                check(Session.HandleCommand(
                    MakeCachedFrameCommand(Index, static_cast<float>(Index))).bAccepted);
            }
            check(Session.HandleCommand(
                MakeSimpleCacheCommand(FMtoUCacheCommand::EKind::End)).bAccepted);
        }

        // Applies the pose scheduled by the given slot of a schedule whose
        // slot zero is at Baseline.
        FMtoUCacheTransition ApplySlot(double Baseline, int32 Slot)
        {
            Clock = Baseline + static_cast<double>(Slot) * Interval + SlotMargin;
            return Session.Tick();
        }

        FString AppliedSequence() const
        {
            return FString::JoinBy(Applied, TEXT(","), [](float Value)
                { return FString::FromInt(static_cast<int32>(Value)); });
        }
    };

    // Long pause: the held pose and cache survive an arbitrary wait, the
    // resumed schedule continues exactly where it stopped, and no paused
    // interval is replayed or counted as a late segment.
    FScenario Pause;
    Pause.Setup(4);
    TestTrue(TEXT("pause scenario play starts"),
        Pause.Session.StartLocalPlayback().bAccepted);
    Pause.ApplySlot(10.0, 0);
    TestEqual(TEXT("pause scenario applied the first pose"), Pause.Applied.Num(), 1);
    const FMtoUCacheTransition Paused = Pause.Session.PauseLocalPlayback();
    TestEqual(TEXT("pause reports its own outcome"),
        Paused.Kind, FMtoUCacheTransition::EKind::Paused);
    TestEqual(TEXT("pause holds the applied source frame"), Paused.SourceFrame, 100);
    TestEqual(TEXT("pause reports the segment's applied frames"), Paused.AppliedFrames, 1);
    TestEqual(TEXT("pause holds the pose"), Pause.Session.GetState(), EMtoUCacheState::Paused);
    Pause.Clock += 120.0;
    TestEqual(TEXT("a long pause produces no completion"),
        Pause.Session.Tick().Kind, FMtoUCacheTransition::EKind::None);
    TestEqual(TEXT("a long pause never fails playback"),
        Pause.Session.GetState(), EMtoUCacheState::Paused);
    const FMtoUCacheTransition Resumed = Pause.Session.ResumeLocalPlayback();
    TestEqual(TEXT("resume reports its own outcome"),
        Resumed.Kind, FMtoUCacheTransition::EKind::Resumed);
    TestEqual(TEXT("resume continues at the held source frame"), Resumed.SourceFrame, 100);
    // The pause shifts the schedule by the 120s wait: the next pose is due
    // one interval after the resume, never immediately as a catch-up.
    const double ResumedBaseline = 130.0;
    Pause.ApplySlot(ResumedBaseline, 1);
    Pause.ApplySlot(ResumedBaseline, 2);
    const FMtoUCacheTransition PauseCompletion = Pause.ApplySlot(ResumedBaseline, 3);
    TestEqual(TEXT("resume never replays paused frames"),
        Pause.AppliedSequence(), FString(TEXT("0,1,2,3")));
    TestEqual(TEXT("pause scenario completes after every pose"),
        Pause.Session.GetState(), EMtoUCacheState::Completed);
    TestEqual(TEXT("an unbroken whole-cache run completes with the cache scope"),
        PauseCompletion.bWholeCacheScope, true);
    TestEqual(TEXT("the paused run reports its whole range"), PauseCompletion.StartFrame, 100);
    TestEqual(TEXT("the paused run reports its whole frame count"), PauseCompletion.FrameCount, 4);
    TestTrue(TEXT("a paused run measures only its playing time"),
        FMath::IsNearlyEqual(
            PauseCompletion.ElapsedSeconds, 3.0 * Interval + SlotMargin, 1e-6));

    // Seek: only sampled source frames are accepted, a refused frame never
    // clamps or changes state, and an accepted seek displays its target and
    // holds it until a resume opens the segment's play.
    FScenario Seek;
    Seek.Setup(4);
    const FMtoUCacheTransition OutOfRangeLow = Seek.Session.SeekLocalPlayback(99);
    TestFalse(TEXT("a source frame below the capture is refused"), OutOfRangeLow.bAccepted);
    TestEqual(TEXT("below-range seek names its own code"),
        OutOfRangeLow.ErrorCode, FString(TEXT("CACHE_SEEK_INVALID")));
    TestTrue(TEXT("below-range prompt names the requested frame"),
        OutOfRangeLow.Details.Contains(TEXT("99")));
    TestTrue(TEXT("below-range prompt names the sampled range"),
        OutOfRangeLow.Details.Contains(TEXT("100..103")));
    const FMtoUCacheTransition OutOfRangeHigh = Seek.Session.SeekLocalPlayback(104);
    TestFalse(TEXT("a source frame above the capture is refused"), OutOfRangeHigh.bAccepted);
    TestEqual(TEXT("a refused seek changes no state"),
        Seek.Session.GetState(), EMtoUCacheState::Ready);
    TestEqual(TEXT("a refused seek applies no pose"), Seek.Applied.Num(), 0);

    const FMtoUCacheTransition Seeked = Seek.Session.SeekLocalPlayback(102);
    TestTrue(TEXT("a sampled source frame is accepted"), Seeked.bAccepted);
    TestEqual(TEXT("seek reports its own outcome"),
        Seeked.Kind, FMtoUCacheTransition::EKind::Seeked);
    TestEqual(TEXT("seek displays the requested source frame"), Seeked.SourceFrame, 102);
    TestEqual(TEXT("seek holds playback"), Seek.Session.GetState(), EMtoUCacheState::Paused);
    TestEqual(TEXT("seek applies its target immediately"), Seek.Applied.Num(), 1);
    TestEqual(TEXT("seek applied the requested pose"), Seek.Applied[0], 2.0f);
    const FMtoUCachePlaybackView SeekView = Seek.Session.GetView();
    TestTrue(TEXT("the held pose is the seek target"), SeekView.bPositionedBySeek);
    TestEqual(TEXT("seek view names the target source frame"), SeekView.CurrentSourceFrame, 102);
    TestEqual(TEXT("seek opens a new segment from the target"), SeekView.AppliedFrames, 1);
    TestTrue(TEXT("seek opens a new attempt identity"), Seeked.PlayId > 0);

    TestEqual(TEXT("seek resume continues the segment"),
        Seek.Session.ResumeLocalPlayback().Kind, FMtoUCacheTransition::EKind::Resumed);
    const double SeekBaseline = 10.0;
    const FMtoUCacheTransition SeekCompletion = Seek.ApplySlot(SeekBaseline, 1);
    TestEqual(TEXT("a seek never re-applies its displayed target"), Seek.Applied.Num(), 2);
    TestEqual(TEXT("the segment advances past the target"), Seek.Applied[1], 3.0f);
    TestEqual(TEXT("a seeked segment completes"),
        SeekCompletion.Kind, FMtoUCacheTransition::EKind::Completed);
    TestFalse(TEXT("a seeked segment never claims the whole-cache scope"),
        SeekCompletion.bWholeCacheScope);
    TestEqual(TEXT("a segment completion names its first source frame"), SeekCompletion.StartFrame, 102);
    TestEqual(TEXT("a segment completion names its last source frame"), SeekCompletion.EndFrame, 103);
    TestEqual(TEXT("a segment reports its applied frames"), SeekCompletion.FrameCount, 2);

    // Loop: the last accepted pose wraps to the first frame, the schedule
    // stays continuous, and turning loop off completes the current round as a
    // segment instead of claiming the whole-cache replay.
    FScenario Loop;
    Loop.Setup(3);
    TestEqual(TEXT("loop selection before an attempt sends no outcome"),
        Loop.Session.SetLocalLoop(true).Kind, FMtoUCacheTransition::EKind::None);
    TestTrue(TEXT("loop selection is visible before playback"), Loop.Session.IsLoopEnabled());
    const FMtoUCacheTransition LoopPlay = Loop.Session.StartLocalPlayback();
    TestTrue(TEXT("loop attempt reports its selection to Maya"), LoopPlay.bLoopEnabled);
    for (int32 Slot = 0; Slot < 6; ++Slot)
    {
        Loop.ApplySlot(10.0, Slot);
    }
    TestEqual(TEXT("loop keeps one pose per scheduled slot"),
        Loop.AppliedSequence(), FString(TEXT("0,1,2,0,1,2")));
    TestEqual(TEXT("loop wraps back to the first frame"), Loop.Session.GetLoopRound(), 2);
    TestEqual(TEXT("loop never completes the attempt"),
        Loop.Session.GetState(), EMtoUCacheState::Playing);
    const FMtoUCacheTransition LoopOff = Loop.Session.SetLocalLoop(false);
    TestEqual(TEXT("loop selection change reports to Maya"),
        LoopOff.Kind, FMtoUCacheTransition::EKind::LoopChanged);
    TestFalse(TEXT("loop selection change carries the new selection"), LoopOff.bLoopEnabled);
    Loop.ApplySlot(10.0, 6);
    Loop.ApplySlot(10.0, 7);
    const FMtoUCacheTransition RoundCompletion = Loop.ApplySlot(10.0, 8);
    TestEqual(TEXT("the current round completes after loop is turned off"),
        RoundCompletion.Kind, FMtoUCacheTransition::EKind::Completed);
    TestFalse(TEXT("a looped round never claims the whole-cache scope"),
        RoundCompletion.bWholeCacheScope);
    TestEqual(TEXT("the completed round reports its own frames"), RoundCompletion.FrameCount, 3);
    TestEqual(TEXT("the completed round keeps one pose per slot"),
        Loop.AppliedSequence(), FString(TEXT("0,1,2,0,1,2,0,1,2")));

    // A one-frame cache under loop advances one round per interval: repeated
    // playback can neither burst nor report a completion twice.
    FScenario Single;
    Single.Setup(1);
    Single.Session.SetLocalLoop(true);
    Single.Session.StartLocalPlayback();
    for (int32 Round = 1; Round <= 4; ++Round)
    {
        Single.Clock = 10.0 + static_cast<double>(Round - 1) * Interval + SlotMargin;
        const FMtoUCacheTransition Wrapped = Single.Session.Tick();
        TestEqual(*FString::Printf(TEXT("one-frame round %d wraps"), Round),
            Wrapped.Kind, FMtoUCacheTransition::EKind::Looped);
        TestEqual(*FString::Printf(TEXT("one-frame round %d applies one pose"), Round),
            Wrapped.AppliedFramesThisTick, 1);
        TestEqual(*FString::Printf(TEXT("one-frame round %d is counted"), Round),
            Single.Session.GetLoopRound(), Round);
    }
    TestEqual(TEXT("single-frame looping keeps the attempt running"),
        Single.Session.GetState(), EMtoUCacheState::Playing);

    // Stop from a pause keeps the cache and the held pose for a later replay.
    FScenario Stop;
    Stop.Setup(2);
    Stop.Session.StartLocalPlayback();
    Stop.ApplySlot(10.0, 0);
    Stop.Session.PauseLocalPlayback();
    const FMtoUCacheTransition Stopped = Stop.Session.StopLocalPlayback();
    TestEqual(TEXT("a paused attempt can be stopped"),
        Stopped.Kind, FMtoUCacheTransition::EKind::Stopped);
    TestEqual(TEXT("stop from pause holds the cache"),
        Stop.Session.GetState(), EMtoUCacheState::Stopped);
    FMtoUCachePlaybackView StopView = Stop.Session.GetView();
    StopView.bConnected = true;
    TestEqual(TEXT("stop from pause keeps the held source frame"),
        StopView.CurrentSourceFrame, 100);
    TestTrue(TEXT("stop from pause allows another replay"), StopView.CanPlay());
    TestFalse(TEXT("stop from pause is no longer pausable"), StopView.CanPause());
    TestFalse(TEXT("stop from pause cannot be resumed"), StopView.CanResume());

    // A recapture invalidates every playback selection and segment.
    FScenario Recapture;
    Recapture.Setup(2);
    Recapture.Session.SetLocalLoop(true);
    Recapture.Session.StartLocalPlayback();
    Recapture.ApplySlot(10.0, 0);
    Recapture.Session.SeekLocalPlayback(101);
    FMtoUCacheCommand RecaptureBegin = MakeCacheBeginCommand(7, 2, 30.0, 2);
    RecaptureBegin.Begin.StartFrame = 100;
    RecaptureBegin.Begin.EndFrame = 101;
    TestTrue(TEXT("recapture begins a new upload"),
        Recapture.Session.HandleCommand(RecaptureBegin).bAccepted);
    TestFalse(TEXT("recapture clears the loop selection"), Recapture.Session.IsLoopEnabled());
    TestEqual(TEXT("recapture clears the loop round"), Recapture.Session.GetLoopRound(), 0);
    TestEqual(TEXT("recapture clears the positioned pose"),
        Recapture.Session.GetView().bPositionedBySeek, false);
    TestTrue(TEXT("recapture clears the held source frame"),
        !Recapture.Session.GetView().bHasAppliedSourceFrame);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCacheNegativeSourceFrameTest,
    "MtoULiveLink.CachedPlayback.NegativeSourceFrame",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCacheNegativeSourceFrameTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    double Clock = 10.0;
    FMtoUCacheSession Session;
    Session.SetClock([&Clock]() { return Clock; });
    Session.SetPublish([](const FMtoUFrameMessage&) { return true; });
    Session.BeginSession({1, 0, 7});

    auto Upload = [this, &Session](int32 Start, int32 End, int32 UploadId)
    {
        FMtoUCacheCommand Begin = MakeCacheBeginCommand(7, End - Start + 1, 30.0, UploadId);
        Begin.Begin.StartFrame = Start;
        Begin.Begin.EndFrame = End;
        TestTrue(TEXT("negative range begin accepted"), Session.HandleCommand(Begin).bAccepted);
        for (int32 Index = 0; Index <= End - Start; ++Index)
        {
            TestTrue(TEXT("negative range frame accepted"), Session.HandleCommand(
                MakeCachedFrameCommand(Index, static_cast<float>(Start + Index))).bAccepted);
        }
        TestTrue(TEXT("negative range ready"), Session.HandleCommand(
            MakeSimpleCacheCommand(FMtoUCacheCommand::EKind::End)).bAccepted);
    };

    Upload(-1, -1, 1);
    TestFalse(TEXT("ready single frame has no applied source frame"),
        Session.GetView().bHasAppliedSourceFrame);
    TestTrue(TEXT("single frame play starts"), Session.StartLocalPlayback().bAccepted);
    TestFalse(TEXT("play before first tick has no applied source frame"),
        Session.GetView().bHasAppliedSourceFrame);
    TestEqual(TEXT("single negative frame completes"),
        Session.Tick().Kind, FMtoUCacheTransition::EKind::Completed);
    TestTrue(TEXT("applied -1 is valid"), Session.GetView().bHasAppliedSourceFrame);
    TestEqual(TEXT("completed source frame is -1"), Session.GetView().CurrentSourceFrame, -1);
    TestTrue(TEXT("single frame can play again"), Session.StartLocalPlayback().bAccepted);
    TestTrue(TEXT("replay retains the held -1 frame before its first tick"),
        Session.GetView().bHasAppliedSourceFrame);
    TestEqual(TEXT("held frame remains -1"), Session.GetView().CurrentSourceFrame, -1);

    Upload(-2, 0, 2);
    TestFalse(TEXT("new upload clears previous applied-frame validity"),
        Session.GetView().bHasAppliedSourceFrame);
    TestTrue(TEXT("three-frame play starts"), Session.StartLocalPlayback().bAccepted);
    TestEqual(TEXT("first negative frame applies"),
        Session.Tick().AppliedFramesThisTick, 1);
    TestEqual(TEXT("first applied source frame"), Session.GetView().CurrentSourceFrame, -2);
    TestTrue(TEXT("first applied frame is valid"), Session.GetView().bHasAppliedSourceFrame);
    TestTrue(TEXT("stop retains applied pose"), Session.StopLocalPlayback().bAccepted);
    TestEqual(TEXT("stopped source frame"), Session.GetView().CurrentSourceFrame, -2);
    TestTrue(TEXT("stopped source frame is valid"), Session.GetView().bHasAppliedSourceFrame);
    TestTrue(TEXT("replay after stop starts"), Session.StartLocalPlayback().bAccepted);
    TestEqual(TEXT("replay holds prior source frame before first tick"),
        Session.GetView().CurrentSourceFrame, -2);
    TestTrue(TEXT("replay held source frame is valid"), Session.GetView().bHasAppliedSourceFrame);
    Session.Tick();
    Clock += 1.0 / 30.0;
    Session.Tick();
    Clock += 1.0 / 30.0;
    TestEqual(TEXT("multi-frame negative range completes"),
        Session.Tick().Kind, FMtoUCacheTransition::EKind::Completed);
    TestEqual(TEXT("range ends on source frame zero"), Session.GetView().CurrentSourceFrame, 0);
    TestTrue(TEXT("completed source frame is valid"), Session.GetView().bHasAppliedSourceFrame);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCacheTransitionTest,
    "MtoULiveLink.CachedPlayback.Transitions",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCacheTransitionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Expected: the rejection paths below log their refusal by design.
    AddExpectedMessagePlain(TEXT("Rejected cache"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 0);
    // Expected: the missed-window cases log the stop they cause.
    AddExpectedMessagePlain(TEXT("Cached playback stopped without dropping frames"),
        ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 0);
    using EKind = FMtoUCacheTransition::EKind;
    using ECommand = FMtoUCacheCommand::EKind;
    double Clock = 100.0;
    int32 Publications = 0;
    FMtoUCacheSession Session;
    Session.SetClock([&Clock]() { return Clock; });
    Session.SetPublish([&Publications](const FMtoUFrameMessage&)
    {
        ++Publications;
        return true;
    });
    Session.BeginSession({1, 0, 7});
    const auto Upload = [this, &Session](int32 Revision, int32 UploadId)
    {
        const auto Receiving = Session.HandleCommand(MakeCacheBeginCommand(Revision, 1, 30.0, UploadId));
        TestTrue(TEXT("begin accepted"), Receiving.bAccepted);
        TestEqual(TEXT("begin reports expected frames"), Receiving.FrameCount, 1);
        TestTrue(TEXT("frame accepted"), Session.HandleCommand(MakeCachedFrameCommand(0, 42.0f, 64)).bAccepted);
        const auto Ready = Session.HandleCommand(MakeSimpleCacheCommand(ECommand::End));
        TestEqual(TEXT("complete upload outcome"), Ready.Kind, EKind::Ready);
        TestEqual(TEXT("ready upload identity"), Ready.UploadId, UploadId);
        TestEqual(TEXT("ready authoritative revision"), Ready.Revision, Revision);
        TestEqual(TEXT("ready buffered frames"), Ready.FrameCount, 1);
    };
    const auto Play = [&Session](int32 PlayId)
    {
        auto Command = MakeSimpleCacheCommand(ECommand::Play);
        Command.PlayId = PlayId;
        return Session.HandleCommand(Command);
    };

    TestTrue(TEXT("new session accepts live frames"), Session.AcceptsLiveFrames());
    TestTrue(TEXT("cache transition is accepted"), Session.HandleCommand(MakeSimpleCacheCommand(ECommand::Enter)).bAccepted);
    TestFalse(TEXT("cached ownership excludes live frames"), Session.AcceptsLiveFrames());
    Upload(7, 1);
    TestTrue(TEXT("cache transition is accepted"), Play(1).bAccepted);
    const auto Completed = Session.Tick();
    TestEqual(TEXT("final accepted pose emits completion"), Completed.Kind, EKind::Completed);
    TestEqual(TEXT("completion belongs to current play"), Completed.PlayId, 1);
    TestEqual(TEXT("completion reports actual accepted frames"), Completed.FrameCount, 1);
    TestEqual(TEXT("tick applies at most one pose"), Completed.AppliedFramesThisTick, 1);
    TestEqual(TEXT("injected clock determines elapsed time"), Completed.ElapsedSeconds, 0.0);
    TestEqual(TEXT("completion is emitted only once"), Session.Tick().Kind, EKind::None);
    TestEqual(TEXT("terminal tick does not republish"), Publications, 1);

    const auto Stopped = Session.HandleCommand(MakeSimpleCacheCommand(ECommand::Stop));
    TestTrue(TEXT("cache transition is accepted"), Stopped.bAccepted);
    TestEqual(TEXT("stop echoes held play identity"), Stopped.PlayId, 1);
    const auto StalePlay = Play(1);
    TestFalse(TEXT("stale play is rejected"), StalePlay.bAccepted);
    TestEqual(TEXT("rejected play echoes requested ID"), StalePlay.PlayId, 1);
    TestEqual(TEXT("rejected play retains upload identity"), StalePlay.UploadId, 1);
    TestTrue(TEXT("cache transition is accepted"), Play(2).bAccepted);
    Clock += 1.0;
    const auto Failed = Session.Tick();
    TestEqual(TEXT("missed frame produces performance outcome"), Failed.Kind, EKind::PerformanceFailed);
    TestEqual(TEXT("performance outcome play identity"), Failed.PlayId, 2);
    TestEqual(TEXT("performance outcome upload identity"), Failed.UploadId, 1);
    TestEqual(TEXT("performance outcome stable code"), Failed.ErrorCode, FString(TEXT("CACHED_PLAYBACK_PERFORMANCE")));
    TestEqual(TEXT("performance failure is emitted only once"), Session.Tick().Kind, EKind::None);

    auto Clear = MakeSimpleCacheCommand(ECommand::Clear);
    Clear.ClearId = 1;
    const auto Cleared = Session.HandleCommand(Clear);
    TestTrue(TEXT("cache transition is accepted"), Cleared.bAccepted);
    TestEqual(TEXT("clear echoes its own request identity"), Cleared.ClearId, 1);
    TestEqual(TEXT("clear captures released upload"), Cleared.UploadId, 1);
    TestEqual(TEXT("clear captures released play"), Cleared.PlayId, 2);
    TestTrue(TEXT("clear permits live frames"), Session.AcceptsLiveFrames());
    TestFalse(TEXT("clear preserves same-session stale upload rejection"),
        Session.HandleCommand(MakeCacheBeginCommand(7, 1, 30.0, 1)).bAccepted);
    const auto RejectedBegin = Session.HandleCommand(MakeCacheBeginCommand(8, 1, 30.0, 2));
    TestEqual(TEXT("rejected begin carries incoming identity after reset"), RejectedBegin.UploadId, 2);
    TestFalse(TEXT("invalid cache command is rejected"), RejectedBegin.bAccepted);
    Session.HandleCommand(MakeCacheBeginCommand(7, 1, 30.0, 3));
    const auto RejectedFrame = Session.HandleCommand(MakeCachedFrameCommand(-1, 42.0f, 64));
    TestEqual(TEXT("rejected frame retains pre-reset upload identity"), RejectedFrame.UploadId, 3);
    TestFalse(TEXT("invalid cache command is rejected"), RejectedFrame.bAccepted);
    Session.HandleCommand(MakeCacheBeginCommand(7, 1, 30.0, 4));
    const auto RejectedEnd = Session.HandleCommand(MakeSimpleCacheCommand(ECommand::End));
    TestEqual(TEXT("incomplete end retains pre-reset upload identity"), RejectedEnd.UploadId, 4);
    TestFalse(TEXT("invalid cache command is rejected"), RejectedEnd.bAccepted);
    auto Reject = MakeSimpleCacheCommand(ECommand::Reject);
    Reject.UploadId = 5;
    Reject.ErrorCode = TEXT("CACHE_PAYLOAD_TOO_LARGE");
    Reject.ErrorDetails = TEXT("worker pre-allocation rejection");
    const auto RejectedIntake = Session.HandleCommand(Reject);
    TestEqual(TEXT("intake rejection uses worker-owned identity"), RejectedIntake.UploadId, 5);
    TestFalse(TEXT("invalid cache command is rejected"), RejectedIntake.bAccepted);

    // Replacing a still-owned cache is atomic; it changes all validation
    // inputs and resets operation IDs while preserving injected dependencies.
    Upload(7, 6);
    Play(3);
    Session.BeginSession({2, 0, 8});
    TestEqual(TEXT("new session cancels old terminal work"), Session.Tick().Kind, EKind::None);
    TestEqual(TEXT("new session releases old frames"), Session.GetBufferedFrameCount(), 0);
    TestTrue(TEXT("new revision accepts fresh upload one"),
        Session.HandleCommand(MakeCacheBeginCommand(8, 1, 30.0, 1)).bAccepted);
    TestEqual(TEXT("new transform count is authoritative"),
        Session.HandleCommand(MakeCachedFrameCommand(0, 42.0f, 64)).ErrorCode,
        FString(TEXT("CACHE_FRAME_CONTENTS_INVALID")));
    Session.BeginSession({1, 1, 9});
    Session.HandleCommand(MakeCacheBeginCommand(9, 1, 30.0, 1));
    TestEqual(TEXT("new curve count is authoritative"),
        Session.HandleCommand(MakeCachedFrameCommand(0, 42.0f, 64)).ErrorCode,
        FString(TEXT("CACHE_FRAME_CONTENTS_INVALID")));
    Session.BeginSession({1, 0, 10});
    Upload(10, 1);
    TestTrue(TEXT("new session accepts fresh play one"), Play(1).bAccepted);
    TestEqual(TEXT("new session uses retained publication dependency"), Session.Tick().Kind, EKind::Completed);
    TestEqual(TEXT("new session publishes exactly one additional pose"), Publications, 2);
    Play(2);
    Session.EndSession();
    TestEqual(TEXT("teardown cannot emit old completion"), Session.Tick().Kind, EKind::None);
    TestEqual(TEXT("teardown releases frames"), Session.GetBufferedFrameCount(), 0);

    FMtoUCacheSession ClearSession;
    ClearSession.BeginSession({1, 0, 7});
    const auto EmptyClear = ClearSession.HandleCommand(Clear);
    TestTrue(TEXT("first clear works without a buffered upload"), EmptyClear.bAccepted);
    TestEqual(TEXT("empty clear echoes request identity"), EmptyClear.ClearId, 1);
    TestEqual(TEXT("new cache entry after clear"),
        ClearSession.HandleCommand(MakeSimpleCacheCommand(ECommand::Enter)).Kind,
        EKind::Entered);
    TestTrue(TEXT("new cache enters after clear"),
        ClearSession.HandleCommand(MakeCacheBeginCommand(7, 1, 30.0, 1)).bAccepted);
    const auto StaleClear = ClearSession.HandleCommand(Clear);
    TestFalse(TEXT("old clear identity cannot erase a new upload"), StaleClear.bAccepted);
    TestEqual(TEXT("old clear is a metadata rejection"),
        StaleClear.ErrorCode, FString(TEXT("CACHE_METADATA_INVALID")));
    TestEqual(TEXT("new upload survives old clear"),
        ClearSession.GetState(), EMtoUCacheState::Receiving);
    Clear.ClearId = 2;
    const auto NextClear = ClearSession.HandleCommand(Clear);
    TestTrue(TEXT("new clear identity releases the upload"), NextClear.bAccepted);
    TestEqual(TEXT("new clear echoes request identity"), NextClear.ClearId, 2);
    ClearSession.BeginSession({1, 0, 7});
    Clear.ClearId = 1;
    TestTrue(TEXT("new session accepts fresh clear identity"),
        ClearSession.HandleCommand(Clear).bAccepted);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCacheQueueAdmissionTest,
    "MtoULiveLink.CachedPlayback.QueueAdmission",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCacheQueueAdmissionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    auto FrameCommand = [](int32 Index, int32 UploadId, int64 EncodedBytes)
    {
        FMtoUCacheCommand Command;
        Command.SessionId = 1;
        Command.Kind = FMtoUCacheCommand::EKind::Frame;
        Command.Index = Index;
        Command.UploadId = UploadId;
        Command.EncodedBytes = EncodedBytes;
        return Command;
    };
    const auto Never = []() { return false; };
    // A produce attempt that cannot admit must be released by its abort
    // predicate, so test producers use a short time-box instead of blocking.
    const auto BriefWait = []()
    {
        static thread_local double Deadline = 0.0;
        if (Deadline == 0.0)
        {
            Deadline = FPlatformTime::Seconds() + 0.05;
        }
        const bool bExpired = FPlatformTime::Seconds() > Deadline;
        if (bExpired)
        {
            Deadline = 0.0;
        }
        return bExpired;
    };
    const int64 PerFrame = FMtoUProtocol::MaxQueuedCacheBytes
        / FMtoUProtocol::MaxQueuedCacheFrames;

    // A stalled consumer can never grow queued parsed-frame ownership past
    // the frozen frame/byte budget: once full, the producer's wait is
    // released by its abort predicate instead of allocating another frame.
    FMtoUCacheCommandQueue Queue;
    int32 Admitted = 0;
    for (int32 Index = 0; Index < FMtoUProtocol::MaxQueuedCacheFrames + 32; ++Index)
    {
        if (Queue.Produce(FrameCommand(Index, 7, PerFrame), BriefWait))
        {
            ++Admitted;
        }
    }
    TestEqual(TEXT("frame admission stops at the frozen budget"),
        Admitted, static_cast<int32>(FMtoUProtocol::MaxQueuedCacheFrames));
    TestEqual(TEXT("queued frame count matches the budget"),
        Queue.GetPendingFrameCount(), static_cast<int32>(FMtoUProtocol::MaxQueuedCacheFrames));
    TestTrue(TEXT("queued byte ownership stays within budget"),
        Queue.GetPendingBytes() <= FMtoUProtocol::MaxQueuedCacheBytes);

    // A shutdown request aborts a would-be blocking producer immediately, so
    // teardown cannot be wedged by backpressure.
    TestFalse(TEXT("abort predicate releases the waiting producer"),
        Queue.Produce(FrameCommand(999, 7, PerFrame), []() { return true; }));

    // Control commands (a cache_clear carries weight 0) always make progress
    // even while the frame budget is saturated.
    {
        FMtoUCacheCommand Clear;
        Clear.SessionId = 1;
        Clear.Kind = FMtoUCacheCommand::EKind::Clear;
        TestTrue(TEXT("clear control is admitted despite a full frame budget"),
            Queue.Produce(Clear, Never));
    }
    TestTrue(TEXT("the full queue is cancellable wholesale by session"),
        Queue.CancelSession(1) > 0);
    TestEqual(TEXT("cancelling the session frees every queued frame"),
        Queue.GetPendingFrameCount(), 0);

    // A rejected or superseded upload discards exactly its own queued frames;
    // a newer upload identity is untouched and can still be admitted.
    Queue.Produce(FrameCommand(0, 5, PerFrame), Never);
    Queue.Produce(FrameCommand(1, 5, PerFrame), Never);
    Queue.Produce(FrameCommand(0, 6, PerFrame), Never);
    FMtoUCacheCommand End5;
    End5.SessionId = 1;
    End5.Kind = FMtoUCacheCommand::EKind::End;
    End5.UploadId = 5;
    Queue.Produce(End5, Never);
    TestEqual(TEXT("cancelling one upload drops only its frame/end commands"),
        Queue.CancelUpload(1, 5), 3);
    FMtoUCacheCommand Consumed;
    TestTrue(TEXT("the newer upload's frame survives"),
        Queue.TryConsume(Consumed));
    TestEqual(TEXT("surviving frame belongs to the newer upload"),
        Consumed.UploadId, 6);
    // Cancellation between merge-peek and consume must not cross the next
    // linkage control's receive order, or release the later frame's budget.
    FMtoUCacheCommand First = FrameCommand(0, 7, PerFrame);
    First.IntakeOrder = 1;
    FMtoUCacheCommand Later = FrameCommand(0, 8, PerFrame);
    Later.IntakeOrder = 3;
    Queue.Produce(First, Never);
    Queue.Produce(Later, Never);
    uint64 Order = 0;
    TestTrue(TEXT("the ordered head is visible"), Queue.PeekOrder(Order));
    TestEqual(TEXT("the first receive order is at the head"), Order, uint64(1));
    Queue.CancelUpload(1, 7);
    TestFalse(TEXT("cancellation cannot consume past the linkage boundary"), Queue.TryConsume(Consumed, 2));
    TestEqual(TEXT("the later frame still owns its queue budget"), Queue.GetPendingFrameCount(), 1);
    TestTrue(TEXT("the later frame is consumable at its own order"), Queue.TryConsume(Consumed, 3));
    TestEqual(TEXT("the later upload survives cancellation"), Consumed.UploadId, 8);
    TestEqual(TEXT("its consumed budget is released"), Queue.GetPendingFrameCount(), 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUFramingTest,
    "MtoULiveLink.Protocol.PartialAndMultiplePackets",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUFramingTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FString FirstText = TEXT("{\"type\":\"ready\",\"missing_curves\":[]}");
    const FString SecondText = TEXT("{\"type\":\"error\",\"message\":\"bad\"}");
    const TArray<uint8> First = Packet(FirstText);
    const TArray<uint8> Second = Packet(SecondText);
    FMtoUFrameDecoder Decoder;
    TArray<uint8> Payload;
    FString Error;

    Decoder.Append(First.GetData(), 1);
    TestTrue(TEXT("one byte needs more data"), Decoder.Pop(Payload, Error) == EMtoUDecodeResult::NeedMore);
    Decoder.Append(First.GetData() + 1, 3);
    TestTrue(TEXT("four bytes need more data"), Decoder.Pop(Payload, Error) == EMtoUDecodeResult::NeedMore);
    Decoder.Append(First.GetData() + 4, First.Num() - 4);
    TestTrue(TEXT("complete packet is decoded"), Decoder.Pop(Payload, Error) == EMtoUDecodeResult::Message);
    TestEqual(TEXT("decoded payload"), FromUtf8(Payload), FirstText);

    TArray<uint8> Combined = First;
    Combined.Append(Second);
    Decoder.Append(Combined.GetData(), Combined.Num());
    TestTrue(TEXT("first combined packet"), Decoder.Pop(Payload, Error) == EMtoUDecodeResult::Message);
    TestEqual(TEXT("first combined payload"), FromUtf8(Payload), FirstText);
    TestTrue(TEXT("second combined packet"), Decoder.Pop(Payload, Error) == EMtoUDecodeResult::Message);
    TestEqual(TEXT("second combined payload"), FromUtf8(Payload), SecondText);
    TestTrue(TEXT("later bytes are exhausted exactly"), Decoder.Pop(Payload, Error) == EMtoUDecodeResult::NeedMore);

    // The frozen per-message framing ceiling is enforced at the length header
    // before any payload accumulation: a maximal legal message still waits,
    // and one byte beyond the ceiling is rejected without allocation.
    FMtoUFrameDecoder MaximumDecoder;
    const TArray<uint8> MaximumPrefix =
        Prefix(static_cast<uint64>(FMtoUProtocol::MaxMessageBytes));
    MaximumDecoder.Append(MaximumPrefix.GetData(), MaximumPrefix.Num());
    TestTrue(TEXT("maximum representable packet waits for its payload"),
        MaximumDecoder.Pop(Payload, Error) == EMtoUDecodeResult::NeedMore);

    FMtoUFrameDecoder OverflowDecoder;
    const TArray<uint8> OverflowPrefix =
        Prefix(static_cast<uint64>(FMtoUProtocol::MaxMessageBytes) + 1);
    OverflowDecoder.Append(OverflowPrefix.GetData(), OverflowPrefix.Num());
    TestTrue(TEXT("packet one byte beyond the frozen message ceiling is rejected"),
        OverflowDecoder.Pop(Payload, Error) == EMtoUDecodeResult::Error);
    TestTrue(TEXT("packet length error is actionable"), Error.Contains(TEXT("length")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUInitValidationTest,
    "MtoULiveLink.Protocol.InitValidation",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUInitValidationTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FString Bones;
    for (int32 Index = 0; Index < 701; ++Index)
    {
        if (Index > 0)
        {
            Bones += TEXT(",");
        }
        Bones += FString::Printf(
            TEXT("[\"bone_%d\",%d,[0,0,0,0,0,0,1,1,1,1]]"), Index, Index - 1);
    }
    const FString Valid = FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[\"Smile\"]}"), *Bones);
    FMtoUInitMessage Message;
    FString Error;
    FString ErrorCode;

    TestTrue(TEXT("701 parent-first bones are accepted"), FMtoUProtocol::ParseInit(Utf8(Valid), Message, Error));
    TestEqual(TEXT("all bones are retained"), Message.Bones.Num(), 701);
    TestEqual(TEXT("all bind transforms are retained"), Message.SourceBindLocalPose.Num(), 701);
    TestTrue(TEXT("animation workflow is retained"), Message.Workflow == FMtoUWorkflows::Animation);
    TestTrue(TEXT("blendshape transmission is retained"), Message.bBlendshapesEnabled);
    TestFalse(TEXT("protocol version 2 is rejected"),
        FMtoUProtocol::ParseInit(Utf8(Valid.Replace(TEXT(MTOU_PROTOCOL_VERSION_FIELD), TEXT("\"version\":2"))), Message, Error, &ErrorCode));
    TestEqual(TEXT("version 2 reports a protocol mismatch"), ErrorCode, FString(TEXT("PROTOCOL_VERSION_MISMATCH")));
    ErrorCode.Reset();
    TestFalse(TEXT("protocol-v3 clients are rejected"),
        FMtoUProtocol::ParseInit(Utf8(
            TEXT("{\"type\":\"init\",\"version\":3,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}")), Message, Error, &ErrorCode));
    TestEqual(TEXT("protocol-v3 clients report a version mismatch"), ErrorCode, FString(TEXT("PROTOCOL_VERSION_MISMATCH")));
    TestFalse(TEXT("version must have numeric JSON type"),
        FMtoUProtocol::ParseInit(Utf8(Valid.Replace(TEXT(MTOU_PROTOCOL_VERSION_FIELD), TEXT("\"version\":\"4\""))), Message, Error));
    TestFalse(TEXT("a missing workflow field is rejected"), FMtoUProtocol::ParseInit(Utf8(Valid.Replace(
        TEXT("\"workflow\":\"animation\","), TEXT(""))), Message, Error));
    TestTrue(TEXT("missing workflow diagnostic identifies the field"), Error.Contains(TEXT("workflow")));
    TestFalse(TEXT("an unknown workflow value is rejected"), FMtoUProtocol::ParseInit(Utf8(Valid.Replace(
        TEXT("\"workflow\":\"animation\""), TEXT("\"workflow\":\"preview\""))), Message, Error));
    TestFalse(TEXT("a non-string workflow type is rejected"), FMtoUProtocol::ParseInit(Utf8(Valid.Replace(
        TEXT("\"workflow\":\"animation\""), TEXT("\"workflow\":7"))), Message, Error));
    TestTrue(TEXT("model workflow is accepted"), FMtoUProtocol::ParseInit(Utf8(Valid.Replace(
        TEXT("\"workflow\":\"animation\",\"blendshapes_enabled\":true"),
        TEXT("\"workflow\":\"model\",\"blendshapes_enabled\":false"))), Message, Error));
    TestTrue(TEXT("model workflow is retained"), Message.Workflow == FMtoUWorkflows::Model);
    TestFalse(TEXT("blendshape transmission choice is retained as disabled"), Message.bBlendshapesEnabled);
    TestFalse(TEXT("a missing blendshapes_enabled field is rejected"), FMtoUProtocol::ParseInit(Utf8(Valid.Replace(
        TEXT(",\"blendshapes_enabled\":true"), TEXT(""))), Message, Error));
    TestTrue(TEXT("missing blendshapes diagnostic identifies the field"), Error.Contains(TEXT("blendshapes_enabled")));
    TestFalse(TEXT("a non-boolean blendshapes_enabled type is rejected"), FMtoUProtocol::ParseInit(Utf8(Valid.Replace(
        TEXT("\"blendshapes_enabled\":true"), TEXT("\"blendshapes_enabled\":\"true\""))), Message, Error));
    TestTrue(TEXT("duplicate Maya short bone names are retained for Unreal remapping"),
        FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,1,1,1]],[\"root\",0,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}")), Message, Error));
    TestFalse(TEXT("a second root is rejected"), FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,1,1,1]],[\"other\",-1,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}")), Message, Error));
    TestFalse(TEXT("parents must precede children"), FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,1,1,1]],[\"child\",1,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}")), Message, Error));
    TestFalse(TEXT("bind-local transform is required"), FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1]],\"curves\":[]}")), Message, Error));
    TestFalse(TEXT("bind-local quaternion must be normalized"), FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,2,1,1,1]]],\"curves\":[]}")), Message, Error));
    TestFalse(TEXT("bind-local transform must be invertible"), FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,0,1,1]]],\"curves\":[]}")), Message, Error));

    TestTrue(TEXT("tiny non-zero bind scale is accepted"), FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,1e-12,1e-12,1e-12]]],\"curves\":[]}")), Message, Error));

    const FString MarkerJson =
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"@\",-1,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}");
    TArray<uint8> OverlongUtf8 = Utf8(MarkerJson);
    const int32 OverlongMarker = OverlongUtf8.Find(static_cast<uint8>('@'));
    OverlongUtf8[OverlongMarker] = 0xc0;
    OverlongUtf8.Insert(static_cast<uint8>(0xaf), OverlongMarker + 1);
    TestFalse(TEXT("overlong UTF-8 encoding is rejected"),
        FMtoUProtocol::ParseInit(OverlongUtf8, Message, Error));
    TestTrue(TEXT("overlong UTF-8 diagnostic is actionable"), Error.Contains(TEXT("UTF-8")));

    TArray<uint8> LoneContinuation = Utf8(MarkerJson);
    const int32 ContinuationMarker = LoneContinuation.Find(static_cast<uint8>('@'));
    LoneContinuation[ContinuationMarker] = 0x80;
    TestFalse(TEXT("lone UTF-8 continuation byte is rejected"),
        FMtoUProtocol::ParseInit(LoneContinuation, Message, Error));
    TestTrue(TEXT("invalid UTF-8 diagnostic is actionable"), Error.Contains(TEXT("UTF-8")));

    TestTrue(TEXT("valid multibyte UTF-8 names are accepted"), FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"根\",-1,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[\"笑\"]}")), Message, Error));
    TestTrue(TEXT("multibyte bone name is preserved"), Message.Bones[0].Name == FName(TEXT("根")));
    TestTrue(TEXT("multibyte curve name is preserved"), Message.Curves[0] == FName(TEXT("笑")));

    const FString OverlongName = FString::ChrN(NAME_SIZE, TEXT('x'));
    TestFalse(TEXT("overlong bone name is rejected before FName construction"), FMtoUProtocol::ParseInit(Utf8(
        FString::Printf(TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,1,1,1]],[\"%s\",0,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}"),
            *OverlongName)), Message, Error));
    TestTrue(TEXT("overlong bone diagnostic identifies the limit"), Error.Contains(TEXT("Bone 1"))
        && Error.Contains(TEXT("NAME_SIZE")));
    TestFalse(TEXT("embedded NUL bone name is rejected before truncation"), FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,1,1,1]],[\"bad\\u0000tail\",0,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}")),
        Message, Error));
    TestTrue(TEXT("embedded NUL bone diagnostic is actionable"), Error.Contains(TEXT("Bone 1"))
        && Error.Contains(TEXT("U+0000")));
    TestFalse(TEXT("overlong curve name is rejected before FName construction"), FMtoUProtocol::ParseInit(Utf8(
        FString::Printf(TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[\"%s\"]}"),
            *OverlongName)), Message, Error));
    TestTrue(TEXT("overlong curve diagnostic identifies the limit"), Error.Contains(TEXT("Curve 0"))
        && Error.Contains(TEXT("NAME_SIZE")));
    TestFalse(TEXT("embedded NUL curve name is rejected before truncation"), FMtoUProtocol::ParseInit(Utf8(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[\"bad\\u0000tail\"]}")),
        Message, Error));
    TestTrue(TEXT("embedded NUL curve diagnostic is actionable"), Error.Contains(TEXT("Curve 0"))
        && Error.Contains(TEXT("U+0000")));

    FMtoUInitMessage Small;
    Small.Bones = {{FName(TEXT("root")), INDEX_NONE}, {FName(TEXT("jaw")), 0}};
    Small.Curves = {FName(TEXT("Smile")), FName(TEXT("Blink_R"))};
    FLiveLinkStaticDataStruct StaticData = FMtoUProtocol::MakeStaticData(Small, {FName(TEXT("Smile"))});
    const FLiveLinkSkeletonStaticData* Skeleton = StaticData.Cast<FLiveLinkSkeletonStaticData>();
    TestNotNull(TEXT("native skeleton data is built"), Skeleton);
    if (Skeleton)
    {
        TestEqual(TEXT("native bone count"), Skeleton->BoneNames.Num(), 2);
        TestTrue(TEXT("native bone name"), Skeleton->BoneNames[1] == FName(TEXT("jaw")));
        TestEqual(TEXT("native bone parent"), Skeleton->BoneParents[1], 0);
        TestEqual(TEXT("native accepted curve count"), Skeleton->PropertyNames.Num(), 1);
        TestTrue(TEXT("native accepted curve name"), Skeleton->PropertyNames[0] == FName(TEXT("Smile")));
    }

    FMtoUFrameDecoder Decoder;
    TArray<uint8> ReplyPayload;
    TArray<uint8> Ready = FMtoUProtocol::EncodeReady(
        {FName(TEXT("Blink_R"))},
        {FName(TEXT("Corrective"))},
        {TEXT("hair_7/tip -> tip1")},
        FMtoUWorkflows::Animation,
        5,
        2,
        9);
    Decoder.Append(Ready.GetData(), Ready.Num());
    TestTrue(TEXT("ready reply is framed"), Decoder.Pop(ReplyPayload, Error) == EMtoUDecodeResult::Message);
    TestTrue(TEXT("ready reply names missing curve"), FromUtf8(ReplyPayload).Contains(TEXT("Blink_R")));
    TestTrue(TEXT("ready reply names Unreal-only morph"),
        FromUtf8(ReplyPayload).Contains(TEXT("Corrective")));
    TestTrue(TEXT("ready reply reports bone name remapping"),
        FromUtf8(ReplyPayload).Contains(TEXT("tip1")));
    TSharedPtr<FJsonObject> ReadyJson;
    TestTrue(TEXT("ready reply is valid JSON"), JsonObjectFromBytes(ReplyPayload, ReadyJson));
    if (ReadyJson.IsValid())
    {
        TestEqual(TEXT("ready reply echoes the negotiated workflow"),
            ReadyJson->GetStringField(TEXT("workflow")), FString(TEXT("animation")));
        TestEqual(TEXT("ready reply reports the target morph count"),
            static_cast<int32>(ReadyJson->GetNumberField(TEXT("target_morph_count"))), 5);
        TestEqual(TEXT("ready reply reports the accepted morph count"),
            static_cast<int32>(ReadyJson->GetNumberField(TEXT("accepted_morph_count"))), 2);
    }
    TArray<uint8> ModelReady = FMtoUProtocol::EncodeReady({}, {}, {}, FMtoUWorkflows::Model, 12, 7, 9);
    Decoder.Append(ModelReady.GetData(), ModelReady.Num());
    TArray<uint8> ModelReplyPayload;
    TestTrue(TEXT("model ready reply is framed"),
        Decoder.Pop(ModelReplyPayload, Error) == EMtoUDecodeResult::Message);
    TestTrue(TEXT("model ready reply echoes the model workflow"),
        FromUtf8(ModelReplyPayload).Contains(TEXT("\"workflow\":\"model\""))
        && FromUtf8(ModelReplyPayload).Contains(TEXT("\"target_morph_count\":12"))
        && FromUtf8(ModelReplyPayload).Contains(TEXT("\"accepted_morph_count\":7")));
    TArray<uint8> Failure = FMtoUProtocol::EncodeError(
        TEXT("SKELETON_MISMATCH"), TEXT("bad skeleton"), TEXT("Missing in Unreal: jaw"));
    Decoder.Append(Failure.GetData(), Failure.Num());
    TestTrue(TEXT("error reply is framed"), Decoder.Pop(ReplyPayload, Error) == EMtoUDecodeResult::Message);
    TestTrue(TEXT("error reply keeps message"), FromUtf8(ReplyPayload).Contains(TEXT("bad skeleton")));
    TestTrue(TEXT("error reply keeps stable code"),
        FromUtf8(ReplyPayload).Contains(TEXT("SKELETON_MISMATCH")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUFrameValidationTest,
    "MtoULiveLink.Protocol.FrameValidation",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUFrameValidationTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FString Valid = TEXT(
        "{\"type\":\"frame\",\"transforms\":[[1,2,3,0,0,0,1,1,1,1]],\"curves\":[0.5,0.25]}");
    FMtoUFrameMessage Frame;
    FString Error;
    bool bStructural = false;

    FString RoutedType;
    TestTrue(TEXT("streaming type route skips nested values"), FMtoUProtocol::PeekType(Utf8(
        TEXT("{\"metadata\":{\"type\":\"wrong\"},\"values\":[1,2,3],\"type\":\"cache_frame\"}")),
        RoutedType,
        Error));
    TestEqual(TEXT("streaming type route reads the root field"),
        RoutedType, FString(TEXT("cache_frame")));

    TestTrue(TEXT("valid frame parses"), FMtoUProtocol::ParseFrame(Utf8(Valid), Frame, Error));
    TestTrue(TEXT("matching counts and finite values validate"),
        FMtoUProtocol::ValidateFrame(Frame, 1, 2, Error, bStructural));
    TestFalse(TEXT("valid frame is not structural"), bStructural);

    TestFalse(TEXT("transform count mismatch is rejected"),
        FMtoUProtocol::ValidateFrame(Frame, 2, 2, Error, bStructural));
    TestTrue(TEXT("transform count mismatch is structural"), bStructural);
    TestFalse(TEXT("curve count mismatch is rejected"),
        FMtoUProtocol::ValidateFrame(Frame, 1, 1, Error, bStructural));
    TestTrue(TEXT("curve count mismatch is structural"), bStructural);

    int32 CacheIndex = INDEX_NONE;
    FString CacheErrorCode;
    FMtoUFrameMessage CacheFrame;
    TestFalse(TEXT("cached transform count is rejected during parse"),
        FMtoUProtocol::ParseCacheFrame(
            Utf8(TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[0,0,0,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}")),
            1,
            1,
            CacheIndex,
            CacheFrame,
            Error,
            &CacheErrorCode));
    TestEqual(TEXT("cached transform mismatch keeps its stable code"),
        CacheErrorCode, FString(TEXT("CACHE_FRAME_CONTENTS_INVALID")));
    TestTrue(TEXT("cached transform mismatch allocates no parsed arrays"),
        CacheFrame.Transforms.IsEmpty() && CacheFrame.Curves.IsEmpty());

    TestFalse(TEXT("cached curve count is rejected during parse"),
        FMtoUProtocol::ParseCacheFrame(
            Utf8(TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0,1]}")),
            1,
            1,
            CacheIndex,
            CacheFrame,
            Error,
            &CacheErrorCode));
    TestEqual(TEXT("cached curve mismatch keeps its stable code"),
        CacheErrorCode, FString(TEXT("CACHE_FRAME_CONTENTS_INVALID")));
    TestTrue(TEXT("cached curve mismatch allocates no parsed arrays"),
        CacheFrame.Transforms.IsEmpty() && CacheFrame.Curves.IsEmpty());

    FMtoUFrameMessage NonFinite;
    TestTrue(TEXT("overflowing JSON number parses for frame validation"), FMtoUProtocol::ParseFrame(Utf8(
        TEXT("{\"type\":\"frame\",\"transforms\":[[0,0,0,0,0,0,1,1,1,1]],\"curves\":[1e400]}")), NonFinite, Error));
    TestFalse(TEXT("non-finite value is rejected"),
        FMtoUProtocol::ValidateFrame(NonFinite, 1, 1, Error, bStructural));
    TestFalse(TEXT("non-finite frame does not close the connection"), bStructural);
    TestTrue(TEXT("non-finite diagnostic identifies curve"), Error.Contains(TEXT("curve 0")));

    FMtoUFrameMessage FloatOverflow;
    TestTrue(TEXT("finite double curve parses"), FMtoUProtocol::ParseFrame(Utf8(
        TEXT("{\"type\":\"frame\",\"transforms\":[[0,0,0,0,0,0,1,1,1,1]],\"curves\":[1e40]}")),
        FloatOverflow, Error));
    TestTrue(TEXT("overflow fixture is finite as double"), FMath::IsFinite(FloatOverflow.Curves[0]));
    TestFalse(TEXT("curve that overflows Live Link float is rejected"),
        FMtoUProtocol::ValidateFrame(FloatOverflow, 1, 1, Error, bStructural));
    TestFalse(TEXT("float narrowing overflow does not close the connection"), bStructural);
    TestTrue(TEXT("float narrowing diagnostic identifies curve"), Error.Contains(TEXT("curve 0"))
        && Error.Contains(TEXT("float")));

    TestFalse(TEXT("each transform requires ten numbers"), FMtoUProtocol::ParseFrame(Utf8(
        TEXT("{\"type\":\"frame\",\"transforms\":[[0,0,0]],\"curves\":[]}")), Frame, Error));
    TestTrue(TEXT("zero quaternion has valid JSON shape"), FMtoUProtocol::ParseFrame(Utf8(
        TEXT("{\"type\":\"frame\",\"transforms\":[[0,0,0,0,0,0,0,1,1,1]],\"curves\":[]}")), Frame, Error));
    TestFalse(TEXT("zero quaternion is rejected"),
        FMtoUProtocol::ValidateFrame(Frame, 1, 0, Error, bStructural));
    TestTrue(TEXT("zero quaternion is structural"), bStructural);
    TestTrue(TEXT("unnormalized quaternion has valid JSON shape"), FMtoUProtocol::ParseFrame(Utf8(
        TEXT("{\"type\":\"frame\",\"transforms\":[[0,0,0,0,0,0,2,1,1,1]],\"curves\":[]}")), Frame, Error));
    TestFalse(TEXT("unnormalized quaternion is rejected"),
        FMtoUProtocol::ValidateFrame(Frame, 1, 0, Error, bStructural));
    TestTrue(TEXT("unnormalized quaternion is structural"), bStructural);

    FMtoUFrameMessage NativeFrame;
    NativeFrame.Transforms = {{FVector(1.0, 2.0, 3.0), FQuat::Identity, FVector::OneVector}};
    NativeFrame.Curves = {0.5, 0.25};
    TestTrue(TEXT("native frame is validated before float narrowing"),
        FMtoUProtocol::ValidateFrame(NativeFrame, 1, 2, Error, bStructural));
    FLiveLinkFrameDataStruct FrameData = FMtoUProtocol::MakeFrameData(NativeFrame, {1});
    const FLiveLinkAnimationFrameData* Animation = FrameData.Cast<FLiveLinkAnimationFrameData>();
    TestNotNull(TEXT("native animation data is built"), Animation);
    if (Animation)
    {
        TestEqual(TEXT("native transform count"), Animation->Transforms.Num(), 1);
        TestTrue(TEXT("native translation"),
            Animation->Transforms[0].GetTranslation().Equals(FVector(1.0, 2.0, 3.0)));
        TestEqual(TEXT("only accepted curve is published"), Animation->PropertyValues.Num(), 1);
        TestEqual(TEXT("accepted curve value"), Animation->PropertyValues[0], 0.25f);
        TestTrue(TEXT("validated curve remains finite in Live Link data"),
            FMath::IsFinite(Animation->PropertyValues[0]));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUBindPoseInvariantTest,
    "MtoULiveLink.PoseRetargeting.BindPoseInvariant",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUBindPoseInvariantTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const TArray<FTransform> SourceBindLocalPose = {
        FTransform(FRotator(0.0, 20.0, 0.0), FVector(10.0, 0.0, 0.0)),
        FTransform(FRotator(35.0, 0.0, 15.0), FVector(0.0, 8.0, 0.0)),
    };
    const TArray<FTransform> TargetRefLocalPose = {
        FTransform(FRotator(0.0, -10.0, 0.0), FVector(2.0, 0.0, 0.0)),
        FTransform(FRotator(-20.0, 5.0, 0.0), FVector(0.0, 12.0, 0.0)),
    };
    FMtoUFrameMessage SourceBindFrame;
    for (const FTransform& Transform : SourceBindLocalPose)
    {
        SourceBindFrame.Transforms.Add({
            Transform.GetTranslation(), Transform.GetRotation(), Transform.GetScale3D()});
    }

    FLiveLinkFrameDataStruct FrameData;
    FString Error;
    TestTrue(TEXT("a valid bind pose retargets"), FMtoUProtocol::MakeRetargetedFrameData(
        SourceBindFrame, {}, SourceBindLocalPose, TargetRefLocalPose, {INDEX_NONE, 0},
        FrameData, Error));
    const FLiveLinkAnimationFrameData* Animation = FrameData.Cast<FLiveLinkAnimationFrameData>();
    TestNotNull(TEXT("retargeted animation data is built"), Animation);
    if (!Animation)
    {
        return false;
    }
    TestEqual(TEXT("retargeted transform count"), Animation->Transforms.Num(), 2);
    for (int32 Index = 0; Index < TargetRefLocalPose.Num(); ++Index)
    {
        TestTrue(
            *FString::Printf(TEXT("source bind bone %d maps to target reference pose"), Index),
            Animation->Transforms[Index].Equals(TargetRefLocalPose[Index]));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUIdenticalReferencePoseTest,
    "MtoULiveLink.PoseRetargeting.IdenticalReferencePose",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUIdenticalReferencePoseTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const TArray<FTransform> ReferencePose = {
        FTransform(FRotator(0.0, 15.0, 0.0), FVector(2.0, 3.0, 4.0)),
        FTransform(FRotator(10.0, 0.0, 20.0), FVector(0.0, 8.0, 0.0)),
    };
    const TArray<FTransform> CurrentPose = {
        FTransform(FRotator(5.0, 25.0, -3.0), FVector(7.0, 3.0, 4.0)),
        FTransform(FRotator(15.0, -7.0, 30.0), FVector(0.0, 8.0, 0.0)),
    };
    const TArray<FTransform> Output = RetargetPose(
        CurrentPose, ReferencePose, ReferencePose, {INDEX_NONE, 0});
    TestEqual(TEXT("identical reference output count"), Output.Num(), CurrentPose.Num());
    for (int32 Index = 0; Index < Output.Num(); ++Index)
    {
        TestTrue(*FString::Printf(TEXT("identical reference bone %d is unchanged"), Index),
            Output[Index].Equals(CurrentPose[Index], 1.0e-3f));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUDifferentReferenceAxisTest,
    "MtoULiveLink.PoseRetargeting.DifferentReferenceAxis",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUDifferentReferenceAxisTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FTransform SourceBind(FRotator(0.0, 0.0, 90.0));
    const FTransform TargetRef(FRotator(90.0, 0.0, 0.0));
    const FTransform Motion(FRotator(0.0, 30.0, 0.0), FVector(3.0, 4.0, 5.0));
    const FTransform SourceCurrent(SourceBind.ToMatrixWithScale() * Motion.ToMatrixWithScale());
    const FTransform Expected(TargetRef.ToMatrixWithScale() * Motion.ToMatrixWithScale());
    const TArray<FTransform> Output = RetargetPose(
        {SourceCurrent}, {SourceBind}, {TargetRef}, {INDEX_NONE});
    TestEqual(TEXT("different-axis output count"), Output.Num(), 1);
    TestTrue(TEXT("motion is transferred once in the target reference frame"),
        Output.IsValidIndex(0) && Output[0].Equals(Expected, 1.0e-3f));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUParentChildRetargetingTest,
    "MtoULiveLink.PoseRetargeting.ParentAndChild",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUParentChildRetargetingTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FTransform SourceBindParent(FRotator(0.0, 20.0, 0.0), FVector(1.0, 2.0, 3.0));
    const FTransform SourceBindChild(FRotator(10.0, 0.0, 25.0), FVector(0.0, 8.0, 0.0));
    const FTransform TargetRefParent(FRotator(0.0, -15.0, 5.0), FVector(4.0, 0.0, 2.0));
    const FTransform TargetRefChild(FRotator(-20.0, 10.0, 0.0), FVector(0.0, 12.0, 0.0));
    const FTransform ParentMotion(FRotator(5.0, 15.0, 10.0), FVector(7.0, 0.0, 0.0));
    const FTransform ChildMotion(FRotator(-8.0, 12.0, 20.0), FVector(0.0, 2.0, 1.0));

    const FMatrix SourceBindParentComponent = SourceBindParent.ToMatrixWithScale();
    const FMatrix SourceBindChildComponent =
        SourceBindChild.ToMatrixWithScale() * SourceBindParentComponent;
    const FMatrix SourceCurrentParentComponent =
        SourceBindParentComponent * ParentMotion.ToMatrixWithScale();
    const FMatrix SourceCurrentChildComponent =
        SourceBindChildComponent * ChildMotion.ToMatrixWithScale();
    const TArray<FTransform> SourceCurrent = {
        FTransform(SourceCurrentParentComponent),
        FTransform(SourceCurrentChildComponent * SourceCurrentParentComponent.Inverse()),
    };

    const FMatrix ExpectedParentComponent =
        TargetRefParent.ToMatrixWithScale() * ParentMotion.ToMatrixWithScale();
    const FMatrix ExpectedChildComponent =
        TargetRefChild.ToMatrixWithScale()
        * TargetRefParent.ToMatrixWithScale()
        * ChildMotion.ToMatrixWithScale();
    const TArray<FTransform> Expected = {
        FTransform(ExpectedParentComponent),
        FTransform(ExpectedChildComponent * ExpectedParentComponent.Inverse()),
    };
    const TArray<FTransform> Output = RetargetPose(
        SourceCurrent,
        {SourceBindParent, SourceBindChild},
        {TargetRefParent, TargetRefChild},
        {INDEX_NONE, 0});
    TestEqual(TEXT("parent-child output count"), Output.Num(), 2);
    for (int32 Index = 0; Index < Output.Num(); ++Index)
    {
        TestTrue(*FString::Printf(TEXT("parent-child bone %d component motion maps"), Index),
            Output[Index].Equals(Expected[Index], 1.0e-3f));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUTranslationRetargetingTest,
    "MtoULiveLink.PoseRetargeting.Translation",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUTranslationRetargetingTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const TArray<FTransform> SourceBind = {
        FTransform(FQuat::Identity, FVector(10.0, 0.0, 0.0)),
        FTransform(FQuat::Identity, FVector(0.0, 5.0, 0.0)),
    };
    const TArray<FTransform> TargetRef = {
        FTransform(FQuat::Identity, FVector(-3.0, 0.0, 0.0)),
        FTransform(FQuat::Identity, FVector(0.0, 9.0, 0.0)),
    };
    const TArray<FTransform> Current = {
        FTransform(FQuat::Identity, FVector(12.0, 4.0, 0.0)),
        FTransform(FQuat::Identity, FVector(1.0, 7.0, 0.0)),
    };
    const TArray<FTransform> Output = RetargetPose(
        Current, SourceBind, TargetRef, {INDEX_NONE, 0});
    TestTrue(TEXT("root translation delta is transferred"),
        Output.IsValidIndex(0)
        && Output[0].GetTranslation().Equals(FVector(-1.0, 4.0, 0.0), 1.0e-3f));
    TestTrue(TEXT("non-root translation is reference-corrected"),
        Output.IsValidIndex(1)
        && Output[1].GetTranslation().Equals(FVector(1.0, 11.0, 0.0), 1.0e-3f));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUUnitScaleRetargetingTest,
    "MtoULiveLink.PoseRetargeting.UnitScale",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUUnitScaleRetargetingTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FTransform SourceBind(FRotator(10.0, 20.0, 30.0), FVector(1.0, 2.0, 3.0));
    const FTransform TargetRef(FRotator(-5.0, 15.0, 25.0), FVector(4.0, 5.0, 6.0));
    const FTransform SourceCurrent(FRotator(20.0, 30.0, 40.0), FVector(7.0, 8.0, 9.0));
    const TArray<FTransform> Output = RetargetPose(
        {SourceCurrent}, {SourceBind}, {TargetRef}, {INDEX_NONE});
    TestTrue(TEXT("unit scale remains unit scale"), Output.IsValidIndex(0)
        && Output[0].GetScale3D().Equals(FVector::OneVector, 1.0e-3f));
    const FTransform UniformScaleMotion(
        FQuat::Identity, FVector::ZeroVector, FVector(1.25, 1.25, 1.25));
    const FTransform UniformScaleCurrent(
        SourceBind.ToMatrixWithScale() * UniformScaleMotion.ToMatrixWithScale());
    const TArray<FTransform> UniformScaleOutput = RetargetPose(
        {UniformScaleCurrent}, {SourceBind}, {TargetRef}, {INDEX_NONE});
    TestTrue(TEXT("uniform animated scale is transferred"),
        UniformScaleOutput.IsValidIndex(0)
        && UniformScaleOutput[0].GetScale3D().Equals(FVector(1.25), 1.0e-3f));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUTinyScaleRetargetingTest,
    "MtoULiveLink.PoseRetargeting.TinyScale",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUTinyScaleRetargetingTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    for (double Size : {1.e-3, 1.e-12, -1.e-12})
    {
        const FTransform Tiny(FRotator(12.0, 25.0, -8.0), FVector(2.0, 3.0, 4.0), FVector(Size));
        const FTransform Child(FQuat::Identity, FVector(1.0, 0.0, 0.0));
        const TArray<FTransform> Bind = {FTransform::Identity, Child};
        const TArray<int32> Parents = {INDEX_NONE, 0};
        const TArray<FTransform> Output = RetargetPose({Tiny, Child}, Bind, Bind, Parents);
        TestEqual(TEXT("tiny-scale parent and child are published"), Output.Num(), 2);
        if (Output.Num() != 2) { continue; }
        // Relative errors matter: an ordinary absolute tolerance would accept zero.
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            TestTrue(TEXT("tiny scale survives matrix decomposition"),
                FMath::Abs(FMath::Abs(Output[0].GetScale3D()[Axis] / Size) - 1.0) < 1.e-6);
        }
        TestTrue(TEXT("tiny parent rotation and translation survive"),
            Output[0].ToMatrixWithScale().Equals(Tiny.ToMatrixWithScale(), 1.e-15));
        TestTrue(TEXT("child scale remains one"), Output[1].GetScale3D().Equals(FVector::OneVector, 1.e-3));
        const TArray<FTransform> BindOutput = RetargetPose({Tiny, Child}, {Tiny, Child}, Bind, Parents);
        TestTrue(TEXT("tiny bind component inverse restores reference"), BindOutput.Num() == 2
            && BindOutput[0].Equals(FTransform::Identity, 1.e-3)
            && BindOutput[1].GetScale3D().Equals(FVector::OneVector, 1.e-3));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSingularRetargetTransformTest,
    "MtoULiveLink.PoseRetargeting.SingularTransformRejected",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSingularRetargetTransformTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const TArray<FTransform> SourceBind = {
        FTransform(FRotator(0.0, 20.0, 0.0), FVector(1.0, 2.0, 3.0)),
        FTransform(FRotator(10.0, 0.0, 25.0), FVector(0.0, 8.0, 0.0)),
    };
    const TArray<FTransform> TargetRef = {
        FTransform(FRotator(0.0, -15.0, 5.0), FVector(4.0, 0.0, 2.0)),
        FTransform(FRotator(-20.0, 10.0, 0.0), FVector(0.0, 12.0, 0.0)),
    };
    const TArray<FTransform> Current = {
        FTransform(FRotator(5.0, 15.0, 10.0), FVector(7.0, 0.0, 0.0)),
        FTransform(FRotator(-8.0, 12.0, 20.0), FVector(0.0, 2.0, 1.0)),
    };
    const TArray<int32> Parents = {INDEX_NONE, 0};
    const auto WithScale = [](const TArray<FTransform>& Pose, int32 Bone, FVector Scale)
    {
        TArray<FTransform> Modified = Pose;
        Modified[Bone].SetScale3D(Scale);
        return Modified;
    };
    const auto RetargetAttempt = [&](
        const TArray<FTransform>& CurrentPose,
        const TArray<FTransform>& BindPose,
        const TArray<FTransform>& RefPose,
        FString& OutError)
    {
        FLiveLinkFrameDataStruct FrameData;
        const bool bBuilt = FMtoUProtocol::MakeRetargetedFrameData(
            FrameFromPose(CurrentPose), {}, BindPose, RefPose, Parents, FrameData, OutError);
        TestNull(TEXT("a rejected pose publishes no frame data"),
            bBuilt ? nullptr : FrameData.Cast<FLiveLinkAnimationFrameData>());
        return bBuilt;
    };

    FString Error;
    TestTrue(TEXT("the valid parent-child pose still retargets"),
        RetargetAttempt(Current, SourceBind, TargetRef, Error));
    TestTrue(TEXT("the valid pose reports no error"), Error.IsEmpty());

    TestFalse(TEXT("a zero-scale source current parent is rejected"),
        RetargetAttempt(WithScale(Current, 0, FVector(0.0, 1.0, 1.0)), SourceBind, TargetRef, Error));
    TestTrue(TEXT("the source current rejection names the bone and matrix set"),
        Error.Contains(TEXT("Bone 0")) && Error.Contains(TEXT("source current")));

    TestFalse(TEXT("a zero-scale source current leaf is rejected"),
        RetargetAttempt(WithScale(Current, 1, FVector(1.0, 1.0, 0.0)), SourceBind, TargetRef, Error));
    TestTrue(TEXT("the source current leaf rejection names the bone"),
        Error.Contains(TEXT("Bone 1")) && Error.Contains(TEXT("source current")));

    TestFalse(TEXT("a zero-scale source bind transform is rejected"),
        RetargetAttempt(Current, WithScale(SourceBind, 0, FVector(0.0, 0.0, 0.0)), TargetRef, Error));
    TestTrue(TEXT("the bind rejection names the bone and matrix set"),
        Error.Contains(TEXT("Bone 0")) && Error.Contains(TEXT("source bind")));

    TestFalse(TEXT("a zero-scale target reference transform is rejected"),
        RetargetAttempt(Current, SourceBind, WithScale(TargetRef, 0, FVector(1.0, 0.0, 1.0)), Error));
    TestTrue(TEXT("the target reference rejection names the bone and matrix set"),
        Error.Contains(TEXT("Bone 0")) && Error.Contains(TEXT("target reference")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUConnectionNegotiatorTest,
    "MtoULiveLink.Negotiation.ConnectionCompatibility",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUConnectionNegotiatorTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FMtoUCharacterDescription ExactCharacter = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("arm")), 0},
            {FName(TEXT("hand")), 1},
        },
        {FName(TEXT("Smile")), FName(TEXT("Blink"))},
    };
    const FMtoUTargetDescription ExactTarget = {
        {
            {FName(TEXT("hand")), 2},
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("arm")), 1},
        },
        {FName(TEXT("Corrective")), FName(TEXT("Smile"))},
    };
    const FMtoUNegotiationOutcome Exact =
        FMtoUConnectionNegotiator::Negotiate(ExactCharacter, ExactTarget);
    TestTrue(TEXT("equivalent shuffled skeletons are usable"), Exact.bUsable);
    TestTrue(TEXT("usable outcome has no failure category"), Exact.FailureCategory.IsEmpty());
    TestTrue(TEXT("Maya transform order maps onto the shuffled Unreal bones"),
        Exact.TargetBoneIndices == TArray<int32>({1, 2, 0}));
    TestTrue(TEXT("matching Maya curve is accepted by index and name"),
        Exact.AcceptedCurveIndices == TArray<int32>({0})
        && Exact.AcceptedCurveNames == TArray<FName>({TEXT("Smile")}));
    TestTrue(TEXT("bidirectional Morph differences are reported and sorted"),
        Exact.MayaOnlyMorphNames == TArray<FName>({TEXT("Blink")})
        && Exact.UnrealOnlyMorphNames == TArray<FName>({TEXT("Corrective")}));

    const FMtoUCharacterDescription DuplicateCharacter = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("hair_1")), 0},
            {FName(TEXT("tip_2")), 1},
            {FName(TEXT("tip_3")), 2},
            {FName(TEXT("hair_7")), 0},
            {FName(TEXT("tip_2")), 4},
            {FName(TEXT("tip_3")), 5},
        },
        {},
    };
    const FMtoUTargetDescription AutoRenamedTarget = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("hair_1")), 0},
            {FName(TEXT("tip_2")), 1},
            {FName(TEXT("tip_3")), 2},
            {FName(TEXT("hair_7")), 0},
            {FName(TEXT("tip_21")), 4},
            {FName(TEXT("tip_31")), 5},
        },
        {},
    };
    const FMtoUNegotiationOutcome Remapped =
        FMtoUConnectionNegotiator::Negotiate(DuplicateCharacter, AutoRenamedTarget);
    TestTrue(TEXT("unique parent-scoped numeric suffix remaps are usable"), Remapped.bUsable);
    // Target index 5 is the imported `tip_21` rename of Maya's second `tip_2`.
    TestTrue(TEXT("second duplicate maps onto the UE imported name"),
        Remapped.TargetBoneIndices[5] == 5);
    TestEqual(TEXT("both imported renames are reported"), Remapped.BoneNameMappings.Num(), 2);

    FMtoUTargetDescription AmbiguousTarget = AutoRenamedTarget;
    AmbiguousTarget.Bones[6] = {FName(TEXT("tip_22")), 4};
    const FMtoUNegotiationOutcome Ambiguous =
        FMtoUConnectionNegotiator::Negotiate(DuplicateCharacter, AmbiguousTarget);
    TestFalse(TEXT("multiple numeric-suffix candidates are blocking"), Ambiguous.bUsable);
    TestEqual(TEXT("skeleton mismatch has a stable failure category"),
        Ambiguous.FailureCategory, FString(TEXT("SKELETON_MISMATCH")));
    TestTrue(TEXT("ambiguity details name the Maya bone"),
        Ambiguous.MappingAmbiguities.Num() == 1
        && Ambiguous.MappingAmbiguities[0].Contains(TEXT("tip_2")));
    TestTrue(TEXT("ambiguity blocks its descendant instead of guessing"),
        Ambiguous.DescendantsBlockedByParent.Num() == 1
        && Ambiguous.DescendantsBlockedByParent[0].Contains(TEXT("tip_3")));

    // Hash-suffixed import renames: an Unreal import may rename a duplicated
    // short name with the complete short name plus a generated 32-digit hash.
    // The head branch below keeps every descendant reachable even though the
    // body branch owns the plain name.
    const FString HeadHash = TEXT("5d859dce24654c43b1b653def8d6278f");
    const FString LeafHash = TEXT("d334a92079e82c0021e10535bf76649b");
    const auto HashRename = [](const FString& Name, const FString& Hash)
    {
        return FName(*(Name + TEXT("_") + Hash));
    };
    const FMtoUCharacterDescription SplitSpineCharacter = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("spine_02")), 0},
            {FName(TEXT("spine_03")), 1},
            {FName(TEXT("spine_04")), 2},
            {FName(TEXT("joints_grp")), 1},
            {FName(TEXT("spine_04")), 4},
            {FName(TEXT("neck_01")), 5},
            {FName(TEXT("FACIAL_C_12IPV_NeckB2")), 6},
        },
        {},
    };
    const FMtoUTargetDescription SplitSpineTarget = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("spine_02")), 0},
            {FName(TEXT("spine_03")), 1},
            {FName(TEXT("spine_04")), 2},
            {FName(TEXT("joints_grp")), 1},
            {HashRename(TEXT("spine_04"), HeadHash), 4},
            {FName(TEXT("neck_01")), 5},
            {FName(TEXT("FACIAL_C_12IPV_NeckB2")), 6},
        },
        {},
    };
    const FMtoUNegotiationOutcome SplitSpine =
        FMtoUConnectionNegotiator::Negotiate(SplitSpineCharacter, SplitSpineTarget);
    TestTrue(TEXT("a hash-renamed ancestor maps its whole branch"), SplitSpine.bUsable);
    // Target index 5 is the hash-renamed head branch; index 3 keeps the plain
    // name under the body branch, so each duplicate maps to its own candidate.
    TestTrue(TEXT("the renamed bone maps onto the Unreal hash name"),
        SplitSpine.TargetBoneIndices[5] == 5 && SplitSpine.TargetBoneIndices[3] == 3);
    TestTrue(TEXT("the hash rename is reported exactly once"),
        SplitSpine.BoneNameMappings.Num() == 1
        && SplitSpine.BoneNameMappings[0].Contains(HeadHash));
    TestTrue(TEXT("a mapped hash rename leaves no extra or unreached bone"),
        SplitSpine.ExtraBones.IsEmpty() && SplitSpine.UnreachedUnrealBones.IsEmpty());
    TestFalse(TEXT("a fully mapped hash rename has no root cause"),
        SplitSpine.FirstFailure.IsSet());

    // The same branch with a hash Unreal never generated for this bone: only
    // the unmatched ancestor is a confirmed extra bone, and its descendants are
    // reported as unreached instead of claiming Maya lacks them.
    FMtoUTargetDescription UnmatchedHashTarget = SplitSpineTarget;
    UnmatchedHashTarget.Bones[5].Name = FName(TEXT("spine_04_5d859dce24654c43b1b653def8d6278"));
    const FMtoUNegotiationOutcome UnmatchedHash =
        FMtoUConnectionNegotiator::Negotiate(SplitSpineCharacter, UnmatchedHashTarget);
    TestFalse(TEXT("a 31-digit hash stays unmapped"), UnmatchedHash.bUsable);
    TestTrue(TEXT("the unmapped renamed ancestor is the only confirmed extra bone"),
        UnmatchedHash.ExtraBones == TArray<FString>({TEXT("spine_04_5d859dce24654c43b1b653def8d6278")}));
    TestTrue(TEXT("the branch below it is unreached rather than extra"),
        UnmatchedHash.UnreachedUnrealBones == TArray<FString>(
            {TEXT("FACIAL_C_12IPV_NeckB2"), TEXT("neck_01")}));
    TestTrue(TEXT("the root cause leads with the complete Maya path and parent"),
        UnmatchedHash.FirstFailure.IsSet()
        && UnmatchedHash.FirstFailure->MayaPath == TEXT("root/spine_02/joints_grp/spine_04")
        && UnmatchedHash.FirstFailure->ExpectedParent == TEXT("joints_grp"));
    TestTrue(TEXT("the root cause counts its blocked and unreached nodes"),
        UnmatchedHash.FirstFailure->BlockedDescendants == 2
        && UnmatchedHash.FirstFailure->UnreachedUnreal == 2);
    TestTrue(TEXT("the root cause renders before the descendant lists"),
        UnmatchedHash.TechnicalDetails().Find(TEXT("Root cause")) != INDEX_NONE
        && UnmatchedHash.TechnicalDetails().Find(TEXT("Root cause"))
            < UnmatchedHash.TechnicalDetails().Find(TEXT("Descendants blocked by parent")));

    const FMtoUCharacterDescription DuplicateLeafCharacter = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("left")), 0},
            {FName(TEXT("tip")), 1},
            {FName(TEXT("right")), 0},
            {FName(TEXT("tip")), 3},
        },
        {},
    };
    const auto DuplicateLeafTarget = [](FName LeftTip, FName RightTip)
    {
        return FMtoUTargetDescription{
            {
                {FName(TEXT("root")), INDEX_NONE},
                {FName(TEXT("left")), 0},
                {LeftTip, 1},
                {FName(TEXT("right")), 0},
                {RightTip, 3},
            },
            {},
        };
    };
    const FMtoUNegotiationOutcome UpperHash = FMtoUConnectionNegotiator::Negotiate(
        DuplicateLeafCharacter,
        DuplicateLeafTarget(HashRename(TEXT("tip"), LeafHash.ToUpper()),
            HashRename(TEXT("tip"), HeadHash)));
    TestTrue(TEXT("hexadecimal hash digits match in either case"), UpperHash.bUsable);
    TestTrue(TEXT("both hash renames are reported"),
        UpperHash.BoneNameMappings.Num() == 2);

    // One valid candidate per parent maps, but two candidates below the same
    // parent stay ambiguous for the hash form, the numeric form, and their mix:
    // both must sit with the same Maya bone to compete.
    const auto TwoCandidateTarget = [](FName LeftFirst, FName LeftSecond)
    {
        return FMtoUTargetDescription{
            {
                {FName(TEXT("root")), INDEX_NONE},
                {FName(TEXT("left")), 0},
                {LeftFirst, 1},
                {LeftSecond, 1},
                {FName(TEXT("right")), 0},
                {FName(TEXT("tip")), 4},
            },
            {},
        };
    };
    const FMtoUNegotiationOutcome TwoHashCandidates = FMtoUConnectionNegotiator::Negotiate(
        DuplicateLeafCharacter,
        TwoCandidateTarget(HashRename(TEXT("tip"), LeafHash), HashRename(TEXT("tip"), HeadHash)));
    TestFalse(TEXT("two hash candidates below the same parent are blocking"),
        TwoHashCandidates.bUsable);
    TestTrue(TEXT("the competing hash candidates are reported once"),
        TwoHashCandidates.MappingAmbiguities.Num() == 1
        && TwoHashCandidates.MappingAmbiguities[0].Contains(TEXT("tip")));
    TestTrue(TEXT("the sibling branch still maps"),
        TwoHashCandidates.MissingBones.IsEmpty() && TwoHashCandidates.ExtraBones.Num() == 2);
    TestTrue(TEXT("ambiguity hints list both competing candidates"),
        TwoHashCandidates.FirstFailure.IsSet()
        && TwoHashCandidates.FirstFailure->RenameHints == TArray<FString>(
            {HashRename(TEXT("tip"), HeadHash).ToString(),
                HashRename(TEXT("tip"), LeafHash).ToString()}));

    const FMtoUNegotiationOutcome MixedCandidates = FMtoUConnectionNegotiator::Negotiate(
        DuplicateLeafCharacter,
        TwoCandidateTarget(FName(TEXT("tip2")), HashRename(TEXT("tip"), LeafHash)));
    TestFalse(TEXT("a numeric and a hash candidate are not silently chosen"),
        MixedCandidates.bUsable);
    TestTrue(TEXT("the mixed candidate set is reported as one ambiguity"),
        MixedCandidates.MappingAmbiguities.Num() == 1);

    // The complete original name is required: a partial name, a missing
    // separator, and wrong-length or non-hexadecimal hashes never match.
    const TArray<FString> RejectedLeafNames = {
        TEXT("tip_l_") + LeafHash,
        TEXT("tip") + LeafHash,
        TEXT("tip_") + LeafHash.LeftChop(1),
        TEXT("tip_") + LeafHash + TEXT("0"),
        TEXT("tip_") + LeafHash.LeftChop(1) + TEXT("z"),
        TEXT("tip_x"),
    };
    for (const FString& RejectedName : RejectedLeafNames)
    {
        const FMtoUNegotiationOutcome Rejected = FMtoUConnectionNegotiator::Negotiate(
            DuplicateLeafCharacter, DuplicateLeafTarget(FName(*RejectedName), FName(TEXT("tip2"))));
        TestFalse(FString::Printf(TEXT("'%s' is not accepted as an import rename"), *RejectedName),
            Rejected.bUsable);
        TestTrue(FString::Printf(TEXT("'%s' leaves the Maya name missing"), *RejectedName),
            Rejected.MissingBones.Contains(TEXT("tip")));
    }

    // A rename never crosses parents: the hash-shaped Unreal bone stays below
    // its own branch while the Maya bone below another parent finds nothing.
    const FMtoUNegotiationOutcome WrongParentRename = FMtoUConnectionNegotiator::Negotiate(
        FMtoUCharacterDescription{
            {
                {FName(TEXT("root")), INDEX_NONE},
                {FName(TEXT("left")), 0},
                {FName(TEXT("tip")), 1},
                {FName(TEXT("right")), 0},
            },
            {},
        },
        FMtoUTargetDescription{
            {
                {FName(TEXT("root")), INDEX_NONE},
                {FName(TEXT("left")), 0},
                {FName(TEXT("right")), 0},
                {HashRename(TEXT("tip"), LeafHash), 2},
            },
            {},
        });
    TestFalse(TEXT("a hash rename below another parent stays unusable"), WrongParentRename.bUsable);
    TestTrue(TEXT("the Maya branch finds no candidate below its own parent"),
        WrongParentRename.MissingBones == TArray<FString>({TEXT("tip")}));
    TestTrue(TEXT("the hint names the mismatching parent"),
        WrongParentRename.FirstFailure.IsSet()
        && WrongParentRename.FirstFailure->RenameHints.Num() == 1
        && WrongParentRename.FirstFailure->RenameHints[0].Contains(TEXT("does not match")));
    TestTrue(TEXT("the unmapped rename stays a confirmed extra bone"),
        WrongParentRename.ExtraBones == TArray<FString>(
            {HashRename(TEXT("tip"), LeafHash).ToString()}));

    const FMtoUNegotiationOutcome ReusedTarget = FMtoUConnectionNegotiator::Negotiate(
        FMtoUCharacterDescription{
            {
                {FName(TEXT("root")), INDEX_NONE},
                {FName(TEXT("tip")), 0},
                {FName(TEXT("tip")), 0},
            },
            {},
        },
        FMtoUTargetDescription{
            {
                {FName(TEXT("root")), INDEX_NONE},
                {HashRename(TEXT("tip"), LeafHash), 0},
            },
            {},
        });
    TestFalse(TEXT("one Unreal bone cannot satisfy two Maya bones"), ReusedTarget.bUsable);
    TestTrue(TEXT("the two indistinguishable sources are reported as one ambiguity"),
        ReusedTarget.MappingAmbiguities.Num() == 1
        && ReusedTarget.MappingAmbiguities[0].Contains(TEXT("2 Maya bones"))
        && ReusedTarget.MappingAmbiguities[0].Contains(TEXT("root/tip")));
    TestTrue(TEXT("the contested target is explained instead of listed as missing or extra"),
        ReusedTarget.MissingBones.IsEmpty()
        && ReusedTarget.ExtraBones.IsEmpty() && ReusedTarget.UnreachedUnrealBones.IsEmpty());

    // A hash-shaped name for an unduplicated Maya name is a hint, never a
    // mapping: the strict candidate rules still decide.
    const FMtoUNegotiationOutcome UniqueHashOnly = FMtoUConnectionNegotiator::Negotiate(
        FMtoUCharacterDescription{
            {
                {FName(TEXT("root")), INDEX_NONE},
                {FName(TEXT("arm")), 0},
            },
            {},
        },
        FMtoUTargetDescription{
            {
                {FName(TEXT("root")), INDEX_NONE},
                {HashRename(TEXT("arm"), LeafHash), 0},
            },
            {},
        });
    TestFalse(TEXT("a hash rename never replaces an exact unique Maya name"), UniqueHashOnly.bUsable);
    TestTrue(TEXT("the unique Maya name stays missing"),
        UniqueHashOnly.MissingBones == TArray<FString>({TEXT("arm")}));
    TestTrue(TEXT("the hash-shaped Unreal bone is a confirmed extra"),
        UniqueHashOnly.ExtraBones == TArray<FString>({HashRename(TEXT("arm"), LeafHash).ToString()}));
    TestTrue(TEXT("the hint explains why the candidate was not applied"),
        UniqueHashOnly.FirstFailure.IsSet()
        && UniqueHashOnly.FirstFailure->RenameHints.Num() == 1
        && UniqueHashOnly.FirstFailure->RenameHints[0].Contains(TEXT("not duplicated")));
    TestTrue(TEXT("hints are rendered behind the root cause"),
        UniqueHashOnly.TechnicalDetails().Contains(TEXT("Possible import rename")));

    const FMtoUCharacterDescription BranchCharacter = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("left")), 0},
            {FName(TEXT("left_child")), 1},
            {FName(TEXT("right")), 0},
            {FName(TEXT("right_child")), 3},
        },
        {FName(TEXT("Smile"))},
    };
    const FMtoUTargetDescription BrokenBranchesTarget = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("wrong_left")), 0},
            {FName(TEXT("left_child")), 1},
            {FName(TEXT("right")), 0},
            {FName(TEXT("wrong_right_child")), 3},
            {FName(TEXT("extra")), 0},
        },
        {FName(TEXT("Smile"))},
    };
    const FMtoUNegotiationOutcome BrokenBranches =
        FMtoUConnectionNegotiator::Negotiate(BranchCharacter, BrokenBranchesTarget);
    TestFalse(TEXT("missing and extra bones are blocking"), BrokenBranches.bUsable);
    TestTrue(TEXT("independent branch failures are both reported"),
        BrokenBranches.MissingBones.Contains(TEXT("left"))
        && BrokenBranches.MissingBones.Contains(TEXT("right_child")));
    TestTrue(TEXT("a failed parent records its blocked descendant"),
        BrokenBranches.DescendantsBlockedByParent.Num() == 1
        && BrokenBranches.DescendantsBlockedByParent[0].Contains(TEXT("left_child")));
    TestTrue(TEXT("unmatched target bones below a mapped parent are confirmed extra"),
        BrokenBranches.ExtraBones == TArray<FString>(
            {TEXT("extra"), TEXT("wrong_left"), TEXT("wrong_right_child")}));
    TestTrue(TEXT("target bones behind an unmatched parent are unreached, not extra"),
        BrokenBranches.UnreachedUnrealBones == TArray<FString>({TEXT("left_child")}));

    // A parent that was only reported as a parent mismatch is not a mapped
    // parent, so the branch below it stays unreached instead of being reported
    // as extra bones Maya never had.
    const FMtoUCharacterDescription MismatchedParentCharacter = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("left")), 0},
            {FName(TEXT("arm")), 1},
            {FName(TEXT("hand")), 2},
            {FName(TEXT("right")), 0},
        },
        {},
    };
    const FMtoUTargetDescription MismatchedParentTarget = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("left")), 0},
            {FName(TEXT("right")), 0},
            {FName(TEXT("arm")), 2},
            {FName(TEXT("hand")), 3},
        },
        {},
    };
    const FMtoUNegotiationOutcome MismatchedParent =
        FMtoUConnectionNegotiator::Negotiate(MismatchedParentCharacter, MismatchedParentTarget);
    TestFalse(TEXT("a parent mismatch below a mapped branch stays blocking"), MismatchedParent.bUsable);
    TestTrue(TEXT("the mismatching parent is reported once against both parents"),
        MismatchedParent.ParentMismatches.Num() == 1
        && MismatchedParent.ParentMismatches[0].Contains(TEXT("arm"))
        && MismatchedParent.ParentMismatches[0].Contains(TEXT("left"))
        && MismatchedParent.ParentMismatches[0].Contains(TEXT("right")));
    TestTrue(TEXT("the branch below a mismatching parent is blocked, not published"),
        MismatchedParent.DescendantsBlockedByParent.Num() == 1
        && MismatchedParent.DescendantsBlockedByParent[0].Contains(TEXT("hand")));
    TestTrue(TEXT("a child of a mismatching parent is not a confirmed extra bone"),
        MismatchedParent.ExtraBones.IsEmpty()
        && MismatchedParent.UnreachedUnrealBones == TArray<FString>({TEXT("hand")}));
    TestTrue(TEXT("the root cause keeps the mismatch as the first failure"),
        MismatchedParent.FirstFailure.IsSet()
        && MismatchedParent.FirstFailure->MayaPath == TEXT("root/left/arm")
        && MismatchedParent.FirstFailure->ExpectedParent == TEXT("left")
        && MismatchedParent.FirstFailure->Reason.Contains(TEXT("below right"))
        && MismatchedParent.FirstFailure->BlockedDescendants == 1
        && MismatchedParent.FirstFailure->UnreachedUnreal == 1);

    // Several same-named Unreal bones under different parents are explained as
    // one ambiguity and are just as unmapped, so their children stay unreached.
    const FMtoUCharacterDescription AmbiguousParentCharacter = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("left")), 0},
            {FName(TEXT("arm")), 1},
            {FName(TEXT("hand")), 2},
        },
        {},
    };
    const FMtoUTargetDescription AmbiguousParentTarget = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("left")), 0},
            {FName(TEXT("first")), 0},
            {FName(TEXT("second")), 0},
            {FName(TEXT("arm")), 2},
            {FName(TEXT("arm")), 3},
            {FName(TEXT("hand")), 4},
        },
        {},
    };
    const FMtoUNegotiationOutcome AmbiguousParent =
        FMtoUConnectionNegotiator::Negotiate(AmbiguousParentCharacter, AmbiguousParentTarget);
    TestFalse(TEXT("several mismatching parents stay blocking"), AmbiguousParent.bUsable);
    TestTrue(TEXT("both mismatching parents are explained as one ambiguity"),
        AmbiguousParent.MappingAmbiguities.Num() == 1
        && AmbiguousParent.MappingAmbiguities[0].Contains(TEXT("arm")));
    TestTrue(TEXT("the branch below them is unreached while the plain extras stay listed"),
        AmbiguousParent.UnreachedUnrealBones == TArray<FString>({TEXT("hand")})
        && AmbiguousParent.ExtraBones == TArray<FString>({TEXT("first"), TEXT("second")}));
    TestTrue(TEXT("the root cause reports the first unmapped path and its impact"),
        BrokenBranches.FirstFailure.IsSet()
        && BrokenBranches.FirstFailure->MayaPath == TEXT("root/left")
        && BrokenBranches.FirstFailure->ExpectedParent == TEXT("root")
        && BrokenBranches.FirstFailure->Reason.Contains(TEXT("no Unreal bone"))
        && BrokenBranches.FirstFailure->BlockedDescendants == 1
        && BrokenBranches.FirstFailure->UnreachedUnreal == 1);
    TestTrue(TEXT("Morph comparison does not run for a blocking skeleton"),
        BrokenBranches.AcceptedCurveIndices.IsEmpty()
        && BrokenBranches.MayaOnlyMorphNames.IsEmpty()
        && BrokenBranches.UnrealOnlyMorphNames.IsEmpty());

    const FMtoUTargetDescription WrongParentTarget = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("arm")), 0},
            {FName(TEXT("hand")), 0},
        },
        {},
    };
    const FMtoUNegotiationOutcome WrongParent =
        FMtoUConnectionNegotiator::Negotiate(ExactCharacter, WrongParentTarget);
    TestTrue(TEXT("wrong-parent details name both parents"),
        WrongParent.ParentMismatches.Num() == 1
        && WrongParent.ParentMismatches[0].Contains(TEXT("hand"))
        && WrongParent.ParentMismatches[0].Contains(TEXT("arm"))
        && WrongParent.ParentMismatches[0].Contains(TEXT("root")));
    TestTrue(TEXT("structured failures render protocol-ready technical details"),
        WrongParent.TechnicalDetails().Contains(TEXT("Parent mismatches")));

    const FMtoUCharacterDescription DuplicateRootName = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("root")), 0},
        },
        {},
    };
    const FMtoUTargetDescription SuffixedRoot = {
        {
            {FName(TEXT("root1")), INDEX_NONE},
            {FName(TEXT("child")), 0},
        },
        {},
    };
    const FMtoUNegotiationOutcome RootRename =
        FMtoUConnectionNegotiator::Negotiate(DuplicateRootName, SuffixedRoot);
    TestFalse(TEXT("numeric suffix remapping requires an already mapped parent"), RootRename.bUsable);
    TestTrue(TEXT("a root typo is reported as missing instead of fuzzy matched"),
        RootRename.MissingBones.Contains(TEXT("root")));

    const FMtoUCharacterDescription SourceSiblingOrder = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("left")), 0},
            {FName(TEXT("left_tip")), 1},
            {FName(TEXT("right")), 0},
        },
        {},
    };
    const FMtoUTargetDescription TargetSiblingOrder = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("right")), 0},
            {FName(TEXT("left")), 0},
            {FName(TEXT("left_tip")), 2},
        },
        {},
    };
    const FMtoUNegotiationOutcome SiblingOrder =
        FMtoUConnectionNegotiator::Negotiate(SourceSiblingOrder, TargetSiblingOrder);
    TestTrue(TEXT("different sibling array order remains usable"), SiblingOrder.bUsable);
    TestTrue(TEXT("source order retains the aligned target bone indices"),
        SiblingOrder.TargetBoneIndices == TArray<int32>({0, 2, 3, 1}));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUWorldOffsetTest,
    "MtoULiveLink.Protocol.WorldOffset",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUWorldOffsetTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    TestNotNull(TEXT("editor preview world is created"), World);
    if (!World)
    {
        return false;
    }

    const FTransform PlacedTransform(FRotator(10.0, 20.0, 30.0), FVector(100.0, 200.0, 300.0));
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>(
        AMtoULiveLinkActor::StaticClass(), PlacedTransform);
    TestNotNull(TEXT("binding actor is spawned"), Actor);
    if (Actor)
    {
        TestTrue(TEXT("Live Link animation updates continuously in the editor"),
            Actor->GetSkeletalMeshComponent()->GetUpdateAnimationInEditor());
    }

    const FTransform StreamedRoot(FRotator(5.0, 15.0, 25.0), FVector(7.0, 8.0, 9.0));
    FMtoUFrameMessage Frame;
    Frame.Transforms = {{StreamedRoot.GetTranslation(), StreamedRoot.GetRotation(), StreamedRoot.GetScale3D()}};
    const FLiveLinkFrameDataStruct FrameData = FMtoUProtocol::MakeFrameData(Frame, {});
    const FLiveLinkAnimationFrameData* AnimationData = FrameData.Cast<FLiveLinkAnimationFrameData>();
    TestNotNull(TEXT("animation frame is built"), AnimationData);
    if (AnimationData)
    {
        TestTrue(TEXT("Root motion stays in Live Link frame"),
            AnimationData->Transforms[0].Equals(StreamedRoot));
    }
    if (Actor)
    {
        TestTrue(TEXT("Actor placement is unchanged"),
            Actor->GetActorTransform().Equals(PlacedTransform));
    }

    World->DestroyWorld(false);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSourceShutdownTest,
    "MtoULiveLink.Source.IdempotentShutdown",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSourceShutdownTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(0);
    TestTrue(TEXT("port zero source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));
    const int32 Port = ListeningPort(Source);
    TestTrue(TEXT("ephemeral listening port is reported"), Port > 0 && Port <= MAX_uint16);

    Source->StopListener();
    Source->StopListener();
    TestTrue(TEXT("shutdown request remains idempotent"), Source->RequestSourceShutdown());
    TestFalse(TEXT("stopped source is no longer valid"), Source->IsSourceStillValid());

    FSocket* Replacement = Port > 0
        ? BindLoopback(*SocketSubsystem, static_cast<uint16>(Port), true)
        : nullptr;
    TestNotNull(TEXT("worker released its ephemeral listener socket"), Replacement);
    DestroySocket(*SocketSubsystem, Replacement);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSourceSocketFlowTest,
    "MtoULiveLink.Source.SocketFlow",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSourceSocketFlowTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Expected: the rejection paths below log their refusal by design.
    AddExpectedMessagePlain(TEXT("Rejected cache"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 0);
    // Other socket tests leave destroyed editor worlds pending collection.
    // Start this zero/one/two-actor fixture without their global iterator entries.
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    AMtoULiveLinkActor* ExtraActor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("second binding actor fixture is created"), ExtraActor);
    FSocket* MultipleActorClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("multiple-actor validation client connects"), MultipleActorClient);
    const TArray<uint8> MultipleActorInit = Packet(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"Bone01\",-1,[0,0,0,0,0,0,1,1,1,1]],[\"Bone02\",0,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}"));
    TestTrue(TEXT("multiple-actor init is sent"), MultipleActorClient
        && SendBytes(*MultipleActorClient, MultipleActorInit.GetData(), MultipleActorInit.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("multiple actors produce a framed rejection"),
        MultipleActorClient && ReceivePacket(
            *MultipleActorClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("multiple actors use the stable error code"),
        FromUtf8(Payload).Contains(TEXT("MULTIPLE_BINDING_ACTORS")));
    TestFalse(TEXT("failed negotiation requests no background updates"), Source->GetTimeControlView().bConnected);
    DestroySocket(*SocketSubsystem, MultipleActorClient);
    if (ExtraActor)
    {
        ExtraActor->MarkAsGarbage();
    }
    TestTrue(TEXT("source returns to listening after actor-count rejection"),
        WaitForStatus(Source, TEXT("Listening on")));

    FSocket* Primary = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("first Maya client connects"), Primary);
    const USkeletalMesh* TestMesh = Actor
        ? Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
        : nullptr;
    const FReferenceSkeleton* TestSkeleton = TestMesh ? &TestMesh->GetRefSkeleton() : nullptr;
    TestTrue(TEXT("test mesh has the two streamed bones"),
        TestSkeleton && TestSkeleton->GetNum() >= 2);
    const FString RootBoneName = TestSkeleton && TestSkeleton->GetNum() >= 1
        ? TestSkeleton->GetBoneName(0).ToString()
        : TEXT("Bone01");
    const FString ChildBoneName = TestSkeleton && TestSkeleton->GetNum() >= 2
        ? TestSkeleton->GetBoneName(1).ToString()
        : TEXT("Bone02");
    const FString RootBind = TestSkeleton && TestSkeleton->GetNum() >= 1
        ? TransformJson(TestSkeleton->GetRefBonePose()[0])
        : TEXT("[0,0,0,0,0,0,1,1,1,1]");
    const FString ChildBind = TestSkeleton && TestSkeleton->GetNum() >= 2
        ? TransformJson(TestSkeleton->GetRefBonePose()[1])
        : TEXT("[0,0,0,0,0,0,1,1,1,1]");
    const TArray<uint8> Init = Packet(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"%s\",-1,%s],[\"%s\",0,%s]],\"curves\":[\"Missing\"]}"),
        *RootBoneName,
        *RootBind,
        *ChildBoneName,
        *ChildBind));
    if (Primary)
    {
        TestTrue(TEXT("partial init prefix is sent"), SendBytes(*Primary, Init.GetData(), 3));
        FPlatformProcess::Sleep(0.02f);
        TestTrue(TEXT("remaining init bytes are sent"),
            SendBytes(*Primary, Init.GetData() + 3, Init.Num() - 3));
    }

    Payload.Reset();
    TestTrue(TEXT("partial init produces ready response"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    AddInfo(TEXT("SocketFlow initial reply: ") + FromUtf8(Payload));
    TestTrue(TEXT("ready response reports the omitted morph curve"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\""))
        && FromUtf8(Payload).Contains(TEXT("Missing")));
    TestTrue(TEXT("ready response echoes the animation workflow and morph counts"),
        FromUtf8(Payload).Contains(TEXT("\"workflow\":\"animation\""))
        && FromUtf8(Payload).Contains(TEXT("\"target_morph_count\":0"))
        && FromUtf8(Payload).Contains(TEXT("\"accepted_morph_count\":0")));
    TestTrue(TEXT("complete negotiation requests background updates"), Source->GetTimeControlView().bConnected);

    const FMtoUPanelSessionView BeforeSecondary = Source->GetPanelSessionView();
    FSocket* Second = ConnectLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("second TCP client reaches listener"), Second);
    Payload.Reset();
    TestTrue(TEXT("second client receives a framed rejection"),
        Second && ReceivePacket(*Second, Payload));
    TestTrue(TEXT("second client rejection is actionable"),
        FromUtf8(Payload).Contains(TEXT("already has a Maya client")));
    DestroySocket(*SocketSubsystem, Second);
    const FMtoUPanelSessionView AfterSecondary = Source->GetPanelSessionView();
    TestTrue(TEXT("the second client records only a connection refusal"),
        AfterSecondary.bConnected && AfterSecondary.PrimarySessionId == BeforeSecondary.PrimarySessionId
            && AfterSecondary.LastConnectionRefusal.Code == TEXT("SECOND_CLIENT_REJECTED")
            && AfterSecondary.LastConnectionRefusal.SessionId > AfterSecondary.PrimarySessionId
            && AfterSecondary.LastDiagnostic.Code == BeforeSecondary.LastDiagnostic.Code
            && AfterSecondary.LastDiagnostic.SessionId == BeforeSecondary.LastDiagnostic.SessionId
            && AfterSecondary.DiagnosticRevision > BeforeSecondary.DiagnosticRevision);

    const FLiveLinkSubjectKey SubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));
    const TArray<uint8> ReferencePoseFrame = Packet(FString::Printf(
        TEXT("{\"type\":\"frame\",\"transforms\":[%s,%s],\"curves\":[0]}"),
        *RootBind,
        *ChildBind));
    TestTrue(TEXT("target reference-pose diagnostic frame is sent"),
        Primary && SendBytes(
            *Primary, ReferencePoseFrame.GetData(), ReferencePoseFrame.Num()));
    FLiveLinkSubjectFrameData ReferenceEvaluatedFrame;
    const bool bReferenceEvaluated = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), ReferenceEvaluatedFrame))
        {
            return false;
        }
        const FLiveLinkAnimationFrameData* Animation =
            ReferenceEvaluatedFrame.FrameData.Cast<FLiveLinkAnimationFrameData>();
        return Animation && Animation->Transforms.Num() == 2;
    });
    TestTrue(TEXT("target reference-pose frame reaches Live Link"), bReferenceEvaluated);
    if (bReferenceEvaluated && TestSkeleton)
    {
        const FLiveLinkAnimationFrameData* Animation =
            ReferenceEvaluatedFrame.FrameData.Cast<FLiveLinkAnimationFrameData>();
        TestTrue(TEXT("target reference-pose root remains undistorted"),
            Animation->Transforms[0].Equals(TestSkeleton->GetRefBonePose()[0], 1.0e-3f));
        TestTrue(TEXT("target reference-pose child remains undistorted"),
            Animation->Transforms[1].Equals(TestSkeleton->GetRefBonePose()[1], 1.0e-3f));
    }

    const TArray<uint8> NonFinite = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[0,0,0,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[1e400]}"));
    const TArray<uint8> Valid = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[1,2,3,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0.5]}"));
    TArray<uint8> Combined = NonFinite;
    Combined.Append(Valid);
    AddExpectedError(TEXT("Dropped frame: Non-finite curve 0."),
        EAutomationExpectedErrorFlags::Contains, 1);
    TestTrue(TEXT("combined invalid and valid frame packets are sent"),
        Primary && SendBytes(*Primary, Combined.GetData(), Combined.Num()));

    FLiveLinkSubjectFrameData EvaluatedFrame;
    const bool bEvaluated = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), EvaluatedFrame))
        {
            return false;
        }
        const FLiveLinkAnimationFrameData* Animation =
            EvaluatedFrame.FrameData.Cast<FLiveLinkAnimationFrameData>();
        return Animation
            && Animation->Transforms.IsValidIndex(0)
            && Animation->Transforms[0].GetTranslation().Equals(FVector(1.0, 2.0, 3.0));
    });
    TestTrue(TEXT("following valid frame is evaluated after the non-finite frame"), bEvaluated);
    const FMtoUPanelSessionView AfterDrop = Source->GetPanelSessionView();
    TestTrue(TEXT("the primary frame drop still updates the main diagnostic after a secondary refusal"),
        AfterDrop.bConnected && AfterDrop.LastDiagnostic.Code == TEXT("FRAME_DROPPED")
            && AfterDrop.LastDiagnostic.SessionId == AfterSecondary.PrimarySessionId
            && AfterDrop.LastConnectionRefusal.Code == TEXT("SECOND_CLIENT_REJECTED")
            && AfterDrop.LastConnectionRefusal.SessionId == AfterSecondary.LastConnectionRefusal.SessionId);
    if (bEvaluated)
    {
        const FLiveLinkAnimationFrameData* Animation =
            EvaluatedFrame.FrameData.Cast<FLiveLinkAnimationFrameData>();
        TestTrue(TEXT("following valid frame keeps the transmitted root translation"),
            Animation->Transforms[0].GetTranslation().Equals(FVector(1.0, 2.0, 3.0)));
    }

    USkeletalMeshComponent* SkeletalMeshComponent =
        Actor ? Actor->GetSkeletalMeshComponent() : nullptr;
    TestNotNull(TEXT("binding actor exposes its skeletal mesh component"), SkeletalMeshComponent);
    TestTrue(TEXT("editor skeletal mesh component tick is enabled"),
        SkeletalMeshComponent && SkeletalMeshComponent->IsComponentTickEnabled());
    TestTrue(TEXT("editor skeletal mesh component is registered"),
        SkeletalMeshComponent && SkeletalMeshComponent->IsRegistered());
    TestTrue(TEXT("editor world actors are initialized"),
        World && World->AreActorsInitialized());
    ULiveLinkInstance* LiveLinkInstance = SkeletalMeshComponent
        ? Cast<ULiveLinkInstance>(SkeletalMeshComponent->GetAnimInstance())
        : nullptr;
    TestNotNull(TEXT("binding actor owns a Live Link animation instance"), LiveLinkInstance);
    TestTrue(TEXT("Live Link animation evaluation is enabled"),
        LiveLinkInstance && LiveLinkInstance->GetEnableLiveLinkEvaluation());

    const TArray<uint8> NextValid = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[11,12,13,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0.75]}"));
    TestTrue(TEXT("next editor animation frame is sent"),
        Primary && SendBytes(*Primary, NextValid.GetData(), NextValid.Num()));
    bool bSecondFrameEvaluated = false;
    bool bSubjectEvaluatedAfterSecondSend = false;
    FVector LastCachedRoot = FVector::ZeroVector;
    PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        FLiveLinkSubjectFrameData SecondFrame;
        if (LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), SecondFrame))
        {
            if (const FLiveLinkAnimationFrameData* Animation =
                    SecondFrame.FrameData.Cast<FLiveLinkAnimationFrameData>())
            {
                if (Animation->Transforms.IsValidIndex(0))
                {
                    bSubjectEvaluatedAfterSecondSend = true;
                    LastCachedRoot = Animation->Transforms[0].GetTranslation();
                    bSecondFrameEvaluated = LastCachedRoot.Equals(FVector(11.0, 12.0, 13.0));
                }
            }
        }
        return bSecondFrameEvaluated;
    });
    TestTrue(TEXT("Live Link subject remains evaluable after the second send"),
        bSubjectEvaluatedAfterSecondSend);
    if (!bSecondFrameEvaluated)
    {
        AddError(FString::Printf(
            TEXT("Expected second cached root (11, 12, 13), got %s."),
            *LastCachedRoot.ToString()));
    }
    TestTrue(TEXT("second frame reaches the Live Link subject cache"), bSecondFrameEvaluated);

    // Cached Playback round trip on the same negotiated connection: enter,
    // upload a complete cache with identity and authoritative revision,
    // receive identity-matched Ready, then let Unreal apply every frame
    // locally exactly once in order while Maya sends no animation data.
    FLiveLinkSubjectFrameData CachedEvaluated;
    auto SendLine = [&](const FString& Text)
    {
        const TArray<uint8> Bytes = Packet(Text);
        return Primary && SendBytes(*Primary, Bytes.GetData(), Bytes.Num());
    };
    TestTrue(TEXT("cache entry is sent"),
        SendLine(TEXT("{\"type\":\"cache_enter\"}")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestTrue(TEXT("cache entry retains updates"), Source->GetTimeControlView().bConnected);
    TestTrue(TEXT("cache_begin is sent"),
        SendLine(TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30,\"start_frame\":2001,\"end_frame\":2002,\"frame_count\":2,\"payload_size\":512}")));
    TestTrue(TEXT("cached frame 0 is sent"),
        SendLine(TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[21,22,23,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}")));
    TestTrue(TEXT("negative cached frame index keeps the session open"),
        SendLine(TEXT("{\"type\":\"cache_frame\",\"index\":-1,\"transforms\":[[21,22,23,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}")));
    Payload.Reset();
    TestTrue(TEXT("negative index reports the stable index error"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("negative index uses CACHE_FRAME_INDEX_INVALID without closing"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"error\""))
        && FromUtf8(Payload).Contains(TEXT("CACHE_FRAME_INDEX_INVALID")));

    TestTrue(TEXT("recoverable cache error retains updates"), Source->GetTimeControlView().bConnected);
    // A declared payload_size below the actual uploaded bytes is rejected
    // atomically while keeping the same streaming session usable.
    TestTrue(TEXT("underdeclared cache_begin is sent"),
        SendLine(TEXT("{\"type\":\"cache_begin\",\"upload_id\":2,\"revision\":9,\"fps\":30,\"start_frame\":2001,\"end_frame\":2002,\"frame_count\":2,\"payload_size\":64}")));
    TestTrue(TEXT("frame exceeding the declared size is sent"),
        SendLine(TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[61,62,63,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}")));
    Payload.Reset();
    TestTrue(TEXT("low-declared-size upload reports CACHE_PAYLOAD_TOO_LARGE"),
        Primary && ReceivePacket(*Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("size violation uses the stable resource code"),
        FromUtf8(Payload).Contains(TEXT("CACHE_PAYLOAD_TOO_LARGE")));

    TestTrue(TEXT("valid upload begins after the rejected attempt"),
        SendLine(TEXT("{\"type\":\"cache_begin\",\"upload_id\":3,\"revision\":9,\"fps\":30,\"start_frame\":2001,\"end_frame\":2002,\"frame_count\":2,\"payload_size\":512}"))
        && SendLine(TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[21,22,23,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendLine(TEXT("{\"type\":\"cache_frame\",\"index\":1,\"transforms\":[[31,32,33,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendLine(TEXT("{\"type\":\"cache_end\"}")));

    Payload.Reset();
    TestTrue(TEXT("complete upload produces identity-matched cache_ready"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    {
        const FString ReadyText = FromUtf8(Payload);
        TestTrue(TEXT("cache_ready echoes upload identity, revision and count"),
            ReadyText.Contains(TEXT("\"type\":\"cache_ready\""))
            && ReadyText.Contains(TEXT("\"upload_id\":3"))
            && ReadyText.Contains(TEXT("\"revision\":9"))
            && ReadyText.Contains(TEXT("\"frame_count\":2")));
    }
    {
        const FMtoUCachePlaybackView View = Source->GetActorCachePlaybackView(*Actor);
        TestTrue(TEXT("complete upload waits for a UE play action"), View.CanPlay());
        TestFalse(TEXT("upload validation does not start playback"), View.CanStop());
        TestEqual(TEXT("actor shows source range start"), View.StartFrame, 2001);
        TestEqual(TEXT("actor shows source range end"), View.EndFrame, 2002);
        TestEqual(TEXT("no pose is applied before play"), View.CurrentSourceFrame, INDEX_NONE);
    }

    TestTrue(TEXT("ready cache retains updates"), Source->GetTimeControlView().bConnected);
    // A recoverably rejected begin switches intake to its own poisoned
    // identity. Frames/end already pipelined behind it are discarded without
    // touching the ready upload or producing an error flood.
    TArray<uint8> RejectedBeginPipeline = Packet(TEXT(
        "{\"type\":\"cache_begin\",\"upload_id\":4,\"revision\":9,\"fps\":0,"
        "\"start_frame\":1,\"end_frame\":1,\"frame_count\":1,\"payload_size\":256}"));
    RejectedBeginPipeline.Append(Packet(TEXT(
        "{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[71,72,73,0,0,0,1,1,1,1],"
        "[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}")));
    RejectedBeginPipeline.Append(Packet(TEXT("{\"type\":\"cache_end\"}")));
    TestTrue(TEXT("rejected begin and its pipelined upload are sent together"),
        Primary && SendBytes(
            *Primary, RejectedBeginPipeline.GetData(), RejectedBeginPipeline.Num()));
    Payload.Reset();
    TestTrue(TEXT("rejected begin reports one recoverable metadata error"),
        Primary && ReceivePacket(*Primary, Payload));
    const FString RejectedBeginError = FromUtf8(Payload);
    TestTrue(TEXT("rejected begin error echoes only its new upload identity"),
        RejectedBeginError.Contains(TEXT("CACHE_METADATA_INVALID"))
        && RejectedBeginError.Contains(TEXT("\"upload_id\":4")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestEqual(TEXT("poisoned pipelined frames gain no parsed queue ownership"),
        Source->GetQueuedCacheFrameCount(), 0);
    {
        uint8 Buffer[4096];
        int32 Read = 0;
        const bool bSilent = !Primary->Recv(Buffer, sizeof(Buffer), Read) || Read <= 0;
        TestTrue(TEXT("poisoned frame/end data produces no error flood"), bSilent);
    }

    // While the cache owns the session, live frames must not reach Live Link.
    const TArray<uint8> IntrudingLiveFrame = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[99,98,97,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"));
    TestTrue(TEXT("intruding live frame is sent during ownership"),
        Primary && SendBytes(*Primary, IntrudingLiveFrame.GetData(), IntrudingLiveFrame.Num()));
    {
        FPlatformProcess::Sleep(0.05f);
        Source->Update();
        // Wire silence is the wire-level guarantee; Live Link keeps older
        // frames evaluable, so the actor-visible proof is that the intruding
        // translation never appears while the cache owns playback.
        uint8 Buffer[4096];
        int32 Read = 0;
        const bool bSilent = !Primary->Recv(Buffer, sizeof(Buffer), Read) || Read <= 0;
        TestTrue(TEXT("intruding live frame produces no reply"), bSilent);
    }

    TestTrue(TEXT("Unreal actor action starts the verified cache"),
        Source->StartActorCachedPlayback(*Actor));
    Payload.Reset();
    TestTrue(TEXT("Maya receives the identity-scoped UE play outcome"),
        Primary && ReceivePacket(*Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("play outcome identifies the validated upload and attempt"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_playing\""))
        && FromUtf8(Payload).Contains(TEXT("\"upload_id\":3"))
        && FromUtf8(Payload).Contains(TEXT("\"play_id\":1")));
    bool bFirstCachedPoseApplied = false;
    bool bSecondCachedPoseApplied = false;
    bool bIntruderVisible = false;
    FVector CacheRoot = FVector::ZeroVector;
    FString CompletionPayload;
    PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        if (LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), CachedEvaluated))
        {
            if (const FLiveLinkAnimationFrameData* Animation =
                    CachedEvaluated.FrameData.Cast<FLiveLinkAnimationFrameData>())
            {
                CacheRoot = Animation->Transforms[0].GetTranslation();
                bIntruderVisible |= CacheRoot.Equals(FVector(99.0, 98.0, 97.0));
            }
        }
        bFirstCachedPoseApplied =
            bFirstCachedPoseApplied || CacheRoot.Equals(FVector(21.0, 22.0, 23.0));
        bSecondCachedPoseApplied = CacheRoot.Equals(FVector(31.0, 32.0, 33.0));
        if (bSecondCachedPoseApplied)
        {
            // Drain progress/completion replies arriving for this attempt.
            uint8 Buffer[65536];
            int32 Read = 0;
            while (Primary->Recv(Buffer, sizeof(Buffer), Read) && Read > 0)
            {
                CompletionPayload.Append(FromUtf8(TArray<uint8>(Buffer, Read)));
            }
            return CompletionPayload.Contains(TEXT("\"type\":\"cache_complete\""));
        }
        return false;
    });
    TestTrue(TEXT("first cached pose is applied before any later pose"), bFirstCachedPoseApplied);
    TestTrue(TEXT("second cached pose is applied in order at the captured rate"),
        bSecondCachedPoseApplied);
    TestFalse(TEXT("intruding live pose never becomes actor-visible during playback"),
        bIntruderVisible);
    TestTrue(TEXT("completion carries play identity, applied count and duration"),
        CompletionPayload.Contains(TEXT("\"type\":\"cache_complete\""))
        && CompletionPayload.Contains(TEXT("\"play_id\":1"))
        && CompletionPayload.Contains(TEXT("\"applied_frame_count\":2"))
        && CompletionPayload.Contains(TEXT("elapsed_seconds")));
    TestEqual(TEXT("actor shows the final applied source frame"),
        Source->GetActorCachePlaybackView(*Actor).CurrentSourceFrame, 2002);
    TestTrue(TEXT("completed cache retains updates"), Source->GetTimeControlView().bConnected);
    TestTrue(TEXT("Unreal can replay the retained cache"),
        Source->StartActorCachedPlayback(*Actor));
    Payload.Reset();
    TestTrue(TEXT("replay-again outcome is sent"),
        Primary && ReceivePacket(*Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("replay-again uses a fresh play identity"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_playing\""))
        && FromUtf8(Payload).Contains(TEXT("\"play_id\":2")));
    TestTrue(TEXT("Unreal can stop its replay without clearing the cache"),
        Source->StopActorCachedPlayback(*Actor));
    Payload.Reset();
    TestTrue(TEXT("stop outcome is sent"),
        Primary && ReceivePacket(*Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("stop retains the second attempt's identity"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_stopped\""))
        && FromUtf8(Payload).Contains(TEXT("\"play_id\":2")));
    TestTrue(TEXT("stopped cache remains playable"),
        Source->GetActorCachePlaybackView(*Actor).CanPlay());

    TestTrue(TEXT("stopped cache retains updates"), Source->GetTimeControlView().bConnected);
    // The valid upload after the rejected identity is admitted normally.
    TestTrue(TEXT("new upload after poisoned identity is sent"),
        SendLine(TEXT("{\"type\":\"cache_begin\",\"upload_id\":5,\"revision\":9,\"fps\":30,\"start_frame\":3001,\"end_frame\":3001,\"frame_count\":1,\"payload_size\":256}"))
        && SendLine(TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[51,52,53,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendLine(TEXT("{\"type\":\"cache_end\"}")));
    Payload.Reset();
    TestTrue(TEXT("new upload after poison reaches ready"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("ready response belongs to the newer upload"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_ready\""))
        && FromUtf8(Payload).Contains(TEXT("\"upload_id\":5")));

    // Far-surplus cardinalities stay under the framing ceiling but are
    // rejected before parsed transform/curve arrays gain queue ownership.
    FString ExcessTransforms;
    FString ExcessCurves;
    constexpr int32 ExcessCount = 4096;
    ExcessTransforms.Reserve(ExcessCount * 24);
    ExcessCurves.Reserve(ExcessCount * 2);
    for (int32 Index = 0; Index < ExcessCount; ++Index)
    {
        if (Index > 0)
        {
            ExcessTransforms += TEXT(",");
            ExcessCurves += TEXT(",");
        }
        ExcessTransforms += TEXT("[0,0,0,0,0,0,1,1,1,1]");
        ExcessCurves += TEXT("0");
    }
    const TArray<uint8> ExcessFrame = Packet(FString::Printf(TEXT(
        "{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[%s],\"curves\":[%s]}"),
        *ExcessTransforms,
        *ExcessCurves));
    TestTrue(TEXT("surplus-count fixture stays below the framing ceiling"),
        ExcessFrame.Num() - 8 < FMtoUProtocol::MaxMessageBytes);
    TestTrue(TEXT("surplus-count upload begin is sent"),
        SendLine(TEXT("{\"type\":\"cache_begin\",\"upload_id\":6,\"revision\":9,\"fps\":30,\"start_frame\":4001,\"end_frame\":4001,\"frame_count\":1,\"payload_size\":1000000}")));
    TestTrue(TEXT("surplus-count cache frame is sent"), Primary && SendBytes(
        *Primary, ExcessFrame.GetData(), ExcessFrame.Num()));
    FPlatformProcess::Sleep(0.05f);
    TestEqual(TEXT("surplus-count frame gains no parsed queue ownership"),
        Source->GetQueuedCacheFrameCount(), 0);
    Payload.Reset();
    TestTrue(TEXT("surplus-count frame reports a recoverable error"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("surplus-count error is stable and identity-scoped"),
        FromUtf8(Payload).Contains(TEXT("CACHE_FRAME_CONTENTS_INVALID"))
        && FromUtf8(Payload).Contains(TEXT("\"upload_id\":6")));

    // Switching back to live preview clears the Unreal buffer first; the
    // cleared outcome arrives before the resumed live pose can be evaluated.
    TestTrue(TEXT("cache_clear is sent"),
        SendLine(TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}")));
    Payload.Reset();
    TestTrue(TEXT("clear is acknowledged"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("cleared outcome received"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_cleared\"")));
    const TArray<uint8> AfterClearLive = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[41,42,43,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"));
    TestTrue(TEXT("live frame after clear is sent"),
        Primary && SendBytes(*Primary, AfterClearLive.GetData(), AfterClearLive.Num()));
    bool bLiveResumed = false;
    PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        FLiveLinkSubjectFrameData ResumedFrame;
        if (LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), ResumedFrame))
        {
            if (const FLiveLinkAnimationFrameData* Animation =
                    ResumedFrame.FrameData.Cast<FLiveLinkAnimationFrameData>())
            {
                bLiveResumed = Animation->Transforms.IsValidIndex(0)
                    && Animation->Transforms[0].GetTranslation().Equals(FVector(41.0, 42.0, 43.0));
            }
        }
        return bLiveResumed;
    });
    TestTrue(TEXT("live sampling resumes after the cached session clears"), bLiveResumed);

    // An older clear cannot reset the worker's upload stamp before the Game
    // Thread rejects it; subsequent frames still belong to this upload.
    TestTrue(TEXT("new cache entry after clear is sent"),
        SendLine(TEXT("{\"type\":\"cache_enter\"}")));
    TestTrue(TEXT("new two-frame upload begins"),
        SendLine(TEXT("{\"type\":\"cache_begin\",\"upload_id\":7,\"revision\":9,\"fps\":30,\"start_frame\":5001,\"end_frame\":5002,\"frame_count\":2,\"payload_size\":512}"))
        && SendLine(TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[11,12,13,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}")));
    TestTrue(TEXT("old clear identity is sent during the new upload"),
        SendLine(TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}")));
    Payload.Reset();
    TestTrue(TEXT("old clear identity is rejected"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("old clear rejection is a metadata error"),
        FromUtf8(Payload).Contains(TEXT("CACHE_METADATA_INVALID")));
    TestTrue(TEXT("new upload continues after stale clear"),
        SendLine(TEXT("{\"type\":\"cache_frame\",\"index\":1,\"transforms\":[[21,22,23,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendLine(TEXT("{\"type\":\"cache_end\"}")));
    Payload.Reset();
    TestTrue(TEXT("new upload reaches Ready after stale clear"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("ready belongs to upload seven"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_ready\""))
        && FromUtf8(Payload).Contains(TEXT("\"upload_id\":7")));
    TestTrue(TEXT("fresh clear identity releases upload seven"),
        SendLine(TEXT("{\"type\":\"cache_clear\",\"clear_id\":2}")));
    Payload.Reset();
    TestTrue(TEXT("fresh clear is acknowledged"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("clear acknowledgement echoes its own identity"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_cleared\""))
        && FromUtf8(Payload).Contains(TEXT("\"clear_id\":2")));

    const TArray<uint8> WrongCount = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[],\"curves\":[0.5]}"));
    TestTrue(TEXT("structurally invalid frame is sent"),
        Primary && SendBytes(*Primary, WrongCount.GetData(), WrongCount.Num()));
    TestTrue(TEXT("structural count mismatch closes the session"),
        Primary && WaitForClose(*Primary));

    TestTrue(TEXT("disconnected session returns source to listening"),
        WaitForStatus(Source, TEXT("Listening on")));
    const bool bDisconnectedFrameCleared = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        FLiveLinkSubjectFrameData StaleFrame;
        return !LiveLinkClient.EvaluateFrameFromSource_AnyThread(
            SubjectKey, ULiveLinkAnimationRole::StaticClass(), StaleFrame);
    });
    TestTrue(TEXT("disconnect clears the last streamed pose"), bDisconnectedFrameCleared);
    TestFalse(TEXT("disconnect releases background updates"), Source->GetTimeControlView().bConnected);

    DestroySocket(*SocketSubsystem, Primary);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCacheClearRestoresLivePreviewTest,
    "MtoULiveLink.Source.CacheClearRestoresLivePreview",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCacheClearRestoresLivePreviewTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Expected: the rejection paths below log their refusal by design.
    AddExpectedMessagePlain(TEXT("Rejected cache"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 0);
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World)
    {
        return false;
    }
    if (GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = AddBoundActor(*World);
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    // Collect prior tests' destroyed-world actors so this negotiation never
    // sees a stale second binding actor (same pattern as the reconnect test).
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    if (!Actor)
    {
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
        World->DestroyWorld(false);
        return false;
    }

    // Save the configured Realtime preference independently of temporary updates.
    TArray<TPair<FLevelEditorViewportClient*, bool>> SavedBaseRealtime;
#if WITH_EDITOR
    if (GEditor)
    {
        for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
        {
            if (ViewportClient)
            {
                bool bBase = false;
                ViewportClient->SaveRealtimeStateToConfig(bBase);
                SavedBaseRealtime.Add(TPair<FLevelEditorViewportClient*, bool>(ViewportClient, bBase));
            }
        }
    }
#endif

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const USkeletalMesh* TestMesh = Actor
        ? Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
        : nullptr;
    const FReferenceSkeleton* TestSkeleton = TestMesh ? &TestMesh->GetRefSkeleton() : nullptr;
    TestTrue(TEXT("test mesh has the two streamed bones"),
        TestSkeleton && TestSkeleton->GetNum() >= 2);
    const FString RootBoneName = TestSkeleton && TestSkeleton->GetNum() >= 1
        ? TestSkeleton->GetBoneName(0).ToString()
        : TEXT("Bone01");
    const FString ChildBoneName = TestSkeleton && TestSkeleton->GetNum() >= 2
        ? TestSkeleton->GetBoneName(1).ToString()
        : TEXT("Bone02");
    const FString RootBind = TestSkeleton && TestSkeleton->GetNum() >= 1
        ? TransformJson(TestSkeleton->GetRefBonePose()[0])
        : TEXT("[0,0,0,0,0,0,1,1,1,1]");
    const FString ChildBind = TestSkeleton && TestSkeleton->GetNum() >= 2
        ? TransformJson(TestSkeleton->GetRefBonePose()[1])
        : TEXT("[0,0,0,0,0,0,1,1,1,1]");
    const FLiveLinkSubjectKey SubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));

    auto SendText = [&](FSocket* Client, const FString& Text) -> bool
    {
        if (!Client)
        {
            return false;
        }
        const TArray<uint8> Bytes = Packet(Text);
        return SendBytes(*Client, Bytes.GetData(), Bytes.Num());
    };
    auto ReceiveText = [&](FSocket* Client) -> FString
    {
        TArray<uint8> Payload;
        if (!Client || !ReceivePacket(*Client, Payload, [&]() { Source->Update(); }))
        {
            return FString();
        }
        return FromUtf8(Payload);
    };
    auto CountLevelViewports = [&]() -> int32
    {
#if WITH_EDITOR
        int32 Count = 0;
        if (GEditor)
        {
            for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
            {
                if (ViewportClient)
                {
                    ++Count;
                }
            }
        }
        return Count;
#else
        return 0;
#endif
    };
    // Strict host checks: an empty viewport set must never count as proof.
    // Preference assertions require at least one real level viewport.
    auto HasDemand = [&]() { return Source->GetTimeControlView().bConnected; };
    auto HasNoDemand = [&]() { return !Source->GetTimeControlView().bConnected; };
    auto BaseRealtimeMatches = [&](bool bExpectedBase) -> bool
    {
#if WITH_EDITOR
        if (!GEditor || CountLevelViewports() == 0)
        {
            return false;
        }
        for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
        {
            bool bBase = false;
            if (ViewportClient)
            {
                ViewportClient->SaveRealtimeStateToConfig(bBase);
            }
            if (ViewportClient && bBase != bExpectedBase)
            {
                return false;
            }
        }
#else
        return false;
#endif
        return true;
    };
    auto WaitEvaluatedRoot = [&](const FVector& Expected) -> bool
    {
        return PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            FLiveLinkSubjectFrameData Evaluated;
            if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                    SubjectKey, ULiveLinkAnimationRole::StaticClass(), Evaluated))
            {
                return false;
            }
            const FLiveLinkAnimationFrameData* Animation =
                Evaluated.FrameData.Cast<FLiveLinkAnimationFrameData>();
            return Animation && Animation->Transforms.IsValidIndex(0)
                && Animation->Transforms[0].GetTranslation().Equals(Expected);
        });
    };
    // Visible-chain proof: pump the ordinary Live Link tick plus the component
    // animation tick, then read the displayed skeletal bone. This exercises
    // the LiveLinkInstance -> SkeletalMeshComponent path instead of only
    // proving the subject cache is readable.
    FVector LastDisplayedSeen = FVector::ZeroVector;
    bool bDisplaySeen = false;
    auto WaitDisplayedRoot = [&](const FVector& Expected) -> bool
    {
        const FName RootBoneId(*RootBoneName);
        LastDisplayedSeen = FVector::ZeroVector;
        bDisplaySeen = false;
        return PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            USkeletalMeshComponent* Display =
                Actor ? Actor->GetSkeletalMeshComponent() : nullptr;
            if (!Display || !Display->IsRegistered())
            {
                return false;
            }
            // The transient test world tick does not drive skeletal animation;
            // the explicit component animation tick is the per-frame editor
            // path that evaluates the Live Link instance into bone transforms.
            Display->TickAnimation(1.0f / 60.0f, false);
            Display->RefreshBoneTransforms();
            // World space is what the viewport shows: it follows the stream
            // whether the retarget applies root translation to the bone or
            // carries it as actor root motion.
            const FTransform Displayed =
                Display->GetBoneTransform(RootBoneId, RTS_World);
            LastDisplayedSeen = Displayed.GetTranslation();
            bDisplaySeen = true;
            return LastDisplayedSeen.Equals(Expected, 1.0f);
        });
    };
    auto SendLiveAndExpect = [&](FSocket* Client, const FVector& Root, const TCHAR* What) -> void
    {
        const FString Text = FString::Printf(
            TEXT("{\"type\":\"frame\",\"transforms\":[[%.17g,%.17g,%.17g,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"),
            Root.X, Root.Y, Root.Z);
        TestTrue(What, Client && SendText(Client, Text));
        TestTrue(*(FString(What) + TEXT(" reaches Live Link")), WaitEvaluatedRoot(Root));
        const bool bDisplayed = WaitDisplayedRoot(Root);
        if (!bDisplayed)
        {
            AddError(FString::Printf(TEXT("%s: displayed bone %s, expected %s."),
                What,
                bDisplaySeen ? *LastDisplayedSeen.ToString() : TEXT("<unseen>"),
                *Root.ToString()));
        }
        TestTrue(*(FString(What) + TEXT(" reaches the displayed bone through the editor tick")),
            bDisplayed);
    };

    FSocket* Primary = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("first Maya client connects"), Primary);
    if (!Primary)
    {
        LiveLinkClient.RemoveSource(Source);
        if (World)
        {
            World->DestroyWorld(false);
            if (GEngine)
            {
                GEngine->DestroyWorldContext(World);
            }
        }
        return false;
    }
    const TArray<uint8> Init = Packet(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"%s\",-1,%s],[\"%s\",0,%s]],\"curves\":[\"Missing\"]}"),
        *RootBoneName,
        *RootBind,
        *ChildBoneName,
        *ChildBind));
    TestTrue(TEXT("init is sent"), SendBytes(*Primary, Init.GetData(), Init.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("negotiation reaches ready"), ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("ready response is received"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\"")));
    TestTrue(TEXT("connected stream requests background updates"), HasDemand());
    TestTrue(TEXT("at least one real level viewport backs the preference check"),
        CountLevelViewports() > 0);
    USkeletalMeshComponent* DisplayComponent =
        Actor ? Actor->GetSkeletalMeshComponent() : nullptr;
    TestNotNull(TEXT("binding actor exposes its skeletal mesh component"), DisplayComponent);
    TestTrue(TEXT("editor skeletal mesh component tick is enabled"),
        DisplayComponent && DisplayComponent->IsComponentTickEnabled());
    TestTrue(TEXT("editor skeletal mesh component is registered"),
        DisplayComponent && DisplayComponent->IsRegistered());
    ULiveLinkInstance* DisplayInstance = DisplayComponent
        ? Cast<ULiveLinkInstance>(DisplayComponent->GetAnimInstance())
        : nullptr;
    TestNotNull(TEXT("binding actor owns a Live Link animation instance"), DisplayInstance);
    TestTrue(TEXT("Live Link animation evaluation is enabled"),
        DisplayInstance && DisplayInstance->GetEnableLiveLinkEvaluation());

    // Disable the configured viewport Realtime and verify the connection
    // demand survives without changing that setting.
#if WITH_EDITOR
    if (GEditor)
    {
        for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
        {
            if (ViewportClient)
            {
                ViewportClient->SetRealtime(false);
            }
        }
    }
#endif
    TestTrue(TEXT("connection keeps background updates while base is off"), HasDemand());
    SendLiveAndExpect(Primary, FVector(41.0, 42.0, 43.0), TEXT("initial live frame is sent"));

    // Normal leave and capture cancellation share one path: enter cached
    // ownership, then clear without any upload before live resumes.
    TestTrue(TEXT("cache entry is sent"), SendText(Primary, TEXT("{\"type\":\"cache_enter\"}")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestTrue(TEXT("cached entry retains background updates"), HasDemand());
    TestTrue(TEXT("cached entry preserves configured realtime off"), BaseRealtimeMatches(false));
    TestTrue(TEXT("cache clear is sent"), SendText(Primary, TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}")));
    TestTrue(TEXT("clear is acknowledged"),
        ReceiveText(Primary).Contains(TEXT("\"type\":\"cache_cleared\"")));
    TestTrue(TEXT("leaving cached ownership retains background updates"), HasDemand());
    SendLiveAndExpect(Primary, FVector(51.0, 52.0, 53.0), TEXT("live frame after clear is sent"));

    // Repeated switches keep the same connection demand.
    TestTrue(TEXT("second cache entry is sent"), SendText(Primary, TEXT("{\"type\":\"cache_enter\"}")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestTrue(TEXT("second entry retains background updates"), HasDemand());
    TestTrue(TEXT("second entry preserves configured realtime off"), BaseRealtimeMatches(false));
    TestTrue(TEXT("second cache clear is sent"), SendText(Primary, TEXT("{\"type\":\"cache_clear\",\"clear_id\":2}")));
    TestTrue(TEXT("second clear is acknowledged"),
        ReceiveText(Primary).Contains(TEXT("\"type\":\"cache_cleared\"")));
    TestTrue(TEXT("repeated clear retains background updates again"), HasDemand());
    SendLiveAndExpect(Primary, FVector(61.0, 62.0, 63.0), TEXT("live frame after second clear is sent"));

    // Recapture can clear cached ownership, re-enter, then fail before
    // cache_begin while creating Maya's temporary file. The final clear must
    // return UE to Idle so the next live pose reaches the display.
    TestTrue(TEXT("recapture starts in cached mode"), SendText(Primary, TEXT("{\"type\":\"cache_enter\"}")));
    TestTrue(TEXT("recapture sends its first clear"),
        SendText(Primary, TEXT("{\"type\":\"cache_clear\",\"clear_id\":3}")));
    TestTrue(TEXT("recapture clear is acknowledged"),
        ReceiveText(Primary).Contains(TEXT("\"type\":\"cache_cleared\"")));
    TestTrue(TEXT("recapture re-enters cached mode"), SendText(Primary, TEXT("{\"type\":\"cache_enter\"}")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestTrue(TEXT("cache creation failure starts from cached ownership"), HasDemand());
    TestTrue(TEXT("cache creation failure sends final clear"),
        SendText(Primary, TEXT("{\"type\":\"cache_clear\",\"clear_id\":4}")));
    TestTrue(TEXT("cache creation failure clear is acknowledged"),
        ReceiveText(Primary).Contains(TEXT("\"type\":\"cache_cleared\"")));
    TestTrue(TEXT("cache creation failure retains background updates"), HasDemand());
    SendLiveAndExpect(Primary, FVector(66.0, 67.0, 68.0),
        TEXT("live frame after cache creation failure is sent"));

    // A recoverable upload validation failure drops to Idle and must restore
    // the same live preview behavior, with the ordered clear keeping the
    // Maya recovery path ahead of resumed live poses.
    TestTrue(TEXT("failure-path cache entry is sent"), SendText(Primary, TEXT("{\"type\":\"cache_enter\"}")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestTrue(TEXT("failure-path entry retains background updates"), HasDemand());
    TestTrue(TEXT("failure-path entry preserves configured realtime off"), BaseRealtimeMatches(false));
    TestTrue(TEXT("mismatched-revision upload is sent"),
        SendText(Primary, TEXT("{\"type\":\"cache_begin\",\"upload_id\":7,\"revision\":8,\"fps\":30,\"start_frame\":2001,\"end_frame\":2001,\"frame_count\":1,\"payload_size\":256}")));
    TestTrue(TEXT("mismatched revision reports a recoverable error"),
        ReceiveText(Primary).Contains(TEXT("CACHE_REVISION_MISMATCH")));
    TestTrue(TEXT("recoverable failure retains background updates"), HasDemand());
    TestTrue(TEXT("recovery clear is sent"), SendText(Primary, TEXT("{\"type\":\"cache_clear\",\"clear_id\":5}")));
    TestTrue(TEXT("recovery clear is acknowledged"),
        ReceiveText(Primary).Contains(TEXT("\"type\":\"cache_cleared\"")));
    TestTrue(TEXT("recovery clear keeps background updates"), HasDemand());
    SendLiveAndExpect(Primary, FVector(71.0, 72.0, 73.0), TEXT("live frame after recovery is sent"));

    // Disconnect under base-off releases demand and preserves
    // the disabled base. The worker reports Listening immediately, but the
    // game-thread disconnect cleanup runs on Update, so pump it first.
    DestroySocket(*SocketSubsystem, Primary);
    TestTrue(TEXT("disconnected session returns source to listening"),
        WaitForStatus(Source, TEXT("Listening on")));
    TestTrue(TEXT("disconnect cleanup removes the background update demand"), PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            return HasNoDemand();
        }));
    TestTrue(TEXT("disconnect removes the background update demand"), HasNoDemand());
    TestTrue(TEXT("disconnect preserves the disabled base realtime"), BaseRealtimeMatches(false));
    // Initially-on phase on a fresh negotiation of the same listener: raise the
    // base first so this connection starts with Realtime on, then prove the
    // same enter/clear cycle keeps the preview refreshing and the display bone
    // tracking consecutive distinct poses through the normal editor tick.
#if WITH_EDITOR
    if (GEditor)
    {
        for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
        {
            if (ViewportClient)
            {
                ViewportClient->SetRealtime(true);
            }
        }
    }
#endif
    FSocket* Reconnect = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("reconnected Maya client connects"), Reconnect);
    if (!Reconnect)
    {
#if WITH_EDITOR
        if (GEditor)
        {
            for (const TPair<FLevelEditorViewportClient*, bool>& Saved : SavedBaseRealtime)
            {
                if (Saved.Key)
                {
                    Saved.Key->SetRealtime(Saved.Value);
                }
            }
        }
#endif
        LiveLinkClient.RemoveSource(Source);
        if (World)
        {
            World->DestroyWorld(false);
            if (GEngine)
            {
                GEngine->DestroyWorldContext(World);
            }
        }
        return false;
    }
    TestTrue(TEXT("reconnected init is sent"), SendBytes(*Reconnect, Init.GetData(), Init.Num()));
    Payload.Reset();
    TestTrue(TEXT("reconnected negotiation reaches ready"), ReceivePacket(
        *Reconnect, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("reconnected stream requests background updates"), HasDemand());
    SendLiveAndExpect(Reconnect, FVector(81.0, 82.0, 83.0), TEXT("initial live frame on base-on is sent"));
    TestTrue(TEXT("base-on cache entry is sent"), SendText(Reconnect, TEXT("{\"type\":\"cache_enter\"}")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestTrue(TEXT("base-on entry retains background updates"), HasDemand());
    TestTrue(TEXT("base-on entry keeps the enabled base realtime"), BaseRealtimeMatches(true));
    TestTrue(TEXT("base-on cache clear is sent"), SendText(Reconnect, TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}")));
    TestTrue(TEXT("base-on clear is acknowledged"),
        ReceiveText(Reconnect).Contains(TEXT("\"type\":\"cache_cleared\"")));
    TestTrue(TEXT("base-on clear retains background updates"), HasDemand());
    SendLiveAndExpect(Reconnect, FVector(91.0, 92.0, 93.0), TEXT("live frame after base-on clear is sent"));
    // Active shutdown while still connected releases demand without
    // touching the enabled base preference.
    Source->StopListener();
    TestTrue(TEXT("active shutdown removes the background update demand"), HasNoDemand());
    TestTrue(TEXT("active shutdown preserves the enabled base realtime"), BaseRealtimeMatches(true));
    DestroySocket(*SocketSubsystem, Reconnect);
    LiveLinkClient.RemoveSource(Source);

    // Restore the user's original viewport Realtime preference.
#if WITH_EDITOR
    if (GEditor)
    {
        for (const TPair<FLevelEditorViewportClient*, bool>& Saved : SavedBaseRealtime)
        {
            if (Saved.Key)
            {
                Saved.Key->SetRealtime(Saved.Value);
            }
        }
    }
#endif
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}
// Natural-refresh proof for Issue #38. The simple CacheClear test above keeps
// the connection/preference matrix with manually pumped Live Link and
// component animation ticks. This latent test keeps the same cached
// enter/clear and recoverable-error preconditions but proves the actual
// editor refresh: the binding actor lives in the real viewport-driven editor
// world, and every displayed-bone observation below reads
// GetBoneTransform only. The observation lambdas never call
// Source->Update, LiveLinkClient.ForceTick, TickAnimation, or
// RefreshBoneTransforms; between the socket send and the bone read only the
// editor main loop (LiveLinkClient::Tick -> Source::Update plus the natural
// component tick behind the editor owner's realtime frame request) may advance the
// pose. Control-plane steps (negotiation, cache_enter/clear, error acks)
// still pump Source->Update for determinism; the display proof itself does
// not.
struct FMtoUNaturalRefreshState
{
    TSharedPtr<FMtoULiveLinkSource> PreviousSource;
    bool bActiveSourceSet = false;
    ISocketSubsystem* SocketSubsystem = nullptr;
    FSocket* Client = nullptr;
    TSharedPtr<FMtoULiveLinkSource> Source;
    FGuid SourceGuid;
    UWorld* EditorWorld = nullptr;
    AMtoULiveLinkActor* Actor = nullptr;
    FName RootBoneId = NAME_None;
    FString InitPacket;
    FMtoUFrameDecoder MetricsDecoder;
    TArray<TPair<FLevelEditorViewportClient*, bool>> SavedBase;
    bool bSetupFailed = false;
};

IMPLEMENT_COMPLEX_AUTOMATION_TEST(FMtoUCacheClearNaturalRefreshTest,
    "MtoULiveLink.Source.CacheClearNaturalRefresh",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

void FMtoUCacheClearNaturalRefreshTest::GetTests(
    TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
    OutBeautifiedNames.Add(TEXT("MtoULiveLink.Source.CacheClearNaturalRefresh"));
    OutTestCommands.Add(TEXT(""));
}

bool FMtoUCacheClearNaturalRefreshTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Expected: the rejection paths below log their refusal by design.
    AddExpectedMessagePlain(TEXT("Rejected cache"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 0);
#if !WITH_EDITOR
    AddError(TEXT("natural refresh test requires an editor build."));
    return false;
#else
    if (!GEditor)
    {
        AddError(TEXT("natural refresh test requires GEditor."));
        return false;
    }
    FMtoUCacheClearNaturalRefreshTest* Self = this;
    TSharedRef<FMtoUNaturalRefreshState> State = MakeShared<FMtoUNaturalRefreshState>();

    auto CountEditorViewports = []() -> int32
    {
        int32 Count = 0;
        if (GEditor)
        {
            for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
            {
                if (ViewportClient)
                {
                    ++Count;
                }
            }
        }
        return Count;
    };
    auto HasDemand = [State]() { return State->Source.IsValid() && State->Source->GetTimeControlView().bConnected; };

    // Setup: negotiate in the real editor world with base Realtime off, then
    // prove cached entry and clear retain connection demand. This
    // control plane pumps Source->Update for determinism; no displayed-bone
    // conclusion is drawn here.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, HasDemand, CountEditorViewports]()
    {
        ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
        Self->TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
        if (!SocketSubsystem)
        {
            State->bSetupFailed = true;
            return true;
        }
        State->SocketSubsystem = SocketSubsystem;
        IModularFeatures& Features = IModularFeatures::Get();
        Self->TestTrue(TEXT("Live Link client feature is available"),
            Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
        if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
        {
            State->bSetupFailed = true;
            return true;
        }
        ILiveLinkClient& LiveLinkClient =
            Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

        UWorld* EditorWorld = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
        Self->TestNotNull(TEXT("real editor world is available"), EditorWorld);
        Self->TestTrue(TEXT("real editor world is an editor world"),
            EditorWorld && EditorWorld->WorldType == EWorldType::Editor);
        if (!EditorWorld || EditorWorld->WorldType != EWorldType::Editor)
        {
            State->bSetupFailed = true;
            return true;
        }
        State->EditorWorld = EditorWorld;
        Self->TestTrue(TEXT("at least one real level viewport backs the preference check"),
            CountEditorViewports() > 0);
        if (CountEditorViewports() == 0)
        {
            State->bSetupFailed = true;
            return true;
        }
        int32 ExistingPlaced = 0;
        for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
        {
            if (!It->HasAnyFlags(RF_ClassDefaultObject) && IsValid(*It) && It->GetWorld() == EditorWorld)
            {
                ++ExistingPlaced;
            }
        }
        Self->TestEqual(TEXT("editor world starts without a stale binding actor"), ExistingPlaced, 0);
        if (ExistingPlaced != 0)
        {
            State->bSetupFailed = true;
            return true;
        }
        for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
        {
            if (ViewportClient)
            {
                bool bBase = false;
                ViewportClient->SaveRealtimeStateToConfig(bBase);
                State->SavedBase.Add(TPair<FLevelEditorViewportClient*, bool>(ViewportClient, bBase));
            }
        }
        CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
        AMtoULiveLinkActor* Actor = AddBoundActor(*EditorWorld);
        Self->TestNotNull(TEXT("binding actor is placed in the editor world"), Actor);
        if (!Actor)
        {
            State->bSetupFailed = true;
            return true;
        }
        State->Actor = Actor;

        FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
        Self->TestNotNull(TEXT("test port can be reserved"), Reservation);
        if (!Reservation)
        {
            State->bSetupFailed = true;
            return true;
        }
        TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
        Reservation->GetAddress(*ReservedAddress);
        const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
        DestroySocket(*SocketSubsystem, Reservation);

        TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
        State->Source = Source;
        State->PreviousSource = MtoUSetActiveSource(Source);
        State->bActiveSourceSet = true;
        const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
        State->SourceGuid = SourceGuid;
        Self->TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
        Self->TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

        USkeletalMeshComponent* DisplayComponent = Actor->GetSkeletalMeshComponent();
        Self->TestNotNull(TEXT("binding actor exposes its skeletal mesh component"), DisplayComponent);
        const USkeletalMesh* TestMesh = DisplayComponent
            ? DisplayComponent->GetSkeletalMeshAsset()
            : nullptr;
        const FReferenceSkeleton* TestSkeleton = TestMesh ? &TestMesh->GetRefSkeleton() : nullptr;
        Self->TestTrue(TEXT("test mesh has the two streamed bones"),
            TestSkeleton && TestSkeleton->GetNum() >= 2);
        if (!TestSkeleton || TestSkeleton->GetNum() < 2)
        {
            State->bSetupFailed = true;
            return true;
        }
        const FString RootBoneName = TestSkeleton->GetBoneName(0).ToString();
        const FString ChildBoneName = TestSkeleton->GetBoneName(1).ToString();
        State->RootBoneId = TestSkeleton->GetBoneName(0);
        State->InitPacket = FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"%s\",-1,%s],[\"%s\",0,%s]],\"curves\":[\"Missing\"]}"),
            *RootBoneName,
            *TransformJson(TestSkeleton->GetRefBonePose()[0]),
            *ChildBoneName,
            *TransformJson(TestSkeleton->GetRefBonePose()[1]));

        FSocket* Client = ConnectGreetedLoopback(*SocketSubsystem, Port, true);
        Self->TestNotNull(TEXT("Maya client connects"), Client);
        if (!Client)
        {
            State->bSetupFailed = true;
            return true;
        }
        State->Client = Client;
        const TArray<uint8> InitBytes = Packet(State->InitPacket);
        Self->TestTrue(TEXT("init is sent"), SendBytes(*Client, InitBytes.GetData(), InitBytes.Num()));
        TArray<uint8> Payload;
        Self->TestTrue(TEXT("negotiation reaches ready"),
            ReceivePacket(*Client, Payload, [&]() { Source->Update(); }, false, &State->MetricsDecoder));
        Self->TestTrue(TEXT("ready response is received"),
            FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\"")));
        Self->TestTrue(TEXT("connected stream requests background updates"), HasDemand());
        Self->TestTrue(TEXT("ready establishes the connection without a pose packet"), PollUntil([&]()
        {
            return Source->GetSourceStatus().ToString() == TEXT("Connected to Maya");
        }, 1.0));
        const TOptional<FMtoURealtimeMetrics> BeforePose = Source->GetRealtimeMetrics(*State->Actor);
        Self->TestTrue(TEXT("negotiation supplies no preview timing samples"),
            BeforePose.IsSet() && BeforePose->Parse.Count == 0
                && BeforePose->Retarget.Count == 0 && BeforePose->Apply.Count == 0);
        Self->TestTrue(TEXT("editor skeletal mesh component tick is enabled"),
            DisplayComponent && DisplayComponent->IsComponentTickEnabled());
        Self->TestTrue(TEXT("editor skeletal mesh component is registered"),
            DisplayComponent && DisplayComponent->IsRegistered());
        ULiveLinkInstance* DisplayInstance = DisplayComponent
            ? Cast<ULiveLinkInstance>(DisplayComponent->GetAnimInstance())
            : nullptr;
        Self->TestNotNull(TEXT("binding actor owns a Live Link animation instance"), DisplayInstance);
        Self->TestTrue(TEXT("Live Link animation evaluation is enabled"),
            DisplayInstance && DisplayInstance->GetEnableLiveLinkEvaluation());

        for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
        {
            if (ViewportClient)
            {
                ViewportClient->SetRealtime(false);
            }
        }
        Self->TestTrue(TEXT("connection keeps background updates while base is off"), HasDemand());

        const TArray<uint8> EnterBytes = Packet(TEXT("{\"type\":\"cache_enter\"}"));
        Self->TestTrue(TEXT("cache entry is sent"),
            SendBytes(*Client, EnterBytes.GetData(), EnterBytes.Num()));
        FPlatformProcess::Sleep(0.02f);
        Source->Update();
        Self->TestTrue(TEXT("cached entry retains background updates"), HasDemand());
        Self->TestFalse(TEXT("cache ownership hides real-time performance"),
            Source->GetRealtimeMetrics(*State->Actor).IsSet());
        const TArray<uint8> ClearBytes = Packet(TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}"));
        Self->TestTrue(TEXT("cache clear is sent"),
            SendBytes(*Client, ClearBytes.GetData(), ClearBytes.Num()));
        TArray<uint8> ClearPayload;
        Self->TestTrue(TEXT("clear is acknowledged"),
            ReceivePacket(*Client, ClearPayload, [&]() { Source->Update(); }, false, &State->MetricsDecoder)
            && FromUtf8(ClearPayload).Contains(TEXT("\"type\":\"cache_cleared\"")));
        Self->TestTrue(TEXT("leaving cached ownership retains background updates"), HasDemand());
        return true;
    }));

    // Natural observation 1: pose after a normal cache clear. The send only
    // writes socket bytes; the wait below reads the displayed bone while the
    // editor main loop advances. No manual pumps here by construction.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State]()
    {
        if (State->bSetupFailed || !State->Client)
        {
            return true;
        }
        const TArray<uint8> Bytes = Packet(
            TEXT("{\"type\":\"frame\",\"transforms\":[[101,102,103,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"));
        Self->TestTrue(TEXT("natural live frame after clear is sent"),
            SendBytes(*State->Client, Bytes.GetData(), Bytes.Num()));
        return true;
    }));
    ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand(
        [State]() -> bool
        {
            if (State->bSetupFailed || !State->Actor || State->RootBoneId.IsNone())
            {
                return true;
            }
            const USkeletalMeshComponent* Display = State->Actor->GetSkeletalMeshComponent();
            if (!Display || !Display->IsRegistered())
            {
                return false;
            }
            return Display->GetBoneTransform(State->RootBoneId, RTS_World)
                .GetTranslation().Equals(FVector(101.0, 102.0, 103.0), 1.0f);
        },
        [Self, State]() -> bool
        {
            FVector Seen = FVector::ZeroVector;
            bool bSeen = false;
            if (State->Actor && State->Actor->GetSkeletalMeshComponent()
                && State->Actor->GetSkeletalMeshComponent()->IsRegistered()
                && !State->RootBoneId.IsNone())
            {
                Seen = State->Actor->GetSkeletalMeshComponent()
                    ->GetBoneTransform(State->RootBoneId, RTS_World).GetTranslation();
                bSeen = true;
            }
            Self->AddError(FString::Printf(TEXT("natural refresh after clear: displayed bone %s, expected %s."),
                bSeen ? *Seen.ToString() : TEXT("<unseen>"),
                *FVector(101.0, 102.0, 103.0).ToString()));
            return true;
        }, 5.0f));

    // Natural observation 2: a second consecutive distinct pose proves the
    // preview keeps refreshing instead of holding one frame.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State]()
    {
        if (State->bSetupFailed || !State->Client)
        {
            return true;
        }
        const TArray<uint8> Bytes = Packet(
            TEXT("{\"type\":\"frame\",\"transforms\":[[111,112,113,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"));
        Self->TestTrue(TEXT("second natural live frame is sent"),
            SendBytes(*State->Client, Bytes.GetData(), Bytes.Num()));
        return true;
    }));
    ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand(
        [State]() -> bool
        {
            if (State->bSetupFailed || !State->Actor || State->RootBoneId.IsNone())
            {
                return true;
            }
            const USkeletalMeshComponent* Display = State->Actor->GetSkeletalMeshComponent();
            if (!Display || !Display->IsRegistered())
            {
                return false;
            }
            return Display->GetBoneTransform(State->RootBoneId, RTS_World)
                .GetTranslation().Equals(FVector(111.0, 112.0, 113.0), 1.0f);
        },
        [Self, State]() -> bool
        {
            FVector Seen = FVector::ZeroVector;
            bool bSeen = false;
            if (State->Actor && State->Actor->GetSkeletalMeshComponent()
                && State->Actor->GetSkeletalMeshComponent()->IsRegistered()
                && !State->RootBoneId.IsNone())
            {
                Seen = State->Actor->GetSkeletalMeshComponent()
                    ->GetBoneTransform(State->RootBoneId, RTS_World).GetTranslation();
                bSeen = true;
            }
            Self->AddError(FString::Printf(TEXT("continuous natural refresh: displayed bone %s, expected %s."),
                bSeen ? *Seen.ToString() : TEXT("<unseen>"),
                *FVector(111.0, 112.0, 113.0).ToString()));
            return true;
        }, 5.0f));

    // Recoverable-error precondition (control plane, pumped): a revision
    // mismatch drops to Idle and retains background update demand before
    // the next natural observation.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, HasDemand]()
    {
        if (State->bSetupFailed || !State->Client || !State->Source.IsValid())
        {
            return true;
        }
        FSocket& Client = *State->Client;
        FMtoULiveLinkSource& Source = *State->Source;
        const TArray<uint8> EnterBytes = Packet(TEXT("{\"type\":\"cache_enter\"}"));
        Self->TestTrue(TEXT("failure-path cache entry is sent"),
            SendBytes(Client, EnterBytes.GetData(), EnterBytes.Num()));
        FPlatformProcess::Sleep(0.02f);
        Source.Update();
        Self->TestTrue(TEXT("failure-path entry retains background updates"), HasDemand());
        const TArray<uint8> BadBegin = Packet(
            TEXT("{\"type\":\"cache_begin\",\"upload_id\":7,\"revision\":8,\"fps\":30,\"start_frame\":2001,\"end_frame\":2001,\"frame_count\":1,\"payload_size\":256}"));
        Self->TestTrue(TEXT("mismatched-revision upload is sent"),
            SendBytes(Client, BadBegin.GetData(), BadBegin.Num()));
        TArray<uint8> ErrorPayload;
        Self->TestTrue(TEXT("mismatched revision reports a recoverable error"),
            ReceivePacket(Client, ErrorPayload, [&]() { Source.Update(); }, false, &State->MetricsDecoder)
            && FromUtf8(ErrorPayload).Contains(TEXT("CACHE_REVISION_MISMATCH")));
        Self->TestTrue(TEXT("recoverable failure retains background updates"), HasDemand());
        const TArray<uint8> ClearBytes = Packet(TEXT("{\"type\":\"cache_clear\",\"clear_id\":2}"));
        Self->TestTrue(TEXT("recovery clear is sent"),
            SendBytes(Client, ClearBytes.GetData(), ClearBytes.Num()));
        TArray<uint8> ClearPayload;
        Self->TestTrue(TEXT("recovery clear is acknowledged"),
            ReceivePacket(Client, ClearPayload, [&]() { Source.Update(); }, false, &State->MetricsDecoder)
            && FromUtf8(ClearPayload).Contains(TEXT("\"type\":\"cache_cleared\"")));
        Self->TestTrue(TEXT("recovery clear keeps background updates"), HasDemand());
        return true;
    }));

    // Natural observation 3: pose after the recoverable failure takes the
    // same natural path as the normal clear above.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State]()
    {
        if (State->bSetupFailed || !State->Client)
        {
            return true;
        }
        const TArray<uint8> Bytes = Packet(
            TEXT("{\"type\":\"frame\",\"transforms\":[[121,122,123,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"));
        Self->TestTrue(TEXT("natural live frame after recovery is sent"),
            SendBytes(*State->Client, Bytes.GetData(), Bytes.Num()));
        return true;
    }));
    ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand(
        [State]() -> bool
        {
            if (State->bSetupFailed || !State->Actor || State->RootBoneId.IsNone())
            {
                return true;
            }
            const USkeletalMeshComponent* Display = State->Actor->GetSkeletalMeshComponent();
            if (!Display || !Display->IsRegistered())
            {
                return false;
            }
            return Display->GetBoneTransform(State->RootBoneId, RTS_World)
                .GetTranslation().Equals(FVector(121.0, 122.0, 123.0), 1.0f);
        },
        [Self, State]() -> bool
        {
            FVector Seen = FVector::ZeroVector;
            bool bSeen = false;
            if (State->Actor && State->Actor->GetSkeletalMeshComponent()
                && State->Actor->GetSkeletalMeshComponent()->IsRegistered()
                && !State->RootBoneId.IsNone())
            {
                Seen = State->Actor->GetSkeletalMeshComponent()
                    ->GetBoneTransform(State->RootBoneId, RTS_World).GetTranslation();
                bSeen = true;
            }
            Self->AddError(FString::Printf(TEXT("natural refresh after recovery: displayed bone %s, expected %s."),
                bSeen ? *Seen.ToString() : TEXT("<unseen>"),
                *FVector(121.0, 122.0, 123.0).ToString()));
            return true;
        }, 5.0f));

    ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand(
        [Self, State]() -> bool
        {
            if (State->bSetupFailed || !State->Source || !State->Actor)
            {
                return true;
            }
            const TOptional<FMtoURealtimeMetrics> Metrics = State->Source->GetRealtimeMetrics(*State->Actor);
            if (!Metrics.IsSet() || Metrics->AppliedHz != 0)
            {
                return false;
            }
            Self->TestEqual(TEXT("three permitted real-time packets are parsed"), Metrics->Parse.Count, uint64(3));
            Self->TestEqual(TEXT("three real-time poses are retargeted"), Metrics->Retarget.Count, uint64(3));
            Self->TestEqual(TEXT("each new displayed pose counts once despite repeat editor ticks"),
                Metrics->Apply.Count, uint64(3));
            Self->TestTrue(TEXT("actual application timing is sampled"), Metrics->Apply.LatestSeconds > 0.0);
            Self->TestTrue(TEXT("editor frames are measured separately while idle"), Metrics->EditorFPS > 0);
            Self->TestEqual(TEXT("idle preview stays connected without more packets"),
                State->Source->GetSourceStatus().ToString(), FString(TEXT("Connected to Maya")));
            return true;
        },
        [Self]() -> bool
        {
            Self->AddError(TEXT("Actual application rate did not decay during stationary preview."));
            return true;
        }, 5.0f));

    ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand(
        [Self, State]() -> bool
        {
            if (State->bSetupFailed || !State->Source || !State->Actor || !State->Client)
            {
                return true;
            }
            uint8 Buffer[4096];
            int32 Read = 0;
            if (State->Client->Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read) && Read > 0)
            {
                State->MetricsDecoder.Append(Buffer, Read);
            }
            TArray<uint8> Payload;
            FString Error;
            while (State->MetricsDecoder.Pop(Payload, Error) == EMtoUDecodeResult::Message)
            {
                TSharedPtr<FJsonObject> Json;
                double ApplyMs = 0.0;
                double EditorFPS = 0.0;
                if (JsonObjectFromBytes(Payload, Json)
                    && Json->GetStringField(TEXT("type")) == TEXT("realtime_metrics")
                    && Json->TryGetNumberField(TEXT("apply_ms"), ApplyMs)
                    && Json->TryGetNumberField(TEXT("editor_fps"), EditorFPS) && EditorFPS > 0.0)
                {
                    const TOptional<FMtoURealtimeMetrics> Metrics =
                        State->Source->GetRealtimeMetrics(*State->Actor);
                    if (Metrics.IsSet()
                        && FMath::IsNearlyEqual(ApplyMs, Metrics->Apply.LatestSeconds * 1000.0))
                    {
                        Self->TestTrue(TEXT("the wire timing measures the final naturally displayed pose"), ApplyMs > 0.0);
                        Self->TestEqual(TEXT("the wire snapshot names the current set"),
                            Json->GetNumberField(TEXT("set_revision")), 1.0);
                        return true;
                    }
                }
            }
            return false;
        },
        [Self]() -> bool
        {
            Self->AddError(TEXT("No current wire snapshot reported actual display application time and editor FPS."));
            return true;
        }, 5.0f));

    // Cleanup always runs: active shutdown releases connection demand,
    // the original base preference is restored, and the editor-world actor
    // is destroyed so later tests never see a second binding actor.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State]()
    {
        if (State->Source.IsValid())
        {
            State->Source->StopListener();
        }
        if (IModularFeatures::Get().IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName)
            && State->Source.IsValid())
        {
            IModularFeatures::Get().GetModularFeature<ILiveLinkClient>(
                ILiveLinkClient::ModularFeatureName).RemoveSource(State->Source);
        }
        if (State->bActiveSourceSet)
        {
            MtoUSetActiveSource(State->PreviousSource);
            State->PreviousSource.Reset();
            State->bActiveSourceSet = false;
        }
        Self->TestTrue(TEXT("shutdown releases background update demand"),
            !State->Source.IsValid() || !State->Source->GetTimeControlView().bConnected);
        if (State->Source && State->Actor)
        {
            Self->TestFalse(TEXT("disconnect clears the actor's real-time performance snapshot"),
                State->Source->GetRealtimeMetrics(*State->Actor).IsSet());
        }
        State->Source.Reset();
        if (GEditor)
        {
            for (const TPair<FLevelEditorViewportClient*, bool>& Saved : State->SavedBase)
            {
                if (Saved.Key)
                {
                    Saved.Key->SetRealtime(Saved.Value);
                }
            }
        }
        if (State->Actor && State->EditorWorld)
        {
            State->EditorWorld->DestroyActor(State->Actor);
            State->Actor = nullptr;
        }
        if (State->SocketSubsystem && State->Client)
        {
            FSocket* Client = State->Client;
            State->Client = nullptr;
            DestroySocket(*State->SocketSubsystem, Client);
        }
        return true;
    }));
    return true;
#endif
}



IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCacheSessionReconnectTest,
    "MtoULiveLink.Source.CacheSessionReconnect",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCacheSessionReconnectTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Expected: the rejection paths below log their refusal by design.
    AddExpectedMessagePlain(TEXT("Rejected cache"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 0);
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    // The v9 workflows negotiate without a linkage pairing.
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const USkeletalMesh* TestMesh = Actor
        ? Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
        : nullptr;
    const FReferenceSkeleton* TestSkeleton = TestMesh ? &TestMesh->GetRefSkeleton() : nullptr;
    TestTrue(TEXT("test mesh has the two streamed bones"),
        TestSkeleton && TestSkeleton->GetNum() >= 2);
    const FString RootBoneName = TestSkeleton && TestSkeleton->GetNum() >= 1
        ? TestSkeleton->GetBoneName(0).ToString()
        : TEXT("Bone01");
    const FString ChildBoneName = TestSkeleton && TestSkeleton->GetNum() >= 2
        ? TestSkeleton->GetBoneName(1).ToString()
        : TEXT("Bone02");
    const FString RootBind = TestSkeleton && TestSkeleton->GetNum() >= 1
        ? TransformJson(TestSkeleton->GetRefBonePose()[0])
        : TEXT("[0,0,0,0,0,0,1,1,1,1]");
    const FString ChildBind = TestSkeleton && TestSkeleton->GetNum() >= 2
        ? TransformJson(TestSkeleton->GetRefBonePose()[1])
        : TEXT("[0,0,0,0,0,0,1,1,1,1]");
    const TArray<uint8> Init = Packet(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[[\"%s\",-1,%s],[\"%s\",0,%s]],\"curves\":[\"Missing\"]}"),
        *RootBoneName,
        *RootBind,
        *ChildBoneName,
        *ChildBind));
    const FLiveLinkSubjectKey SubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));

    auto SendText = [&](FSocket* Client, const FString& Text) -> bool
    {
        if (!Client)
        {
            return false;
        }
        const TArray<uint8> Bytes = Packet(Text);
        return SendBytes(*Client, Bytes.GetData(), Bytes.Num());
    };
    auto NegotiateReady = [&](FSocket* Client) -> FString
    {
        if (!Client || !SendBytes(*Client, Init.GetData(), Init.Num()))
        {
            return FString();
        }
        TArray<uint8> Payload;
        if (!ReceivePacket(*Client, Payload, [&]() { Source->Update(); }))
        {
            return FString();
        }
        return FromUtf8(Payload);
    };
    auto ReceiveText = [&](FSocket* Client) -> FString
    {
        TArray<uint8> Payload;
        if (!Client || !ReceivePacket(*Client, Payload, [&]() { Source->Update(); }))
        {
            return FString();
        }
        return FromUtf8(Payload);
    };
    auto WaitListening = [&]() -> bool
    {
        return PollUntil([&]()
        {
            Source->Update();
            return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("SUBJECT_CHANGED")));
        });
    };
    auto WaitNoSubject = [&]() -> bool
    {
        return PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            FLiveLinkSubjectFrameData StaleFrame;
            return !LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), StaleFrame);
        });
    };
    // Live Link keeps the first cached pose of a play only once the ready
    // subject is registered with the client, which its tick does after the
    // static data arrives; a play that starts before that shows the poll loop
    // only the second pose. The wait is on that state, not on a duration.
    auto WarmSubject = [&]() -> bool
    {
        return PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            return LiveLinkClient.GetSubjectRole_AnyThread(SubjectKey) != nullptr;
        }, 5.0);
    };
    TFunction<void()> AfterFirstApplied;
    auto PlayToCompletion = [&](FSocket* Client, int32 PlayId, const FVector& FirstRoot,
        const FVector& SecondRoot, FString& OutCompletion) -> bool
    {
        OutCompletion.Reset();
        bool bFirstApplied = false;
        bool bSecondApplied = false;
        bool bForeignPose = false;
        FVector ObservedRoot = FVector::ZeroVector;
        const bool bCompleted = PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            FLiveLinkSubjectFrameData Evaluated;
            if (LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                    SubjectKey, ULiveLinkAnimationRole::StaticClass(), Evaluated))
            {
                if (const FLiveLinkAnimationFrameData* Animation =
                        Evaluated.FrameData.Cast<FLiveLinkAnimationFrameData>())
                {
                    if (Animation->Transforms.IsValidIndex(0))
                    {
                        ObservedRoot = Animation->Transforms[0].GetTranslation();
                        bFirstApplied = bFirstApplied || ObservedRoot.Equals(FirstRoot);
                        bSecondApplied = ObservedRoot.Equals(SecondRoot);
                        bForeignPose |= !ObservedRoot.Equals(FirstRoot) && !ObservedRoot.Equals(SecondRoot);
                        if (bFirstApplied && AfterFirstApplied)
                        {
                            TFunction<void()> Deliver = MoveTemp(AfterFirstApplied);
                            AfterFirstApplied = nullptr;
                            Deliver();
                        }
                    }
                }
            }
            if (bSecondApplied && Client)
            {
                uint8 Buffer[65536];
                int32 Read = 0;
                while (Client->Recv(Buffer, sizeof(Buffer), Read) && Read > 0)
                {
                    OutCompletion.Append(FromUtf8(TArray<uint8>(Buffer, Read)));
                }
                return OutCompletion.Contains(TEXT("\"type\":\"cache_complete\""));
            }
            return false;
        });
        return bCompleted && bFirstApplied && bSecondApplied && !bForeignPose
            && !OutCompletion.Contains(TEXT("\"applied\":777"))
            && !OutCompletion.Contains(TEXT("\"applied_frame_count\":777"))
            && !OutCompletion.Contains(TEXT("delayed session A"))
            && !OutCompletion.Contains(TEXT("cache_ready"))
            && OutCompletion.Contains(FString::Printf(TEXT("\"play_id\":%d"), PlayId))
            && OutCompletion.Contains(TEXT("\"applied_frame_count\":2"));
    };

    // Session A on the same listener: complete one upload/play cycle, then
    // leave a partial upload in flight while the transport drops.
    FSocket* Primary = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("first Maya client connects"), Primary);
    TestTrue(TEXT("initial negotiation reaches ready"),
        NegotiateReady(Primary).Contains(TEXT("\"type\":\"ready\"")));
    const uint64 OldSession = FMtoUSessionIsolationTestAccess::Session(*Source);
    TestTrue(TEXT("session A cache entry is sent"),
        SendText(Primary, TEXT("{\"type\":\"cache_enter\"}")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestTrue(TEXT("session A upload is sent"),
        SendText(Primary, TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30,\"start_frame\":2001,\"end_frame\":2002,\"frame_count\":2,\"payload_size\":512}"))
        && SendText(Primary, TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[21,22,23,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendText(Primary, TEXT("{\"type\":\"cache_frame\",\"index\":1,\"transforms\":[[31,32,33,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendText(Primary, TEXT("{\"type\":\"cache_end\"}")));
    TestTrue(TEXT("session A upload produces identity-matched ready"),
        ReceiveText(Primary).Contains(TEXT("\"type\":\"cache_ready\"")));
    TestTrue(TEXT("the ready subject is registered before session A plays"), WarmSubject());
    TestTrue(TEXT("session A play is started from the actor"),
        Source->StartActorCachedPlayback(*Actor));
    {
        FString Completion;
        TestTrue(TEXT("session A play completes with its own applied frames"),
            PlayToCompletion(Primary, 1, FVector(21.0, 22.0, 23.0), FVector(31.0, 32.0, 33.0), Completion));
    }
    TestTrue(TEXT("stale in-flight upload is sent before transport loss"),
        SendText(Primary, TEXT("{\"type\":\"cache_begin\",\"upload_id\":2,\"revision\":9,\"fps\":30,\"start_frame\":2001,\"end_frame\":2002,\"frame_count\":2,\"payload_size\":512}")));
    DestroySocket(*SocketSubsystem, Primary);
    TestTrue(TEXT("transport loss returns source to listening"), WaitListening());
    TestTrue(TEXT("transport loss clears the last streamed pose"), WaitNoSubject());

    // Session B on the same source/listener: the new negotiation must accept
    // its own fresh identities and ignore everything from session A.
    FSocket* Reconnect = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("reconnected Maya client connects"), Reconnect);
    TestTrue(TEXT("second connection negotiates ready on the same listener"),
        NegotiateReady(Reconnect).Contains(TEXT("\"type\":\"ready\"")));
    auto ExpectDelayedIsolation = [&](const TCHAR* Stage)
    {
        FMtoUSessionIsolationTestAccess::DeliverDelayed(*Source, OldSession);
        const double Deadline = FPlatformTime::Seconds() + 0.15;
        bool bUnexpectedReply = false;
        bool bUnexpectedPose = false;
        while (FPlatformTime::Seconds() < Deadline)
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            uint32 PendingBytes = 0;
            bUnexpectedReply |= Reconnect->HasPendingData(PendingBytes) && PendingBytes > 0;
            FLiveLinkSubjectFrameData Frame;
            bUnexpectedPose |= LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), Frame);
            FPlatformProcess::Sleep(0.001f);
        }
        TestFalse(FString::Printf(TEXT("%s: A cannot emit replies on B"), Stage), bUnexpectedReply);
        TestFalse(FString::Printf(TEXT("%s: A cannot publish a pose on B"), Stage), bUnexpectedPose);
        TestTrue(FString::Printf(TEXT("%s: delayed A error cannot close B"), Stage),
            Reconnect->GetConnectionState() == SCS_Connected);
    };
    ExpectDelayedIsolation(TEXT("B before upload"));
    // The new session owns no cache: the actor offers no playback, a refused
    // start stays a local prompt and nothing reaches Maya.
    TestFalse(TEXT("new session starts without inherited readiness"),
        Source->GetActorCachePlaybackView(*Actor).CanPlay());
    TestFalse(TEXT("a play start without a cache is refused locally"),
        Source->StartActorCachedPlayback(*Actor));
    {
        uint32 PendingBytes = 0;
        TestFalse(TEXT("the refused start reports nothing to Maya"),
            Reconnect->HasPendingData(PendingBytes) && PendingBytes > 0);
    }
    TestTrue(TEXT("reconnected cache entry is sent"),
        SendText(Reconnect, TEXT("{\"type\":\"cache_enter\"}")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestTrue(TEXT("reconnected upload is sent"),
        SendText(Reconnect, TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30,\"start_frame\":2001,\"end_frame\":2002,\"frame_count\":2,\"payload_size\":512}"))
        && SendText(Reconnect, TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[41,42,43,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendText(Reconnect, TEXT("{\"type\":\"cache_frame\",\"index\":1,\"transforms\":[[51,52,53,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendText(Reconnect, TEXT("{\"type\":\"cache_end\"}")));
    {
        const FString ReadyText = ReceiveText(Reconnect);
        TestTrue(TEXT("reconnected session accepts fresh upload identity"),
            ReadyText.Contains(TEXT("\"type\":\"cache_ready\""))
            && ReadyText.Contains(TEXT("\"upload_id\":1")));
    }
    ExpectDelayedIsolation(TEXT("B ready before play"));
    AfterFirstApplied = [&]()
    {
        FMtoUSessionIsolationTestAccess::DeliverDelayed(*Source, OldSession);
    };
    TestTrue(TEXT("reconnected play is started from the actor"),
        Source->StartActorCachedPlayback(*Actor));
    {
        FString Completion;
        TestTrue(TEXT("reconnected session accepts fresh play identity with its own frames"),
            PlayToCompletion(Reconnect, 1, FVector(41.0, 42.0, 43.0), FVector(51.0, 52.0, 53.0), Completion));
    }
    TestTrue(TEXT("reconnected clear is sent"),
        SendText(Reconnect, TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}")));
    TestTrue(TEXT("clear is acknowledged"),
        ReceiveText(Reconnect).Contains(TEXT("\"type\":\"cache_cleared\"")));
    TestTrue(TEXT("duplicate upload after clear is sent"),
        SendText(Reconnect, TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30,\"start_frame\":2001,\"end_frame\":2002,\"frame_count\":2,\"payload_size\":512}")));
    TestTrue(TEXT("same-session stale upload stays rejected after clear"),
        ReceiveText(Reconnect).Contains(TEXT("CACHE_METADATA_INVALID")));
    // The actor allocates every play identity itself, so a reused identity
    // can no longer arrive; what the clear guarantees is that the cleared
    // cache cannot be played again.
    TestFalse(TEXT("a cleared cache cannot be played again"),
        Source->GetActorCachePlaybackView(*Actor).CanPlay()
        || Source->StartActorCachedPlayback(*Actor));
    TestTrue(TEXT("increasing upload after stale rejections is sent"),
        SendText(Reconnect, TEXT("{\"type\":\"cache_begin\",\"upload_id\":2,\"revision\":9,\"fps\":30,\"start_frame\":3001,\"end_frame\":3001,\"frame_count\":1,\"payload_size\":256}"))
        && SendText(Reconnect, TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[55,56,57,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendText(Reconnect, TEXT("{\"type\":\"cache_end\"}")));
    TestTrue(TEXT("increasing upload stays usable after stale rejections"),
        ReceiveText(Reconnect).Contains(TEXT("\"upload_id\":2")));
    DestroySocket(*SocketSubsystem, Reconnect);
    TestTrue(TEXT("second transport loss returns source to listening"), WaitListening());
    TestTrue(TEXT("second loss clears the last streamed pose"), WaitNoSubject());

    // Session C proves repeated reconnects stay consistent with no hidden
    // accumulation from either prior session.
    FSocket* Third = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("third Maya client connects"), Third);
    TestTrue(TEXT("third connection negotiates ready on the same listener"),
        NegotiateReady(Third).Contains(TEXT("\"type\":\"ready\"")));
    TestTrue(TEXT("third cache entry is sent"),
        SendText(Third, TEXT("{\"type\":\"cache_enter\"}")));
    FPlatformProcess::Sleep(0.02f);
    Source->Update();
    TestTrue(TEXT("third upload is sent"),
        SendText(Third, TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30,\"start_frame\":2001,\"end_frame\":2002,\"frame_count\":2,\"payload_size\":512}"))
        && SendText(Third, TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[61,62,63,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendText(Third, TEXT("{\"type\":\"cache_frame\",\"index\":1,\"transforms\":[[71,72,73,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0]}"))
        && SendText(Third, TEXT("{\"type\":\"cache_end\"}")));
    {
        const FString ReadyText = ReceiveText(Third);
        TestTrue(TEXT("third session accepts fresh upload identity"),
            ReadyText.Contains(TEXT("\"type\":\"cache_ready\""))
            && ReadyText.Contains(TEXT("\"upload_id\":1")));
    }
    TestTrue(TEXT("the ready subject is registered before the third session plays"), WarmSubject());
    TestTrue(TEXT("third play is started from the actor"),
        Source->StartActorCachedPlayback(*Actor));
    {
        FString Completion;
        TestTrue(TEXT("third session accepts fresh play identity with its own frames"),
            PlayToCompletion(Third, 1, FVector(61.0, 62.0, 63.0), FVector(71.0, 72.0, 73.0), Completion));
    }
    DestroySocket(*SocketSubsystem, Third);
    TestTrue(TEXT("final disconnect returns source to listening"), WaitListening());

    MtoUClearLinkageTarget(*Actor);
    MtoUSetActiveSource(PreviousSource);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}

// Explicit opt-in: the ordinary Runtime suite never assumes Maya is installed.
// The peer executes real Maya capture, controller reconnect, retained upload,
// and enabled custom-range recapture. The actor starts every local play.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUMayaCacheReconnectTest,
    "MtoUOptIn.Source.MayaCacheReconnect",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUMayaCacheReconnectTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FString Mayapy, Peer, Evidence;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUMayapy="), Mayapy))
    {
        AddError(TEXT("Host check requires -MtoUMayapy=, -MtoUMayaPeer= and -MtoUEvidence=."));
        return false;
    }
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUMayaPeer="), Peer)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUEvidence="), Evidence)
        || !FPaths::FileExists(Mayapy) || !FPaths::FileExists(Peer))
    {
        AddError(TEXT("Host check requires existing mayapy/peer paths and an evidence directory."));
        return false;
    }
    ISocketSubsystem* Sockets = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    if (!Sockets) { return false; }
    FSocket* Reservation = BindLoopback(*Sockets, 0, true);
    if (!Reservation) { return false; }
    TSharedRef<FInternetAddr> Address = Sockets->CreateInternetAddr();
    Reservation->GetAddress(*Address);
    const uint16 Port = static_cast<uint16>(Address->GetPort());
    DestroySocket(*Sockets, Reservation);
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    if (!World) { return false; }
    FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Editor);
    Context.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = AddBoundActor(*World);
    TestNotNull(TEXT("real host binding actor"), Actor);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    ILiveLinkClient& Client = IModularFeatures::Get().GetModularFeature<ILiveLinkClient>(
        ILiveLinkClient::ModularFeatureName);
    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid Guid = Client.AddSource(Source);
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    const FLiveLinkSubjectKey Key(Guid, FName(TEXT("MtoU_Character")));
    TArray<uint64> Sessions;
    TArray<FVector> Applied;
    TArray<FVector> Evaluated;
    FMtoUSessionIsolationTestAccess::ObserveApplied(*Source,
        [&](uint64 Session, const FMtoUFrameMessage& Frame)
        {
            Sessions.Add(Session);
            Applied.Add(Frame.Transforms[0].Translation);
        });
    const FReferenceSkeleton& Skeleton = Actor->GetSkeletalMeshComponent()
        ->GetSkeletalMeshAsset()->GetRefSkeleton();
    FString Bones;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        if (Index) { Bones += TEXT(","); }
        Bones += FString::Printf(TEXT("[\"%s\",%d]"),
            *Skeleton.GetBoneName(Index).ToString(), Skeleton.GetParentIndex(Index));
    }
    const FString Fixture = FPaths::Combine(Evidence, TEXT("maya-fixture.json"));
    const FString Result = FPaths::Combine(Evidence, TEXT("maya-result.json"));
    IFileManager::Get().Delete(*Result);
    TestTrue(TEXT("write host fixture"), FFileHelper::SaveStringToFile(
        FString::Printf(TEXT("{\"port\":%d,\"bones\":[%s]}"), Port, *Bones), *Fixture));
    const FString Args = FString::Printf(TEXT("\"%s\" --fixture \"%s\" --result \"%s\""),
        *Peer, *Fixture, *Result);
    FProcHandle Process = FPlatformProcess::CreateProc(*Mayapy, *Args, false, true, true,
        nullptr, 0, nullptr, nullptr);
    TestTrue(TEXT("real Maya process starts"), Process.IsValid());
    bool bAStarted = false;
    bool bBStarted = false;
    bool bCStarted = false;
    const double Deadline = FPlatformTime::Seconds() + 120.0;
    while (Process.IsValid() && FPlatformProcess::IsProcRunning(Process)
        && FPlatformTime::Seconds() < Deadline)
    {
        const int32 Before = Applied.Num();
        Source->Update();
        Client.ForceTick();
        FString ProgressText;
        TSharedPtr<FJsonObject> Progress;
        if (FFileHelper::LoadFileToString(ProgressText, *Result)
            && JsonObjectFromBytes(Utf8(ProgressText), Progress))
        {
            FString Phase;
            if (Progress->TryGetStringField(TEXT("phase"), Phase))
            {
                bool* Started = Phase == TEXT("a_ready") ? &bAStarted
                    : Phase == TEXT("b_ready") ? &bBStarted
                    : Phase == TEXT("c_ready") ? &bCStarted : nullptr;
                if (Started && !*Started)
                {
                    const FMtoUCachePlaybackView View = Actor->GetCachePlaybackView();
                    TestEqual(TEXT("Maya upload waits Ready for UE actor action"),
                        View.State, EMtoUCacheState::Ready);
                    TestEqual(TEXT("uploaded source start frame"), View.StartFrame,
                        Phase == TEXT("c_ready") ? -1 : 1);
                    TestEqual(TEXT("uploaded source end frame"), View.EndFrame,
                        Phase == TEXT("c_ready") ? 1 : 4);
                    TestEqual(TEXT("uploaded source frame count"), View.FrameCount,
                        Phase == TEXT("c_ready") ? 3 : 4);
                    TestTrue(TEXT("actor starts Maya-uploaded cache"),
                        Actor->StartCachedPlayback());
                    *Started = true;
                }
            }
        }
        if (Applied.Num() > Before)
        {
            FLiveLinkSubjectFrameData Frame;
            if (Client.EvaluateFrameFromSource_AnyThread(Key,
                    ULiveLinkAnimationRole::StaticClass(), Frame))
            {
                const auto* Animation = Frame.FrameData.Cast<FLiveLinkAnimationFrameData>();
                if (Animation && !Animation->Transforms.IsEmpty())
                {
                    Evaluated.Add(Animation->Transforms[0].GetTranslation());
                }
            }
        }
        FPlatformProcess::Sleep(0.001f);
    }
    TestTrue(TEXT("actor starts both playback-range uploads and the custom-range upload"),
        bAStarted && bBStarted && bCStarted);
    int32 ExitCode = -1;
    if (Process.IsValid())
    {
        if (FPlatformProcess::IsProcRunning(Process))
        {
            FPlatformProcess::TerminateProc(Process, true);
            AddError(TEXT("Maya host check timed out"));
        }
        FPlatformProcess::GetProcReturnCode(Process, &ExitCode);
        FPlatformProcess::CloseProc(Process);
    }
    TestEqual(TEXT("Maya host assertions and cleanup pass"), ExitCode, 0);
    FString ResultText;
    TSharedPtr<FJsonObject> ResultObject;
    TestTrue(TEXT("Maya result exists"), FFileHelper::LoadFileToString(ResultText, *Result));
    if (JsonObjectFromBytes(Utf8(ResultText), ResultObject))
    {
        TestTrue(TEXT("Maya reports retained-cache recovery"), ResultObject->GetBoolField(TEXT("ok")));
        AddInfo(ResultText);
    }
    else { AddError(TEXT("Invalid Maya result JSON")); }
    TestEqual(TEXT("default and retained cycles apply four frames; custom range applies three"),
        Applied.Num(), 11);
    TestEqual(TEXT("every cached frame can be evaluated from the Live Link subject"),
        Evaluated.Num(), 11);
    if (Applied.Num() == 11 && Evaluated.Num() == 11)
    {
        TestTrue(TEXT("same source negotiated a different session"), Sessions[0] != Sessions[4]);
        TestEqual(TEXT("custom recapture stays in the second session"), Sessions[8], Sessions[4]);
        for (int32 Index = 0; Index < 4; ++Index)
        {
            TestEqual(TEXT("A owns its four frames"), Sessions[Index], Sessions[0]);
            TestEqual(TEXT("B owns its four frames"), Sessions[Index + 4], Sessions[4]);
            TestTrue(TEXT("B applies retained poses despite changed Maya animation"),
                Applied[Index].Equals(Applied[Index + 4]));
            TestTrue(TEXT("B evaluated pose matches A"), Evaluated[Index].Equals(Evaluated[Index + 4]));
            if (Index) { TestFalse(TEXT("animated frames differ"), Applied[Index].Equals(Applied[Index - 1])); }
            AddInfo(FString::Printf(TEXT("Applied frame %d: A session=%llu B session=%llu input=%s evaluated=%s"),
                Index, Sessions[Index], Sessions[Index + 4], *Applied[Index].ToString(),
                *Evaluated[Index].ToString()));
        }
        for (int32 Index = 8; Index < 11; ++Index)
        {
            TestTrue(TEXT("custom range applies its new animated poses"),
                Index == 8 || !Applied[Index].Equals(Applied[Index - 1]));
            TestTrue(TEXT("custom range evaluated pose matches applied pose"),
                Evaluated[Index].Equals(Applied[Index]));
            AddInfo(FString::Printf(TEXT("Custom source frame %d: input=%s evaluated=%s"),
                Index - 9, *Applied[Index].ToString(), *Evaluated[Index].ToString()));
        }
    }
    Source->StopListener();
    Client.RemoveSource(Source);
    MtoUSetActiveSource(PreviousSource);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUMayaInteractivePlaybackTest,
    "MtoUOptIn.Source.MayaInteractivePlayback",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUMayaInteractivePlaybackTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FString Mayapy, Peer, Evidence;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUMayapy="), Mayapy))
    {
        AddError(TEXT("Host check requires -MtoUMayapy=, -MtoUMayaPeer= and -MtoUEvidence=."));
        return false;
    }
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUMayaPeer="), Peer)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUEvidence="), Evidence)
        || !FPaths::FileExists(Mayapy) || !FPaths::FileExists(Peer))
    {
        AddError(TEXT("Host check requires existing mayapy/peer paths and an evidence directory."));
        return false;
    }
    ISocketSubsystem* Sockets = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    if (!Sockets) { return false; }
    FSocket* Reservation = BindLoopback(*Sockets, 0, true);
    if (!Reservation) { return false; }
    TSharedRef<FInternetAddr> Address = Sockets->CreateInternetAddr();
    Reservation->GetAddress(*Address);
    const uint16 Port = static_cast<uint16>(Address->GetPort());
    DestroySocket(*Sockets, Reservation);
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    if (!World) { return false; }
    FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Editor);
    Context.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = AddBoundActor(*World);
    TestNotNull(TEXT("real host binding actor"), Actor);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    ILiveLinkClient& Client = IModularFeatures::Get().GetModularFeature<ILiveLinkClient>(
        ILiveLinkClient::ModularFeatureName);
    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid Guid = Client.AddSource(Source);
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    const FLiveLinkSubjectKey Key(Guid, FName(TEXT("MtoU_Character")));
    TArray<FVector> Applied;
    FMtoUSessionIsolationTestAccess::ObserveApplied(*Source,
        [&](uint64 Session, const FMtoUFrameMessage& Frame)
        {
            (void)Session;
            if (!Frame.Transforms.IsEmpty())
            {
                Applied.Add(Frame.Transforms[0].Translation);
            }
        });
    const FReferenceSkeleton& Skeleton = Actor->GetSkeletalMeshComponent()
        ->GetSkeletalMeshAsset()->GetRefSkeleton();
    FString Bones;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        if (Index) { Bones += TEXT(","); }
        Bones += FString::Printf(TEXT("[\"%s\",%d]"),
            *Skeleton.GetBoneName(Index).ToString(), Skeleton.GetParentIndex(Index));
    }
    const FString Fixture = FPaths::Combine(Evidence, TEXT("interactive-fixture.json"));
    const FString Result = FPaths::Combine(Evidence, TEXT("interactive-result.json"));
    IFileManager::Get().Delete(*Result);
    TestTrue(TEXT("write host fixture"), FFileHelper::SaveStringToFile(
        FString::Printf(TEXT("{\"port\":%d,\"bones\":[%s]}"), Port, *Bones), *Fixture));
    const FString Args = FString::Printf(TEXT("\"%s\" --fixture \"%s\" --result \"%s\""),
        *Peer, *Fixture, *Result);
    FProcHandle Process = FPlatformProcess::CreateProc(*Mayapy, *Args, false, true, true,
        nullptr, 0, nullptr, nullptr);
    TestTrue(TEXT("real Maya process starts"), Process.IsValid());

    const int32 FirstSourceFrame = 1;
    const int32 LastSourceFrame = 24;
    const float ValuePerFrame = 10.0f;
    const int32 FrameCount = LastSourceFrame - FirstSourceFrame + 1;

    const auto ReadPeer = [&]() -> TSharedPtr<FJsonObject>
    {
        FString Text;
        TSharedPtr<FJsonObject> Object;
        if (FFileHelper::LoadFileToString(Text, *Result)
            && JsonObjectFromBytes(Utf8(Text), Object))
        {
            return Object;
        }
        return nullptr;
    };
    const auto PumpOnce = [&]()
    {
        Source->Update();
        Client.ForceTick();
    };
    const auto ProcessAlive = [&]()
    {
        return Process.IsValid() && FPlatformProcess::IsProcRunning(Process);
    };
    // Waits on the actor's own view, which is also how Maya's progress is
    // observed: the peer's result file is only read after it exits.
    const auto WaitActor = [&](TFunctionRef<bool(const FMtoUCachePlaybackView&)> Predicate,
        double TimeoutSeconds) -> bool
    {
        PollUntil([&]()
        {
            if (!ProcessAlive())
            {
                return true;
            }
            PumpOnce();
            return Actor && Predicate(Actor->GetCachePlaybackView());
        }, TimeoutSeconds);
        return ProcessAlive() && Actor && Predicate(Actor->GetCachePlaybackView());
    };
    const auto WaitProcessExit = [&](double TimeoutSeconds) -> bool
    {
        return PollUntil([&]()
        {
            PumpOnce();
            return !ProcessAlive();
        }, TimeoutSeconds);
    };
    const auto EvaluateRoot = [&]() -> TOptional<FVector>
    {
        FLiveLinkSubjectFrameData Frame;
        if (Client.EvaluateFrameFromSource_AnyThread(
                Key, ULiveLinkAnimationRole::StaticClass(), Frame))
        {
            if (const FLiveLinkAnimationFrameData* Animation =
                    Frame.FrameData.Cast<FLiveLinkAnimationFrameData>())
            {
                if (!Animation->Transforms.IsEmpty())
                {
                    return Animation->Transforms[0].GetTranslation();
                }
            }
        }
        return TOptional<FVector>();
    };
    const auto WaitPose = [&](int32 SourceFrame, double TimeoutSeconds) -> bool
    {
        const FVector Expected(SourceFrame * ValuePerFrame, 0.0, 0.0);
        return PollUntil([&]()
        {
            PumpOnce();
            const TOptional<FVector> Pose = EvaluateRoot();
            return Pose.IsSet() && Pose.GetValue().Equals(Expected, 0.5);
        }, TimeoutSeconds);
    };
    // One ordered run of the captured animation: each pose names its own frame.
    const auto AppliedSliceMatches = [&](int32 StartIndex, int32 FirstFrame, int32 Count)
    {
        if (StartIndex < 0 || Applied.Num() < StartIndex + Count)
        {
            return false;
        }
        for (int32 Index = 0; Index < Count; ++Index)
        {
            const FVector Expected(
                (FirstFrame + Index) * ValuePerFrame, 0.0, 0.0);
            if (!Applied[StartIndex + Index].Equals(Expected, 0.5))
            {
                return false;
            }
        }
        return true;
    };

    // Maya captures and uploads the whole range; Unreal waits for its own action.
    const bool bReachedReady = WaitActor([](const FMtoUCachePlaybackView& View)
        { return View.State == EMtoUCacheState::Ready; }, 180.0);
    {
        const FMtoUCachePlaybackView Observed = Actor->GetCachePlaybackView();
        AddInfo(FString::Printf(
            TEXT("after the initial wait: state=%d connected=%d range=%d..%d frames=%d error=%s"),
            static_cast<int32>(Observed.State), Observed.bConnected ? 1 : 0,
            Observed.StartFrame, Observed.EndFrame, Observed.FrameCount,
            *Observed.ErrorDetails));
    }
    TestTrue(TEXT("real Maya upload reaches Ready"), bReachedReady);
    const FMtoUCachePlaybackView ReadyView = Actor->GetCachePlaybackView();
    TestEqual(TEXT("Maya-uploaded cache is Ready for the binding actor"),
        ReadyView.State, EMtoUCacheState::Ready);
    TestEqual(TEXT("uploaded source range start"), ReadyView.StartFrame, FirstSourceFrame);
    TestEqual(TEXT("uploaded source range end"), ReadyView.EndFrame, LastSourceFrame);
    TestEqual(TEXT("uploaded source frame count"), ReadyView.FrameCount, FrameCount);

    // Play, pause, and hold: an arbitrarily long inspection must neither fail
    // playback nor move the held pose.
    TestTrue(TEXT("actor starts the Maya-uploaded cache"), Actor->StartCachedPlayback());
    TestTrue(TEXT("playback applies its first poses"), WaitActor([](const FMtoUCachePlaybackView& View)
        { return View.State == EMtoUCacheState::Playing && View.AppliedFrames >= 2; }, 5.0));
    TestTrue(TEXT("actor pauses the running playback"), Actor->PauseCachedPlayback());
    const FMtoUCachePlaybackView PausedView = Actor->GetCachePlaybackView();
    TestEqual(TEXT("pause holds the pose"), PausedView.State, EMtoUCacheState::Paused);
    TestTrue(TEXT("pause reports an applied source frame"), PausedView.bHasAppliedSourceFrame);
    const int32 HeldFrame = PausedView.CurrentSourceFrame;
    const int32 AppliedBeforePause = Applied.Num();
    const TOptional<FVector> HeldPose = EvaluateRoot();
    TestTrue(TEXT("the held pose can be evaluated"), HeldPose.IsSet());
    bool bHeldPoseStable = HeldPose.IsSet();
    bool bFailedWhilePaused = false;
    const double HoldDeadline = FPlatformTime::Seconds() + 2.5;
    while (FPlatformTime::Seconds() < HoldDeadline)
    {
        PumpOnce();
        const TOptional<FVector> Observed = EvaluateRoot();
        bHeldPoseStable &= Observed.IsSet()
            && HeldPose.IsSet()
            && Observed.GetValue().Equals(HeldPose.GetValue(), 0.01);
        bFailedWhilePaused |= Actor->GetCachePlaybackView().State == EMtoUCacheState::Failed;
        FPlatformProcess::Sleep(0.01f);
    }
    TestFalse(TEXT("a long pause never fails playback"), bFailedWhilePaused);
    TestTrue(TEXT("a long pause holds one pose"), bHeldPoseStable);
    TestEqual(TEXT("a long pause keeps the held source frame"),
        Actor->GetCachePlaybackView().CurrentSourceFrame, HeldFrame);

    // Resume continues from the held position without replaying paused frames.
    TestTrue(TEXT("actor resumes from the held pose"), Actor->ResumeCachedPlayback());
    TestTrue(TEXT("resume keeps playing"), WaitActor([](const FMtoUCachePlaybackView& View)
        { return View.State == EMtoUCacheState::Playing
            && View.CurrentSourceFrame > 0; }, 5.0));
    TestTrue(TEXT("resume applies the pose after the held one"),
        PollUntil([&]()
        {
            PumpOnce();
            return Applied.Num() > AppliedBeforePause + 1
                && AppliedSliceMatches(AppliedBeforePause, HeldFrame + 1, 2);
        }, 3.0));

    // Seek forward, seek backward, and refuse an unsampled frame.
    TestTrue(TEXT("seek forward is accepted"), Actor->SeekCachedPlayback(20));
    const FMtoUCachePlaybackView ForwardView = Actor->GetCachePlaybackView();
    TestEqual(TEXT("seek holds playback"), ForwardView.State, EMtoUCacheState::Paused);
    TestEqual(TEXT("seek reports its target"), ForwardView.CurrentSourceFrame, 20);
    TestTrue(TEXT("seek displays its target pose"), WaitPose(20, 3.0));
    TestTrue(TEXT("seek backward is accepted"), Actor->SeekCachedPlayback(5));
    TestTrue(TEXT("backward seek displays its target pose"), WaitPose(5, 3.0));
    TestFalse(TEXT("an unsampled source frame is refused"), Actor->SeekCachedPlayback(99));
    TestEqual(TEXT("a refused seek keeps its held frame"),
        Actor->GetCachePlaybackView().CurrentSourceFrame, 5);
    TestTrue(TEXT("a refused seek names its reason"),
        Actor->GetCachePlaybackView().ErrorDetails.Contains(TEXT("CACHE_SEEK_INVALID")));

    // Loop two rounds, then let the current round complete as a segment.
    TestTrue(TEXT("actor stops the paused attempt before looping"), Actor->StopCachedPlayback());
    TestTrue(TEXT("loop selection is accepted"), Actor->SetCachedLoopEnabled(true));
    TestTrue(TEXT("looping attempt reports its selection"),
        Actor->GetCachePlaybackView().bLoopEnabled);
    const int32 AppliedBeforeLoop = Applied.Num();
    TestTrue(TEXT("actor plays the cache under loop"), Actor->StartCachedPlayback());
    TestTrue(TEXT("the first loop round wraps"), WaitActor([](const FMtoUCachePlaybackView& View)
        { return View.LoopRound >= 1; }, 5.0));
    TestTrue(TEXT("the second loop round wraps"), WaitActor([](const FMtoUCachePlaybackView& View)
        { return View.LoopRound >= 2; }, 5.0));
    // Each loop round replays the whole captured range in order.
    const bool bLoopFramesInOrder =
        AppliedSliceMatches(AppliedBeforeLoop, FirstSourceFrame, FrameCount)
        && AppliedSliceMatches(
            AppliedBeforeLoop + FrameCount, FirstSourceFrame, FrameCount);
    if (!bLoopFramesInOrder)
    {
        TArray<FString> Values;
        for (int32 Index = AppliedBeforeLoop; Index < Applied.Num(); ++Index)
        {
            Values.Add(FString::FromInt(static_cast<int32>(Applied[Index].X)));
        }
        AddInfo(FString::Printf(TEXT("loop attempt applied %d poses from index %d: %s"),
            Applied.Num() - AppliedBeforeLoop, AppliedBeforeLoop,
            *FString::Join(Values, TEXT(","))));
    }
    TestTrue(TEXT("both rounds replay every captured frame in order"),
        bLoopFramesInOrder);
    TestTrue(TEXT("loop selection is turned off mid-round"), Actor->SetCachedLoopEnabled(false));
    TestTrue(TEXT("the current round completes instead of wrapping again"),
        WaitActor([](const FMtoUCachePlaybackView& View)
            { return View.State == EMtoUCacheState::Completed; }, 5.0));

    // Both endpoints stay addressable after the loop, and the attempt stops
    // holding the last displayed frame.
    TestTrue(TEXT("first endpoint seek is accepted"), Actor->SeekCachedPlayback(FirstSourceFrame));
    TestTrue(TEXT("first endpoint pose is displayed"), WaitPose(FirstSourceFrame, 3.0));
    TestTrue(TEXT("last endpoint seek is accepted"), Actor->SeekCachedPlayback(LastSourceFrame));
    TestTrue(TEXT("last endpoint pose is displayed"), WaitPose(LastSourceFrame, 3.0));
    TestTrue(TEXT("a paused attempt can be stopped"), Actor->StopCachedPlayback());
    TestEqual(TEXT("stop holds the retained cache"),
        Actor->GetCachePlaybackView().State, EMtoUCacheState::Stopped);

    // Maya leaves cached playback, reconnects after a real transport loss,
    // uploads a fresh cache, and leaves again.
    TestTrue(TEXT("Maya leaves cached playback and clears the Unreal cache"),
        WaitActor([](const FMtoUCachePlaybackView& View)
            { return View.State == EMtoUCacheState::Idle; }, 30.0));
    TestTrue(TEXT("Maya reconnects and uploads again"),
        WaitActor([](const FMtoUCachePlaybackView& View)
            { return View.State == EMtoUCacheState::Ready; }, 120.0));
    TestEqual(TEXT("reconnected upload keeps the same captured range"),
        Actor->GetCachePlaybackView().EndFrame, LastSourceFrame);
    TestTrue(TEXT("the reconnected cache starts from the actor"), Actor->StartCachedPlayback());
    TestTrue(TEXT("the reconnected cache plays to completion"),
        WaitActor([](const FMtoUCachePlaybackView& View)
            { return View.State == EMtoUCacheState::Completed; }, 10.0));
    TestTrue(TEXT("Maya leaves the reconnected upload again"),
        WaitActor([](const FMtoUCachePlaybackView& View)
            { return View.State == EMtoUCacheState::Idle; }, 30.0));
    TestTrue(TEXT("Maya finishes the interactive host check"),
        WaitProcessExit(120.0));

    int32 ExitCode = -1;
    if (Process.IsValid())
    {
        if (FPlatformProcess::IsProcRunning(Process))
        {
            FPlatformProcess::TerminateProc(Process, true);
            AddError(TEXT("Maya host check timed out"));
        }
        FPlatformProcess::GetProcReturnCode(Process, &ExitCode);
        FPlatformProcess::CloseProc(Process);
    }
    TestEqual(TEXT("Maya host assertions and cleanup pass"), ExitCode, 0);

    const TSharedPtr<FJsonObject> PeerResult = ReadPeer();
    TestTrue(TEXT("Maya result exists"), PeerResult.IsValid());
    if (PeerResult.IsValid() && PeerResult->HasField(TEXT("outcomes")))
    {
        TestTrue(TEXT("Maya host check reports success"),
            PeerResult->GetBoolField(TEXT("ok")));
        TestTrue(TEXT("Maya retains the completed cache after leaving cached playback"),
            PeerResult->GetBoolField(TEXT("cache_retained_after_leave")));
        TestTrue(TEXT("closing the controller releases every transient cache"),
            PeerResult->GetBoolField(TEXT("caches_cleaned")));
        TestTrue(TEXT("Maya reports no diagnostic during the reconnect leg"),
            PeerResult->GetArrayField(TEXT("reconnect_diagnostics")).IsEmpty());
        TestEqual(TEXT("both sessions captured the whole range"),
            static_cast<int32>(PeerResult->GetArrayField(TEXT("sessions")).Num()), 2);
        for (const TSharedPtr<FJsonValue>& SessionValue
            : PeerResult->GetArrayField(TEXT("sessions")))
        {
            const TSharedPtr<FJsonObject> Session = SessionValue->AsObject();
            TestEqual(TEXT("a captured session uploads the whole range"),
                static_cast<int32>(Session->GetNumberField(TEXT("frame_count"))), FrameCount);
            TestEqual(TEXT("a captured session uploads its own identity"),
                static_cast<int32>(Session->GetNumberField(TEXT("upload_id"))), 1);
        }

        TArray<TSharedPtr<FJsonValue>> Outcomes =
            PeerResult->GetArrayField(TEXT("outcomes"));
        auto OutcomeTypes = [&]()
        {
            TArray<FString> Types;
            for (const TSharedPtr<FJsonValue>& Value : Outcomes)
            {
                Types.Add(Value->AsObject()->GetStringField(TEXT("type")));
            }
            return Types;
        };
        const TArray<FString> Types = OutcomeTypes();
        for (const TCHAR* Required : {TEXT("cache_playing"), TEXT("cache_paused"),
                 TEXT("cache_resumed"), TEXT("cache_seeked"), TEXT("cache_looped"),
                 TEXT("cache_loop_changed"), TEXT("cache_complete"), TEXT("cache_stopped")})
        {
            TestTrue(*FString::Printf(TEXT("Maya received %s"), Required),
                Types.Contains(Required));
        }
        int32 Seeked20 = 0;
        int32 Seeked5 = 0;
        int32 Seeked99 = 0;
        int32 Looped1 = 0;
        int32 Looped2 = 0;
        int32 SegmentCompletions = 0;
        int32 LoopPlays = 0;
        int32 PausedOutcomes = 0;
        for (const TSharedPtr<FJsonValue>& Value : Outcomes)
        {
            const TSharedPtr<FJsonObject> Outcome = Value->AsObject();
            const FString Type = Outcome->GetStringField(TEXT("type"));
            if (Type == TEXT("cache_seeked"))
            {
                const int32 Frame = static_cast<int32>(Outcome->GetNumberField(TEXT("source_frame")));
                Seeked20 += Frame == 20;
                Seeked5 += Frame == 5;
                Seeked99 += Frame == 99;
            }
            else if (Type == TEXT("cache_looped"))
            {
                const int32 Round = static_cast<int32>(Outcome->GetNumberField(TEXT("round")));
                Looped1 += Round == 1;
                Looped2 += Round == 2;
            }
            else if (Type == TEXT("cache_complete")
                && Outcome->GetStringField(TEXT("session")) == TEXT("A"))
            {
                // The interactive attempt only ever ended a seeked or looped
                // segment, so it must never claim the whole-cache scope.
                TestTrue(TEXT("a looped run never claims the whole-cache completion scope"),
                    Outcome->GetStringField(TEXT("scope")) == TEXT("segment"));
                SegmentCompletions += 1;
            }
            else if (Type == TEXT("cache_playing"))
            {
                LoopPlays += Outcome->GetBoolField(TEXT("loop")) ? 1 : 0;
            }
            else if (Type == TEXT("cache_paused"))
            {
                PausedOutcomes += 1;
                TestTrue(TEXT("a pause names the pose it holds"),
                    Outcome->GetNumberField(TEXT("applied_frames")) >= 1);
            }
        }
        TestEqual(TEXT("both interactive seeks reach Maya"), Seeked20 + Seeked5, 2);
        TestEqual(TEXT("a refused seek never reaches Maya"), Seeked99, 0);
        TestTrue(TEXT("a local refusal is never reported as a peer error"),
            !Types.Contains(TEXT("error")));
        TestEqual(TEXT("Maya sees the first loop round"), Looped1, 1);
        TestEqual(TEXT("Maya sees the second loop round"), Looped2, 1);
        TestEqual(TEXT("one segment completion ends the looped attempt"), SegmentCompletions, 1);
        TestEqual(TEXT("the looping attempt reports its loop selection"), LoopPlays, 1);
        TestEqual(TEXT("one pause outcome reaches Maya"), PausedOutcomes, 1);

        TArray<FString> Presentation;
        for (const TSharedPtr<FJsonValue>& Value
            : PeerResult->GetArrayField(TEXT("presentation")))
        {
            Presentation.Add(Value->AsString());
        }
        auto HasText = [&](const TCHAR* Fragment)
        {
            for (const FString& Text : Presentation)
            {
                if (Text.Contains(Fragment)) { return true; }
            }
            return false;
        };
        int32 CacheScopeCompletions = 0;
        for (const TSharedPtr<FJsonValue>& Value : Outcomes)
        {
            const TSharedPtr<FJsonObject> Outcome = Value->AsObject();
            if (Outcome->GetStringField(TEXT("type")) == TEXT("cache_complete")
                && Outcome->GetStringField(TEXT("scope")) == TEXT("cache")
                && Outcome->GetStringField(TEXT("session")) == TEXT("B"))
            {
                CacheScopeCompletions += 1;
                TestEqual(TEXT("a reconnected whole-cache run reports every frame"),
                    static_cast<int32>(Outcome->GetNumberField(TEXT("applied_frame_count"))),
                    FrameCount);
            }
        }
        TestEqual(TEXT("the reconnected run completes as a whole-cache attempt"),
            CacheScopeCompletions, 1);

        TestTrue(TEXT("Maya shows the paused source frame"), HasText(TEXT("已暂停于源帧")));
        TestTrue(TEXT("Maya shows the seeked source frame"), HasText(TEXT("已定位到源帧")));
        TestTrue(TEXT("Maya shows the looped round"), HasText(TEXT("第 2 轮")));
        TestTrue(TEXT("Maya shows the segment completion"), HasText(TEXT("播放段完成")));
        TestTrue(TEXT("Maya shows the segment frame range"), HasText(TEXT("源帧 1–24")));

        bool bSecondRoundShown = false;
        for (const TSharedPtr<FJsonValue>& Value
            : PeerResult->GetArrayField(TEXT("view_snapshots")))
        {
            const TSharedPtr<FJsonObject> Snapshot = Value->AsObject();
            const FString State = Snapshot->GetStringField(TEXT("state"));
            const FString Type = Snapshot->GetStringField(TEXT("type"));
            if (State == TEXT("PAUSED") && Type == TEXT("cache_paused"))
            {
                TestEqual(TEXT("Maya's paused view names the held frame"),
                    static_cast<int32>(Snapshot->GetNumberField(TEXT("source_frame"))), HeldFrame);
            }
            if (State == TEXT("SEEKED") && Type == TEXT("cache_seeked"))
            {
                const int32 Frame =
                    static_cast<int32>(Snapshot->GetNumberField(TEXT("source_frame")));
                TestTrue(TEXT("Maya's seeked view names a seek target"),
                    Frame == 20 || Frame == 5 || Frame == FirstSourceFrame
                    || Frame == LastSourceFrame);
            }
            if (State == TEXT("REPLAYING") && Type == TEXT("cache_looped")
                && static_cast<int32>(Snapshot->GetNumberField(TEXT("loop_round"))) == 2)
            {
                bSecondRoundShown = true;
            }
        }
        TestTrue(TEXT("Maya's looping view counts the second round"), bSecondRoundShown);
    }

    Source->StopListener();
    Client.RemoveSource(Source);
    MtoUSetActiveSource(PreviousSource);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCacheBackpressureSocketTest,
    "MtoULiveLink.Source.CacheBackpressure",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCacheBackpressureSocketTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    FSocket* Primary = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("Maya client connects"), Primary);
    if (!Primary)
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        return false;
    }
    const FString InitText = TEXT(
        "{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\","
        "\"blendshapes_enabled\":true,\"bones\":[[\"Bone01\",-1,"
        "[0,0,0,0,0,0,1,1,1,1]],[\"Bone02\",0,[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}");
    const TArray<uint8> InitBytes = Packet(InitText);
    TestTrue(TEXT("init is sent"),
        SendBytes(*Primary, InitBytes.GetData(), InitBytes.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("ready response is received"), Primary && ReceivePacket(
        *Primary, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("connection reached ready"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\"")));

    // The Game Thread is now stalled: no Update() runs. A flood sender thread
    // uploads far more cache frames than the frozen intake budget allows.
    auto SendLine = [&](const FString& Text)
    {
        const TArray<uint8> Bytes = Packet(Text);
        return SendBytes(*Primary, Bytes.GetData(), Bytes.Num());
    };
    TestTrue(TEXT("cache entry is sent"), SendLine(TEXT("{\"type\":\"cache_enter\"}")));
    TestTrue(TEXT("cache begin is sent"), SendLine(TEXT(
        "{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30,"
        "\"start_frame\":1,\"end_frame\":1000,\"frame_count\":1000,\"payload_size\":2000000}")));
    const int32 FloodCount = static_cast<int32>(FMtoUProtocol::MaxQueuedCacheFrames) * 2;
    TAtomic<bool> bStopSender{false};
    TAtomic<bool> bSenderDone{false};
    Async(EAsyncExecution::Thread, [&, FloodCount]()
    {
        for (int32 Index = 0; Index < FloodCount; ++Index)
        {
            if (bStopSender.Load())
            {
                break;
            }
            const FString FrameText = FString::Printf(TEXT(
                "{\"type\":\"cache_frame\",\"index\":%d,"
                "\"transforms\":[[0,0,0,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[]}"),
                Index);
            const TArray<uint8> Bytes = Packet(FrameText);
            if (!SendBytes(*Primary, Bytes.GetData(), Bytes.Num()) || bStopSender.Load())
            {
                break;
            }
        }
        bSenderDone.Store(true);
    });

    int32 ObservedQueuedPeak = 0;
    const double SampleEnd = FPlatformTime::Seconds() + 0.5;
    while (FPlatformTime::Seconds() < SampleEnd)
    {
        ObservedQueuedPeak = FMath::Max(
            ObservedQueuedPeak, Source->GetQueuedCacheFrameCount());
        FPlatformProcess::Sleep(0.005f);
    }
    TestTrue(TEXT("the stalled Game Thread never lets queued parsed frames"
                  " exceed the frozen intake budget"),
        ObservedQueuedPeak <= static_cast<int32>(FMtoUProtocol::MaxQueuedCacheFrames));
    TestTrue(TEXT("the worker held back real demand (queue actually filled)"),
        ObservedQueuedPeak > 0);
    TestTrue(TEXT("the streaming session is still open during backpressure"),
        Source->GetSourceStatus().ToString().Contains(TEXT("Connected to Maya")));

    // Worker teardown completes while the producer is mid-backpressure.
    const double TeardownStart = FPlatformTime::Seconds();
    Source->StopListener();
    TestTrue(TEXT("worker teardown does not deadlock during backpressure"),
        FPlatformTime::Seconds() - TeardownStart < 2.0);
    bStopSender.Store(true);
    PollUntil([&]() { return bSenderDone.Load(); });

    DestroySocket(*SocketSubsystem, Primary);
    LiveLinkClient.RemoveSource(Source);
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPostProcessIsolationTest,
    "MtoULiveLink.Actor.PostProcessIsolation",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPostProcessIsolationTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    USkeletalMesh* SourceDriver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UPackage* Package = CreatePackage(TEXT("/Temp/MtoUPostProcessIsolation"));
    USkeletalMesh* Driver = SourceDriver
        ? DuplicateObject<USkeletalMesh>(SourceDriver, Package, TEXT("Driver"))
        : nullptr;
    const TSubclassOf<UAnimInstance> ConflictingClass =
        UMtoULiveLinkConflictingPostProcess::StaticClass();
    if (Driver)
    {
        Driver->SetPostProcessAnimBlueprint(ConflictingClass);
    }
    UWorld* World = UWorld::CreateWorld(
        EWorldType::Editor, false, TEXT("MtoUPostProcessIsolationWorld"), Package, true);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }

    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = World
        ? NewObject<UMtoULiveLinkBinding>(World)
        : nullptr;
    if (Binding)
    {
        Binding->SkeletalMesh = Driver;
    }
    if (Actor && Binding)
    {
        USkeletalMesh* PartMesh = DuplicateObject<USkeletalMesh>(Driver, Package, TEXT("Hair"));
        FMtoUCharacterPart& Part = Binding->AdditionalParts.AddDefaulted_GetRef();
        Part.PartId = FGuid::NewGuid();
        Part.SkeletalMesh = PartMesh;
        const int32 InitializationsBefore = GMtoUConflictingPostProcessInitializations.GetValue();
        {
            TGuardValue<bool> RoutingPostLoad(FUObjectThreadContext::Get().IsRoutingPostLoad, true);
            Actor->SetBinding(Binding);
            Actor->PostLoad();
            TestEqual(TEXT("PostLoad does not create or register part components"),
                Actor->GetCharacterPartComponents().Num(), 0);
            TestNull(TEXT("PostLoad does not assign meshes or initialize animation"),
                Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset());
            TestEqual(TEXT("asset Post Process does not initialize while routing PostLoad"),
                GMtoUConflictingPostProcessInitializations.GetValue(), InitializationsBefore);
        }
        Actor->PostRegisterAllComponents();
        TestEqual(TEXT("registration restores the enabled part after PostLoad"),
            Actor->GetCharacterPartComponents().Num(), 1);
        for (const auto& PartComponent : Actor->GetCharacterPartComponents())
        {
            TestTrue(TEXT("restored part disables asset Post Process evaluation"),
                PartComponent->GetDisablePostProcessBlueprint());
        }
        Actor->SetBinding(Binding);
    }

    AActor* ProductionActor = World ? World->SpawnActor<AActor>() : nullptr;
    USkeletalMeshComponent* ProductionComponent = ProductionActor
        ? NewObject<USkeletalMeshComponent>(ProductionActor, TEXT("ProductionSkeletalMesh"))
        : nullptr;
    if (ProductionActor && ProductionComponent)
    {
        ProductionActor->AddInstanceComponent(ProductionComponent);
        ProductionActor->SetRootComponent(ProductionComponent);
        ProductionComponent->RegisterComponent();
        ProductionComponent->SetSkeletalMeshAsset(Driver);
        ProductionComponent->SetUpdateAnimationInEditor(true);
        ProductionComponent->SetAnimationMode(EAnimationMode::AnimationBlueprint, true);
        ProductionComponent->SetAnimInstanceClass(ULiveLinkInstance::StaticClass());
        ProductionComponent->InitializeAnimScriptInstance();
        ProductionComponent->SetDisablePostProcessBlueprint(false);
    }
    if (Actor)
    {
        Actor->OnConstruction(Actor->GetActorTransform());
    }

    TestNotNull(TEXT("post-process isolation Driver fixture exists"), Driver);
    TestNotNull(TEXT("MtoU actor fixture exists"), Actor);
    TestNotNull(TEXT("ordinary production component fixture exists"), ProductionComponent);
    if (!Driver || !Actor || !ProductionComponent)
    {
        if (World)
        {
            World->DestroyWorld(false);
            if (GEngine)
            {
                GEngine->DestroyWorldContext(World);
            }
        }
        return false;
    }

    TestTrue(TEXT("Driver keeps its deliberately conflicting post-process class"),
        Driver->GetPostProcessAnimBlueprint() == ConflictingClass);
    TestTrue(TEXT("MtoU component disables Driver post-process evaluation"),
        Actor->GetSkeletalMeshComponent()->GetDisablePostProcessBlueprint());
    TestFalse(TEXT("ordinary component keeps post-process evaluation enabled"),
        ProductionComponent->GetDisablePostProcessBlueprint());
    TestTrue(TEXT("ordinary component resolves the Driver post-process class"),
        ProductionComponent->GetPostProcessAnimBPClassToBeUsed() == ConflictingClass);

    GMtoUConflictingPostProcessEvaluations.Reset();
    World->Tick(LEVELTICK_All, 1.0f / 60.0f);
    TestTrue(TEXT("ordinary component evaluates the conflicting post-process"),
        GMtoUConflictingPostProcessEvaluations.GetValue() > 0);

    ProductionComponent->UnregisterComponent();
    GMtoUConflictingPostProcessEvaluations.Reset();
    World->Tick(LEVELTICK_All, 1.0f / 60.0f);
    TestEqual(TEXT("MtoU component skips the conflicting post-process"),
        GMtoUConflictingPostProcessEvaluations.GetValue(), 0);
    TestTrue(TEXT("Driver post-process assignment remains unchanged after MtoU use"),
        Driver->GetPostProcessAnimBlueprint() == ConflictingClass);

    World->DestroyWorld(false);
    if (GEngine)
    {
        GEngine->DestroyWorldContext(World);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUWorkflowNegotiationTest,
    "MtoULiveLink.Workflow.Negotiation",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUWorkflowNegotiationTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    USkeletalMesh* SharedDriver = Actor
        ? Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
        : nullptr;
    USkeletalMesh* TransientDriver = Actor && SharedDriver
        ? DuplicateObject<USkeletalMesh>(SharedDriver, Actor)
        : nullptr;
    if (TransientDriver)
    {
        TransientDriver->ClearFlags(RF_Public | RF_Standalone);
        TransientDriver->SetFlags(RF_Transient);
        Actor->GetBinding()->SkeletalMesh = TransientDriver;
        Actor->SetBinding(Actor->GetBinding());
    }
    USkeletalMeshComponent* SkeletalMeshComponent =
        Actor ? Actor->GetSkeletalMeshComponent() : nullptr;
    USkeletalMesh* VisibleTargetBefore =
        SkeletalMeshComponent ? SkeletalMeshComponent->GetSkeletalMeshAsset() : nullptr;
    TestNotNull(TEXT("animation binding shows its Driver Skeletal Mesh"), VisibleTargetBefore);
    TestTrue(TEXT("workflow negotiation owns transient Driver test data"),
        VisibleTargetBefore
            && VisibleTargetBefore->HasAnyFlags(RF_Transient)
            && VisibleTargetBefore->GetOuter() == Actor);
    TestTrue(TEXT("MtoU display component bypasses Driver post-process animation"),
        SkeletalMeshComponent
        && SkeletalMeshComponent->GetDisablePostProcessBlueprint());

    // Earlier automation worlds are only pending destruction at this point;
    // collect them so global actor discovery sees exactly this test's actor.
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    // The v9 workflows negotiate without a linkage pairing.
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    auto DriverInitPacket = [&](
        const FString& Workflow,
        bool bBlendshapes,
        const FString& CurvesJson)
    {
        const USkeletalMesh* TestMesh = Actor
            ? Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
            : nullptr;
        const FReferenceSkeleton* TestSkeleton = TestMesh ? &TestMesh->GetRefSkeleton() : nullptr;
        if (!TestSkeleton || TestSkeleton->GetNum() < 2)
        {
            return TArray<uint8>();
        }
        const FString RootBoneName = TestSkeleton->GetBoneName(0).ToString();
        const FString ChildBoneName = TestSkeleton->GetBoneName(1).ToString();
        const FString RootBind = TransformJson(TestSkeleton->GetRefBonePose()[0]);
        const FString ChildBind = TransformJson(TestSkeleton->GetRefBonePose()[1]);
        return Packet(FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"%s\",\"blendshapes_enabled\":%s,\"bones\":[[\"%s\",-1,%s],[\"%s\",0,%s]],\"curves\":%s}"),
            *Workflow,
            bBlendshapes ? TEXT("true") : TEXT("false"),
            *RootBoneName,
            *RootBind,
            *ChildBoneName,
            *ChildBind,
            *CurvesJson));
    };

    FSocket* ModelClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("model client connects"), ModelClient);
    const TArray<uint8> ModelInit = DriverInitPacket(
        FMtoUWorkflows::Model, true, TEXT("[]"));
    TestTrue(TEXT("model init is sent"), ModelClient
        && SendBytes(*ModelClient, ModelInit.GetData(), ModelInit.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("model workflow receives a framed rejection"), ModelClient && ReceivePacket(
        *ModelClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("model workflow refuses a missing Generated Preview"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"error\""))
        && FromUtf8(Payload).Contains(TEXT("PREVIEW_NOT_READY")));
    TestTrue(TEXT("model refusal closes the session"), ModelClient && WaitForClose(*ModelClient));
    DestroySocket(*SocketSubsystem, ModelClient);

    TestTrue(TEXT("model rejection leaves no visible target change"),
        SkeletalMeshComponent
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == VisibleTargetBefore);
    TestTrue(TEXT("model rejection keeps the actor disconnected from streaming"),
        Actor && Actor->GetConnectionState() != EMtoUConnectionState::Connected
        && !Actor->GetPreviewReadiness().IsUsable());
    TestTrue(TEXT("a refused Model connection leaves readiness unmodified"),
        Actor && Actor->GetPreviewReadiness().State == EMtoUPreviewState::None
        && Actor->GetPreviewReadiness().GeneratedPreview == nullptr);
    TestTrue(TEXT("source returns to listening after model rejection"),
        WaitForStatus(Source, TEXT("Listening on")));

    USkeletalMesh* GeneratedPreview = Actor && VisibleTargetBefore
        ? DuplicateObject<USkeletalMesh>(VisibleTargetBefore, Actor)
        : nullptr;
    if (GeneratedPreview && VisibleTargetBefore)
    {
        GeneratedPreview->ClearFlags(RF_Public | RF_Standalone);
        GeneratedPreview->SetFlags(RF_Transient);
        GeneratedPreview->SetSkeleton(VisibleTargetBefore->GetSkeleton());
        GeneratedPreview->SetRefSkeleton(VisibleTargetBefore->GetRefSkeleton());
        TestTrue(TEXT("test Generated Preview has accepted and non-accepted Morphs"),
            AddUniformMorph(*GeneratedPreview, FName(TEXT("Accepted")), FVector3f(1.0f, 0.0f, 0.0f))
            && AddUniformMorph(*GeneratedPreview, FName(TEXT("Unaccepted")), FVector3f(0.0f, 1.0f, 0.0f))
            && AddUniformMorph(*GeneratedPreview, FName(TEXT("NeverAccepted")), FVector3f(0.0f, 0.0f, 1.0f)));
        TestTrue(TEXT("the original Driver owns a character-only Morph"),
            AddUniformMorph(
                *VisibleTargetBefore, FName(TEXT("DriverOnly")), FVector3f(2.0f, 0.0f, 0.0f)));
        FMtoUPreviewReadinessTestAccess::Begin(*Actor);
        FMtoUPreviewReadinessTestAccess::Commit(
            *Actor, GeneratedPreview, false, TEXT("test preview"), FString(), {0});
    }
    TestTrue(TEXT("test actor owns a ready transient Generated Preview"),
        Actor && Actor->GetPreviewReadiness().IsUsable());
    Actor->ShowGeneratedPreview(false);
    TestTrue(TEXT("Model preview selection records the Generated Preview target"),
        Actor && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
        && Actor->GetPreviewReadiness().IsUsable());
    TArray<USkeletalMeshComponent*> DisplayMeshes;
    Actor->GetComponents(DisplayMeshes);
    USkeletalMeshComponent** DriverDisplayEntry = DisplayMeshes.FindByPredicate(
        [Actor](const USkeletalMeshComponent* Component)
        {
            return Component != Actor->GetSkeletalMeshComponent();
        });
    USkeletalMeshComponent* DriverDisplay =
        DriverDisplayEntry ? *DriverDisplayEntry : nullptr;
    TestTrue(TEXT("Model preview creates the original Driver follower"),
        DriverDisplay && DriverDisplay->GetSkeletalMeshAsset() == VisibleTargetBefore);

    const FLiveLinkSubjectKey ModelSubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));

    FSocket* BoneOnlyClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("bone-only model client connects"), BoneOnlyClient);
    SkeletalMeshComponent->SetMorphTarget(FName(TEXT("Unaccepted")), 0.75f);
    // Real Maya always sends the complete curve manifest even with BS
    // transmission disabled, so mimic that instead of an empty manifest.
    const TArray<uint8> BoneOnlyInit = DriverInitPacket(
        FMtoUWorkflows::Model,
        false,
        TEXT("[\"Accepted\",\"Unaccepted\",\"NeverAccepted\"]"));
    TestTrue(TEXT("bone-only model init is sent"), BoneOnlyClient
        && SendBytes(*BoneOnlyClient, BoneOnlyInit.GetData(), BoneOnlyInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("bone-only model workflow produces ready response"),
        BoneOnlyClient && ReceivePacket(*BoneOnlyClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("bone-only model workflow selects the Generated Preview"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\""))
        && FromUtf8(Payload).Contains(TEXT("\"workflow\":\"model\""))
        && Actor
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == GeneratedPreview);
    SkeletalMeshComponent->SetDisablePostProcessBlueprint(false);
    Actor->OnConstruction(Actor->GetActorTransform());
    TestTrue(TEXT("construction preserves the negotiated Model display target"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == GeneratedPreview
        && SkeletalMeshComponent->GetDisablePostProcessBlueprint());
    SkeletalMeshComponent->SetDisablePostProcessBlueprint(false);
    Actor->PostRegisterAllComponents();
    TestTrue(TEXT("registration preserves the negotiated Model display target"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == GeneratedPreview
        && SkeletalMeshComponent->GetDisablePostProcessBlueprint());
    TestTrue(TEXT("bone-only ready reports zero accepted Morphs despite the full manifest"),
        FromUtf8(Payload).Contains(TEXT("\"accepted_morph_count\":0")));
    TestTrue(TEXT("bone-only result is visibly excluded from model acceptance"),
        Actor && Actor->GetConnectionState() == EMtoUConnectionState::ConnectedBoneOnly);
    TestEqual(TEXT("bone-only connection clears every Generated Morph"),
        SkeletalMeshComponent->GetMorphTarget(FName(TEXT("Unaccepted"))), 0.0f);

    const TArray<uint8> BoneOnlyFrame = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[1,2,3,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0.9,0.25,0.75]}"));
    TestTrue(TEXT("bone-only manifest frame is sent"), BoneOnlyClient
        && SendBytes(*BoneOnlyClient, BoneOnlyFrame.GetData(), BoneOnlyFrame.Num()));
    FLiveLinkSubjectFrameData BoneOnlyEvaluatedFrame;
    const bool bBoneOnlyFrameEvaluated = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        return LiveLinkClient.EvaluateFrameFromSource_AnyThread(
            ModelSubjectKey,
            ULiveLinkAnimationRole::StaticClass(),
            BoneOnlyEvaluatedFrame);
    });
    const FLiveLinkSkeletonStaticData* BoneOnlyStatic = bBoneOnlyFrameEvaluated
        ? BoneOnlyEvaluatedFrame.StaticData.Cast<FLiveLinkSkeletonStaticData>()
        : nullptr;
    const FLiveLinkAnimationFrameData* BoneOnlyAnimation = bBoneOnlyFrameEvaluated
        ? BoneOnlyEvaluatedFrame.FrameData.Cast<FLiveLinkAnimationFrameData>()
        : nullptr;
    TestTrue(TEXT("bone-only session keeps StaticData, Ready, and FrameData consistent"),
        BoneOnlyStatic
        && BoneOnlyStatic->PropertyNames.IsEmpty()
        && BoneOnlyAnimation
        && BoneOnlyAnimation->Transforms.Num() == 2
        && !BoneOnlyAnimation->Transforms[0].ContainsNaN()
        && BoneOnlyAnimation->PropertyValues.IsEmpty());
    DestroySocket(*SocketSubsystem, BoneOnlyClient);
    TestTrue(TEXT("source returns to listening after bone-only disconnect"),
        WaitForStatus(Source, TEXT("Listening on")));
    TestTrue(TEXT("bone-only disconnect keeps and displays the Generated Preview"),
        Actor && Actor->GetPreviewReadiness().GeneratedPreview == GeneratedPreview
        && Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == GeneratedPreview);
    TestTrue(TEXT("bone-only comparison is a connection diagnostic outside readiness"),
        Actor && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Ready
        && Actor->GetModelDiagnosticLevel() == EMtoUModelDiagnosticLevel::BoneOnly);

    FSocket* EmptyIntersectionClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("empty-intersection bone-only model client connects"), EmptyIntersectionClient);
    const TArray<uint8> EmptyIntersectionInit = DriverInitPacket(
        FMtoUWorkflows::Model,
        false,
        TEXT("[\"GhostOne\",\"GhostTwo\"]"));
    TestTrue(TEXT("empty-intersection bone-only model init is sent"), EmptyIntersectionClient
        && SendBytes(*EmptyIntersectionClient, EmptyIntersectionInit.GetData(), EmptyIntersectionInit.Num()));
    Payload.Reset();
    const bool bEmptyIntersectionReady = EmptyIntersectionClient && ReceivePacket(
        *EmptyIntersectionClient, Payload, [&]() { Source->Update(); });
    TestTrue(TEXT("disabled BS transmission lets an empty Morph intersection negotiate Ready"),
        bEmptyIntersectionReady
        && FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\""))
        && FromUtf8(Payload).Contains(TEXT("\"workflow\":\"model\""))
        && FromUtf8(Payload).Contains(TEXT("\"accepted_morph_count\":0")));
    TestTrue(TEXT("empty-intersection connection is labelled a Bone-only comparison"),
        Actor && Actor->GetConnectionState() == EMtoUConnectionState::ConnectedBoneOnly
        && Actor->GetModelDiagnosticLevel() == EMtoUModelDiagnosticLevel::BoneOnly
        && Actor->GetModelDiagnostics().Contains(TEXT("ORANGE: Bone-only diagnostic")));
    DestroySocket(*SocketSubsystem, EmptyIntersectionClient);
    TestTrue(TEXT("source returns to listening after empty-intersection bone-only disconnect"),
        WaitForStatus(Source, TEXT("Listening on")));

    FSocket* BoneDrivenClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("bone-driven model client connects"), BoneDrivenClient);
    const TArray<uint8> BoneDrivenInit = DriverInitPacket(
        FMtoUWorkflows::Model, true, TEXT("[]"));
    TestTrue(TEXT("bone-driven model init is sent"), BoneDrivenClient
        && SendBytes(*BoneDrivenClient, BoneDrivenInit.GetData(), BoneDrivenInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("bone-driven outfit produces ready response"),
        BoneDrivenClient && ReceivePacket(*BoneDrivenClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("zero-name manifest negotiates Ready with an empty accepted set"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\""))
        && FromUtf8(Payload).Contains(TEXT("\"workflow\":\"model\""))
        && FromUtf8(Payload).Contains(TEXT("\"accepted_morph_count\":0")));
    TestTrue(TEXT("bone-driven outfit is not labelled an invalid diagnostic"),
        Actor
        && Actor->GetConnectionState() == EMtoUConnectionState::Connected
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Ready
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == GeneratedPreview);
    TestTrue(TEXT("bone-driven diagnostics report the declared-zero manifest"),
        Actor->GetModelDiagnostics().Contains(TEXT("Maya current BlendShape count: 0"))
        && Actor->GetModelDiagnostics().Contains(TEXT("Bone-driven outfit"))
        && Actor->GetModelDiagnosticLevel() == EMtoUModelDiagnosticLevel::Full);
    const TArray<uint8> BoneDrivenFrame = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[1,2,3,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1e-12,1e-12,1e-12]],\"curves\":[]}"));
    TestTrue(TEXT("bone-driven frame is sent"), BoneDrivenClient
        && SendBytes(*BoneDrivenClient, BoneDrivenFrame.GetData(), BoneDrivenFrame.Num()));
    FLiveLinkSubjectFrameData BoneDrivenEvaluatedFrame;
    const bool bBoneDrivenFrameEvaluated = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        return LiveLinkClient.EvaluateFrameFromSource_AnyThread(
            ModelSubjectKey,
            ULiveLinkAnimationRole::StaticClass(),
            BoneDrivenEvaluatedFrame);
    });
    const FLiveLinkSkeletonStaticData* BoneDrivenStatic = bBoneDrivenFrameEvaluated
        ? BoneDrivenEvaluatedFrame.StaticData.Cast<FLiveLinkSkeletonStaticData>()
        : nullptr;
    const FLiveLinkAnimationFrameData* BoneDrivenAnimation = bBoneDrivenFrameEvaluated
        ? BoneDrivenEvaluatedFrame.FrameData.Cast<FLiveLinkAnimationFrameData>()
        : nullptr;
    TestTrue(TEXT("bone-driven session streams bones with no Morph properties"),
        BoneDrivenStatic
        && BoneDrivenStatic->PropertyNames.IsEmpty()
        && BoneDrivenAnimation
        && BoneDrivenAnimation->Transforms.Num() == 2
        && !BoneDrivenAnimation->Transforms[0].ContainsNaN()
        && BoneDrivenAnimation->PropertyValues.IsEmpty());
    TestTrue(TEXT("tiny pupil scale survives socket publication"), BoneDrivenAnimation
        && BoneDrivenAnimation->Transforms.Num() == 2
        && FMath::Abs(BoneDrivenAnimation->Transforms[1].GetScale3D().X / 1.e-12 - 1.0) < 1.e-6);
    const TArray<uint8> SingularFrame = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[1,2,3,0,0,0,1,0,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[]}"));
    TestTrue(TEXT("singular-parent frame is sent"), BoneDrivenClient
        && SendBytes(*BoneDrivenClient, SingularFrame.GetData(), SingularFrame.Num()));
    Payload.Reset();
    const bool bSingularRejected = BoneDrivenClient && ReceivePacket(
        *BoneDrivenClient, Payload, [&]() { Source->Update(); });
    TestTrue(TEXT("a singular source current transform is rejected before publication"),
        bSingularRejected
        && FromUtf8(Payload).Contains(TEXT("\"type\":\"error\""))
        && FromUtf8(Payload).Contains(TEXT("BIND_POSE_INVALID")));
    TestTrue(TEXT("singular transform rejection closes the session"),
        BoneDrivenClient && WaitForClose(*BoneDrivenClient));
    DestroySocket(*SocketSubsystem, BoneDrivenClient);
    TestTrue(TEXT("source returns to listening after bone-driven disconnect"),
        WaitForStatus(Source, TEXT("Listening on")));

    FSocket* BlendshapeClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("BlendShape-enabled model client connects"), BlendshapeClient);
    const TArray<uint8> BlendshapeInit = DriverInitPacket(
        FMtoUWorkflows::Model, true, TEXT("[\"OtherOutfit\"]"));
    TestTrue(TEXT("BlendShape-enabled model init is sent"), BlendshapeClient
        && SendBytes(*BlendshapeClient, BlendshapeInit.GetData(), BlendshapeInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("BlendShape-enabled model workflow receives rejection"),
        BlendshapeClient
        && ReceivePacket(*BlendshapeClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("a non-empty manifest without intersection remains unavailable with BS enabled"),
        FromUtf8(Payload).Contains(TEXT("PREVIEW_MORPH_MISMATCH")));
    TestTrue(TEXT("BlendShape rejection closes the session"),
        BlendshapeClient && WaitForClose(*BlendshapeClient));
    DestroySocket(*SocketSubsystem, BlendshapeClient);
    TestTrue(TEXT("a rejected Model pairing leaves Preview readiness unchanged"),
        Actor && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Ready
        && Actor->GetPreviewReadiness().IsUsable());
    TestTrue(TEXT("source returns to listening after BlendShape rejection"),
        WaitForStatus(Source, TEXT("Listening on")));

    FSocket* PartialClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("partial Morph model client connects"), PartialClient);
    const TArray<uint8> PartialInit = DriverInitPacket(
        FMtoUWorkflows::Model,
        true,
        TEXT("[\"OtherOutfit\",\"Accepted\",\"Unaccepted\",\"DriverOnly\"]"));
    TestTrue(TEXT("partial Morph model init is sent"), PartialClient
        && SendBytes(*PartialClient, PartialInit.GetData(), PartialInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("partial Morph intersection produces ready response"),
        PartialClient && ReceivePacket(*PartialClient, Payload, [&]() { Source->Update(); }));
    const FString PartialReply = FromUtf8(Payload);
    TestTrue(TEXT("partial ready reports v4 Morph counts and both differences"),
        PartialReply.Contains(TEXT("\"target_morph_count\":4"))
        && PartialReply.Contains(TEXT("\"accepted_morph_count\":3"))
        && PartialReply.Contains(TEXT("OtherOutfit"))
        && PartialReply.Contains(TEXT("NeverAccepted")));
    TestTrue(TEXT("partial Model coverage is a connection diagnostic that keeps readiness Ready"),
        Actor && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Ready
        && Actor->GetModelDiagnosticLevel() == EMtoUModelDiagnosticLevel::Partial
        && Actor->GetConnectionState() == EMtoUConnectionState::ConnectedPartialMorph);
    TestTrue(TEXT("Model diagnostics report all five requested counts"),
        Actor && Actor->GetModelDiagnostics().Contains(TEXT("Maya current BlendShape count: 4"))
        && Actor->GetModelDiagnostics().Contains(TEXT("Model display Morph total: 4"))
        && Actor->GetModelDiagnostics().Contains(TEXT("Accepted count: 3"))
        && Actor->GetModelDiagnostics().Contains(TEXT("Maya-only count: 1"))
        && Actor->GetModelDiagnostics().Contains(TEXT("UE-only count: 1")));
    const TArray<uint8> PartialFrame = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[1,2,3,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0.9,0.25,0.75,0.6]}"));
    TestTrue(TEXT("partial Model frame is sent"), PartialClient
        && SendBytes(*PartialClient, PartialFrame.GetData(), PartialFrame.Num()));
    FLiveLinkSubjectFrameData PartialEvaluatedFrame;
    const bool bPartialFrameEvaluated = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        return LiveLinkClient.EvaluateFrameFromSource_AnyThread(
            ModelSubjectKey,
            ULiveLinkAnimationRole::StaticClass(),
            PartialEvaluatedFrame);
    });
    const FLiveLinkSkeletonStaticData* PartialStatic = bPartialFrameEvaluated
        ? PartialEvaluatedFrame.StaticData.Cast<FLiveLinkSkeletonStaticData>()
        : nullptr;
    const FLiveLinkAnimationFrameData* PartialAnimation = bPartialFrameEvaluated
        ? PartialEvaluatedFrame.FrameData.Cast<FLiveLinkAnimationFrameData>()
        : nullptr;
    TestTrue(TEXT("another-outfit value is excluded and only accepted values are published"),
        PartialStatic
        && PartialStatic->PropertyNames == TArray<FName>({
            FName(TEXT("Accepted")), FName(TEXT("Unaccepted")), FName(TEXT("DriverOnly"))})
        && PartialAnimation
        && PartialAnimation->Transforms.Num() == 2
        && !PartialAnimation->Transforms[0].ContainsNaN()
        && PartialAnimation->PropertyValues == TArray<float>({0.25f, 0.75f, 0.6f}));
    float PartialAcceptedValue = 0.0f;
    float PartialUnacceptedValue = 0.0f;
    const bool bPreviewValuesApplied = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        World->Tick(LEVELTICK_All, 1.0f / 60.0f);
        return SkeletalMeshComponent->GetCurveValue(
                FName(TEXT("Accepted")), 0.0f, PartialAcceptedValue)
            && FMath::IsNearlyEqual(PartialAcceptedValue, 0.25f)
            && SkeletalMeshComponent->GetCurveValue(
                FName(TEXT("Unaccepted")), 0.0f, PartialUnacceptedValue)
            && FMath::IsNearlyEqual(PartialUnacceptedValue, 0.75f);
    });
    TestTrue(TEXT("bone and multiple accepted Morph values apply to the displayed Preview"),
        bPreviewValuesApplied);
    const bool bDriverValueApplied = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        World->Tick(LEVELTICK_All, 1.0f / 60.0f);
        return DriverDisplay
            && FMath::IsNearlyEqual(
                DriverDisplay->GetMorphTarget(FName(TEXT("DriverOnly"))), 0.6f);
    });
    TestTrue(TEXT("Driver-only Morph value applies to the complete character display"),
        bDriverValueApplied);
    const FMtoUPreviewReadiness ComparisonReadiness = Actor->GetPreviewReadiness();
    UAnimInstance* ComparisonAnimInstance = SkeletalMeshComponent->GetAnimInstance();
    TestTrue(TEXT("original garment comparison keeps the Generated pose driver and Driver follower"),
        Actor->ShowOriginalGarment()
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::OriginalGarment
        && Actor->GetPreviewReadiness().GeneratedPreview == ComparisonReadiness.GeneratedPreview
        && Actor->GetPreviewReadiness().State == ComparisonReadiness.State
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == GeneratedPreview
        && SkeletalMeshComponent->GetAnimInstance() == ComparisonAnimInstance
        && !SkeletalMeshComponent->IsMaterialSectionShown(0, 0)
        && DriverDisplay && DriverDisplay->IsVisible()
        && DriverDisplay->IsMaterialSectionShown(0, 0));
    const TArray<uint8> ComparedFrame = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[2,3,4,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1]],\"curves\":[0.9,0.5,0.25,0.4]}"));
    TestTrue(TEXT("new Morph frame is sent while the original garment is visible"),
        PartialClient && SendBytes(*PartialClient, ComparedFrame.GetData(), ComparedFrame.Num()));
    const bool bComparedDriverUpdated = PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            World->Tick(LEVELTICK_All, 1.0f / 60.0f);
            Actor->Tick(0.0f); // Headless world has no editor viewport tick.
            return DriverDisplay
                && DriverDisplay->GetBoneTransform(0).GetTranslation().Equals(FVector(2.0, 3.0, 4.0))
                && FMath::IsNearlyEqual(
                    DriverDisplay->GetMorphTarget(FName(TEXT("DriverOnly"))), 0.4f);
        });
    TestTrue(TEXT("visible original garment receives the new pose and Morph"),
        bComparedDriverUpdated);
    float ComparedGeneratedValue = 0.0f;
    TestTrue(TEXT("restore shows Generated without replacing the session or Morph values"),
        Actor->RestoreGeneratedGarment()
        && Actor->GetPreviewReadiness().GeneratedPreview == ComparisonReadiness.GeneratedPreview
        && SkeletalMeshComponent->GetAnimInstance() == ComparisonAnimInstance
        && SkeletalMeshComponent->IsMaterialSectionShown(0, 0)
        && SkeletalMeshComponent->GetBoneTransform(0).GetTranslation().Equals(FVector(2.0, 3.0, 4.0))
        && SkeletalMeshComponent->GetCurveValue(
            FName(TEXT("Accepted")), 0.0f, ComparedGeneratedValue)
        && FMath::IsNearlyEqual(ComparedGeneratedValue, 0.5f)
        && DriverDisplay && !DriverDisplay->IsMaterialSectionShown(0, 0)
        && FMath::IsNearlyEqual(DriverDisplay->GetMorphTarget(FName(TEXT("DriverOnly"))), 0.4f));
    float NeverAcceptedValue = 0.0f;
    TestTrue(TEXT("non-accepted Generated Morph remains zero"),
        !SkeletalMeshComponent->GetCurveValue(
            FName(TEXT("NeverAccepted")), 0.0f, NeverAcceptedValue)
        || FMath::IsNearlyZero(NeverAcceptedValue));
    DestroySocket(*SocketSubsystem, PartialClient);
    TestTrue(TEXT("source returns to listening after partial Model disconnect"),
        WaitForStatus(Source, TEXT("Listening on")));

    FSocket* FullClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("full Morph model client connects"), FullClient);
    const TArray<uint8> FullInit = DriverInitPacket(
        FMtoUWorkflows::Model,
        true,
        TEXT("[\"Accepted\",\"Unaccepted\",\"NeverAccepted\",\"DriverOnly\"]"));
    TestTrue(TEXT("full Morph model init is sent"), FullClient
        && SendBytes(*FullClient, FullInit.GetData(), FullInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("full Morph intersection produces ready response"),
        FullClient && ReceivePacket(*FullClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("full ready reports complete accepted intersection"),
        FromUtf8(Payload).Contains(TEXT("\"target_morph_count\":4"))
        && FromUtf8(Payload).Contains(TEXT("\"accepted_morph_count\":4")));
    DestroySocket(*SocketSubsystem, FullClient);
    TestTrue(TEXT("source returns to listening after full Model disconnect"),
        WaitForStatus(Source, TEXT("Listening on")));

    FSocket* AnimationClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("animation client connects"), AnimationClient);
    const TArray<uint8> AnimationInit = DriverInitPacket(
        FMtoUWorkflows::Animation, true, TEXT("[]"));
    TestTrue(TEXT("animation init is sent"), AnimationClient
        && SendBytes(*AnimationClient, AnimationInit.GetData(), AnimationInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("animation workflow produces ready response"), AnimationClient && ReceivePacket(
        *AnimationClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("animation workflow selects the Driver Skeletal Mesh"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\""))
        && FromUtf8(Payload).Contains(TEXT("\"workflow\":\"animation\""))
        && FromUtf8(Payload).Contains(TEXT("\"target_morph_count\":1")));
    TestTrue(TEXT("animation connection marks the actor connected"),
        Actor && Actor->GetConnectionState() == EMtoUConnectionState::Connected);
    TestTrue(TEXT("Animation workflow restores the Driver Skeletal Mesh"),
        SkeletalMeshComponent
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == VisibleTargetBefore);
    TestTrue(TEXT("Animation display selection leaves the ready Generated Preview intact"),
        Actor && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Ready
        && Actor->GetPreviewReadiness().IsUsable());

    SkeletalMeshComponent->SetDisablePostProcessBlueprint(false);
    Actor->OnConstruction(Actor->GetActorTransform());
    TestTrue(TEXT("construction preserves the negotiated Animation Driver target"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == VisibleTargetBefore
        && SkeletalMeshComponent->GetDisablePostProcessBlueprint());
    SkeletalMeshComponent->SetDisablePostProcessBlueprint(false);
    Actor->PostRegisterAllComponents();
    TestTrue(TEXT("registration preserves the negotiated Animation Driver target"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == VisibleTargetBefore
        && SkeletalMeshComponent->GetDisablePostProcessBlueprint());

    DestroySocket(*SocketSubsystem, AnimationClient);
    TestTrue(TEXT("source returns to listening after Animation disconnect"),
        WaitForStatus(Source, TEXT("Listening on")));
    TestTrue(TEXT("Animation disconnect preserves the Driver display target"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == VisibleTargetBefore
        && SkeletalMeshComponent->GetDisablePostProcessBlueprint());
    MtoUClearLinkageTarget(*Actor);
    MtoUSetActiveSource(PreviousSource);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}

namespace
{
USkeletalMesh* MakeTransientGeneratedPreview(USkeletalMesh* Template, AActor& Owner)
{
    USkeletalMesh* Mesh = Template
        ? DuplicateObject<USkeletalMesh>(Template, &Owner)
        : nullptr;
    if (Mesh)
    {
        Mesh->ClearFlags(RF_Public | RF_Standalone);
        Mesh->SetFlags(RF_Transient);
    }
    return Mesh;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewReadinessTest,
    "MtoULiveLink.Preview.Readiness",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewReadinessTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Ignored: the engine notes the context-free test world on actor teardown.
    AddExpectedMessagePlain(TEXT("World has no context"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, -1);
    USkeletalMesh* Driver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    if (!Actor || !Driver)
    {
        AddError(TEXT("readiness fixtures were not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
    Binding->SkeletalMesh = Driver;

    TestTrue(TEXT("an actor without a Binding reads None"),
        !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::None);

    Actor->SetBinding(Binding);
    TestTrue(TEXT("a Binding missing the Preview input is None"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::None);
    Binding->PreviewStaticMesh = NewObject<UStaticMesh>(GetTransientPackage());
    Actor->NotifyBindingInputsChanged();
    TestTrue(TEXT("fully configured unrefreshed inputs are Dirty"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && Actor->GetPreviewReadiness().Diagnostics.Contains(TEXT("Run Refresh Preview")));

    TestTrue(TEXT("the seam accepts a refresh start"),
        FMtoUPreviewReadinessTestAccess::Begin(*Actor));
    TestTrue(TEXT("build start enters Building at Preflight and hides the display"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Building
        && Actor->GetPreviewReadiness().Stage == EMtoUPreviewBuildStage::Preflight
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Hidden
        && !Actor->GetPreviewReadiness().IsUsable());

    for (const EMtoUPreviewBuildStage Stage : { EMtoUPreviewBuildStage::GeometryConversion,
            EMtoUPreviewBuildStage::WeightTransfer, EMtoUPreviewBuildStage::SkeletalMeshBuild,
            EMtoUPreviewBuildStage::Validation })
    {
        FMtoUPreviewReadinessTestAccess::SetStage(*Actor, Stage);
        TestTrue(TEXT("the build stage stays observable while Building"),
            Actor->GetPreviewReadiness().Stage == Stage
            && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Building);
    }

    USkeletalMesh* Generated = MakeTransientGeneratedPreview(Driver, *Actor);
    TestTrue(TEXT("a valid commit is accepted while Building"),
        FMtoUPreviewReadinessTestAccess::Commit(
            *Actor, Generated, false, TEXT("ready diagnostics"), TEXT("ready summary")));
    const FMtoUPreviewReadiness Ready = Actor->GetPreviewReadiness();
    TestTrue(TEXT("Ready exposes the complete coherent snapshot"),
        Ready.State == EMtoUPreviewState::Ready
        && Ready.IsUsable()
        && Ready.GeneratedPreview == Generated
        && Ready.Summary == TEXT("ready summary")
        && Ready.Diagnostics == TEXT("ready diagnostics")
        && Ready.Stage == EMtoUPreviewBuildStage::Validation);
    TestTrue(TEXT("the readiness commit does not own display selection"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Hidden
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == nullptr);

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::Commit(*Actor,
        MakeTransientGeneratedPreview(Driver, *Actor), true, TEXT("warning diagnostics"));
    TestTrue(TEXT("a Preview quality warning remains usable readiness"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Warning
        && Actor->GetPreviewReadiness().IsUsable());

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    TestFalse(TEXT("a commit of a non-actor-owned mesh is not accepted as ready"),
        FMtoUPreviewReadinessTestAccess::Commit(*Actor,
            NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient),
            false, TEXT("invalid")));
    TestTrue(TEXT("invalid ownership becomes a Validation-stage failure"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
        && Actor->GetPreviewReadiness().Stage == EMtoUPreviewBuildStage::Validation
        && !Actor->GetPreviewReadiness().IsUsable());

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    TestFalse(TEXT("a commit of persistent asset data is not accepted as ready"),
        FMtoUPreviewReadinessTestAccess::Commit(*Actor,
            NewObject<USkeletalMesh>(Actor), false, TEXT("persisted")));
    TestTrue(TEXT("invalid persistence flags become a Validation-stage failure"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
        && Actor->GetPreviewReadiness().Stage == EMtoUPreviewBuildStage::Validation);

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::SetStage(*Actor, EMtoUPreviewBuildStage::WeightTransfer);
    TestTrue(TEXT("a failure is accepted while Building"),
        FMtoUPreviewReadinessTestAccess::Fail(
            *Actor, EMtoUPreviewBuildStage::WeightTransfer, TEXT("transfer failed")));
    TestTrue(TEXT("a failed refresh establishes Error with the actionable stage and restores the Driver"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
        && Actor->GetPreviewReadiness().Stage == EMtoUPreviewBuildStage::WeightTransfer
        && Actor->GetPreviewReadiness().Diagnostics == TEXT("transfer failed")
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::Commit(*Actor,
        MakeTransientGeneratedPreview(Driver, *Actor), false, TEXT("ready"));
    TWeakObjectPtr<USkeletalMesh> Deleted = Actor->GetPreviewReadiness().GeneratedPreview;
    Actor->NotifyGeneratedPreviewDeleted();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("explicit deletion leaves a configured Binding Dirty and shows the Driver"),
        !Deleted.IsValid()
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::Commit(*Actor,
        MakeTransientGeneratedPreview(Driver, *Actor), false, TEXT("ready"));
    Actor->NotifySourceAssetChanged(Binding->PreviewStaticMesh, TEXT("test change"));
    TestTrue(TEXT("changing either Preview input invalidates the current revision"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetPreviewReadiness().GeneratedPreview == nullptr);

    // A source build completion reentrant to the actor's own synchronous
    // preparation never self-invalidates, while a real rebuild still does.
    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    Binding->PreviewStaticMesh->OnPostMeshBuild().Broadcast(Binding->PreviewStaticMesh);
    TestTrue(TEXT("a reentrant source build during Building is not a new revision"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Building);
    FMtoUPreviewReadinessTestAccess::Commit(*Actor,
        MakeTransientGeneratedPreview(Driver, *Actor), false, TEXT("ready"));
    Binding->PreviewStaticMesh->OnPostMeshBuild().Broadcast(Binding->PreviewStaticMesh);
    TestTrue(TEXT("a source rebuild notification after commit invalidates the revision"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && !Actor->GetPreviewReadiness().IsUsable());

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::Commit(*Actor,
        MakeTransientGeneratedPreview(Driver, *Actor), false, TEXT("ready"));
    Actor->PostLoad();
    TestTrue(TEXT("level load discards transient Preview data and reports Dirty"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && Actor->GetPreviewReadiness().Diagnostics.Contains(TEXT("Level loaded")));

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::Commit(*Actor,
        MakeTransientGeneratedPreview(Driver, *Actor), false, TEXT("ready"));
    AMtoULiveLinkActor* Duplicate = DuplicateObject<AMtoULiveLinkActor>(
        Actor, World->GetCurrentLevel());
    TestTrue(TEXT("actor duplication discards transient Preview data and reports Dirty"),
        Duplicate
        && Duplicate->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && !Duplicate->GetPreviewReadiness().IsUsable());
    if (Duplicate)
    {
        Duplicate->Destroy();
    }

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    USkeletalMesh* Retained = MakeTransientGeneratedPreview(Driver, *Actor);
    FMtoUPreviewReadinessTestAccess::Commit(*Actor, Retained, false, TEXT("ready"));
    Actor->ShowGeneratedPreview(false);
    Actor->SetConnectionState(EMtoUConnectionState::Disconnected);
    TestTrue(TEXT("disconnect preserves an unchanged ready Generated Preview for reuse"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Ready
        && Actor->GetPreviewReadiness().GeneratedPreview == Retained);

    TWeakObjectPtr<USkeletalMesh> Shutdown = Retained;
    Actor->NotifyTransientPreviewReleased();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("shutdown release discards transient Preview ownership"),
        !Shutdown.IsValid()
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty);

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    USkeletalMesh* Teardown = MakeTransientGeneratedPreview(Driver, *Actor);
    FMtoUPreviewReadinessTestAccess::Commit(*Actor, Teardown, false, TEXT("ready"));
    TWeakObjectPtr<USkeletalMesh> TeardownWeak = Teardown;
    Actor->Destroy();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestFalse(TEXT("actor teardown releases transient Preview data"), TeardownWeak.IsValid());

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewReadinessGuardsTest,
    "MtoULiveLink.Preview.ReadinessGuards",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewReadinessGuardsTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    USkeletalMesh* Driver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    if (!Actor || !Driver)
    {
        AddError(TEXT("readiness guard fixtures were not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = NewObject<UStaticMesh>(GetTransientPackage());
    Actor->SetBinding(Binding);

    {
        FEnsureScope Scope;
        TestFalse(TEXT("a commit outside Building is rejected"),
            FMtoUPreviewReadinessTestAccess::Commit(*Actor,
                MakeTransientGeneratedPreview(Driver, *Actor), false, TEXT("stale commit")));
        TestEqual(TEXT("the rejected commit emits one ensure"), Scope.GetCount(), 1);
    }
    TestTrue(TEXT("the rejected commit does not overwrite Dirty readiness"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && Actor->GetPreviewReadiness().GeneratedPreview == nullptr);

    {
        FEnsureScope Scope;
        TestFalse(TEXT("a failure outside Building is rejected"),
            FMtoUPreviewReadinessTestAccess::Fail(*Actor,
                EMtoUPreviewBuildStage::Preflight, TEXT("stale failure")));
        TestEqual(TEXT("the rejected failure emits one ensure"), Scope.GetCount(), 1);
    }
    TestTrue(TEXT("the rejected failure does not overwrite Dirty readiness"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty);

    {
        FEnsureScope Scope;
        FMtoUPreviewReadinessTestAccess::SetStage(*Actor, EMtoUPreviewBuildStage::Validation);
        TestEqual(TEXT("stage observation outside Building is ignored"),
            static_cast<int32>(Actor->GetPreviewReadiness().Stage),
            static_cast<int32>(EMtoUPreviewBuildStage::None));
        TestEqual(TEXT("the ignored stage change emits one ensure"), Scope.GetCount(), 1);
    }

    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::SetStage(*Actor, EMtoUPreviewBuildStage::Validation);
    {
        FEnsureScope Scope;
        FMtoUPreviewReadinessTestAccess::SetStage(*Actor, EMtoUPreviewBuildStage::GeometryConversion);
        TestTrue(TEXT("an out-of-order stage is ignored"),
            Actor->GetPreviewReadiness().Stage == EMtoUPreviewBuildStage::Validation
            && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Building);
        TestEqual(TEXT("the out-of-order stage emits one ensure"), Scope.GetCount(), 1);
    }
    {
        FEnsureScope Scope;
        TestFalse(TEXT("a reentrant refresh start is rejected"),
            FMtoUPreviewReadinessTestAccess::Begin(*Actor));
        TestEqual(TEXT("the reentrant start emits one ensure and preserves Building"),
            Scope.GetCount(), 1);
        TestTrue(TEXT("the rejected start did not release the running build"),
            Actor->GetPreviewReadiness().State == EMtoUPreviewState::Building
            && Actor->GetPreviewReadiness().Stage == EMtoUPreviewBuildStage::Validation);
    }

    USkeletalMesh* Current = MakeTransientGeneratedPreview(Driver, *Actor);
    TestTrue(TEXT("the running build still accepts its commit"),
        FMtoUPreviewReadinessTestAccess::Commit(*Actor, Current, false, TEXT("ready")));
    {
        FEnsureScope Scope;
        TestFalse(TEXT("a stale second commit is rejected"),
            FMtoUPreviewReadinessTestAccess::Commit(*Actor,
                MakeTransientGeneratedPreview(Driver, *Actor), true, TEXT("stale completion")));
        TestEqual(TEXT("the stale commit emits one ensure"), Scope.GetCount(), 1);
    }
    TestTrue(TEXT("the stale completion does not overwrite the successful result"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Ready
        && Actor->GetPreviewReadiness().GeneratedPreview == Current);
    {
        FEnsureScope Scope;
        TestFalse(TEXT("a stale failure after success is rejected"),
            FMtoUPreviewReadinessTestAccess::Fail(*Actor,
                EMtoUPreviewBuildStage::WeightTransfer, TEXT("stale failure")));
        TestEqual(TEXT("the stale failure emits one ensure"), Scope.GetCount(), 1);
    }
    TestTrue(TEXT("the stale failure does not overwrite the successful result"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Ready
        && Actor->GetPreviewReadiness().GeneratedPreview == Current);

    {
        // A real input change during a build wins: the newer revision makes
        // the pending build's completion a stale result.
        FMtoUPreviewReadinessTestAccess::Begin(*Actor);
        Actor->NotifyBindingInputsChanged();
        FEnsureScope Scope;
        TestFalse(TEXT("a delayed commit after invalidation is rejected"),
            FMtoUPreviewReadinessTestAccess::Commit(*Actor,
                MakeTransientGeneratedPreview(Driver, *Actor), false, TEXT("stale")));
        TestEqual(TEXT("the delayed commit emits one ensure"), Scope.GetCount(), 1);
    }
    TestTrue(TEXT("invalidation keeps the newer Dirty revision"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && Actor->GetPreviewReadiness().GeneratedPreview == nullptr);

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSourceBindRecoveryTest,
    "MtoULiveLink.Source.BindRecovery",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSourceBindRecoveryTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    TSharedRef<FMtoULiveLinkSource> First = MakeShared<FMtoULiveLinkSource>(0);
    TestTrue(TEXT("first source reaches listening state"), WaitForStatus(First, TEXT("Listening on")));
    const int32 Port = ListeningPort(First);
    TestTrue(TEXT("first source reports its ephemeral port"), Port > 0 && Port <= MAX_uint16);

    AddExpectedError(
        TEXT("Failed to bind MtoU_LiveLink"), EAutomationExpectedErrorFlags::Contains, 1);
    TSharedRef<FMtoULiveLinkSource> Second =
        MakeShared<FMtoULiveLinkSource>(static_cast<uint16>(Port));
    TestTrue(TEXT("second source reports an actionable bind failure"), WaitForStatus(Second, TEXT("bind")));
    TestTrue(TEXT("first source retains exclusive ownership"), WaitForStatus(First, TEXT("Listening on")));
    TestTrue(TEXT("bind-failed second source remains displayable"), Second->IsSourceStillValid());
    First->StopListener();
    TestTrue(TEXT("second source listens after the port is released"), WaitForStatus(Second, TEXT("Listening on")));
    Second->StopListener();
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSessionTerminationBoundaryTest,
    "MtoULiveLink.Source.SessionTerminationBoundary",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSessionTerminationBoundaryTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    UMtoULiveLinkBinding* Binding = Actor ? Actor->GetBinding() : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    TestNotNull(TEXT("actor exposes its Binding"), Binding);
    USkeletalMesh* Driver = Actor
        ? Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
        : nullptr;
    TestNotNull(TEXT("binding supplies the Driver Skeletal Mesh"), Driver);
    if (Binding)
    {
        Binding->PreviewStaticMesh = NewObject<UStaticMesh>(GetTransientPackage());
    }

    auto MakeReadyRevision = [&](USkeletalMesh*& OutGenerated)
    {
        OutGenerated = Driver ? DuplicateObject<USkeletalMesh>(Driver, Actor) : nullptr;
        if (OutGenerated)
        {
            OutGenerated->ClearFlags(RF_Public | RF_Standalone);
            OutGenerated->SetFlags(RF_Transient);
            OutGenerated->SetSkeleton(Driver->GetSkeleton());
            OutGenerated->SetRefSkeleton(Driver->GetRefSkeleton());
            AddUniformMorph(*OutGenerated, FName(TEXT("Accepted")), FVector3f(1.0f, 0.0f, 0.0f));
            FMtoUPreviewReadinessTestAccess::Begin(*Actor);
            FMtoUPreviewReadinessTestAccess::Commit(
                *Actor, OutGenerated, false, TEXT("test preview"));
        }
    };
    USkeletalMesh* FirstGenerated = nullptr;
    MakeReadyRevision(FirstGenerated);
    TestTrue(TEXT("test actor owns a ready transient Generated Preview"),
        Actor && Actor->GetPreviewReadiness().IsUsable());
    TestTrue(TEXT("an actor that never streamed starts idle"),
        Actor && Actor->GetLinkSessionState() == EMtoULinkSessionState::Idle);

    // Earlier automation worlds are only pending destruction at this point;
    // collect them so global actor discovery sees exactly this test's actor.
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    // The v9 workflows negotiate without a linkage pairing.
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const FReferenceSkeleton* TestSkeleton = Driver ? &Driver->GetRefSkeleton() : nullptr;
    TestTrue(TEXT("test mesh has at least one bone"), TestSkeleton && TestSkeleton->GetNum() >= 1);
    const TArray<uint8> ModelInit = Packet(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"model\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[\"Accepted\"]}"),
        *ReferenceSkeletonBonesJson(*TestSkeleton)));

    auto NegotiateModelReady = [&](FSocket* Client) -> FString
    {
        if (!Client)
        {
            return FString();
        }
        TestTrue(TEXT("model init is sent"),
            SendBytes(*Client, ModelInit.GetData(), ModelInit.Num()));
        TArray<uint8> Payload;
        if (!ReceivePacket(*Client, Payload, [&]() { Source->Update(); }))
        {
            return FString();
        }
        return FromUtf8(Payload);
    };

    FSocket* Primary = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("model client connects"), Primary);
    TestTrue(TEXT("ready Model revision negotiates a streaming session"),
        NegotiateModelReady(Primary).Contains(TEXT("\"type\":\"ready\"")));
    TestTrue(TEXT("connected actor reports the live session"),
        Actor && Actor->GetConnectionState() == EMtoUConnectionState::Connected
            && Actor->GetLinkSessionState() == EMtoULinkSessionState::Streaming);

    // ADR-0002 boundary: a relevant reimport of a Preview input ends the
    // active session without implicitly generating a new Preview.
    TestNotNull(TEXT("test Generated Preview exists for the reimport"), FirstGenerated);
    Actor->NotifySourceAssetChanged(Binding->PreviewStaticMesh, TEXT("test reimport"));
    TestTrue(TEXT("reimport ends the negotiated session on the wire"),
        Primary && WaitForClose(*Primary));
    const bool bReturnedToListening = PollUntil([&]()
    {
        Source->Update();
        return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("SUBJECT_CHANGED")))
            && !Source->GetTimeControlView().bConnected;
    });
    TestTrue(TEXT("source returns to listening after the boundary termination"), bReturnedToListening);
    TestTrue(TEXT("terminated actor shows the true disconnected state"),
        Actor && Actor->GetConnectionState() == EMtoUConnectionState::Error
            && Actor->GetConnectionDetail().Contains(TEXT("RESTART_TIMEOUT"))
            && Actor->GetLinkSessionState() == EMtoULinkSessionState::Ended);
    const FMtoUPreviewReadiness AfterReimport = Actor->GetPreviewReadiness();
    TestTrue(TEXT("reimport invalidates the previous revision without a new Preview"),
        AfterReimport.State == EMtoUPreviewState::Dirty
        && AfterReimport.GeneratedPreview == nullptr
        && !AfterReimport.IsUsable());

    // A new connection must negotiate against the new revision; the older
    // Character snapshot can never resume streaming into it.
    FSocket* StaleRevisionClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("stale-revision client connects"), StaleRevisionClient);
    TestTrue(TEXT("a new connection on the dirty revision refuses the old snapshot"),
        NegotiateModelReady(StaleRevisionClient).Contains(TEXT("PREVIEW_NOT_READY")));
    TestTrue(TEXT("refused stale revision closes immediately"),
        StaleRevisionClient && WaitForClose(*StaleRevisionClient));
    DestroySocket(*SocketSubsystem, StaleRevisionClient);

    // Binding actor deletion is the same terminal boundary.
    USkeletalMesh* SecondGenerated = nullptr;
    MakeReadyRevision(SecondGenerated);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("an explicit refresh prepares the new revision"),
        Actor && Actor->GetPreviewReadiness().IsUsable());
    FSocket* Second = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("second model client connects"), Second);
    TestTrue(TEXT("refreshed revision negotiates ready again"),
        NegotiateModelReady(Second).Contains(TEXT("\"type\":\"ready\"")));
    TestTrue(TEXT("a new session replaces the ended one"),
        Actor && Actor->GetLinkSessionState() == EMtoULinkSessionState::Streaming);
    const FLiveLinkSubjectKey SubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));
    Actor->Destroy();
    TestTrue(TEXT("actor destruction ends the live session on the wire"),
        Second && WaitForClose(*Second));
    const bool bDestroyedCleanup = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        FLiveLinkSubjectFrameData StaleFrame;
        return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("SUBJECT_CHANGED")))
            && !LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), StaleFrame);
    });
    TestTrue(TEXT("actor destruction leaves no active subject"), bDestroyedCleanup);
    DestroySocket(*SocketSubsystem, Second);

    // Late duplicate requests stay idempotent and never affect a later host.
    MtoURequestStreamingSessionEnd(*Actor);
    MtoURequestStreamingSessionEnd(*Actor);
    FSocket* AfterDestroyClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("post-destruction client connects"), AfterDestroyClient);
    // A destroyed target is refused before any pose work starts. The v10
    // handshake refuses an unpaired or unresolvable object before it looks for
    // a placed actor, so the diagnostic is one of those codes rather than the
    // v9 NO_BINDING_ACTOR alone.
    const FString DeletedReply = NegotiateModelReady(AfterDestroyClient);
    TestTrue(TEXT("a deleted Binding actor leaves no streaming target"),
        DeletedReply.Contains(TEXT("NO_BINDING_ACTOR"))
        || DeletedReply.Contains(TEXT("PAIRING_REQUIRED"))
        || DeletedReply.Contains(TEXT("TARGET_UNKNOWN")));
    DestroySocket(*SocketSubsystem, AfterDestroyClient);

    MtoUClearLinkageTarget(*Actor);
    MtoUSetActiveSource(PreviousSource);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPieTargetPolicyTest,
    "MtoULiveLink.Source.PieTargetPolicy",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPieTargetPolicyTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* EditorWorld = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), EditorWorld);
    if (EditorWorld && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(EditorWorld);
        EditorWorld->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* EditorActor = EditorWorld ? AddBoundActor(*EditorWorld) : nullptr;
    TestNotNull(TEXT("editor binding actor is created"), EditorActor);
    // The PIE duplicated world is the same actor a real Play would create.
    UWorld* PieWorld = UWorld::CreateWorld(EWorldType::PIE, false);
    TestNotNull(TEXT("PIE world is created"), PieWorld);
    AMtoULiveLinkActor* PieActor = PieWorld ? AddBoundActor(*PieWorld) : nullptr;
    TestNotNull(TEXT("PIE duplicate binding actor is created"), PieActor);

    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    USkeletalMesh* Driver = EditorActor
        ? EditorActor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
        : nullptr;
    const FReferenceSkeleton* TestSkeleton = Driver ? &Driver->GetRefSkeleton() : nullptr;
    TestTrue(TEXT("test mesh has at least one bone"), TestSkeleton && TestSkeleton->GetNum() >= 1);
    const TArray<uint8> Init = Packet(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
        *ReferenceSkeletonBonesJson(*TestSkeleton)));

    // PIE is not supported: its duplicated Binding actor must not be treated
    // as an additional editor target.
    FSocket* Client = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("PIE-era client connects"), Client);
    TestTrue(TEXT("init is sent"), Client && SendBytes(*Client, Init.GetData(), Init.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("PIE-era validation client receives a reply"),
        Client && ReceivePacket(*Client, Payload, [&]() { Source->Update(); }));
    const FString PieReply = FromUtf8(Payload);
    TestFalse(TEXT("a duplicated PIE world never produces a multiple-Binding failure"),
        PieReply.Contains(TEXT("MULTIPLE_BINDING_ACTORS")));
    TestTrue(TEXT("the editor Binding actor alone negotiates ready during PIE"),
        PieReply.Contains(TEXT("\"type\":\"ready\"")));
    TestTrue(TEXT("the editor actor is the connected target"),
        EditorActor && EditorActor->GetConnectionState() == EMtoUConnectionState::Connected
        && PieActor && PieActor->GetConnectionState() == EMtoUConnectionState::Disconnected);
    DestroySocket(*SocketSubsystem, Client);
    TestTrue(TEXT("source returns to listening after the PIE-era session"),
        PollUntil([&]()
        {
            Source->Update();
            return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("SUBJECT_CHANGED")));
        }));

    // Discovery still fails closed for a genuine second editor target.
    AMtoULiveLinkActor* ExtraEditorActor = EditorWorld ? AddBoundActor(*EditorWorld) : nullptr;
    TestNotNull(TEXT("second editor binding actor is created"), ExtraEditorActor);
    FSocket* DuplicateClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("duplicate-target client connects"), DuplicateClient);
    TestTrue(TEXT("duplicate init is sent"), DuplicateClient
        && SendBytes(*DuplicateClient, Init.GetData(), Init.Num()));
    Payload.Reset();
    TestTrue(TEXT("duplicate-target client receives a reply"),
        DuplicateClient && ReceivePacket(
            *DuplicateClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("two editor-world actors still fail as multiple Binding actors"),
        FromUtf8(Payload).Contains(TEXT("MULTIPLE_BINDING_ACTORS")));
    DestroySocket(*SocketSubsystem, DuplicateClient);

    if (ExtraEditorActor)
    {
        ExtraEditorActor->Destroy();
    }
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    if (PieWorld)
    {
        PieWorld->DestroyWorld(false);
    }
    if (EditorWorld)
    {
        EditorWorld->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(EditorWorld);
        }
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUWorldUnloadTerminationTest,
    "MtoULiveLink.Source.WorldUnloadTermination",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUWorldUnloadTerminationTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    UMtoULiveLinkBinding* Binding = Actor ? Actor->GetBinding() : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    TestNotNull(TEXT("actor exposes its Binding"), Binding);
    USkeletalMesh* Driver = Actor
        ? Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
        : nullptr;
    TestNotNull(TEXT("binding supplies the Driver Skeletal Mesh"), Driver);
    if (Binding)
    {
        Binding->PreviewStaticMesh = NewObject<UStaticMesh>(GetTransientPackage());
    }

    auto MakeReadyRevision = [&](USkeletalMesh*& OutGenerated)
    {
        OutGenerated = Driver ? DuplicateObject<USkeletalMesh>(Driver, Actor) : nullptr;
        if (OutGenerated)
        {
            OutGenerated->ClearFlags(RF_Public | RF_Standalone);
            OutGenerated->SetFlags(RF_Transient);
            OutGenerated->SetSkeleton(Driver->GetSkeleton());
            OutGenerated->SetRefSkeleton(Driver->GetRefSkeleton());
            AddUniformMorph(*OutGenerated, FName(TEXT("Accepted")), FVector3f(1.0f, 0.0f, 0.0f));
            FMtoUPreviewReadinessTestAccess::Begin(*Actor);
            FMtoUPreviewReadinessTestAccess::Commit(
                *Actor, OutGenerated, false, TEXT("test preview"));
        }
    };
    USkeletalMesh* FirstGenerated = nullptr;
    MakeReadyRevision(FirstGenerated);
    TestTrue(TEXT("test actor owns a ready transient Generated Preview"),
        Actor && Actor->GetPreviewReadiness().IsUsable());

    // Earlier automation worlds are only pending destruction at this point;
    // collect them so global actor discovery sees exactly this test's actor.
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    // The v9 workflows negotiate without a linkage pairing.
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const FReferenceSkeleton* TestSkeleton = Driver ? &Driver->GetRefSkeleton() : nullptr;
    TestTrue(TEXT("test mesh has at least one bone"), TestSkeleton && TestSkeleton->GetNum() >= 1);
    const TArray<uint8> ModelInit = Packet(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"model\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[\"Accepted\"]}"),
        *ReferenceSkeletonBonesJson(*TestSkeleton)));

    auto NegotiateModelReady = [&](FSocket* Client) -> FString
    {
        if (!Client)
        {
            return FString();
        }
        TestTrue(TEXT("model init is sent"),
            SendBytes(*Client, ModelInit.GetData(), ModelInit.Num()));
        TArray<uint8> Payload;
        if (!ReceivePacket(*Client, Payload, [&]() { Source->Update(); }))
        {
            return FString();
        }
        return FromUtf8(Payload);
    };

    FSocket* Primary = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("model client connects"), Primary);
    TestTrue(TEXT("ready Model revision negotiates a streaming session"),
        NegotiateModelReady(Primary).Contains(TEXT("\"type\":\"ready\"")));
    TestTrue(TEXT("connected actor reports the live session"),
        Actor && Actor->GetConnectionState() == EMtoUConnectionState::Connected);

    // One streamed reference-pose frame proves the session owns a live
    // Live Link subject, not merely a negotiated socket.
    const int32 BoneCount = TestSkeleton ? TestSkeleton->GetNum() : 0;
    FString Transforms;
    for (int32 Index = 0; Index < BoneCount; ++Index)
    {
        Transforms += (Index > 0 ? TEXT(",") : TEXT(""));
        Transforms += TransformJson(TestSkeleton->GetRefBonePose()[Index]);
    }
    const TArray<uint8> RefPoseFrame = Packet(FString::Printf(
        TEXT("{\"type\":\"frame\",\"transforms\":[%s],\"curves\":[0]}"), *Transforms));
    const FLiveLinkSubjectKey SubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));
    TestTrue(TEXT("live frame is sent"),
        Primary && SendBytes(*Primary, RefPoseFrame.GetData(), RefPoseFrame.Num()));
    const bool bSubjectLive = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        FLiveLinkSubjectFrameData LiveFrame;
        if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), LiveFrame))
        {
            return false;
        }
        const FLiveLinkAnimationFrameData* Animation =
            LiveFrame.FrameData.Cast<FLiveLinkAnimationFrameData>();
        return Animation && Animation->Transforms.Num() == BoneCount;
    });
    TestTrue(TEXT("the active session publishes its Live Link subject"), bSubjectLive);

    // Distinguishes a real peer close from a would-block read: a graceful
    // close signals readable and then reports zero bytes.
    auto IsSocketClosed = [](FSocket* Client) -> bool
    {
        return Client && WaitForClose(*Client);
    };

    FLiveLinkSubjectFrameData KeptFrame;
    // An unrelated editor world cleanup must never end the active session.
    UWorld* UnrelatedWorld = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("unrelated editor world is created"), UnrelatedWorld);
    UnrelatedWorld->DestroyWorld(false);
    TestTrue(TEXT("an unrelated editor world cleanup keeps the live session"),
        !IsSocketClosed(Primary));
    TestTrue(TEXT("the unrelated cleanup leaves the subject in place"),
        LiveLinkClient.EvaluateFrameFromSource_AnyThread(
            SubjectKey, ULiveLinkAnimationRole::StaticClass(), KeptFrame));

    // The real unload boundary: destroying the Editor world that owns the
    // Binding Actor routes through FWorldDelegates::OnWorldCleanup into the
    // shared idempotent termination boundary. Actor::Destroyed() never runs
    // on the DestroyWorld/CleanupWorld path.
    World->DestroyWorld(false);
    TestTrue(TEXT("the world unload ends the live session on the wire"),
        IsSocketClosed(Primary));
    const bool bUnloadCleanup = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        FLiveLinkSubjectFrameData StaleFrame;
        return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("SUBJECT_CHANGED")))
            && !LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), StaleFrame);
    });
    TestTrue(TEXT("the world unload leaves no active subject"), bUnloadCleanup);
    TestTrue(TEXT("the unloaded actor shows the true disconnected state"),
        Actor && Actor->GetConnectionState() == EMtoUConnectionState::Error
            && Actor->GetConnectionDetail().Contains(TEXT("SUBJECT_CHANGED")));

    // Late duplicate termination requests stay idempotent, and once the
    // editor reaps the unloaded world the stale actor leaves no target.
    MtoURequestStreamingSessionEnd(*Actor);
    MtoURequestStreamingSessionEnd(*Actor);
    if (GEngine)
    {
        GEngine->DestroyWorldContext(World);
    }
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    FSocket* AfterUnloadClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("post-unload client connects"), AfterUnloadClient);
    // Same v10 refusal order as the deleted-actor case: an unresolvable or
    // unpaired object is refused before actor discovery.
    const FString UnloadedReply = NegotiateModelReady(AfterUnloadClient);
    TestTrue(TEXT("an unloaded world leaves no stale streaming target"),
        UnloadedReply.Contains(TEXT("NO_BINDING_ACTOR"))
        || UnloadedReply.Contains(TEXT("PAIRING_REQUIRED"))
        || UnloadedReply.Contains(TEXT("TARGET_UNKNOWN")));
    DestroySocket(*SocketSubsystem, AfterUnloadClient);

    MtoUClearLinkageTarget(*Actor);
    MtoUSetActiveSource(PreviousSource);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    return true;
}

namespace
{
/**
 * A transient actor-owned Skeletal Mesh that shares the shared test mesh's
 * Skeleton and reference pose, so it is a compatible character part until the
 * test deliberately changes one of those.
 */
USkeletalMesh* MakeCharacterPartMesh(USkeletalMesh* Template, AActor& Owner)
{
    USkeletalMesh* Mesh = Template
        ? DuplicateObject<USkeletalMesh>(Template, &Owner)
        : nullptr;
    if (Mesh)
    {
        Mesh->ClearFlags(RF_Public | RF_Standalone);
        Mesh->SetFlags(RF_Transient);
        Mesh->SetSkeleton(Template->GetSkeleton());
        Mesh->SetRefSkeleton(Template->GetRefSkeleton());
    }
    return Mesh;
}

/** Adds one enabled part entry with a stable identity to a test Binding. */
void AddCharacterPart(
    UMtoULiveLinkBinding& Binding,
    const FString& Name,
    USkeletalMesh* Mesh,
    const bool bEnabled = true)
{
    FMtoUCharacterPart& Part = Binding.AdditionalParts.AddDefaulted_GetRef();
    Part.PartId = FGuid::NewGuid();
    Part.PartName = Name;
    Part.SkeletalMesh = Mesh;
    Part.bEnabled = bEnabled;
}
}

namespace
{
/**
 * Runs one editor transaction that edits one Binding property through the same
 * entries the asset editor uses: the transaction records the object, the
 * mutation happens inside it, and the resulting property change reaches the
 * Binding. Undo and Redo then run the real PostEditUndo path.
 */
template <typename Mutate>
void RunBindingEditTransaction(
    UMtoULiveLinkBinding& Binding, FProperty& ChangedProperty, Mutate&& Change)
{
    GEditor->BeginTransaction(FText::FromString(TEXT("Edit MtoU character parts")));
    Binding.Modify();
    Change();
    FPropertyChangedEvent Event(&ChangedProperty, EPropertyChangeType::ValueSet);
    Binding.PostEditChangeProperty(Event);
    GEditor->EndTransaction();
}

/**
 * Discards the edit history a transaction test created. A transaction records
 * the level it edited, and its buffer would otherwise keep that level's actors
 * discoverable for the socket fixtures that run next.
 */
void ResetMtoUEditHistory()
{
    if (GEditor && GEditor->Trans)
    {
        GEditor->Trans->Reset(FText::FromString(TEXT("MtoU character part acceptance")));
    }
}

/** The part meshes the actor currently displays, in canonical component order. */
TArray<USkeletalMesh*> CharacterPartMeshes(const AMtoULiveLinkActor& Actor)
{
    TArray<USkeletalMesh*> Meshes;
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Component :
            Actor.GetCharacterPartComponents())
    {
        Meshes.Add(Component ? Component->PartMesh.Get() : nullptr);
    }
    return Meshes;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterPartsWorkflowTest,
    "MtoULiveLink.Workflow.CharacterParts",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCharacterPartsWorkflowTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor || !Actor->GetBinding())
    {
        return false;
    }

    // Body (Primary) and Head (Additional Part) are separate meshes of one
    // character: they share the Skeleton and reference pose, while the Head
    // owns one Morph the Body does not have and repeats one that it does.
    UMtoULiveLinkBinding* Binding = Actor->GetBinding();
    USkeletalMesh* Primary = MakeCharacterPartMesh(Binding->SkeletalMesh, *Actor);
    USkeletalMesh* Head = MakeCharacterPartMesh(Binding->SkeletalMesh, *Actor);
    TestTrue(TEXT("test characters own their meshes"), Primary && Head);
    if (!Primary || !Head)
    {
        return false;
    }
    TestTrue(TEXT("the Primary Driver owns a shared Morph"),
        AddUniformMorph(*Primary, FName(TEXT("Shared")), FVector3f(1.0f, 0.0f, 0.0f)));
    TestTrue(TEXT("the Head owns a Head-only Morph and repeats the shared Morph"),
        AddUniformMorph(*Head, FName(TEXT("HeadOnly")), FVector3f(0.0f, 1.0f, 0.0f))
        && AddUniformMorph(*Head, FName(TEXT("Shared")), FVector3f(1.0f, 0.0f, 0.0f)));
    // A reproducible split export: only the part skins ClothTip; the old Primary
    // has no such branch. The extra exported branch has no positive influence.
    USkeleton* SharedSkeleton = DuplicateObject<USkeleton>(Primary->GetSkeleton(), Actor);
    Primary->SetSkeleton(SharedSkeleton);
    Head->SetSkeleton(SharedSkeleton);
    FReferenceSkeleton PartSkeleton;
    {
        FReferenceSkeletonModifier Modifier(PartSkeleton, nullptr);
        Modifier.Add(Primary->GetRefSkeleton().GetRefBoneInfo()[0], Primary->GetRefSkeleton().GetRefBonePose()[0]);
        Modifier.Add(FMeshBoneInfo(TEXT("ClothTip"), TEXT("ClothTip"), 0), Primary->GetRefSkeleton().GetRefBonePose()[1]);
        Modifier.Add(FMeshBoneInfo(TEXT("UnusedExport"), TEXT("UnusedExport"), 0), FTransform::Identity);
    }
    Head->SetRefSkeleton(PartSkeleton);
    Head->CalculateInvRefMatrices();
    SharedSkeleton->MergeAllBonesToBoneTree(Head);
    FReferenceSkeleton MayaSkeleton = Primary->GetRefSkeleton();
    {
        FReferenceSkeletonModifier Modifier(MayaSkeleton, nullptr);
        Modifier.Add(FMeshBoneInfo(TEXT("UnusedMaya"), TEXT("UnusedMaya"), 0), FTransform::Identity);
        Modifier.Add(FMeshBoneInfo(TEXT("ClothTip"), TEXT("ClothTip"), 0), PartSkeleton.GetRefBonePose()[1]);
    }
    Binding->SkeletalMesh = Primary;
    Actor->NotifyBindingInputsChanged();
    AddCharacterPart(*Binding, TEXT("Head"), Head);
    Actor->NotifyCharacterPartsChanged();

    USkeletalMeshComponent* SkeletalMeshComponent = Actor->GetSkeletalMeshComponent();
    const TArray<TObjectPtr<UMtoUCharacterPartComponent>>& PartComponents =
        Actor->GetCharacterPartComponents();
    TestTrue(TEXT("the enabled part owns one display component"),
        PartComponents.Num() == 1 && PartComponents[0] && PartComponents[0]->PartMesh == Head);
    TestTrue(TEXT("the composed character reports no part diagnostics"),
        Actor->GetCharacterPartDiagnostics().IsEmpty()
        && Actor->GetCharacterPartSummary().Contains(TEXT("Head")));
    TestTrue(TEXT("Animation display shows the Primary and the part together"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == Primary
        && PartComponents[0]->GetSkeletalMeshAsset() == Head);
    // The part is a Live Link display of the actor's one subject; it evaluates
    // only once a session negotiated the actor.
    TestTrue(TEXT("the part is a Live Link display of the character"),
        Cast<ULiveLinkInstance>(PartComponents[0]->GetAnimInstance()) != nullptr
        && PartComponents[0]->GetUpdateAnimationInEditor()
        && PartComponents[0]->GetDisablePostProcessBlueprint());
    TestFalse(TEXT("an unconnected part evaluates no subject"),
        Cast<ULiveLinkInstance>(PartComponents[0]->GetAnimInstance())
        && Cast<ULiveLinkInstance>(PartComponents[0]->GetAnimInstance())->GetEnableLiveLinkEvaluation());

    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    // The v9 workflows negotiate without a linkage pairing.
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));
    const FLiveLinkSubjectKey SubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));

    FSocket* Client = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("character part client connects"), Client);
    const FString Bones = ReferenceSkeletonBonesJson(MayaSkeleton);
    const FString Init = FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":11," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[\"HeadOnly\",\"Shared\",\"Missing\"]}"),
        *Bones);
    const TArray<uint8> InitPacket = Packet(Init);
    TestTrue(TEXT("character part init is sent"), Client
        && SendBytes(*Client, InitPacket.GetData(), InitPacket.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("composed character negotiates ready"), Client && ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    const FString Reply = FromUtf8(Payload);
    TestTrue(TEXT("the accepted library is the composed Primary and part Morph set"),
        Reply.Contains(TEXT("\"type\":\"ready\""))
        && Reply.Contains(TEXT("\"target_morph_count\":2"))
        && Reply.Contains(TEXT("\"accepted_morph_count\":2")));
    TestTrue(TEXT("a Head-only Morph is not reported as missing in Unreal"),
        Reply.Contains(TEXT("\"missing_in_unreal\":[\"Missing\"]")));
    TestTrue(TEXT("the part evaluates the one character subject"), PollUntil([&]()
    {
        Source->Update();
        const TArray<TObjectPtr<UMtoUCharacterPartComponent>>& Parts = Actor->GetCharacterPartComponents();
        ULiveLinkInstance* Instance = Parts.Num() == 1 && Parts[0]
            ? Cast<ULiveLinkInstance>(Parts[0]->GetAnimInstance()) : nullptr;
        return Instance && Instance->GetEnableLiveLinkEvaluation();
    }, 5.0));

    // A frame carries one value per manifest name, in manifest order; only the
    // accepted names are published to the subject.
    const TArray<uint8> Frame = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[5,0,0,0,0,0,1,1,1,1],[1,0,0,0,0,0,1,1,1,1],[999,0,0,0,0,0,1,1,1,1],[0,8,0,0,0,0,1,1,1,1]],\"curves\":[0.25,0.5,0.0]}"));
    TestTrue(TEXT("composed character frame is sent"), Client
        && SendBytes(*Client, Frame.GetData(), Frame.Num()));

    const FReferenceSkeleton& Skeleton = Primary->GetRefSkeleton();
    const FName RootBoneName = Skeleton.GetBoneName(0);
    const FName ChildBoneName = Skeleton.GetNum() > 1
        ? Skeleton.GetBoneName(1)
        : RootBoneName;
    const bool bPartFollowsTheStreamedPose = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        World->Tick(LEVELTICK_All, 1.0f / 60.0f);
        USkeletalMeshComponent* Part = PartComponents[0];
        if (!Part || !Part->IsRegistered())
        {
            return false;
        }
        // The transient test world tick does not drive skeletal animation; the
        // explicit component animation tick is the per-frame editor path that
        // evaluates the part's own Live Link instance into bone transforms.
        Part->TickAnimation(1.0f / 60.0f, false);
        Part->RefreshBoneTransforms();
        SkeletalMeshComponent->TickAnimation(1.0f / 60.0f, false);
        SkeletalMeshComponent->RefreshBoneTransforms();
        const FVector PartRoot =
            Part->GetBoneTransform(RootBoneName, RTS_World).GetLocation();
        const FVector PrimaryRoot =
            SkeletalMeshComponent->GetBoneTransform(RootBoneName, RTS_World).GetLocation();
        const FVector PartChild =
            Part->GetBoneTransform(FName(TEXT("ClothTip")), RTS_World).GetLocation();
        const FVector PrimaryChild =
            SkeletalMeshComponent->GetBoneTransform(ChildBoneName, RTS_World).GetLocation();
        return PartRoot.Equals(FVector(5, 0, 0), 0.1) && PartRoot.Equals(PrimaryRoot, 0.1)
            && PartChild.Equals(FVector(5, 8, 0), 0.1) && !PartChild.Equals(PrimaryChild, 0.1);
    });
    TestTrue(TEXT("part-only ClothTip moves independently while the common root agrees"), bPartFollowsTheStreamedPose);

    // The transient test world tick does not drive skeletal animation, so each
    // component is animated explicitly. Live Link curves are the observable
    // Morph value a mesh drives its Morph Targets from, so a part must reach
    // the same accepted value through its own evaluation of the subject.
    auto PumpCharacter = [&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        World->Tick(LEVELTICK_All, 1.0f / 60.0f);
        for (USkeletalMeshComponent* Component : { SkeletalMeshComponent,
                 static_cast<USkeletalMeshComponent*>(PartComponents.IsEmpty()
                     ? nullptr : PartComponents[0].Get()) })
        {
            if (Component && Component->IsRegistered())
            {
                Component->TickAnimation(1.0f / 60.0f, false);
                Component->RefreshBoneTransforms();
            }
        }
    };
    int32 SkinVertexIndex = INDEX_NONE;
    float ClothWeight = 0;
    const auto& SkinLOD = Head->GetResourceForRendering()->LODRenderData[0];
    for (const auto& Section : SkinLOD.RenderSections)
    {
        for (uint32 Vertex = Section.BaseVertexIndex; Vertex < Section.BaseVertexIndex + Section.NumVertices; ++Vertex)
        {
            float Weight = 0;
            for (uint32 Influence = 0; Influence < SkinLOD.SkinWeightVertexBuffer.GetMaxBoneInfluences(); ++Influence)
            {
                const uint16 Value = SkinLOD.SkinWeightVertexBuffer.GetBoneWeight(Vertex, Influence);
                if (Value && Section.BoneMap[SkinLOD.SkinWeightVertexBuffer.GetBoneIndex(Vertex, Influence)] == 1)
                { Weight += float(Value) / 65535.0f; }
            }
            if (Weight > ClothWeight) { ClothWeight = Weight; SkinVertexIndex = Vertex; }
        }
    }
    TestTrue(TEXT("the fixture has a surface weighted to ClothTip"), SkinVertexIndex != INDEX_NONE);
    auto SkinVertex = [&]()
    {
        auto& LOD = Head->GetResourceForRendering()->LODRenderData[0];
        return USkinnedMeshComponent::GetSkinnedVertexPosition(
            PartComponents[0], FMath::Max(0, SkinVertexIndex), LOD, LOD.SkinWeightVertexBuffer);
    };
    const FVector3f LiveVertex = SkinVertex();
    float PartOnlyValue = 0.0f;
    const bool bPartOwnMorphApplied = PollUntil([&]()
    {
        PumpCharacter();
        USkeletalMeshComponent* Part = PartComponents.IsEmpty() ? nullptr : PartComponents[0];
        return Part
            && Part->GetCurveValue(FName(TEXT("HeadOnly")), 0.0f, PartOnlyValue)
            && FMath::IsNearlyEqual(PartOnlyValue, 0.25f);
    });
    TestTrue(TEXT("a part-only Morph reaches the part that owns it"), bPartOwnMorphApplied);
    float PartSharedValue = 0.0f;
    float PrimarySharedValue = 0.0f;
    const bool bSharedMorphApplied = PollUntil([&]()
    {
        PumpCharacter();
        USkeletalMeshComponent* Part = PartComponents.IsEmpty() ? nullptr : PartComponents[0];
        return Part
            && Part->GetCurveValue(FName(TEXT("Shared")), 0.0f, PartSharedValue)
            && FMath::IsNearlyEqual(PartSharedValue, 0.5f)
            && SkeletalMeshComponent->GetCurveValue(
                FName(TEXT("Shared")), 0.0f, PrimarySharedValue)
            && FMath::IsNearlyEqual(PrimarySharedValue, 0.5f);
    });
    TestTrue(TEXT("the same Morph value reaches every part that owns the name"),
        bSharedMorphApplied);
    float PrimaryPartOnlyValue = 0.0f;
    TestTrue(TEXT("a Morph the Primary does not own is not driven on it"),
        !SkeletalMeshComponent->FindMorphTarget(FName(TEXT("HeadOnly")))
        && (!SkeletalMeshComponent->GetCurveValue(
                FName(TEXT("HeadOnly")), 0.0f, PrimaryPartOnlyValue)
            || FMath::IsNearlyEqual(PrimaryPartOnlyValue, 0.25f)));

    FLiveLinkSubjectFrameData EvaluatedFrame;
    const FLiveLinkSkeletonStaticData* StaticData = nullptr;
    const bool bSubjectPublished = PollUntil([&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                SubjectKey, ULiveLinkAnimationRole::StaticClass(), EvaluatedFrame))
        {
            return false;
        }
        StaticData = EvaluatedFrame.StaticData.Cast<FLiveLinkSkeletonStaticData>();
        return StaticData != nullptr;
    });
    if (bSubjectPublished && StaticData
        && StaticData->PropertyNames != TArray<FName>({
            FName(TEXT("HeadOnly")), FName(TEXT("Shared"))}))
    {
        AddError(FString::Printf(TEXT("published curve set is '%s'"),
            *FString::JoinBy(StaticData->PropertyNames, TEXT(", "),
                [](const FName& Name) { return Name.ToString(); })));
    }
    TestTrue(TEXT("one subject carries the composed curve set"),
        bSubjectPublished
        && StaticData
        && StaticData->PropertyNames == TArray<FName>({
            FName(TEXT("HeadOnly")), FName(TEXT("Shared"))}));

    // Cached Playback publishes through the same subject, so a captured frame
    // and the return to live preview must drive every part as well.
    auto SendText = [&](const TCHAR* Text)
    {
        const TArray<uint8> Bytes = Packet(Text);
        return Client && SendBytes(*Client, Bytes.GetData(), Bytes.Num());
    };
    TestTrue(TEXT("cached playback entry, upload, and end are sent"),
        SendText(TEXT("{\"type\":\"cache_enter\"}"))
        && SendText(TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":11,\"fps\":30,\"start_frame\":1,\"end_frame\":1,\"frame_count\":1,\"payload_size\":512}"))
        && SendText(TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[7,0,0,0,0,0,1,1,1,1],[1,0,0,0,0,0,1,1,1,1],[999,0,0,0,0,0,1,1,1,1],[0,12,0,0,0,0,1,1,1,1]],\"curves\":[0.5,0.25,0.0]}"))
        && SendText(TEXT("{\"type\":\"cache_end\"}")));
    Payload.Reset();
    TestTrue(TEXT("cached upload reaches ready"), Client && ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("the cached outcome belongs to this upload"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_ready\""))
        && FromUtf8(Payload).Contains(TEXT("\"upload_id\":1")));
    TestTrue(TEXT("cached playback starts"), Source->StartActorCachedPlayback(*Actor));
    const bool bPartsFollowCachedPlayback = PollUntil([&]()
    {
        PumpCharacter();
        USkeletalMeshComponent* Part = PartComponents.IsEmpty() ? nullptr : PartComponents[0];
        const FVector CachedRoot(7.0, 0.0, 0.0);
        return Part
            && Part->GetBoneTransform(RootBoneName, RTS_World).GetLocation().Equals(CachedRoot, 0.1)
            && SkeletalMeshComponent->GetBoneTransform(RootBoneName, RTS_World)
                .GetLocation().Equals(CachedRoot, 0.1);
    });
    TestTrue(TEXT("a captured frame drives the Primary and its parts together"),
        bPartsFollowCachedPlayback);
    TestTrue(TEXT("cached ClothTip pose is consumed by the part"),
        PartComponents[0]->GetBoneTransform(FName(TEXT("ClothTip")), RTS_World).GetLocation().Equals(FVector(7, 12, 0), 0.1));
    TestTrue(TEXT("the part's skinned surface follows its independent bone in cached playback"),
        (SkinVertex() - LiveVertex).Equals(FVector3f(2, 4 * ClothWeight, 0), 0.1f));
    // Playback must finish before the session accepts a clear.
    FString PlaybackOutcome;
    const bool bPlaybackCompleted = PollUntil([&]()
    {
        PumpCharacter();
        uint8 Buffer[65536];
        int32 Read = 0;
        while (Client && Client->Recv(Buffer, sizeof(Buffer), Read) && Read > 0)
        {
            PlaybackOutcome.Append(FromUtf8(TArray<uint8>(Buffer, Read)));
        }
        return PlaybackOutcome.Contains(TEXT("\"type\":\"cache_complete\""));
    });
    TestTrue(TEXT("cached playback completes"), bPlaybackCompleted);
    TestTrue(TEXT("cached playback is cleared"), SendText(TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}")));
    Payload.Reset();
    TestTrue(TEXT("clear is acknowledged"), Client && ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("cleared outcome received"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_cleared\"")));
    const TArray<uint8> ResumedFrame = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[13,0,0,0,0,0,1,1,1,1],[1,0,0,0,0,0,1,1,1,1],[999,0,0,0,0,0,1,1,1,1],[0,16,0,0,0,0,1,1,1,1]],\"curves\":[0.25,0.5,0.0]}"));
    TestTrue(TEXT("resumed live frame is sent"), Client
        && SendBytes(*Client, ResumedFrame.GetData(), ResumedFrame.Num()));
    const bool bPartFollowsLivePreviewAgain = PollUntil([&]()
    {
        PumpCharacter();
        USkeletalMeshComponent* Part = PartComponents.IsEmpty() ? nullptr : PartComponents[0];
        return Part
            && Part->GetBoneTransform(RootBoneName, RTS_World)
                .GetLocation().Equals(FVector(13.0, 0.0, 0.0), 0.1);
    });
    TestTrue(TEXT("returning to live preview drives the part again"),
        bPartFollowsLivePreviewAgain);

    TestTrue(TEXT("resumed real-time ClothTip uses the same mapping"),
        PartComponents[0]->GetBoneTransform(FName(TEXT("ClothTip")), RTS_World).GetLocation().Equals(FVector(13, 16, 0), 0.1));

    DestroySocket(*SocketSubsystem, Client);
    TestTrue(TEXT("animation disconnect releases the subject"), WaitForStatus(Source, TEXT("Listening on")));
    USkeletalMesh* Generated = MakeTransientGeneratedPreview(Primary, *Actor);
    TestTrue(TEXT("Model test establishes garment readiness from Primary only"),
        FMtoUPreviewReadinessTestAccess::Begin(*Actor)
        && FMtoUPreviewReadinessTestAccess::Commit(*Actor, Generated, false, TEXT("test garment"), FString(), {0}));
    Client = ConnectGreetedLoopback(*SocketSubsystem, Port);
    const auto ModelInit = Packet(Init.Replace(TEXT("animation"), TEXT("model")));
    TestTrue(TEXT("extended character reconnects in Model workflow"), Client
        && SendBytes(*Client, ModelInit.GetData(), ModelInit.Num())
        && ReceivePacket(*Client, Payload, [&]() { Source->Update(); })
        && FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\"")));
    TestTrue(TEXT("model pose is sent"), Client && SendBytes(*Client, Frame.GetData(), Frame.Num()));
    TestTrue(TEXT("Model part-only bone animates beside the generated garment"), PollUntil([&]()
    {
        PumpCharacter();
        return Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && PartComponents[0]->GetBoneTransform(FName(TEXT("ClothTip")), RTS_World).GetLocation().Equals(FVector(5, 8, 0), 0.1)
            && SkeletalMeshComponent->GetBoneTransform(RootBoneName, RTS_World).GetLocation().Equals(FVector(5, 0, 0), 0.1);
    }));
    TestTrue(TEXT("Model keeps the Primary skeleton on its generated garment"),
        Generated->GetRefSkeleton().FindBoneIndex(TEXT("ClothTip")) == INDEX_NONE);

    // A part edit made through a real editor transaction must terminate the
    // running session before the new composition can be displayed, so frames
    // and cached commands negotiated for the previous composition cannot reach
    // the new component set.
    FProperty* PartsProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, AdditionalParts));
    TestNotNull(TEXT("the Additional Parts property is reflected"), PartsProperty);
    if (PartsProperty)
    {
        // A Binding asset is transactional; the shared socket fixture creates
        // its Binding in memory, so it adopts the same flag before an editor
        // transaction can record it.
        Binding->SetFlags(RF_Transactional);
        RunBindingEditTransaction(*Binding, *PartsProperty, [&]()
        {
            Binding->AdditionalParts[0].bEnabled = false;
        });
        TestTrue(TEXT("a transaction part edit ends the live session on the wire"),
            Client && WaitForClose(*Client));
        TestTrue(TEXT("the disabled part leaves the character display"),
            Actor->GetCharacterPartComponents().IsEmpty());
        GEditor->UndoTransaction();
        TestTrue(TEXT("undoing the part edit restores the part display"),
            Actor->GetCharacterPartComponents().Num() == 1
            && Actor->GetCharacterPartComponents()[0]->GetSkeletalMeshAsset() == Head);
        TestTrue(TEXT("the source returns to listening after the part edit"),
            WaitForStatus(Source, TEXT("Listening on")));
        // The transaction buffer records the edited level; discard it so the
        // next socket fixture still discovers exactly one placed actor.
        ResetMtoUEditHistory();
    }

    DestroySocket(*SocketSubsystem, Client);
    TestTrue(TEXT("source returns to listening after the composed disconnect"),
        WaitForStatus(Source, TEXT("Listening on")));
    MtoUClearLinkageTarget(*Actor);
    MtoUSetActiveSource(PreviousSource);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterPartSourceMappingTest,
    "MtoULiveLink.Workflow.CharacterPartSourceMapping",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCharacterPartSourceMappingTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        TestTrue(TEXT("Live Link client feature is available"), false);
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor || !Actor->GetBinding())
    {
        return false;
    }
    UMtoULiveLinkBinding* Binding = Actor->GetBinding();
    USkeletalMesh* Primary = MakeCharacterPartMesh(Binding->SkeletalMesh, *Actor);
    USkeletalMesh* Part = MakeCharacterPartMesh(Binding->SkeletalMesh, *Actor);
    TestTrue(TEXT("source-mapping fixtures are created"), Primary && Part);
    if (!Primary || !Part)
    {
        return false;
    }
    // The part skins one branch the Primary never had, so `Cloth1` is a
    // required target of the composed character rather than an extra branch.
    USkeleton* SharedSkeleton = DuplicateObject<USkeleton>(Primary->GetSkeleton(), Actor);
    Primary->SetSkeleton(SharedSkeleton);
    Part->SetSkeleton(SharedSkeleton);
    FReferenceSkeleton PartSkeleton;
    {
        FReferenceSkeletonModifier Modifier(PartSkeleton, nullptr);
        Modifier.Add(
            Primary->GetRefSkeleton().GetRefBoneInfo()[0],
            Primary->GetRefSkeleton().GetRefBonePose()[0]);
        Modifier.Add(
            FMeshBoneInfo(TEXT("Cloth1"), TEXT("Cloth1"), 0),
            Primary->GetRefSkeleton().GetRefBonePose()[1]);
    }
    Part->SetRefSkeleton(PartSkeleton);
    Part->CalculateInvRefMatrices();
    SharedSkeleton->MergeAllBonesToBoneTree(Part);
    Binding->SkeletalMesh = Primary;
    Actor->NotifyBindingInputsChanged();
    AddCharacterPart(*Binding, TEXT("Head"), Part);
    Actor->NotifyCharacterPartsChanged();
    const FMtoUCharacterComposition Composition = FMtoUCharacterComposition::Resolve(Binding);
    TestTrue(TEXT("the composed character requires the part-only branch"),
        Composition.IsUsable()
        && Composition.RequiredSkeleton.FindBoneIndex(TEXT("Cloth1")) != INDEX_NONE);
    if (!Composition.IsUsable())
    {
        return false;
    }
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const FReferenceSkeleton& PrimarySkeleton = Primary->GetRefSkeleton();
    const FTransform ClothBind = PartSkeleton.GetRefBonePose()[1];
    const FString PrimaryBones = ReferenceSkeletonBonesJson(PrimarySkeleton);
    // A split export carries the whole Primary branch, the duplicated `Cloth`
    // short name one import generated an `Cloth1` target from, and the exact
    // `Cloth1` itself. The rename candidate is captured first on purpose.
    const FString MayaBones = FString::Printf(
        TEXT("%s,[\"Cloth\",0,%s],[\"Cloth\",2,%s],[\"Cloth1\",0,%s]"),
        *PrimaryBones,
        *TransformJson(PrimarySkeleton.GetRefBonePose()[0]),
        *TransformJson(FTransform::Identity),
        *TransformJson(ClothBind));
    const FString Init = FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":21," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
        *MayaBones);

    FSocket* Client = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("source-mapping client connects"), Client);
    const TArray<uint8> InitPacket = Packet(Init);
    TestTrue(TEXT("source-mapping init is sent"),
        Client && SendBytes(*Client, InitPacket.GetData(), InitPacket.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("the composed character negotiates ready"), Client && ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    const FString ReadyReply = FromUtf8(Payload);
    TestTrue(TEXT("the exact source owns the target without an import rename"),
        ReadyReply.Contains(TEXT("\"type\":\"ready\""))
        && ReadyReply.Contains(TEXT("\"bone_name_remaps\":[]"))
        && !ReadyReply.Contains(TEXT("missing_in_unreal\":[\"")));
    if (!ReadyReply.Contains(TEXT("\"type\":\"ready\"")))
    {
        // Leave no session, source, or world behind: the tests that run after
        // this one share the same editor process.
        AddError(FString::Printf(TEXT("negotiation reply: %s"), *ReadyReply));
        DestroySocket(*SocketSubsystem, Client);
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        if (World)
        {
            World->DestroyWorld(false);
            if (GEngine)
            {
                GEngine->DestroyWorldContext(World);
            }
        }
        return false;
    }

    USkeletalMeshComponent* SkeletalMeshComponent = Actor->GetSkeletalMeshComponent();
    USkeletalMeshComponent* PartComponent = Actor->GetCharacterPartComponents().IsEmpty()
        ? nullptr
        : Actor->GetCharacterPartComponents()[0];
    TestNotNull(TEXT("the part owns one display component"), PartComponent);
    if (!PartComponent)
    {
        return false;
    }
    // The transient test world does not drive skeletal animation, so every
    // component is evaluated explicitly, exactly as the character parts
    // workflow fixture does.
    auto Pump = [&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        World->Tick(LEVELTICK_All, 1.0f / 60.0f);
        for (USkeletalMeshComponent* Component : { SkeletalMeshComponent, PartComponent })
        {
            if (Component && Component->IsRegistered())
            {
                Component->TickAnimation(1.0f / 60.0f, false);
                Component->RefreshBoneTransforms();
            }
        }
    };
    const FName RootBoneName = PrimarySkeleton.GetBoneName(0);
    const FString LiveFrame = FString::Printf(
        TEXT("{\"type\":\"frame\",\"transforms\":[[5,0,0,0,0,0,1,1,1,1],%s,[11,0,0,0,0,0,1,1,1,1],[12,0,0,0,0,0,1,1,1,1],[20,8,0,0,0,0,1,1,1,1]],\"curves\":[]}"),
        *TransformJson(PrimarySkeleton.GetRefBonePose()[1]));
    const TArray<uint8> Frame = Packet(LiveFrame);
    TestTrue(TEXT("source-mapping live frame is sent"),
        Client && SendBytes(*Client, Frame.GetData(), Frame.Num()));
    TestTrue(TEXT("the required branch follows the exact source, not the earlier rename candidate"),
        PollUntil([&]()
        {
            Pump();
            return PartComponent->GetBoneTransform(FName(TEXT("Cloth1")), RTS_World)
                    .GetLocation().Equals(FVector(25.0, 8.0, 0.0), 0.1)
                && SkeletalMeshComponent->GetBoneTransform(RootBoneName, RTS_World)
                    .GetLocation().Equals(FVector(5.0, 0.0, 0.0), 0.1);
        }));
    // The rename candidate is an unused branch, so its own animation must not
    // reach the displayed branch in any form.
    TestFalse(TEXT("the discarded rename candidate drives nothing"),
        PartComponent->GetBoneTransform(FName(TEXT("Cloth1")), RTS_World)
            .GetLocation().Equals(FVector(16.0, 0.0, 0.0), 0.1));

    // Cached Playback consumes the same frozen projection, so a captured frame
    // must drive the exact source as well.
    auto SendText = [&](const TCHAR* Text)
    {
        const TArray<uint8> Bytes = Packet(Text);
        return Client && SendBytes(*Client, Bytes.GetData(), Bytes.Num());
    };
    const FString CachedFrame = FString::Printf(
        TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[[7,0,0,0,0,0,1,1,1,1],%s,[13,0,0,0,0,0,1,1,1,1],[14,0,0,0,0,0,1,1,1,1],[30,8,0,0,0,0,1,1,1,1]],\"curves\":[]}"),
        *TransformJson(PrimarySkeleton.GetRefBonePose()[1]));
    TestTrue(TEXT("cached playback entry, upload, and end are sent"),
        SendText(TEXT("{\"type\":\"cache_enter\"}"))
        && SendText(TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":21,\"fps\":30,\"start_frame\":1,\"end_frame\":1,\"frame_count\":1,\"payload_size\":512}"))
        && SendText(*CachedFrame)
        && SendText(TEXT("{\"type\":\"cache_end\"}")));
    Payload.Reset();
    TestTrue(TEXT("cached upload reaches ready"), Client && ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("the cached outcome belongs to this upload"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_ready\"")));
    TestTrue(TEXT("cached playback starts"), Source->StartActorCachedPlayback(*Actor));
    TestTrue(TEXT("cached playback keeps the same source mapping"),
        PollUntil([&]()
        {
            Pump();
            return PartComponent->GetBoneTransform(FName(TEXT("Cloth1")), RTS_World)
                .GetLocation().Equals(FVector(37.0, 8.0, 0.0), 0.1);
        }));
    FString PlaybackOutcome;
    TestTrue(TEXT("cached playback completes"), PollUntil([&]()
    {
        Pump();
        uint8 Buffer[65536];
        int32 Read = 0;
        while (Client && Client->Recv(Buffer, sizeof(Buffer), Read) && Read > 0)
        {
            PlaybackOutcome.Append(FromUtf8(TArray<uint8>(Buffer, Read)));
        }
        return PlaybackOutcome.Contains(TEXT("\"type\":\"cache_complete\""));
    }));
    TestTrue(TEXT("cached playback is cleared"), SendText(TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}")));
    Payload.Reset();
    TestTrue(TEXT("clear is acknowledged"), Client && ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("cleared outcome received"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_cleared\"")));

    // A second Maya source with the same exact name under the same mapped
    // parent would make the required target answer to two animations, so the
    // connection must be refused instead of publishing one of them.
    DestroySocket(*SocketSubsystem, Client);
    TestTrue(TEXT("disconnect releases the subject"), WaitForStatus(Source, TEXT("Listening on")));
    Client = ConnectGreetedLoopback(*SocketSubsystem, Port);
    const FString AmbiguousInit = FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":22," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s,[\"Cloth\",0,%s],[\"Cloth1\",0,%s],[\"Cloth1\",0,%s]],\"curves\":[]}"),
        *PrimaryBones,
        *TransformJson(PrimarySkeleton.GetRefBonePose()[0]),
        *TransformJson(ClothBind),
        *TransformJson(ClothBind));
    const TArray<uint8> AmbiguousPacket = Packet(AmbiguousInit);
    Payload.Reset();
    TestTrue(TEXT("the ambiguous init is sent"),
        Client && SendBytes(*Client, AmbiguousPacket.GetData(), AmbiguousPacket.Num()));
    TestTrue(TEXT("a second source for one required target is refused"), Client && ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    const FString AmbiguousReply = FromUtf8(Payload);
    AddInfo(FString::Printf(TEXT("ambiguity reply: %s"), *AmbiguousReply));
    TestTrue(TEXT("the refusal names the target and its competing sources"),
        AmbiguousReply.Contains(TEXT("\"type\":\"error\""))
        && AmbiguousReply.Contains(TEXT("SKELETON_MISMATCH"))
        && AmbiguousReply.Contains(TEXT("Mapping ambiguities"))
        && AmbiguousReply.Contains(TEXT("'Cloth1' below"))
        && AmbiguousReply.Contains(TEXT("2 Maya bones")));
    DestroySocket(*SocketSubsystem, Client);
    TestTrue(TEXT("the refused connection returns the source to listening"),
        WaitForStatus(Source, TEXT("Listening on")));

    // Both Cloth and Cloth1 are now required. The two same-parent Maya Cloth
    // sources cannot split across them in capture order; no session may start.
    USkeletalMesh* ExactPart = MakeCharacterPartMesh(Part, *Actor);
    TestNotNull(TEXT("additional exact-name part is created"), ExactPart);
    if (ExactPart)
    {
        FReferenceSkeleton ExactPartSkeleton;
        {
            FReferenceSkeletonModifier Modifier(ExactPartSkeleton, nullptr);
            Modifier.Add(
                PrimarySkeleton.GetRefBoneInfo()[0],
                PrimarySkeleton.GetRefBonePose()[0]);
            Modifier.Add(
                FMeshBoneInfo(TEXT("Cloth"), TEXT("Cloth"), 0), ClothBind);
        }
        ExactPart->SetSkeleton(SharedSkeleton);
        ExactPart->SetRefSkeleton(ExactPartSkeleton);
        ExactPart->CalculateInvRefMatrices();
        SharedSkeleton->MergeAllBonesToBoneTree(ExactPart);
        AddCharacterPart(*Binding, TEXT("ExactCloth"), ExactPart);
        Actor->NotifyCharacterPartsChanged();
        const FMtoUCharacterComposition TwoPartComposition =
            FMtoUCharacterComposition::Resolve(Binding);
        TestTrue(TEXT("both exact and suffix branches are required by the character"),
            TwoPartComposition.IsUsable()
            && TwoPartComposition.RequiredSkeleton.FindBoneIndex(TEXT("Cloth")) != INDEX_NONE
            && TwoPartComposition.RequiredSkeleton.FindBoneIndex(TEXT("Cloth1")) != INDEX_NONE);
        Client = ConnectGreetedLoopback(*SocketSubsystem, Port);
        const FString TwoTargetInit = FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":23," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s,[\"Cloth\",0,%s],[\"Cloth\",0,%s]],\"curves\":[]}"),
            *PrimaryBones, *TransformJson(ClothBind), *TransformJson(ClothBind));
        const TArray<uint8> TwoTargetPacket = Packet(TwoTargetInit);
        TestTrue(TEXT("two-target init is sent"),
            Client && SendBytes(*Client, TwoTargetPacket.GetData(), TwoTargetPacket.Num()));
        Payload.Reset();
        TestTrue(TEXT("two-target handshake replies"), Client && ReceivePacket(
            *Client, Payload, [&]() { Source->Update(); }));
        const FString CollisionReply = FromUtf8(Payload);
        TestTrue(TEXT("public handshake rejects indistinguishable sources rather than publishing either motion"),
            CollisionReply.Contains(TEXT("\"type\":\"error\""))
            && CollisionReply.Contains(TEXT("SKELETON_MISMATCH"))
            && CollisionReply.Contains(TEXT("Mapping ambiguities"))
            && CollisionReply.Contains(TEXT("'Cloth' below"))
            && CollisionReply.Contains(TEXT("2 Maya bones")));
        DestroySocket(*SocketSubsystem, Client);
        TestTrue(TEXT("two-target refusal resumes listening"), WaitForStatus(Source, TEXT("Listening on")));
        Source->Update();
        LiveLinkClient.ForceTick();
        FLiveLinkSubjectFrameData RejectedFrame;
        TestFalse(TEXT("two-target refusal leaves no published subject"),
            LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                FLiveLinkSubjectKey(SourceGuid, FName(TEXT("MtoU_Character"))),
                ULiveLinkAnimationRole::StaticClass(), RejectedFrame));
    }

    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterPartRenameProjectionTest,
    "MtoULiveLink.Workflow.CharacterPartRenameProjection",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoUCharacterPartRenameProjectionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        TestTrue(TEXT("Live Link client feature is available"), false);
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor || !Actor->GetBinding())
    {
        return false;
    }
    UMtoULiveLinkBinding* Binding = Actor->GetBinding();
    USkeletalMesh* Primary = MakeCharacterPartMesh(Binding->SkeletalMesh, *Actor);
    USkeletalMesh* NarrowPart = MakeCharacterPartMesh(Binding->SkeletalMesh, *Actor);
    USkeletalMesh* BroadPart = MakeCharacterPartMesh(Binding->SkeletalMesh, *Actor);
    TestTrue(TEXT("rename-projection fixtures are created"), Primary && NarrowPart && BroadPart);
    if (!Primary || !NarrowPart || !BroadPart)
    {
        return false;
    }
    // Both parts skin a branch the Primary never had, so the composed character
    // requires `Cloth11` and `Cloth2`: names only an importer rename of the
    // duplicated Maya short names `Cloth1` and `Cloth` can reach.
    USkeleton* SharedSkeleton = DuplicateObject<USkeleton>(Primary->GetSkeleton(), Actor);
    Primary->SetSkeleton(SharedSkeleton);
    NarrowPart->SetSkeleton(SharedSkeleton);
    BroadPart->SetSkeleton(SharedSkeleton);
    const FReferenceSkeleton& PrimarySkeleton = Primary->GetRefSkeleton();
    const FName NarrowName(TEXT("Cloth11"));
    const FName BroadName(TEXT("Cloth2"));
    const FTransform BranchPose(FVector(0.0, 5.0, 0.0));
    const auto AddPartBranch = [&](USkeletalMesh& Part, FName BranchName)
    {
        FReferenceSkeleton PartSkeleton;
        {
            FReferenceSkeletonModifier Modifier(PartSkeleton, nullptr);
            Modifier.Add(
                PrimarySkeleton.GetRefBoneInfo()[0],
                PrimarySkeleton.GetRefBonePose()[0]);
            Modifier.Add(FMeshBoneInfo(BranchName, BranchName.ToString(), 0), BranchPose);
        }
        Part.SetRefSkeleton(PartSkeleton);
        Part.CalculateInvRefMatrices();
        SharedSkeleton->MergeAllBonesToBoneTree(&Part);
    };
    AddPartBranch(*NarrowPart, NarrowName);
    AddPartBranch(*BroadPart, BroadName);
    Binding->SkeletalMesh = Primary;
    Actor->NotifyBindingInputsChanged();
    AddCharacterPart(*Binding, TEXT("NarrowCoat"), NarrowPart);
    AddCharacterPart(*Binding, TEXT("BroadCoat"), BroadPart);
    Actor->NotifyCharacterPartsChanged();
    const FMtoUCharacterComposition Composition = FMtoUCharacterComposition::Resolve(Binding);
    TestTrue(TEXT("the composed character requires both renamed branches"),
        Composition.IsUsable()
        && Composition.RequiredSkeleton.FindBoneIndex(NarrowName) != INDEX_NONE
        && Composition.RequiredSkeleton.FindBoneIndex(BroadName) != INDEX_NONE);
    if (!Composition.IsUsable())
    {
        return false;
    }
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    USkeletalMeshComponent* NarrowComponent = nullptr;
    USkeletalMeshComponent* BroadComponent = nullptr;
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Component : Actor->GetCharacterPartComponents())
    {
        if (!Component)
        {
            continue;
        }
        if (Component->PartMesh == NarrowPart)
        {
            NarrowComponent = Component;
        }
        if (Component->PartMesh == BroadPart)
        {
            BroadComponent = Component;
        }
    }
    TestTrue(TEXT("both parts own a display component"), NarrowComponent && BroadComponent);
    if (!NarrowComponent || !BroadComponent)
    {
        return false;
    }

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    // Maya carries both short names twice: once on an unused spare branch that
    // only makes them duplicates, and once below the mapped root. The two body
    // siblings are captured in either order.
    const FString PrimaryBones = ReferenceSkeletonBonesJson(PrimarySkeleton);
    const auto InitText = [&](bool bNarrowFirst, int32 Revision)
    {
        return FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":%d," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s,[\"spare\",0,%s],[\"Cloth\",2,%s],[\"Cloth1\",2,%s],[\"%s\",0,%s],[\"%s\",0,%s]],\"curves\":[]}"),
            Revision,
            *PrimaryBones,
            *TransformJson(PrimarySkeleton.GetRefBonePose()[0]),
            *TransformJson(FTransform::Identity),
            *TransformJson(FTransform::Identity),
            bNarrowFirst ? TEXT("Cloth1") : TEXT("Cloth"),
            *TransformJson(FTransform::Identity),
            bNarrowFirst ? TEXT("Cloth") : TEXT("Cloth1"),
            *TransformJson(FTransform::Identity));
    };
    // Maya bone order: root, child, spare, Cloth(spare), Cloth1(spare), then the
    // two body siblings in capture order. Both branch bones are published with
    // an identity bind pose, so a frame's translation reaches the target's own
    // reference pose, five units below the root's offset.
    const auto TransformsJson = [&](bool bNarrowFirst, double BroadX, double NarrowX)
    {
        const FString Broad = TransformJson(FTransform(FVector(BroadX, 0.0, 0.0)));
        const FString Narrow = TransformJson(FTransform(FVector(NarrowX, 0.0, 0.0)));
        return FString::Printf(
            TEXT("[[5,0,0,0,0,0,1,1,1,1],%s,[0,0,0,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1],[0,0,0,0,0,0,1,1,1,1],%s,%s]"),
            *TransformJson(PrimarySkeleton.GetRefBonePose()[1]),
            bNarrowFirst ? *Narrow : *Broad,
            bNarrowFirst ? *Broad : *Narrow);
    };

    FSocket* Client = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("rename-projection client connects"), Client);
    if (!Client)
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        if (World)
        {
            World->DestroyWorld(false);
            if (GEngine)
            {
                GEngine->DestroyWorldContext(World);
            }
        }
        return false;
    }
    const auto CleanUp = [&](FSocket*& InOutClient)
    {
        DestroySocket(*SocketSubsystem, InOutClient);
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        if (World)
        {
            World->DestroyWorld(false);
            if (GEngine)
            {
                GEngine->DestroyWorldContext(World);
            }
        }
    };

    const TArray<uint8> InitBytes = Packet(InitText(false, 31));
    TestTrue(TEXT("rename-projection init is sent"),
        SendBytes(*Client, InitBytes.GetData(), InitBytes.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("the composed character negotiates ready"), ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    const FString ReadyReply = FromUtf8(Payload);
    AddInfo(TEXT("Rename-projection handshake: ") + ReadyReply);
    TestTrue(TEXT("both importer renames are negotiated in one session"),
        ReadyReply.Contains(TEXT("\"type\":\"ready\""))
        && ReadyReply.Contains(TEXT("Cloth -> Cloth2"))
        && ReadyReply.Contains(TEXT("Cloth1 -> Cloth11")));
    if (!ReadyReply.Contains(TEXT("\"type\":\"ready\"")))
    {
        AddError(FString::Printf(TEXT("negotiation reply: %s"), *ReadyReply));
        CleanUp(Client);
        return false;
    }

    auto Pump = [&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        World->Tick(LEVELTICK_All, 1.0f / 60.0f);
        for (USkeletalMeshComponent* Component : { NarrowComponent, BroadComponent })
        {
            if (Component && Component->IsRegistered())
            {
                Component->TickAnimation(1.0f / 60.0f, false);
                Component->RefreshBoneTransforms();
            }
        }
    };
    const auto BoneLocation = [](USkeletalMeshComponent& Component, FName Bone)
    {
        return Component.GetBoneTransform(Bone, RTS_World).GetLocation();
    };

    const FString LiveFrame = FString::Printf(
        TEXT("{\"type\":\"frame\",\"transforms\":%s,\"curves\":[]}"),
        *TransformsJson(false, 10.0, 20.0));
    const TArray<uint8> LiveBytes = Packet(LiveFrame);
    TestTrue(TEXT("rename-projection live frame is sent"),
        SendBytes(*Client, LiveBytes.GetData(), LiveBytes.Num()));
    TestTrue(TEXT("each renamed target follows its own Maya source"),
        PollUntil([&]()
        {
            Pump();
            return BoneLocation(*BroadComponent, BroadName).Equals(FVector(15.0, 5.0, 0.0), 0.1)
                && BoneLocation(*NarrowComponent, NarrowName).Equals(FVector(25.0, 5.0, 0.0), 0.1);
        }));

    // Cached Playback consumes the same frozen projection, so a captured frame
    // must drive the same sources.
    auto SendText = [&](const TCHAR* Text)
    {
        const TArray<uint8> Bytes = Packet(Text);
        return SendBytes(*Client, Bytes.GetData(), Bytes.Num());
    };
    const FString CachedFrame = FString::Printf(
        TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":%s,\"curves\":[]}"),
        *TransformsJson(false, 30.0, 40.0));
    TestTrue(TEXT("cached playback entry, upload, and end are sent"),
        SendText(TEXT("{\"type\":\"cache_enter\"}"))
        && SendText(TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":31,\"fps\":30,\"start_frame\":1,\"end_frame\":1,\"frame_count\":1,\"payload_size\":512}"))
        && SendText(*CachedFrame)
        && SendText(TEXT("{\"type\":\"cache_end\"}")));
    Payload.Reset();
    TestTrue(TEXT("cached upload reaches ready"), ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("the cached outcome belongs to this upload"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_ready\"")));
    TestTrue(TEXT("cached playback starts"), Source->StartActorCachedPlayback(*Actor));
    TestTrue(TEXT("cached playback keeps the same rename projection"),
        PollUntil([&]()
        {
            Pump();
            return BoneLocation(*BroadComponent, BroadName).Equals(FVector(35.0, 5.0, 0.0), 0.1)
                && BoneLocation(*NarrowComponent, NarrowName).Equals(FVector(45.0, 5.0, 0.0), 0.1);
        }));
    FString PlaybackOutcome;
    TestTrue(TEXT("cached playback completes"), PollUntil([&]()
    {
        Pump();
        uint8 Buffer[65536];
        int32 Read = 0;
        while (Client && Client->Recv(Buffer, sizeof(Buffer), Read) && Read > 0)
        {
            PlaybackOutcome.Append(FromUtf8(TArray<uint8>(Buffer, Read)));
        }
        return PlaybackOutcome.Contains(TEXT("\"type\":\"cache_complete\""));
    }));
    TestTrue(TEXT("cached playback is cleared"), SendText(TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}")));
    Payload.Reset();
    TestTrue(TEXT("clear is acknowledged"), ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("cleared outcome received"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_cleared\"")));

    // The same character reconnects with the two body siblings captured in the
    // opposite order: the accepted mapping must not change.
    DestroySocket(*SocketSubsystem, Client);
    TestTrue(TEXT("disconnect releases the subject"), WaitForStatus(Source, TEXT("Listening on")));
    Client = ConnectGreetedLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("reversed-order client connects"), Client);
    if (!Client)
    {
        CleanUp(Client);
        return false;
    }
    const TArray<uint8> ReversedInitBytes = Packet(InitText(true, 32));
    Payload.Reset();
    TestTrue(TEXT("the reversed-order init is sent"),
        SendBytes(*Client, ReversedInitBytes.GetData(), ReversedInitBytes.Num()));
    TestTrue(TEXT("the reversed-order handshake replies"), ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    const FString ReversedReply = FromUtf8(Payload);
    AddInfo(TEXT("Reversed-order handshake: ") + ReversedReply);
    TestTrue(TEXT("the reversed capture negotiates the same two renames"),
        ReversedReply.Contains(TEXT("\"type\":\"ready\""))
        && ReversedReply.Contains(TEXT("Cloth -> Cloth2"))
        && ReversedReply.Contains(TEXT("Cloth1 -> Cloth11")));
    const FString ReversedFrame = FString::Printf(
        TEXT("{\"type\":\"frame\",\"transforms\":%s,\"curves\":[]}"),
        *TransformsJson(true, 10.0, 20.0));
    const TArray<uint8> ReversedFrameBytes = Packet(ReversedFrame);
    TestTrue(TEXT("the reversed-order frame is sent"),
        SendBytes(*Client, ReversedFrameBytes.GetData(), ReversedFrameBytes.Num()));
    TestTrue(TEXT("reversing the capture keeps every renamed target on its own source"),
        PollUntil([&]()
        {
            Pump();
            return BoneLocation(*BroadComponent, BroadName).Equals(FVector(15.0, 5.0, 0.0), 0.1)
                && BoneLocation(*NarrowComponent, NarrowName).Equals(FVector(25.0, 5.0, 0.0), 0.1);
        }));

    CleanUp(Client);
    return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterPartLifecycleTest,
    "MtoULiveLink.Actor.CharacterPartLifecycle",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoUCharacterPartLifecycleTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndProbe Ends;
    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    TestNotNull(TEXT("preview world is created"), World);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>();
    TestTrue(TEXT("binding actor and binding are created"), Actor && Binding);
    if (!Actor || !Binding)
    {
        return false;
    }
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);

    USkeletalMesh* Primary = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    USkeletalMesh* Head = MakeCharacterPartMesh(Primary, *Actor);
    USkeletalMesh* Hair = MakeCharacterPartMesh(Primary, *Actor);
    USkeletalMesh* Replacement = MakeCharacterPartMesh(Primary, *Actor);
    TestTrue(TEXT("test meshes are created"), Primary && Head && Hair && Replacement);
    if (!Primary || !Head || !Hair || !Replacement)
    {
        return false;
    }
    AddUniformMorph(*Head, FName(TEXT("HeadOnly")), FVector3f(0.0f, 1.0f, 0.0f));
    Binding->SkeletalMesh = Primary;
    AddCharacterPart(*Binding, TEXT("Head"), Head);
    AddCharacterPart(*Binding, TEXT("Hair"), Hair, false);
    Actor->SetBinding(Binding);
    Actor->PostRegisterAllComponents();

    TestTrue(TEXT("only the enabled part receives a display component"),
        Actor->GetCharacterPartComponents().Num() == 1
        && Actor->GetCharacterPartComponents()[0]->PartMesh == Head);
    TestTrue(TEXT("the disabled part stays listed without a component"),
        Actor->GetCharacterPartSummary().Contains(TEXT("Hair (disabled)")));
    UMtoUCharacterPartComponent* FirstComponent = Actor->GetCharacterPartComponents()[0];

    // Display names and list position are pure presentation: neither a session
    // nor a display component may be rebuilt for them.
    const int32 EndsBeforeRename = Ends.Count();
    Binding->AdditionalParts[0].PartName = TEXT("HeadMesh");
    Binding->AdditionalParts.Swap(0, 1);
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("renaming and reordering a part keeps its display component"),
        Actor->GetCharacterPartComponents().Num() == 1
        && Actor->GetCharacterPartComponents()[0] == FirstComponent
        && FirstComponent->GetSkeletalMeshAsset() == Head);
    TestTrue(TEXT("renaming and reordering a part keeps the streaming session"),
        Ends.Count() == EndsBeforeRename);

    // Enabling the parked part and disabling the displayed one swaps the
    // component set, and the old session can no longer reach the new one.
    Binding->AdditionalParts[0].bEnabled = true;
    Binding->AdditionalParts[1].bEnabled = false;
    const int32 EndsBeforeSwap = Ends.Count();
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("enabling a part adds its component and drops the disabled one"),
        Actor->GetCharacterPartComponents().Num() == 1
        && Actor->GetCharacterPartComponents()[0]->PartMesh == Hair);
    TestTrue(TEXT("a composition change ends the streaming session"),
        Ends.Count() > EndsBeforeSwap && Ends.RequestedSince(EndsBeforeSwap, *Actor));
    TestTrue(TEXT("a replaced part is unregistered and left with no display"),
        !FirstComponent->IsRegistered()
        && FirstComponent->GetSkeletalMeshAsset() == nullptr);

    // Replacing a part's mesh must not carry the previous mesh's Morph values
    // into the new display component.
    FirstComponent = Actor->GetCharacterPartComponents()[0];
    FirstComponent->SetMorphTarget(FName(TEXT("HeadOnly")), 0.75f);
    Binding->AdditionalParts[0].SkeletalMesh = Replacement;
    Actor->NotifyCharacterPartsChanged();
    UMtoUCharacterPartComponent* ReplacedComponent = Actor->GetCharacterPartComponents()[0];
    TestTrue(TEXT("a replaced mesh gets a fresh display component"),
        ReplacedComponent
        && ReplacedComponent != FirstComponent
        && ReplacedComponent->GetSkeletalMeshAsset() == Replacement
        && FirstComponent->GetSkeletalMeshAsset() == nullptr);
    TestTrue(TEXT("the replaced part carries no stale Morph value"),
        ReplacedComponent->GetMorphTarget(FName(TEXT("HeadOnly"))) == 0.0f);

    // Removing the Primary Driver removes the whole character, parts included.
    Binding->SkeletalMesh = nullptr;
    Actor->NotifyBindingInputsChanged();
    TestTrue(TEXT("a Binding without a Primary Driver shows no part"),
        Actor->GetCharacterPartComponents().IsEmpty()
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == nullptr
        && Actor->GetCharacterPartDiagnostics().Contains(TEXT("Primary Driver")));
    Binding->SkeletalMesh = Primary;
    Actor->NotifyBindingInputsChanged();
    TestTrue(TEXT("restoring the Primary Driver restores the part display"),
        Actor->GetCharacterPartComponents().Num() == 1
        && Actor->GetCharacterPartComponents()[0]->GetSkeletalMeshAsset() == Replacement);

    // A duplicate or reloaded actor adopts its own components and never a
    // second copy of one part.
    AMtoULiveLinkActor* Clone = World->SpawnActor<AMtoULiveLinkActor>();
    TestNotNull(TEXT("duplicate test actor is spawned"), Clone);
    if (Clone)
    {
        Clone->SetBinding(Binding);
        Clone->PostDuplicate(false);
        Clone->PostLoad();
        Clone->PostRegisterAllComponents();
        TestTrue(TEXT("a duplicated actor owns exactly one component per enabled part"),
            Clone->GetCharacterPartComponents().Num() == 1
            && Clone->GetCharacterPartComponents()[0]->GetOuter() == Clone
            && Clone->GetCharacterPartComponents()[0]->GetSkeletalMeshAsset() == Replacement
            && Actor->GetCharacterPartComponents().Num() == 1);
    }

    // A component the enabled composition does not claim never survives a
    // resynchronization, so a stale or duplicated one cannot linger visibly.
    UMtoUCharacterPartComponent* Ghost = NewObject<UMtoUCharacterPartComponent>(Actor);
    Ghost->SetupAttachment(Actor->GetSkeletalMeshComponent());
    Ghost->RegisterComponent();
    Binding->AdditionalParts[0].bEnabled = false;
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("an unclaimed part component is destroyed on resynchronization"),
        Actor->GetCharacterPartComponents().IsEmpty() && !Ghost->IsRegistered()
        && Ghost->GetSkeletalMeshAsset() == nullptr);
    Binding->AdditionalParts[0].bEnabled = true;
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("re-enabling the part restores exactly one component"),
        Actor->GetCharacterPartComponents().Num() == 1);

    // A rebuilt part source can change its Skeleton, bones, Morph library, or
    // reference pose, so the negotiated composition is stale and the session
    // must end; the display component stays usable for the next connection.
    const int32 EndsBeforeRebuild = Ends.Count();
    Replacement->GetOnMeshChanged().Broadcast();
    TestTrue(TEXT("a part source rebuild ends the streaming session"),
        Ends.Count() > EndsBeforeRebuild && Ends.RequestedSince(EndsBeforeRebuild, *Actor));
    TestTrue(TEXT("a part source rebuild keeps the same display component"),
        Actor->GetCharacterPartComponents().Num() == 1
        && Actor->GetCharacterPartComponents()[0]->MatchesPart(
            Binding->AdditionalParts[0].PartId, Replacement)
        && Actor->GetCharacterPartComponents()[0]->GetSkeletalMeshAsset() == Replacement
        && Actor->GetCharacterPartDiagnostics().IsEmpty());

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterPartTransactionsTest,
    "MtoULiveLink.Actor.CharacterPartTransactions",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCharacterPartTransactionsTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndProbe Ends;
    // Ignored: the engine notes the context-free test world on actor teardown.
    AddExpectedMessagePlain(TEXT("World has no context"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, -1);
    UPackage* Package = CreatePackage(TEXT("/Temp/MtoUCharacterPartTransactions"));
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUCharacterPartTransactions"), Package, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(
        Package, NAME_None, RF_Transactional | RF_Public);
    TestTrue(TEXT("transaction world, actor, and Binding are created"),
        World && Actor && Binding);
    if (!World || !Actor || !Binding)
    {
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);

    USkeletalMesh* Primary = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    USkeletalMesh* Head = MakeCharacterPartMesh(Primary, *Actor);
    USkeletalMesh* Hair = MakeCharacterPartMesh(Primary, *Actor);
    USkeletalMesh* OtherPrimary = MakeCharacterPartMesh(Primary, *Actor);
    TestTrue(TEXT("transaction fixtures are created"),
        Primary && Head && Hair && OtherPrimary);
    if (!Primary || !Head || !Hair || !OtherPrimary)
    {
        World->DestroyWorld(false);
        return false;
    }
    Binding->SkeletalMesh = Primary;
    AddCharacterPart(*Binding, TEXT("Head"), Head);
    Actor->SetBinding(Binding);
    Actor->PostRegisterAllComponents();

    // A second actor that no construction rerun can reach: it has no world, so
    // only the Binding's own restore notification can resynchronize it. The
    // undo assertions below therefore cannot pass through an incidental
    // editor path.
    AMtoULiveLinkActor* Detached = NewObject<AMtoULiveLinkActor>(World->GetCurrentLevel());
    TestNotNull(TEXT("detached transaction actor is created"), Detached);
    if (!Detached)
    {
        World->DestroyWorld(false);
        return false;
    }
    Detached->SetBinding(Binding);

    USkeletalMesh* Generated = MakeTransientGeneratedPreview(Primary, *Actor);
    TestNotNull(TEXT("transaction fixture owns a Generated Preview"), Generated);
    if (!Generated)
    {
        World->DestroyWorld(false);
        return false;
    }
    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::Commit(
        *Actor, Generated, false, TEXT("transaction fixture preview"));
    Actor->ShowGeneratedPreview(false);
    TestTrue(TEXT("the fixture starts with one part and a ready Generated Preview"),
        Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetCharacterPartComponents().Num() == 1);

    FProperty* PartsProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, AdditionalParts));
    FProperty* PrimaryProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, SkeletalMesh));
    FProperty* EnabledProperty = FindFProperty<FProperty>(
        FMtoUCharacterPart::StaticStruct(),
        GET_MEMBER_NAME_CHECKED(FMtoUCharacterPart, bEnabled));
    TestTrue(TEXT("Binding and part properties are reflected"),
        PartsProperty && PrimaryProperty && EnabledProperty);
    if (!PartsProperty || !PrimaryProperty || !EnabledProperty)
    {
        World->DestroyWorld(false);
        return false;
    }

    // Adding a part through the asset editor: a composition change that ends
    // the session while the garment Preview revision survives.
    const int32 EndsBeforeAdd = Ends.Count();
    RunBindingEditTransaction(*Binding, *PartsProperty, [&]()
    {
        AddCharacterPart(*Binding, TEXT("Hair"), Hair);
    });
    TestEqual(TEXT("a part edit adds its display component"),
        Actor->GetCharacterPartComponents().Num(), 2);
    TestTrue(TEXT("a part edit ends the streaming session"),
        Ends.Count() > EndsBeforeAdd && Ends.RequestedSince(EndsBeforeAdd, *Actor));
    TestEqual(TEXT("a part edit reaches an actor with no construction rerun"),
        Detached->GetCharacterPartComponents().Num(), 2);
    TestTrue(TEXT("a part edit keeps the generated garment Preview ready"),
        Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetPreviewReadiness().GeneratedPreview == Generated);
    const int32 EndsAfterAdd = Ends.Count();

    // Undo of that addition is the transaction entry under test: the actors
    // must learn about the restored list rather than keeping the added part.
    GEditor->UndoTransaction();
    TestTrue(TEXT("undo removes the added component and keeps the original part"),
        Actor->GetCharacterPartComponents().Num() == 1
        && Actor->GetCharacterPartComponents()[0]->PartMesh == Head);
    TestTrue(TEXT("undo reaches an actor with no construction rerun"),
        Detached->GetCharacterPartComponents().Num() == 1
        && Detached->GetCharacterPartComponents()[0]->PartMesh == Head);
    TestTrue(TEXT("undo of a part edit ends the streaming session"),
        Ends.Count() > EndsAfterAdd && Ends.RequestedSince(EndsAfterAdd, *Actor));
    TestTrue(TEXT("undo of a part edit keeps the Generated Preview ready"),
        Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetPreviewReadiness().GeneratedPreview == Generated);
    const int32 EndsAfterUndo = Ends.Count();
    TestTrue(TEXT("undo reaches the detached actor for the removal case"),
        Detached->GetCharacterPartComponents().Num() == 1);

    GEditor->RedoTransaction();
    TestTrue(TEXT("redo reaches an actor with no construction rerun"),
        CharacterPartMeshes(*Detached).Num() == 2
        && CharacterPartMeshes(*Detached).Contains(Head)
        && CharacterPartMeshes(*Detached).Contains(Hair));
    TestTrue(TEXT("redo restores both part components"),
        CharacterPartMeshes(*Actor).Num() == 2
        && CharacterPartMeshes(*Actor).Contains(Head)
        && CharacterPartMeshes(*Actor).Contains(Hair));
    TestTrue(TEXT("redo of a part edit ends the streaming session"),
        Ends.Count() > EndsAfterUndo && Ends.RequestedSince(EndsAfterUndo, *Actor));
    TestTrue(TEXT("redo of a part edit keeps the Generated Preview ready"),
        Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetPreviewReadiness().GeneratedPreview == Generated);

    // Undo of a removal restores the removed part and its component.
    RunBindingEditTransaction(*Binding, *PartsProperty, [&]()
    {
        Binding->AdditionalParts.RemoveAt(1);
    });
    TestEqual(TEXT("a removal edit drops the part component"),
        Actor->GetCharacterPartComponents().Num(), 1);
    GEditor->UndoTransaction();
    TestTrue(TEXT("undo of a removal restores the part and its component"),
        Actor->GetCharacterPartComponents().Num() == 2
        && CharacterPartMeshes(*Actor).Contains(Head)
        && CharacterPartMeshes(*Actor).Contains(Hair));

    // Enabling and disabling a part inside the list is a composition change
    // too, and its undo must restore the component.
    RunBindingEditTransaction(*Binding, *EnabledProperty, [&]()
    {
        Binding->AdditionalParts[0].bEnabled = false;
    });
    TestEqual(TEXT("disabling a part through its list entry drops the component"),
        Actor->GetCharacterPartComponents().Num(), 1);
    GEditor->UndoTransaction();
    TestTrue(TEXT("undo of a disable restores the disabled part"),
        Actor->GetCharacterPartComponents().Num() == 2
        && CharacterPartMeshes(*Actor).Contains(Head)
        && CharacterPartMeshes(*Actor).Contains(Hair));

    // Renaming and reordering are presentation only: no component rebuild and
    // no session termination, before or after their undo.
    const int32 EndsBeforeRename = Ends.Count();
    const TArray<TObjectPtr<UMtoUCharacterPartComponent>> ComponentsBeforeRename =
        Actor->GetCharacterPartComponents();
    RunBindingEditTransaction(*Binding, *PartsProperty, [&]()
    {
        Binding->AdditionalParts.Swap(0, 1);
        Binding->AdditionalParts[0].PartName = TEXT("HeadRenamed");
    });
    TestTrue(TEXT("renaming and reordering a part rebuilds nothing"),
        Actor->GetCharacterPartComponents() == ComponentsBeforeRename
        && Ends.Count() == EndsBeforeRename);
    GEditor->UndoTransaction();
    TestTrue(TEXT("undo of a rename and reorder rebuilds nothing"),
        Actor->GetCharacterPartComponents() == ComponentsBeforeRename
        && Ends.Count() == EndsBeforeRename);

    // A Primary Driver restore is a Preview revision change, not a composition
    // change: the actors must invalidate readiness for it.
    RunBindingEditTransaction(*Binding, *PrimaryProperty, [&]()
    {
        Binding->SkeletalMesh = OtherPrimary;
    });
    TestTrue(TEXT("a Primary Driver edit invalidates the Preview revision"),
        !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == nullptr);
    GEditor->UndoTransaction();
    TestTrue(TEXT("the restored Primary Driver is the applied input"),
        Binding->SkeletalMesh == Primary);
    TestTrue(TEXT("an undone Primary Driver edit keeps the revision invalidated"),
        !Actor->GetPreviewReadiness().IsUsable());
    TestTrue(TEXT("the composing parts survive a Primary Driver restore"),
        Actor->GetCharacterPartComponents().Num() == 2);

    // The socket fixtures discover exactly one placed editor actor, so this
    // test leaves no actor, world, or transaction behind for them to find.
    Detached->Destroy();
    World->DestroyWorld(false);
    ResetMtoUEditHistory();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewInputRestoreTest,
    "MtoULiveLink.Actor.PreviewInputRestore",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewInputRestoreTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndProbe Ends;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        TestTrue(TEXT("Live Link client feature is available"), false);
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World || !GEngine)
    {
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(
        GetTransientPackage(), NAME_None, RF_Transactional | RF_Public);
    TestTrue(TEXT("restore fixture actor and Binding are created"), Actor && Binding);
    if (!Actor || !Binding)
    {
        return false;
    }
    USkeletalMesh* Primary = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    TestNotNull(TEXT("restore fixture Driver loads"), Primary);
    if (!Primary)
    {
        return false;
    }
    Binding->SkeletalMesh = Primary;
    // A configured Binding keeps its unrefreshed readiness actionable, which is
    // what makes "Run Refresh Preview" observable after a restore.
    Binding->PreviewStaticMesh = NewObject<UStaticMesh>(GetTransientPackage());
    Actor->SetBinding(Binding);
    Actor->PostRegisterAllComponents();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    // The Binding actors ask the active source to end the connection.
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    TestTrue(TEXT("source reaches listening state"),
        WaitForStatus(Source, TEXT("Listening on")));
    const FString Init = FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":17," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
        *ReferenceSkeletonBonesJson(Primary->GetRefSkeleton()));
    const auto ConnectAndNegotiate = [&](FSocket*& OutClient)
    {
        OutClient = ConnectGreetedLoopback(*SocketSubsystem, Port);
        if (!OutClient)
        {
            return false;
        }
        const TArray<uint8> InitPacket = Packet(Init);
        TArray<uint8> Payload;
        const bool bSent = SendBytes(*OutClient, InitPacket.GetData(), InitPacket.Num())
            && ReceivePacket(*OutClient, Payload, [&]() { Source->Update(); });
        return bSent && FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\""));
    };

    FProperty* OverrideProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, DriverGarmentSlotOverride));
    TestNotNull(TEXT("the Garment Slot Override property is reflected"), OverrideProperty);
    if (!OverrideProperty)
    {
        return false;
    }

    // A live session plus a ready Preview are the state a restore must not
    // leave behind, so the fixture establishes both before editing.
    FSocket* Client = nullptr;
    TestTrue(TEXT("the fixture connects a live session"), ConnectAndNegotiate(Client));
    USkeletalMesh* Generated = MakeTransientGeneratedPreview(Primary, *Actor);
    TestNotNull(TEXT("the fixture owns a Generated Preview"), Generated);
    if (!Generated)
    {
        return false;
    }
    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::Commit(
        *Actor, Generated, false, TEXT("restore fixture preview"));
    TestTrue(TEXT("the fixture starts ready with a live session"),
        Actor->GetPreviewReadiness().IsUsable() && Client);

    // Editing the override is a Preview revision change: it invalidates the
    // preview and ends the session of the previous revision.
    RunBindingEditTransaction(*Binding, *OverrideProperty, [&]()
    {
        Binding->DriverGarmentSlotOverride = {FName(TEXT("Clothes09_Top_1"))};
    });
    TestTrue(TEXT("an override edit invalidates the Preview revision"),
        !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetPreviewReadiness().GeneratedPreview == nullptr);
    TestTrue(TEXT("an override edit ends the live session"),
        Client && WaitForClose(*Client));
    DestroySocket(*SocketSubsystem, Client);

    // Rebuild the state the restore must invalidate: a ready Preview built for
    // the edited override and a session negotiated for it.
    USkeletalMesh* EditedOverridePreview = MakeTransientGeneratedPreview(Primary, *Actor);
    TestNotNull(TEXT("the edited override owns a Generated Preview"), EditedOverridePreview);
    if (!EditedOverridePreview)
    {
        return false;
    }
    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::Commit(
        *Actor, EditedOverridePreview, false, TEXT("edited override preview"));
    TestTrue(TEXT("the edited override is ready and session-capable"),
        ConnectAndNegotiate(Client) && Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetPreviewReadiness().GeneratedPreview == EditedOverridePreview);

    const int32 EndsBeforeUndo = Ends.Count();
    GEditor->UndoTransaction();
    TestTrue(TEXT("undoing the override edit ends the session of the edited revision"),
        Client && WaitForClose(*Client) && Ends.RequestedSince(EndsBeforeUndo, *Actor));
    DestroySocket(*SocketSubsystem, Client);
    const FMtoUPreviewReadiness AfterUndo = Actor->GetPreviewReadiness();
    TestTrue(TEXT("undoing the override edit invalidates its Generated Preview"),
        !AfterUndo.IsUsable() && AfterUndo.GeneratedPreview == nullptr
        && AfterUndo.State == EMtoUPreviewState::Dirty);
    TestTrue(TEXT("undoing the override edit asks for an explicit Refresh"),
        AfterUndo.Diagnostics.Contains(TEXT("Refresh")));
    TestTrue(TEXT("the stale garment leaves the display"),
        Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() != EditedOverridePreview
        && Actor->GetDisplayTarget() != EMtoUDisplayTarget::GeneratedPreview);

    // Redo restores the edited override and must invalidate again, so the
    // revision is never reused from the other override state.
    FMtoUPreviewReadinessTestAccess::Begin(*Actor);
    FMtoUPreviewReadinessTestAccess::Commit(
        *Actor, EditedOverridePreview, false, TEXT("redo fixture preview"));
    TestTrue(TEXT("the redo fixture is ready again"),
        ConnectAndNegotiate(Client) && Actor->GetPreviewReadiness().IsUsable());
    const int32 EndsBeforeRedo = Ends.Count();
    GEditor->RedoTransaction();
    TestTrue(TEXT("redoing the override edit ends that session and invalidates the Preview"),
        Client && WaitForClose(*Client) && Ends.RequestedSince(EndsBeforeRedo, *Actor)
        && !Actor->GetPreviewReadiness().IsUsable());
    DestroySocket(*SocketSubsystem, Client);

    MtoUSetActiveSource(PreviousSource);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    // The editor world context must go too: a registered context would keep
    // this test's world as the editor world for the next socket fixture.
    GEngine->DestroyWorldContext(World);
    ResetMtoUEditHistory();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURequiredBoneNegotiationTest,
    "MtoULiveLink.Negotiation.RequiredBones",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURequiredBoneNegotiationTest::RunTest(const FString& Parameters)
{
    FMtoUCharacterDescription Maya;
    Maya.Bones = {{TEXT("root"), -1}, {TEXT("body"), 0}, {TEXT("unused"), 0},
        {TEXT("cloth"), 0}, {TEXT("tip"), 3}};
    FMtoUTargetDescription Target;
    Target.bAllowUnusedSourceBones = true;
    Target.Bones = {{TEXT("root"), -1}, {TEXT("body"), 0}, {TEXT("cloth"), 0}, {TEXT("tip"), 2}};
    Target.BoneOwners = {TEXT("Body, Coat"), TEXT("Body"), TEXT("Coat (ancestor)"), TEXT("Coat")};
    auto Result = FMtoUConnectionNegotiator::Negotiate(Maya, Target);
    TestTrue(TEXT("required union accepts interleaved unused source branches"), Result.bUsable);
    TestTrue(TEXT("source projection identifies the actual cloth motion"),
        Result.TargetBoneIndices == TArray<int32>({0, 1, -1, 2, 3}));
    auto Missing = Maya;
    Missing.Bones.SetNum(3);
    Result = FMtoUConnectionNegotiator::Negotiate(Missing, Target);
    TestFalse(TEXT("missing required branch rejects"), Result.bUsable);
    TestTrue(TEXT("missing and unreached dependencies name their owner"),
        Result.ExtraBones.Contains(TEXT("cloth (required by Coat (ancestor))"))
        && Result.UnreachedUnrealBones.Contains(TEXT("tip (required by Coat)")));
    auto WrongParent = Maya;
    WrongParent.Bones[4].ParentIndex = 1;
    TestFalse(TEXT("required bone under wrong parent rejects"), FMtoUConnectionNegotiator::Negotiate(WrongParent, Target).bUsable);
    // An unused duplicate on another matched branch is harmless, whichever is first.
    Maya.Bones.Insert({TEXT("tip"), 1}, 2);
    Maya.Bones[5].ParentIndex = 4;
    TestTrue(TEXT("an unused earlier duplicate cannot reject a required later branch"),
        FMtoUConnectionNegotiator::Negotiate(Maya, Target).bUsable);
    Target.Bones[3].Name = TEXT("tip1");
    TestTrue(TEXT("numeric mapping retains counts from the complete Maya snapshot"),
        FMtoUConnectionNegotiator::Negotiate(Maya, Target).bUsable);
    Target.Bones[3].Name = TEXT("tip_0123456789abcdef0123456789abcdef");
    TestTrue(TEXT("hash mapping remains parent-scoped on a subset"),
        FMtoUConnectionNegotiator::Negotiate(Maya, Target).bUsable);
    Target.Bones.Add({TEXT("tip2"), 2});
    TestFalse(TEXT("subset negotiation cannot guess between suffix candidates"),
        FMtoUConnectionNegotiator::Negotiate(Maya, Target).bUsable);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURequiredBoneSourceTest,
    "MtoULiveLink.Negotiation.RequiredBoneSources",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURequiredBoneSourceTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUTargetDescription JointTarget;
    JointTarget.bAllowUnusedSourceBones = true;
    JointTarget.Bones = {{TEXT("root"), -1}, {TEXT("joint1"), 0}};
    JointTarget.BoneOwners = {TEXT("Body"), TEXT("Coat")};

    // The exact name is published after the rename candidate that also matches
    // the required target, and then before it. The exact source must take the
    // target in both captures, and the losing duplicate must stay unused
    // instead of being published as the authority for the branch.
    const FMtoUCharacterDescription RenameBeforeExact = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("joint")), 0},
            {FName(TEXT("joint")), 1},
            {FName(TEXT("joint1")), 0},
        },
        {},
    };
    const FMtoUCharacterDescription ExactBeforeRename = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("joint1")), 0},
            {FName(TEXT("joint")), 1},
            {FName(TEXT("joint")), 0},
        },
        {},
    };
    const FMtoUNegotiationOutcome RenameFirst =
        FMtoUConnectionNegotiator::Negotiate(RenameBeforeExact, JointTarget);
    const FMtoUNegotiationOutcome ExactFirst =
        FMtoUConnectionNegotiator::Negotiate(ExactBeforeRename, JointTarget);
    TestTrue(TEXT("the exact name takes the target a rename candidate claimed first"),
        RenameFirst.bUsable
        && RenameFirst.TargetBoneIndices == TArray<int32>({0, -1, -1, 1}));
    TestTrue(TEXT("the same exact source takes it when the capture lists it first"),
        ExactFirst.bUsable
        && ExactFirst.TargetBoneIndices == TArray<int32>({0, 1, -1, -1}));
    TestTrue(TEXT("a superseded rename claim is never published as a mapping"),
        RenameFirst.BoneNameMappings.IsEmpty() && ExactFirst.BoneNameMappings.IsEmpty());

    // One published short name under one mapped parent, twice: both sources
    // match the single required target, so the character must refuse rather
    // than stream whichever source the capture happened to list first.
    const FMtoUCharacterDescription DuplicateShortName = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("group")), 0},
            {FName(TEXT("joint")), 1},
            {FName(TEXT("joint")), 1},
        },
        {},
    };
    FMtoUTargetDescription GroupTarget;
    GroupTarget.bAllowUnusedSourceBones = true;
    GroupTarget.Bones = {{TEXT("root"), -1}, {TEXT("group"), 0}, {TEXT("joint"), 1}};
    GroupTarget.BoneOwners = {TEXT("Body"), TEXT("Body"), TEXT("Coat")};
    const FMtoUNegotiationOutcome AmbiguousJoint =
        FMtoUConnectionNegotiator::Negotiate(DuplicateShortName, GroupTarget);
    TestFalse(TEXT("two exact sources for one required target reject the connection"),
        AmbiguousJoint.bUsable);
    TestEqual(TEXT("a duplicate source keeps the stable failure category"),
        AmbiguousJoint.FailureCategory, FString(TEXT("SKELETON_MISMATCH")));
    TestTrue(TEXT("the ambiguity names the required target, its parent, and both sources"),
        AmbiguousJoint.MappingAmbiguities.Num() == 1
        && AmbiguousJoint.MappingAmbiguities[0].Contains(TEXT("'joint' below group"))
        && AmbiguousJoint.MappingAmbiguities[0].Contains(TEXT("2 Maya bones"))
        && AmbiguousJoint.MappingAmbiguities[0].Contains(TEXT("root/group/joint")));
    TestTrue(TEXT("a rejected ambiguity carries no source projection"),
        AmbiguousJoint.TargetBoneIndices.IsEmpty() && AmbiguousJoint.BoneNameMappings.IsEmpty());

    // The same collision on the imported rename form: neither duplicate can be
    // preferred, so the suffix target is ambiguous as well.
    FMtoUTargetDescription RenamedGroupTarget;
    RenamedGroupTarget.bAllowUnusedSourceBones = true;
    RenamedGroupTarget.Bones = {{TEXT("root"), -1}, {TEXT("group"), 0}, {TEXT("joint1"), 1}};
    const FMtoUNegotiationOutcome AmbiguousRename =
        FMtoUConnectionNegotiator::Negotiate(DuplicateShortName, RenamedGroupTarget);
    TestFalse(TEXT("two rename candidates for one required target reject the connection"),
        AmbiguousRename.bUsable);
    TestTrue(TEXT("the rename ambiguity names the imported target"),
        AmbiguousRename.MappingAmbiguities.Num() == 1
        && AmbiguousRename.MappingAmbiguities[0].Contains(TEXT("'joint1' below group")));

    // Two branches that map to their own parents each keep a duplicate short
    // name: only the mapped parent's own scope decides competition.
    const FMtoUCharacterDescription SplitBranches = {
        {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("left")), 0},
            {FName(TEXT("joint")), 1},
            {FName(TEXT("right")), 0},
            {FName(TEXT("joint")), 3},
        },
        {},
    };
    FMtoUTargetDescription SplitTarget;
    SplitTarget.bAllowUnusedSourceBones = true;
    SplitTarget.Bones = {
        {TEXT("root"), -1}, {TEXT("left"), 0}, {TEXT("joint"), 1},
        {TEXT("right"), 0}, {TEXT("joint"), 3}};
    const FMtoUNegotiationOutcome Split =
        FMtoUConnectionNegotiator::Negotiate(SplitBranches, SplitTarget);
    TestTrue(TEXT("duplicate short names under their own mapped parents stay supported"),
        Split.bUsable && Split.TargetBoneIndices == TArray<int32>({0, 1, 2, 3, 4}));
    // Two indistinguishable siblings cannot be assigned to separate exact and
    // importer-suffixed targets just because both happen to be available.
    for (const FName Suffix : {FName(TEXT("joint1")),
        FName(TEXT("joint_0123456789abcdef0123456789abcdef"))})
    {
        FMtoUTargetDescription TwoTargets = GroupTarget;
        TwoTargets.Bones.Add({Suffix, 1});
        const FMtoUNegotiationOutcome Collision =
            FMtoUConnectionNegotiator::Negotiate(DuplicateShortName, TwoTargets);
        TestFalse(TEXT("a free suffix does not absorb a duplicate exact source"),
            Collision.bUsable);
        TestTrue(TEXT("the conflicting exact target, parent and source paths are diagnosed"),
            Collision.FailureCategory == TEXT("SKELETON_MISMATCH")
            && Collision.MappingAmbiguities.Num() == 1
            && Collision.MappingAmbiguities[0].Contains(TEXT("'joint' below group"))
            && Collision.MappingAmbiguities[0].Contains(TEXT("2 Maya bones"))
            && Collision.MappingAmbiguities[0].Contains(TEXT("root/group/joint")));
    }

    // A later exact sibling reserves joint1 before the earlier joint considers
    // its two possible importer renames. An unused duplicate on another branch
    // is not a contender for either target.
    FMtoUCharacterDescription TwoSourceNames;
    TwoSourceNames.Bones = {{TEXT("root"), -1}, {TEXT("spare"), 0},
        {TEXT("joint"), 1}, {TEXT("body"), 0}, {TEXT("joint"), 3},
        {TEXT("joint1"), 3}};
    FMtoUTargetDescription ReservedTargets;
    ReservedTargets.bAllowUnusedSourceBones = true;
    ReservedTargets.Bones = {{TEXT("root"), -1}, {TEXT("body"), 0},
        {TEXT("joint1"), 1}, {TEXT("joint2"), 1}};
    const FMtoUNegotiationOutcome RenameBeforeExactSibling =
        FMtoUConnectionNegotiator::Negotiate(TwoSourceNames, ReservedTargets);
    TestTrue(TEXT("exact source reserves joint1 in the rename-first capture"),
        RenameBeforeExactSibling.bUsable
        && RenameBeforeExactSibling.TargetBoneIndices == TArray<int32>({0, -1, -1, 1, 3, 2})
        && RenameBeforeExactSibling.BoneNameMappings.Num() == 1
        && RenameBeforeExactSibling.BoneNameMappings[0].Contains(TEXT("joint -> joint2")));
    Swap(TwoSourceNames.Bones[4], TwoSourceNames.Bones[5]);
    const FMtoUNegotiationOutcome ExactBeforeRenameSibling =
        FMtoUConnectionNegotiator::Negotiate(TwoSourceNames, ReservedTargets);
    TestTrue(TEXT("the same names map identically after reversing sibling order"),
        ExactBeforeRenameSibling.bUsable
        && ExactBeforeRenameSibling.TargetBoneIndices == TArray<int32>({0, -1, -1, 1, 2, 3})
        && ExactBeforeRenameSibling.BoneNameMappings == RenameBeforeExactSibling.BoneNameMappings);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURequiredBoneRenameOrderTest,
    "MtoULiveLink.Negotiation.RequiredBoneRenameOrder",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURequiredBoneRenameOrderTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Two duplicated short names that only resolve together: `joint1` has no
    // target other than `joint11`, which leaves `joint` for `joint2`. Neither
    // order of the two body siblings may decide the mapping, and the unused
    // spare branch only supplies the duplicated short names.
    FMtoUCharacterDescription RenameChain;
    RenameChain.Bones = {
        {FName(TEXT("root")), INDEX_NONE},
        {FName(TEXT("spare")), 0},
        {FName(TEXT("joint")), 1},
        {FName(TEXT("joint1")), 1},
        {FName(TEXT("body")), 0},
        {FName(TEXT("joint")), 4},
        {FName(TEXT("joint1")), 4}};
    FMtoUTargetDescription RenameChainTarget;
    RenameChainTarget.bAllowUnusedSourceBones = true;
    RenameChainTarget.Bones = {
        {FName(TEXT("root")), INDEX_NONE},
        {FName(TEXT("body")), 0},
        {FName(TEXT("joint11")), 1},
        {FName(TEXT("joint2")), 1}};
    const FMtoUNegotiationOutcome BroadFirst =
        FMtoUConnectionNegotiator::Negotiate(RenameChain, RenameChainTarget);
    AddInfo(TEXT("Broad-first chain: ") + BroadFirst.TechnicalDetails()
        + FString::Printf(TEXT(" [usable=%d, indices=%s, remaps=%s]"),
            BroadFirst.bUsable,
            *FString::JoinBy(BroadFirst.TargetBoneIndices, TEXT(","), [](int32 Index) { return FString::FromInt(Index); }),
            *FString::Join(BroadFirst.BoneNameMappings, TEXT(", "))));
    TestTrue(TEXT("both importer renames resolve together in the broad-first capture"),
        BroadFirst.bUsable
        && BroadFirst.TargetBoneIndices == TArray<int32>({0, -1, -1, -1, 1, 3, 2}));
    TestTrue(TEXT("each renamed target reports the sibling that drives it"),
        BroadFirst.BoneNameMappings == TArray<FString>(
            {TEXT("body/joint -> joint2"), TEXT("body/joint1 -> joint11")}));

    Swap(RenameChain.Bones[5], RenameChain.Bones[6]);
    const FMtoUNegotiationOutcome NarrowFirst =
        FMtoUConnectionNegotiator::Negotiate(RenameChain, RenameChainTarget);
    TestTrue(TEXT("the narrow-first capture keeps the same usable mapping"),
        NarrowFirst.bUsable
        && NarrowFirst.TargetBoneIndices == TArray<int32>({0, -1, -1, -1, 1, 2, 3}));
    TestTrue(TEXT("reversing the sibling capture keeps the same rename set"),
        NarrowFirst.BoneNameMappings == BroadFirst.BoneNameMappings);

    // Two indistinguishable sources that can each drive both renamed targets:
    // several assignments cover them, so every sibling order must refuse.
    FMtoUCharacterDescription AmbiguousPair;
    AmbiguousPair.Bones = {
        {FName(TEXT("root")), INDEX_NONE},
        {FName(TEXT("spare")), 0},
        {FName(TEXT("joint")), 1},
        {FName(TEXT("joint")), 1},
        {FName(TEXT("body")), 0},
        {FName(TEXT("joint")), 4},
        {FName(TEXT("joint")), 4}};
    FMtoUTargetDescription AmbiguousPairTarget;
    AmbiguousPairTarget.bAllowUnusedSourceBones = true;
    AmbiguousPairTarget.Bones = {
        {FName(TEXT("root")), INDEX_NONE},
        {FName(TEXT("body")), 0},
        {FName(TEXT("joint1")), 1},
        {FName(TEXT("joint2")), 1}};
    for (int32 Order = 0; Order < 2; ++Order)
    {
        if (Order == 1)
        {
            Swap(AmbiguousPair.Bones[5], AmbiguousPair.Bones[6]);
        }
        const FMtoUNegotiationOutcome Ambiguous =
            FMtoUConnectionNegotiator::Negotiate(AmbiguousPair, AmbiguousPairTarget);
        AddInfo(FString::Printf(TEXT("Ambiguous pair order %d: %s"),
            Order, *Ambiguous.TechnicalDetails()));
        TestFalse(TEXT("two indistinguishable sources for two targets reject in every order"),
            Ambiguous.bUsable);
        TestTrue(TEXT("every contested target names both indistinguishable sources"),
            Ambiguous.MappingAmbiguities.Num() == 2
            && Ambiguous.MappingAmbiguities[0].Contains(TEXT("2 Maya bones"))
            && Ambiguous.MappingAmbiguities[0].Contains(TEXT("root/body/joint"))
            && Ambiguous.MappingAmbiguities[1].Contains(TEXT("2 Maya bones")));
    }

    // Three duplicated short names whose only valid assignment is a chain:
    // `joint11` can only become `joint112`, which leaves `joint12` for `joint1`
    // and `joint2` for `joint`. Every sibling permutation must agree.
    const FName ChainSources[3] = {
        FName(TEXT("joint")), FName(TEXT("joint1")), FName(TEXT("joint11"))};
    const int32 ChainTargets[3] = {2, 3, 4};
    const TArray<TArray<int32>> Permutations = {
        {0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    for (const TArray<int32>& Order : Permutations)
    {
        FMtoUCharacterDescription Chain;
        Chain.Bones = {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("spare")), 0},
            {FName(TEXT("joint")), 1},
            {FName(TEXT("joint1")), 1},
            {FName(TEXT("joint11")), 1},
            {FName(TEXT("body")), 0}};
        for (int32 SourceIndex : Order)
        {
            Chain.Bones.Add({ChainSources[SourceIndex], 5});
        }
        FMtoUTargetDescription ChainTarget;
        ChainTarget.bAllowUnusedSourceBones = true;
        ChainTarget.Bones = {
            {FName(TEXT("root")), INDEX_NONE},
            {FName(TEXT("body")), 0},
            {FName(TEXT("joint2")), 1},
            {FName(TEXT("joint12")), 1},
            {FName(TEXT("joint112")), 1}};
        TArray<int32> Expected = {0, -1, -1, -1, -1, 1};
        for (int32 SourceIndex : Order)
        {
            Expected.Add(ChainTargets[SourceIndex]);
        }
        const FMtoUNegotiationOutcome ChainResult =
            FMtoUConnectionNegotiator::Negotiate(Chain, ChainTarget);
        TestTrue(FString::Printf(TEXT("chain permutation %d%d%d keeps the only valid mapping"),
            Order[0], Order[1], Order[2]),
            ChainResult.bUsable && ChainResult.TargetBoneIndices == Expected);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURequiredBoneLODTest,
    "MtoULiveLink.Negotiation.RequiredBoneLODs",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURequiredBoneLODTest::RunTest(const FString& Parameters)
{
    USkeletalMesh* Base = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    if (!TestNotNull(TEXT("fixture mesh loads"), Base)) { return false; }
    auto* Binding = NewObject<UMtoULiveLinkBinding>();
    Binding->SkeletalMesh = DuplicateObject<USkeletalMesh>(Base, Binding);
    auto* Coat = DuplicateObject<USkeletalMesh>(Base, Binding);
    FReferenceSkeleton Ref = Coat->GetRefSkeleton();
    const int32 ParentIndex = Ref.GetNum();
    {
        FReferenceSkeletonModifier Modifier(Ref, nullptr);
        Modifier.Add(FMeshBoneInfo(TEXT("CoatParent"), TEXT("CoatParent"), 0), FTransform::Identity);
        Modifier.Add(FMeshBoneInfo(TEXT("CoatTip"), TEXT("CoatTip"), ParentIndex), FTransform(FVector(0, 5, 0)));
    }
    Coat->SetRefSkeleton(Ref);
    auto* LOD = new FSkeletalMeshLODRenderData();
    auto& Section = LOD->RenderSections.AddDefaulted_GetRef();
    Section.BaseVertexIndex = 0; Section.NumVertices = 1;
    Section.BoneMap.Add(ParentIndex + 1);
    TArray<FSkinWeightInfo> Weights;
    Weights.AddZeroed(); Weights[0].InfluenceWeights[0] = 65535;
    LOD->SkinWeightVertexBuffer.SetNeedsCPUAccess(true);
    LOD->SkinWeightVertexBuffer = Weights;
    Coat->GetResourceForRendering()->LODRenderData.Add(LOD);
    AddCharacterPart(*Binding, TEXT("Coat"), Coat);
    auto Composition = FMtoUCharacterComposition::Resolve(Binding);
    TestTrue(TEXT("a bone used only in LOD1 and its unweighted ancestor join the target"),
        Composition.IsUsable() && Composition.RequiredSkeleton.FindBoneIndex(TEXT("CoatTip")) != INDEX_NONE
        && Composition.RequiredSkeleton.FindBoneIndex(TEXT("CoatParent")) != INDEX_NONE);
    Binding->AdditionalParts[0].bEnabled = false;
    Composition = FMtoUCharacterComposition::Resolve(Binding);
    TestTrue(TEXT("disabled LOD dependencies leave the target"), Composition.IsUsable()
        && Composition.RequiredSkeleton.FindBoneIndex(TEXT("CoatTip")) == INDEX_NONE);
    Binding->AdditionalParts[0].bEnabled = true;
    Section.BoneMap[0] = 65000;
    Composition = FMtoUCharacterComposition::Resolve(Binding);
    TestFalse(TEXT("invalid positive skin indices fail closed"), Composition.IsUsable());
    TestTrue(TEXT("the malformed LOD identifies the part and LOD"), Composition.Diagnostics.Contains(TEXT("Coat"))
        && Composition.Diagnostics.Contains(TEXT("LOD 1")));
    Section.BoneMap[0] = ParentIndex + 1;
    LOD->SkinWeightVertexBuffer.CleanUp();
    TestFalse(TEXT("unreadable skinning data fails closed"), FMtoUCharacterComposition::Resolve(Binding).IsUsable());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterPartCompatibilityTest,
    "MtoULiveLink.Negotiation.CharacterPartCompatibility",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoUCharacterPartCompatibilityTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        TestTrue(TEXT("Live Link client feature is available"), false);
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (World && GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor || !Actor->GetBinding())
    {
        return false;
    }
    UMtoULiveLinkBinding* Binding = Actor->GetBinding();
    USkeletalMesh* Primary = MakeCharacterPartMesh(Binding->SkeletalMesh, *Actor);
    TestNotNull(TEXT("test Primary Driver is created"), Primary);
    if (!Primary)
    {
        return false;
    }
    Binding->SkeletalMesh = Primary;
    Actor->NotifyBindingInputsChanged();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    // The Maya description matches the required Primary bones, so a part-only
    // extra bone cannot be the reason for any failure below.
    const FString Bones = ReferenceSkeletonBonesJson(Primary->GetRefSkeleton());
    const FString Init = FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":13," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
        *Bones);
    auto NegotiateCurrentBinding = [&](FString& OutReply)
    {
        FSocket* Client = ConnectGreetedLoopback(*SocketSubsystem, Port);
        if (!Client)
        {
            return false;
        }
        const TArray<uint8> InitPacket = Packet(Init);
        bool bOk = SendBytes(*Client, InitPacket.GetData(), InitPacket.Num());
        TArray<uint8> Payload;
        bOk = bOk && ReceivePacket(*Client, Payload, [&]() { Source->Update(); });
        if (bOk)
        {
            OutReply = FromUtf8(Payload);
        }
        DestroySocket(*SocketSubsystem, Client);
        return bOk && WaitForStatus(Source, TEXT("Listening on"));
    };

    FString Reply;
    Binding->AdditionalParts.Reset();
    AddCharacterPart(*Binding, TEXT("Head"), nullptr);
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("an enabled part without a mesh is refused by name"),
        NegotiateCurrentBinding(Reply)
        && Reply.Contains(TEXT("\"type\":\"error\""))
        && Reply.Contains(TEXT("INVALID_BINDING"))
        && Reply.Contains(TEXT("'Head'"))
        && Reply.Contains(TEXT("no Skeletal Mesh")));

    USkeletalMesh* PartMesh = MakeCharacterPartMesh(Primary, *Actor);
    TestNotNull(TEXT("test part mesh is created"), PartMesh);
    if (!PartMesh)
    {
        return false;
    }
    AddUniformMorph(*PartMesh, FName(TEXT("HeadOnly")), FVector3f(0.0f, 1.0f, 0.0f));
    Binding->AdditionalParts.Reset();
    AddCharacterPart(*Binding, TEXT("Head"), PartMesh, false);
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("a disabled part never blocks the connection"),
        NegotiateCurrentBinding(Reply) && Reply.Contains(TEXT("\"type\":\"ready\"")));

    USkeleton* OtherSkeleton = NewObject<USkeleton>(GetTransientPackage());
    PartMesh->SetSkeleton(OtherSkeleton);
    Binding->AdditionalParts[0].bEnabled = true;
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("a part with another Skeleton asset is refused by name and asset"),
        NegotiateCurrentBinding(Reply)
        && Reply.Contains(TEXT("SKELETON_MISMATCH"))
        && Reply.Contains(TEXT("'Head'"))
        && Reply.Contains(TEXT("Skeleton asset"))
        && Reply.Contains(OtherSkeleton->GetName()));
    PartMesh->SetSkeleton(Primary->GetSkeleton());

    // Unweighted exported branches do not create a character dependency.
    const FReferenceSkeleton OriginalPartSkeleton = PartMesh->GetRefSkeleton();
    FReferenceSkeleton ExtraBoneSkeleton = OriginalPartSkeleton;
    {
        FMeshBoneInfo ExtraBone;
        ExtraBone.Name = FName(TEXT("ExtraHeadBone"));
        ExtraBone.ParentIndex = 0;
        FReferenceSkeletonModifier Modifier(ExtraBoneSkeleton, PartMesh->GetSkeleton());
        Modifier.Add(ExtraBone, FTransform::Identity);
    }
    PartMesh->SetRefSkeleton(ExtraBoneSkeleton);
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("an unused bone absent from the Primary does not block negotiation"),
        NegotiateCurrentBinding(Reply)
        && Reply.Contains(TEXT("\"type\":\"ready\"")));
    PartMesh->SetRefSkeleton(OriginalPartSkeleton);

    // Shared required bones must agree in reference pose, because the streamed
    // pose is computed against the character's own reference pose.
    FReferenceSkeleton ShiftedSkeleton = OriginalPartSkeleton;
    const int32 ShiftedBoneIndex = ShiftedSkeleton.GetRawRefBonePose().Num() - 1;
    const FTransform ShiftedOriginal =
        ShiftedSkeleton.GetRawRefBonePose()[ShiftedBoneIndex];
    {
        FReferenceSkeletonModifier Modifier(ShiftedSkeleton, PartMesh->GetSkeleton());
        Modifier.UpdateRefPoseTransform(
            ShiftedBoneIndex,
            FTransform(
                ShiftedOriginal.GetRotation(),
                ShiftedOriginal.GetTranslation() + FVector(25.0, 0.0, 0.0),
                ShiftedOriginal.GetScale3D()));
    }
    PartMesh->SetRefSkeleton(ShiftedSkeleton);
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("a reference pose conflict is refused by bone name"),
        NegotiateCurrentBinding(Reply)
        && Reply.Contains(TEXT("SKELETON_MISMATCH"))
        && Reply.Contains(TEXT("'Head'"))
        && Reply.Contains(TEXT("reference pose"))
        && Reply.Contains(OriginalPartSkeleton.GetBoneName(ShiftedBoneIndex).ToString()));

    // The repaired composition connects again with the part in the character.
    PartMesh->SetRefSkeleton(OriginalPartSkeleton);
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("the repaired part connects as one character"),
        NegotiateCurrentBinding(Reply)
        && Reply.Contains(TEXT("\"type\":\"ready\""))
        && Actor->GetCharacterPartComponents().Num() == 1
        && Actor->GetCharacterPartComponents()[0]->GetSkeletalMeshAsset() == PartMesh);

    // A complete exported hierarchy can contain an unrelated outfit branch.
    // Only its skinning palette (across every LOD) and ancestors constrain pose.
    const FReferenceSkeleton OriginalPrimarySkeleton = Primary->GetRefSkeleton();
    FReferenceSkeleton ExtendedPrimary = OriginalPrimarySkeleton;
    const int32 UnusedIndex = ExtendedPrimary.GetNum();
    {
        FReferenceSkeletonModifier Modifier(ExtendedPrimary, nullptr);
        Modifier.Add(FMeshBoneInfo(TEXT("UnweightedOutfit"), TEXT("UnweightedOutfit"), 0), FTransform::Identity);
    }
    Primary->SetRefSkeleton(ExtendedPrimary);
    FReferenceSkeleton ExtendedPart = ExtendedPrimary;
    {
        FReferenceSkeletonModifier Modifier(ExtendedPart, nullptr);
        Modifier.UpdateRefPoseTransform(UnusedIndex, FTransform(FVector(25.0, 0.0, 0.0)));
    }
    PartMesh->SetRefSkeleton(ExtendedPart);
    TestTrue(TEXT("unweighted unrelated branch pose does not reject a character part"),
        FMtoUCharacterComposition::Resolve(Binding).IsUsable());
    FSkeletalMeshRenderData* PartRenderData = PartMesh->GetResourceForRendering();
    if (TestTrue(TEXT("part has skinning evidence"), PartRenderData && !PartRenderData->LODRenderData.IsEmpty()
        && !PartRenderData->LODRenderData.Last().RenderSections.IsEmpty()))
    {
        auto& Palette = PartRenderData->LODRenderData.Last().RenderSections[0].BoneMap;
        Palette.Add(static_cast<FBoneIndexType>(UnusedIndex));
        TestTrue(TEXT("a zero-weight palette entry does not create a dependency"),
            FMtoUCharacterComposition::Resolve(Binding).IsUsable());
        auto& Weights = PartRenderData->LODRenderData.Last().SkinWeightVertexBuffer;
        auto& PrimaryLOD = Primary->GetResourceForRendering()->LODRenderData.Last();
        auto& PrimaryPalette = PrimaryLOD.RenderSections[0].BoneMap;
        const uint32 Vertex = PartRenderData->LODRenderData.Last().RenderSections[0].BaseVertexIndex;
        const uint32 OldBone = Weights.GetBoneIndex(Vertex, 0);
        const uint32 PrimaryVertex = PrimaryLOD.RenderSections[0].BaseVertexIndex;
        const uint32 PrimaryOldBone = PrimaryLOD.SkinWeightVertexBuffer.GetBoneIndex(PrimaryVertex, 0);
        PrimaryPalette.Add(static_cast<FBoneIndexType>(UnusedIndex));
        Weights.SetBoneIndex(Vertex, 0, Palette.Num() - 1);
        PrimaryLOD.SkinWeightVertexBuffer.SetBoneIndex(PrimaryVertex, 0, PrimaryPalette.Num() - 1);
        TestFalse(TEXT("a conflicting influence in the last LOD still rejects the part"),
            FMtoUCharacterComposition::Resolve(Binding).IsUsable());
        Weights.SetBoneIndex(Vertex, 0, OldBone);
        PrimaryLOD.SkinWeightVertexBuffer.SetBoneIndex(PrimaryVertex, 0, PrimaryOldBone);
        PrimaryPalette.Pop();
        Palette.Pop();
        // A non-weighted parent is relevant when one of its descendants skins.
        FReferenceSkeleton WithChild = ExtendedPart;
        {
            FReferenceSkeletonModifier Modifier(WithChild, nullptr);
            Modifier.Add(FMeshBoneInfo(TEXT("WeightedChild"), TEXT("WeightedChild"), UnusedIndex), FTransform::Identity);
        }
        FReferenceSkeleton PrimaryWithChild = ExtendedPrimary;
        {
            FReferenceSkeletonModifier Modifier(PrimaryWithChild, nullptr);
            Modifier.Add(FMeshBoneInfo(TEXT("WeightedChild"), TEXT("WeightedChild"), UnusedIndex), FTransform::Identity);
        }
        Primary->SetRefSkeleton(PrimaryWithChild);
        PartMesh->SetRefSkeleton(WithChild);
        Palette.Add(static_cast<FBoneIndexType>(UnusedIndex + 1));
        PrimaryPalette.Add(static_cast<FBoneIndexType>(UnusedIndex + 1));
        Weights.SetBoneIndex(Vertex, 0, Palette.Num() - 1);
        PrimaryLOD.SkinWeightVertexBuffer.SetBoneIndex(PrimaryVertex, 0, PrimaryPalette.Num() - 1);
        TestFalse(TEXT("unweighted ancestor of a skinning bone remains checked"),
            FMtoUCharacterComposition::Resolve(Binding).IsUsable());
        Weights.SetBoneIndex(Vertex, 0, OldBone);
        PrimaryLOD.SkinWeightVertexBuffer.SetBoneIndex(PrimaryVertex, 0, PrimaryOldBone);
        PrimaryPalette.Pop();
        Palette.Pop();
    }
    FReferenceSkeleton ParentOrderPrimary;
    FReferenceSkeleton ParentOrderPart;
    {
        FReferenceSkeletonModifier Left(ParentOrderPrimary, nullptr);
        FReferenceSkeletonModifier Right(ParentOrderPart, nullptr);
        Left.Add(FMeshBoneInfo(TEXT("root"), TEXT("root"), INDEX_NONE), FTransform::Identity);
        Right.Add(FMeshBoneInfo(TEXT("root"), TEXT("root"), INDEX_NONE), FTransform::Identity);
        Left.Add(FMeshBoneInfo(TEXT("a"), TEXT("a"), 0), FTransform::Identity);
        Left.Add(FMeshBoneInfo(TEXT("b"), TEXT("b"), 0), FTransform::Identity);
        Right.Add(FMeshBoneInfo(TEXT("b"), TEXT("b"), 0), FTransform::Identity);
        Right.Add(FMeshBoneInfo(TEXT("a"), TEXT("a"), 0), FTransform::Identity);
        Left.Add(FMeshBoneInfo(TEXT("child"), TEXT("child"), 1), FTransform::Identity);
        Right.Add(FMeshBoneInfo(TEXT("child"), TEXT("child"), 1), FTransform::Identity);
    }
    Primary->SetRefSkeleton(ParentOrderPrimary);
    PartMesh->SetRefSkeleton(ParentOrderPart);
    auto& PrimaryPalette = Primary->GetResourceForRendering()->LODRenderData[0].RenderSections[0].BoneMap;
    auto& PartPalette = PartMesh->GetResourceForRendering()->LODRenderData[0].RenderSections[0].BoneMap;
    const auto SavedPrimaryPalette = PrimaryPalette;
    const auto SavedPartPalette = PartPalette;
    for (auto& Bone : PrimaryPalette) { Bone = 3; }
    for (auto& Bone : PartPalette) { Bone = 3; }
    TestFalse(TEXT("equal parent indices cannot conceal different parent names"),
        FMtoUCharacterComposition::Resolve(Binding).IsUsable());
    PrimaryPalette = SavedPrimaryPalette;
    PartPalette = SavedPartPalette;
    Primary->SetRefSkeleton(OriginalPrimarySkeleton);
    PartMesh->SetRefSkeleton(OriginalPartSkeleton);
    // A Binding without a Primary Driver has no character at all.
    Binding->AdditionalParts.Reset();
    Binding->SkeletalMesh = nullptr;
    Actor->NotifyBindingInputsChanged();
    TestTrue(TEXT("a missing Primary Driver is refused as an invalid Binding"),
        NegotiateCurrentBinding(Reply)
        && Reply.Contains(TEXT("INVALID_BINDING"))
        && Reply.Contains(TEXT("Primary Driver")));

    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterPartsAssetTest,
    "MtoUOptIn.Actor.CharacterPartsAsset",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCharacterPartsAssetTest::RunTest(const FString& Parameters)
{
    FString BindingPath;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUCharacterPartsBinding="), BindingPath))
    {
        AddError(TEXT("Split-character acceptance requires -MtoUCharacterPartsBinding=<asset path>."));
        return false;
    }
    UMtoULiveLinkBinding* Binding = LoadObject<UMtoULiveLinkBinding>(nullptr, *BindingPath);
    if (!TestNotNull(TEXT("production Binding loads"), Binding)) { return false; }
    const FMtoUCharacterComposition Composition = FMtoUCharacterComposition::Resolve(Binding);
    AddInfo(Composition.Summary);
    for (const auto& Part : Binding->AdditionalParts)
    {
        if (!Part.bEnabled || !Part.SkeletalMesh) { continue; }
        const FReferenceSkeleton& Skeleton = Part.SkeletalMesh->GetRefSkeleton();
        TSet<int32> InfluencingBones;
        if (const FSkeletalMeshRenderData* Data = Part.SkeletalMesh->GetResourceForRendering())
        {
            for (const auto& LOD : Data->LODRenderData)
            {
                for (const auto& Section : LOD.RenderSections)
                {
                    for (const auto Bone : Section.BoneMap)
                    {
                        for (int32 Index = Bone; Index != INDEX_NONE; Index = Skeleton.GetParentIndex(Index))
                        {
                            InfluencingBones.Add(Index);
                        }
                    }
                }
            }
        }

        AddInfo(FString::Printf(TEXT("%s: %d reference bones, %d skinning/ancestor bones"),
            *Part.SkeletalMesh->GetName(), Skeleton.GetNum(), InfluencingBones.Num()));
    }
    TestTrue(FString::Printf(TEXT("production composition is usable: %s"), *Composition.Diagnostics), Composition.IsUsable());
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
    Actor->SetBinding(Binding);
    Actor->ShowDriverMesh();
    int32 EnabledCount = 0;
    for (const auto& Part : Binding->AdditionalParts) { EnabledCount += Part.bEnabled ? 1 : 0; }
    TestTrue(TEXT("fixture exercises multiple additional parts"), EnabledCount >= 2);
    TestEqual(TEXT("all enabled parts have display components"), Actor->GetCharacterPartComponents().Num(), EnabledCount);
    for (const auto& Component : Actor->GetCharacterPartComponents())
    {
        TestTrue(TEXT("part is registered and visible with its mesh"),
            Component && Component->IsRegistered() && Component->IsVisible() && Component->GetSkeletalMeshAsset());
    }
    World->DestroyWorld(false);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULoadedCharacterPartTransactionsTest,
    "MtoUOptIn.Actor.LoadedCharacterPartTransactions",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULoadedCharacterPartTransactionsTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndProbe Ends;
    FString MapPath, BindingPath;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoULoadedCharacterMap="), MapPath)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUCharacterPartsBinding="), BindingPath))
    {
        AddError(TEXT("Load a saved split-character map and supply -MtoULoadedCharacterMap=<package> "
            "and -MtoUCharacterPartsBinding=<asset path>."));
        return false;
    }
    UMtoULiveLinkBinding* Binding = LoadObject<UMtoULiveLinkBinding>(nullptr, *BindingPath);
    if (!TestNotNull(TEXT("production Binding loads"), Binding))
    {
        return false;
    }
    AMtoULiveLinkActor* Actor = nullptr;
    for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
    {
        if (It->GetWorld() && It->GetWorld()->GetPackage()->GetName() == MapPath
            && It->GetBinding() == Binding)
        {
            Actor = *It;
            break;
        }
    }
    if (!TestNotNull(TEXT("the loaded map places an actor that uses the Binding"), Actor))
    {
        return false;
    }
    FProperty* PartsProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, AdditionalParts));
    TestNotNull(TEXT("the Additional Parts property is reflected"), PartsProperty);
    if (!PartsProperty)
    {
        return false;
    }

    const int32 LoadedParts = Actor->GetCharacterPartComponents().Num();
    const TArray<USkeletalMesh*> LoadedMeshes = CharacterPartMeshes(*Actor);
    TestTrue(TEXT("the loaded actor displays the enabled parts"), LoadedParts >= 2);
    // The transaction must reach the placed actor only through the Binding's
    // own undo notification; a construction rerun is not available here because
    // the level is not part of the asset transaction.
    Binding->SetFlags(RF_Transactional);
    const int32 EndsBeforeEdit = Ends.Count();
    RunBindingEditTransaction(*Binding, *PartsProperty, [&]()
    {
        for (FMtoUCharacterPart& Part : Binding->AdditionalParts)
        {
            if (Part.bEnabled)
            {
                Part.bEnabled = false;
                return;
            }
        }
    });
    TestEqual(TEXT("an asset transaction disables the part on the placed actor"),
        Actor->GetCharacterPartComponents().Num(), LoadedParts - 1);
    TestTrue(TEXT("an asset transaction ends the streaming session"),
        Ends.Count() > EndsBeforeEdit && Ends.RequestedSince(EndsBeforeEdit, *Actor));
    const int32 EndsAfterEdit = Ends.Count();

    GEditor->UndoTransaction();
    TestTrue(TEXT("undo restores the disabled part on the placed actor"),
        Actor->GetCharacterPartComponents().Num() == LoadedParts
        && CharacterPartMeshes(*Actor) == LoadedMeshes);
    TestTrue(TEXT("undo of an asset transaction ends the streaming session"),
        Ends.Count() > EndsAfterEdit && Ends.RequestedSince(EndsAfterEdit, *Actor));
    GEditor->RedoTransaction();
    TestEqual(TEXT("redo disables the part again on the placed actor"),
        Actor->GetCharacterPartComponents().Num(), LoadedParts - 1);
    GEditor->UndoTransaction();

    // Only the in-memory asset is edited; the level and the asset are never
    // saved, and the restored configuration must match what was loaded.
    TestTrue(TEXT("the Configuration is back to the loaded state"),
        Actor->GetCharacterPartComponents().Num() == LoadedParts);
    int32 EnabledParts = 0;
    for (const FMtoUCharacterPart& Part : Binding->AdditionalParts)
    {
        EnabledParts += Part.bEnabled ? 1 : 0;
    }
    TestEqual(TEXT("the restored Binding enables every part it loaded"), EnabledParts, LoadedParts);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULoadedCharacterPartsTest,
    "MtoUOptIn.Actor.LoadedCharacterParts",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULoadedCharacterPartsTest::RunTest(const FString& Parameters)
{
    FString MapPath;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoULoadedCharacterMap="), MapPath))
    {
        AddError(TEXT("Load a saved character map and supply -MtoULoadedCharacterMap=<package path>."));
        return false;
    }
    int32 ActorsChecked = 0;
    for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
    {
        AMtoULiveLinkActor* Actor = *It;
        if (!Actor->GetWorld() || Actor->GetWorld()->GetPackage()->GetName() != MapPath
            || !Actor->GetBinding()) { continue; }
        ++ActorsChecked;
        int32 EnabledCount = 0;
        for (const auto& Part : Actor->GetBinding()->AdditionalParts)
        {
            EnabledCount += Part.bEnabled ? 1 : 0;
        }
        TestTrue(TEXT("saved map contains a split character"), EnabledCount >= 2);
        TestEqual(TEXT("loaded actor restores all enabled parts"),
            Actor->GetCharacterPartComponents().Num(), EnabledCount);
        for (const auto& Part : Actor->GetCharacterPartComponents())
        {
            TestTrue(TEXT("loaded part is registered with its visible mesh"),
                Part && Part->IsRegistered() && Part->IsVisible() && Part->GetSkeletalMeshAsset());
            if (Part)
            {
                TestNotNull(TEXT("loaded part evaluates native Live Link"), Cast<ULiveLinkInstance>(Part->GetAnimInstance()));
                TestTrue(TEXT("asset Post Process evaluation is disabled on loaded parts"),
                    Part->GetDisablePostProcessBlueprint());
            }
        }
    }
    TestTrue(TEXT("saved map actor was actually inspected"), ActorsChecked > 0);
    return true;
}

namespace
{
/** Mean, median and p95 of one measurement series in milliseconds. */
struct FMtoUTimingSummary
{
    TArray<double> Samples;
    double MeanMilliseconds = 0.0;
    double MedianMilliseconds = 0.0;
    double P95Milliseconds = 0.0;
    double Fps = 0.0;

    void Finalize()
    {
        if (Samples.IsEmpty())
        {
            return;
        }
        TArray<double> Sorted = Samples;
        Sorted.Sort();
        double Total = 0.0;
        for (const double Sample : Sorted)
        {
            Total += Sample;
        }
        MeanMilliseconds = Total * 1000.0 / Sorted.Num();
        MedianMilliseconds = Sorted[Sorted.Num() / 2] * 1000.0;
        P95Milliseconds =
            Sorted[FMath::Clamp(FMath::CeilToInt32(Sorted.Num() * 0.95) - 1, 0, Sorted.Num() - 1)]
            * 1000.0;
        Fps = Total > 0.0 ? Sorted.Num() / Total : 0.0;
    }
};

/** Writes one JSON evidence file next to the peer's result. */
void WriteMtoUEvidence(const FString& Path, const TSharedRef<FJsonObject>& Value)
{
    FString Text;
    FJsonSerializer::Serialize(Value, TJsonWriterFactory<>::Create(&Text));
    FFileHelper::SaveStringToFile(Text, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUMayaCharacterPartsHostTest,
    "MtoUOptIn.Source.MayaCharacterPartsHost",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUMayaCharacterPartsHostTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FString Fixture, Mayapy, Peer, Evidence;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUCharacterPartsFixture="), Fixture))
    {
        AddError(TEXT("Cross-host character-parts acceptance requires "
            "-MtoUCharacterPartsFixture=<json> with binding/scene/root/poses, "
            "-MtoUMayapy=, -MtoUCharacterPeer= and -MtoUEvidence=."));
        return false;
    }
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUMayapy="), Mayapy)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUCharacterPeer="), Peer)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUEvidence="), Evidence)
        || !FPaths::FileExists(Mayapy) || !FPaths::FileExists(Peer)
        || !FPaths::FileExists(Fixture))
    {
        AddError(TEXT("Host acceptance requires existing fixture, mayapy and peer paths plus an evidence directory."));
        return false;
    }
    const bool bPartsDisabled = FParse::Param(FCommandLine::Get(), TEXT("MtoUCharacterPartsDisabled"));
    int32 RealtimeFrames = 30;
    FParse::Value(FCommandLine::Get(), TEXT("MtoURealtimeFrames="), RealtimeFrames);
    RealtimeFrames = FMath::Clamp(RealtimeFrames, 5, 600);

    FString FixtureText;
    TSharedPtr<FJsonObject> FixtureObject;
    TestTrue(TEXT("character fixture loads"),
        FFileHelper::LoadFileToString(FixtureText, *Fixture)
        && FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(FixtureText), FixtureObject)
        && FixtureObject.IsValid());
    if (!FixtureObject.IsValid())
    {
        return false;
    }
    bool bSynthetic = false;
    FixtureObject->TryGetBoolField(TEXT("synthetic_secondary_bones"), bSynthetic);
    UMtoULiveLinkBinding* Original = nullptr;
    if (bSynthetic)
    {
        Original = NewObject<UMtoULiveLinkBinding>();
        auto* Base = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
        if (!TestNotNull(TEXT("synthetic cube loads"), Base)) { return false; }
        auto* Skeleton = DuplicateObject<USkeleton>(Base->GetSkeleton(), Original);
        Original->SkeletalMesh = DuplicateObject<USkeletalMesh>(Base, Original);
        Original->SkeletalMesh->SetSkeleton(Skeleton);
        auto* Head = DuplicateObject<USkeletalMesh>(Base, Original);
        Head->SetSkeleton(Skeleton);
        FReferenceSkeleton HeadRef = Base->GetRefSkeleton();
        {
            FReferenceSkeletonModifier Modifier(HeadRef, nullptr);
            Modifier.Add(FMeshBoneInfo(TEXT("UnusedExport"), TEXT("UnusedExport"), 0), FTransform::Identity);
        }
        Head->SetRefSkeleton(HeadRef);
        Head->CalculateInvRefMatrices();
        auto* Coat = DuplicateObject<USkeletalMesh>(Base, Original);
        Coat->SetSkeleton(Skeleton);
        FReferenceSkeleton CoatRef;
        {
            FReferenceSkeletonModifier Modifier(CoatRef, nullptr);
            Modifier.Add(Base->GetRefSkeleton().GetRefBoneInfo()[0], Base->GetRefSkeleton().GetRefBonePose()[0]);
            Modifier.Add(FMeshBoneInfo(TEXT("ClothTip"), TEXT("ClothTip"), 0), Base->GetRefSkeleton().GetRefBonePose()[1]);
        }
        Coat->SetRefSkeleton(CoatRef);
        Coat->CalculateInvRefMatrices();
        Skeleton->MergeAllBonesToBoneTree(Coat);
        AddUniformMorph(*Head, TEXT("HeadOnly"), FVector3f(0, 1, 0));
        AddUniformMorph(*Original->SkeletalMesh, TEXT("Shared"), FVector3f(1, 0, 0));
        AddUniformMorph(*Coat, TEXT("Shared"), FVector3f(1, 0, 0));
        AddCharacterPart(*Original, TEXT("Head"), Head);
        AddCharacterPart(*Original, TEXT("Coat"), Coat);
        const auto Composition = FMtoUCharacterComposition::Resolve(Original);
        TestTrue(TEXT("synthetic composition resolves"), Composition.IsUsable());
        TArray<TSharedPtr<FJsonValue>> Bones;
        auto Reader = TJsonReaderFactory<>::Create(TEXT("[") + ReferenceSkeletonBonesJson(Composition.RequiredSkeleton) + TEXT("]"));
        FJsonSerializer::Deserialize(Reader, Bones);
        FixtureObject->SetArrayField(TEXT("synthetic_bones"), Bones);
        FixtureObject->SetStringField(TEXT("root"), TEXT("|Group|") + Composition.RequiredSkeleton.GetBoneName(0).ToString());
    }
    else
    {
        Original = LoadObject<UMtoULiveLinkBinding>(nullptr, *FixtureObject->GetStringField(TEXT("binding")));
    }
    TestNotNull(TEXT("character Binding loads"), Original);
    if (!Original || !Original->SkeletalMesh)
    {
        return false;
    }
    UMtoULiveLinkBinding* Binding = DuplicateObject<UMtoULiveLinkBinding>(
        Original, GetTransientPackage());
    // A production outfit can be tested without editing the owner's Binding.
    // The same transient fixture overrides are used by the rendered acceptance.
    if (FixtureObject->HasField(TEXT("primary_mesh")))
    {
        const FString Path = FixtureObject->GetStringField(TEXT("primary_mesh"));
        Binding->SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, *Path);
        if (!TestNotNull(TEXT("fixture Primary Driver loads"), Binding->SkeletalMesh.Get()))
        { AddError(Path); return false; }
    }
    if (FixtureObject->HasField(TEXT("parts")))
    {
        Binding->AdditionalParts.Reset();
        for (const TSharedPtr<FJsonValue>& Value : FixtureObject->GetArrayField(TEXT("parts")))
        {
            const TSharedPtr<FJsonObject> PartValue = Value->AsObject();
            if (!PartValue) { AddError(TEXT("Fixture part must be an object")); return false; }
            FMtoUCharacterPart& Part = Binding->AdditionalParts.AddDefaulted_GetRef();
            Part.PartName = PartValue->GetStringField(TEXT("name"));
            const FString Path = PartValue->GetStringField(TEXT("mesh"));
            Part.SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, *Path);
            Part.bEnabled = !PartValue->HasField(TEXT("enabled"))
                || PartValue->GetBoolField(TEXT("enabled"));
            if (!TestNotNull(TEXT("fixture Additional Part loads"), Part.SkeletalMesh.Get()))
            { AddError(Path); return false; }
        }
        Binding->EnsureCharacterPartIds();
    }
    int32 EnabledParts = 0;
    for (FMtoUCharacterPart& Part : Binding->AdditionalParts)
    {
        if (bPartsDisabled)
        {
            Part.bEnabled = false;
        }
        EnabledParts += Part.bEnabled ? 1 : 0;
    }
    AddInfo(FString::Printf(TEXT("Measured configuration: primary + %d enabled part(s)"),
        EnabledParts));
    TestTrue(TEXT("the fixture exercises a split character"), Binding->AdditionalParts.Num() >= 2);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World || !GEngine)
    {
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
    TestNotNull(TEXT("character parts binding actor is created"), Actor);
    if (!Actor)
    {
        return false;
    }
    Actor->SetBinding(Binding);
    Actor->PostRegisterAllComponents();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestEqual(TEXT("every enabled part has a display component"),
        Actor->GetCharacterPartComponents().Num(), EnabledParts);

    ILiveLinkClient& LiveLinkClient = IModularFeatures::Get().GetModularFeature<ILiveLinkClient>(
        ILiveLinkClient::ModularFeatureName);
    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    const FLiveLinkSubjectKey SubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));
    TestTrue(TEXT("source reaches listening state"),
        WaitForStatus(Source, TEXT("Listening on")));

    IFileManager::Get().MakeDirectory(*Evidence, true);
    const FString ResultPath = FPaths::Combine(Evidence, TEXT("character-parts-peer.json"));
    const FString CommandPath = FPaths::Combine(Evidence, TEXT("character-parts-command.json"));
    FixtureObject->SetNumberField(TEXT("port"), Port);
    FixtureObject->SetStringField(TEXT("command"), CommandPath);
    const FString RuntimeFixture = FPaths::Combine(Evidence, TEXT("character-parts-fixture.json"));
    WriteMtoUEvidence(RuntimeFixture, FixtureObject.ToSharedRef());
    FFileHelper::SaveStringToFile(TEXT("{}"), *CommandPath);
    FFileHelper::SaveStringToFile(TEXT("{\"phase\":\"starting\"}"), *ResultPath);
    const FString PeerArgs = FString::Printf(
        TEXT("\"%s\" --fixture \"%s\" --result \"%s\""), *Peer, *RuntimeFixture, *ResultPath);
    FProcHandle Process = FPlatformProcess::CreateProc(
        *Mayapy, *PeerArgs, false, true, true, nullptr, 0, nullptr, nullptr);
    TestTrue(TEXT("real Maya process starts"), Process.IsValid());
    if (!Process.IsValid())
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    int32 CommandId = 0;
    FString CachedPhase;
    const auto ReadResult = [&ResultPath]()
    {
        FString Text;
        TSharedPtr<FJsonObject> Value;
        if (FFileHelper::LoadFileToString(Text, *ResultPath))
        {
            FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Value);
        }
        return Value;
    };
    const auto SendCommand = [&](const TCHAR* Action, int32 Pose = 0, const TCHAR* Workflow = TEXT(""))
    {
        TSharedPtr<FJsonObject> Command = MakeShared<FJsonObject>();
        Command->SetNumberField(TEXT("id"), ++CommandId);
        Command->SetStringField(TEXT("action"), Action);
        Command->SetNumberField(TEXT("pose"), Pose);
        Command->SetStringField(TEXT("workflow"), Workflow);
        WriteMtoUEvidence(CommandPath, Command.ToSharedRef());
    };
    const auto PeerResult = [&](int32 ExpectedId)
    {
        const TSharedPtr<FJsonObject> Result = ReadResult();
        int32 Id = INDEX_NONE;
        return Result.IsValid() && Result->TryGetNumberField(TEXT("id"), Id) && Id == ExpectedId
            ? Result
            : TSharedPtr<FJsonObject>();
    };

    /** Advances the peer, the source and the displayed character together. */
    const auto PumpAll = [&]()
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        World->Tick(LEVELTICK_All, 1.0f / 60.0f);
        for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : Actor->GetCharacterPartComponents())
        {
            if (Part && Part->IsRegistered() && Part->GetSkeletalMeshAsset())
            {
                Part->TickAnimation(1.0f / 60.0f, false);
                Part->RefreshBoneTransforms();
            }
        }
        USkeletalMeshComponent* Primary = Actor->GetSkeletalMeshComponent();
        Primary->TickAnimation(1.0f / 60.0f, false);
        Primary->RefreshBoneTransforms();
    };

    const bool bPeerLoaded = PollUntil([&]()
    {
        const TSharedPtr<FJsonObject> Result = ReadResult();
        FString Phase;
        return Result.IsValid() && Result->TryGetStringField(TEXT("phase"), Phase)
            && (Phase == TEXT("loaded") || Phase == TEXT("failed"));
    }, 600.0);
    const auto LoadedResult = ReadResult();
    const bool bLoadedWithoutError = bPeerLoaded && LoadedResult.IsValid() && !LoadedResult->HasField(TEXT("error"));
    TestTrue(TEXT("Maya peer loads the character"), bLoadedWithoutError);
    if (!bLoadedWithoutError)
    {
        if (LoadedResult.IsValid() && LoadedResult->HasField(TEXT("error"))) { AddError(LoadedResult->GetStringField(TEXT("error"))); }
        FPlatformProcess::TerminateProc(Process, true);
        FPlatformProcess::CloseProc(Process);
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    SendCommand(TEXT("connect"), 0, TEXT("animation"));
    const bool bConnected = PollUntil([&]()
    {
        // The Game Thread owns negotiation: keep pumping while Maya connects.
        PumpAll();
        return PeerResult(CommandId).IsValid();
    }, 300.0);
    TestTrue(TEXT("Maya connects the composed character"), bConnected);
    const TSharedPtr<FJsonObject> ConnectResult = PeerResult(CommandId);
    const int32 PublishedBones = ConnectResult.IsValid()
        && ConnectResult->HasField(TEXT("bones"))
        ? ConnectResult->GetArrayField(TEXT("bones")).Num()
        : 0;
    AddInfo(FString::Printf(TEXT("Maya published %d nodes for %d displayed parts"),
        PublishedBones, EnabledParts));
    TestTrue(TEXT("Maya publishes the complete production hierarchy"),
        PublishedBones >= Binding->SkeletalMesh->GetRefSkeleton().GetNum());

    // One pose drives bones and BlendShapes; the whole composed character must
    // follow it, and every part must agree with the Primary bone for bone.
    TSet<FName> DrivenMorphs;
    bool DrivingDisabled = true;
    const auto VerifyComposedPose = [&](const TCHAR* Stage)
    {
        PumpAll();
        FLiveLinkSubjectFrameData Frame;
        if (!TestTrue(FString::Printf(TEXT("%s: streamed frame is evaluable"), Stage),
                LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                    SubjectKey, ULiveLinkAnimationRole::StaticClass(), Frame)))
        {
            return false;
        }
        const FLiveLinkSkeletonStaticData* Static = Frame.StaticData.Cast<FLiveLinkSkeletonStaticData>();
        const FLiveLinkAnimationFrameData* Animation = Frame.FrameData.Cast<FLiveLinkAnimationFrameData>();
        if (!Static || !Animation)
        {
            AddError(FString::Printf(TEXT("%s: streamed frame is incomplete"), Stage));
            return false;
        }
        // Published component-space pose, accumulated exactly like the target.
        TArray<FTransform> Published;
        Published.SetNum(Animation->Transforms.Num());
        for (int32 Index = 0; Index < Animation->Transforms.Num(); ++Index)
        {
            const int32 Parent = Static->BoneParents.IsValidIndex(Index)
                ? Static->BoneParents[Index] : INDEX_NONE;
            Published[Index] = Parent == INDEX_NONE
                ? Animation->Transforms[Index]
                : Animation->Transforms[Index] * Published[Parent];
        }
        USkeletalMeshComponent* Primary = Actor->GetSkeletalMeshComponent();
        const TArray<FTransform>& PrimaryPose = Primary->GetComponentSpaceTransforms();
        double MaxPrimaryError = 0.0;
        double MaxPartError = 0.0;
        FString WorstPrimaryBone;
        FString WorstPartBone;
        int32 ComparedBones = 0;
        int32 PartComparisons = 0;
        for (int32 Index = 0; Index < Animation->Transforms.Num(); ++Index)
        {
            const FName BoneName = Static->BoneNames[Index];
            const int32 PrimaryIndex = Primary->GetBoneIndex(BoneName);
            if (PrimaryIndex == INDEX_NONE || !PrimaryPose.IsValidIndex(PrimaryIndex))
            {
                continue;
            }
            ++ComparedBones;
            const double PrimaryError = FVector::Distance(
                Published[Index].GetTranslation(), PrimaryPose[PrimaryIndex].GetTranslation());
            if (PrimaryError > MaxPrimaryError)
            {
                MaxPrimaryError = PrimaryError;
                WorstPrimaryBone = BoneName.ToString();
            }
        }
        // A part may keep its own reference pose and its own extra bones, so
        // the displayed part is compared against what the stream dictates for
        // the part's own hierarchy: the published local transform for a name
        // the stream carries, and the part's own reference pose for every other
        // bone, accumulated exactly like the Live Link pose node does.
        TMap<FName, FTransform> PublishedLocals;
        for (int32 Index = 0; Index < Animation->Transforms.Num(); ++Index)
        {
            PublishedLocals.Add(Static->BoneNames[Index], Animation->Transforms[Index]);
        }
        for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : Actor->GetCharacterPartComponents())
        {
            if (!Part || !Part->GetSkeletalMeshAsset())
            {
                continue;
            }
            const FReferenceSkeleton& PartSkeleton = Part->GetSkeletalMeshAsset()->GetRefSkeleton();
            const TArray<FTransform>& PartPose = Part->GetComponentSpaceTransforms();
            // Only bones the part actually deforms with, plus their ancestors,
            // are evaluated by the animation system; a production mesh keeps
            // the rest of its reference skeleton unevaluated.
            TSet<int32> DeformingBones;
            if (const FSkeletalMeshRenderData* Data =
                    Part->GetSkeletalMeshAsset()->GetResourceForRendering())
            {
                for (const FSkeletalMeshLODRenderData& LOD : Data->LODRenderData)
                {
                    for (const FSkelMeshRenderSection& Section : LOD.RenderSections)
                    {
                        for (const uint16 Bone : Section.BoneMap)
                        {
                            const int32 SkeletonBone = Bone < PartSkeleton.GetNum() ? Bone : INDEX_NONE;
                            for (int32 Index = SkeletonBone; Index != INDEX_NONE;
                                 Index = PartSkeleton.GetParentIndex(Index))
                            {
                                DeformingBones.Add(Index);
                            }
                        }
                    }
                }
            }
            TArray<FTransform> Expected;
            Expected.SetNum(PartSkeleton.GetNum());
            for (int32 BoneIndex = 0; BoneIndex < PartSkeleton.GetNum(); ++BoneIndex)
            {
                const FName Name = PartSkeleton.GetBoneName(BoneIndex);
                const FTransform* Streamed = PublishedLocals.Find(Name);
                const FTransform Local = Streamed
                    ? *Streamed
                    : PartSkeleton.GetRefBonePose()[BoneIndex];
                const int32 Parent = PartSkeleton.GetParentIndex(BoneIndex);
                Expected[BoneIndex] = Parent == INDEX_NONE ? Local : Local * Expected[Parent];
                if (!DeformingBones.Contains(BoneIndex) || !PartPose.IsValidIndex(BoneIndex))
                {
                    continue;
                }
                ++PartComparisons;
                const double PartError = FVector::Distance(
                    Expected[BoneIndex].GetTranslation(), PartPose[BoneIndex].GetTranslation());
                if (PartError > MaxPartError)
                {
                    MaxPartError = PartError;
                    WorstPartBone = Name.ToString();
                }
            }
        }
        // Every driven Morph must reach each displayed mesh that owns the name,
        // including a name only a part owns, and reach it with one value.
        int32 OwningMeshes = 0;
        int32 DrivenNames = 0;
        int32 DrivenNamesWithValue = 0;
        double MaxMorphError = 0.0;
        for (const FName Driven : DrivenMorphs)
        {
            const int32 PublishedIndex = Static->PropertyNames.IndexOfByKey(Driven);
            const float PublishedValue = PublishedIndex != INDEX_NONE
                && Animation->PropertyValues.IsValidIndex(PublishedIndex)
                ? Animation->PropertyValues[PublishedIndex]
                : 0.0f;
            ++DrivenNames;
            DrivenNamesWithValue += FMath::IsNearlyZero(PublishedValue) ? 0 : 1;
            TArray<USkeletalMeshComponent*> Owners;
            if (Primary->GetSkeletalMeshAsset()
                && Primary->GetSkeletalMeshAsset()->FindMorphTarget(Driven))
            {
                Owners.Add(Primary);
            }
            for (const TObjectPtr<UMtoUCharacterPartComponent>& Part :
                    Actor->GetCharacterPartComponents())
            {
                if (Part && Part->GetSkeletalMeshAsset()
                    && Part->GetSkeletalMeshAsset()->FindMorphTarget(Driven))
                {
                    Owners.Add(Part);
                }
            }
            TestTrue(FString::Printf(TEXT("%s: '%s' has an owning mesh"),
                    Stage, *Driven.ToString()), !Owners.IsEmpty());
            for (USkeletalMeshComponent* Owner : Owners)
            {
                float Value = 0.0f;
                const bool bOwned = Owner->GetCurveValue(Driven, 0.0f, Value);
                AddInfo(FString::Printf(
                    TEXT("%s: morph '%s' on %s: published %.3f, evaluated %s %.3f"),
                    Stage, *Driven.ToString(), *Owner->GetName(), PublishedValue,
                    bOwned ? TEXT("yes") : TEXT("no"), Value));
                if (bOwned)
                {
                    MaxMorphError = FMath::Max(
                        MaxMorphError, FMath::Abs(double(Value) - PublishedValue));
                }
                ++OwningMeshes;
            }
        }
        AddInfo(FString::Printf(
            TEXT("%s: %d bones compared, primary error %.6g cm ('%s'), part error %.6g cm ('%s'), ")
            TEXT("%d owning meshes over %d driven morphs (%d carrying a value), morph error %.6g"),
            Stage, ComparedBones, MaxPrimaryError, *WorstPrimaryBone, MaxPartError,
            *WorstPartBone, OwningMeshes, DrivenNames, DrivenNamesWithValue, MaxMorphError));
        TestTrue(FString::Printf(TEXT("%s: displayed Primary follows the published pose"), Stage),
            ComparedBones > 0 && MaxPrimaryError < 0.1);
        TestTrue(FString::Printf(TEXT("%s: every displayed part follows the Primary"), Stage),
            EnabledParts == 0 || (PartComparisons > 0 && MaxPartError < 0.1));
        TestTrue(FString::Printf(TEXT("%s: every driven Morph reaches its owning meshes"), Stage),
            DrivingDisabled || (DrivenNamesWithValue == DrivenNames && MaxMorphError < 1.e-3));
        return ComparedBones > 0 && MaxPrimaryError < 0.1 && MaxPartError < 0.1
            && MaxMorphError < 1.e-3;
    };

    // Drive one Morph that only a part owns and one that several displayed
    // meshes own, chosen from the accepted set so nothing is hardcoded.
    USkeletalMeshComponent* const PrimaryComponent = Actor->GetSkeletalMeshComponent();
    TMap<FName, float> Candidates;
    {
        FLiveLinkSubjectFrameData PreFrame;
        LiveLinkClient.EvaluateFrameFromSource_AnyThread(
            SubjectKey, ULiveLinkAnimationRole::StaticClass(), PreFrame);
        const FLiveLinkSkeletonStaticData* PreStatic =
            PreFrame.StaticData.Cast<FLiveLinkSkeletonStaticData>();
        FName PartOnly;
        FName Shared;
        if (PreStatic)
        {
            for (const FName Name : PreStatic->PropertyNames)
            {
                const bool bPrimaryOwns = PrimaryComponent->GetSkeletalMeshAsset()
                    && PrimaryComponent->GetSkeletalMeshAsset()->FindMorphTarget(Name);
                bool bPartOwns = false;
                for (const TObjectPtr<UMtoUCharacterPartComponent>& Part :
                        Actor->GetCharacterPartComponents())
                {
                    bPartOwns = bPartOwns || (Part && Part->GetSkeletalMeshAsset()
                        && Part->GetSkeletalMeshAsset()->FindMorphTarget(Name));
                }
                if (bPartOwns && !bPrimaryOwns && PartOnly.IsNone())
                {
                    PartOnly = Name;
                }
                if (bPartOwns && bPrimaryOwns && Shared.IsNone())
                {
                    Shared = Name;
                }
            }
        }
        if (!PartOnly.IsNone())
        {
            Candidates.Add(PartOnly, 0.55f);
        }
        if (!Shared.IsNone())
        {
            Candidates.Add(Shared, 0.35f);
        }
        AddInfo(FString::Printf(
            TEXT("accepted Morphs: %d; part-only candidate '%s'; shared candidate '%s'"),
            PreStatic ? PreStatic->PropertyNames.Num() : 0,
            PartOnly.IsNone() ? TEXT("<none>") : *PartOnly.ToString(),
            Shared.IsNone() ? TEXT("<none>") : *Shared.ToString()));
    }
    DrivingDisabled = Candidates.IsEmpty();
    for (const TPair<FName, float>& Candidate : Candidates)
    {
        TSharedPtr<FJsonObject> Command = MakeShared<FJsonObject>();
        Command->SetNumberField(TEXT("id"), ++CommandId);
        Command->SetStringField(TEXT("action"), TEXT("alias"));
        Command->SetStringField(TEXT("alias"), Candidate.Key.ToString());
        Command->SetNumberField(TEXT("value"), Candidate.Value);
        WriteMtoUEvidence(CommandPath, Command.ToSharedRef());
        const bool bDriven = PollUntil([&]()
        {
            PumpAll();
            return PeerResult(CommandId).IsValid();
        }, 120.0);
        TestTrue(FString::Printf(TEXT("Maya drives accepted Morph '%s'"),
            *Candidate.Key.ToString()), bDriven);
        if (bDriven)
        {
            DrivenMorphs.Add(Candidate.Key);
        }
    }

    SendCommand(TEXT("pose"), 0);
    const bool bPosed = PollUntil([&]()
    {
        PumpAll();
        return PeerResult(CommandId).IsValid();
    }, 300.0);
    TestTrue(TEXT("Maya applies the composed pose"), bPosed);
    // The driven BlendShapes travel with the next streamed frames; wait until
    // the subject carries them before judging the composed character.
    if (!DrivenMorphs.IsEmpty())
    {
        const bool bDriven = PollUntil([&]()
        {
            PumpAll();
            FLiveLinkSubjectFrameData DrivenFrame;
            if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                    SubjectKey, ULiveLinkAnimationRole::StaticClass(), DrivenFrame))
            {
                return false;
            }
            const FLiveLinkSkeletonStaticData* DrivenStatic =
                DrivenFrame.StaticData.Cast<FLiveLinkSkeletonStaticData>();
            const FLiveLinkAnimationFrameData* DrivenAnimation =
                DrivenFrame.FrameData.Cast<FLiveLinkAnimationFrameData>();
            if (!DrivenStatic || !DrivenAnimation)
            {
                return false;
            }
            for (const FName Driven : DrivenMorphs)
            {
                const int32 Index = DrivenStatic->PropertyNames.IndexOfByKey(Driven);
                if (Index == INDEX_NONE || !DrivenAnimation->PropertyValues.IsValidIndex(Index)
                    || FMath::IsNearlyZero(DrivenAnimation->PropertyValues[Index]))
                {
                    return false;
                }
            }
            return true;
        }, 60.0);
        TestTrue(TEXT("Maya streams the driven BlendShape values"), bDriven);
    }
    const bool bRealtimeComposed = VerifyComposedPose(TEXT("realtime"));

    // Real-time cost of the composed character on the Game Thread: retarget,
    // Live Link publication and the animation evaluation of every displayed
    // mesh, measured over the same scene and frame range for both configurations.
    FMtoUTimingSummary Realtime;
    for (int32 Frame = 0; Frame < RealtimeFrames; ++Frame)
    {
        const double Start = FPlatformTime::Seconds();
        PumpAll();
        Realtime.Samples.Add(FPlatformTime::Seconds() - Start);
    }
    Realtime.Finalize();
    AddInfo(FString::Printf(
        TEXT("realtime Game Thread frame cost: mean %.3f ms, median %.3f ms, p95 %.3f ms (%.1f fps)"),
        Realtime.MeanMilliseconds, Realtime.MedianMilliseconds, Realtime.P95Milliseconds,
        Realtime.Fps));

    // Cached Playback through the production Maya controller and actor:
    // capture, upload, actor play/stop/replay, clear, return to live preview.
    // Applied cached frames are observed on the Game Thread so the local
    // replay rate is measured here, not only reported by Maya.
    TArray<double> CachedFrameSeconds;
    TArray<FVector> CachedRoots;
    FMtoUSessionIsolationTestAccess::ObserveApplied(*Source,
        [&](uint64, const FMtoUFrameMessage& Frame)
        {
            CachedFrameSeconds.Add(FPlatformTime::Seconds());
            if (!Frame.Transforms.IsEmpty())
            {
                CachedRoots.Add(Frame.Transforms[0].Translation);
            }
        });
    SendCommand(TEXT("cache_upload"));
    const bool bCacheUploaded = PollUntil([&]()
    {
        PumpAll();
        const TSharedPtr<FJsonObject> Result = PeerResult(CommandId);
        if (!Result.IsValid() || !Result->TryGetStringField(TEXT("phase"), CachedPhase))
        {
            return false;
        }
        return CachedPhase == TEXT("ready");
    }, 600.0);
    TestTrue(TEXT("Maya captures and uploads the animation cache to Ready"), bCacheUploaded);
    TestEqual(TEXT("UE waits for the actor playback action"),
        Source->GetActorCachePlaybackView(*Actor).State, EMtoUCacheState::Ready);
    const TSharedPtr<FJsonObject> CacheResult = PeerResult(CommandId);
    int32 CachedFrames = 0;
    if (CacheResult.IsValid() && CacheResult->HasField(TEXT("cache_summary")))
    {
        // The Maya cache summary is (capture_start, capture_end, frame_count,
        // scene_fps, capture_time).
        const TArray<TSharedPtr<FJsonValue>>& Summary =
            CacheResult->GetArrayField(TEXT("cache_summary"));
        double SceneFps = 0.0;
        if (Summary.Num() >= 4)
        {
            CachedFrames = FMath::RoundToInt32(Summary[2]->AsNumber());
            SceneFps = Summary[3]->AsNumber();
        }
        AddInfo(FString::Printf(TEXT("Maya cache: %d frames at %.3f fps"), CachedFrames, SceneFps));
    }
    TestTrue(TEXT("UE actor starts the uploaded animation cache"),
        Source->StartActorCachedPlayback(*Actor));
    const bool bCachePlayed = PollUntil([&]()
    {
        PumpAll();
        return Source->GetActorCachePlaybackView(*Actor).State == EMtoUCacheState::Completed;
    }, 300.0);
    TestTrue(TEXT("UE completes the Maya-uploaded animation cache"), bCachePlayed);
    // One frame is held on entry, so the captured frames plus that hold are
    // what a correct local replay applies.
    TestTrue(TEXT("Unreal applies the captured frames locally"),
        CachedFrames > 0 && CachedFrameSeconds.Num() >= CachedFrames);
    const int32 PlayFrames = CachedFrameSeconds.Num();
    double PlaySeconds = 0.0;
    if (CachedFrameSeconds.Num() >= 2)
    {
        PlaySeconds = CachedFrameSeconds.Last() - CachedFrameSeconds[0];
    }
    AddInfo(FString::Printf(
        TEXT("cached playback: %d applied frames in %.3f s (%.1f fps)"),
        PlayFrames, PlaySeconds,
        PlaySeconds > 0.0 ? (PlayFrames - 1) / PlaySeconds : 0.0));
    const int32 CachedRootCount = CachedRoots.Num();
    VerifyComposedPose(TEXT("cached playback"));

    TestTrue(TEXT("UE actor starts retained cache again"),
        Source->StartActorCachedPlayback(*Actor));
    const bool bCacheReplayed = PollUntil([&]()
    {
        PumpAll();
        return Source->GetActorCachePlaybackView(*Actor).State == EMtoUCacheState::Completed;
    }, 300.0);
    TestTrue(TEXT("UE replays the retained cache"), bCacheReplayed);
    TestTrue(TEXT("replaying the cache applies further frames"),
        CachedRoots.Num() > CachedRootCount);
    VerifyComposedPose(TEXT("cached replay"));

    const int32 ReplayFrames = CachedFrameSeconds.Num() - PlayFrames;
    double ReplaySeconds = 0.0;
    if (CachedFrameSeconds.Num() - PlayFrames >= 2)
    {
        ReplaySeconds = CachedFrameSeconds.Last()
            - CachedFrameSeconds[PlayFrames];
    }
    AddInfo(FString::Printf(
        TEXT("cached replay: %d applied frames in %.3f s (%.1f fps)"),
        ReplayFrames, ReplaySeconds,
        ReplaySeconds > 0.0 ? (ReplayFrames - 1) / ReplaySeconds : 0.0));

    TestTrue(TEXT("UE actor starts a third retained play"),
        Source->StartActorCachedPlayback(*Actor));
    const int32 BeforeStoppedPlay = CachedRoots.Num();
    TestTrue(TEXT("third play applies a pose before stop"), PollUntil([&]()
    {
        PumpAll();
        return CachedRoots.Num() > BeforeStoppedPlay;
    }, 60.0));
    TestTrue(TEXT("UE actor stops its local playback"),
        Source->StopActorCachedPlayback(*Actor));
    const bool bCacheStopped = PollUntil([&]()
    {
        PumpAll();
        return Source->GetActorCachePlaybackView(*Actor).State == EMtoUCacheState::Stopped;
    }, 60.0);
    TestTrue(TEXT("UE keeps the stopped cache"), bCacheStopped);
    VerifyComposedPose(TEXT("cached stop"));

    SendCommand(TEXT("cache_live"));
    const bool bBackToLive = PollUntil([&]()
    {
        PumpAll();
        const TSharedPtr<FJsonObject> Result = PeerResult(CommandId);
        return Result.IsValid() && Result->GetStringField(TEXT("phase")) == TEXT("realtime");
    }, 300.0);
    TestTrue(TEXT("Maya clears the cache and returns to live preview"), bBackToLive);
    const int32 FramesBeforeLivePose = CachedFrameSeconds.Num();
    SendCommand(TEXT("pose"), 0);
    TestTrue(TEXT("Maya re-applies a live pose"),
        PollUntil([&]()
        {
            PumpAll();
            return PeerResult(CommandId).IsValid();
        }, 300.0));
    const bool bLiveComposed = VerifyComposedPose(TEXT("returned live"));
    TestTrue(TEXT("live preview resumes with the composed character"),
        bLiveComposed && bRealtimeComposed);

    SendCommand(TEXT("stop"));
    const bool bStopped = PollUntil([&]()
    {
        PumpAll();
        return PeerResult(CommandId).IsValid();
    }, 300.0);
    TestTrue(TEXT("Maya peer stops the acceptance session"), bStopped);
    if (FPlatformProcess::IsProcRunning(Process))
    {
        FPlatformProcess::TerminateProc(Process, true);
    }
    FPlatformProcess::CloseProc(Process);

    TSharedPtr<FJsonObject> Report = MakeShared<FJsonObject>();
    Report->SetStringField(TEXT("binding"), FixtureObject->GetStringField(TEXT("binding")));
    Report->SetBoolField(TEXT("parts_disabled"), bPartsDisabled);
    Report->SetNumberField(TEXT("enabled_parts"), EnabledParts);
    Report->SetNumberField(TEXT("published_nodes"), PublishedBones);
    Report->SetNumberField(TEXT("realtime_frames"), Realtime.Samples.Num());
    Report->SetNumberField(TEXT("realtime_mean_ms"), Realtime.MeanMilliseconds);
    Report->SetNumberField(TEXT("realtime_median_ms"), Realtime.MedianMilliseconds);
    Report->SetNumberField(TEXT("realtime_p95_ms"), Realtime.P95Milliseconds);
    Report->SetNumberField(TEXT("realtime_fps"), Realtime.Fps);
    Report->SetNumberField(TEXT("cache_frames"), CachedFrames);
    Report->SetNumberField(TEXT("cache_play_frames"), PlayFrames);
    Report->SetNumberField(TEXT("cache_play_seconds"), PlaySeconds);
    Report->SetNumberField(TEXT("cache_play_fps"),
        PlaySeconds > 0.0 ? (PlayFrames - 1) / PlaySeconds : 0.0);
    Report->SetNumberField(TEXT("cache_replay_frames"), ReplayFrames);
    Report->SetNumberField(TEXT("cache_replay_seconds"), ReplaySeconds);
    Report->SetNumberField(TEXT("cache_replay_fps"),
        ReplaySeconds > 0.0 ? (ReplayFrames - 1) / ReplaySeconds : 0.0);
    WriteMtoUEvidence(FPaths::Combine(Evidence, TEXT("parts-host-report.json")),
        Report.ToSharedRef());
    AddInfo(TEXT("Cross-host character-parts acceptance complete: ")
        + FPaths::Combine(Evidence, TEXT("parts-host-report.json")));

    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

// ---------------------------------------------------------------------------
// Protocol v10 linkage: pairing, mode transitions, pose groups and evidence.
// ---------------------------------------------------------------------------

namespace
{
/** One complete pose group answering one target. */
FString LinkageGroupJson(
    const FString& EvalId,
    int32 SampleSerial,
    int32 SessionId,
    int32 SetRevision,
    int32 ModeRevision,
    int32 SpaceRevision,
    double DisplayFrame,
    const FString& PoseTransforms,
    int32 CurveCount,
    double CurveValue = 0.5)
{
    FString Curves = TEXT("[");
    for (int32 Index = 0; Index < CurveCount; ++Index)
    {
        if (Index > 0)
        {
            Curves += TEXT(",");
        }
        Curves += FString::Printf(TEXT("%.3f"), CurveValue);
    }
    Curves += TEXT("]");
    return FString::Printf(
        TEXT("{\"type\":\"group\",\"session_id\":%d,\"set_revision\":%d,"
             "\"mode_revision\":%d,\"space_revision\":%d,\"eval_id\":\"%s\","
             "\"transport_serial\":%d,\"sample_serial\":%d,"
             "\"objects\":[{\"object_id\":\"character\",\"transforms\":[%s],\"curves\":%s}],"
             "\"camera\":{\"focal_length_mm\":35.0},"
             "\"time\":{\"maya_frame\":%.3f,\"ue_display_frame\":%.3f}}"),
        SessionId,
        SetRevision,
        ModeRevision,
        SpaceRevision,
        *EvalId,
        SampleSerial,
        SampleSerial,
        *PoseTransforms,
        *Curves,
        DisplayFrame,
        DisplayFrame);
}

/** Pose rows (ten numbers each) of a reference skeleton. */
FString PoseTransformsJson(const FReferenceSkeleton& Skeleton)
{
    FString Text;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        if (Index > 0)
        {
            Text += TEXT(",");
        }
        Text += TransformJson(Skeleton.GetRefBonePose()[Index]);
    }
    return Text;
}

/** The greeting the Maya client opens a connection with. */
TArray<uint8> LinkageHelloPacket(const FString& Permit = FString())
{
    const FString RestartField = Permit.IsEmpty() ? FString()
        : FString::Printf(TEXT(",\"restart_token\":\"%s\""), *Permit);
    return Packet(FString::Printf(
        TEXT("{\"type\":\"hello\"," MTOU_PROTOCOL_VERSION_FIELD ",\"maya_subject_id\":\"automation-subject\",\"host\":\"maya\",\"maya_version\":\"2024\","
             "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1.0,\"fps\":24.0},"
             "\"capabilities\":{\"linkage\":true,\"cache\":true,\"model\":true}%s}"), *RestartField));
}

/**
 * Persistent reply reader: one decoder across calls so a partial packet is
 * never lost, and every reply of another type is recorded instead of dropped.
 */
struct FMtoULinkageReplyReader
{
    FMtoUFrameDecoder Decoder;
    TArray<FString> OtherTypes;
    // The payloads of OtherTypes, so a step can still find a reply that
    // arrived while it waited for another one.
    TArray<TArray<uint8>> OtherPayloads;
    // A read can carry several replies (the runtime answers a group with the
    // application evidence and, in the same update, the next camera/time
    // target). Messages that are not the one being awaited are queued by type
    // instead of dropped, so a later Next() still finds them; without this the
    // test races the TCP segmentation.
    TMap<FString, TArray<TArray<uint8>>> Pending;

    bool Next(FSocket& Socket, const FString& ExpectedType, TArray<uint8>& OutPayload,
        TFunctionRef<void()> Pump, double TimeoutSeconds = 1.0)
    {
        // Fresh replies win: a queued reply of the same type can be an older
        // statement (for example a mode_state the test did not read at its own
        // step), and returning it early would let the test observe a state the
        // runtime has already left. The queue is only a fallback for a reply
        // that arrived in the same read as the one just returned.
        const bool bFresh = PollUntil([&]()
        {
            Pump();
            uint8 Buffer[65536];
            int32 Read = 0;
            if (Socket.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read) && Read > 0)
            {
                Decoder.Append(Buffer, Read);
            }
            TArray<uint8> Payload;
            FString Error;
            while (Decoder.Pop(Payload, Error) == EMtoUDecodeResult::Message)
            {
                TSharedPtr<FJsonObject> Object;
                const FString Type = (JsonObjectFromBytes(Payload, Object) && Object.IsValid())
                    ? Object->GetStringField(TEXT("type"))
                    : FString(TEXT("invalid"));
                if (Type == ExpectedType)
                {
                    OutPayload = MoveTemp(Payload);
                    return true;
                }
                OtherTypes.Add(Type);
                OtherPayloads.Add(Payload);
                Pending.FindOrAdd(Type).Add(MoveTemp(Payload));
            }
            return false;
        }, TimeoutSeconds);
        if (bFresh)
        {
            return true;
        }
        if (TArray<TArray<uint8>>* Queued = Pending.Find(ExpectedType))
        {
            if (Queued->Num() > 0)
            {
                OutPayload = MoveTemp((*Queued)[0]);
                Queued->RemoveAt(0);
                return true;
            }
        }
        return false;
    }
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULinkagePairingTest,
    "MtoULiveLink.Linkage.Pairing",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkagePairingTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        AddError(TEXT("Live Link client feature is unavailable."));
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World || !GEngine)
    {
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor)
    {
        return false;
    }
    Actor->PostRegisterAllComponents();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const USkeletalMesh* TestMesh = Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset();
    const FReferenceSkeleton* TestSkeleton = TestMesh ? &TestMesh->GetRefSkeleton() : nullptr;
    TestTrue(TEXT("test mesh exposes a skeleton"), TestSkeleton && TestSkeleton->GetNum() >= 2);
    if (!TestSkeleton)
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    const FString Bones = ReferenceSkeletonBonesJson(*TestSkeleton);
    auto InitPacket = [&](const FString& ObjectId)
    {
        return Packet(FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"%s\","
                 "\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\","
                 "\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
            *ObjectId,
            *Bones));
    };

    // Pairing is the consent for linkage, not for the v9 workflows: an object
    // the user never paired negotiates exactly as before, and only the
    // linkage entry asks for the pairing. The public boundary resolves
    // through this source, so it becomes the active one for the whole fixture
    // and is restored before the fixture is destroyed.
    TSharedPtr<FMtoULiveLinkSource> PreviousSource;
    FSocket* Unpaired = ConnectLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("unpaired client connects"), Unpaired);
    // One reader per client: a decoder that outlives a single reply keeps the
    // packets the peer pipelines behind it.
    FMtoULinkageReplyReader UnpairedReader;
    if (Unpaired)
    {
        const TArray<uint8> Hello = LinkageHelloPacket();
        const TArray<uint8> Init = InitPacket(TEXT("character"));
        TestTrue(TEXT("unpaired greeting is sent"),
            SendBytes(*Unpaired, Hello.GetData(), Hello.Num()));
        TestTrue(TEXT("unpaired init is sent"),
            SendBytes(*Unpaired, Init.GetData(), Init.Num()));
        TArray<uint8> Payload;
        PreviousSource = MtoUSetActiveSource(Source);
        TestTrue(TEXT("the greeting is answered first"),
            UnpairedReader.Next(*Unpaired, TEXT("hello_ack"), Payload,
                [&]() { Source->Update(); }));
        // No pairing exists yet, so the greeting names no selected target.
        TestTrue(TEXT("the greeting answer names no target before pairing"),
            FromUtf8(Payload).Contains(TEXT("\"targets\":[]")));
        Payload.Reset();
        TestTrue(TEXT("an unpaired object still negotiates the v9 workflow"),
            UnpairedReader.Next(*Unpaired, TEXT("ready"), Payload,
                [&]() { Source->Update(); }));
        // Linkage takes over a target, so it is where the pairing is required.
        FString EnterError;
        TestFalse(TEXT("linkage entry is refused without a pairing"),
            MtoURequestLinkageEnter(1, EnterError));
        const FMtoULinkageView UnpairedView = MtoUGetLinkageView();
        TestEqual(TEXT("the refusal names the frozen code"),
            UnpairedView.ErrorCode, FString(TEXT("PAIRING_REQUIRED")));
        TestEqual(TEXT("the refused entry leaves the mode unchanged"),
            UnpairedView.Mode, FString(TEXT("realtime")));
        TestFalse(TEXT("the refused entry borrows no writer"), UnpairedView.bTakeoverHeld);
        DestroySocket(*SocketSubsystem, Unpaired);
    }

    // The user pairs the actor's Binding with one Maya object id.
    TestTrue(TEXT("the actor is paired with the Maya object"), PairLinkageTarget(Actor));
    const FMtoULinkageView PairedView = MtoUGetLinkageView();
    TestEqual(TEXT("the pairing is visible through the public boundary"),
        PairedView.PairedObjectId, FString(TEXT("character")));
    TestTrue(TEXT("the view reports the pairing"),
        PairedView.bPaired && PairedView.PairedObjectId == TEXT("character"));
    TestTrue(TEXT("the listener survives the refusal"),
        WaitForStatus(Source, TEXT("Listening on")));

    FSocket* Client = ConnectLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("paired client connects"), Client);
    if (!Client)
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    const TArray<uint8> Hello = LinkageHelloPacket();
    const TArray<uint8> Init = InitPacket(TEXT("character"));
    TestTrue(TEXT("greeting is sent"), SendBytes(*Client, Hello.GetData(), Hello.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("the greeting is answered"), ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }, true));
    TSharedPtr<FJsonObject> HelloAck;
    TestTrue(TEXT("the greeting answer is JSON"), JsonObjectFromBytes(Payload, HelloAck));
    int32 SessionId = 1;
    if (HelloAck.IsValid())
    {
        TestEqual(TEXT("the greeting answer type"),
            HelloAck->GetStringField(TEXT("type")), FString(TEXT("hello_ack")));
        TestEqual(TEXT("the greeting answer declares the adapter version"),
            static_cast<int32>(HelloAck->GetNumberField(TEXT("version"))),
            FMtoUProtocol::Version);
        SessionId = static_cast<int32>(HelloAck->GetNumberField(TEXT("session_id")));
        TestTrue(TEXT("the greeting answer names one session"), SessionId >= 1);
        const TArray<TSharedPtr<FJsonValue>> Targets = HelloAck->GetArrayField(TEXT("targets"));
        TestEqual(TEXT("the greeting answer names the one paired target"), Targets.Num(), 1);
        const TSharedPtr<FJsonObject> Target = Targets.IsEmpty()
            ? MakeShared<FJsonObject>()
            : Targets[0]->AsObject();
        TestEqual(TEXT("the paired object id is described"),
            Target->GetStringField(TEXT("object_id")), FString(TEXT("character")));
        TestEqual(TEXT("the target kind is described"),
            Target->GetStringField(TEXT("kind")), FString(TEXT("binding_actor")));
        TestTrue(TEXT("the binding path is described"),
            !Target->GetStringField(TEXT("binding_path")).IsEmpty());
        TestTrue(TEXT("the pairing generation is described"),
            !Target->GetStringField(TEXT("generation")).IsEmpty());
    }

    TestTrue(TEXT("init is sent"), SendBytes(*Client, Init.GetData(), Init.Num()));
    Payload.Reset();
    TestTrue(TEXT("negotiation reaches ready"), ReceivePacket(
        *Client, Payload, [&]() { Source->Update(); }));
    TSharedPtr<FJsonObject> Ready;
    TestTrue(TEXT("ready is JSON"), JsonObjectFromBytes(Payload, Ready));
    if (Ready.IsValid())
    {
        // The paired object id is part of the session identity and is echoed
        // in ready together with the session, set and space revisions.
        TestEqual(TEXT("ready echoes the session id"),
            static_cast<int32>(Ready->GetNumberField(TEXT("session_id"))), SessionId);
        TestEqual(TEXT("ready echoes the paired object id"),
            Ready->GetStringField(TEXT("object_id")), FString(TEXT("character")));
        TestEqual(TEXT("ready echoes the set revision"),
            static_cast<int32>(Ready->GetNumberField(TEXT("set_revision"))), 1);
        TestEqual(TEXT("ready echoes the space revision"),
            static_cast<int32>(Ready->GetNumberField(TEXT("space_revision"))), 1);
        TestEqual(TEXT("ready echoes the negotiated revision"),
            static_cast<int32>(Ready->GetNumberField(TEXT("revision"))), 9);
    }

    DestroySocket(*SocketSubsystem, Client);
    // The pairing is per actor; leaving it registered would let a later
    // fixture greet with a target it no longer owns.
    MtoUClearLinkageTarget(*Actor);
    MtoUSetActiveSource(PreviousSource);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULinkageMixedVersionTest,
    "MtoULiveLink.Linkage.MixedVersion",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageMixedVersionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        AddError(TEXT("Live Link client feature is unavailable."));
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    // Each refusal of a protocol version logs one warning naming both releases:
    // the newer Maya's greeting, the 1.0.0 greeting and the v9 init. A release
    // the peer did not provide reads "unknown".
    AddExpectedMessagePlain(TEXT("Maya: plugin 1.1.0, protocol 13."), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 1);
    AddExpectedMessagePlain(TEXT("Maya: plugin unknown, protocol 11."), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 1);
    AddExpectedMessagePlain(TEXT("Maya: plugin unknown, protocol 9."), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 1);

    // No actor is placed, so an init that reached target discovery would be
    // answered with NO_BINDING_ACTOR. The refusal of the greeting is the
    // worker's own: the checks below show it arrives with nothing after it (no
    // answer to the init, no NO_BINDING_ACTOR) and that the connection is then
    // closed, so the init was never read.
    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const auto Pump = [&]() { Source->Update(); };
    // A close is checked only after an actual framed JSON error. A peer that
    // silently closes, or returns the wrong code, cannot satisfy this check.
    const auto ExpectErrorAndClose = [&](FSocket& Client, const FString& ExpectedCode)
    {
        FMtoULinkageReplyReader Reader;
        TArray<uint8> Payload;
        TSharedPtr<FJsonObject> Refusal;
        if (TestTrue(TEXT("the message is answered with an error"),
                Reader.Next(Client, TEXT("error"), Payload, Pump))
            && TestTrue(TEXT("the refusal is JSON"),
                JsonObjectFromBytes(Payload, Refusal) && Refusal.IsValid()))
        {
            TestEqual(TEXT("the refusal carries the frozen code"),
                Refusal->GetStringField(TEXT("code")), ExpectedCode);
            TestEqual(TEXT("the refusal is a failure"),
                Refusal->GetStringField(TEXT("kind")), FString(TEXT("failure")));
            if (ExpectedCode == TEXT("PROTOCOL_VERSION_MISMATCH"))
            {
                TestEqual(TEXT("the refusal names the protocol Unreal implements"),
                    static_cast<int32>(Refusal->GetNumberField(TEXT("protocol_version"))),
                    static_cast<int32>(MTOU_PROTOCOL_VERSION));
                TestEqual(TEXT("the refusal names the loaded plugin version"),
                    Refusal->GetStringField(TEXT("plugin_version")), LoadedPluginVersionName());
            }
        }
        // Keep the same decoder while awaiting close, so trailing packets or
        // partial replies cannot be lost at TCP read boundaries.
        const bool bClosed = PollUntil([&]()
        {
            Pump();
            uint8 Buffer[4096];
            int32 Read = 0;
            const bool bOpen = Client.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read);
            if (bOpen && Read > 0)
            {
                Reader.Decoder.Append(Buffer, Read);
            }
            TArray<uint8> Trailing;
            FString DecodeError;
            while (Reader.Decoder.Pop(Trailing, DecodeError) == EMtoUDecodeResult::Message)
            {
                Reader.OtherTypes.Add(TEXT("trailing"));
            }
            return !bOpen;
        }, 10.0);
        TestTrue(TEXT("the refused connection is closed within the deadline"), bClosed);
        TestEqual(TEXT("nothing follows the refusal"), Reader.OtherTypes.Num(), 0);
    };
    const auto ExpectRefusal = [&](const TArray<uint8>& Message, const FString& ExpectedCode)
    {
        FSocket* Client = ConnectLoopback(*SocketSubsystem, Port);
        TestNotNull(TEXT("legacy client connects"), Client);
        if (!Client)
        {
            return;
        }
        TestTrue(TEXT("the legacy message is sent"),
            SendBytes(*Client, Message.GetData(), Message.Num()));
        ExpectErrorAndClose(*Client, ExpectedCode);
        DestroySocket(*SocketSubsystem, Client);
    };

    // Maya pipelines hello and init. With no actor placed, a discovered init
    // would produce NO_BINDING_ACTOR; only the greeting refusal may arrive.
    const auto ExpectRefusalBeforeDiscovery = [&](const FString& Greeting, const FString& Init)
    {
        TArray<uint8> Opening = Packet(Greeting);
        Opening.Append(Packet(Init));
        ExpectRefusal(Opening, TEXT("PROTOCOL_VERSION_MISMATCH"));
    };

    // A greeting of a newer Maya release names it: protocol 13, plugin 1.1.0.
    ExpectRefusalBeforeDiscovery(
        TEXT("{\"type\":\"hello\",\"version\":13,\"host\":\"maya\",\"maya_version\":\"2024\","
             "\"plugin_version\":\"1.1.0\",\"scene\":{\"linear_unit\":\"cm\","
             "\"unit_scale_cm\":1.0,\"fps\":24.0},\"capabilities\":{}}"),
        TEXT("{\"type\":\"init\",\"version\":13,\"revision\":9,\"workflow\":\"animation\","
             "\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,"
             "[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}"));
    // The 1.0.0 release greets with protocol 11 and no plugin version.
    ExpectRefusalBeforeDiscovery(
        TEXT("{\"type\":\"hello\",\"version\":11,\"host\":\"maya\",\"maya_version\":\"2024\","
             "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1.0,\"fps\":24.0},"
             "\"capabilities\":{}}"),
        TEXT("{\"type\":\"init\",\"version\":11,\"revision\":9,\"workflow\":\"animation\","
             "\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,"
             "[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}"));
    // Explicit frame version mismatches are refused even before init. A
    // legacy frame without a version still follows the invalid-state rule.
    ExpectRefusal(Packet(
        TEXT("{\"type\":\"init\",\"version\":9,\"revision\":9,\"workflow\":\"animation\","
             "\"blendshapes_enabled\":true,\"bones\":[[\"root\",-1,"
             "[0,0,0,0,0,0,1,1,1,1]]],\"curves\":[]}")), TEXT("PROTOCOL_VERSION_MISMATCH"));
    AddInfo(TEXT("versioned frame before init"));
    ExpectRefusal(Packet(
        TEXT("{\"type\":\"frame\",\"version\":9,\"transforms\":[],\"curves\":[]}")),
        TEXT("PROTOCOL_VERSION_MISMATCH"));
    ExpectRefusal(Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[[0,0,0,0,0,0,1,1,1,1]],\"curves\":[]}")), TEXT("INVALID_MESSAGE"));
    ExpectRefusal(Packet(
        TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30.0,"
             "\"start_frame\":1,\"end_frame\":2,\"frame_count\":2,\"payload_size\":64}")), TEXT("INVALID_MESSAGE"));

    // A mismatched pair never partially succeeds: the listener returns to its
    // greeting state and a matching greeting is answered normally, also
    // when it names its release.
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    if (!TestNotNull(TEXT("editor world is created"), World) || !GEngine)
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = AddBoundActor(*World);
    TestNotNull(TEXT("a binding actor is placed for the frame scenario"), Actor);
    if (Actor)
    {
        Actor->PostRegisterAllComponents();
    }
    if (Actor)
    {
        const USkeletalMesh* Mesh = Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset();
        const TArray<uint8> Init = Packet(FString::Printf(
            TEXT("{\"type\":\"init\"," MTOU_PROTOCOL_VERSION_FIELD ",\"revision\":9,"
                 "\"workflow\":\"animation\",\"blendshapes_enabled\":true,"
                 "\"bones\":[%s],\"curves\":[],\"object_id\":\"character\","
                 "\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"]}"),
            *ReferenceSkeletonBonesJson(Mesh->GetRefSkeleton())));
        const TArray<uint8> MismatchedFrame = Packet(
            TEXT("{\"type\":\"frame\",\"version\":9,\"transforms\":[],\"curves\":[]}"));
        // Both packets are drained in one worker pass. The init has been
        // received, but bReady cannot change until the next reply-drain pass.
        AddInfo(TEXT("versioned frame after init, before ready"));
        TArray<uint8> Opening = LinkageHelloPacket();
        Opening.Append(Init);
        Opening.Append(MismatchedFrame);
        ExpectRefusal(Opening, TEXT("PROTOCOL_VERSION_MISMATCH"));
        Pump();

        const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
        TestTrue(TEXT("the actor is paired for linkage scenarios"), PairLinkageTarget(Actor));
        FMtoULinkageTestHooks Hooks;
        Hooks.Install();
        MtoUSetLinkageHooks(Hooks.Hooks);
        const TArray<uint8> Hello = Packet(
            TEXT("{\"type\":\"hello\"," MTOU_PROTOCOL_VERSION_FIELD ",\"maya_subject_id\":\"automation-subject\",\"host\":\"maya\","
                 "\"maya_version\":\"2024\",\"plugin_version\":\"1.1.0\","
                 "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1.0,\"fps\":24.0},"
                 "\"capabilities\":{\"linkage\":true,\"cache\":true,\"model\":true}}"));
        for (const FString Scenario : {TEXT("realtime"), TEXT("linkage transition"),
                TEXT("linkage active"), TEXT("malformed realtime"),
                TEXT("unversioned malformed realtime")})
        {
            AddInfo(Scenario);
            FSocket* Client = ConnectLoopback(*SocketSubsystem, Port);
            if (!TestNotNull(TEXT("matching-version client connects"), Client))
            {
                continue;
            }
            FMtoULinkageReplyReader Reader;
            TArray<uint8> Payload;
            TestTrue(TEXT("the matching-version greeting is sent"),
                SendBytes(*Client, Hello.GetData(), Hello.Num()));
            TestTrue(TEXT("the matching-version greeting is answered"),
                Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump));
            TSharedPtr<FJsonObject> Ack;
            TestTrue(TEXT("the acknowledgement is JSON"), JsonObjectFromBytes(Payload, Ack));
            TestTrue(TEXT("matching init is sent"), SendBytes(*Client, Init.GetData(), Init.Num()));
            if (TestTrue(TEXT("the frame scenario reaches ready"),
                    Reader.Next(*Client, TEXT("ready"), Payload, Pump)))
            {
                if (Scenario == TEXT("realtime"))
                {
                    const TArray<uint8> MatchingFrame = Packet(FString::Printf(
                        TEXT("{\"type\":\"frame\"," MTOU_PROTOCOL_VERSION_FIELD
                             ",\"transforms\":[%s],\"curves\":[]}"),
                        *PoseTransformsJson(Mesh->GetRefSkeleton())));
                    TestTrue(TEXT("the same-version realtime frame is sent"),
                        SendBytes(*Client, MatchingFrame.GetData(), MatchingFrame.Num()));
                    TestTrue(TEXT("the same-version realtime frame reaches Live Link"), PollUntil([&]()
                    {
                        Pump();
                        LiveLinkClient.ForceTick();
                        FLiveLinkSubjectFrameData Evaluated;
                        if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                                FLiveLinkSubjectKey(SourceGuid, FName(TEXT("MtoU_Character"))),
                                ULiveLinkAnimationRole::StaticClass(), Evaluated))
                        {
                            return false;
                        }
                        const FLiveLinkAnimationFrameData* Animation =
                            Evaluated.FrameData.Cast<FLiveLinkAnimationFrameData>();
                        return Animation && Animation->Transforms.Num() == Mesh->GetRefSkeleton().GetNum();
                    }));
                }
                const TArray<uint8> MalformedFrame = Packet(
                    TEXT("{\"type\":\"frame\"," MTOU_PROTOCOL_VERSION_FIELD
                         ",\"transforms\":\"malformed\",\"curves\":[]}"));
                const bool bLinkage = Scenario.StartsWith(TEXT("linkage"));
                if (bLinkage)
                {
                    FString EnterError;
                    TestTrue(TEXT("linkage entry is accepted"), MtoURequestLinkageEnter(1, EnterError));
                    Pump(); // Publish the worker's active/awaiting-peer mirrors.
                    TestTrue(TEXT("linkage is awaiting the peer"), MtoUGetLinkageView().bTransitioning);
                    TestTrue(TEXT("the entry statement is received"),
                        Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
                    if (Scenario == TEXT("linkage active") && Ack.IsValid())
                    {
                        const TArray<uint8> Confirmation = Packet(FString::Printf(
                            TEXT("{\"type\":\"mode\",\"session_id\":%d,\"mode_revision\":1,"
                                 "\"mode\":\"linkage\",\"control\":\"unreal\","
                                 "\"transition\":\"ready\",\"detail\":\"following\"}"),
                            static_cast<int32>(Ack->GetNumberField(TEXT("session_id")))));
                        TestTrue(TEXT("Maya confirms linkage"),
                            SendBytes(*Client, Confirmation.GetData(), Confirmation.Num()));
                        TestTrue(TEXT("linkage becomes active"), PollUntil([&]()
                        {
                            Pump();
                            return !MtoUGetLinkageView().bTransitioning;
                        }));
                        TestTrue(TEXT("the confirmation statement is received"),
                            Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
                        // The same-version malformed frame is still refused
                        // by mode ownership, keeping the connection alive.
                        TestTrue(TEXT("same-version frame is sent during active linkage"),
                            SendBytes(*Client, MalformedFrame.GetData(), MalformedFrame.Num()));
                        TestTrue(TEXT("active linkage refuses that frame"),
                            Reader.Next(*Client, TEXT("error"), Payload, Pump));
                        TSharedPtr<FJsonObject> Conflict;
                        if (TestTrue(TEXT("the mode refusal is JSON"), JsonObjectFromBytes(Payload, Conflict)))
                        {
                            TestEqual(TEXT("same-version frame preserves the mode refusal"),
                                Conflict->GetStringField(TEXT("code")), FString(TEXT("MODE_CONFLICT")));
                        }
                    }
                }
                if (Scenario.Contains(TEXT("malformed")))
                {
                    const TArray<uint8> Invalid = Scenario.StartsWith(TEXT("unversioned"))
                        ? Packet(TEXT("{\"type\":\"frame\",\"transforms\":\"malformed\",\"curves\":[]}"))
                        : MalformedFrame;
                    TestTrue(TEXT("the malformed realtime frame is sent"),
                        SendBytes(*Client, Invalid.GetData(), Invalid.Num()));
                    ExpectErrorAndClose(*Client, TEXT("INVALID_MESSAGE"));
                }
                else
                {
                    // During entry the same-version malformed frame is still
                    // dropped; it must not answer before the version refusal.
                    TArray<uint8> Frames = Scenario == TEXT("linkage transition")
                        ? MalformedFrame : TArray<uint8>();
                    Frames.Append(MismatchedFrame);
                    TestTrue(TEXT("the mismatched frame is sent"),
                        SendBytes(*Client, Frames.GetData(), Frames.Num()));
                    ExpectErrorAndClose(*Client, TEXT("PROTOCOL_VERSION_MISMATCH"));
                }
            }
            DestroySocket(*SocketSubsystem, Client);
            TestTrue(TEXT("the ended session is cleared before reconnecting"), PollUntil([&]()
            {
                Pump();
                return MtoUGetLinkageView().Identity.SessionId == 0
                && !Source->GetTimeControlView().bConnected;
            }));
        }
        MtoUSetLinkageHooks(FMtoULinkageHooks());
        MtoUClearLinkageTarget(*Actor);
        MtoUSetActiveSource(PreviousSource);
    }

    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

namespace
{
/** A listening source on a free loopback port, for the control budget tests. */
struct FMtoUControlBudgetFixture
{
    ISocketSubsystem* SocketSubsystem = nullptr;
    ILiveLinkClient* LiveLinkClient = nullptr;
    uint16 Port = 0;
    TSharedPtr<FMtoULiveLinkSource> Source;

    bool Open(FAutomationTestBase& Test)
    {
        SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
        Test.TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
        IModularFeatures& Features = IModularFeatures::Get();
        if (!SocketSubsystem || !Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
        {
            return false;
        }
        LiveLinkClient = &Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);
        FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
        Test.TestNotNull(TEXT("test port can be reserved"), Reservation);
        if (!Reservation)
        {
            return false;
        }
        TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
        Reservation->GetAddress(*ReservedAddress);
        Port = static_cast<uint16>(ReservedAddress->GetPort());
        DestroySocket(*SocketSubsystem, Reservation);

        Source = MakeShared<FMtoULiveLinkSource>(Port);
        Test.TestTrue(TEXT("Live Link source receives a guid"),
            LiveLinkClient->AddSource(Source.ToSharedRef()).IsValid());
        return Test.TestTrue(TEXT("source reaches listening state"),
            WaitForStatus(Source.ToSharedRef(), TEXT("Listening on")));
    }

    void Close()
    {
        if (Source.IsValid())
        {
            Source->StopListener();
            LiveLinkClient->RemoveSource(Source.ToSharedRef());
            Source.Reset();
        }
    }
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUControlBudgetEndedSessionsTest,
    "MtoULiveLink.Linkage.ControlBudget.EndedSessions",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUControlBudgetEndedSessionsTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUControlBudgetFixture Fixture;
    if (!Fixture.Open(*this))
    {
        Fixture.Close();
        return false;
    }
    FMtoULiveLinkSource& Source = *Fixture.Source;
    const auto Pump = [&]() { Source.Update(); };
    const TArray<uint8> StalePacket = FMtoUProtocol::EncodeError(
        TEXT("INVALID_MESSAGE"), TEXT("a reply of an ended session"));
    const TArray<uint8> Hello = LinkageHelloPacket();

    // Each connection greets and ends. Replies the worker had not taken when
    // its session ended stay queued until the next connection begins; together
    // they are more than the control queue holds. The editor keeps answering
    // after the disconnect too, but those replies are dropped before they take
    // a slot (R-002).
    constexpr int32 Cycles = 4;
    constexpr int32 StalePerCycle = 6;
    static_assert(Cycles * StalePerCycle > FMtoUProtocol::MaxControlQueue,
        "the ended sessions must outnumber the frozen control queue");
    for (int32 Cycle = 0; Cycle < Cycles; ++Cycle)
    {
        const FString Label = FString::Printf(TEXT("connection %d"), Cycle + 1);
        FSocket* Client = ConnectLoopback(*Fixture.SocketSubsystem, Fixture.Port);
        TestNotNull(*(Label + TEXT(" connects")), Client);
        if (!Client)
        {
            break;
        }
        FMtoULinkageReplyReader Reader;
        TestTrue(*(Label + TEXT(" greeting is sent")),
            SendBytes(*Client, Hello.GetData(), Hello.Num()));
        TArray<uint8> Payload;
        TestTrue(*(Label + TEXT(" greeting is answered")),
            Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump));
        TestFalse(*(Label + TEXT(" is not refused")), Reader.OtherTypes.Contains(TEXT("error")));
        uint64 EndedSessionId = 0;
        TSharedPtr<FJsonObject> Ack;
        if (JsonObjectFromBytes(Payload, Ack))
        {
            EndedSessionId = static_cast<uint64>(Ack->GetNumberField(TEXT("session_id")));
        }
        TestTrue(*(Label + TEXT(" names its session")), EndedSessionId > 0);
        // The replies of the earlier sessions were dropped when this
        // connection began, and the dropped ones returned their slots.
        TestEqual(*(Label + TEXT(" holds no slot of an ended session")),
            FMtoUControlBudgetTestAccess::OutgoingQueued(Source), 0);

        DestroySocket(*Fixture.SocketSubsystem, Client);
        TestTrue(*(Label + TEXT(" ends")), PollUntil([&]()
        {
            Source.Update();
            return Source.GetSourceStatus().ToString().Contains(TEXT("Listening on"));
        }));
        for (int32 Reply = 0; Reply < StalePerCycle; ++Reply)
        {
            FMtoUControlBudgetTestAccess::SendControl(Source, StalePacket);
        }
        Source.Update();
        // The session is over, so a reply for it is dropped, not queued.
        TestEqual(*(Label + TEXT(" queues no reply of an ended session")),
            FMtoUControlBudgetTestAccess::OutgoingQueued(Source), 0);
        // Nobody is connected, so the replies queued before the end wait for
        // the next connection.
        for (int32 Reply = 0; Reply < StalePerCycle; ++Reply)
        {
            FMtoUControlBudgetTestAccess::QueueReplyOfSession(Source, EndedSessionId, StalePacket);
        }
        TestEqual(*(Label + TEXT(" leaves its undelivered replies queued")),
            FMtoUControlBudgetTestAccess::OutgoingQueued(Source), StalePerCycle);
    }

    // Past the frozen limit in total, a new connection still completes its
    // greeting and is not refused.
    FSocket* Last = ConnectLoopback(*Fixture.SocketSubsystem, Fixture.Port);
    TestNotNull(TEXT("the last connection connects"), Last);
    if (Last)
    {
        FMtoULinkageReplyReader Reader;
        TestTrue(TEXT("the last greeting is sent"), SendBytes(*Last, Hello.GetData(), Hello.Num()));
        TArray<uint8> Payload;
        TestTrue(TEXT("the last greeting is answered"),
            Reader.Next(*Last, TEXT("hello_ack"), Payload, Pump));
        TArray<uint8> Refusal;
        TestFalse(TEXT("nothing refuses the last connection"),
            Reader.Next(*Last, TEXT("error"), Refusal, Pump, 0.2));
        TestEqual(TEXT("the ended sessions left no slot behind"),
            FMtoUControlBudgetTestAccess::OutgoingQueued(Source), 0);
        DestroySocket(*Fixture.SocketSubsystem, Last);
    }
    Fixture.Close();
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUControlBudgetOverflowTest,
    "MtoULiveLink.Linkage.ControlBudget.CurrentSessionOverflow",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUControlBudgetOverflowTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUControlBudgetFixture Fixture;
    if (!Fixture.Open(*this))
    {
        Fixture.Close();
        return false;
    }
    FMtoULiveLinkSource& Source = *Fixture.Source;
    const auto Pump = [&]() { Source.Update(); };
    FSocket* Client = ConnectLoopback(*Fixture.SocketSubsystem, Fixture.Port);
    TestNotNull(TEXT("Maya client connects"), Client);
    if (!Client)
    {
        Fixture.Close();
        return false;
    }
    FMtoULinkageReplyReader Reader;
    const TArray<uint8> Hello = LinkageHelloPacket();
    TestTrue(TEXT("greeting is sent"), SendBytes(*Client, Hello.GetData(), Hello.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("greeting is answered"), Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump));
    TestEqual(TEXT("the answered greeting holds no slot"),
        FMtoUControlBudgetTestAccess::OutgoingQueued(Source), 0);

    // The peer has left the whole frozen queue undelivered. The slots are
    // taken by hand because the worker would otherwise drain real replies
    // faster than the test could fill the queue.
    FMtoUControlBudgetTestAccess::SetOutgoingQueued(Source, FMtoUProtocol::MaxControlQueue);
    const TArray<uint8> Reply = FMtoUProtocol::EncodeError(
        TEXT("INVALID_MESSAGE"), TEXT("one control reply too many"));
    FMtoUControlBudgetTestAccess::SendControl(Source, Reply);

    TArray<uint8> Refusal;
    TestTrue(TEXT("the overflow of the current session is refused"),
        Reader.Next(*Client, TEXT("error"), Refusal, Pump));
    TSharedPtr<FJsonObject> Error;
    if (JsonObjectFromBytes(Refusal, Error))
    {
        TestEqual(TEXT("the refusal names the frozen code"),
            Error->GetStringField(TEXT("code")), FString(TEXT("RESOURCE_LIMIT")));
    }
    TestTrue(TEXT("the refused connection is closed"), WaitForClose(*Client));
    // The refusal gave its own slot back; the slots taken by hand remain.
    TestEqual(TEXT("the refusal returned its slot"),
        FMtoUControlBudgetTestAccess::OutgoingQueued(Source), FMtoUProtocol::MaxControlQueue);
    TestTrue(TEXT("the limit is not relaxed"),
        !FMtoUControlBudgetTestAccess::TryAdmitOutgoing(Source));
    FMtoUControlBudgetTestAccess::SetOutgoingQueued(Source, 0);

    DestroySocket(*Fixture.SocketSubsystem, Client);
    Fixture.Close();
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUControlBudgetConcurrencyTest,
    "MtoULiveLink.Linkage.ControlBudget.Concurrency",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUControlBudgetConcurrencyTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUControlBudgetFixture Fixture;
    if (!Fixture.Open(*this))
    {
        Fixture.Close();
        return false;
    }
    FMtoULiveLinkSource& Source = *Fixture.Source;
    using Access = FMtoUControlBudgetTestAccess;
    constexpr int32 Threads = 4;
    constexpr int32 Rounds = 250000;
    // Every thread waits until all of them run, so the loops overlap for
    // their whole length. Started one after another, a loop would end before
    // the next thread began and a read-modify-write would never be caught.
    const auto RunTogether = [](TFunctionRef<void(int32)> Body)
    {
        TAtomic<int32> Ready{0};
        TArray<TFuture<void>> Running;
        for (int32 Index = 0; Index < Threads; ++Index)
        {
            Running.Add(Async(EAsyncExecution::Thread, [&Body, &Ready, Index]()
            {
                Ready.IncrementExchange();
                while (Ready.Load() < Threads)
                {
                    FPlatformProcess::YieldThread();
                }
                Body(Index);
            }));
        }
        for (TFuture<void>& Future : Running)
        {
            Future.Wait();
        }
    };
    // One consumer returns the slots the producers took, as the other thread
    // of the transport does. A producer hands each slot over as a token.
    struct FHandOver
    {
        TAtomic<int32> Tokens{0};
        TAtomic<int32> Taken{0};
        TAtomic<int32> Returned{0};
        TAtomic<int32> Producers{Threads};
    };
    const auto RunHandOver = [&](FHandOver& Slots, TFunctionRef<bool()> Take, TFunctionRef<void()> Return)
    {
        TFuture<void> Consumer = Async(EAsyncExecution::Thread, [&]()
        {
            while (Slots.Producers.Load() > 0 || Slots.Tokens.Load() > 0)
            {
                int32 Token = Slots.Tokens.Load();
                if (Token > 0 && Slots.Tokens.CompareExchange(Token, Token - 1))
                {
                    Return();
                    Slots.Returned.IncrementExchange();
                }
                else
                {
                    FPlatformProcess::YieldThread();
                }
            }
        });
        RunTogether([&](int32)
        {
            for (int32 Round = 0; Round < Rounds; ++Round)
            {
                if (Take())
                {
                    Slots.Taken.IncrementExchange();
                    Slots.Tokens.IncrementExchange();
                }
            }
            Slots.Producers.DecrementExchange();
        });
        Consumer.Wait();
    };

    // Every thread takes a slot and returns it at once, so the count can
    // only be between zero and the number of threads, and only ends at zero
    // if no increment or decrement was lost.
    int32 OutgoingPeak = 0;
    int32 IncomingPeak = 0;
    Source.ResetControlQueuePeaks();
    RunTogether([&](int32)
    {
        for (int32 Round = 0; Round < Rounds; ++Round)
        {
            Access::AdmitIncoming(Source);
            Access::ReleaseIncoming(Source);
        }
    });
    Source.GetControlQueuePeaks(OutgoingPeak, IncomingPeak);
    TestEqual(TEXT("the intake budget loses no update"), Access::IncomingQueued(Source), 0);
    TestTrue(TEXT("the intake budget never counts a slot nobody holds"),
        IncomingPeak >= 1 && IncomingPeak <= Threads);

    Source.ResetControlQueuePeaks();
    RunTogether([&](int32)
    {
        for (int32 Round = 0; Round < Rounds; ++Round)
        {
            Access::AdmitOutgoing(Source);
            Access::ReleaseOutgoing(Source);
        }
    });
    Source.GetControlQueuePeaks(OutgoingPeak, IncomingPeak);
    TestEqual(TEXT("the reply budget loses no update"), Access::OutgoingQueued(Source), 0);
    TestTrue(TEXT("the reply budget never counts a slot nobody holds"),
        OutgoingPeak >= 1 && OutgoingPeak <= Threads);

    // Producers and the consumer of one count run at the same time: the
    // worker and the game thread for the intake, the game thread and the
    // worker for the replies.
    FHandOver Intake;
    RunHandOver(Intake,
        [&]() { Access::AdmitIncoming(Source); return true; },
        [&]() { Access::ReleaseIncoming(Source); });
    TestEqual(TEXT("every intake slot taken was returned"), Intake.Returned.Load(), Intake.Taken.Load());
    TestEqual(TEXT("no intake slot is left"), Access::IncomingQueued(Source), 0);

    // Producers racing for the reply budget never pass the frozen limit.
    Source.ResetControlQueuePeaks();
    FHandOver Replies;
    RunHandOver(Replies,
        [&]() { return Access::TryAdmitOutgoing(Source); },
        [&]() { Access::ReleaseOutgoing(Source); });
    Source.GetControlQueuePeaks(OutgoingPeak, IncomingPeak);
    TestEqual(TEXT("every reply slot taken was returned"), Replies.Returned.Load(), Replies.Taken.Load());
    TestTrue(TEXT("the racing producers took reply slots"), Replies.Taken.Load() > 0);
    TestEqual(TEXT("no reply slot is left"), Access::OutgoingQueued(Source), 0);
    TestTrue(TEXT("the reply queue never passed the frozen limit"),
        OutgoingPeak >= 1 && OutgoingPeak <= FMtoUProtocol::MaxControlQueue);
    Fixture.Close();
    return true;
}

namespace
{
/**
 * Every gate a staged group can be refused at, one at a time, over a real
 * session: the five scheduling gates, the same codes where the group is
 * ahead of the session, and the other refusals of a parsed group. Each answer
 * names its code, its kind and the evaluation and sample it refused.
 */
void CheckGroupRefusalGates(FAutomationTestBase& Test)
{
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    constexpr int32 SessionId = 7;

    // A group of the connection's own identity unless a gate below changes one
    // field; each case refuses it at exactly one gate.
    struct FIdentity
    {
        int32 Session = SessionId;
        int32 Set = 3;
        int32 Mode = 5;
        int32 Space = 2;
        FString Eval = TEXT("seq@12+0");
        int32 Sample = 4;
        TArray<FString> Objects = {TEXT("character")};
    };
    const auto MakeGroup = [](const FIdentity& Identity)
    {
        FMtoUPoseGroupMessage Group;
        Group.SessionId = Identity.Session;
        Group.SetRevision = Identity.Set;
        Group.ModeRevision = Identity.Mode;
        Group.SpaceRevision = Identity.Space;
        Group.EvalId = Identity.Eval;
        Group.TransportSerial = 1;
        Group.SampleSerial = Identity.Sample;
        for (const FString& ObjectId : Identity.Objects)
        {
            FMtoUPoseGroup& Row = Group.Objects.AddDefaulted_GetRef();
            Row.ObjectId = ObjectId;
            Row.EvalId = Identity.Eval;
        }
        return Group;
    };

    struct FGate
    {
        const TCHAR* Name;
        FMtoUCorpusGroupHarness::EEntry Entry;
        // What differs from the connection's identity.
        TFunction<void(FIdentity&)> Change;
        // Mid-case change of the session, e.g. Maya leaving linkage.
        TFunction<void(FMtoUCorpusGroupHarness&)> Prepare;
        const TCHAR* Code;
        const TCHAR* Kind;
    };
    using EEntry = FMtoUCorpusGroupHarness::EEntry;
    const auto NoChange = [](FIdentity&) {};
    const auto NoPrepare = [](FMtoUCorpusGroupHarness&) {};
    const TArray<FGate> Gates = {
        // The five scheduling gates.
        {TEXT("a group during the transition"), EEntry::EditorStarted, NoChange, NoPrepare,
            TEXT("MODE_CONFLICT"), TEXT("scheduling")},
        {TEXT("a group while Maya owns time"), EEntry::MayaStarted, NoChange,
            [](FMtoUCorpusGroupHarness& Harness)
            {
                FMtoUModeMessage Back;
                Back.SessionId = SessionId;
                Back.ModeRevision = 6;
                Back.Mode = TEXT("realtime");
                Back.Control = TEXT("maya");
                Back.Transition = TEXT("ready");
                Harness.Session.NoteMode(Back, FPlatformTime::Seconds());
            },
            TEXT("LINKAGE_NOT_ACTIVE"), TEXT("scheduling")},
        {TEXT("a group of an older mode"), EEntry::MayaStarted,
            [](FIdentity& Identity) { Identity.Mode = 4; }, NoPrepare,
            TEXT("MODE_CONFLICT"), TEXT("scheduling")},
        {TEXT("a group of an older set"), EEntry::MayaStarted,
            [](FIdentity& Identity) { Identity.Set = 2; }, NoPrepare,
            TEXT("SET_REVISION_STALE"), TEXT("scheduling")},
        {TEXT("a group answering a cancelled target"), EEntry::MayaStarted,
            [](FIdentity& Identity) { Identity.Eval = TEXT("seq@99+0"); }, NoPrepare,
            TEXT("EVAL_STALE"), TEXT("scheduling")},
        // Failures: the same codes where the group is ahead of the session, and
        // every other refusal of a parsed group.
        {TEXT("a group of a newer mode"), EEntry::MayaStarted,
            [](FIdentity& Identity) { Identity.Mode = 6; }, NoPrepare,
            TEXT("MODE_CONFLICT"), TEXT("failure")},
        {TEXT("a group of a newer set"), EEntry::MayaStarted,
            [](FIdentity& Identity) { Identity.Set = 4; }, NoPrepare,
            TEXT("SET_REVISION_STALE"), TEXT("failure")},
        {TEXT("a group of another space"), EEntry::MayaStarted,
            [](FIdentity& Identity) { Identity.Space = 1; }, NoPrepare,
            TEXT("SPACE_REVISION_STALE"), TEXT("failure")},
        {TEXT("a group of another session"), EEntry::MayaStarted,
            [](FIdentity& Identity) { Identity.Session = 8; }, NoPrepare,
            TEXT("INVALID_MESSAGE"), TEXT("failure")},
        {TEXT("a group outside the set"), EEntry::MayaStarted,
            [](FIdentity& Identity) { Identity.Objects.Add(TEXT("secondary")); }, NoPrepare,
            TEXT("INVALID_MESSAGE"), TEXT("failure")},
    };
    for (const FGate& Gate : Gates)
    {
        FMtoUCorpusGroupHarness Harness;
        Harness.SetRevision = 3;
        Harness.SpaceRevision = 2;
        const FIdentity Current;
        if (!Harness.Begin(Test, Gate.Name, SessionId, 5, {TEXT("character")},
                Current.Eval, Gate.Entry))
        {
            continue;
        }
        Gate.Prepare(Harness);
        FIdentity Refused;
        Gate.Change(Refused);
        const FMtoUPoseGroupMessage Group = MakeGroup(Refused);
        Harness.Replies.Reset();
        Harness.Session.StagePoseGroup(Group, FPlatformTime::Seconds());
        FMtoUPoseGroupMessage Taken;
        Test.TestFalse(*FString::Printf(TEXT("%s is refused"), Gate.Name),
            Harness.Session.TakeNextStagedGroup(Taken));
        const TSharedPtr<FJsonObject> Error = Harness.LastError();
        Test.TestTrue(*FString::Printf(TEXT("%s is answered with an error"), Gate.Name), Error.IsValid());
        if (!Error.IsValid())
        {
            continue;
        }
        Test.TestEqual(*FString::Printf(TEXT("%s names its code"), Gate.Name),
            Error->GetStringField(TEXT("code")), FString(Gate.Code));
        Test.TestEqual(*FString::Printf(TEXT("%s names its kind"), Gate.Name),
            Error->GetStringField(TEXT("kind")), FString(Gate.Kind));
        Test.TestEqual(*FString::Printf(TEXT("%s names the refused evaluation"), Gate.Name),
            Error->GetStringField(TEXT("eval_id")), Refused.Eval);
        Test.TestEqual(*FString::Printf(TEXT("%s names the refused sample"), Gate.Name),
            static_cast<int32>(Error->GetNumberField(TEXT("sample_serial"))), Refused.Sample);
        // Only a scheduling refusal is counted and kept off the panel's error
        // row; a failure is the session's error.
        const FMtoULinkageView View = Harness.Session.GetView();
        const bool bScheduling = FString(Gate.Kind) == TEXT("scheduling");
        Test.TestEqual(*FString::Printf(TEXT("%s is counted only when it is scheduling"), Gate.Name),
            View.RefusedGroupCount, bScheduling ? 1 : 0);
        Test.TestEqual(*FString::Printf(TEXT("%s reaches the error row only when it is a failure"), Gate.Name),
            View.ErrorCode, bScheduling ? FString() : FString(Gate.Code));
    }

    // A refused group that was never parsed into a session names no group, and
    // is a failure like every error that is not scheduling.
    {
        FMtoUCorpusGroupHarness Harness;
        if (Harness.Begin(Test, TEXT("a removal"), SessionId, 5, {TEXT("character")}, TEXT("seq@1")))
        {
            FMtoURemoveObjectMessage Removal;
            Removal.SessionId = SessionId + 1;
            Removal.ObjectId = TEXT("secondary");
            Removal.SetRevision = 2;
            Harness.Replies.Reset();
            Harness.Session.NoteRemoveObject(Removal);
            const TSharedPtr<FJsonObject> Error = Harness.LastError();
            Test.TestTrue(TEXT("a refused removal is answered"), Error.IsValid());
            if (Error.IsValid())
            {
                Test.TestEqual(TEXT("a refused removal is a failure"),
                    Error->GetStringField(TEXT("kind")), FString(TEXT("failure")));
                Test.TestFalse(TEXT("a refused removal names no group"),
                    Error->HasField(TEXT("eval_id")) || Error->HasField(TEXT("sample_serial")));
            }
        }
    }
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULinkageSessionTest,
    "MtoULiveLink.Linkage.Session",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageSessionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        AddError(TEXT("Live Link client feature is unavailable."));
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World || !GEngine)
    {
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());

    // A private copy of the engine cube carries one Morph, so the applied
    // evidence can name an actually read-back Morph value.
    USkeletalMesh* SharedCube = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    TestNotNull(TEXT("engine cube loads"), SharedCube);
    USkeletalMesh* Mesh = SharedCube
        ? DuplicateObject<USkeletalMesh>(SharedCube, GetTransientPackage())
        : nullptr;
    TestTrue(TEXT("one Morph target is added to the private mesh"),
        Mesh && AddUniformMorph(*Mesh, TEXT("Smile"), FVector3f(0.0f, 1.0f, 0.0f)));
    // An imported character carries Morph curve metadata, so a streamed value
    // reaches the evaluated Morph weight the applied barrier verifies. The
    // private mesh gets it on its own Skeleton duplicate; the engine asset
    // stays untouched.
    USkeleton* FixtureSkeleton = Mesh
        ? DuplicateObject<USkeleton>(Mesh->GetSkeleton(), GetTransientPackage())
        : nullptr;
    if (FixtureSkeleton)
    {
        Mesh->SetSkeleton(FixtureSkeleton);
        FixtureSkeleton->AddCurveMetaData(FName(TEXT("Smile")), false);
        if (FCurveMetaData* MetaData = FixtureSkeleton->GetCurveMetaData(FName(TEXT("Smile"))))
        {
            MetaData->Type.bMorphtarget = true;
        }
    }
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
    Binding->SkeletalMesh = Mesh;
    // One enabled Additional Part whose bones the primary mesh also covers, so
    // only the part check (not the bone union) notices when it goes missing.
    if (Mesh)
    {
        FMtoUCharacterPart& HatPart = Binding->AdditionalParts.AddDefaulted_GetRef();
        HatPart.PartId = FGuid::NewGuid();
        HatPart.PartName = TEXT("Hat");
        HatPart.SkeletalMesh =
            DuplicateObject<USkeletalMesh>(Mesh, GetTransientPackage(), TEXT("SessionHat"));
    }
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor || !Mesh)
    {
        if (World) { World->DestroyWorld(false); GEngine->DestroyWorldContext(World); }
        return false;
    }
    Actor->SetBinding(Binding);
    Actor->PostRegisterAllComponents();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("the actor is paired with the Maya object"), PairLinkageTarget(Actor));

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const FReferenceSkeleton& Skeleton = Mesh->GetRefSkeleton();
    const FString Bones = ReferenceSkeletonBonesJson(Skeleton);
    const FString Pose = PoseTransformsJson(Skeleton);

    FSocket* Client = ConnectLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("Maya client connects"), Client);
    if (!Client)
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    FMtoULinkageReplyReader Reader;
    // The editor ticks the Live Link client every frame; the applied barrier
    // waits for the subject to hold the published group, so the pump ticks it.
    const auto Pump = [&]() { Source->Update(); LiveLinkClient.ForceTick(); };

    const TArray<uint8> Hello = LinkageHelloPacket();
    TestTrue(TEXT("greeting is sent"), SendBytes(*Client, Hello.GetData(), Hello.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("the greeting is answered"), Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump));

    const TArray<uint8> Init = Packet(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\","
             "\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\","
             "\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[\"Smile\"]}"),
        *Bones));
    TestTrue(TEXT("init is sent"), SendBytes(*Client, Init.GetData(), Init.Num()));
    TestTrue(TEXT("negotiation reaches ready"), Reader.Next(*Client, TEXT("ready"), Payload, Pump));

    // The public boundary reaches this source, exactly as the editor does.
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    FMtoULinkageTestHooks Hooks;
    Hooks.PlannedTargets = 2;
    Hooks.Anchor = FTransform(FRotator(-4.0, 37.0, 3.0), FVector(60.0, 40.0, 0.0));
    Hooks.Install();
    MtoUSetLinkageHooks(Hooks.Hooks);

    // ---- entering linkage -------------------------------------------------
    FString EnterError;
    TestTrue(TEXT("linkage entry is accepted"), MtoURequestLinkageEnter(1, EnterError));
    TestEqual(TEXT("the editor took the target's writers over once"), Hooks.TakeOverCalls, 1);
    const FMtoULinkageView EnterView = MtoUGetLinkageView();
    TestEqual(TEXT("the mode is the authority statement"), EnterView.Mode, FString(TEXT("linkage")));
    TestEqual(TEXT("Unreal owns time in linkage"), EnterView.Control, FString(TEXT("unreal")));
    TestEqual(TEXT("the mode revision is the accepted one"), EnterView.Identity.ModeRevision, 1);
    TestTrue(TEXT("the pose gate is closed during the transition"), EnterView.bTransitioning);

    // Maya confirms the transition it was told about.
    const TArray<uint8> ModeReady = Packet(
        TEXT("{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":1,\"mode\":\"linkage\","
             "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"following\"}"));
    TestTrue(TEXT("Maya's mode statement is sent"),
        SendBytes(*Client, ModeReady.GetData(), ModeReady.Num()));
    PollUntil([&]()
    {
        Source->Update();
        return !MtoUGetLinkageView().bTransitioning;
    });
    TestTrue(TEXT("Unreal answers with its own authority statement"),
        Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
    TSharedPtr<FJsonObject> ModeState;
    TestTrue(TEXT("the mode statement is JSON"), JsonObjectFromBytes(Payload, ModeState));
    if (ModeState.IsValid())
    {
        TestEqual(TEXT("the mode statement mode"),
            ModeState->GetStringField(TEXT("mode")), FString(TEXT("linkage")));
        TestEqual(TEXT("the mode statement control"),
            ModeState->GetStringField(TEXT("control")), FString(TEXT("unreal")));
        TestEqual(TEXT("the mode statement revision"),
            static_cast<int32>(ModeState->GetNumberField(TEXT("mode_revision"))), 1);
        // The linkage statement names the takeover's static anchor A.
        const TSharedPtr<FJsonObject>* Anchor = nullptr;
        TestTrue(TEXT("the linkage statement names the anchor"),
            ModeState->TryGetObjectField(TEXT("anchor"), Anchor));
        if (Anchor)
        {
            const TArray<TSharedPtr<FJsonValue>>& Location =
                (*Anchor)->GetArrayField(TEXT("location_cm"));
            TestEqual(TEXT("the anchor location has three values"), Location.Num(), 3);
            TestNearlyEqual(TEXT("the anchor location x"),
                Location.Num() == 3 ? Location[0]->AsNumber() : 0.0, 60.0, 1.0e-6);
            TestNearlyEqual(TEXT("the anchor location y"),
                Location.Num() == 3 ? Location[1]->AsNumber() : 0.0, 40.0, 1.0e-6);
            const TSharedPtr<FJsonObject> Degrees = (*Anchor)->GetObjectField(TEXT("rotation_deg"));
            TestNearlyEqual(TEXT("the anchor yaw"), Degrees->GetNumberField(TEXT("yaw")), 37.0, 1.0e-4);
            TestNearlyEqual(TEXT("the anchor pitch"), Degrees->GetNumberField(TEXT("pitch")), -4.0, 1.0e-4);
            TestNearlyEqual(TEXT("the anchor roll"), Degrees->GetNumberField(TEXT("roll")), 3.0, 1.0e-4);
        }
    }
    TestFalse(TEXT("the pose gate opens once Maya confirmed"),
        MtoUGetLinkageView().bTransitioning);


    // ---- the camera/time pump --------------------------------------------
    TestTrue(TEXT("the current target is serialized"),
        Reader.Next(*Client, TEXT("camera_time"), Payload, Pump));
    TSharedPtr<FJsonObject> CameraTime;
    TestTrue(TEXT("the target is JSON"), JsonObjectFromBytes(Payload, CameraTime));
    FString FirstEvalId;
    if (CameraTime.IsValid())
    {
        FirstEvalId = CameraTime->GetStringField(TEXT("eval_id"));
        TestEqual(TEXT("the target names the session"),
            static_cast<int32>(CameraTime->GetNumberField(TEXT("session_id"))), 1);
        TestEqual(TEXT("the target names the set revision"),
            static_cast<int32>(CameraTime->GetNumberField(TEXT("set_revision"))), 1);
        TestEqual(TEXT("the target names the mode revision"),
            static_cast<int32>(CameraTime->GetNumberField(TEXT("mode_revision"))), 1);
        TestEqual(TEXT("the target names the space revision"),
            static_cast<int32>(CameraTime->GetNumberField(TEXT("space_revision"))), 1);
        const TSharedPtr<FJsonObject> Time = CameraTime->GetObjectField(TEXT("time"));
        const TSharedPtr<FJsonObject> DisplayRate = Time->GetObjectField(TEXT("display_rate"));
        TestEqual(TEXT("the display rate numerator"),
            static_cast<int32>(DisplayRate->GetNumberField(TEXT("numerator"))), 24);
        TestEqual(TEXT("the display rate denominator"),
            static_cast<int32>(DisplayRate->GetNumberField(TEXT("denominator"))), 1);
        TestTrue(TEXT("the evaluated camera travels with the target"),
            CameraTime->GetObjectField(TEXT("camera"))->HasField(TEXT("focal_length_mm")));
        TestTrue(TEXT("the gate travels with the target"),
            CameraTime->GetObjectField(TEXT("gate"))->HasField(TEXT("output_width")));
    }
    const FMtoULinkageView IssuedView = MtoUGetLinkageView();
    TestEqual(TEXT("the view names the issued target"), IssuedView.TargetEvalId, FirstEvalId);

    // ---- one staged group, applied and read back -------------------------
    const TArray<uint8> GroupOne = Packet(LinkageGroupJson(
        FirstEvalId, 1, 1, 1, 1, 1, 1.0, Pose, 1));
    TestTrue(TEXT("the first group is sent"),
        SendBytes(*Client, GroupOne.GetData(), GroupOne.Num()));
    TestTrue(TEXT("the applied evidence answers the group"),
        Reader.Next(*Client, TEXT("applied"), Payload, Pump));
    TSharedPtr<FJsonObject> Applied;
    TestTrue(TEXT("the applied evidence is JSON"), JsonObjectFromBytes(Payload, Applied));
    AddInfo(TEXT("Session applied evidence: ") + FromUtf8(Payload));
    if (Applied.IsValid())
    {
        TestEqual(TEXT("the evidence names the answered target"),
            Applied->GetStringField(TEXT("eval_id")), FirstEvalId);
        TestEqual(TEXT("the evidence reports the application"),
            Applied->GetBoolField(TEXT("applied")), true);
        TestEqual(TEXT("the evidence names the sample"),
            static_cast<int32>(Applied->GetNumberField(TEXT("sample_serial"))), 1);
        TestEqual(TEXT("the evidence names the mode revision"),
            static_cast<int32>(Applied->GetNumberField(TEXT("mode_revision"))), 1);
        TestTrue(TEXT("a successful application names no reason"),
            Applied->GetStringField(TEXT("reason")).IsEmpty());
        const TArray<TSharedPtr<FJsonValue>>& Components = Applied->GetArrayField(TEXT("components"));
        TestEqual(TEXT("the evidence names the negotiated object"), Components.Num(), 1);
        if (Components.Num() == 1)
        {
            const TSharedPtr<FJsonObject> Component = Components[0]->AsObject();
            TestEqual(TEXT("the component row names the object"),
                Component->GetStringField(TEXT("object_id")), FString(TEXT("character")));
            TestTrue(TEXT("the actual bones were read back"),
                static_cast<int32>(Component->GetNumberField(TEXT("bones"))) >= Skeleton.GetNum());
            TestTrue(TEXT("the actual Morph values were read back"),
                static_cast<int32>(Component->GetNumberField(TEXT("morphs"))) >= 1);
        }
    }
    const FMtoULinkageView AppliedView = MtoUGetLinkageView();
    TestEqual(TEXT("the view records the applied target"), AppliedView.AppliedEvalId, FirstEvalId);
    TestEqual(TEXT("the view records the applied sample"), AppliedView.AppliedSampleSerial, 1);

    // ---- the second target and the convergence window --------------------
    // Drive the pump the way the runtime expects: keep ticking the source
    // until the editor has been asked for the second target, then read the
    // wire reply. Anchoring the wait on the runtime's own counter keeps a
    // loaded editor tick from consuming a fixed window before the target
    // exists, which is what made this step flaky under full-suite load.
    const bool bSecondTargetIssued = PollUntil([&]()
    {
        Source->Update();
        return Hooks.SentTargets >= 2;
    }, 5.0);
    TestTrue(TEXT("the editor was asked for the second target"), bSecondTargetIssued);
    FString SecondEvalId;
    TestTrue(TEXT("the next target is serialized"),
        Reader.Next(*Client, TEXT("camera_time"), Payload, Pump));
    if (JsonObjectFromBytes(Payload, CameraTime))
    {
        SecondEvalId = CameraTime->GetStringField(TEXT("eval_id"));
    }
    TestTrue(TEXT("an advancing target replaced the waiting one only"),
        !SecondEvalId.IsEmpty() && SecondEvalId != FirstEvalId);
    const TArray<uint8> GroupTwo = Packet(LinkageGroupJson(
        SecondEvalId, 1, 1, 1, 1, 1, 2.0, Pose, 1));
    TestTrue(TEXT("the second group is sent"),
        SendBytes(*Client, GroupTwo.GetData(), GroupTwo.Num()));
    TestTrue(TEXT("the second applied evidence answers the group"),
        Reader.Next(*Client, TEXT("applied"), Payload, Pump));

    // With no further target the desired, issued and applied triples agree.
    const bool bConverged = PollUntil([&]()
    {
        Source->Update();
        return MtoUGetLinkageView().bConverged;
    }, 5.0);
    TestTrue(TEXT("the view reports the converged linkage"), bConverged);
    TestEqual(TEXT("the pump asked the editor for exactly two targets"), Hooks.SentTargets, 2);

    // ---- a stale group keeps the last complete display -------------------
    const TArray<uint8> StaleGroup = Packet(LinkageGroupJson(
        TEXT("seq@9+0"), 1, 1, 1, 1, 1, 9.0, Pose, 1));
    TestTrue(TEXT("the stale group is sent"),
        SendBytes(*Client, StaleGroup.GetData(), StaleGroup.Num()));
    TestTrue(TEXT("the stale group is refused"),
        Reader.Next(*Client, TEXT("error"), Payload, Pump));
    TSharedPtr<FJsonObject> StaleError;
    TestTrue(TEXT("the refusal is JSON"), JsonObjectFromBytes(Payload, StaleError));
    if (StaleError.IsValid())
    {
        TestEqual(TEXT("the refusal names the frozen code"),
            StaleError->GetStringField(TEXT("code")), FString(TEXT("EVAL_STALE")));
        TestEqual(TEXT("the refusal is scheduling"),
            StaleError->GetStringField(TEXT("kind")), FString(TEXT("scheduling")));
        TestEqual(TEXT("the refusal names the refused evaluation"),
            StaleError->GetStringField(TEXT("eval_id")), FString(TEXT("seq@9+0")));
        TestEqual(TEXT("the refusal names the refused sample"),
            static_cast<int32>(StaleError->GetNumberField(TEXT("sample_serial"))), 1);
    }
    const FMtoULinkageView AfterStale = MtoUGetLinkageView();
    TestEqual(TEXT("a refused group keeps the applied target"),
        AfterStale.AppliedEvalId, SecondEvalId);
    TestTrue(TEXT("a stale group is scheduling noise, not an error row"),
        AfterStale.Error.IsEmpty() && AfterStale.ErrorCode.IsEmpty());
    TestEqual(TEXT("the stale group is counted"), AfterStale.RefusedGroupCount, 1);

    // ---- the failure paths of the whole-group barrier --------------------
    // Every group so far carried Smile = 0.5; the groups below carry 0.9, so
    // the displays tell which group they show.
    const FLiveLinkSubjectKey CharacterKey(SourceGuid, FName(TEXT("MtoU_Character")));
    const auto SubjectGeneration = [&]() -> FString
    {
        FLiveLinkSubjectFrameData SubjectFrame;
        if (LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                CharacterKey, ULiveLinkAnimationRole::StaticClass(), SubjectFrame)
            && SubjectFrame.FrameData.GetBaseData())
        {
            return SubjectFrame.FrameData.GetBaseData()->MetaData.StringMetaData
                .FindRef(FName(TEXT("MtoU.LinkageGeneration")));
        }
        return FString();
    };
    const auto ShownSmile = [&](const USkeletalMeshComponent* Display) -> float
    {
        // Each display's mesh owns its Morph targets.
        const UMorphTarget* SmileMorph = Display && Display->GetSkeletalMeshAsset()
            ? Display->GetSkeletalMeshAsset()->FindMorphTarget(FName(TEXT("Smile")))
            : nullptr;
        if (!SmileMorph)
        {
            return -1.0f;
        }
        if (const int32* WeightIndex = Display->ActiveMorphTargets.Find(SmileMorph))
        {
            return Display->MorphTargetWeights.IsValidIndex(*WeightIndex)
                ? Display->MorphTargetWeights[*WeightIndex]
                : 0.0f;
        }
        return 0.0f;
    };
    USkeletalMeshComponent* PrimaryDisplay = Actor->GetSkeletalMeshComponent();
    UMtoUCharacterPartComponent* HatDisplay = Actor->GetCharacterPartComponents().Num() > 0
        ? Actor->GetCharacterPartComponents()[0].Get()
        : nullptr;
    TestNotNull(TEXT("the enabled part has a display"), HatDisplay);
    const auto AssertPreviousGroupShown = [&](const TCHAR* What)
    {
        TestNearlyEqual(*FString::Printf(TEXT("%s: the primary display keeps the last group"), What),
            ShownSmile(PrimaryDisplay), 0.5f, 1.0e-3f);
        TestEqual(*FString::Printf(TEXT("%s: the latest complete application stays"), What),
            MtoUGetLinkageView().AppliedEvalId, SecondEvalId);
    };
    // Collects every `applied` the source sends while it is pumped. Each pump
    // listens only briefly: the source answers within the update that decides
    // a group, so a full read timeout per pump only adds idle seconds.
    constexpr double CollectWindowSeconds = 0.2;
    const auto CollectApplied = [&](int32 Pumps)
    {
        TArray<TSharedPtr<FJsonObject>> Answers;
        const auto Take = [&](const TArray<uint8>& Bytes)
        {
            TSharedPtr<FJsonObject> Object;
            if (JsonObjectFromBytes(Bytes, Object) && Object.IsValid())
            {
                Answers.Add(Object);
            }
        };
        for (int32 Index = 0; Index < Pumps; ++Index)
        {
            Pump();
            TArray<uint8> Fresh;
            if (Reader.Next(*Client, TEXT("applied"), Fresh, Pump, CollectWindowSeconds))
            {
                Take(Fresh);
            }
            if (TArray<TArray<uint8>>* Queued = Reader.Pending.Find(TEXT("applied")))
            {
                for (const TArray<uint8>& Bytes : *Queued)
                {
                    Take(Bytes);
                }
                Queued->Reset();
            }
        }
        return Answers;
    };
    const auto AnswerFor = [](const TArray<TSharedPtr<FJsonObject>>& Answers,
        const FString& EvalId, int32 SampleSerial) -> TSharedPtr<FJsonObject>
    {
        for (const TSharedPtr<FJsonObject>& Answer : Answers)
        {
            if (Answer->GetStringField(TEXT("eval_id")) == EvalId
                && static_cast<int32>(Answer->GetNumberField(TEXT("sample_serial"))) == SampleSerial)
            {
                return Answer;
            }
        }
        return nullptr;
    };
    // Pumps until the source answers the named group, returning as soon as it
    // does; the caller then checks what the answer says.
    const auto AwaitAnswer = [&](const FString& EvalId, int32 SampleSerial)
    {
        TArray<TSharedPtr<FJsonObject>> Answers;
        TSharedPtr<FJsonObject> Found;
        PollUntil([&]()
        {
            Answers.Append(CollectApplied(1));
            Found = AnswerFor(Answers, EvalId, SampleSerial);
            return Found.IsValid();
        }, 3.0);
        return Found;
    };
    // Sends one 0.9 group, lets one update publish it and the client's own
    // tick hand it to the subject; true once the subject holds it while no
    // display was allowed to evaluate it yet.
    const auto PublishToSubject = [&](const FString& EvalId, int32 SampleSerial) -> bool
    {
        const TArray<uint8> Group = Packet(LinkageGroupJson(
            EvalId, SampleSerial, 1, 1, 1, 1, 5.0, Pose, 1, 0.9));
        if (!SendBytes(*Client, Group.GetData(), Group.Num()))
        {
            return false;
        }
        const FString Generation = FString::Printf(TEXT("%s#%d"), *EvalId, SampleSerial);
        return PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            return SubjectGeneration().EndsWith(Generation);
        }, 3.0);
    };
    TestTrue(TEXT("the subject holds the last applied group"),
        SubjectGeneration().Contains(SecondEvalId));
    AssertPreviousGroupShown(TEXT("before the failure cases"));
    TestNearlyEqual(TEXT("before the failure cases: the part shows the last group"),
        ShownSmile(HatDisplay), 0.5f, 1.0e-3f);

    // 1. Published, then cancelled by a pause in a later, separate update.
    Hooks.PlannedTargets = 3;
    TestTrue(TEXT("a target to cancel is issued"),
        Reader.Next(*Client, TEXT("camera_time"), Payload, Pump));
    FString CancelledEvalId;
    if (JsonObjectFromBytes(Payload, CameraTime))
    {
        CancelledEvalId = CameraTime->GetStringField(TEXT("eval_id"));
    }
    TestTrue(TEXT("the group to cancel reaches the subject before the event"),
        PublishToSubject(CancelledEvalId, 1));
    // The event happens in the editor only now, after the publication.
    Hooks.PlannedTargets = 4;
    Hooks.bNextDiscontinuous = true;
    Source->Update();
    const TArray<TSharedPtr<FJsonObject>> CancelAnswers = CollectApplied(4);
    TestFalse(TEXT("a group cancelled after its publication is never confirmed"),
        AnswerFor(CancelAnswers, CancelledEvalId, 1).IsValid());
    TestFalse(TEXT("the subject does not keep the cancelled group"),
        SubjectGeneration().EndsWith(CancelledEvalId + TEXT("#1")));
    AssertPreviousGroupShown(TEXT("after a cancel in a later update"));

    // The event's target is issued; its first answer meets a part that
    // evaluates another subject, so half of the character would show it.
    TestTrue(TEXT("the event's target is issued"),
        Reader.Next(*Client, TEXT("camera_time"), Payload, Pump));
    FString EventEvalId;
    if (JsonObjectFromBytes(Payload, CameraTime))
    {
        EventEvalId = CameraTime->GetStringField(TEXT("eval_id"));
    }
    ULiveLinkInstance* HatInstance = HatDisplay
        ? Cast<ULiveLinkInstance>(HatDisplay->GetAnimInstance())
        : nullptr;
    TestNotNull(TEXT("the part evaluates Live Link"), HatInstance);

    // 2. Half the character evaluates the group: nothing is shown.
    if (HatInstance)
    {
        HatInstance->SetSubject(FLiveLinkSubjectName(FName(TEXT("MtoU_Elsewhere"))));
    }
    TestTrue(TEXT("the half-evaluated group reaches the subject"),
        PublishToSubject(EventEvalId, 1));
    const TSharedPtr<FJsonObject> Half = AwaitAnswer(EventEvalId, 1);
    // A refused group's fallback reaches the displays in the following updates.
    CollectApplied(2);
    TestTrue(TEXT("the half-evaluated group is answered"), Half.IsValid());
    if (Half.IsValid())
    {
        TestFalse(TEXT("the half-evaluated group is not confirmed"),
            Half->GetBoolField(TEXT("applied")));
        TestTrue(TEXT("the refusal names the display that disagrees"),
            Half->GetStringField(TEXT("reason")).Contains(HatDisplay->GetName()));
    }
    AssertPreviousGroupShown(TEXT("after a half-evaluated group"));
    if (HatInstance)
    {
        HatInstance->SetSubject(FLiveLinkSubjectName(FName(TEXT("MtoU_Character"))));
    }

    // 3. A part goes missing after the publication: refused, no crash.
    TestTrue(TEXT("the group whose part goes missing reaches the subject"),
        PublishToSubject(EventEvalId, 2));
    USkeletalMesh* HatMesh = HatDisplay ? HatDisplay->GetSkeletalMeshAsset() : nullptr;
    if (HatDisplay)
    {
        HatDisplay->SetSkeletalMeshAsset(nullptr);
    }
    const TSharedPtr<FJsonObject> Missing = AwaitAnswer(EventEvalId, 2);
    // A refused group's fallback reaches the displays in the following updates.
    CollectApplied(2);
    TestTrue(TEXT("the group with a part missing after publication is answered"),
        Missing.IsValid());
    if (Missing.IsValid())
    {
        TestFalse(TEXT("the group with a missing part is not confirmed"),
            Missing->GetBoolField(TEXT("applied")));
        TestTrue(TEXT("the refusal names the missing part"),
            Missing->GetStringField(TEXT("reason")).Contains(TEXT("part 'Hat'")));
    }
    TestNearlyEqual(TEXT("after a missing part: the primary display keeps the last group"),
        ShownSmile(PrimaryDisplay), 0.5f, 1.0e-3f);
    TestEqual(TEXT("after a missing part: the latest complete application stays"),
        MtoUGetLinkageView().AppliedEvalId, SecondEvalId);
    if (HatDisplay)
    {
        HatDisplay->SetSkeletalMeshAsset(HatMesh);
    }
    // The restored part shows the last complete group once it evaluates.
    CollectApplied(2);
    AssertPreviousGroupShown(TEXT("after the part returns"));

    // 4. A part missing before the publication refuses the group at once.
    if (HatDisplay)
    {
        HatDisplay->SetSkeletalMeshAsset(nullptr);
    }
    const TArray<uint8> Unshown = Packet(LinkageGroupJson(
        EventEvalId, 3, 1, 1, 1, 1, 5.0, Pose, 1, 0.9));
    TestTrue(TEXT("the group meeting a missing part is sent"),
        SendBytes(*Client, Unshown.GetData(), Unshown.Num()));
    TSharedPtr<FJsonObject> Refused;
    PollUntil([&]()
    {
        Refused = AnswerFor(CollectApplied(1), EventEvalId, 3);
        return Refused.IsValid();
    }, 3.0);
    TestTrue(TEXT("the group meeting a missing part is answered"), Refused.IsValid());
    AssertPreviousGroupShown(TEXT("after a part missing before publication"));
    if (Refused.IsValid())
    {
        TestFalse(TEXT("the group meeting a missing part is not confirmed"),
            Refused->GetBoolField(TEXT("applied")));
        TestTrue(TEXT("the refusal before publication names the part"),
            Refused->GetStringField(TEXT("reason")).Contains(TEXT("part 'Hat'")));
    }
    if (HatDisplay)
    {
        HatDisplay->SetSkeletalMeshAsset(HatMesh);
    }
    CollectApplied(2);

    // 5. The subject never receives the group: another frame always takes
    //    its place before the subject snapshot, so it is refused after the
    //    window.
    const auto PushForeign = [&]()
    {
        FLiveLinkSubjectFrameData Current;
        if (LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                CharacterKey, ULiveLinkAnimationRole::StaticClass(), Current))
        {
            FLiveLinkFrameDataStruct Foreign;
            Foreign.InitializeWith(Current.FrameData);
            if (FLiveLinkBaseFrameData* Base = Foreign.GetBaseData())
            {
                Base->WorldTime = FLiveLinkWorldTime();
                Base->MetaData.StringMetaData.Add(
                    FName(TEXT("MtoU.LinkageGeneration")), TEXT("foreign"));
            }
            LiveLinkClient.PushSubjectFrameData_AnyThread(CharacterKey, MoveTemp(Foreign));
        }
    };
    const auto ForeignPump = [&]()
    {
        Source->Update();
        PushForeign();
        LiveLinkClient.ForceTick();
    };
    const TArray<uint8> LostGroup = Packet(LinkageGroupJson(
        EventEvalId, 4, 1, 1, 1, 1, 5.0, Pose, 1, 0.9));
    TestTrue(TEXT("the group the subject loses is sent"),
        SendBytes(*Client, LostGroup.GetData(), LostGroup.Num()));
    TSharedPtr<FJsonObject> Lost;
    PollUntil([&]()
    {
        TArray<uint8> Reply;
        TSharedPtr<FJsonObject> Object;
        if (Reader.Next(*Client, TEXT("applied"), Reply, ForeignPump)
            && JsonObjectFromBytes(Reply, Object) && Object.IsValid()
            && Object->GetStringField(TEXT("eval_id")) == EventEvalId
            && static_cast<int32>(Object->GetNumberField(TEXT("sample_serial"))) == 4)
        {
            Lost = Object;
        }
        return Lost.IsValid();
    }, FMtoUProtocol::LinkageConvergenceSeconds + 4.0);
    TestTrue(TEXT("the group the subject lost is answered"), Lost.IsValid());
    if (Lost.IsValid())
    {
        TestFalse(TEXT("the group the subject lost is not confirmed"),
            Lost->GetBoolField(TEXT("applied")));
        TestTrue(TEXT("the refusal names the lost subject frame"),
            Lost->GetStringField(TEXT("reason")).Contains(TEXT("never received")));
    }
    CollectApplied(2);
    AssertPreviousGroupShown(TEXT("after the subject lost a group"));

    // 6. A complete group switches every display together.
    TestTrue(TEXT("a complete group reaches the subject"), PublishToSubject(EventEvalId, 5));
    const TSharedPtr<FJsonObject> Complete = AwaitAnswer(EventEvalId, 5);
    TestTrue(TEXT("the complete group is answered"), Complete.IsValid());
    if (Complete.IsValid())
    {
        TestTrue(TEXT("the complete group is confirmed"), Complete->GetBoolField(TEXT("applied")));
    }
    TestNearlyEqual(TEXT("the primary display shows the complete group"),
        ShownSmile(PrimaryDisplay), 0.9f, 1.0e-3f);
    TestNearlyEqual(TEXT("the part shows the complete group"),
        ShownSmile(HatDisplay), 0.9f, 1.0e-3f);
    TestEqual(TEXT("the complete group is the latest complete application"),
        MtoUGetLinkageView().AppliedEvalId, EventEvalId);
    // While linkage owns time a display changes only through the barrier:
    // its own tick is held, so it never consumes an unverified group.
    TestFalse(TEXT("linkage holds the primary display's own tick"),
        PrimaryDisplay->IsComponentTickEnabled());
    TestFalse(TEXT("linkage holds the part's own tick"),
        HatDisplay && HatDisplay->IsComponentTickEnabled());

    // ---- a display whose Live Link evaluation was stopped from outside ----
    // A Sequencer restoring what a muted track saved before the takeover puts
    // an anim instance back with its evaluation stopped; the set's display
    // must evaluate its subject again instead of freezing on an old frame.
    if (ULiveLinkInstance* Stopped = Cast<ULiveLinkInstance>(PrimaryDisplay->GetAnimInstance()))
    {
        Stopped->EnableLiveLinkEvaluation(false);
        Source->Update();
        TestTrue(TEXT("the display of the set evaluates its subject again"),
            Stopped->GetEnableLiveLinkEvaluation());
    }
    if (HatDisplay)
    {
        if (ULiveLinkInstance* Stopped = Cast<ULiveLinkInstance>(HatDisplay->GetAnimInstance()))
        {
            Stopped->EnableLiveLinkEvaluation(false);
            Source->Update();
            TestTrue(TEXT("the part of the set evaluates its subject again"),
                Stopped->GetEnableLiveLinkEvaluation());
        }
    }

    // ---- the scheduling measurement --------------------------------------
    {
        const FMtoULinkageScheduleStats Stats = MtoUGetLinkageScheduleStats();
        AddInfo(FString::Printf(TEXT("Schedule: issued %d, applied %d, cancelled %d, failed %d, coalesced %d"),
            Stats.Issued, Stats.Applied, Stats.Cancelled, Stats.Failed, Stats.Coalesced));
        TestTrue(TEXT("every issued target is recorded"),
            Stats.Records.Num() == Stats.Issued && Stats.DroppedRecords == 0);
        TestTrue(TEXT("the confirmed groups are counted as applied"), Stats.Applied >= 3);
        TestTrue(TEXT("the target a pause dropped is counted as cancelled"), Stats.Cancelled >= 1);
        int32 Open = 0;
        bool bAppliedAfterIssue = true;
        for (const FMtoULinkageIssueRecord& Record : Stats.Records)
        {
            Open += Record.Outcome == TEXT("open") ? 1 : 0;
            if (Record.Outcome == TEXT("applied"))
            {
                bAppliedAfterIssue &= Record.AppliedSeconds >= Record.IssuedSeconds;
            }
        }
        TestEqual(TEXT("every issue ends once"),
            Stats.Applied + Stats.Cancelled + Open, Stats.Issued);
        TestTrue(TEXT("the half group the barrier refused is counted"), Stats.Failed >= 1);
        TestTrue(TEXT("a group is applied after its target was issued"), bAppliedAfterIssue);
        TestEqual(TEXT("at most one target is in flight"), Stats.InFlightPeak, 1);
        TestTrue(TEXT("at most one target waits"), Stats.PendingPeak <= 1);
        TestTrue(TEXT("the staged groups stay within the frozen budget"),
            Stats.StagedPeak <= FMtoUProtocol::MaxPendingCameraTargets);
        TestTrue(TEXT("the outgoing control queue stays within the frozen budget"),
            Stats.OutgoingControlPeak >= 1 && Stats.OutgoingControlPeak <= FMtoUProtocol::MaxControlQueue);
        MtoUResetLinkageScheduleStats();
        TestEqual(TEXT("a reset starts a new measurement window"),
            MtoUGetLinkageScheduleStats().Issued, 0);
    }

    // ---- leaving for realtime and ending the preview ---------------------
    FString LeaveError;
    TestTrue(TEXT("leaving for realtime is accepted"),
        MtoURequestLinkageLeave(TEXT("realtime"), 2, LeaveError));
    TestTrue(TEXT("Unreal answers the leave with its authority statement"),
        Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
    if (JsonObjectFromBytes(Payload, ModeState))
    {
        TestEqual(TEXT("the leave statement mode"),
            ModeState->GetStringField(TEXT("mode")), FString(TEXT("realtime")));
        TestEqual(TEXT("the leave statement control"),
            ModeState->GetStringField(TEXT("control")), FString(TEXT("maya")));
        TestEqual(TEXT("the leave statement revision"),
            static_cast<int32>(ModeState->GetNumberField(TEXT("mode_revision"))), 2);
    }
    TestEqual(TEXT("Maya restores its own state, so Unreal keeps the takeover"),
        Hooks.RestoreCalls, 0);
    // Realtime under the kept takeover still streams into the set's displays.
    if (ULiveLinkInstance* Stopped = Cast<ULiveLinkInstance>(PrimaryDisplay->GetAnimInstance()))
    {
        Stopped->EnableLiveLinkEvaluation(false);
        Source->Update();
        TestTrue(TEXT("the kept takeover evaluates the subject again in realtime"),
            Stopped->GetEnableLiveLinkEvaluation());
    }

    TestTrue(TEXT("entering linkage again is accepted"), MtoURequestLinkageEnter(3, EnterError));
    const TArray<uint8> ModeConfirm = Packet(
        TEXT("{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":3,\"mode\":\"linkage\","
             "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"following again\"}"));
    TestTrue(TEXT("Maya confirms the second transition"),
        SendBytes(*Client, ModeConfirm.GetData(), ModeConfirm.Num()));
    PollUntil([&]()
    {
        Source->Update();
        return !MtoUGetLinkageView().bTransitioning;
    });
    // The game thread must process the confirmation before the next
    // transition request, because a transition in progress refuses a leave.
    PollUntil([&]()
    {
        Source->Update();
        return !MtoUGetLinkageView().bTransitioning;
    });
    // The restored writer takes the display back from Live Link, as a
    // restored Level Sequence or animation does.
    FMtoULinkageHooks HandBackHooks = Hooks.Hooks;
    HandBackHooks.RestoreTarget = [&Hooks, PrimaryDisplay](FString& OutError, FString& OutErrorCode)
    {
        const bool bRestored = Hooks.Hooks.RestoreTarget(OutError, OutErrorCode);
        PrimaryDisplay->SetAnimationMode(EAnimationMode::AnimationSingleNode);
        return bRestored;
    };
    MtoUSetLinkageHooks(HandBackHooks);
    FString EndError;
    TestTrue(TEXT("ending the preview is accepted"),
        MtoURequestLinkageLeave(TEXT("end"), 4, EndError));
    TestEqual(TEXT("ending the preview restores every borrowed writer"), Hooks.RestoreCalls, 1);
    const FMtoULinkageView EndedView = MtoUGetLinkageView();
    TestEqual(TEXT("the ended linkage reports realtime"), EndedView.Mode, FString(TEXT("realtime")));
    Pump();
    for (int32 Update = 0; Update < 3; ++Update)
    {
        Source->Update();
    }
    TestEqual(TEXT("after the end the restored writer keeps the display"),
        static_cast<int32>(PrimaryDisplay->GetAnimationMode()),
        static_cast<int32>(EAnimationMode::AnimationSingleNode));
    TestTrue(TEXT("realtime gives the primary display its own tick back"),
        PrimaryDisplay->IsComponentTickEnabled());
    TestTrue(TEXT("realtime gives the part its own tick back"),
        HatDisplay && HatDisplay->IsComponentTickEnabled());
    TestTrue(TEXT("no control message stayed undelivered"),
        Source->GetQueuedControlMessageCount() == 0);

    MtoUSetLinkageHooks(FMtoULinkageHooks());
    MtoUSetActiveSource(PreviousSource);
    MtoUClearLinkageTarget(*Actor);
    DestroySocket(*SocketSubsystem, Client);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

// ---------------------------------------------------------------------------
// Protocol v12: legal mode/control pairs, error kinds and the group refusals.
// ---------------------------------------------------------------------------

namespace
{
/** The first reply a packet holds, decoded; null when it does not decode. */
TSharedPtr<FJsonObject> DecodeReply(const TArray<uint8>& Packet)
{
    FMtoUFrameDecoder Decoder;
    Decoder.Append(Packet.GetData(), Packet.Num());
    TArray<uint8> Payload;
    FString Error;
    TSharedPtr<FJsonObject> Reply;
    if (Decoder.Pop(Payload, Error) != EMtoUDecodeResult::Message
        || !JsonObjectFromBytes(Payload, Reply))
    {
        return nullptr;
    }
    return Reply;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUModeControlPairTest,
    "MtoULiveLink.Protocol.ModeControlPairs",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUModeControlPairTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    const auto Parse = [&](const TCHAR* Mode, const TCHAR* Control, const TCHAR* Transition,
        FString& OutError, FString& OutCode)
    {
        FMtoUModeMessage Message;
        return FMtoUProtocol::ParseMode(
            Utf8(FString::Printf(
                TEXT("{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":2,\"mode\":\"%s\","
                     "\"control\":\"%s\",\"transition\":\"%s\",\"detail\":\"why\"}"),
                Mode, Control, Transition)),
            Message, OutError, &OutCode);
    };
    FString Error;
    FString Code;
    // The legal pairs: linkage belongs to Unreal, realtime to Maya.
    TestTrue(TEXT("linkage under Unreal is accepted"),
        Parse(TEXT("linkage"), TEXT("unreal"), TEXT("ready"), Error, Code));
    TestTrue(TEXT("realtime under Maya is accepted"),
        Parse(TEXT("realtime"), TEXT("maya"), TEXT("ready"), Error, Code));
    TestTrue(TEXT("a failed transition is a realtime statement"),
        Parse(TEXT("realtime"), TEXT("maya"), TEXT("failed"), Error, Code));

    // Everything else contradicts itself, is refused as one message with
    // INVALID_MESSAGE and names the field that contradicts.
    struct FIllegal
    {
        const TCHAR* Mode;
        const TCHAR* Control;
        const TCHAR* Transition;
        const TCHAR* Keyword;
    };
    const FIllegal Illegal[] = {
        {TEXT("realtime"), TEXT("unreal"), TEXT("ready"), TEXT("control")},
        {TEXT("realtime"), TEXT("unreal"), TEXT("failed"), TEXT("control")},
        {TEXT("linkage"), TEXT("maya"), TEXT("ready"), TEXT("control")},
        {TEXT("linkage"), TEXT("maya"), TEXT("failed"), TEXT("control")},
        {TEXT("linkage"), TEXT("unreal"), TEXT("failed"), TEXT("transition")},
        {TEXT("cached"), TEXT("maya"), TEXT("ready"), TEXT("mode")},
        {TEXT("cached"), TEXT("unreal"), TEXT("ready"), TEXT("mode")},
        {TEXT("warp"), TEXT("maya"), TEXT("ready"), TEXT("mode")},
    };
    for (const FIllegal& Case : Illegal)
    {
        const FString Name = FString::Printf(
            TEXT("%s/%s/%s"), Case.Mode, Case.Control, Case.Transition);
        Code.Reset();
        TestFalse(*FString::Printf(TEXT("%s is refused"), *Name),
            Parse(Case.Mode, Case.Control, Case.Transition, Error, Code));
        TestEqual(*FString::Printf(TEXT("%s is an invalid message"), *Name),
            Code, FString(TEXT("INVALID_MESSAGE")));
        TestTrue(*FString::Printf(TEXT("%s names %s"), *Name, Case.Keyword),
            Error.Contains(Case.Keyword));
    }

    // The session no longer adopts the control a statement carries: even a
    // contradictory realtime statement leaves Maya in control.
    FMtoUCorpusGroupHarness Harness;
    if (!Harness.Begin(*this, TEXT("mode-control"), 1, 4, {TEXT("character")}, TEXT("seq@1")))
    {
        return false;
    }
    FMtoUModeMessage Contradiction;
    Contradiction.SessionId = 1;
    Contradiction.ModeRevision = 5;
    Contradiction.Mode = TEXT("realtime");
    Contradiction.Control = TEXT("unreal");
    Contradiction.Transition = TEXT("ready");
    Harness.Session.NoteMode(Contradiction, FPlatformTime::Seconds());
    const FMtoULinkageView View = Harness.Session.GetView();
    TestEqual(TEXT("the session returns to realtime"), View.Mode, FString(TEXT("realtime")));
    TestEqual(TEXT("Maya is in control of realtime whatever the statement said"),
        View.Control, FString(TEXT("maya")));
    TSharedPtr<FJsonObject> State;
    for (const TSharedPtr<FJsonObject>& Reply : Harness.Replies)
    {
        if (Reply->GetStringField(TEXT("type")) == TEXT("mode_state"))
        {
            State = Reply;
        }
    }
    TestTrue(TEXT("Unreal answers with its own authority statement"), State.IsValid());
    if (State.IsValid())
    {
        TestEqual(TEXT("the statement names the realtime mode"),
            State->GetStringField(TEXT("mode")), FString(TEXT("realtime")));
        TestEqual(TEXT("the statement names Maya as the controller"),
            State->GetStringField(TEXT("control")), FString(TEXT("maya")));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUErrorKindEncodingTest,
    "MtoULiveLink.Protocol.ErrorKind",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUErrorKindEncodingTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Every error names its kind, a failure unless the caller says otherwise.
    const TSharedPtr<FJsonObject> Plain = DecodeReply(
        FMtoUProtocol::EncodeError(TEXT("INVALID_MESSAGE"), TEXT("bad"), TEXT("worse")));
    TestTrue(TEXT("an error decodes"), Plain.IsValid());
    if (Plain.IsValid())
    {
        TestEqual(TEXT("an error defaults to a failure"),
            Plain->GetStringField(TEXT("kind")), FString(TEXT("failure")));
        TestFalse(TEXT("an error that refuses no group names no evaluation"),
            Plain->HasField(TEXT("eval_id")));
        TestFalse(TEXT("an error that refuses no group names no sample"),
            Plain->HasField(TEXT("sample_serial")));
    }
    const TSharedPtr<FJsonObject> Scheduling = DecodeReply(FMtoUProtocol::EncodeError(
        TEXT("EVAL_STALE"), TEXT("stale"), TEXT("detail"), INDEX_NONE, INDEX_NONE,
        ESendErrorKind::Scheduling, TEXT("seq@7+0"), 3));
    TestTrue(TEXT("a scheduling error decodes"), Scheduling.IsValid());
    if (Scheduling.IsValid())
    {
        TestEqual(TEXT("a scheduling error says so"),
            Scheduling->GetStringField(TEXT("kind")), FString(TEXT("scheduling")));
        TestEqual(TEXT("a refused group names its evaluation"),
            Scheduling->GetStringField(TEXT("eval_id")), FString(TEXT("seq@7+0")));
        TestEqual(TEXT("a refused group names its sample"),
            static_cast<int32>(Scheduling->GetNumberField(TEXT("sample_serial"))), 3);
    }
    // The group identity is both fields or neither.
    const TSharedPtr<FJsonObject> Half = DecodeReply(FMtoUProtocol::EncodeError(
        TEXT("EVAL_STALE"), TEXT("stale"), TEXT("detail"), INDEX_NONE, INDEX_NONE,
        ESendErrorKind::Failure, TEXT("seq@7+0"), INDEX_NONE));
    TestTrue(TEXT("half an identity decodes"), Half.IsValid());
    if (Half.IsValid())
    {
        TestFalse(TEXT("an evaluation without a sample names neither"),
            Half->HasField(TEXT("eval_id")) || Half->HasField(TEXT("sample_serial")));
    }
    // A cache error keeps its identity beside the kind.
    const TSharedPtr<FJsonObject> Cache = DecodeReply(FMtoUProtocol::EncodeError(
        TEXT("CACHE_NOT_READY"), TEXT("no cache"), TEXT("detail"), 2, 5));
    TestTrue(TEXT("a cache error decodes"), Cache.IsValid());
    if (Cache.IsValid())
    {
        TestEqual(TEXT("a cache error is a failure"),
            Cache->GetStringField(TEXT("kind")), FString(TEXT("failure")));
        TestEqual(TEXT("a cache error keeps its upload"),
            static_cast<int32>(Cache->GetNumberField(TEXT("upload_id"))), 2);
        TestEqual(TEXT("a cache error keeps its play"),
            static_cast<int32>(Cache->GetNumberField(TEXT("play_id"))), 5);
    }
    TestEqual(TEXT("the failure spelling"),
        FString(FMtoUProtocol::ErrorKindName(ESendErrorKind::Failure)), FString(TEXT("failure")));
    TestEqual(TEXT("the scheduling spelling"),
        FString(FMtoUProtocol::ErrorKindName(ESendErrorKind::Scheduling)),
        FString(TEXT("scheduling")));

    // The types Maya may send; a retired one is not among them.
    for (const TCHAR* Defined : {TEXT("hello"), TEXT("init"), TEXT("frame"), TEXT("cache_enter"),
            TEXT("cache_begin"), TEXT("cache_frame"), TEXT("cache_end"), TEXT("cache_clear"),
            TEXT("mode"), TEXT("group"), TEXT("leave_linkage"), TEXT("remove_object")})
    {
        TestTrue(*FString::Printf(TEXT("%s is a defined type"), Defined),
            FMtoUProtocol::IsDefinedMessageType(Defined));
    }
    for (const TCHAR* Undefined : {TEXT("cache_play"), TEXT("cache_stop"), TEXT("reference_query"),
            TEXT("cache_other"), TEXT("cache_"), TEXT("error"), TEXT("mode_state"), TEXT("")})
    {
        TestFalse(*FString::Printf(TEXT("'%s' is not a defined type"), Undefined),
            FMtoUProtocol::IsDefinedMessageType(Undefined));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULocalPlaybackWithoutCacheTest,
    "MtoULiveLink.CachedPlayback.LocalPlaybackWithoutCache",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULocalPlaybackWithoutCacheTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUCacheSession Session;
    Session.BeginSession({1, 0, 7});
    FMtoUCachePlaybackView View = Session.GetView();
    View.bConnected = true;
    TestFalse(TEXT("a new session offers no playback"), View.CanPlay());
    const FMtoUCacheTransition Refused = Session.StartLocalPlayback();
    TestFalse(TEXT("a start without a cache is refused"), Refused.bAccepted);
    TestEqual(TEXT("the refusal names the frozen code"),
        Refused.ErrorCode, FString(TEXT("CACHE_NOT_READY")));
    TestFalse(TEXT("the refusal does not blame a request Maya never sends"),
        Refused.Details.Contains(TEXT("cache_play")));
    TestEqual(TEXT("the refused start leaves the session idle"),
        Session.GetState(), EMtoUCacheState::Idle);
    View = Session.GetView();
    View.bConnected = true;
    TestFalse(TEXT("the refused start offers no playback either"), View.CanPlay());
    return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULinkageModeTransitionTest,
    "MtoULiveLink.Linkage.ModeTransitions",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageModeTransitionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        AddError(TEXT("Live Link client feature is unavailable."));
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World || !GEngine)
    {
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor)
    {
        return false;
    }
    Actor->PostRegisterAllComponents();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("the actor is paired with the Maya object"), PairLinkageTarget(Actor));

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const USkeletalMesh* Mesh = Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset();
    const FReferenceSkeleton* Skeleton = Mesh ? &Mesh->GetRefSkeleton() : nullptr;
    if (!Skeleton)
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }

    FSocket* Client = ConnectLoopback(*SocketSubsystem, Port);
    TestNotNull(TEXT("Maya client connects"), Client);
    if (!Client)
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    FMtoULinkageReplyReader Reader;
    // The editor ticks the Live Link client every frame; the applied barrier
    // waits for the subject to hold the published group, so the pump ticks it.
    const auto Pump = [&]() { Source->Update(); LiveLinkClient.ForceTick(); };

    const TArray<uint8> Hello = LinkageHelloPacket();
    TestTrue(TEXT("greeting is sent"), SendBytes(*Client, Hello.GetData(), Hello.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("the greeting is answered"), Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump));
    const TArray<uint8> Init = Packet(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\","
             "\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\","
             "\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
        *ReferenceSkeletonBonesJson(*Skeleton)));
    TestTrue(TEXT("init is sent"), SendBytes(*Client, Init.GetData(), Init.Num()));
    TestTrue(TEXT("negotiation reaches ready"), Reader.Next(*Client, TEXT("ready"), Payload, Pump));

    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    FMtoULinkageTestHooks Hooks;
    Hooks.PlannedTargets = 0;
    Hooks.Install();
    MtoUSetLinkageHooks(Hooks.Hooks);

    // ---- refusals that change no host state -------------------------------
    FString Error;
    TestFalse(TEXT("a mode revision that is not newer is refused"),
        MtoURequestLinkageEnter(0, Error));
    TestTrue(TEXT("the refusal names the frozen code"),
        MtoUGetLinkageView().ErrorCode == TEXT("MODE_CONFLICT"));
    TestFalse(TEXT("leaving a mode that is not active is refused"),
        MtoURequestLinkageLeave(TEXT("realtime"), 1, Error));
    TestTrue(TEXT("the leave refusal names the frozen code"),
        MtoUGetLinkageView().ErrorCode == TEXT("LINKAGE_NOT_ACTIVE"));

    // A target whose writers cannot be isolated keeps the previous mode and
    // reports the code the editor named.
    Hooks.bTakeOverSucceeds = false;
    Hooks.TakeOverErrorCode = TEXT("WRITER_NOT_ISOLATABLE");
    TestFalse(TEXT("a non-isolatable writer refuses the transition"),
        MtoURequestLinkageEnter(1, Error));
    TestEqual(TEXT("the editor was asked to take the target over once"),
        Hooks.TakeOverCalls, 1);
    const FMtoULinkageView FailedTakeover = MtoUGetLinkageView();
    TestEqual(TEXT("the failed transition keeps realtime"),
        FailedTakeover.Mode, FString(TEXT("realtime")));
    TestEqual(TEXT("the failed transition reports the editor's code"),
        FailedTakeover.ErrorCode, FString(TEXT("WRITER_NOT_ISOLATABLE")));
    TestTrue(TEXT("Unreal reports the failed transition to Maya"),
        Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
    TSharedPtr<FJsonObject> ModeState;
    if (JsonObjectFromBytes(Payload, ModeState))
    {
        TestEqual(TEXT("the reported statement keeps realtime"),
            ModeState->GetStringField(TEXT("mode")), FString(TEXT("realtime")));
    }
    TestEqual(TEXT("no writer was borrowed"),
        MtoUGetLinkageView().Identity.ModeRevision, 0);

    // ---- Maya's own failed transition ------------------------------------

    // The gate is closed during a transition: a group that answers the
    // previous revision is refused with MODE_CONFLICT and nothing is applied.
    Hooks.bTakeOverSucceeds = true;
    TestTrue(TEXT("linkage entry is accepted"), MtoURequestLinkageEnter(2, Error));
    const FString Pose = PoseTransformsJson(*Skeleton);
    const TArray<uint8> EarlyGroup = Packet(LinkageGroupJson(
        TEXT("seq@1+0"), 1, 1, 1, 2, 1, 1.0, Pose, 0));
    TestTrue(TEXT("a group during the transition is sent"),
        SendBytes(*Client, EarlyGroup.GetData(), EarlyGroup.Num()));
    TestTrue(TEXT("the group during the transition is refused"),
        Reader.Next(*Client, TEXT("error"), Payload, Pump));
    TSharedPtr<FJsonObject> GateError;
    if (JsonObjectFromBytes(Payload, GateError))
    {
        TestEqual(TEXT("the closed gate names the frozen code"),
            GateError->GetStringField(TEXT("code")), FString(TEXT("MODE_CONFLICT")));
    }
    TestFalse(TEXT("the transition stays closed"), MtoUGetLinkageView().bTransitioning == false);
    TestEqual(TEXT("a group that arrives during the transition is counted"),
        MtoUGetLinkageView().RefusedGroupCount, 1);

    // Maya's failed transition keeps the previous mode on both hosts.
    const TArray<uint8> ModeFailed = Packet(
        TEXT("{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":2,\"mode\":\"realtime\","
             "\"control\":\"maya\",\"transition\":\"failed\","
             "\"detail\":\"the capture could not be taken\"}"));
    TestTrue(TEXT("Maya's failed transition is sent"),
        SendBytes(*Client, ModeFailed.GetData(), ModeFailed.Num()));
    TestTrue(TEXT("Unreal reports the failed transition"),
        Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
    const FMtoULinkageView AfterFailed = MtoUGetLinkageView();
    TestEqual(TEXT("a failed transition keeps the previous mode"),
        AfterFailed.Mode, FString(TEXT("realtime")));
    TestEqual(TEXT("the failed transition reports its code"),
        AfterFailed.ErrorCode, FString(TEXT("MODE_CONFLICT")));

    // ---- ending the preview restores every borrowed writer ---------------
    TestTrue(TEXT("entering linkage is accepted again"), MtoURequestLinkageEnter(3, Error));
    const TArray<uint8> ModeReady = Packet(
        TEXT("{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":3,\"mode\":\"linkage\","
             "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"following\"}"));
    TestTrue(TEXT("Maya confirms the transition"),
        SendBytes(*Client, ModeReady.GetData(), ModeReady.Num()));
    PollUntil([&]()
    {
        Source->Update();
        return !MtoUGetLinkageView().bTransitioning;
    });
    FString EndError;
    TestTrue(TEXT("ending the preview is accepted"),
        MtoURequestLinkageLeave(TEXT("end"), 4, EndError));
    // Each restore is per resource and idempotent: the failed transition
    // restored what it had borrowed and ending the preview restored again.
    TestEqual(TEXT("every borrowed writer was restored"), Hooks.RestoreCalls, 2);
    const FMtoULinkageView AfterEnd = MtoUGetLinkageView();
    TestTrue(TEXT("the recovery result reports the restore, not the session detail"),
        AfterEnd.bWritersRestored && AfterEnd.RecoveryResidual.IsEmpty());

    // A group that arrives while another host owns time is refused.
    const TArray<uint8> LateGroup = Packet(LinkageGroupJson(
        TEXT("seq@1+0"), 1, 1, 1, 3, 1, 1.0, Pose, 0));
    TestTrue(TEXT("the late group is sent"),
        SendBytes(*Client, LateGroup.GetData(), LateGroup.Num()));
    TestTrue(TEXT("the late group is refused"), Reader.Next(*Client, TEXT("error"), Payload, Pump));
    if (JsonObjectFromBytes(Payload, GateError))
    {
        TestEqual(TEXT("the refusal names the frozen code"),
            GateError->GetStringField(TEXT("code")), FString(TEXT("LINKAGE_NOT_ACTIVE")));
    }

    // ---- an exit that already happened is idempotent ---------------------
    // Maya's 结束预览 after Unreal already ended the preview is confirmed, not
    // refused: it hands back nothing more and adopts Maya's newer revision.
    const TArray<uint8> LateEnd = Packet(
        TEXT("{\"type\":\"leave_linkage\",\"session_id\":1,\"mode_revision\":5,"
             "\"target\":\"end\",\"detail\":\"\"}"));
    TestTrue(TEXT("a repeated end is sent"), SendBytes(*Client, LateEnd.GetData(), LateEnd.Num()));
    TestTrue(TEXT("a repeated end is confirmed"),
        Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
    TSharedPtr<FJsonObject> EndState;
    if (JsonObjectFromBytes(Payload, EndState))
    {
        TestEqual(TEXT("the confirmation keeps realtime"),
            EndState->GetStringField(TEXT("mode")), FString(TEXT("realtime")));
        TestEqual(TEXT("the confirmation adopts the newer revision"),
            static_cast<int32>(EndState->GetNumberField(TEXT("mode_revision"))), 5);
    }
    TestEqual(TEXT("nothing more was restored"), Hooks.RestoreCalls, 2);

    // ---- a late Maya entry never takes the target over again -------------
    const int32 TakeOversBeforeStale = Hooks.TakeOverCalls;
    const TArray<uint8> StaleEntry = Packet(
        TEXT("{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":3,\"mode\":\"linkage\","
             "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"late\"}"));
    TestTrue(TEXT("a stale entry is sent"), SendBytes(*Client, StaleEntry.GetData(), StaleEntry.Num()));
    TestTrue(TEXT("a stale entry is answered with the current mode"),
        Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
    TSharedPtr<FJsonObject> StaleState;
    if (JsonObjectFromBytes(Payload, StaleState))
    {
        TestEqual(TEXT("the answer keeps realtime so Maya rolls back"),
            StaleState->GetStringField(TEXT("mode")), FString(TEXT("realtime")));
        TestEqual(TEXT("the answer names the current revision"),
            static_cast<int32>(StaleState->GetNumberField(TEXT("mode_revision"))), 5);
    }
    TestEqual(TEXT("the stale entry borrowed no writer"),
        Hooks.TakeOverCalls, TakeOversBeforeStale);

    // ---- a discrete event cancels the target in flight -------------------
    TestTrue(TEXT("linkage entry for the scheduling case is accepted"),
        MtoURequestLinkageEnter(6, Error));
    const TArray<uint8> ScheduleReady = Packet(
        TEXT("{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":6,\"mode\":\"linkage\","
             "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"following\"}"));
    TestTrue(TEXT("Maya confirms the scheduling entry"),
        SendBytes(*Client, ScheduleReady.GetData(), ScheduleReady.Num()));
    Hooks.PlannedTargets = Hooks.SentTargets + 1;
    TestTrue(TEXT("the first target is issued"),
        Reader.Next(*Client, TEXT("camera_time"), Payload, Pump));
    TSharedPtr<FJsonObject> FirstTarget;
    FString FirstEval;
    if (JsonObjectFromBytes(Payload, FirstTarget))
    {
        FirstEval = FirstTarget->GetStringField(TEXT("eval_id"));
    }
    // Ordinary playback only replaces the waiting target: no second issue.
    Hooks.PlannedTargets = Hooks.SentTargets + 1;
    for (int32 Tick = 0; Tick < 20 && Hooks.SentTargets < Hooks.PlannedTargets; ++Tick)
    {
        Pump();
        FPlatformProcess::Sleep(0.02f);
    }
    TestFalse(TEXT("continuous playback keeps the issued target"),
        MtoUGetLinkageView().TargetEvalId != FirstEval);
    // A pause, jump or camera edit cancels it and issues the new target.
    Hooks.bNextDiscontinuous = true;
    Hooks.PlannedTargets = Hooks.SentTargets + 1;
    TestTrue(TEXT("a discrete event issues its target at once"),
        Reader.Next(*Client, TEXT("camera_time"), Payload, Pump));
    TSharedPtr<FJsonObject> JumpTarget;
    if (JsonObjectFromBytes(Payload, JumpTarget))
    {
        TestNotEqual(TEXT("the discrete target replaces the cancelled one"),
            JumpTarget->GetStringField(TEXT("eval_id")), FirstEval);
    }
    // A late answer to the cancelled target is refused and changes nothing.
    const TArray<uint8> CancelledAnswer = Packet(LinkageGroupJson(
        FirstEval, 1, 1, 1, 6, 1, 1.0, Pose, 0));
    TestTrue(TEXT("the cancelled answer is sent"),
        SendBytes(*Client, CancelledAnswer.GetData(), CancelledAnswer.Num()));
    TestTrue(TEXT("the cancelled answer is refused"),
        Reader.Next(*Client, TEXT("error"), Payload, Pump));
    TSharedPtr<FJsonObject> StaleError;
    if (JsonObjectFromBytes(Payload, StaleError))
    {
        TestEqual(TEXT("the refusal names the frozen code"),
            StaleError->GetStringField(TEXT("code")), FString(TEXT("EVAL_STALE")));
    }
    TestTrue(TEXT("the cancelled answer was never applied"),
        MtoUGetLinkageView().AppliedEvalId != FirstEval);
    // An event that names the evaluation already in flight (a pause exactly
    // on it) is not taken for a heartbeat: the work in flight is cancelled
    // and issued again as a new issue.
    const FString InFlightEval = MtoUGetLinkageView().TargetEvalId;
    const int32 InFlightTransport = JumpTarget.IsValid()
        ? static_cast<int32>(JumpTarget->GetNumberField(TEXT("transport_serial")))
        : 0;
    Hooks.bNextDiscontinuous = true;
    Hooks.bNextRepeatsPrevious = true;
    Hooks.PlannedTargets = Hooks.SentTargets + 1;
    TestTrue(TEXT("an event on the target in flight issues it again"),
        Reader.Next(*Client, TEXT("camera_time"), Payload, Pump));
    TSharedPtr<FJsonObject> ReissuedTarget;
    if (JsonObjectFromBytes(Payload, ReissuedTarget))
    {
        TestEqual(TEXT("the event names the evaluation in flight"),
            ReissuedTarget->GetStringField(TEXT("eval_id")), InFlightEval);
        TestTrue(TEXT("the evaluation is issued as new work"),
            static_cast<int32>(ReissuedTarget->GetNumberField(TEXT("transport_serial")))
                > InFlightTransport);
    }

    // ---- a closed sequence ends linkage on both hosts --------------------
    const int32 RestoresBeforeLoss = Hooks.RestoreCalls;
    Hooks.bTakeoverValid = false;
    TestTrue(TEXT("losing the takeover is reported to Maya"),
        Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
    TSharedPtr<FJsonObject> LostState;
    if (JsonObjectFromBytes(Payload, LostState))
    {
        TestEqual(TEXT("Maya hears that linkage ended"),
            LostState->GetStringField(TEXT("mode")), FString(TEXT("realtime")));
        TestEqual(TEXT("the exit is a newer revision Maya follows"),
            static_cast<int32>(LostState->GetNumberField(TEXT("mode_revision"))), 7);
        TestTrue(TEXT("the statement names what went away"),
            LostState->GetStringField(TEXT("detail")).Contains(TEXT("closed")));
    }
    const FMtoULinkageView LostView = MtoUGetLinkageView();
    TestEqual(TEXT("Unreal returns to realtime"), LostView.Mode, FString(TEXT("realtime")));
    TestEqual(TEXT("the loss names the frozen code"),
        LostView.ErrorCode, FString(TEXT("TARGET_UNKNOWN")));
    TestFalse(TEXT("no writer stays borrowed"), LostView.bTakeoverHeld);
    TestEqual(TEXT("the borrowed writers were restored once"),
        Hooks.RestoreCalls, RestoresBeforeLoss + 1);
    // The writer handed back after a failed exit keeps the display.
    if (USkeletalMeshComponent* Display = Actor->GetSkeletalMeshComponent())
    {
        Display->SetAnimationMode(EAnimationMode::AnimationSingleNode);
        for (int32 Update = 0; Update < 3; ++Update)
        {
            Source->Update();
        }
        TestEqual(TEXT("after a failed exit the restored writer keeps the display"),
            static_cast<int32>(Display->GetAnimationMode()),
            static_cast<int32>(EAnimationMode::AnimationSingleNode));
    }
    TestTrue(TEXT("the stale synchronisation is dropped"),
        LostView.AppliedEvalId.IsEmpty() && !LostView.bConverged);

    MtoUSetLinkageHooks(FMtoULinkageHooks());
    MtoUSetActiveSource(PreviousSource);
    MtoUClearLinkageTarget(*Actor);
    DestroySocket(*SocketSubsystem, Client);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);

    // ---- every gate a staged group is refused at -------------------------
    CheckGroupRefusalGates(*this);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULinkageReentryAfterBothExitsTest,
    "MtoULiveLink.Linkage.ReentryAfterBothExits",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageReentryAfterBothExitsTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUCorpusGroupHarness Harness;
    if (!Harness.Begin(*this, TEXT("reentry"), 1, 1, {TEXT("character")}, TEXT("first")))
    {
        return false;
    }
    FMtoULinkageSession& Session = Harness.Session;
    FString Error;
    FString Code;
    TestTrue(TEXT("Unreal ends linkage"), Session.RequestLeave(TEXT("end"), 2, Error, Code));
    Session.NoteLeaveLinkage({1, 2, TEXT("end"), FString()}, 0.0);
    TestEqual(TEXT("Unreal's exit and Maya's exit both produce a reply"), Harness.Replies.Num(), 2);
    for (const TSharedPtr<FJsonObject>& Reply : Harness.Replies)
    {
        TestEqual(TEXT("both replies report realtime"), Reply->GetStringField(TEXT("mode")),
            FString(TEXT("realtime")));
        TestEqual(TEXT("both exits use the same revision"),
            static_cast<int32>(Reply->GetNumberField(TEXT("mode_revision"))), 2);
    }

    bool bAllowEntry = false;
    Session.EntryGuard = [&bAllowEntry](FString& OutCode, FString& OutError)
    {
        OutCode = TEXT("PAIRING_REQUIRED");
        OutError = TEXT("Pair the target before entering linkage.");
        return bAllowEntry;
    };
    const FMtoUModeMessage Enter{1, 3, TEXT("linkage"), TEXT("unreal"), TEXT("ready"), FString()};
    const FMtoUModeMessage Cancel{1, 3, TEXT("realtime"), TEXT("maya"), TEXT("failed"), TEXT("expired")};
    Session.NoteMode(Enter, 0.0);
    TestEqual(TEXT("a refused entry also uses the earlier revision"),
        Session.GetView().Identity.ModeRevision, 2);
    const int32 RepliesBeforeCancel = Harness.Replies.Num();
    Session.NoteMode(Cancel, 0.0);
    TestEqual(TEXT("expiring a refused entry sends no spurious conflict"),
        Harness.Replies.Num(), RepliesBeforeCancel);
    TestEqual(TEXT("the actual refusal remains visible"), Session.GetView().ErrorCode,
        FString(TEXT("PAIRING_REQUIRED")));
    TestEqual(TEXT("the earlier exit already restored the original writers"), Harness.Hooks.RestoreCalls, 1);

    bAllowEntry = true;
    Session.NoteMode(Enter, 0.0);
    TestTrue(TEXT("the rejected revision can be legitimately used later"), Session.GetView().bTakeoverHeld);
    Session.NoteMode(Cancel, 0.0);
    TestFalse(TEXT("a timeout now restores the accepted entry"), Session.GetView().bTakeoverHeld);
    TestEqual(TEXT("the late entry's writers were restored"), Harness.Hooks.RestoreCalls, 2);

    bAllowEntry = false;
    Session.NoteMode({1, 4, TEXT("linkage"), TEXT("unreal"), TEXT("ready"), FString()}, 0.0);
    const FMtoUModeMessage CancelAnother{1, 4, TEXT("realtime"), TEXT("maya"), TEXT("failed"), TEXT("expired")};
    Session.NoteMode(CancelAnother, 0.0);
    bAllowEntry = true;
    TestTrue(TEXT("the editor can retry after Maya's refused entry"),
        Session.RequestEnter(Session.GetView().Identity.ModeRevision + 1, Error, Code));
    TestEqual(TEXT("the editor starts beyond the rejected revision"), Session.GetView().Identity.ModeRevision, 5);
    Session.NoteMode(CancelAnother, 0.0);
    TestTrue(TEXT("a delayed cancellation cannot undo the editor retry"), Session.GetView().bTransitioning);
    Session.NoteMode({1, 5, TEXT("linkage"), TEXT("unreal"), TEXT("ready"), FString()}, 0.0);
    TestFalse(TEXT("Maya can confirm the new editor entry"), Session.GetView().bTransitioning);
    TestTrue(TEXT("the confirmed editor retry keeps its takeover"), Session.GetView().bTakeoverHeld);

    Session.BeginSession(2);
    TestTrue(TEXT("another editor entry can start in the new session"), Session.RequestEnter(3, Error, Code));
    TestEqual(TEXT("the new session has no earlier rejected revision"), Session.GetView().Identity.ModeRevision, 3);
    Session.NoteMode({2, 4, TEXT("realtime"), TEXT("maya"), TEXT("failed"), TEXT("expired")}, 0.0);
    TestTrue(TEXT("an unknown timeout leaves the new transition waiting"), Session.GetView().bTransitioning);
    TestEqual(TEXT("the unknown revision is still reported"), Session.GetView().ErrorCode,
        FString(TEXT("MODE_CONFLICT")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULinkageCacheEntryGuardTest,
    "MtoULiveLink.Linkage.CacheEntryGuard",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageCacheEntryGuardTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        AddError(TEXT("Live Link client feature is unavailable."));
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World || !GEngine)
    {
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = AddBoundActor(*World);
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor)
    {
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    Actor->PostRegisterAllComponents();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("the actor is paired with the Maya object"), PairLinkageTarget(Actor));

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));
    const USkeletalMesh* Mesh = Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset();
    const FReferenceSkeleton* Skeleton = Mesh ? &Mesh->GetRefSkeleton() : nullptr;
    FSocket* Client = Skeleton ? ConnectLoopback(*SocketSubsystem, Port) : nullptr;
    TestNotNull(TEXT("Maya client connects"), Client);
    if (!Client)
    {
        MtoUClearLinkageTarget(*Actor);
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    FMtoULinkageReplyReader Reader;
    const auto Pump = [&]() { Source->Update(); LiveLinkClient.ForceTick(); };
    const auto Send = [&](const FString& Text)
    {
        const TArray<uint8> Bytes = Packet(Text);
        return SendBytes(*Client, Bytes.GetData(), Bytes.Num());
    };

    const TArray<uint8> Hello = LinkageHelloPacket();
    TestTrue(TEXT("greeting is sent"), SendBytes(*Client, Hello.GetData(), Hello.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("the greeting is answered"), Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump));
    TestTrue(TEXT("init is sent"), Send(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\","
             "\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\","
             "\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
        *ReferenceSkeletonBonesJson(*Skeleton))));
    TestTrue(TEXT("negotiation reaches ready"), Reader.Next(*Client, TEXT("ready"), Payload, Pump));

    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    FMtoULinkageTestHooks Hooks;
    Hooks.Install();
    MtoUSetLinkageHooks(Hooks.Hooks);
    TestTrue(TEXT("Maya drives time once the set is ready"),
        MtoUGetTimeControlView().Authority == EMtoUTimeAuthority::Maya);

    // ---- cache_enter received before the next game-thread update ----------
    TestTrue(TEXT("Maya enters Cached Playback"), Send(TEXT("{\"type\":\"cache_enter\"}")));
    TestTrue(TEXT("the worker queues cache_enter without a game-thread update"), PollUntil([&]()
    {
        return Source->GetPendingCacheCommandCount() == 1;
    }));
    TestTrue(TEXT("the queued entry has not yet changed the cache state"),
        Source->GetCacheSessionState() == EMtoUCacheState::Idle);
    FString Error;
    TestFalse(TEXT("an editor entry refuses a cache_enter waiting for the game thread"),
        MtoURequestLinkageEnter(1, Error));
    TestEqual(TEXT("the pending cache entry refusal names the contract code"),
        MtoUGetLinkageView().ErrorCode, FString(TEXT("CACHE_NOT_CLEARED")));
    TestEqual(TEXT("a pending cache entry borrows no writer"), Hooks.TakeOverCalls, 0);
    TestFalse(TEXT("the pending cache entry leaves the takeover unheld"),
        MtoUGetTimeControlView().bTakeoverHeld);

    // ---- Cached Playback holds the connection ----------------------------
    TestTrue(TEXT("the cache holds the connection"), PollUntil([&]()
    {
        Pump();
        return Source->GetCacheSessionState() == EMtoUCacheState::Entered;
    }));
    TestTrue(TEXT("the time-control view names the cache"),
        MtoUGetTimeControlView().Authority == EMtoUTimeAuthority::Cache);

    TestFalse(TEXT("the update never leaves cache and linkage active together"),
        MtoUGetLinkageView().Mode == TEXT("linkage"));
    TestFalse(TEXT("an editor entry is refused while the cache holds the connection"),
        MtoURequestLinkageEnter(1, Error));
    TestEqual(TEXT("the editor refusal names the contract code"),
        MtoUGetLinkageView().ErrorCode, FString(TEXT("CACHE_NOT_CLEARED")));
    TestEqual(TEXT("no writer was taken over for the editor entry"), Hooks.TakeOverCalls, 0);
    TestTrue(TEXT("the refused editor entry leaves the cache as it was"),
        Source->GetCacheSessionState() == EMtoUCacheState::Entered);

    TestTrue(TEXT("Maya's entry is sent"), Send(TEXT(
        "{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":1,\"mode\":\"linkage\","
        "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"\"}")));
    TestTrue(TEXT("Maya hears the refusal at once"),
        Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
    TSharedPtr<FJsonObject> Refusal;
    if (JsonObjectFromBytes(Payload, Refusal))
    {
        TestEqual(TEXT("the refusal keeps realtime"),
            Refusal->GetStringField(TEXT("mode")), FString(TEXT("realtime")));
    }
    TestEqual(TEXT("Maya's refused entry names the contract code"),
        MtoUGetLinkageView().ErrorCode, FString(TEXT("CACHE_NOT_CLEARED")));
    TestEqual(TEXT("no writer was taken over for Maya's entry"), Hooks.TakeOverCalls, 0);
    TestTrue(TEXT("the refused Maya entry leaves the cache as it was"),
        Source->GetCacheSessionState() == EMtoUCacheState::Entered);

    // ---- an upload in flight ------------------------------------------------
    // The first of two frames has arrived and Unreal is receiving: an entry is
    // refused before any writer is borrowed and the same upload still ends Ready.
    FString Transforms;
    for (int32 Index = 0; Index < Skeleton->GetNum(); ++Index)
    {
        Transforms += Index > 0 ? TEXT(",[0,0,0,0,0,0,1,1,1,1]") : TEXT("[0,0,0,0,0,0,1,1,1,1]");
    }
    const FString UploadFrame = FString::Printf(
        TEXT("{\"type\":\"cache_frame\",\"index\":@I@,\"transforms\":[%s],\"curves\":[]}"), *Transforms);
    const FString FirstFrame = UploadFrame.Replace(TEXT("@I@"), TEXT("0"));
    const FString SecondFrame = UploadFrame.Replace(TEXT("@I@"), TEXT("1"));
    const int32 UploadBytes = Packet(FirstFrame).Num() + Packet(SecondFrame).Num();
    TestTrue(TEXT("the upload begins with its first frame"), Send(FString::Printf(
        TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30,\"start_frame\":1,"
             "\"end_frame\":2,\"frame_count\":2,\"payload_size\":%d}"), UploadBytes)) && Send(FirstFrame));
    TestTrue(TEXT("Unreal is receiving the upload"), PollUntil([&]()
    {
        Pump();
        return Source->GetCacheSessionState() == EMtoUCacheState::Receiving;
    }));
    TestFalse(TEXT("an editor entry is refused while the upload is in flight"),
        MtoURequestLinkageEnter(1, Error));
    TestEqual(TEXT("the refusal during the upload names the contract code"),
        MtoUGetLinkageView().ErrorCode, FString(TEXT("CACHE_NOT_CLEARED")));
    TestEqual(TEXT("no writer was taken over during the upload"), Hooks.TakeOverCalls, 0);
    TestTrue(TEXT("the refused entry leaves the upload receiving"),
        Source->GetCacheSessionState() == EMtoUCacheState::Receiving);
    TestTrue(TEXT("the rest of the upload is sent"), Send(SecondFrame) && Send(TEXT("{\"type\":\"cache_end\"}")));
    TestTrue(TEXT("the upload that saw the refused entry still ends Ready"),
        Reader.Next(*Client, TEXT("cache_ready"), Payload, Pump));
    TSharedPtr<FJsonObject> Ready;
    if (JsonObjectFromBytes(Payload, Ready))
    {
        TestEqual(TEXT("Ready names the upload"), static_cast<int32>(Ready->GetNumberField(TEXT("upload_id"))), 1);
        TestEqual(TEXT("Ready holds every frame"), static_cast<int32>(Ready->GetNumberField(TEXT("frame_count"))), 2);
    }
    TestTrue(TEXT("the cache is Ready"), Source->GetCacheSessionState() == EMtoUCacheState::Ready);

    // ---- an editor entry applies a clear that is still waiting ------------
    TestTrue(TEXT("Maya clears the cache"),
        Send(TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}")));
    TestTrue(TEXT("the clear waits for the game thread"), PollUntil([&]()
    {
        return Source->GetPendingCacheCommandCount() == 1;
    }));
    TestTrue(TEXT("the editor entry after the queued clear succeeds"),
        MtoURequestLinkageEnter(2, Error));
    TestTrue(TEXT("the entry applies the clear before borrowing writers"),
        Source->GetCacheSessionState() == EMtoUCacheState::Idle);
    TestTrue(TEXT("the editor entry gives time to the sequence"),
        MtoUGetTimeControlView().Authority == EMtoUTimeAuthority::Sequence);
    TestEqual(TEXT("the editor borrows the writers once"), Hooks.TakeOverCalls, 1);

    // The worker still sees its pre-Update realtime mirror. Cache intake in
    // this reverse scheduling window must not acquire ownership at Update.
    TestTrue(TEXT("cache_enter is sent after the editor takeover, before Update"),
        Send(TEXT("{\"type\":\"cache_enter\"}")));
    TestTrue(TEXT("the worker queues the competing cache entry"), PollUntil([&]()
    {
        return Source->GetPendingCacheCommandCount() == 1;
    }));
    TestTrue(TEXT("Unreal confirms the queued clear"),
        Reader.Next(*Client, TEXT("cache_cleared"), Payload, Pump));
    TSharedPtr<FJsonObject> Cleared;
    if (JsonObjectFromBytes(Payload, Cleared))
    {
        TestEqual(TEXT("the clear acknowledgement keeps its identity"),
            static_cast<int32>(Cleared->GetNumberField(TEXT("clear_id"))), 1);
    }
    TestTrue(TEXT("the competing cache entry is refused without closing the connection"),
        Reader.Next(*Client, TEXT("error"), Payload, Pump));
    TSharedPtr<FJsonObject> Conflict;
    if (JsonObjectFromBytes(Payload, Conflict))
    {
        TestEqual(TEXT("the competing cache entry names the mode conflict"),
            Conflict->GetStringField(TEXT("code")), FString(TEXT("MODE_CONFLICT")));
    }
    TestTrue(TEXT("the rejected cache entry leaves the cache idle"),
        Source->GetCacheSessionState() == EMtoUCacheState::Idle);
    TestTrue(TEXT("the sequence remains the only time authority"),
        MtoUGetTimeControlView().Authority == EMtoUTimeAuthority::Sequence);
    TestTrue(TEXT("the cache refusal preserves the takeover"),
        MtoUGetTimeControlView().bTakeoverHeld);

    // ---- return to realtime and retain Maya's clear-then-enter path -------
    TestTrue(TEXT("Maya returns to realtime"), Send(TEXT(
        "{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":3,\"mode\":\"realtime\","
        "\"control\":\"maya\",\"transition\":\"ready\",\"detail\":\"\"}")));
    TestTrue(TEXT("realtime releases the time authority"), PollUntil([&]()
    {
        Pump();
        return MtoUGetTimeControlView().Authority == EMtoUTimeAuthority::Maya;
    }));
    TestTrue(TEXT("Maya can still enter Cached Playback after the refusal"),
        Send(TEXT("{\"type\":\"cache_enter\"}")));
    TestTrue(TEXT("the same connection accepts cache ownership again"), PollUntil([&]()
    {
        Pump();
        return Source->GetCacheSessionState() == EMtoUCacheState::Entered;
    }));
    TestTrue(TEXT("the clear and the entry are sent back to back"), Send(TEXT(
        "{\"type\":\"cache_clear\",\"clear_id\":2}")) && Send(TEXT(
        "{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":4,\"mode\":\"linkage\","
        "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"\"}")));
    TestTrue(TEXT("Unreal confirms the clear"), Reader.Next(*Client, TEXT("cache_cleared"), Payload, Pump));
    TestTrue(TEXT("the entry after the clear is taken over"), PollUntil([&]()
    {
        Pump();
        return MtoUGetTimeControlView().Authority == EMtoUTimeAuthority::Sequence;
    }));
    TestEqual(TEXT("the writers were taken over once per accepted entry"), Hooks.TakeOverCalls, 2);
    TestTrue(TEXT("the cache is idle"), Source->GetCacheSessionState() == EMtoUCacheState::Idle);
    TestTrue(TEXT("the time-control view reports the held takeover"),
        MtoUGetTimeControlView().bTakeoverHeld);

    // ---- one intake batch must preserve leave -> cache order --------------
    TestTrue(TEXT("the preceding preview ends"), MtoURequestLinkageLeave(TEXT("end"), 5, Error));
    Pump();
    struct FLeaveCacheCase
    {
        const TCHAR* Target;
        bool bStale;
        bool bOtherSession;
        bool bCacheFirst;
    };
    const FLeaveCacheCase Cases[] = {
        {TEXT("realtime"), false, false, false},
        {TEXT("end"), false, false, false},
        {TEXT("realtime"), true, false, false},
        {TEXT("realtime"), false, true, false},
        {TEXT("realtime"), false, false, true},
    };
    int32 Revision = 6;
    int32 ClearId = 3;
    for (const FLeaveCacheCase& Case : Cases)
    {
        const bool bValidLeave = !Case.bStale && !Case.bOtherSession;
        const bool bCacheAccepted = bValidLeave && !Case.bCacheFirst;
        TestTrue(TEXT("the editor enters between Updates"), MtoURequestLinkageEnter(Revision, Error));
        const auto NoPump = []() {};
        TestTrue(TEXT("Maya receives an entry statement without Update"),
            Reader.Next(*Client, TEXT("mode_state"), Payload, NoPump));
        const int32 RepliesBefore = Reader.OtherPayloads.Num();
        const uint64 ReceivedBefore = Source->GetReceivedTimeControlOrder();
        TestTrue(TEXT("Maya confirms entry"), Send(FString::Printf(TEXT(
            "{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":%d,\"mode\":\"linkage\","
            "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"\"}"), Revision)));
        if (Case.bCacheFirst)
        {
            TestTrue(TEXT("cache entry precedes the exit"), Send(TEXT("{\"type\":\"cache_enter\"}")));
        }
        TestTrue(TEXT("Maya sends its exit"), Send(FString::Printf(TEXT(
            "{\"type\":\"leave_linkage\",\"session_id\":%d,\"mode_revision\":%d,\"target\":\"%s\",\"detail\":\"\"}"),
            Case.bOtherSession ? 999 : 1, Case.bStale ? Revision : Revision + 1, Case.Target)));
        if (!Case.bCacheFirst)
        {
            TestTrue(TEXT("cache entry follows the exit"), Send(TEXT("{\"type\":\"cache_enter\"}")));
        }
        TestTrue(TEXT("the whole batch reaches intake before Update"), PollUntil([&]()
        {
            return Source->GetQueuedControlMessageCount() == 2 && Source->GetPendingCacheCommandCount() == 1
                && Source->GetReceivedTimeControlOrder() == ReceivedBefore + 3;
        }));
        Pump();
        TestTrue(TEXT("only a valid earlier exit lets the cache enter"), Source->GetCacheSessionState()
            == (bCacheAccepted ? EMtoUCacheState::Entered : EMtoUCacheState::Idle));
        TestTrue(TEXT("the time authority follows the received order"), MtoUGetTimeControlView().Authority
            == (bCacheAccepted ? EMtoUTimeAuthority::Cache
                : bValidLeave ? EMtoUTimeAuthority::Maya : EMtoUTimeAuthority::Sequence));
        TestEqual(TEXT("invalid exits keep linkage active"),
            MtoUGetLinkageView().Mode, FString(bValidLeave ? TEXT("realtime") : TEXT("linkage")));
        if (!bCacheAccepted)
        {
            TestTrue(TEXT("a competing cache request is reported"), Reader.Next(*Client, TEXT("error"), Payload, Pump));
        }
        if (MtoUGetTimeControlView().bTakeoverHeld)
        {
            TestTrue(TEXT("each case returns its remaining writers"),
                MtoURequestLinkageLeave(TEXT("end"), Revision + 2, Error));
        }
        TestFalse(TEXT("each case leaves no writer borrowed"), MtoUGetTimeControlView().bTakeoverHeld);
        Pump();
        TestTrue(TEXT("the connection can still clear its cache"), Send(FString::Printf(
            TEXT("{\"type\":\"cache_clear\",\"clear_id\":%d}"), ClearId++)));
        TestTrue(TEXT("the clear reply forms an ordered reply barrier"),
            Reader.Next(*Client, TEXT("cache_cleared"), Payload, Pump));
        if (bCacheAccepted)
        {
            for (int32 Index = RepliesBefore; Index < Reader.OtherPayloads.Num(); ++Index)
            {
                TSharedPtr<FJsonObject> Reply;
                if (JsonObjectFromBytes(Reader.OtherPayloads[Index], Reply))
                {
                    TestFalse(TEXT("valid leave then cache is never refused"),
                        Reply->GetStringField(TEXT("type")) == TEXT("error"));
                }
            }
        }
        TestTrue(TEXT("clearing leaves the cache idle"), Source->GetCacheSessionState() == EMtoUCacheState::Idle);
        Revision += 3;
    }

    // Editor validation must follow queued peer transitions, without a guard
    // recursively entering a second takeover or forgetting consumed leaves.
    const int32 TakesBefore = Hooks.TakeOverCalls;
    const uint64 BeforePeerEntry = Source->GetReceivedTimeControlOrder();
    TestTrue(TEXT("Maya queues entry before the editor click"), Send(FString::Printf(TEXT(
        "{\"type\":\"mode\",\"session_id\":1,\"mode_revision\":%d,\"mode\":\"linkage\","
        "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"\"}"), Revision)));
    TestTrue(TEXT("the peer entry is completely received"), PollUntil([&]()
    {
        return Source->GetReceivedTimeControlOrder() == BeforePeerEntry + 1;
    }));
    TestFalse(TEXT("editor revalidates after the queued peer entry"), MtoURequestLinkageEnter(Revision, Error));
    TestEqual(TEXT("only the peer entry borrowed writers"), Hooks.TakeOverCalls, TakesBefore + 1);
    const uint64 BeforePeerExit = Source->GetReceivedTimeControlOrder();
    TestTrue(TEXT("Maya queues exit followed by cache"), Send(FString::Printf(TEXT(
        "{\"type\":\"leave_linkage\",\"session_id\":1,\"mode_revision\":%d,\"target\":\"realtime\",\"detail\":\"\"}"),
        Revision + 1)) && Send(TEXT("{\"type\":\"cache_enter\"}")));
    TestTrue(TEXT("the peer exit and cache are completely received"), PollUntil([&]()
    {
        return Source->GetReceivedTimeControlOrder() == BeforePeerExit + 2;
    }));
    TestFalse(TEXT("the editor observes the cache acquired after exit"), MtoURequestLinkageEnter(Revision + 2, Error));
    TestEqual(TEXT("the editor refusal still names cache ownership"),
        MtoUGetLinkageView().ErrorCode, FString(TEXT("CACHE_NOT_CLEARED")));
    TestEqual(TEXT("the consumed leave waits for the mirror update"), Source->GetPendingLeaveCount(), 1);
    Pump();
    TestEqual(TEXT("Update accounts for the leave consumed by editor entry"), Source->GetPendingLeaveCount(), 0);
    TestTrue(TEXT("ending the preview returns the retained writer"), MtoURequestLinkageLeave(TEXT("end"), Revision + 3, Error));

    MtoUSetLinkageHooks(FMtoULinkageHooks());
    MtoUSetActiveSource(PreviousSource);
    MtoUClearLinkageTarget(*Actor);
    DestroySocket(*SocketSubsystem, Client);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUUndefinedTypeSocketTest,
    "MtoULiveLink.Protocol.UndefinedTypeDisconnects",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUUndefinedTypeSocketTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    IModularFeatures& Features = IModularFeatures::Get();
    if (!SocketSubsystem || !Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        AddError(TEXT("The socket subsystem or the Live Link client is unavailable."));
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);
    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    if (!Reservation)
    {
        AddError(TEXT("A test port cannot be reserved."));
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    if (!World || !GEngine)
    {
        AddError(TEXT("An editor world cannot be created."));
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Hero = AddBoundActor(*World);
    AMtoULiveLinkActor* Prop = AddBoundActor(*World);
    if (!Hero || !Prop)
    {
        AddError(TEXT("The two Binding actors cannot be created."));
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    Hero->PostRegisterAllComponents();
    Prop->PostRegisterAllComponents();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("the primary actor is paired"), PairLinkageTarget(Hero, TEXT("character")));
    TestTrue(TEXT("the second actor is paired"), PairLinkageTarget(Prop, TEXT("secondary")));

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    FMtoULinkageTestHooks Hooks;
    Hooks.Install();
    MtoUSetLinkageHooks(Hooks.Hooks);

    const USkeletalMesh* Mesh = Hero->GetSkeletalMeshComponent()->GetSkeletalMeshAsset();
    const FString Bones = Mesh ? ReferenceSkeletonBonesJson(Mesh->GetRefSkeleton()) : FString();
    TestFalse(TEXT("the test mesh has bones"), Bones.IsEmpty());
    const auto Pump = [&]() { Source->Update(); LiveLinkClient.ForceTick(); };
    const auto WaitListening = [&]()
    {
        return PollUntil([&]()
        {
            Pump();
            return Source->GetSourceStatus().ToString().StartsWith(TEXT("Listening on"));
        }, 5.0);
    };
    const auto InitPacket = [&](const TCHAR* ObjectId, const TCHAR* SetObjects)
    {
        return Packet(FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"%s\","
                 "\"set_revision\":1,\"space_revision\":1,\"set_objects\":%s,\"workflow\":\"animation\","
                 "\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
            ObjectId, SetObjects, *Bones));
    };

    struct FRetired
    {
        const TCHAR* Type;
        const TCHAR* Json;
    };
    const FRetired Retired[] = {
        {TEXT("cache_play"), TEXT("{\"type\":\"cache_play\",\"play_id\":1}")},
        {TEXT("cache_stop"), TEXT("{\"type\":\"cache_stop\"}")},
        {TEXT("reference_query"), TEXT("{\"type\":\"reference_query\",\"session_id\":1,"
             "\"transfer_id\":\"transfer-1\",\"scope\":{\"level\":\"/Game/Maps/Level\"}}")},
        {TEXT("warp"), TEXT("{\"type\":\"warp\"}")},
    };

    enum class EState : uint8 { Realtime, Linkage, TwoObjects };
    const auto Run = [&](EState State, const FRetired& Message, const TCHAR* Label)
    {
        const bool bTwo = State == EState::TwoObjects;
        FSocket* Client = ConnectLoopback(*SocketSubsystem, Port);
        TestNotNull(*FString::Printf(TEXT("%s: Maya connects"), Label), Client);
        if (!Client)
        {
            return;
        }
        FMtoULinkageReplyReader Reader;
        TArray<uint8> Bytes = LinkageHelloPacket();
        Bytes.Append(InitPacket(TEXT("character"),
            bTwo ? TEXT("[\"character\",\"secondary\"]") : TEXT("[\"character\"]")));
        if (bTwo)
        {
            Bytes.Append(InitPacket(TEXT("secondary"), TEXT("[\"character\",\"secondary\"]")));
        }
        SendBytes(*Client, Bytes.GetData(), Bytes.Num());
        TArray<uint8> Payload;
        TSharedPtr<FJsonObject> Ack;
        int32 SessionId = 0;
        if (Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump) && JsonObjectFromBytes(Payload, Ack))
        {
            SessionId = static_cast<int32>(Ack->GetNumberField(TEXT("session_id")));
        }
        TestTrue(*FString::Printf(TEXT("%s: the greeting is answered"), Label), SessionId > 0);
        for (int32 Index = 0; Index < (bTwo ? 2 : 1); ++Index)
        {
            TestTrue(*FString::Printf(TEXT("%s: object %d is ready"), Label, Index),
                Reader.Next(*Client, TEXT("ready"), Payload, Pump));
        }
        const auto Send = [&](const FString& Text)
        {
            const TArray<uint8> Framed = Packet(Text);
            return SendBytes(*Client, Framed.GetData(), Framed.Num());
        };
        const auto ReadError = [&](TSharedPtr<FJsonObject>& OutError)
        {
            return Reader.Next(*Client, TEXT("error"), Payload, Pump)
                && JsonObjectFromBytes(Payload, OutError);
        };
        if (State == EState::Linkage)
        {
            FString EnterError;
            TestTrue(*FString::Printf(TEXT("%s: linkage entry is accepted"), Label),
                MtoURequestLinkageEnter(1, EnterError));
            TestTrue(*FString::Printf(TEXT("%s: Maya confirms the entry"), Label), Send(FString::Printf(
                TEXT("{\"type\":\"mode\",\"session_id\":%d,\"mode_revision\":1,\"mode\":\"linkage\","
                     "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"following\"}"),
                SessionId)));
            TestTrue(*FString::Printf(TEXT("%s: the pose gate opens"), Label), PollUntil([&]()
            {
                Pump();
                return MtoUGetLinkageView().Mode == TEXT("linkage")
                    && !MtoUGetLinkageView().bTransitioning;
            }, 5.0));
        }
        if (State != EState::Realtime)
        {
            // The defined cache type is still answered by its mode or set
            // rule without closing the connection.
            TestTrue(*FString::Printf(TEXT("%s: a defined cache type is sent"), Label),
                Send(TEXT("{\"type\":\"cache_enter\"}")));
            TSharedPtr<FJsonObject> Refusal;
            TestTrue(*FString::Printf(TEXT("%s: a defined cache type is answered"), Label),
                ReadError(Refusal));
            if (Refusal.IsValid())
            {
                TestEqual(*FString::Printf(TEXT("%s: it keeps its own code"), Label),
                    Refusal->GetStringField(TEXT("code")),
                    FString(bTwo ? TEXT("OBJECT_SET_UNSUPPORTED") : TEXT("MODE_CONFLICT")));
            }
            TestTrue(*FString::Printf(TEXT("%s: it keeps the connection"), Label),
                Client->GetConnectionState() == SCS_Connected);
        }
        TestTrue(*FString::Printf(TEXT("%s: the %s message is sent"), Label, Message.Type),
            Send(Message.Json));
        TSharedPtr<FJsonObject> Error;
        TestTrue(*FString::Printf(TEXT("%s: %s is answered"), Label, Message.Type), ReadError(Error));
        if (Error.IsValid())
        {
            TestEqual(*FString::Printf(TEXT("%s: %s is an invalid message"), Label, Message.Type),
                Error->GetStringField(TEXT("code")), FString(TEXT("INVALID_MESSAGE")));
            TestEqual(*FString::Printf(TEXT("%s: %s is a failure"), Label, Message.Type),
                Error->GetStringField(TEXT("kind")), FString(TEXT("failure")));
            TestTrue(*FString::Printf(TEXT("%s: %s is named as undefined"), Label, Message.Type),
                Error->GetStringField(TEXT("message")).Contains(Message.Type)
                && Error->GetStringField(TEXT("message")).Contains(TEXT("not defined")));
        }
        TestTrue(*FString::Printf(TEXT("%s: %s closes the connection"), Label, Message.Type),
            PollUntil([&]()
            {
                Pump();
                uint8 Buffer[256];
                int32 Read = 0;
                return !Client->Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read);
            }, 5.0));
        DestroySocket(*SocketSubsystem, Client);
        TestTrue(*FString::Printf(TEXT("%s: the listener survives"), Label), WaitListening());
    };
    for (const FRetired& Message : Retired)
    {
        Run(EState::Realtime, Message, TEXT("realtime"));
        Run(EState::Linkage, Message, TEXT("during linkage"));
        Run(EState::TwoObjects, Message, TEXT("two-object set"));
    }

    MtoUSetLinkageHooks(FMtoULinkageHooks());
    MtoUSetActiveSource(PreviousSource);
    MtoUClearLinkageTarget(*Hero);
    MtoUClearLinkageTarget(*Prop);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULinkageMayaLeaveFramesTest,
    "MtoULiveLink.Linkage.MayaLeaveFrames",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageMayaLeaveFramesTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        AddError(TEXT("Live Link client feature is unavailable."));
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World || !GEngine)
    {
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor)
    {
        return false;
    }
    Actor->PostRegisterAllComponents();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("the actor is paired with the Maya object"), PairLinkageTarget(Actor));

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const USkeletalMesh* Mesh = Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset();
    const FReferenceSkeleton* Skeleton = Mesh ? &Mesh->GetRefSkeleton() : nullptr;
    FSocket* Client = nullptr;
    FMtoULinkageReplyReader Reader;
    TArray<uint8> Payload;
    int32 SessionId = 0;
    const auto Pump = [&]() { Source->Update(); LiveLinkClient.ForceTick(); };
    // The game thread is not pumped while the worker reads a burst: this is
    // the editor tick that has not processed Maya's exit yet.
    const auto Hold = []() {};
    // Greets and negotiates one connection; the same source numbers each
    // accepted connection as a new session.
    const auto Connect = [&](int32 ExpectedSession)
    {
        Reader = FMtoULinkageReplyReader();
        Client = Skeleton ? ConnectLoopback(*SocketSubsystem, Port) : nullptr;
        TestNotNull(TEXT("Maya client connects"), Client);
        if (!Client)
        {
            return false;
        }
        const TArray<uint8> Hello = LinkageHelloPacket();
        TestTrue(TEXT("greeting is sent"), SendBytes(*Client, Hello.GetData(), Hello.Num()));
        TestTrue(TEXT("the greeting is answered"), Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump));
        TSharedPtr<FJsonObject> Ack;
        if (JsonObjectFromBytes(Payload, Ack))
        {
            TestEqual(TEXT("the connection is a new session"),
                static_cast<int32>(Ack->GetNumberField(TEXT("session_id"))), ExpectedSession);
        }
        const TArray<uint8> Init = Packet(FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\","
                 "\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\","
                 "\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
            *ReferenceSkeletonBonesJson(*Skeleton)));
        TestTrue(TEXT("init is sent"), SendBytes(*Client, Init.GetData(), Init.Num()));
        TestTrue(TEXT("negotiation reaches ready"), Reader.Next(*Client, TEXT("ready"), Payload, Pump));
        SessionId = ExpectedSession;
        return true;
    };
    if (!Connect(1))
    {
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }

    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    FMtoULinkageTestHooks Hooks;
    Hooks.PlannedTargets = 0;
    Hooks.Install();
    MtoUSetLinkageHooks(Hooks.Hooks);

    // Every burst ends with a malformed mode message the worker refuses on its
    // own: its refusal proves the worker has read everything before it.
    const TArray<uint8> Marker = Packet(TEXT("{\"type\":\"mode\",\"session_id\":1}"));
    const TArray<uint8> LiveFrame = Packet(
        TEXT("{\"type\":\"frame\",\"transforms\":[],\"curves\":[]}"));
    const auto EnterLinkage = [&](int32 Revision)
    {
        FString EnterError;
        TestTrue(TEXT("linkage entry is accepted"), MtoURequestLinkageEnter(Revision, EnterError));
        const TArray<uint8> Ready = Packet(FString::Printf(
            TEXT("{\"type\":\"mode\",\"session_id\":%d,\"mode_revision\":%d,\"mode\":\"linkage\","
                 "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"following\"}"),
            SessionId, Revision));
        TestTrue(TEXT("Maya confirms the transition"), SendBytes(*Client, Ready.GetData(), Ready.Num()));
        PollUntil([&]()
        {
            Pump();
            return MtoUGetLinkageView().Mode == TEXT("linkage") && !MtoUGetLinkageView().bTransitioning;
        });
        TestEqual(TEXT("linkage is active"), MtoUGetLinkageView().Mode, FString(TEXT("linkage")));
    };
    const auto SendBurst = [&](const TArray<TArray<uint8>>& Messages)
    {
        TArray<uint8> Burst;
        for (const TArray<uint8>& Message : Messages)
        {
            Burst.Append(Message);
        }
        Burst.Append(Marker);
        return SendBytes(*Client, Burst.GetData(), Burst.Num());
    };
    const auto NextErrorCode = [&](TFunctionRef<void()> Driver, FString& OutMessage)
    {
        TSharedPtr<FJsonObject> Object;
        if (Reader.Next(*Client, TEXT("error"), Payload, Driver) && JsonObjectFromBytes(Payload, Object))
        {
            OutMessage = Object->GetStringField(TEXT("message"));
            return Object->GetStringField(TEXT("code"));
        }
        return FString();
    };
    const auto LeavePacket = [&](int32 Revision)
    {
        return Packet(FString::Printf(
            TEXT("{\"type\":\"leave_linkage\",\"session_id\":%d,\"mode_revision\":%d,"
                 "\"target\":\"realtime\",\"detail\":\"\"}"),
            SessionId, Revision));
    };
    FString Message;

    // ---- Maya's exit followed at once by a live frame --------------------
    EnterLinkage(1);
    TestTrue(TEXT("Maya's exit and its first live frame are sent"), SendBurst({LeavePacket(2), LiveFrame}));
    TestEqual(TEXT("the frame behind the unapplied exit is dropped, not refused"),
        NextErrorCode(Hold, Message), FString(TEXT("INVALID_MESSAGE")));
    TestTrue(TEXT("the exit is confirmed"), Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
    TSharedPtr<FJsonObject> ModeState;
    if (JsonObjectFromBytes(Payload, ModeState))
    {
        TestEqual(TEXT("the exit statement mode"),
            ModeState->GetStringField(TEXT("mode")), FString(TEXT("realtime")));
    }
    const TArray<TArray<uint8>>* QueuedErrors = Reader.Pending.Find(TEXT("error"));
    TestTrue(TEXT("no refusal followed the exit"), !QueuedErrors || QueuedErrors->Num() == 0);

    // ---- a frame while linkage stays active is still refused -------------
    EnterLinkage(3);
    TestTrue(TEXT("a live frame during linkage is sent"),
        SendBytes(*Client, LiveFrame.GetData(), LiveFrame.Num()));
    TestEqual(TEXT("a live frame during linkage is refused"),
        NextErrorCode(Pump, Message), FString(TEXT("MODE_CONFLICT")));
    TestTrue(TEXT("the refusal says Unreal owns time"), Message.Contains(TEXT("owns the sequence time")));

    // A refused exit keeps linkage, and frames are refused again once the
    // game thread has answered it.
    TestTrue(TEXT("a stale exit and a live frame are sent"), SendBurst({LeavePacket(3), LiveFrame}));
    TestEqual(TEXT("the frame behind the unanswered exit is dropped"),
        NextErrorCode(Hold, Message), FString(TEXT("INVALID_MESSAGE")));
    TestEqual(TEXT("the stale exit is refused"),
        NextErrorCode(Pump, Message), FString(TEXT("MODE_CONFLICT")));
    TestTrue(TEXT("the refusal names the exit"), Message.Contains(TEXT("leave_linkage")));
    TestEqual(TEXT("the refused exit keeps linkage"), MtoUGetLinkageView().Mode, FString(TEXT("linkage")));
    TestTrue(TEXT("a live frame after the refused exit is sent"),
        SendBytes(*Client, LiveFrame.GetData(), LiveFrame.Num()));
    TestEqual(TEXT("a live frame after the refused exit is refused"),
        NextErrorCode(Pump, Message), FString(TEXT("MODE_CONFLICT")));
    TestTrue(TEXT("that refusal says Unreal owns time"), Message.Contains(TEXT("owns the sequence time")));

    // ---- an exit the connection loses before the game thread sees it -----
    // The worker drops the dead session's queue; that exit must not drop the
    // frames of the next session on the same source. A stale exit (it would
    // have been refused) and a valid one (it would have been applied) are
    // both lost this way.
    const auto LoseExitThenReconnect = [&](int32 ExitRevision, const TCHAR* Kind)
    {
        TestTrue(FString::Printf(TEXT("the %s exit is sent"), Kind), SendBurst({LeavePacket(ExitRevision)}));
        TestEqual(FString::Printf(TEXT("the worker staged the %s exit"), Kind),
            NextErrorCode(Hold, Message), FString(TEXT("INVALID_MESSAGE")));
        DestroySocket(*SocketSubsystem, Client);
        Client = nullptr;
        TestTrue(FString::Printf(TEXT("the source listens again after the %s exit was lost"), Kind),
            WaitForStatus(Source, TEXT("Listening on")));
        Pump();
        TestEqual(FString::Printf(TEXT("the game thread uncounted the lost %s exit"), Kind),
            Source->GetPendingLeaveCount(), 0);
        if (!Connect(SessionId + 1))
        {
            return;
        }
        EnterLinkage(1);
        TestTrue(FString::Printf(TEXT("a live frame after the lost %s exit is sent"), Kind),
            SendBurst({LiveFrame}));
        TestEqual(FString::Printf(TEXT("a live frame after the lost %s exit is still refused"), Kind),
            NextErrorCode(Hold, Message), FString(TEXT("MODE_CONFLICT")));
        TestTrue(FString::Printf(TEXT("the refusal after the lost %s exit says Unreal owns time"), Kind),
            Message.Contains(TEXT("owns the sequence time")));
        TestEqual(FString::Printf(TEXT("the marker follows the refusal after the lost %s exit"), Kind),
            NextErrorCode(Hold, Message), FString(TEXT("INVALID_MESSAGE")));
    };
    LoseExitThenReconnect(3, TEXT("stale"));
    LoseExitThenReconnect(2, TEXT("valid"));

    // ---- a disconnect while the game thread applies an exit --------------
    // Maya's 结束预览 restores the borrowed writers inside the drain, with the
    // exit already taken off the queue and a second exit still behind it.
    // The connection drops right there and the worker finishes its cleanup
    // before the drain resumes: the game thread stays the queue's only
    // consumer and uncounts each exit exactly once.
    bool bDropInRestore = true;
    bool bWorkerSawDrop = false;
    int32 LeavesDuringRestore = INDEX_NONE;
    FMtoULinkageHooks DropInRestore = Hooks.Hooks;
    DropInRestore.RestoreTarget = [&](FString& OutError, FString& OutErrorCode) -> bool
    {
        ++Hooks.RestoreCalls;
        OutError.Reset();
        OutErrorCode.Reset();
        if (bDropInRestore && Client)
        {
            bDropInRestore = false;
            DestroySocket(*SocketSubsystem, Client);
            Client = nullptr;
            bWorkerSawDrop = WaitForStatus(Source, TEXT("Listening on"));
            LeavesDuringRestore = Source->GetPendingLeaveCount();
        }
        return true;
    };
    MtoUSetLinkageHooks(DropInRestore);
    const TArray<uint8> EndExit = Packet(FString::Printf(
        TEXT("{\"type\":\"leave_linkage\",\"session_id\":%d,\"mode_revision\":2,"
             "\"target\":\"end\",\"detail\":\"\"}"),
        SessionId));
    TestTrue(TEXT("Maya's end and a second exit are sent"), SendBurst({EndExit, LeavePacket(3)}));
    TestEqual(TEXT("the worker staged both exits"),
        NextErrorCode(Hold, Message), FString(TEXT("INVALID_MESSAGE")));
    TestEqual(TEXT("both staged exits are counted"), Source->GetPendingLeaveCount(), 2);
    const int32 RestoresBeforeDrop = Hooks.RestoreCalls;
    Pump();
    TestTrue(TEXT("the end restored the writers on the game thread"), Hooks.RestoreCalls > RestoresBeforeDrop);
    TestTrue(TEXT("the worker noticed the drop while the game thread applied the exit"), bWorkerSawDrop);
    TestEqual(TEXT("the worker's cleanup leaves the queued exits to the game thread"), LeavesDuringRestore, 2);
    TestEqual(TEXT("each exit is uncounted exactly once"), Source->GetPendingLeaveCount(), 0);
    Pump();
    TestEqual(TEXT("the session end uncounts nothing more"), Source->GetPendingLeaveCount(), 0);
    MtoUSetLinkageHooks(Hooks.Hooks);
    if (Connect(SessionId + 1))
    {
        EnterLinkage(1);
        TestTrue(TEXT("a live frame after the interleaved drop is sent"), SendBurst({LiveFrame}));
        TestEqual(TEXT("a live frame after the interleaved drop is still refused"),
            NextErrorCode(Hold, Message), FString(TEXT("MODE_CONFLICT")));
        TestEqual(TEXT("the marker follows that refusal"),
            NextErrorCode(Hold, Message), FString(TEXT("INVALID_MESSAGE")));
        // The count did not go below zero: a new exit still covers its frame.
        TestTrue(TEXT("a new exit and its frame are sent"), SendBurst({LeavePacket(2), LiveFrame}));
        TestEqual(TEXT("the frame behind the new exit is dropped"),
            NextErrorCode(Hold, Message), FString(TEXT("INVALID_MESSAGE")));
        TestEqual(TEXT("the new exit is counted once"), Source->GetPendingLeaveCount(), 1);
        TestTrue(TEXT("the new exit is confirmed"), Reader.Next(*Client, TEXT("mode_state"), Payload, Pump));
        TestEqual(TEXT("the applied exit is uncounted"), Source->GetPendingLeaveCount(), 0);
        EnterLinkage(3);
    }

    FString EndError;
    TestTrue(TEXT("ending the preview is accepted"), MtoURequestLinkageLeave(TEXT("end"), 4, EndError));
    TestTrue(TEXT("no control message stayed undelivered"),
        Source->GetQueuedControlMessageCount() == 0);

    MtoUSetLinkageHooks(FMtoULinkageHooks());
    MtoUSetActiveSource(PreviousSource);
    MtoUClearLinkageTarget(*Actor);
    if (Client)
    {
        DestroySocket(*SocketSubsystem, Client);
    }
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

/**
 * Opt-in cross-host linkage acceptance. It drives the real Maya peer
 * (`maya_linkage_peer.py`) against the runtime: greeting, explicit pairing,
 * negotiation, the linkage mode with camera/time targets, complete pose
 * groups answered with actual component evidence, and the leave that restores
 * Maya's own state.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUMayaLinkageHostTest,
    "MtoUOptIn.Source.MayaLinkageHost",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUMayaLinkageHostTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FString Fixture, Mayapy, Peer, Evidence;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoULinkageFixture="), Fixture))
    {
        AddError(TEXT("Cross-host linkage acceptance requires "
            "-MtoULinkageFixture=<json> with port/targets/timeout_seconds/fps, "
            "-MtoUMayapy=, -MtoUMayaLinkagePeer= and -MtoUEvidence=."));
        return false;
    }
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUMayapy="), Mayapy)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUMayaLinkagePeer="), Peer)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUEvidence="), Evidence)
        || !FPaths::FileExists(Mayapy) || !FPaths::FileExists(Peer)
        || !FPaths::FileExists(Fixture))
    {
        AddError(TEXT("Host acceptance requires an existing fixture, mayapy and peer path plus an evidence directory."));
        return false;
    }

    FString FixtureText;
    TSharedPtr<FJsonObject> FixtureObject;
    TestTrue(TEXT("linkage fixture loads"),
        FFileHelper::LoadFileToString(FixtureText, *Fixture)
        && FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(FixtureText), FixtureObject)
        && FixtureObject.IsValid());
    if (!FixtureObject.IsValid())
    {
        return false;
    }

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        AddError(TEXT("Live Link client feature is unavailable."));
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World || !GEngine)
    {
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = World ? AddBoundActor(*World) : nullptr;
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor)
    {
        return false;
    }
    Actor->PostRegisterAllComponents();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    const USkeletalMesh* Mesh = Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset();
    TestNotNull(TEXT("the fixture mesh loads"), Mesh);
    if (!Mesh)
    {
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }

    // The Maya peer builds its disposable character from the skeleton Unreal
    // negotiates, so the two hosts describe the same object.
    const FString ObjectId = FixtureObject->HasField(TEXT("object_id"))
        ? FixtureObject->GetStringField(TEXT("object_id"))
        : FString(TEXT("character"));
    TestTrue(TEXT("the actor is paired with the peer's object"),
        PairLinkageTarget(Actor, ObjectId));

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));

    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);
    FMtoULinkageTestHooks Hooks;
    int32 WantedTargets = 5;
    FParse::Value(FCommandLine::Get(), TEXT("MtoULinkageTargets="), WantedTargets);
    if (FixtureObject->HasField(TEXT("targets")))
    {
        WantedTargets = static_cast<int32>(FixtureObject->GetNumberField(TEXT("targets")));
    }
    Hooks.PlannedTargets = FMath::Max(1, WantedTargets);
    Hooks.Install();
    MtoUSetLinkageHooks(Hooks.Hooks);

    IFileManager::Get().MakeDirectory(*Evidence, true);
    const FString ResultPath = FPaths::Combine(Evidence, TEXT("linkage-peer.json"));
    const FString RuntimeFixture = FPaths::Combine(Evidence, TEXT("linkage-fixture.json"));
    FixtureObject->SetNumberField(TEXT("port"), Port);
    FixtureObject->SetStringField(TEXT("object_id"), ObjectId);
    TArray<TSharedPtr<FJsonValue>> Bones;
    auto BoneReader = TJsonReaderFactory<>::Create(TEXT("[") + ReferenceSkeletonBonesJson(Mesh->GetRefSkeleton()) + TEXT("]"));
    TestTrue(TEXT("the negotiated skeleton is sent to the peer"),
        FJsonSerializer::Deserialize(BoneReader, Bones));
    FixtureObject->SetArrayField(TEXT("synthetic_bones"), Bones);
    WriteMtoUEvidence(RuntimeFixture, FixtureObject.ToSharedRef());
    FFileHelper::SaveStringToFile(TEXT("{\"phase\":\"starting\"}"), *ResultPath);

    const FString PeerArgs = FString::Printf(
        TEXT("\"%s\" --fixture \"%s\" --result \"%s\""), *Peer, *RuntimeFixture, *ResultPath);
    FProcHandle Process = FPlatformProcess::CreateProc(
        *Mayapy, *PeerArgs, false, true, true, nullptr, 0, nullptr, nullptr);
    TestTrue(TEXT("the real Maya peer process starts"), Process.IsValid());
    if (!Process.IsValid())
    {
        MtoUSetLinkageHooks(FMtoULinkageHooks());
        MtoUSetActiveSource(PreviousSource);
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }

    const auto ReadResult = [&ResultPath]()
    {
        FString Text;
        TSharedPtr<FJsonObject> Value;
        if (FFileHelper::LoadFileToString(Text, *ResultPath))
        {
            FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Value);
        }
        return Value;
    };
    const bool bFinished = PollUntil([&]()
    {
        // The runtime pump runs while the peer works, so the camera/time
        // targets and the applied evidence keep flowing; the Live Link client
        // ticks as the editor ticks it, which the applied barrier waits for.
        Source->Update();
        LiveLinkClient.ForceTick();
        const TSharedPtr<FJsonObject> Result = ReadResult();
        FString Phase;
        return Result.IsValid() && Result->TryGetStringField(TEXT("phase"), Phase)
            && Phase == TEXT("done");
    }, 240.0);
    if (FPlatformProcess::IsProcRunning(Process))
    {
        FPlatformProcess::WaitForProc(Process);
    }
    int32 ReturnCode = 0;
    FPlatformProcess::GetProcReturnCode(Process, &ReturnCode);
    FPlatformProcess::CloseProc(Process);

    const TSharedPtr<FJsonObject> Result = ReadResult();
    TestTrue(TEXT("the peer reported a result"), Result.IsValid());
    if (!Result.IsValid())
    {
        AddError(TEXT("The Maya linkage peer never wrote a result."));
        MtoUSetLinkageHooks(FMtoULinkageHooks());
        MtoUSetActiveSource(PreviousSource);
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        return false;
    }

    TestTrue(TEXT("the peer finished its workflow"), bFinished);
    TestTrue(TEXT("the peer process succeeded"), ReturnCode == 0);
    TestTrue(TEXT("the peer reports success"), Result->GetBoolField(TEXT("ok")));
    TestTrue(TEXT("the peer answered at least one complete group"),
        static_cast<int32>(Result->GetNumberField(TEXT("groups"))) > 0);
    const TArray<TSharedPtr<FJsonValue>>& Applied = Result->GetArrayField(TEXT("applied"));
    TestTrue(TEXT("the peer recorded the applied evidence"), Applied.Num() > 0);
    int32 AppliedTrue = 0;
    for (const TSharedPtr<FJsonValue>& Entry : Applied)
    {
        const TSharedPtr<FJsonObject> Row = Entry->AsObject();
        if (Row.IsValid() && Row->GetBoolField(TEXT("applied")))
        {
            ++AppliedTrue;
        }
    }
    TestEqual(TEXT("every recorded application was accepted"),
        AppliedTrue, Applied.Num());
    TestTrue(TEXT("the peer reached a converged linkage"), Result->GetBoolField(TEXT("converged")));
    TestTrue(TEXT("Maya restored its own state with no residual"),
        Result->GetArrayField(TEXT("restore")).IsEmpty());
    TestTrue(TEXT("the peer reported no error"), Result->GetArrayField(TEXT("errors")).IsEmpty());
    const TSharedPtr<FJsonObject> HelloReply = Result->GetObjectField(TEXT("hello_reply"));
    if (HelloReply.IsValid())
    {
        TestEqual(TEXT("the greeting answer declared the adapter version"),
            static_cast<int32>(HelloReply->GetNumberField(TEXT("version"))),
            FMtoUProtocol::Version);
        const TArray<TSharedPtr<FJsonValue>> Targets = HelloReply->GetArrayField(TEXT("targets"));
        TestEqual(TEXT("the greeting answer named the paired object"),
            Targets.IsEmpty() ? FString() : Targets[0]->AsObject()->GetStringField(TEXT("object_id")),
            ObjectId);
    }

    const FMtoULinkageView View = MtoUGetLinkageView();
    TestEqual(TEXT("the runtime returned to realtime after the peer left"),
        View.Mode, FString(TEXT("realtime")));
    TestEqual(TEXT("Maya's leave restored every borrowed writer"),
        Hooks.RestoreCalls, 1);
    TestEqual(TEXT("the pump evaluated exactly the planned targets"),
        Hooks.SentTargets, Hooks.PlannedTargets);

    TSharedPtr<FJsonObject> Report = MakeShared<FJsonObject>();
    Report->SetNumberField(TEXT("targets"), Hooks.SentTargets);
    Report->SetNumberField(TEXT("groups"), static_cast<int32>(Result->GetNumberField(TEXT("groups"))));
    Report->SetNumberField(TEXT("applied"), Applied.Num());
    Report->SetBoolField(TEXT("converged"), Result->GetBoolField(TEXT("converged")));
    Report->SetBoolField(TEXT("ok"), Result->GetBoolField(TEXT("ok")));
    Report->SetNumberField(TEXT("return_code"), ReturnCode);
    Report->SetNumberField(TEXT("take_over_calls"), Hooks.TakeOverCalls);
    Report->SetNumberField(TEXT("restore_calls"), Hooks.RestoreCalls);
    WriteMtoUEvidence(FPaths::Combine(Evidence, TEXT("linkage-host-report.json")),
        Report.ToSharedRef());
    AddInfo(TEXT("Cross-host linkage acceptance complete: ")
        + FPaths::Combine(Evidence, TEXT("linkage-host-report.json")));

    MtoUSetLinkageHooks(FMtoULinkageHooks());
    MtoUSetActiveSource(PreviousSource);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}

/** One frame or group row of the second object. */
FString ObjectRowJson(const FString& ObjectId, const FString& PoseTransforms, double CurveValue)
{
    return FString::Printf(
        TEXT("{\"object_id\":\"%s\",\"transforms\":[%s],\"curves\":[%.3f]}"),
        *ObjectId, *PoseTransforms, CurveValue);
}

/** One linkage group of an explicit object list. */
FString ObjectSetGroupJson(int32 SessionId, const FString& EvalId, int32 SampleSerial,
    int32 SetRevision, const TArray<FString>& Rows)
{
    return FString::Printf(
        TEXT("{\"type\":\"group\",\"session_id\":%d,\"set_revision\":%d,"
             "\"mode_revision\":1,\"space_revision\":1,\"eval_id\":\"%s\","
             "\"transport_serial\":1,\"sample_serial\":%d,\"objects\":[%s],"
             "\"camera\":{\"focal_length_mm\":35.0},"
             "\"time\":{\"maya_frame\":1.0,\"ue_display_frame\":1.0}}"),
        SessionId, SetRevision, *EvalId, SampleSerial, *FString::Join(Rows, TEXT(",")));
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULinkageObjectSetTest,
    "MtoULiveLink.Linkage.ObjectSet",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageObjectSetTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    IModularFeatures& Features = IModularFeatures::Get();
    if (!SocketSubsystem || !Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        AddError(TEXT("The socket subsystem or the Live Link client is unavailable."));
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);
    FSocket* Reservation = BindLoopback(*SocketSubsystem, 0, true);
    if (!Reservation)
    {
        AddError(TEXT("A test port cannot be reserved."));
        return false;
    }
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(*SocketSubsystem, Reservation);

    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    if (!World || !GEngine)
    {
        AddError(TEXT("An editor world cannot be created."));
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());

    // Two objects with the same bone and Morph names: a value of one must
    // never reach the other.
    USkeletalMesh* SharedCube = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    const auto MakeMesh = [&](const TCHAR* Name) -> USkeletalMesh*
    {
        USkeletalMesh* Mesh = SharedCube
            ? DuplicateObject<USkeletalMesh>(SharedCube, GetTransientPackage(), Name)
            : nullptr;
        if (!Mesh || !AddUniformMorph(*Mesh, TEXT("Smile"), FVector3f(0.0f, 1.0f, 0.0f)))
        {
            return nullptr;
        }
        USkeleton* Skeleton = DuplicateObject<USkeleton>(Mesh->GetSkeleton(), GetTransientPackage());
        Mesh->SetSkeleton(Skeleton);
        Skeleton->AddCurveMetaData(FName(TEXT("Smile")), false);
        if (FCurveMetaData* MetaData = Skeleton->GetCurveMetaData(FName(TEXT("Smile"))))
        {
            MetaData->Type.bMorphtarget = true;
        }
        return Mesh;
    };
    USkeletalMesh* HeroMesh = MakeMesh(TEXT("ObjectSetHero"));
    USkeletalMesh* PropMesh = MakeMesh(TEXT("ObjectSetProp"));
    const FTransform Anchor(FRotator(0.0, 37.0, 3.0), FVector(60.0, 40.0, 0.0));
    const auto MakeActor = [&](USkeletalMesh* Mesh) -> AMtoULiveLinkActor*
    {
        UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
        Binding->SkeletalMesh = Mesh;
        AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
        if (Actor)
        {
            Actor->SetActorTransform(Anchor);
            Actor->SetBinding(Binding);
            Actor->PostRegisterAllComponents();
        }
        return Actor;
    };
    AMtoULiveLinkActor* Hero = HeroMesh ? MakeActor(HeroMesh) : nullptr;
    AMtoULiveLinkActor* Prop = PropMesh ? MakeActor(PropMesh) : nullptr;
    // A third compatible actor at the same anchor that no object is paired with.
    AMtoULiveLinkActor* Idle = HeroMesh ? MakeActor(HeroMesh) : nullptr;
    if (!Hero || !Prop || !Idle)
    {
        AddError(TEXT("The two Binding actors cannot be created."));
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("the primary actor is paired"), PairLinkageTarget(Hero, TEXT("character")));
    TestTrue(TEXT("the second actor is paired"), PairLinkageTarget(Prop, TEXT("secondary")));
    FString PairError;
    TestFalse(TEXT("an unknown object id is refused"),
        MtoUPairLinkageTarget(*Prop, TEXT("third"), PairError));

    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    TestTrue(TEXT("source reaches listening state"), WaitForStatus(Source, TEXT("Listening on")));
    const TSharedPtr<FMtoULiveLinkSource> PreviousSource = MtoUSetActiveSource(Source);

    const FReferenceSkeleton& Skeleton = HeroMesh->GetRefSkeleton();
    const FString Bones = ReferenceSkeletonBonesJson(Skeleton);
    const FString Pose = PoseTransformsJson(Skeleton);
    const auto InitPacket = [&](const TCHAR* ObjectId)
    {
        return Packet(FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"%s\","
                 "\"set_revision\":1,\"space_revision\":1,"
                 "\"set_objects\":[\"character\",\"secondary\"],\"workflow\":\"animation\","
                 "\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[\"Smile\"]}"),
            ObjectId, *Bones));
    };
    int32 SessionId = 0;
    const auto Connect = [&](FMtoULinkageReplyReader& Reader, TFunctionRef<void()> Pump) -> FSocket*
    {
        FSocket* Client = ConnectLoopback(*SocketSubsystem, Port);
        if (!Client)
        {
            return nullptr;
        }
        TArray<uint8> Bytes = LinkageHelloPacket();
        Bytes.Append(InitPacket(TEXT("character")));
        Bytes.Append(InitPacket(TEXT("secondary")));
        SendBytes(*Client, Bytes.GetData(), Bytes.Num());
        TArray<uint8> Payload;
        TestTrue(TEXT("the greeting is answered"), Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump));
        TSharedPtr<FJsonObject> Ack;
        if (JsonObjectFromBytes(Payload, Ack))
        {
            TestEqual(TEXT("the greeting names both paired targets"),
                Ack->GetArrayField(TEXT("targets")).Num(), 2);
            SessionId = static_cast<int32>(Ack->GetNumberField(TEXT("session_id")));
        }
        return Client;
    };
    const auto SubjectCurve = [&](const TCHAR* Subject) -> float
    {
        FLiveLinkSubjectFrameData Data;
        if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                FLiveLinkSubjectKey(SourceGuid, FName(Subject)),
                ULiveLinkAnimationRole::StaticClass(), Data))
        {
            return -1.0f;
        }
        const FLiveLinkAnimationFrameData* Animation =
            Data.FrameData.Cast<FLiveLinkAnimationFrameData>();
        return Animation && Animation->PropertyValues.Num() > 0
            ? Animation->PropertyValues[0] : -1.0f;
    };
    const auto Pump = [&]() { Source->Update(); LiveLinkClient.ForceTick(); };
    TArray<uint8> Payload;

    // ---- a second target at another placement is refused ------------------
    {
        Prop->SetActorLocation(Anchor.GetLocation() + FVector(120.0, 0.0, 0.0));
        FMtoULinkageReplyReader Reader;
        FSocket* Client = Connect(Reader, Pump);
        TestNotNull(TEXT("the first client connects"), Client);
        if (Client)
        {
            TestTrue(TEXT("the primary negotiates"), Reader.Next(*Client, TEXT("ready"), Payload, Pump));
            TestTrue(TEXT("the misplaced second object ends the set"),
                Reader.Next(*Client, TEXT("error"), Payload, Pump));
            TSharedPtr<FJsonObject> Error;
            if (JsonObjectFromBytes(Payload, Error))
            {
                TestEqual(TEXT("the refusal names the common anchor"),
                    Error->GetStringField(TEXT("code")), FString(TEXT("ANCHOR_MISMATCH")));
            }
            DestroySocket(*SocketSubsystem, Client);
        }
        Prop->SetActorTransform(Anchor);
        TestTrue(TEXT("the listener survives the refusal"),
            PollUntil([&]() { Source->Update(); return Source->GetSourceStatus().ToString().StartsWith(TEXT("Listening on")); }, 5.0));
    }

    // ---- both objects negotiate and stream in one frame -------------------
    FMtoULinkageReplyReader Reader;
    FSocket* Client = Connect(Reader, Pump);
    TestNotNull(TEXT("the set client connects"), Client);
    if (!Client)
    {
        MtoUSetActiveSource(PreviousSource);
        Source->StopListener();
        LiveLinkClient.RemoveSource(Source);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    TArray<FString> ReadyObjects;
    for (int32 Index = 0; Index < 2; ++Index)
    {
        TSharedPtr<FJsonObject> Ready;
        if (Reader.Next(*Client, TEXT("ready"), Payload, Pump) && JsonObjectFromBytes(Payload, Ready))
        {
            ReadyObjects.Add(Ready->GetStringField(TEXT("object_id")));
        }
    }
    TestEqual(TEXT("one ready per object, primary first"),
        ReadyObjects, TArray<FString>({TEXT("character"), TEXT("secondary")}));
    TestEqual(TEXT("the second actor evaluates its own subject"),
        Prop->GetLiveLinkSubject(), FName(TEXT("MtoU_Secondary")));
    TestEqual(TEXT("the primary actor keeps the character subject"),
        Hero->GetLiveLinkSubject(), FName(TEXT("MtoU_Character")));
    const auto Evaluates = [](const AMtoULiveLinkActor* Actor)
    {
        ULiveLinkInstance* Instance = Actor
            ? Cast<ULiveLinkInstance>(Actor->GetSkeletalMeshComponent()->GetAnimInstance()) : nullptr;
        return Instance && Instance->GetEnableLiveLinkEvaluation();
    };
    TestTrue(TEXT("both objects of the set evaluate their subjects"),
        Hero->IsInLiveLinkSet() && Prop->IsInLiveLinkSet() && Evaluates(Hero) && Evaluates(Prop));
    TestFalse(TEXT("an unpaired actor outside the set evaluates no subject"),
        Idle->IsInLiveLinkSet() || Evaluates(Idle));

    const TArray<uint8> Frame = Packet(FString::Printf(
        TEXT("{\"type\":\"frame\",\"transforms\":[%s],\"curves\":[0.250],\"objects\":[%s]}"),
        *Pose, *ObjectRowJson(TEXT("secondary"), Pose, 0.75)));
    SendBytes(*Client, Frame.GetData(), Frame.Num());
    const bool bBothStreamed = PollUntil([&]()
    {
        Pump();
        return FMath::IsNearlyEqual(SubjectCurve(TEXT("MtoU_Character")), 0.25f, 1.0e-3f)
            && FMath::IsNearlyEqual(SubjectCurve(TEXT("MtoU_Secondary")), 0.75f, 1.0e-3f);
    }, 5.0);
    TestTrue(TEXT("one frame reaches both subjects with their own Morph values"), bBothStreamed);

    const TArray<uint8> CacheEnter = Packet(TEXT("{\"type\":\"cache_enter\"}"));
    SendBytes(*Client, CacheEnter.GetData(), CacheEnter.Num());
    TestTrue(TEXT("cached playback of a set is refused"), Reader.Next(*Client, TEXT("error"), Payload, Pump));
    TestTrue(TEXT("the refusal names the single-character contract"),
        FromUtf8(Payload).Contains(TEXT("OBJECT_SET_UNSUPPORTED")));

    // ---- linkage answers for the whole set --------------------------------
    FMtoULinkageTestHooks Hooks;
    Hooks.PlannedTargets = 2;
    Hooks.Install();
    int32 RestoredObjects = 0;
    Hooks.Hooks.RestoreObject = [&RestoredObjects](const FString& ObjectId, FString&, FString&)
    {
        RestoredObjects += ObjectId == TEXT("secondary") ? 1 : 100;
        return true;
    };
    MtoUSetLinkageHooks(Hooks.Hooks);
    FString EnterError;
    TestTrue(TEXT("linkage entry takes the set over"), MtoURequestLinkageEnter(1, EnterError));
    const TArray<uint8> ModeReady = Packet(FString::Printf(
        TEXT("{\"type\":\"mode\",\"session_id\":%d,\"mode_revision\":1,\"mode\":\"linkage\","
             "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"following\"}"),
        SessionId));
    SendBytes(*Client, ModeReady.GetData(), ModeReady.Num());
    TestTrue(TEXT("Maya's confirmation opens the pose gate"), PollUntil([&]()
    {
        Pump();
        return MtoUGetLinkageView().Mode == TEXT("linkage") && !MtoUGetLinkageView().bTransitioning;
    }, 5.0));
    TestTrue(TEXT("the first target is issued"), Reader.Next(*Client, TEXT("camera_time"), Payload, Pump));
    TSharedPtr<FJsonObject> Target;
    FString EvalId;
    if (JsonObjectFromBytes(Payload, Target))
    {
        EvalId = Target->GetStringField(TEXT("eval_id"));
    }

    const TArray<uint8> Partial = Packet(ObjectSetGroupJson(SessionId, EvalId, 1, 1,
        {ObjectRowJson(TEXT("character"), Pose, 0.1)}));
    SendBytes(*Client, Partial.GetData(), Partial.Num());
    TestTrue(TEXT("a partial group is refused"), Reader.Next(*Client, TEXT("error"), Payload, Pump));
    TestTrue(TEXT("the refusal names the missing object"),
        FromUtf8(Payload).Contains(TEXT("secondary")));

    const TArray<uint8> Whole = Packet(ObjectSetGroupJson(SessionId, EvalId, 2, 1,
        {ObjectRowJson(TEXT("character"), Pose, 0.1), ObjectRowJson(TEXT("secondary"), Pose, 0.9)}));
    SendBytes(*Client, Whole.GetData(), Whole.Num());
    TestTrue(TEXT("the whole group is applied"), Reader.Next(*Client, TEXT("applied"), Payload, Pump, 5.0));
    TSharedPtr<FJsonObject> Applied;
    if (JsonObjectFromBytes(Payload, Applied))
    {
        AddInfo(TEXT("Object set applied evidence: ") + FromUtf8(Payload));
        TestTrue(TEXT("the set was displayed"), Applied->GetBoolField(TEXT("applied")));
        const TArray<TSharedPtr<FJsonValue>>& Components = Applied->GetArrayField(TEXT("components"));
        TestEqual(TEXT("one evidence row per object"), Components.Num(), 2);
        for (const TSharedPtr<FJsonValue>& Component : Components)
        {
            TestTrue(TEXT("every object's Morph value was read back"),
                Component->AsObject()->GetNumberField(TEXT("morphs")) >= 1);
        }
    }
    TestTrue(TEXT("each subject holds its own group value"),
        FMath::IsNearlyEqual(SubjectCurve(TEXT("MtoU_Character")), 0.1f, 1.0e-3f)
        && FMath::IsNearlyEqual(SubjectCurve(TEXT("MtoU_Secondary")), 0.9f, 1.0e-3f));

    // ---- a display failing after staging never shows a half set -----------
    // The second object's display leaves the world once every display staged
    // the group of the next target. After every game-thread step, which is
    // when a frame renders, the first object must still show the last complete
    // group; that target stays issued, so the next whole group answers it.
    {
        USkeletalMeshComponent* HeroDisplay = Hero->GetSkeletalMeshComponent();
        USkeletalMeshComponent* PropDisplay = Prop->GetSkeletalMeshComponent();
        const UMorphTarget* HeroSmile = HeroMesh->FindMorphTarget(TEXT("Smile"));
        const auto HeroSmileShown = [&]() -> float
        {
            const int32* Index = HeroSmile ? HeroDisplay->ActiveMorphTargets.Find(HeroSmile) : nullptr;
            return Index && HeroDisplay->MorphTargetWeights.IsValidIndex(*Index)
                ? HeroDisplay->MorphTargetWeights[*Index] : 0.0f;
        };
        const float SmileBefore = HeroSmileShown();
        TestTrue(TEXT("the first object shows the complete group's Morph"),
            FMath::IsNearlyEqual(SmileBefore, 0.1f, 1.0e-3f));
        const TArray<FTransform> PoseBefore = HeroDisplay->GetComponentSpaceTransforms();
        bool bBroken = false;
        MtoUSetLinkageApplyProbe([&](EMtoULinkageApplyStage Stage, const FString&, const FString&)
        {
            if (Stage == EMtoULinkageApplyStage::Staged && !bBroken)
            {
                bBroken = true;
                PropDisplay->UnregisterComponent();
            }
            return true;
        });
        int32 Steps = 0;
        float MaxSmileChange = 0.0f;
        double MaxPoseChange = 0.0;
        const auto WatchedPump = [&]()
        {
            Pump();
            ++Steps;
            MaxSmileChange = FMath::Max(MaxSmileChange, FMath::Abs(HeroSmileShown() - SmileBefore));
            const TArray<FTransform>& PoseNow = HeroDisplay->GetComponentSpaceTransforms();
            for (int32 Bone = 0; Bone < FMath::Min(PoseNow.Num(), PoseBefore.Num()); ++Bone)
            {
                MaxPoseChange = FMath::Max(MaxPoseChange,
                    FVector::Distance(PoseNow[Bone].GetLocation(), PoseBefore[Bone].GetLocation()));
            }
        };
        // The synthetic editor offers one more target.
        Hooks.PlannedTargets = Hooks.SentTargets + 1;
        TestTrue(TEXT("the next target is issued"), Reader.Next(*Client, TEXT("camera_time"), Payload, Pump, 5.0));
        if (JsonObjectFromBytes(Payload, Target))
        {
            EvalId = Target->GetStringField(TEXT("eval_id"));
        }
        const TArray<uint8> Failing = Packet(ObjectSetGroupJson(SessionId, EvalId, 3, 1,
            {ObjectRowJson(TEXT("character"), Pose, 0.6), ObjectRowJson(TEXT("secondary"), Pose, 0.4)}));
        SendBytes(*Client, Failing.GetData(), Failing.Num());
        TestTrue(TEXT("the group whose display failed is answered"),
            Reader.Next(*Client, TEXT("applied"), Payload, WatchedPump, 5.0));
        TSharedPtr<FJsonObject> Failed;
        if (JsonObjectFromBytes(Payload, Failed))
        {
            TestFalse(TEXT("the group whose display failed after staging is not confirmed"),
                Failed->GetBoolField(TEXT("applied")));
        }
        for (int32 Extra = 0; Extra < 5; ++Extra)
        {
            WatchedPump();
        }
        MtoUSetLinkageApplyProbe(nullptr);
        AddInfo(FString::Printf(TEXT("Display failure after staging: %d game-thread steps watched, first object changed at most %.6f Morph weight and %.6f cm"),
            Steps, MaxSmileChange, MaxPoseChange));
        TestTrue(TEXT("the display failed after the group was staged"), bBroken);
        TestTrue(TEXT("the first object keeps the last complete Morph at every step"), MaxSmileChange < 1.0e-3f);
        TestTrue(TEXT("the first object keeps the last complete pose at every step"), MaxPoseChange < 1.0e-3);

        PropDisplay->RegisterComponent();
        const TArray<uint8> Again = Packet(ObjectSetGroupJson(SessionId, EvalId, 4, 1,
            {ObjectRowJson(TEXT("character"), Pose, 0.15), ObjectRowJson(TEXT("secondary"), Pose, 0.85)}));
        SendBytes(*Client, Again.GetData(), Again.Num());
        TestTrue(TEXT("the next whole group is answered"), Reader.Next(*Client, TEXT("applied"), Payload, Pump, 5.0));
        TSharedPtr<FJsonObject> Recovered;
        if (JsonObjectFromBytes(Payload, Recovered))
        {
            TestTrue(TEXT("the restored display shows the next whole group"), Recovered->GetBoolField(TEXT("applied")));
        }
        TestTrue(TEXT("the first object shows the next whole group"),
            FMath::IsNearlyEqual(HeroSmileShown(), 0.15f, 1.0e-3f));
    }

    // ---- removing the second object inside the connection -----------------
    // The synthetic editor offers exactly one more target: the one the new
    // set must answer.
    Hooks.PlannedTargets = Hooks.SentTargets + 1;
    const TArray<uint8> Remove = Packet(FString::Printf(
        TEXT("{\"type\":\"remove_object\",\"session_id\":%d,\"object_id\":\"secondary\","
             "\"set_revision\":2,\"detail\":\"pairing window\"}"), SessionId));
    const int32 SkippedBeforeRemoval = Reader.OtherPayloads.Num();
    SendBytes(*Client, Remove.GetData(), Remove.Num());
    // The fake editor offers only one new target. Let removal reach intake
    // before pumping, or the old set can consume that offer while the worker
    // is still reading the request, leaving the new set no target to sample.
    TestTrue(TEXT("the removal is queued before the next synthetic target is sampled"), PollUntil([&]()
    {
        return Source->GetQueuedControlMessageCount() == 1;
    }));
    TestTrue(TEXT("the removal is confirmed"), Reader.Next(*Client, TEXT("object_removed"), Payload, Pump));
    TSharedPtr<FJsonObject> Removed;
    if (JsonObjectFromBytes(Payload, Removed))
    {
        TestEqual(TEXT("the confirmation names the new set"),
            static_cast<int32>(Removed->GetNumberField(TEXT("set_revision"))), 2);
        TestTrue(TEXT("the removed target was restored"), Removed->GetBoolField(TEXT("restored")));
    }
    TestEqual(TEXT("only the second object's writers came back"), RestoredObjects, 1);
    TestEqual(TEXT("the primary's takeover stays"), Hooks.RestoreCalls, 0);
    const FMtoULinkageView RemovedView = MtoUGetLinkageView();
    TestEqual(TEXT("the set revision advanced"), RemovedView.Identity.SetRevision, 2);
    TestEqual(TEXT("linkage continues"), RemovedView.Mode, FString(TEXT("linkage")));
    Pump();
    TestTrue(TEXT("the second subject left the stream"), SubjectCurve(TEXT("MtoU_Secondary")) < 0.0f);
    TestTrue(TEXT("the second actor reports its removal"),
        Prop->GetConnectionState() == EMtoUConnectionState::RemovedFromSet);
    TestFalse(TEXT("the removed actor stops evaluating any subject"),
        Prop->IsInLiveLinkSet() || Evaluates(Prop));
    TestTrue(TEXT("the primary keeps evaluating its subject"), Evaluates(Hero));
    // The same removal again changes nothing: the object is gone, so its
    // writers are not handed back a second time and the set stays as it is.
    const TArray<uint8> RemoveAgain = Packet(FString::Printf(
        TEXT("{\"type\":\"remove_object\",\"session_id\":%d,\"object_id\":\"secondary\","
             "\"set_revision\":3,\"detail\":\"again\"}"), SessionId));
    SendBytes(*Client, RemoveAgain.GetData(), RemoveAgain.Num());
    TestTrue(TEXT("a second removal of the same object is refused"),
        Reader.Next(*Client, TEXT("error"), Payload, Pump));
    TestEqual(TEXT("a second removal restores nothing again"), RestoredObjects, 1);
    TestEqual(TEXT("a second removal leaves the set revision"),
        MtoUGetLinkageView().Identity.SetRevision, 2);

    // A target issued for the old set before the removal may still be on the
    // wire; the next one names the new set.
    int32 NewSetTargets = 0;
    // The new set's target may arrive before the removal's confirmation.
    for (int32 Skipped = SkippedBeforeRemoval; Skipped < Reader.OtherPayloads.Num() && NewSetTargets == 0; ++Skipped)
    {
        if (JsonObjectFromBytes(Reader.OtherPayloads[Skipped], Target)
            && Target->GetStringField(TEXT("type")) == TEXT("camera_time")
            && static_cast<int32>(Target->GetNumberField(TEXT("set_revision"))) == 2)
        {
            ++NewSetTargets;
            EvalId = Target->GetStringField(TEXT("eval_id"));
        }
    }
    for (int32 Attempt = 0; Attempt < 3 && NewSetTargets == 0; ++Attempt)
    {
        if (Reader.Next(*Client, TEXT("camera_time"), Payload, Pump, 5.0)
            && JsonObjectFromBytes(Payload, Target)
            && static_cast<int32>(Target->GetNumberField(TEXT("set_revision"))) == 2)
        {
            ++NewSetTargets;
            EvalId = Target->GetStringField(TEXT("eval_id"));
        }
    }
    TestEqual(TEXT("the current target is issued again for the new set"), NewSetTargets, 1);
    const TArray<uint8> Stale = Packet(ObjectSetGroupJson(SessionId, EvalId, 5, 1,
        {ObjectRowJson(TEXT("character"), Pose, 0.2), ObjectRowJson(TEXT("secondary"), Pose, 0.8)}));
    SendBytes(*Client, Stale.GetData(), Stale.Num());
    TestTrue(TEXT("a group of the closed set is refused"), Reader.Next(*Client, TEXT("error"), Payload, Pump));
    TestTrue(TEXT("the refusal names the stale set"),
        FromUtf8(Payload).Contains(TEXT("SET_REVISION_STALE")));
    const TArray<uint8> Primary = Packet(ObjectSetGroupJson(SessionId, EvalId, 6, 2,
        {ObjectRowJson(TEXT("character"), Pose, 0.3)}));
    SendBytes(*Client, Primary.GetData(), Primary.Num());
    TestTrue(TEXT("the primary continues alone"), Reader.Next(*Client, TEXT("applied"), Payload, Pump, 5.0));
    if (JsonObjectFromBytes(Payload, Applied))
    {
        TestTrue(TEXT("the primary group was displayed"), Applied->GetBoolField(TEXT("applied")));
        TestEqual(TEXT("one evidence row remains"), Applied->GetArrayField(TEXT("components")).Num(), 1);
    }

    FString EndError;
    TestTrue(TEXT("ending the preview is accepted"),
        MtoURequestLinkageLeave(TEXT("end"), MtoUGetLinkageView().Identity.ModeRevision + 1, EndError));
    TestEqual(TEXT("ending the preview restores the remaining writers"), Hooks.RestoreCalls, 1);

    DestroySocket(*SocketSubsystem, Client);
    TestTrue(TEXT("every actor of the ended session stops evaluating"), PollUntil([&]()
    {
        Pump();
        return !Hero->IsInLiveLinkSet() && !Evaluates(Hero);
    }, 5.0));

    // ---- a changed pairing ends the connected set -------------------------
    // Takeover and stream must name one target: replacing the second object's
    // actor (B unpaired, C paired) ends the connection and hands the takeover
    // back instead of muting C while B keeps receiving the stream.
    TestTrue(TEXT("the listener is ready for another set"),
        PollUntil([&]() { Source->Update(); return Source->GetSourceStatus().ToString().StartsWith(TEXT("Listening on")); }, 5.0));
    FMtoULinkageReplyReader SecondReader;
    FSocket* Second = Connect(SecondReader, Pump);
    TestNotNull(TEXT("the set connects again"), Second);
    if (Second)
    {
        for (int32 Index = 0; Index < 2; ++Index)
        {
            TestTrue(TEXT("each object is ready again"), SecondReader.Next(*Second, TEXT("ready"), Payload, Pump));
        }
        TestTrue(TEXT("while connected, the takeover target is the negotiated actor"),
            MtoUFindLinkagePairedActor(TEXT("secondary")) == Prop);
        Hooks.PlannedTargets = Hooks.SentTargets;
        const int32 RestoresBefore = Hooks.RestoreCalls;
        TestTrue(TEXT("linkage entry takes the set over again"),
            MtoURequestLinkageEnter(MtoUGetLinkageView().Identity.ModeRevision + 1, EnterError));
        MtoUClearLinkageTarget(*Prop);
        TestTrue(TEXT("the idle actor pairs as the second object"), PairLinkageTarget(Idle, TEXT("secondary")));
        TestTrue(TEXT("the changed pairing ends the set"), SecondReader.Next(*Second, TEXT("restart_state"), Payload, Pump));
        TestTrue(TEXT("the refusal names the changed subject"), FromUtf8(Payload).Contains(TEXT("SUBJECT_CHANGED")));
        TestTrue(TEXT("the takeover is handed back"), PollUntil([&]()
        {
            Pump();
            return Hooks.RestoreCalls > RestoresBefore && !MtoUGetLinkageView().bTakeoverHeld;
        }, 5.0));
        TestFalse(TEXT("the newly paired actor never joined the stream"), Idle->IsInLiveLinkSet() || Evaluates(Idle));
        DestroySocket(*SocketSubsystem, Second);
    }

    MtoUSetLinkageHooks(FMtoULinkageHooks());
    MtoUSetActiveSource(PreviousSource);
    MtoUClearLinkageTarget(*Hero);
    MtoUClearLinkageTarget(*Prop);
    MtoUClearLinkageTarget(*Idle);
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    return true;
}
// ---------------------------------------------------------------------------
// Session end contract (Issue #13): one end for a disconnect, a removed
// source, an end request and a greeting-phase end, and end requests that name
// the session and the actor that asks.
// ---------------------------------------------------------------------------

// Injects what a late message of an ended session looks like, through the
// queues the worker fills. It reads and writes nothing else of the source.
class FMtoUSessionEndTestAccess
{
public:
    // The end the game thread runs again for a session it already ended.
    static void EndAgain(FMtoULiveLinkSource& Source, uint64 SessionId)
    {
        Source.EndStreamingSessionOnGameThread(SessionId);
    }
    // The second disconnect notice `Run()` leaves behind when the worker stops.
    static void QueueDisconnect(FMtoULiveLinkSource& Source, uint64 SessionId)
    {
        Source.DisconnectedSessions.Enqueue(SessionId);
    }
    // An end request that arrives for a session the worker may have left.
    static void RequestEndOf(FMtoULiveLinkSource& Source, uint64 SessionId)
    {
        Source.RequestSessionEndOnGameThread(SessionId);
    }
    static void QueueHello(FMtoULiveLinkSource& Source, uint64 SessionId)
    {
        FMtoUPendingHello Hello;
        Hello.SessionId = SessionId;
        Hello.Message.Host = TEXT("late maya");
        Source.AdmitLinkageControl();
        Source.PendingHellos.Enqueue(MoveTemp(Hello));
    }
    static void QueueModeLinkage(FMtoULiveLinkSource& Source, int32 SessionId, int32 ModeRevision)
    {
        FMtoUPendingLinkageControl Control;
        Control.Kind = FMtoUPendingLinkageControl::EKind::Mode;
        Control.Mode.SessionId = SessionId;
        Control.Mode.ModeRevision = ModeRevision;
        Control.Mode.Mode = TEXT("linkage");
        Control.Mode.Control = TEXT("unreal");
        Control.Mode.Transition = TEXT("ready");
        Control.IntakeOrder = ++Source.NextTimeControlOrder;
        const uint64 Order = Control.IntakeOrder;
        Source.AdmitLinkageControl();
        Source.PendingLinkageControls.Enqueue(MoveTemp(Control));
        Source.PublishedTimeControlOrder.Store(Order);
    }
    static void QueueLeave(FMtoULiveLinkSource& Source, int32 SessionId, int32 ModeRevision)
    {
        FMtoUPendingLinkageControl Control;
        Control.Kind = FMtoUPendingLinkageControl::EKind::LeaveLinkage;
        Control.LeaveLinkage.SessionId = SessionId;
        Control.LeaveLinkage.ModeRevision = ModeRevision;
        Control.LeaveLinkage.Target = TEXT("end");
        Control.IntakeOrder = ++Source.NextTimeControlOrder;
        const uint64 Order = Control.IntakeOrder;
        Source.WorkerLinkageLeavesPending += 1;
        Source.AdmitLinkageControl();
        Source.PendingLinkageControls.Enqueue(MoveTemp(Control));
        Source.PublishedTimeControlOrder.Store(Order);
    }
    static int32 IncomingQueued(const FMtoULiveLinkSource& Source)
    {
        return Source.QueuedLinkageControls.Load();
    }
    // A reply the game thread queues for a session, as its own replies are.
    static void QueueReply(FMtoULiveLinkSource& Source, uint64 SessionId, TArray<uint8> Packet)
    {
        Source.EnqueueReplyPacketOnGameThread(SessionId, MoveTemp(Packet), false);
    }
};

class FMtoURestartTestAccess
{
public:
    static void Clock(FMtoULiveLinkSource& Source, double Now) { Source.RestartTestClock.Store(Now); }
    static FMtoURestartOperation Operation(FMtoULiveLinkSource& Source)
    { FScopeLock Lock(&Source.RestartMutex); return Source.Restart; }
    static bool ValidSubjects(FMtoULiveLinkSource& Source) { return Source.ValidateSubjectsOnGameThread(); }
    static void SmallSendBuffer(FMtoULiveLinkSource& Source) { Source.RestartTestSendBuffer.Store(4096); }
    static void HoldHelloReply(FMtoULiveLinkSource& Source, bool bHold)
    {
        Source.bRestartTestHoldHelloReply.Store(bHold);
    }
    static int32 HeldHelloPolls(const FMtoULiveLinkSource& Source)
    {
        return Source.RestartTestHeldHelloPolls.Load();
    }
    static void HoldPermit(FMtoULiveLinkSource& Source, bool bHold)
    {
        Source.bRestartTestHoldPermit.Store(bHold);
    }
    static int32 HandledMessages(const FMtoULiveLinkSource& Source)
    {
        return Source.RestartTestHandledMessages.Load();
    }
    static void AfterEndTargetSample(FMtoULiveLinkSource& Source, TFunction<void(uint64)> Callback)
    {
        Source.RestartTestAfterEndTargetSample = MoveTemp(Callback);
    }
    static uint64 WorkerSession(const FMtoULiveLinkSource& Source)
    {
        FScopeLock Lock(&Source.PendingMutex);
        return Source.CurrentWorkerSession;
    }
    static void Backpressure(FMtoULiveLinkSource& Source)
    {
        const uint64 Session = Source.GreetedSession;
        for (int32 Index = 0; Index < 2; ++Index)
        {
            FMtoUOutgoing Reply;
            Reply.SessionId = Session;
            Reply.Packet.SetNumZeroed(16 * 1024 * 1024);
            Reply.bControl = true;
            Source.AdmitOutgoingControl();
            Source.OutgoingReplies.Enqueue(MoveTemp(Reply));
        }
    }
};

namespace
{
/**
 * A source, one paired Binding actor and the linkage hooks stub, for the
 * session end regressions. Every fixture owns an Editor world of its own.
 */
struct FMtoUSessionEndFixture
{
    ISocketSubsystem* Sockets = nullptr;
    ILiveLinkClient* LiveLink = nullptr;
    uint16 Port = 0;
    UWorld* World = nullptr;
    AMtoULiveLinkActor* Actor = nullptr;
    TArray<TWeakObjectPtr<AMtoULiveLinkActor>> Placed;
    TSharedPtr<FMtoULiveLinkSource> Source;
    FGuid SourceGuid;
    TSharedPtr<FMtoULiveLinkSource> PreviousSource;
    bool bSourceActive = false;
    FMtoULinkageTestHooks Hooks;
    FString Bones;

    bool Open(FAutomationTestBase& Test, bool bPairActor = true)
    {
        CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
        Sockets = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
        Test.TestNotNull(TEXT("platform socket subsystem is available"), Sockets);
        IModularFeatures& Features = IModularFeatures::Get();
        if (!Sockets || !Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
        {
            return false;
        }
        LiveLink = &Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);
        FSocket* Reservation = BindLoopback(*Sockets, 0, true);
        Test.TestNotNull(TEXT("test port can be reserved"), Reservation);
        if (!Reservation)
        {
            return false;
        }
        TSharedRef<FInternetAddr> ReservedAddress = Sockets->CreateInternetAddr();
        Reservation->GetAddress(*ReservedAddress);
        Port = static_cast<uint16>(ReservedAddress->GetPort());
        DestroySocket(*Sockets, Reservation);

        World = UWorld::CreateWorld(EWorldType::Editor, false);
        Test.TestNotNull(TEXT("editor world is created"), World);
        if (!World || !GEngine)
        {
            return false;
        }
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
        Actor = Place();
        Test.TestNotNull(TEXT("placed binding actor is created"), Actor);
        const USkeletalMesh* Mesh = Actor
            ? Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() : nullptr;
        if (!Mesh)
        {
            return false;
        }
        Bones = ReferenceSkeletonBonesJson(Mesh->GetRefSkeleton());
        CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

        Source = MakeShared<FMtoULiveLinkSource>(Port);
        SourceGuid = LiveLink->AddSource(Source.ToSharedRef());
        PreviousSource = MtoUSetActiveSource(Source);
        bSourceActive = true;
        Test.TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
        if (bPairActor)
        {
            Test.TestTrue(TEXT("the actor is paired with the Maya object"), PairLinkageTarget(Actor));
        }
        Hooks.Install();
        MtoUSetLinkageHooks(Hooks.Hooks);
        return Test.TestTrue(TEXT("source reaches listening state"),
            WaitForStatus(Source.ToSharedRef(), TEXT("Listening on")));
    }

    /** Places another Binding actor in the fixture's world. */
    AMtoULiveLinkActor* Place(UWorld* In = nullptr)
    {
        AMtoULiveLinkActor* NewActor = AddBoundActor(In ? *In : *World);
        if (NewActor)
        {
            Placed.Add(NewActor);
            NewActor->PostRegisterAllComponents();
        }
        return NewActor;
    }

    void Pump()
    {
        Source->Update();
        LiveLink->ForceTick();
    }

    /** True once a session's end reached the game thread (its identity is gone). */
    bool WaitSessionOver(double TimeoutSeconds = 5.0)
    {
        return PollUntil([this]()
        {
            Pump();
            return MtoUGetLinkageView().Identity.SessionId == 0
                && !Source->GetTimeControlView().bConnected;
        }, TimeoutSeconds);
    }

    TArray<uint8> InitPacket(const TCHAR* SetObjects = TEXT("[\"character\"]"),
        const TCHAR* ObjectId = FMtoUObjectIds::Character) const
    {
        return Packet(FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"%s\","
                 "\"set_revision\":1,\"space_revision\":1,\"set_objects\":%s,\"workflow\":\"animation\","
                 "\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
            ObjectId, SetObjects, *Bones));
    }

    bool HasSubject() const
    {
        for (const FLiveLinkSubjectKey& Key : LiveLink->GetSubjects(true, false))
        {
            if (Key.Source == SourceGuid)
            {
                return true;
            }
        }
        return false;
    }

    void Close()
    {
        MtoUSetLinkageHooks(FMtoULinkageHooks());
        if (bSourceActive)
        {
            for (const TWeakObjectPtr<AMtoULiveLinkActor>& Each : Placed)
            {
                if (Each.IsValid())
                {
                    MtoUClearLinkageTarget(*Each);
                }
            }
            MtoUSetActiveSource(PreviousSource);
            bSourceActive = false;
        }
        if (Source.IsValid())
        {
            Source->StopListener();
            if (LiveLink)
            {
                LiveLink->RemoveSource(Source.ToSharedRef());
            }
            Source.Reset();
        }
        if (World)
        {
            World->DestroyWorld(false);
            if (GEngine)
            {
                GEngine->DestroyWorldContext(World);
            }
            World = nullptr;
        }
        // Binding actors of a destroyed world stay discoverable until they are
        // collected, and the socket fixtures that run next count them.
        Placed.Reset();
        Actor = nullptr;
        CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    }
};

/**
 * Counts the warnings the linkage session logs while it lives. The counter is
 * atomic, so the device can take calls from any thread at once; the log
 * redirector then hands it every record on the logging thread, at the moment
 * it is logged. A device that cannot is buffered and, with a dedicated log
 * thread, receives its records later: a count read in between would miss them.
 */
class FMtoULinkageWarningCapture final : public FOutputDevice
{
public:
    FMtoULinkageWarningCapture() { GLog->AddOutputDevice(this); }
    ~FMtoULinkageWarningCapture() override { GLog->RemoveOutputDevice(this); }
    int32 Count() const { return Warnings.Load(); }

    virtual bool CanBeUsedOnMultipleThreads() const override { return true; }

    virtual void Serialize(
        const TCHAR* Message, ELogVerbosity::Type Verbosity, const FName& Category) override
    {
        if (Verbosity <= ELogVerbosity::Warning && Category == FName(TEXT("LogMtoULinkageSession")))
        {
            Warnings.IncrementExchange();
        }
    }

private:
    TAtomic<int32> Warnings{0};
};

/** One fake Maya connection to the fixture's source. */
struct FMtoUSessionEndMaya
{
    FMtoUSessionEndFixture& Fixture;
    FSocket* Socket = nullptr;
    FMtoULinkageReplyReader Reader;
    int32 SessionId = 0;

    explicit FMtoUSessionEndMaya(FMtoUSessionEndFixture& InFixture) : Fixture(InFixture) {}
    ~FMtoUSessionEndMaya() { Drop(); }
    FMtoUSessionEndMaya(const FMtoUSessionEndMaya&) = delete;
    FMtoUSessionEndMaya& operator=(const FMtoUSessionEndMaya&) = delete;

    // Maya hangs up, whatever Unreal still has in flight.
    void Drop()
    {
        DestroySocket(*Fixture.Sockets, Socket);
    }

    // Maya hangs up abortively: the connection is reset, not closed.
    void Reset()
    {
        if (Socket)
        {
            Socket->SetLinger(true, 0);
        }
        Drop();
    }
    void Pump() { Fixture.Pump(); }

    bool Send(const TArray<uint8>& Bytes) const
    {
        return Socket && SendBytes(*Socket, Bytes.GetData(), Bytes.Num());
    }

    bool ReadReply(const TCHAR* Type, TSharedPtr<FJsonObject>& Json)
    {
        TArray<uint8> Payload;
        return Socket && Reader.Next(*Socket, Type, Payload, [this]() { Pump(); }, 5.0)
            && JsonObjectFromBytes(Payload, Json);
    }

    bool SendGreeting(FAutomationTestBase& Test, const FString& Permit = FString())
    {
        Socket = ConnectLoopback(*Fixture.Sockets, Fixture.Port);
        return Test.TestNotNull(TEXT("Maya connects"), Socket)
            && Test.TestTrue(TEXT("the greeting is sent"), Send(LinkageHelloPacket(Permit)));
    }

    bool ReceiveGreeting(FAutomationTestBase& Test)
    {
        TSharedPtr<FJsonObject> Ack;
        if (!Test.TestTrue(TEXT("the greeting is answered"), ReadReply(TEXT("hello_ack"), Ack)))
        {
            return false;
        }
        SessionId = static_cast<int32>(Ack->GetNumberField(TEXT("session_id")));
        Test.TestFalse(TEXT("greeting alone requests no background updates"), Fixture.Source->GetTimeControlView().bConnected);
        return Test.TestTrue(TEXT("the greeting names one session"), SessionId >= 1);
    }

    /** Connects and greets; negotiates the character as well when asked. */
    bool Connect(FAutomationTestBase& Test, bool bNegotiate)
    {
        return SendGreeting(Test) && ReceiveGreeting(Test) && (!bNegotiate || Negotiate(Test));
    }

    TArray<uint8> RestartRequest(int32 SourceRevision) const
    {
        return Packet(FString::Printf(
            TEXT("{\"type\":\"restart_request\",\"session_id\":%d,\"source_revision\":%d,\"reason\":\"input_changed\"}"),
            SessionId, SourceRevision));
    }

    bool SendPrepared(int32 SourceRevision) const
    {
        return Send(Packet(FString::Printf(
            TEXT("{\"type\":\"restart_prepared\",\"session_id\":%d,\"source_revision\":%d}"),
            SessionId, SourceRevision)));
    }

    bool PrepareRestart(FAutomationTestBase& Test, int32 SourceRevision)
    {
        TSharedPtr<FJsonObject> State;
        if (!Test.TestTrue(TEXT("Maya receives ending"), ReadReply(TEXT("restart_state"), State))
            || !Test.TestEqual(TEXT("coordination starts with ending"), State->GetStringField(TEXT("state")), FString(TEXT("ending")))
            || !Test.TestEqual(TEXT("ending names the acknowledged session"),
                static_cast<int32>(State->GetNumberField(TEXT("session_id"))), SessionId))
        {
            return false;
        }
        return Test.TestTrue(TEXT("Maya prepares after receiving ending"), SendPrepared(SourceRevision));
    }

    bool FinishCoordination(FAutomationTestBase& Test, int32 SourceRevision, FString& Permit)
    {
        TSharedPtr<FJsonObject> State;
        if (!PrepareRestart(Test, SourceRevision)
            || !Test.TestTrue(TEXT("Maya receives permit state"), ReadReply(TEXT("restart_state"), State))
            || !Test.TestEqual(TEXT("the recovered session issues a permit"), State->GetStringField(TEXT("state")), FString(TEXT("permitted"))))
        {
            return false;
        }
        Permit = State->GetStringField(TEXT("restart_token"));
        return Test.TestFalse(TEXT("the permit has a token"), Permit.IsEmpty())
            && Test.TestTrue(TEXT("permitting closes the coordination TCP"), PeerClosed());
    }

    bool Negotiate(FAutomationTestBase& Test, const TCHAR* SetObjects = TEXT("[\"character\"]"))
    {
        const TArray<uint8> Init = Fixture.InitPacket(SetObjects);
        TArray<uint8> Payload;
        const bool bReady = Test.TestTrue(TEXT("init is sent"), SendBytes(*Socket, Init.GetData(), Init.Num()))
            && Test.TestTrue(TEXT("negotiation reaches ready"),
                Reader.Next(*Socket, TEXT("ready"), Payload, [this]() { Pump(); }, 5.0));
        Test.TestEqual(TEXT("background updates require the complete negotiated set"),
            Fixture.Source->GetTimeControlView().bConnected,
            bReady && FString(SetObjects) == TEXT("[\"character\"]"));
        return bReady;
    }

    /** Maya's confirmation of the transition Unreal started. */
    bool ConfirmLinkage(FAutomationTestBase& Test, int32 ModeRevision)
    {
        const TArray<uint8> Ready = Packet(FString::Printf(
            TEXT("{\"type\":\"mode\",\"session_id\":%d,\"mode_revision\":%d,\"mode\":\"linkage\","
                 "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"following\"}"),
            SessionId, ModeRevision));
        return Test.TestTrue(TEXT("Maya's mode statement is sent"),
                SendBytes(*Socket, Ready.GetData(), Ready.Num()))
            && Test.TestTrue(TEXT("Maya's confirmation opens the pose gate"), PollUntil([this]()
            {
                Pump();
                const FMtoULinkageView View = MtoUGetLinkageView();
                return View.Mode == TEXT("linkage") && !View.bTransitioning;
            }, 5.0));
    }

    /** True once the worker closed this connection. */
    bool PeerClosed(double TimeoutSeconds = 5.0, bool bPumpSource = true)
    {
        return Socket && PollUntil([this, bPumpSource]()
        {
            if (bPumpSource)
            {
                Pump();
            }
            uint8 Probe[1024];
            int32 Read = 0;
            return !Socket->Recv(Probe, UE_ARRAY_COUNT(Probe), Read);
        }, TimeoutSeconds);
    }

    /** True while the connection stays open for the whole window. */
    bool StaysOpen(double Seconds = 0.4)
    {
        return Socket && !PeerClosed(Seconds);
    }
};

/**
 * An explicit Refresh that fails at once: its start asks the boundary to end
 * the session, and the failure leaves the actor ready for the next one.
 */
void StartAndFailRefresh(AMtoULiveLinkActor& Actor)
{
    FMtoUPreviewReadinessTestAccess::Begin(Actor);
    FMtoUPreviewReadinessTestAccess::Fail(
        Actor, EMtoUPreviewBuildStage::Preflight, TEXT("test refresh"));
}

bool WaitForUnsentPermit(FMtoUSessionEndFixture& Fixture, uint64 SessionId, FMtoURestartOperation& Operation)
{
    return PollUntil([&]()
    {
        Fixture.Pump();
        Operation = FMtoURestartTestAccess::Operation(*Fixture.Source);
        return Operation.Phase == FMtoURestartOperation::EPhase::Permitted
            && Operation.OldSession == SessionId && Operation.ActiveSession == SessionId
            && Operation.bStatePending && !Operation.bPermitDelivered && !Operation.Token.IsEmpty()
            && FMtoURestartTestAccess::WorkerSession(*Fixture.Source) == SessionId;
    }, 2.0);
}

bool WaitForRestartMessages(FMtoULiveLinkSource& Source, int32 Count)
{
    return PollUntil([&]() { return FMtoURestartTestAccess::HandledMessages(Source) >= Count; }, 2.0);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSessionEndDisconnectTest,
    "MtoULiveLink.Linkage.SessionEnd.Disconnect",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSessionEndDisconnectTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this))
    {
        return false;
    }
    USkeletalMeshComponent* Display = F.Actor->GetSkeletalMeshComponent();
    TestTrue(TEXT("the display ticks on its own before linkage"), Display->IsComponentTickEnabled());

    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true))
    {
        return false;
    }
    FString Error;
    TestTrue(TEXT("linkage entry takes the writers over"), MtoURequestLinkageEnter(1, Error));
    if (!Maya.ConfirmLinkage(*this, 1))
    {
        return false;
    }
    F.Pump();
    const FMtoULinkageView Held = MtoUGetLinkageView();
    TestTrue(TEXT("the takeover is held in linkage mode"),
        Held.bTakeoverHeld && Held.Mode == TEXT("linkage")
        && Held.Identity.SessionId == Maya.SessionId);
    TestEqual(TEXT("the writers were taken over once"), F.Hooks.TakeOverCalls, 1);
    TestFalse(TEXT("linkage holds the display's own tick"), Display->IsComponentTickEnabled());
    TestTrue(TEXT("the session publishes its Live Link subject"), F.HasSubject());
    TestTrue(TEXT("the actor reports the live session"),
        F.Actor->GetConnectionState() == EMtoUConnectionState::Connected);
    const uint64 SessionId = static_cast<uint64>(Maya.SessionId);

    // The worker disconnect is one of the ways a session ends.
    Maya.Drop();
    TestTrue(TEXT("worker disconnect closes background demand before cleanup"),
        PollUntil([&]() { return !F.Source->GetTimeControlView().bConnected; }));
    TestTrue(TEXT("the disconnect reaches the end contract"), F.WaitSessionOver());
    TestEqual(TEXT("the borrowed writers were handed back once"), F.Hooks.RestoreCalls, 1);
    const FMtoULinkageView Ended = MtoUGetLinkageView();
    TestFalse(TEXT("the takeover is no longer held"), Ended.bTakeoverHeld);
    TestTrue(TEXT("the mode returns to realtime under Maya"),
        Ended.Mode == TEXT("realtime") && Ended.Control == TEXT("maya") && !Ended.bTransitioning);
    TestTrue(TEXT("the session identity is cleared"),
        Ended.Identity.SessionId == 0 && Ended.Identity.SetRevision == 0
        && Ended.Identity.ModeRevision == 0);
    TestTrue(TEXT("a restored takeover reports no residual"),
        Ended.RecoveryResidual.IsEmpty() && Ended.ErrorCode.IsEmpty()
        && Ended.Detail.Contains(TEXT("the linkage takeover was restored")));
    TestTrue(TEXT("the display's own tick is given back"), Display->IsComponentTickEnabled());
    F.LiveLink->ForceTick();
    TestFalse(TEXT("the session's Live Link subject is removed"), F.HasSubject());
    TestTrue(TEXT("the actor shows the true disconnected state"),
        F.Actor->GetConnectionState() == EMtoUConnectionState::Disconnected);
    TestTrue(TEXT("the actor knows its session ended"),
        F.Actor->GetLinkSessionState() == EMtoULinkSessionState::Ended);
    TestFalse(TEXT("the actor leaves the Live Link set"), F.Actor->IsInLiveLinkSet());

    // A second end of the same session changes nothing: no state text, no
    // hook, no packet.
    const FString StatusBefore = F.Source->GetSourceStatus().ToString();
    FMtoUSessionEndTestAccess::EndAgain(*F.Source, SessionId);
    FMtoUSessionEndTestAccess::QueueDisconnect(*F.Source, SessionId);
    F.Pump();
    TestEqual(TEXT("a second end restores nothing again"), F.Hooks.RestoreCalls, 1);
    TestEqual(TEXT("a second end takes nothing over"), F.Hooks.TakeOverCalls, 1);
    TestEqual(TEXT("a second end leaves the source status"),
        F.Source->GetSourceStatus().ToString(), StatusBefore);
    TestEqual(TEXT("a second end queues no reply"),
        FMtoUControlBudgetTestAccess::OutgoingQueued(*F.Source), 0);

    // Linkage cannot be entered for a session that is over.
    TestFalse(TEXT("entering linkage after the end is refused"), MtoURequestLinkageEnter(2, Error));
    TestEqual(TEXT("the refusal names the frozen code"),
        MtoUGetLinkageView().ErrorCode, FString(TEXT("LINKAGE_NOT_ACTIVE")));
    TestEqual(TEXT("the refused entry borrows no writer"), F.Hooks.TakeOverCalls, 1);
    // A mode message of the ended session still waiting in the intake is
    // dropped before it can borrow one.
    FMtoUSessionEndTestAccess::QueueModeLinkage(*F.Source, static_cast<int32>(SessionId), 5);
    TestFalse(TEXT("entering linkage behind a late mode message is refused"),
        MtoURequestLinkageEnter(2, Error));
    TestEqual(TEXT("the late mode message borrows no writer"), F.Hooks.TakeOverCalls, 1);
    TestEqual(TEXT("the late mode message returned its slot"),
        FMtoUSessionEndTestAccess::IncomingQueued(*F.Source), 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSessionEndResetMidReplyTest,
    "MtoULiveLink.Linkage.SessionEnd.ResetMidReply",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSessionEndResetMidReplyTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this))
    {
        return false;
    }
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true))
    {
        return false;
    }
    FString Error;
    TestTrue(TEXT("linkage entry takes the writers over"), MtoURequestLinkageEnter(1, Error));
    if (!Maya.ConfirmLinkage(*this, 1))
    {
        return false;
    }
    const uint64 SessionId = static_cast<uint64>(Maya.SessionId);

    // Replies far beyond what the socket buffers hold stay in flight, the
    // worker waiting for room to write the rest, for as long as Maya does not
    // read.
    constexpr int32 ReplyBytes = 1024 * 1024;
    constexpr int32 ReplyCount = 32;
    constexpr int64 InFlightBytes = int64(ReplyBytes) * ReplyCount;
    auto QueueInFlight = [&]()
    {
        for (int32 Index = 0; Index < ReplyCount; ++Index)
        {
            TArray<uint8> Reply;
            Reply.SetNumZeroed(ReplyBytes);
            FMtoUSessionEndTestAccess::QueueReply(*F.Source, SessionId, MoveTemp(Reply));
        }
    };
    auto ReplyInFlight = [&]()
    {
        PollUntil([&]() { F.Pump(); return false; }, 0.5);
        uint32 Arrived = 0;
        Maya.Socket->HasPendingData(Arrived);
        return Arrived > 0 && Arrived < static_cast<uint32>(InFlightBytes);
    };

    // A slow reader is waited for: the session survives the backpressure and
    // every reply arrives once Maya reads.
    QueueInFlight();
    TestTrue(TEXT("the replies are still in flight while Maya does not read"), ReplyInFlight());
    TestEqual(TEXT("a slow reader keeps its session"),
        static_cast<uint64>(MtoUGetLinkageView().Identity.SessionId), SessionId);
    int64 Received = 0;
    TestTrue(TEXT("every reply reaches the slow reader"), PollUntil([&]()
    {
        F.Pump();
        uint8 Buffer[65536];
        int32 Read = 0;
        while (Maya.Socket->Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read) && Read > 0)
        {
            Received += Read;
        }
        // Linkage replies queued meanwhile may follow them.
        return Received >= InFlightBytes;
    }, 10.0));
    AddInfo(FString::Printf(TEXT("the slow reader received %lld bytes"), Received));
    TestEqual(TEXT("the slow reader's session is still live"),
        static_cast<uint64>(MtoUGetLinkageView().Identity.SessionId), SessionId);

    // Maya resets the connection while the next replies are in flight: the
    // worker leaves them and ends the session by the end contract.
    QueueInFlight();
    TestTrue(TEXT("the next replies are in flight at the reset"), ReplyInFlight());
    Maya.Reset();
    TestTrue(TEXT("the reset mid reply reaches the end contract"), F.WaitSessionOver());
    PollUntil([&]() { F.Pump(); return false; }, 0.2);
    TestEqual(TEXT("the borrowed writers were handed back once"), F.Hooks.RestoreCalls, 1);
    const FMtoULinkageView Ended = MtoUGetLinkageView();
    TestFalse(TEXT("the takeover is no longer held"), Ended.bTakeoverHeld);
    TestTrue(TEXT("the session identity is cleared"),
        Ended.Identity.SessionId == 0 && Ended.Identity.SetRevision == 0
        && Ended.Identity.ModeRevision == 0);
    TestTrue(TEXT("the actor shows the true disconnected state"),
        F.Actor->GetConnectionState() == EMtoUConnectionState::Disconnected);

    // The worker is free again: the next Maya is accepted and greeted.
    FMtoUSessionEndMaya Next(F);
    TestTrue(TEXT("the next Maya is accepted after the reset"), Next.Connect(*this, false));
    TestTrue(TEXT("the next Maya opens a new session"),
        static_cast<uint64>(Next.SessionId) > SessionId);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSessionEndSourceRemovedTest,
    "MtoULiveLink.Linkage.SessionEnd.SourceRemoved",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSessionEndSourceRemovedTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this))
    {
        return false;
    }
    USkeletalMeshComponent* Display = F.Actor->GetSkeletalMeshComponent();
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true))
    {
        return false;
    }
    FString Error;
    TestTrue(TEXT("linkage entry takes the writers over"), MtoURequestLinkageEnter(1, Error));
    if (!Maya.ConfirmLinkage(*this, 1))
    {
        return false;
    }
    F.Pump();
    TestTrue(TEXT("the takeover is held"), MtoUGetLinkageView().bTakeoverHeld);
    TestFalse(TEXT("linkage holds the display's own tick"), Display->IsComponentTickEnabled());
    TestTrue(TEXT("the session publishes its Live Link subject"), F.HasSubject());

    // Removing the source in the Live Link window (or closing the editor)
    // asks it to shut down.
    const int32 QueuedBeforeShutdown = FMtoUControlBudgetTestAccess::OutgoingQueued(*F.Source);
    TestTrue(TEXT("the source accepts the shutdown"), F.Source->RequestSourceShutdown());
    TestFalse(TEXT("source shutdown releases background updates"), F.Source->GetTimeControlView().bConnected);
    // Nothing updates a removed source any more, so the shutdown itself must
    // have run the end contract: no Update runs before the checks below.
    TestTrue(TEXT("the connection is closed"), Maya.PeerClosed(5.0, false));
    TestEqual(TEXT("the borrowed writers were handed back once"), F.Hooks.RestoreCalls, 1);
    const FMtoULinkageView Ended = MtoUGetLinkageView();
    TestFalse(TEXT("the takeover is no longer held"), Ended.bTakeoverHeld);
    TestTrue(TEXT("the mode returns to realtime under Maya"),
        Ended.Mode == TEXT("realtime") && Ended.Control == TEXT("maya") && !Ended.bTransitioning);
    TestEqual(TEXT("the session identity is cleared"), Ended.Identity.SessionId, 0);
    TestTrue(TEXT("a restored takeover reports no residual"),
        Ended.RecoveryResidual.IsEmpty() && Ended.ErrorCode.IsEmpty());
    TestTrue(TEXT("the display's own tick is given back"), Display->IsComponentTickEnabled());
    TestTrue(TEXT("the actor shows the true disconnected state"),
        F.Actor->GetConnectionState() == EMtoUConnectionState::Error
            && F.Actor->GetConnectionDetail().Contains(TEXT("SUBJECT_CHANGED")));
    TestTrue(TEXT("the actor knows its session ended"),
        F.Actor->GetLinkSessionState() == EMtoULinkSessionState::Ended);
    TestFalse(TEXT("the actor leaves the Live Link set"), F.Actor->IsInLiveLinkSet());
    // The shutdown answers nobody: it queues nothing for the dead connection.
    TestTrue(TEXT("the shutdown queues no reply"),
        FMtoUControlBudgetTestAccess::OutgoingQueued(*F.Source) <= QueuedBeforeShutdown);
    // The disconnect notice the stopped worker leaves behind is absorbed.
    F.Source->Update();
    TestEqual(TEXT("the worker's own notice restores nothing again"), F.Hooks.RestoreCalls, 1);
    TestEqual(TEXT("the worker's own notice leaves the session cleared"),
        MtoUGetLinkageView().Identity.SessionId, 0);
    // The Live Link client removes the source's subjects itself.
    F.LiveLink->RemoveSource(F.Source.ToSharedRef());
    TestTrue(TEXT("removing the source removes its subject"), PollUntil([&F]()
    {
        F.LiveLink->ForceTick();
        return !F.HasSubject();
    }, 5.0));

    // The shutdown can come twice (the source is removed, then destroyed).
    F.Source->StopListener();
    TestEqual(TEXT("a second shutdown restores nothing again"), F.Hooks.RestoreCalls, 1);
    TestEqual(TEXT("a second shutdown takes nothing over"), F.Hooks.TakeOverCalls, 1);
    Maya.Drop();
    F.Close();

    // ---- the editor closes -------------------------------------------------
    // Its module detaches the linkage hooks (after handing the writers back)
    // before the source shuts down, so the source ends a session whose
    // takeover is still recorded with no hook left to call.
    FMtoUSessionEndFixture Closing;
    ON_SCOPE_EXIT { Closing.Close(); };
    if (!Closing.Open(*this))
    {
        return false;
    }
    FMtoUSessionEndMaya ClosingMaya(Closing);
    if (!ClosingMaya.Connect(*this, true))
    {
        return false;
    }
    FString ClosingError;
    TestTrue(TEXT("linkage entry takes the writers over"), MtoURequestLinkageEnter(1, ClosingError));
    if (!ClosingMaya.ConfirmLinkage(*this, 1))
    {
        return false;
    }
    TestTrue(TEXT("the takeover is held"), MtoUGetLinkageView().bTakeoverHeld);
    MtoUSetLinkageHooks(FMtoULinkageHooks());
    FMtoULinkageWarningCapture Warnings;
    TestTrue(TEXT("the source accepts the shutdown"), Closing.Source->RequestSourceShutdown());
    const FMtoULinkageView Closed = MtoUGetLinkageView();
    TestEqual(TEXT("the closed editor holds no session"), Closed.Identity.SessionId, 0);
    TestTrue(TEXT("the closed editor holds no takeover and no residual"),
        !Closed.bTakeoverHeld && Closed.RecoveryResidual.IsEmpty() && Closed.ErrorCode.IsEmpty()
        && Closed.Mode == TEXT("realtime"));
    TestEqual(TEXT("no hook was left to call"), Closing.Hooks.RestoreCalls, 0);
    TestTrue(TEXT("the actor shows the true disconnected state"),
        Closing.Actor->GetConnectionState() == EMtoUConnectionState::Error
        && Closing.Actor->GetConnectionDetail().Contains(TEXT("SUBJECT_CHANGED"))
        && Closing.Actor->GetLinkSessionState() == EMtoULinkSessionState::Ended);
    TestTrue(TEXT("the source retains the observed subject stop"),
        Closing.Source->GetSourceStatus().ToString().Contains(TEXT("SUBJECT_CHANGED")));
    TestEqual(TEXT("ending a session without hooks logs no warning"), Warnings.Count(), 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSessionEndGreetingPhaseTest,
    "MtoULiveLink.Linkage.SessionEnd.GreetingPhase",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSessionEndGreetingPhaseTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this))
    {
        return false;
    }
    // Only Maya's greeting arrived: the linkage session holds the session
    // identity, the game thread negotiated nothing yet. The editor can already
    // take the paired target over.
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, false))
    {
        return false;
    }
    FString Error;
    TestTrue(TEXT("linkage entry takes the writers over before any init"),
        MtoURequestLinkageEnter(1, Error));
    F.Pump();
    const FMtoULinkageView Greeted = MtoUGetLinkageView();
    TestTrue(TEXT("the takeover is held by the greeted session"),
        Greeted.bTakeoverHeld && Greeted.Identity.SessionId == Maya.SessionId);
    const uint64 SessionId = static_cast<uint64>(Maya.SessionId);

    Maya.Drop();
    TestTrue(TEXT("the disconnect reaches the end contract"), F.WaitSessionOver());
    TestEqual(TEXT("the writers the greeting phase borrowed were handed back"),
        F.Hooks.RestoreCalls, 1);
    const FMtoULinkageView Ended = MtoUGetLinkageView();
    TestFalse(TEXT("the takeover is no longer held"), Ended.bTakeoverHeld);
    TestTrue(TEXT("the mode returns to realtime under Maya"),
        Ended.Mode == TEXT("realtime") && Ended.Control == TEXT("maya"));
    TestTrue(TEXT("the greeting phase leaves no residual"),
        Ended.RecoveryResidual.IsEmpty() && Ended.ErrorCode.IsEmpty());

    // A second end of the same session changes nothing.
    const FString StatusBefore = F.Source->GetSourceStatus().ToString();
    FMtoUSessionEndTestAccess::EndAgain(*F.Source, SessionId);
    FMtoUSessionEndTestAccess::QueueDisconnect(*F.Source, SessionId);
    F.Pump();
    TestEqual(TEXT("a second end restores nothing again"), F.Hooks.RestoreCalls, 1);
    TestEqual(TEXT("a second end leaves the source status"),
        F.Source->GetSourceStatus().ToString(), StatusBefore);

    // The next connection finds nothing left over from the greeting phase.
    FMtoUSessionEndMaya Next(F);
    if (!Next.Connect(*this, false))
    {
        return false;
    }
    const FMtoULinkageView Again = MtoUGetLinkageView();
    TestTrue(TEXT("the next session starts clean"),
        Again.Identity.SessionId == Next.SessionId && !Again.bTakeoverHeld
        && Again.RecoveryResidual.IsEmpty() && Again.ErrorCode.IsEmpty());
    TestEqual(TEXT("the next session restores nothing it did not borrow"), F.Hooks.RestoreCalls, 1);

    // Removing the source in the greeting phase hands the writers back too.
    TestTrue(TEXT("linkage entry takes the writers over again"),
        MtoURequestLinkageEnter(1, Error));
    const int32 QueuedBeforeShutdown = FMtoUControlBudgetTestAccess::OutgoingQueued(*F.Source);
    F.Source->StopListener();
    TestEqual(TEXT("the removed source handed the writers back"), F.Hooks.RestoreCalls, 2);
    const FMtoULinkageView Removed = MtoUGetLinkageView();
    TestTrue(TEXT("the removed source holds no session"),
        Removed.Identity.SessionId == 0 && !Removed.bTakeoverHeld);
    TestTrue(TEXT("the removed source queues no reply"),
        FMtoUControlBudgetTestAccess::OutgoingQueued(*F.Source) <= QueuedBeforeShutdown);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSessionEndResidualTest,
    "MtoULiveLink.Linkage.SessionEnd.RecoveryResidual",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSessionEndResidualTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // The failed restore is reported once, when the session ends; a later
    // session carries that report without logging it again.
    AddExpectedMessagePlain(TEXT("could not be restored"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 1);
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this))
    {
        return false;
    }
    F.Hooks.bRestoreSucceeds = false;
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true))
    {
        return false;
    }
    FString Error;
    TestTrue(TEXT("linkage entry takes the writers over"), MtoURequestLinkageEnter(1, Error));
    if (!Maya.ConfirmLinkage(*this, 1))
    {
        return false;
    }
    Maya.Drop();
    TestTrue(TEXT("the disconnect reaches the end contract"), F.WaitSessionOver());
    TestEqual(TEXT("the editor was asked to hand the writers back"), F.Hooks.RestoreCalls, 1);

    const FMtoULinkageView Ended = MtoUGetLinkageView();
    TestEqual(TEXT("the view keeps the refusal code"), Ended.ErrorCode, FString(TEXT("RECOVERY_REFUSED")));
    TestEqual(TEXT("the view names what could not be restored"),
        Ended.RecoveryResidual, F.Hooks.RestoreResidual);
    TestFalse(TEXT("a failed restore is not reported as restored"),
        Ended.bWritersRestored || Ended.Detail.Contains(TEXT("the linkage takeover was restored")));
    TestFalse(TEXT("the takeover is no longer borrowed"), Ended.bTakeoverHeld);
    TestEqual(TEXT("the session identity is cleared"), Ended.Identity.SessionId, 0);
    TestTrue(TEXT("the actor reports the error"),
        F.Actor->GetConnectionState() == EMtoUConnectionState::Error
        && F.Actor->GetConnectionDetail() == F.Hooks.RestoreResidual);
    TestTrue(TEXT("the source status names the residual"),
        F.Source->GetSourceStatus().ToString().Contains(F.Hooks.RestoreResidual));
    TestTrue(TEXT("the actor leaves the Live Link set"), !F.Actor->IsInLiveLinkSet());

    // The next session is told: its view keeps the residual instead of
    // starting as if nothing had been left behind.
    FMtoUSessionEndMaya Next(F);
    if (!Next.Connect(*this, true))
    {
        return false;
    }
    const FMtoULinkageView Carried = MtoUGetLinkageView();
    TestTrue(TEXT("the next session starts with the report"),
        Carried.Identity.SessionId == Next.SessionId
        && Carried.ErrorCode == TEXT("RECOVERY_REFUSED")
        && Carried.RecoveryResidual == F.Hooks.RestoreResidual);

    // Once the editor hands the writers back, the report is closed.
    F.Hooks.bRestoreSucceeds = true;
    TestTrue(TEXT("linkage entry takes the writers over again"), MtoURequestLinkageEnter(1, Error));
    if (!Next.ConfirmLinkage(*this, 1))
    {
        return false;
    }
    const bool bPreviewEnded = MtoURequestLinkageLeave(TEXT("end"), 2, Error);
    TestTrue(*FString::Printf(TEXT("ending the preview hands the writers back (%s)"), *Error),
        bPreviewEnded);
    const FMtoULinkageView Closed = MtoUGetLinkageView();
    TestTrue(TEXT("a restored takeover closes the report"),
        Closed.RecoveryResidual.IsEmpty() && Closed.ErrorCode.IsEmpty() && Closed.bWritersRestored);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSessionEndLinkageSessionTest,
    "MtoULiveLink.Linkage.SessionEnd.LinkageSession",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSessionEndLinkageSessionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // BeginSession of the failed hand-back (1), EndSession of the second
    // failure (2) and the EndSession that follows the failed leave (3); the
    // sessions that carry a report on do not log it again.
    AddExpectedMessagePlain(TEXT("could not be restored"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 3);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World || !GEngine)
    {
        return false;
    }
    FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
    WorldContext.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = AddBoundActor(*World);
    TestNotNull(TEXT("placed binding actor is created"), Actor);
    if (!Actor)
    {
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        return false;
    }
    Actor->PostRegisterAllComponents();

    FMtoULinkageSession Session;
    int32 Sent = 0;
    Session.SendReply = [&Sent](TArray<uint8>&&, bool) { ++Sent; };
    FMtoULinkageTestHooks Hooks;
    Hooks.Install();
    Session.SetHooks(Hooks.Hooks);
    FString PairError;
    FString PairCode;
    TestTrue(TEXT("the actor is paired"), Session.PairTarget(*Actor, TEXT("character"), PairError, PairCode));
    FString Error;
    FString Code;

    // ---- a new session finds the writers an earlier one still borrows -----
    Session.BeginSession(1);
    TestTrue(TEXT("session 1 takes the writers over"), Session.RequestEnter(1, Error, Code));
    TestTrue(TEXT("session 1 holds the takeover"), Session.GetView().bTakeoverHeld);
    Session.BeginSession(2);
    TestEqual(TEXT("the new session handed the borrowed writers back first"), Hooks.RestoreCalls, 1);
    FMtoULinkageView View = Session.GetView();
    TestTrue(TEXT("the new session starts clean after a good hand-back"),
        View.Identity.SessionId == 2 && !View.bTakeoverHeld && View.Mode == TEXT("realtime")
        && View.RecoveryResidual.IsEmpty() && View.ErrorCode.IsEmpty());

    // ---- a hand-back that fails is reported to the new session ------------
    Hooks.bRestoreSucceeds = false;
    TestTrue(TEXT("session 2 takes the writers over"), Session.RequestEnter(1, Error, Code));
    Session.BeginSession(3);
    TestEqual(TEXT("the new session asked the editor again"), Hooks.RestoreCalls, 2);
    View = Session.GetView();
    TestTrue(TEXT("the reset did not erase the report"),
        View.Identity.SessionId == 3 && View.ErrorCode == TEXT("RECOVERY_REFUSED")
        && View.RecoveryResidual == Hooks.RestoreResidual && !View.bWritersRestored
        && !View.bTakeoverHeld);
    Session.BeginSession(4);
    View = Session.GetView();
    TestTrue(TEXT("a report nobody resolved reaches the next session too"),
        View.Identity.SessionId == 4 && View.ErrorCode == TEXT("RECOVERY_REFUSED")
        && View.RecoveryResidual == Hooks.RestoreResidual);
    TestEqual(TEXT("the carried report asks the editor for nothing more"), Hooks.RestoreCalls, 2);

    // ---- the end of a session clears its identity -------------------------
    Hooks.bRestoreSucceeds = true;
    TestTrue(TEXT("session 4 takes the writers over"), Session.RequestEnter(1, Error, Code));
    Session.EndSession();
    View = Session.GetView();
    TestEqual(TEXT("the end restored the writers"), Hooks.RestoreCalls, 3);
    TestTrue(TEXT("the end clears the identity and the mode"),
        View.Identity.SessionId == 0 && View.Identity.SetRevision == 0
        && View.Identity.ModeRevision == 0 && View.Mode == TEXT("realtime")
        && View.Control == TEXT("maya") && !View.bTransitioning && !View.bTakeoverHeld);
    TestTrue(TEXT("a restored takeover leaves no report"),
        View.RecoveryResidual.IsEmpty() && View.Detail.Contains(TEXT("the linkage takeover was restored")));
    const int32 TakeOversBefore = Hooks.TakeOverCalls;
    TestFalse(TEXT("an ended session cannot be entered"), Session.RequestEnter(9, Error, Code));
    TestEqual(TEXT("the refusal names the frozen code"), Code, FString(TEXT("LINKAGE_NOT_ACTIVE")));
    TestEqual(TEXT("the refused entry borrows no writer"), Hooks.TakeOverCalls, TakeOversBefore);

    // ---- an end whose restore fails keeps the report ----------------------
    Hooks.bRestoreSucceeds = false;
    Session.BeginSession(5);
    TestTrue(TEXT("session 5 takes the writers over"), Session.RequestEnter(1, Error, Code));
    Session.EndSession();
    View = Session.GetView();
    TestEqual(TEXT("the end kept the refusal code"), View.ErrorCode, FString(TEXT("RECOVERY_REFUSED")));
    TestEqual(TEXT("the end names what could not be restored"), View.RecoveryResidual, Hooks.RestoreResidual);
    TestFalse(TEXT("the end does not claim a restore"),
        View.bWritersRestored || View.Detail.Contains(TEXT("the linkage takeover was restored")));
    TestEqual(TEXT("the end clears the identity"), View.Identity.SessionId, 0);

    // ---- an end request belongs to the session whose restore failed -------
    Session.BeginSession(6);
    TestTrue(TEXT("session 6 takes the writers over"), Session.RequestEnter(1, Error, Code));
    FMtoULeaveLinkageMessage Leave;
    Leave.SessionId = 6;
    Leave.ModeRevision = 2;
    Leave.Target = TEXT("end");
    Session.NoteLeaveLinkage(Leave, 0.0);
    TestEqual(TEXT("a failed restore asks to end its own session"), Session.ConsumeSessionEndRequest(), 6);
    TestEqual(TEXT("the request is consumed once"), Session.ConsumeSessionEndRequest(), 0);
    Hooks.bRestoreSucceeds = false;
    TestTrue(TEXT("session 6 takes the writers over again"), Session.RequestEnter(3, Error, Code));
    Leave.ModeRevision = 4;
    Session.NoteLeaveLinkage(Leave, 0.0);
    Session.EndSession();
    Session.BeginSession(7);
    TestEqual(TEXT("an ended session's request never reaches the next one"),
        Session.ConsumeSessionEndRequest(), 0);

    Session.SetHooks(FMtoULinkageHooks());
    Session.ClearTarget(*Actor);
    World->DestroyWorld(false);
    GEngine->DestroyWorldContext(World);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURealtimeMetricsWireTest,
    "MtoULiveLink.Source.RealtimeMetricsWire",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURealtimeMetricsWireTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture Fixture;
    ON_SCOPE_EXIT { Fixture.Close(); };
    if (!Fixture.Open(*this))
    {
        return false;
    }
    const auto NoSnapshot = [this](FMtoUSessionEndMaya& Maya, const TCHAR* Label)
    {
        TArray<uint8> Payload;
        TestFalse(Label, Maya.Reader.Next(*Maya.Socket, TEXT("realtime_metrics"),
            Payload, [&]() { Maya.Pump(); }, 1.1));
    };
    const auto ReadSnapshot = [this](FMtoUSessionEndMaya& Maya, int32 Revision)
    {
        TSharedPtr<FJsonObject> Snapshot;
        if (TestTrue(TEXT("Maya receives a realtime metrics snapshot"),
            Maya.ReadReply(TEXT("realtime_metrics"), Snapshot)))
        {
            TestEqual(TEXT("snapshot belongs to this session"),
                Snapshot->GetNumberField(TEXT("session_id")), static_cast<double>(Maya.SessionId));
            TestEqual(TEXT("snapshot belongs to the active set"),
                Snapshot->GetNumberField(TEXT("set_revision")), static_cast<double>(Revision));
            TestTrue(TEXT("editor FPS is a nonnegative count"), Snapshot->GetNumberField(TEXT("editor_fps")) >= 0.0);
            TestFalse(TEXT("an unmeasured apply time is omitted"), Snapshot->HasField(TEXT("apply_ms")));
        }
    };
    const auto GreetWithMetrics = [this, &Fixture](FMtoUSessionEndMaya& Maya)
    {
        Maya.Socket = ConnectGreetedLoopback(*Fixture.Sockets, Fixture.Port, true);
        TSharedPtr<FJsonObject> Ack;
        if (!TestNotNull(TEXT("the client offering metrics connects"), Maya.Socket)
            || !TestTrue(TEXT("the enabled greeting is answered"), Maya.ReadReply(TEXT("hello_ack"), Ack)))
        {
            return false;
        }
        Maya.SessionId = static_cast<int32>(Ack->GetNumberField(TEXT("session_id")));
        TestTrue(TEXT("both peers support metrics"),
            Ack->GetObjectField(TEXT("capabilities"))->GetBoolField(TEXT("realtime_metrics")));
        TestEqual(TEXT("greeting reports the running Unreal Editor build"),
            Ack->GetStringField(TEXT("ue_host_version")), FEngineVersion::Current().ToString());
        TestEqual(TEXT("greeting reports the loaded plugin descriptor version"),
            Ack->GetStringField(TEXT("ue_plugin_version")), FMtoUProtocol::PluginVersionName());
        TestEqual(TEXT("greeting reports the live protocol version"),
            Ack->GetNumberField(TEXT("version")), static_cast<double>(FMtoUProtocol::Version));
        return true;
    };

    {
        FMtoUSessionEndMaya Legacy(Fixture);
        if (!Legacy.SendGreeting(*this))
        {
            return false;
        }
        TSharedPtr<FJsonObject> Ack;
        if (!TestTrue(TEXT("the previous greeting is answered"), Legacy.ReadReply(TEXT("hello_ack"), Ack)))
        {
            return false;
        }
        TestFalse(TEXT("an old Maya never negotiates metrics"),
            Ack->GetObjectField(TEXT("capabilities"))->HasField(TEXT("realtime_metrics")));
        if (!Legacy.Negotiate(*this))
        {
            return false;
        }
        NoSnapshot(Legacy, TEXT("Ready alone does not send an unknown message to old Maya"));
    }
    TestTrue(TEXT("the previous session ends"), Fixture.WaitSessionOver());

    AMtoULiveLinkActor* Secondary = Fixture.Place();
    if (!TestNotNull(TEXT("a secondary binding is placed"), Secondary)
        || !TestTrue(TEXT("the secondary binding is paired"), PairLinkageTarget(Secondary, TEXT("secondary"))))
    {
        return false;
    }
    int32 PreviousSession = 0;
    {
        FMtoUSessionEndMaya Maya(Fixture);
        if (!GreetWithMetrics(Maya))
        {
            return false;
        }
        PreviousSession = Maya.SessionId;
        const TCHAR* Set = TEXT("[\"character\",\"secondary\"]");
        const TArray<uint8> PrimaryInit = Fixture.InitPacket(Set);
        const TArray<uint8> SecondaryInit = Fixture.InitPacket(Set, FMtoUObjectIds::Secondary);
        NoSnapshot(Maya, TEXT("only greeting does not start telemetry"));
        TSharedPtr<FJsonObject> Reply;
        if (!TestTrue(TEXT("primary init queued"), Maya.Send(PrimaryInit))
            || !TestTrue(TEXT("primary becomes ready"), Maya.ReadReply(TEXT("ready"), Reply)))
        {
            return false;
        }
        NoSnapshot(Maya, TEXT("an incomplete object set does not send telemetry"));
        if (!TestTrue(TEXT("secondary init queued"), Maya.Send(SecondaryInit))
            || !TestTrue(TEXT("secondary becomes ready"), Maya.ReadReply(TEXT("ready"), Reply)))
        {
            return false;
        }
        TestFalse(TEXT("no snapshot precedes the complete Ready set"),
            Maya.Reader.OtherTypes.Contains(TEXT("realtime_metrics")));
        ReadSnapshot(Maya, 1);

        FString Error;
        if (!TestTrue(TEXT("Unreal starts Sequence linkage"), Fixture.Source->RequestLinkageEnter(1, Error))
            || !TestTrue(TEXT("Maya receives Sequence authority"), Maya.ReadReply(TEXT("mode_state"), Reply)))
        {
            return false;
        }
        const int32 EnterRevision = static_cast<int32>(Reply->GetNumberField(TEXT("mode_revision")));
        TestTrue(TEXT("Maya confirms Sequence authority"), Maya.ConfirmLinkage(*this, EnterRevision));
        TestTrue(TEXT("Unreal acknowledges active Sequence authority"), Maya.ReadReply(TEXT("mode_state"), Reply));
        NoSnapshot(Maya, TEXT("Sequence authority does not send realtime metrics"));
        const int32 LeaveRevision = EnterRevision + 1;
        TestTrue(TEXT("linkage exit sent"), Maya.Send(Packet(FString::Printf(
            TEXT("{\"type\":\"leave_linkage\",\"session_id\":%d,\"mode_revision\":%d,\"target\":\"end\",\"detail\":\"\"}"),
            Maya.SessionId, LeaveRevision))));
        TestTrue(TEXT("Maya receives realtime authority again"), Maya.ReadReply(TEXT("mode_state"), Reply));
        ReadSnapshot(Maya, 1);

        TestTrue(TEXT("secondary removal sent"), Maya.Send(Packet(FString::Printf(
            TEXT("{\"type\":\"remove_object\",\"session_id\":%d,\"object_id\":\"secondary\",\"set_revision\":2,\"detail\":\"\"}"),
            Maya.SessionId))));
        TestTrue(TEXT("secondary removal confirmed before another snapshot"), Maya.ReadReply(TEXT("object_removed"), Reply));
        ReadSnapshot(Maya, 2);

        TestTrue(TEXT("cache upload without a separate entry sent"), Maya.Send(Packet(
            TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":24,"
                 "\"start_frame\":1,\"end_frame\":1,\"frame_count\":1,\"payload_size\":256}"))));
        TestTrue(TEXT("cached playback holds the connection"), PollUntil([&]()
        {
            Maya.Pump();
            return Fixture.Source->GetTimeControlView().Authority == EMtoUTimeAuthority::Cache;
        }));
        NoSnapshot(Maya, TEXT("cached playback does not send realtime metrics"));
        TestTrue(TEXT("cache clear sent"), Maya.Send(Packet(TEXT("{\"type\":\"cache_clear\",\"clear_id\":1}"))));
        TestTrue(TEXT("cache clear acknowledged before metrics resume"), Maya.ReadReply(TEXT("cache_cleared"), Reply));
        ReadSnapshot(Maya, 2);
    }
    TestTrue(TEXT("the metrics session ends"), Fixture.WaitSessionOver());
    FMtoUSessionEndMaya Next(Fixture);
    if (!GreetWithMetrics(Next) || !Next.Negotiate(*this))
    {
        return false;
    }
    TestTrue(TEXT("reconnect obtains a new session identity"), Next.SessionId != PreviousSession);
    ReadSnapshot(Next, 1);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSessionEndRequestIdentityTest,
    "MtoULiveLink.Source.SessionEndRequest.Identity",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSessionEndRequestIdentityTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this))
    {
        return false;
    }
    FMtoUSessionEndProbe Ends;

    // ---- no session is current: the request leaves nothing behind ---------
    AMtoULiveLinkActor* Idle = F.Place();
    TestNotNull(TEXT("another binding actor is placed"), Idle);
    StartAndFailRefresh(*F.Actor);
    StartAndFailRefresh(*Idle);
    TestTrue(TEXT("the refreshes asked the boundary"),
        Ends.RequestedSince(0, *F.Actor) && Ends.RequestedSince(0, *Idle));

    // ---- a negotiated session ends for its participating actor only -------
    {
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, true))
        {
            return false;
        }
        TestTrue(TEXT("requests made earlier left nothing that ends this session"), Maya.StaysOpen());
        TestTrue(TEXT("the participating actor streams"),
            F.Actor->GetConnectionState() == EMtoUConnectionState::Connected);

        // Placing a Binding actor, refreshing and deleting actors that take no
        // part keep the session.
        AMtoULiveLinkActor* Newcomer = F.Place();
        TestNotNull(TEXT("a new binding actor is placed"), Newcomer);
        TestTrue(TEXT("placing a new actor keeps the session"), Maya.StaysOpen());
        StartAndFailRefresh(*Newcomer);
        TestTrue(TEXT("refreshing an actor that takes no part keeps the session"), Maya.StaysOpen());
        Idle->NotifyBindingInputsChanged();
        Newcomer->NotifySourceAssetChanged(
            Newcomer->GetBinding() ? Newcomer->GetBinding()->SkeletalMesh.Get() : nullptr, TEXT("test"));
        TestTrue(TEXT("changing the inputs of an actor that takes no part keeps the session"),
            Maya.StaysOpen());
        Newcomer->Destroy();
        Idle->Destroy();
        TestTrue(TEXT("deleting actors that take no part keeps the session"), Maya.StaysOpen());
        TestTrue(TEXT("the session identity is untouched"),
            MtoUGetLinkageView().Identity.SessionId == Maya.SessionId
            && F.Actor->GetConnectionState() == EMtoUConnectionState::Connected);

        // A world that holds none of the participating actors unloads.
        UWorld* OtherWorld = UWorld::CreateWorld(EWorldType::Editor, false);
        TestNotNull(TEXT("another editor world is created"), OtherWorld);
        if (OtherWorld)
        {
            TestNotNull(TEXT("it holds a binding actor"), F.Place(OtherWorld));
            MtoUNotifyEditorWorldCleanup(OtherWorld, true, true);
            TestTrue(TEXT("unloading a world of non-participating actors keeps the session"),
                Maya.StaysOpen());
            OtherWorld->DestroyWorld(false);
        }

        // The same operation on the participating actor ends the session.
        const int32 Mark = Ends.Count();
        StartAndFailRefresh(*F.Actor);
        TestTrue(TEXT("refreshing the participating actor asked the boundary"),
            Ends.RequestedSince(Mark, *F.Actor));
        TestTrue(TEXT("refreshing the participating actor ends the session"), Maya.PeerClosed());
        TestTrue(TEXT("the end reaches the game thread"), F.WaitSessionOver());
        TestTrue(TEXT("the participating actor shows the true disconnected state"),
            F.Actor->GetConnectionState() == EMtoUConnectionState::Disconnected);
    }

    // ---- deleting the participating actor ends it too ---------------------
    AMtoULiveLinkActor* Second = F.Place();
    TestNotNull(TEXT("a second participating actor is placed"), Second);
    MtoUClearLinkageTarget(*F.Actor);
    TestTrue(TEXT("the second actor is paired instead"), PairLinkageTarget(Second));
    {
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, true))
        {
            return false;
        }
        TestTrue(TEXT("the session streams the paired actor"),
            Second->GetConnectionState() == EMtoUConnectionState::Connected);
        TestTrue(TEXT("the unpaired actor takes no part"), F.Actor->GetConnectionState() != EMtoUConnectionState::Connected);
        F.Actor->NotifyBindingInputsChanged();
        TestTrue(TEXT("changing an actor outside the set keeps the session"), Maya.StaysOpen());
        Second->Destroy();
        TestTrue(TEXT("deleting the participating actor ends the session"), Maya.PeerClosed());
        TestTrue(TEXT("the end reaches the game thread"), F.WaitSessionOver());
    }

    // ---- a world unload ends the session of its participating actor -------
    TestTrue(TEXT("the first actor is paired again"), PairLinkageTarget(F.Actor));
    {
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, true))
        {
            return false;
        }
        MtoUNotifyEditorWorldCleanup(F.World, true, true);
        TestFalse(TEXT("world cleanup synchronously releases background updates"),
            F.Source->GetTimeControlView().bConnected);
        TestTrue(TEXT("unloading the participating actor's world ends the session"), Maya.PeerClosed());
        TestTrue(TEXT("the end reaches the game thread"), F.WaitSessionOver());
    }

    // ---- greeting pins subjects even before the complete set is Ready ----
    {
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, false))
        {
            return false;
        }
        TestTrue(TEXT("the primary of a two-object set negotiates"),
            Maya.Negotiate(*this, TEXT("[\"character\",\"secondary\"]")));
        TestTrue(TEXT("the set is not complete yet"), Maya.StaysOpen(0.2));
        AMtoULiveLinkActor* Outsider = F.Place();
        TestNotNull(TEXT("an actor that takes no part is placed"), Outsider);
        TestTrue(TEXT("unrelated actor construction leaves pinned negotiation alone"), Maya.StaysOpen());
        StartAndFailRefresh(*F.Actor);
        TestTrue(TEXT("refreshing the actual pinned subject ends negotiation"), Maya.PeerClosed());
        TestTrue(TEXT("the end reaches the game thread"), F.WaitSessionOver());
    }
    {
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, false))
        {
            return false;
        }
        TestTrue(TEXT("a greeted connection stays open"), Maya.StaysOpen(0.2));
        AMtoULiveLinkActor* Outsider = F.Place();
        TestNotNull(TEXT("an actor that takes no part is placed"), Outsider);
        TestTrue(TEXT("unrelated actor construction leaves the greeted subject alone"), Maya.StaysOpen());
        StartAndFailRefresh(*F.Actor);
        TestTrue(TEXT("refreshing the greeted subject ends negotiation"), Maya.PeerClosed());
        TestTrue(TEXT("the end reaches the game thread"), F.WaitSessionOver());
    }

    // ---- after all these ends, the next connection is untouched -----------
    {
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, true))
        {
            return false;
        }
        TestTrue(TEXT("a new session after the ends negotiates and stays open"), Maya.StaysOpen());
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUSessionEndLateMessagesTest,
    "MtoULiveLink.Source.SessionEndRequest.LateMessages",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUSessionEndLateMessagesTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    bool bDeferred = false;
    ON_SCOPE_EXIT
    {
        if (bDeferred)
        {
            MtoUSetDeferStreamingSessionEndCleanup(false);
        }
        F.Close();
    };
    if (!F.Open(*this))
    {
        return false;
    }
    const TArray<uint8> ErrorPacket = FMtoUProtocol::EncodeError(
        TEXT("INVALID_MESSAGE"), TEXT("a reply of an ended session"));

    // ---- an end request closes the session for everything that follows ----
    // The worker keeps the connection open, as it does for a moment after
    // every real request, so Maya's messages still arrive.
    uint64 FirstSession = 0;
    {
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, true))
        {
            return false;
        }
        FirstSession = static_cast<uint64>(Maya.SessionId);
        MtoUSetDeferStreamingSessionEndCleanup(true);
        bDeferred = true;
        StartAndFailRefresh(*F.Actor);
        TestFalse(TEXT("end gate immediately releases background updates before deferred cleanup"),
            F.Source->GetTimeControlView().bConnected);

        // Maya, which has not seen the end yet, starts linkage and answers.
        const TArray<uint8> Mode = Packet(FString::Printf(
            TEXT("{\"type\":\"mode\",\"session_id\":%d,\"mode_revision\":1,\"mode\":\"linkage\","
                 "\"control\":\"unreal\",\"transition\":\"ready\",\"detail\":\"late\"}"),
            Maya.SessionId));
        TestTrue(TEXT("the late mode message is sent"), SendBytes(*Maya.Socket, Mode.GetData(), Mode.Num()));
        // The editor keeps answering as well: more replies than the queue holds.
        for (int32 Reply = 0; Reply < 2 * FMtoUProtocol::MaxControlQueue + 1; ++Reply)
        {
            FMtoUControlBudgetTestAccess::SendControl(*F.Source, ErrorPacket);
        }
        PollUntil([&F]() { F.Pump(); return false; }, 0.4);
        TestEqual(TEXT("the late mode message borrowed no writer"), F.Hooks.TakeOverCalls, 0);
        TestEqual(TEXT("the ended session queues no reply"),
            FMtoUControlBudgetTestAccess::OutgoingQueued(*F.Source), 0);
        TestFalse(TEXT("the ended session reports no overflow"),
            F.Source->GetSourceStatus().ToString().Contains(TEXT("overflow")));
        TArray<uint8> Reply;
        TestFalse(TEXT("nothing answers the late messages"),
            Maya.Reader.Next(*Maya.Socket, TEXT("mode_state"), Reply, [&F]() { F.Pump(); }, 0.2));
        TestFalse(TEXT("no refusal answers the late messages"),
            Maya.Reader.OtherTypes.Contains(TEXT("error")));
        TestEqual(TEXT("the late messages returned their slots"),
            FMtoUSessionEndTestAccess::IncomingQueued(*F.Source), 0);

        // The held cleanup is released: the worker closes the connection.
        MtoUSetDeferStreamingSessionEndCleanup(false);
        bDeferred = false;
        TestTrue(TEXT("the worker closes the ended session"), Maya.PeerClosed());
        TestTrue(TEXT("the end reaches the game thread"), F.WaitSessionOver());
        TestEqual(TEXT("the late messages borrowed no writer"), F.Hooks.TakeOverCalls, 0);
    }

    // ---- an init that arrives after the request never negotiates ----------
    {
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, false))
        {
            return false;
        }
        MtoUSetDeferStreamingSessionEndCleanup(true);
        bDeferred = true;
        StartAndFailRefresh(*F.Actor);
        TestFalse(TEXT("end gate immediately releases background updates before deferred cleanup"),
            F.Source->GetTimeControlView().bConnected);
        const TArray<uint8> Init = F.InitPacket();
        TestTrue(TEXT("the late init is sent"), SendBytes(*Maya.Socket, Init.GetData(), Init.Num()));
        TArray<uint8> Payload;
        TestFalse(TEXT("the init of an ended session is not negotiated"),
            Maya.Reader.Next(*Maya.Socket, TEXT("ready"), Payload, [&F]() { F.Pump(); }, 0.4));
        TestFalse(TEXT("the actor never joined the ended session"),
            F.Actor->GetConnectionState() == EMtoUConnectionState::Connected);
        MtoUSetDeferStreamingSessionEndCleanup(false);
        bDeferred = false;
        TestTrue(TEXT("the worker closes the ended session"), Maya.PeerClosed());
        TestTrue(TEXT("the end reaches the game thread"), F.WaitSessionOver());
    }

    // ---- a request for an old session does not end the new one ------------
    // The request reaches the worker queue while the connection it names is
    // already gone; the worker serves another connection when it reads it.
    {
        FMtoUSessionEndMaya First(F);
        if (!First.Connect(*this, true))
        {
            return false;
        }
        const uint64 OldSession = static_cast<uint64>(First.SessionId);
        MtoUSetDeferStreamingSessionEndCleanup(true);
        bDeferred = true;
        StartAndFailRefresh(*F.Actor);
        TestFalse(TEXT("end gate immediately releases background updates before deferred cleanup"),
            F.Source->GetTimeControlView().bConnected);
        First.Drop();
        TestTrue(TEXT("the old connection ends on its own"), F.WaitSessionOver());

        FMtoUSessionEndMaya Second(F);
        if (!Second.Connect(*this, true))
        {
            return false;
        }
        TestTrue(TEXT("the new session is a newer one"), static_cast<uint64>(Second.SessionId) > OldSession);
        MtoUSetDeferStreamingSessionEndCleanup(false);
        bDeferred = false;
        TestTrue(TEXT("the request for the old session did not close the new one"), Second.StaysOpen(0.6));
        TestEqual(TEXT("the new session is still the live one"),
            MtoUGetLinkageView().Identity.SessionId, Second.SessionId);

        // The same holds for a request, a greeting and a mode message of the
        // old session that reach the game thread late.
        FMtoUSessionEndTestAccess::RequestEndOf(*F.Source, OldSession);
        FMtoUSessionEndTestAccess::QueueHello(*F.Source, OldSession);
        FMtoUSessionEndTestAccess::QueueModeLinkage(*F.Source, static_cast<int32>(OldSession), 7);
        FMtoUSessionEndTestAccess::QueueLeave(*F.Source, static_cast<int32>(OldSession), 8);
        TestTrue(TEXT("late requests and messages of an old session keep the new one"),
            Second.StaysOpen(0.4));
        TestEqual(TEXT("the late messages borrowed no writer"), F.Hooks.TakeOverCalls, 0);
        TestEqual(TEXT("the late messages returned their slots"),
            FMtoUSessionEndTestAccess::IncomingQueued(*F.Source), 0);
        TestEqual(TEXT("the late leave was counted"), F.Source->GetPendingLeaveCount(), 0);
        TestEqual(TEXT("the new session keeps its identity"),
            MtoUGetLinkageView().Identity.SessionId, Second.SessionId);
        TestTrue(TEXT("late messages keep the new background update demand"), F.Source->GetTimeControlView().bConnected);
        TestTrue(TEXT("the new session still streams"),
            F.Actor->GetConnectionState() == EMtoUConnectionState::Connected);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUControlBudgetDisconnectedRepliesTest,
    "MtoULiveLink.Linkage.ControlBudget.DisconnectedReplies",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUControlBudgetDisconnectedRepliesTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUControlBudgetFixture Fixture;
    if (!Fixture.Open(*this))
    {
        Fixture.Close();
        return false;
    }
    FMtoULiveLinkSource& Source = *Fixture.Source;
    const auto Pump = [&]() { Source.Update(); };
    const TArray<uint8> Hello = LinkageHelloPacket();
    const TArray<uint8> Reply = FMtoUProtocol::EncodeError(
        TEXT("INVALID_MESSAGE"), TEXT("a control reply of the ended connection"));

    // A connection greets and goes away; the editor goes on answering it.
    {
        FSocket* Client = ConnectLoopback(*Fixture.SocketSubsystem, Fixture.Port);
        TestNotNull(TEXT("the first connection connects"), Client);
        if (!Client)
        {
            Fixture.Close();
            return false;
        }
        FMtoULinkageReplyReader Reader;
        TestTrue(TEXT("the greeting is sent"), SendBytes(*Client, Hello.GetData(), Hello.Num()));
        TArray<uint8> Payload;
        TestTrue(TEXT("the greeting is answered"), Reader.Next(*Client, TEXT("hello_ack"), Payload, Pump));
        DestroySocket(*Fixture.SocketSubsystem, Client);
    }
    TestTrue(TEXT("the connection ends"), PollUntil([&]()
    {
        Source.Update();
        return Source.GetSourceStatus().ToString().Contains(TEXT("Listening on"));
    }, 5.0));

    // No client takes the queue, so the 17th reply used to set the overflow
    // status and queue a refusal of its own.
    constexpr int32 Replies = 3 * FMtoUProtocol::MaxControlQueue;
    for (int32 Index = 0; Index < Replies; ++Index)
    {
        FMtoUControlBudgetTestAccess::SendControl(Source, Reply);
    }
    Source.Update();
    const FString Status = Source.GetSourceStatus().ToString();
    TestFalse(TEXT("no overflow is reported while nobody is connected"),
        Status.Contains(TEXT("Linkage control queue overflow.")));
    TestEqual(TEXT("the replies of the ended session took no slot"),
        FMtoUControlBudgetTestAccess::OutgoingQueued(Source), 0);

    // The next connection handshakes normally and meets no refusal.
    FSocket* Next = ConnectLoopback(*Fixture.SocketSubsystem, Fixture.Port);
    TestNotNull(TEXT("the next connection connects"), Next);
    if (Next)
    {
        FMtoULinkageReplyReader Reader;
        TestTrue(TEXT("the next greeting is sent"), SendBytes(*Next, Hello.GetData(), Hello.Num()));
        TArray<uint8> Payload;
        TestTrue(TEXT("the next greeting is answered"),
            Reader.Next(*Next, TEXT("hello_ack"), Payload, Pump));
        TArray<uint8> Refusal;
        TestFalse(TEXT("no refusal waits for the next connection"),
            Reader.Next(*Next, TEXT("error"), Refusal, Pump, 0.3));
        TestFalse(TEXT("the handshake met no other refusal"),
            Reader.OtherTypes.Contains(TEXT("error")));
        TestEqual(TEXT("the next connection holds no slot"),
            FMtoUControlBudgetTestAccess::OutgoingQueued(Source), 0);
        DestroySocket(*Fixture.SocketSubsystem, Next);
    }
    Fixture.Close();
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartDeadlineTest,
    "MtoULiveLink.Source.Restart.AbsoluteDeadlines",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartDeadlineTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true)) { return false; }
    FMtoURestartTestAccess::Clock(*F.Source, 100.0);
    MtoURequestStreamingSessionEnd(*F.Actor);
    const FMtoURestartOperation First = FMtoURestartTestAccess::Operation(*F.Source);
    TestEqual(TEXT("coordination gets exactly five seconds"), First.CoordinationDeadline, 105.0);
    TestEqual(TEXT("whole operation gets exactly 32 seconds"), First.OperationDeadline, 132.0);
    TestFalse(TEXT("old stream is synchronously gated"), F.Source->GetTimeControlView().bConnected);
    F.Pump();
    const TArray<uint8> Request = Maya.RestartRequest(2);
    for (int32 Revision = 0; Revision < 4; ++Revision)
    {
        FMtoURestartTestAccess::Clock(*F.Source, 101.0 + Revision);
        TestTrue(TEXT("duplicate request reaches the real worker"), SendBytes(*Maya.Socket, Request.GetData(), Request.Num()));
        MtoURequestStreamingSessionEnd(*F.Actor);
        F.Pump();
    }
    const FMtoURestartOperation Repeated = FMtoURestartTestAccess::Operation(*F.Source);
    TestEqual(TEXT("input edits never renew coordination"), Repeated.CoordinationDeadline, First.CoordinationDeadline);
    TestEqual(TEXT("input edits never renew operation"), Repeated.OperationDeadline, First.OperationDeadline);
    // Do not pump Source: the worker alone must expire, close and free the
    // single-client slot while prepared is deliberately withheld.
    FMtoURestartTestAccess::Clock(*F.Source, 105.0);
    TestTrue(TEXT("network worker closes without game-thread progress"), Maya.PeerClosed(2.0, false));
    const FMtoURestartOperation Expired = FMtoURestartTestAccess::Operation(*F.Source);
    TestEqual(TEXT("the local reason is stable"), Expired.Code, FString(TEXT("RESTART_TIMEOUT")));
    TestTrue(TEXT("timeout revokes permission"), Expired.Token.IsEmpty());
    F.Pump();
    TestTrue(TEXT("surviving actor retains the reason"), F.Actor->GetConnectionDetail().Contains(TEXT("RESTART_TIMEOUT")));
    TestTrue(TEXT("Source retains the reason"), F.Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_TIMEOUT")));
    Maya.Drop();
    FMtoUSessionEndMaya Manual(F);
    TestTrue(TEXT("a new explicit client can enter after recovery"), Manual.Connect(*this, true));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartPermitTest,
    "MtoULiveLink.Source.Restart.SinglePermit",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartPermitTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true)) { return false; }
    FMtoURestartTestAccess::Clock(*F.Source, 200.0);
    MtoURequestStreamingSessionEnd(*F.Actor);
    F.Pump();
    const TArray<uint8> Prepared = Packet(FString::Printf(
        TEXT("{\"type\":\"restart_prepared\",\"session_id\":%d,\"source_revision\":3}"), Maya.SessionId));
    TestTrue(TEXT("latest captured snapshot is prepared"), SendBytes(*Maya.Socket, Prepared.GetData(), Prepared.Num()));
    TArray<uint8> Payload;
    FString Permit;
    TestTrue(TEXT("permission follows resource recovery"), PollUntil([&]()
    {
        F.Pump();
        const FMtoURestartOperation Op = FMtoURestartTestAccess::Operation(*F.Source);
        Permit = Op.Token;
        return Op.Phase == FMtoURestartOperation::EPhase::Permitted && !Permit.IsEmpty();
    }, 2.0));
    TestTrue(TEXT("old coordination TCP closes after permitting"), Maya.PeerClosed());
    TestFalse(TEXT("old subject was released before new TCP"), F.Actor->IsInLiveLinkSet());
    Maya.Drop();
    FMtoUSessionEndMaya Next(F);
    Next.Socket = ConnectLoopback(*F.Sockets, F.Port);
    const TArray<uint8> Hello = Packet(FString::Printf(TEXT("{\"type\":\"hello\"," MTOU_PROTOCOL_VERSION_FIELD
        ",\"host\":\"maya\",\"maya_version\":\"2024\",\"maya_subject_id\":\"automation-subject\",\"restart_token\":\"%s\","
        "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},"
        "\"capabilities\":{\"linkage\":true,\"cache\":true,\"model\":true}}"), *Permit));
    TestTrue(TEXT("one automatic hello is sent"), Next.Socket && SendBytes(*Next.Socket, Hello.GetData(), Hello.Num()));
    TestTrue(TEXT("same instances accept the one permit"), Next.Socket && Next.Reader.Next(*Next.Socket,
        TEXT("hello_ack"), Payload, [&]() { F.Pump(); }, 2.0));
    TSharedPtr<FJsonObject> Ack;
    if (JsonObjectFromBytes(Payload, Ack)) { Next.SessionId = static_cast<int32>(Ack->GetNumberField(TEXT("session_id"))); }
    TestTrue(TEXT("new TCP has a new session"), Next.SessionId != Maya.SessionId);
    TestTrue(TEXT("permit was consumed before init"), FMtoURestartTestAccess::Operation(*F.Source).Token.IsEmpty());
    TestTrue(TEXT("full negotiation becomes Ready"), Next.Negotiate(*this));
    TestTrue(TEXT("Ready completes the bounded intent"), PollUntil([&]()
    { return FMtoURestartTestAccess::Operation(*F.Source).Phase == FMtoURestartOperation::EPhase::Ready; }));
    Next.Drop();
    TestTrue(TEXT("the completed automatic transport releases admission"), PollUntil([&]()
    { F.Pump(); return !F.Source->GetTimeControlView().bConnected; }, 2.0));
    FMtoUSessionEndMaya Replay(F);
    Replay.Socket = ConnectLoopback(*F.Sockets, F.Port);
    TestTrue(TEXT("spent token can be delivered"), Replay.Socket && SendBytes(*Replay.Socket, Hello.GetData(), Hello.Num()));
    TestTrue(TEXT("spent permit is refused"), Replay.Socket && Replay.Reader.Next(*Replay.Socket,
        TEXT("error"), Payload, [&]() { F.Pump(); }, 2.0));
    TestTrue(TEXT("refusal identifies the subject contract"), FromUtf8(Payload).Contains(TEXT("SUBJECT_CHANGED")));
    TestTrue(TEXT("spent-token transport closes"), Replay.PeerClosed());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartGreetingOrderTest,
    "MtoULiveLink.Source.Restart.GreetingBeforeEnding",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartGreetingOrderTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Initial(F);
    TSharedPtr<FJsonObject> Ready;
    if (!Initial.Connect(*this, false)
        || !TestTrue(TEXT("initial character negotiates"),
            Initial.Send(F.InitPacket()) && Initial.ReadReply(TEXT("ready"), Ready)))
    {
        return false;
    }
    const FString PrimaryInstance = Ready->GetStringField(TEXT("target_instance_id"));
    FMtoURestartTestAccess::Clock(*F.Source, 100);
    MtoURequestStreamingSessionEnd(*F.Actor);
    FString Permit;
    if (!Initial.FinishCoordination(*this, 2, Permit)) { return false; }
    Initial.Drop();

    FMtoUSessionEndMaya Next(F);
    FMtoURestartTestAccess::HoldHelloReply(*F.Source, true);
    if (!Next.SendGreeting(*this, Permit)
        || !TestTrue(TEXT("the automatic greeting is admitted with its reply held"), PollUntil([&]()
        {
            F.Pump();
            return FMtoURestartTestAccess::Operation(*F.Source).Phase == FMtoURestartOperation::EPhase::Reconnecting
                && FMtoURestartTestAccess::HeldHelloPolls(*F.Source) > 0;
        }, 2.0)))
    {
        return false;
    }
    const auto Admitted = FMtoURestartTestAccess::Operation(*F.Source);
    FMtoURestartTestAccess::Clock(*F.Source, 101);
    MtoURequestStreamingSessionEnd(*F.Actor);
    const auto Ending = FMtoURestartTestAccess::Operation(*F.Source);
    TestEqual(TEXT("another edit keeps the original coordination deadline"),
        Ending.CoordinationDeadline, Admitted.CoordinationDeadline);
    TestEqual(TEXT("another edit keeps the original total deadline"),
        Ending.OperationDeadline, Admitted.OperationDeadline);
    const int32 HeldPolls = FMtoURestartTestAccess::HeldHelloPolls(*F.Source);
    // One pass could already be in flight when the edit is applied.
    const bool bWorkerSawEdit = PollUntil([&]()
    {
        return FMtoURestartTestAccess::HeldHelloPolls(*F.Source) >= HeldPolls + 2;
    }, 2.0);
    FMtoURestartTestAccess::HoldHelloReply(*F.Source, false);
    if (!TestTrue(TEXT("worker services restart while the greeting is held"), bWorkerSawEdit)
        || !Next.ReceiveGreeting(*this)
        || !TestFalse(TEXT("Maya must not see or discard ending before learning the session ID"),
            Next.Reader.OtherTypes.Contains(TEXT("restart_state"))))
    {
        return false;
    }
    TestEqual(TEXT("the acknowledgement names the fenced transport"),
        static_cast<uint64>(Next.SessionId), Ending.OldSession);

    // Maya may start init immediately after hello_ack. Unreal must keep this
    // transport fenced and let Maya prepare in response to ending.
    if (!TestTrue(TEXT("init on the fenced transport can arrive"), Next.Send(F.InitPacket()))
        || !Next.FinishCoordination(*this, 3, Permit))
    {
        return false;
    }
    TestFalse(TEXT("the fenced init never returns Ready"), Next.Reader.OtherTypes.Contains(TEXT("ready")));
    Next.Drop();

    FMtoUSessionEndMaya Final(F);
    if (!Final.SendGreeting(*this, Permit) || !Final.ReceiveGreeting(*this)
        || !TestTrue(TEXT("a fresh transport negotiates the latest inputs"),
            Final.Send(F.InitPacket()) && Final.ReadReply(TEXT("ready"), Ready)))
    {
        return false;
    }
    TestTrue(TEXT("the reconnected session is new"), Final.SessionId > Next.SessionId);
    TestEqual(TEXT("the primary stays pinned across both greetings"),
        Ready->GetStringField(TEXT("target_instance_id")), PrimaryInstance);

    UMtoULiveLinkBinding* Replacement = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
    Replacement->SkeletalMesh = F.Actor->GetBinding()->SkeletalMesh;
    F.Actor->SetBinding(Replacement);
    TSharedPtr<FJsonObject> Stopped;
    if (!TestTrue(TEXT("the acknowledged Ready transport receives restart_state"),
        Final.ReadReply(TEXT("restart_state"), Stopped)))
    {
        return false;
    }
    TestEqual(TEXT("stopped names the current Ready session"),
        static_cast<int32>(Stopped->GetNumberField(TEXT("session_id"))), Final.SessionId);
    TestEqual(TEXT("stopped preserves the subject change category"),
        Stopped->GetStringField(TEXT("code")), FString(TEXT("SUBJECT_CHANGED")));
    TestTrue(TEXT("the stopped Ready transport closes"), Final.PeerClosed());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartEditDuringPermitSendTest,
    "MtoULiveLink.Source.Restart.EditDuringPermitSend",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartEditDuringPermitSendTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    UMtoULiveLinkBinding& Binding = *F.Actor->GetBinding();
    USkeletalMesh* FirstPart = DuplicateObject<USkeletalMesh>(Binding.SkeletalMesh, GetTransientPackage());
    USkeletalMesh* LatestPart = DuplicateObject<USkeletalMesh>(Binding.SkeletalMesh, GetTransientPackage());
    if (!TestTrue(TEXT("latest part contributes its own Morph Target"),
        AddUniformMorph(*LatestPart, TEXT("LatestPartOnly"), FVector3f(1, 0, 0))))
    {
        return false;
    }
    AddCharacterPart(Binding, TEXT("Additional Part"), FirstPart, false);
    FProperty* Parts = FindFProperty<FProperty>(UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, AdditionalParts));
    if (!TestNotNull(TEXT("Additional Parts is an editable property"), Parts)) { return false; }
    const auto NotifyPartsEdited = [&Binding, Parts]()
    {
        FPropertyChangedEvent Event(Parts, EPropertyChangeType::ValueSet);
        Binding.PostEditChangeProperty(Event);
    };
    NotifyPartsEdited();
    FMtoUSessionEndMaya Old(F);
    if (!Old.Connect(*this, true)) { return false; }

    FMtoURestartTestAccess::Clock(*F.Source, 100.0);
    FMtoURestartTestAccess::HoldPermit(*F.Source, true);
    Binding.AdditionalParts[0].bEnabled = true;
    NotifyPartsEdited();
    FMtoURestartOperation Before;
    if (!Old.PrepareRestart(*this, 3)
        || !TestTrue(TEXT("a prepared permit waits on the old TCP"),
            WaitForUnsentPermit(F, Old.SessionId, Before)))
    {
        return false;
    }
    TestEqual(TEXT("initial coordination deadline"), Before.CoordinationDeadline, 105.0);
    TestEqual(TEXT("initial whole operation deadline"), Before.OperationDeadline, 132.0);
    TestEqual(TEXT("Maya prepared the old session once"), Before.PreparedRevision, 3);
    FMtoURestartTestAccess::Clock(*F.Source, 101.0);
    Binding.AdditionalParts[0].SkeletalMesh = LatestPart;
    NotifyPartsEdited();
    const FMtoURestartOperation After = FMtoURestartTestAccess::Operation(*F.Source);
    TestTrue(TEXT("a part edit keeps the prepared permit on the old TCP"),
        After.Phase == FMtoURestartOperation::EPhase::Permitted && After.Token == Before.Token
        && After.OldSession == Before.OldSession && After.ActiveSession == Before.ActiveSession);
    TestEqual(TEXT("a part edit keeps Maya preparation"), After.PreparedRevision, Before.PreparedRevision);
    TestEqual(TEXT("a part edit keeps the coordination deadline"), After.CoordinationDeadline, Before.CoordinationDeadline);
    TestEqual(TEXT("a part edit keeps the whole operation deadline"), After.OperationDeadline, Before.OperationDeadline);

    FMtoURestartTestAccess::HoldPermit(*F.Source, false);
    TSharedPtr<FJsonObject> State;
    if (!TestTrue(TEXT("the original permit reaches Maya without a second prepared"),
        Old.ReadReply(TEXT("restart_state"), State) && State->GetStringField(TEXT("state")) == TEXT("permitted")))
    {
        return false;
    }
    TestEqual(TEXT("the wire permit is the same"), State->GetStringField(TEXT("restart_token")), Before.Token);
    if (!TestTrue(TEXT("the old TCP closes after permission"), Old.PeerClosed())) { return false; }
    Old.Drop();

    FMtoUSessionEndMaya Next(F);
    TSharedPtr<FJsonObject> Ready;
    if (!Next.SendGreeting(*this, State->GetStringField(TEXT("restart_token"))) || !Next.ReceiveGreeting(*this)
        || !TestTrue(TEXT("the replacement TCP negotiates Ready"),
            Next.Send(F.InitPacket()) && Next.ReadReply(TEXT("ready"), Ready)))
    {
        return false;
    }
    TestTrue(TEXT("Ready comes from a new streaming session"), Next.SessionId > Old.SessionId);
    TestTrue(TEXT("Ready negotiates the latest part's Morph Target"),
        Ready->GetArrayField(TEXT("missing_in_maya")).ContainsByPredicate([](const TSharedPtr<FJsonValue>& Morph)
        {
            return Morph->AsString() == TEXT("LatestPartOnly");
        }));
    TestTrue(TEXT("the latest part receives the new Live Link session"), F.Actor->IsInLiveLinkSet()
        && F.Actor->GetCharacterPartComponents().Num() == 1
        && F.Actor->GetCharacterPartComponents()[0]->GetSkeletalMeshAsset() == LatestPart);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartDuplicateRequestDuringPermitSendTest,
    "MtoULiveLink.Source.Restart.DuplicateRequestDuringPermitSend",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartDuplicateRequestDuringPermitSendTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Old(F);
    if (!Old.Connect(*this, true)) { return false; }
    FMtoURestartTestAccess::Clock(*F.Source, 100.0);
    FMtoURestartTestAccess::HoldPermit(*F.Source, true);
    const TArray<uint8> Request = Old.RestartRequest(3);
    FMtoURestartOperation Before;
    if (!TestTrue(TEXT("Maya requests restart for revision 3"), Old.Send(Request))
        || !Old.PrepareRestart(*this, 3)
        || !TestTrue(TEXT("the prepared permit waits on the old TCP"), WaitForUnsentPermit(F, Old.SessionId, Before)))
    {
        return false;
    }
    TestEqual(TEXT("the original coordination deadline is five seconds"), Before.CoordinationDeadline, 105.0);
    TestEqual(TEXT("the original operation deadline is 32 seconds"), Before.OperationDeadline, 132.0);

    FMtoURestartTestAccess::Clock(*F.Source, 101.0);
    int32 Handled = FMtoURestartTestAccess::HandledMessages(*F.Source);
    // Observe worker dispatch before pumping the game thread or releasing the permit.
    if (!TestTrue(TEXT("Maya resends the identical request on the same TCP"), Old.Send(Request))
        || !TestTrue(TEXT("the worker handles the duplicate request"), WaitForRestartMessages(*F.Source, ++Handled)))
    {
        return false;
    }
    const auto CheckPermit = [&](const TCHAR* Description)
    {
        const auto After = FMtoURestartTestAccess::Operation(*F.Source);
        TestTrue(Description, After.Phase == FMtoURestartOperation::EPhase::Permitted
            && After.Token == Before.Token && After.bStatePending && !After.bPermitDelivered
            && After.bRecovered && !After.bNeedsCleanup);
        TestEqual(TEXT("the requested Maya revision is unchanged"), After.SourceRevision, 3);
        TestEqual(TEXT("Maya preparation is unchanged"), After.PreparedRevision, 3);
        TestEqual(TEXT("the old session still owns permission"), After.OldSession, Before.OldSession);
        TestEqual(TEXT("the old session still owns coordination"), After.ActiveSession, Before.ActiveSession);
        TestEqual(TEXT("the coordination deadline is unchanged"), After.CoordinationDeadline, Before.CoordinationDeadline);
        TestEqual(TEXT("the operation deadline is unchanged"), After.OperationDeadline, Before.OperationDeadline);
    };
    CheckPermit(TEXT("the identical Maya request preserves the prepared permit"));
    if (!TestTrue(TEXT("Maya repeats an already covered revision"), Old.Send(Old.RestartRequest(2)))
        || !TestTrue(TEXT("the worker handles the older request"), WaitForRestartMessages(*F.Source, ++Handled)))
    {
        return false;
    }
    CheckPermit(TEXT("the older Maya request preserves the prepared permit"));

    FMtoURestartTestAccess::HoldPermit(*F.Source, false);
    TSharedPtr<FJsonObject> State;
    if (!TestTrue(TEXT("Maya receives the original permit without sending another prepared"),
            Old.ReadReply(TEXT("restart_state"), State) && State->GetStringField(TEXT("state")) == TEXT("permitted")))
    {
        return false;
    }
    const FString Token = State->GetStringField(TEXT("restart_token"));
    TestEqual(TEXT("the original token reaches Maya"), Token, Before.Token);
    if (!TestTrue(TEXT("the old TCP closes after permission"), Old.PeerClosed())) { return false; }
    Old.Drop();

    FMtoUSessionEndMaya Next(F);
    if (!Next.SendGreeting(*this, Token) || !Next.ReceiveGreeting(*this)
        || !TestTrue(TEXT("the replacement has its own session"), Next.SessionId > Old.SessionId)
        || !TestTrue(TEXT("the replacement TCP receives a request naming the closed session"), Next.Send(Old.RestartRequest(99)))
        || !TestTrue(TEXT("the replacement TCP repeats an already covered revision"), Next.Send(Next.RestartRequest(3)))
        || !TestTrue(TEXT("the worker reaches the replacement session request"), WaitForRestartMessages(*F.Source, ++Handled)))
    {
        return false;
    }
    const auto Reconnecting = FMtoURestartTestAccess::Operation(*F.Source);
    TestTrue(TEXT("covered requests leave the replacement in Reconnecting"),
        Reconnecting.Phase == FMtoURestartOperation::EPhase::Reconnecting);
    TestEqual(TEXT("the old session request did not contaminate the revision"), Reconnecting.SourceRevision, 3);
    TestEqual(TEXT("the old session did not retake ownership"), Reconnecting.ActiveSession, static_cast<uint64>(Next.SessionId));
    if (!Next.Negotiate(*this)
        || !TestTrue(TEXT("the original permit brings the replacement to Ready"), PollUntil([&]()
        {
            return FMtoURestartTestAccess::Operation(*F.Source).Phase == FMtoURestartOperation::EPhase::Ready;
        }, 2.0))
        || !TestTrue(TEXT("Maya repeats the covered revision after Ready"), Next.Send(Next.RestartRequest(3)))
        || !TestTrue(TEXT("the worker handles the Ready duplicate"), WaitForRestartMessages(*F.Source, ++Handled)))
    {
        return false;
    }
    TestTrue(TEXT("the duplicate leaves the replacement Ready"),
        FMtoURestartTestAccess::Operation(*F.Source).Phase == FMtoURestartOperation::EPhase::Ready);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartNewerRequestDuringPermitSendTest,
    "MtoULiveLink.Source.Restart.NewerRequestDuringPermitSend",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartNewerRequestDuringPermitSendTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Old(F);
    if (!Old.Connect(*this, true)) { return false; }
    FMtoURestartTestAccess::Clock(*F.Source, 200.0);
    FMtoURestartTestAccess::HoldPermit(*F.Source, true);
    FMtoURestartOperation Before;
    if (!TestTrue(TEXT("Maya requests restart for revision 3"), Old.Send(Old.RestartRequest(3)))
        || !Old.PrepareRestart(*this, 3)
        || !TestTrue(TEXT("the revision 3 permit waits on the old TCP"), WaitForUnsentPermit(F, Old.SessionId, Before)))
    {
        return false;
    }

    FMtoURestartTestAccess::Clock(*F.Source, 201.0);
    const int32 Handled = FMtoURestartTestAccess::HandledMessages(*F.Source);
    if (!TestTrue(TEXT("Maya requests newer revision 4"), Old.Send(Old.RestartRequest(4)))
        || !TestTrue(TEXT("Maya repeats stale preparation"), Old.SendPrepared(3))
        || !TestTrue(TEXT("the worker handles the newer request and stale preparation"),
            WaitForRestartMessages(*F.Source, Handled + 2)))
    {
        return false;
    }
    F.Pump();
    const auto Waiting = FMtoURestartTestAccess::Operation(*F.Source);
    TestTrue(TEXT("the newer request revokes the old permit and waits for preparation"),
        Waiting.Phase == FMtoURestartOperation::EPhase::Ending && Waiting.Token.IsEmpty()
        && Waiting.SourceRevision == 4 && Waiting.PreparedRevision == 0);
    TestEqual(TEXT("the newer request keeps the coordination deadline"), Waiting.CoordinationDeadline, Before.CoordinationDeadline);
    TestEqual(TEXT("the newer request keeps the whole operation deadline"), Waiting.OperationDeadline, Before.OperationDeadline);

    FMtoURestartOperation After;
    if (!Old.PrepareRestart(*this, 4)
        || !TestTrue(TEXT("the latest preparation earns a new permit"), WaitForUnsentPermit(F, Old.SessionId, After)))
    {
        return false;
    }
    TestTrue(TEXT("the new token covers only revision 4"),
        After.Token != Before.Token && After.PreparedRevision == 4 && After.SourceRevision == 4);
    TestEqual(TEXT("the new permit keeps the coordination deadline"), After.CoordinationDeadline, Before.CoordinationDeadline);
    TestEqual(TEXT("the new permit keeps the whole operation deadline"), After.OperationDeadline, Before.OperationDeadline);

    FMtoURestartTestAccess::HoldPermit(*F.Source, false);
    TSharedPtr<FJsonObject> State;
    if (!TestTrue(TEXT("only the new permit reaches Maya"), Old.ReadReply(TEXT("restart_state"), State)
            && State->GetStringField(TEXT("state")) == TEXT("permitted")
            && State->GetStringField(TEXT("restart_token")) == After.Token)
        || !TestTrue(TEXT("the old TCP closes after the new permit"), Old.PeerClosed()))
    {
        return false;
    }
    Old.Drop();
    FMtoUSessionEndMaya Next(F);
    return Next.SendGreeting(*this, After.Token) && Next.ReceiveGreeting(*this) && Next.Negotiate(*this);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartRefreshDuringPermitCloseTest,
    "MtoULiveLink.Source.Restart.RefreshDuringPermitClose",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartRefreshDuringPermitCloseTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Old(F);
    if (!Old.Connect(*this, true)) { return false; }
    FMtoURestartTestAccess::Clock(*F.Source, 200.0);
    FMtoURestartTestAccess::HoldPermit(*F.Source, true);
    MtoURequestStreamingSessionEnd(*F.Actor);
    FMtoURestartOperation Before;
    if (!Old.PrepareRestart(*this, 3)
        || !TestTrue(TEXT("a prepared permit waits on the old TCP"),
            WaitForUnsentPermit(F, Old.SessionId, Before)))
    {
        return false;
    }

    // The Refresh request samples the old transport. Let that worker send
    // and close while the request is still on the editor thread.
    FMtoURestartTestAccess::AfterEndTargetSample(*F.Source, [&](uint64 SessionId)
    {
        TestEqual(TEXT("Refresh started with the old TCP present"), SessionId, Before.OldSession);
        FMtoURestartTestAccess::HoldPermit(*F.Source, false);
        TestTrue(TEXT("the old TCP leaves the worker before Refresh resumes"), PollUntil([&]()
        {
            return FMtoURestartTestAccess::WorkerSession(*F.Source) == 0;
        }, 2.0));
    });
    StartAndFailRefresh(*F.Actor);
    FMtoURestartTestAccess::AfterEndTargetSample(*F.Source, {});
    const FMtoURestartOperation Stopped = FMtoURestartTestAccess::Operation(*F.Source);
    TestTrue(TEXT("Refresh stops the handoff after the old TCP closes"),
        Stopped.Phase == FMtoURestartOperation::EPhase::Stopped && Stopped.Token.IsEmpty());
    TestEqual(TEXT("Refresh records the terminal reason"), Stopped.Code, FString(TEXT("RESTART_CANCELLED")));
    TSharedPtr<FJsonObject> State;
    if (!TestTrue(TEXT("the old TCP had sent the permit during Refresh"),
        Old.ReadReply(TEXT("restart_state"), State) && State->GetStringField(TEXT("state")) == TEXT("permitted")))
    {
        return false;
    }
    TestEqual(TEXT("the wire permit belongs to the stopped operation"),
        State->GetStringField(TEXT("restart_token")), Before.Token);
    Old.Drop();

    FMtoUSessionEndMaya Automatic(F);
    if (!Automatic.SendGreeting(*this, State->GetStringField(TEXT("restart_token")))) { return false; }
    TArray<uint8> Error;
    const bool bRefused = TestTrue(TEXT("the replacement hello cannot recover after Refresh"),
        Automatic.Reader.Next(*Automatic.Socket, TEXT("error"), Error, [&F]() { F.Pump(); }, 2.0));
    TestFalse(TEXT("a revoked handoff never acknowledges the replacement hello"),
        Automatic.Reader.OtherTypes.Contains(TEXT("hello_ack")));
    if (bRefused) { TestTrue(TEXT("the rejected replacement TCP closes"), Automatic.PeerClosed()); }
    TestFalse(TEXT("Refresh leaves no Live Link subject"), F.Actor->IsInLiveLinkSet());
    Automatic.Drop();
    TestTrue(TEXT("the listener has no TCP before manual connection"), PollUntil([&]()
    {
        return FMtoURestartTestAccess::WorkerSession(*F.Source) == 0;
    }, 2.0));
    FMtoUSessionEndMaya Manual(F);
    TestTrue(TEXT("an explicit connection can still negotiate Ready"), Manual.Connect(*this, true));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartEditBeforeHelloTest,
    "MtoULiveLink.Source.Restart.EditBeforeHello",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartEditBeforeHelloTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    UMtoULiveLinkBinding* Binding = F.Actor->GetBinding();
    FMtoUCharacterPart& Part = Binding->AdditionalParts.AddDefaulted_GetRef();
    Part.PartId = FGuid::NewGuid();
    Part.SkeletalMesh = DuplicateObject<USkeletalMesh>(Binding->SkeletalMesh, GetTransientPackage());
    Part.bEnabled = false;
    F.Actor->NotifyCharacterPartsChanged();
    FMtoUSessionEndMaya Initial(F);
    TSharedPtr<FJsonObject> Ready;
    if (!Initial.Connect(*this, false)
        || !TestTrue(TEXT("initial character negotiates"),
            Initial.Send(F.InitPacket()) && Initial.ReadReply(TEXT("ready"), Ready)))
    {
        return false;
    }
    const FString PrimaryInstance = Ready->GetStringField(TEXT("target_instance_id"));
    FMtoURestartTestAccess::Clock(*F.Source, 100);
    MtoURequestStreamingSessionEnd(*F.Actor);
    FString Permit;
    if (!Initial.FinishCoordination(*this, 2, Permit)) { return false; }
    Initial.Drop();

    FMtoUSessionEndMaya Next(F);
    FMtoURestartTestAccess::HoldHelloReply(*F.Source, true);
    if (!Next.SendGreeting(*this, Permit)
        || !TestTrue(TEXT("worker queues replacement hello without the game thread"), PollUntil([&]()
        {
            const auto Op = FMtoURestartTestAccess::Operation(*F.Source);
            return Op.ActiveSession != Op.OldSession
                && FMtoURestartTestAccess::HeldHelloPolls(*F.Source) > 0;
        }, 2.0)))
    {
        return false;
    }
    const auto BeforeEdit = FMtoURestartTestAccess::Operation(*F.Source);
    FMtoURestartTestAccess::Clock(*F.Source, 101);
    Part.bEnabled = true;
    F.Actor->NotifyCharacterPartsChanged();
    const auto AfterEdit = FMtoURestartTestAccess::Operation(*F.Source);
    TestTrue(TEXT("the input edit leaves the unused permit intact"),
        AfterEdit.Phase == FMtoURestartOperation::EPhase::Permitted && AfterEdit.Token == Permit);
    TestEqual(TEXT("the edit keeps the original coordination deadline"),
        AfterEdit.CoordinationDeadline, BeforeEdit.CoordinationDeadline);
    TestEqual(TEXT("the edit keeps the original total deadline"),
        AfterEdit.OperationDeadline, BeforeEdit.OperationDeadline);
    FMtoURestartTestAccess::HoldHelloReply(*F.Source, false);
    if (!Next.ReceiveGreeting(*this)
        || !TestTrue(TEXT("first init negotiates after the part edit"),
            Next.Send(F.InitPacket()) && Next.ReadReply(TEXT("ready"), Ready)))
    {
        return false;
    }
    TestEqual(TEXT("the same target accepts the first init"),
        Ready->GetStringField(TEXT("target_instance_id")), PrimaryInstance);
    TestTrue(TEXT("the newly enabled part joins the negotiated target"),
        F.Actor->GetCharacterPartComponents().Num() == 1
            && F.Actor->GetCharacterPartComponents()[0]->GetSkeletalMeshAsset() == Part.SkeletalMesh);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartStopBeforeGreetingTest,
    "MtoULiveLink.Source.Restart.StopBeforeGreeting",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartStopBeforeGreetingTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    for (const bool bAdmitHello : {false, true})
    {
        FMtoUSessionEndFixture F;
        ON_SCOPE_EXIT { F.Close(); };
        if (!F.Open(*this)) { return false; }
        FMtoUSessionEndMaya Initial(F);
        if (!Initial.Connect(*this, true)) { return false; }
        FMtoURestartTestAccess::Clock(*F.Source, 200);
        MtoURequestStreamingSessionEnd(*F.Actor);
        FString Permit;
        if (!Initial.FinishCoordination(*this, 2, Permit)) { return false; }
        Initial.Drop();

        FMtoUSessionEndMaya Next(F);
        FMtoURestartTestAccess::HoldHelloReply(*F.Source, true);
        if (!Next.SendGreeting(*this, Permit)
            || !TestTrue(TEXT("worker holds the unacknowledged greeting"), PollUntil([&]()
            {
                if (bAdmitHello) { F.Pump(); }
                const auto Op = FMtoURestartTestAccess::Operation(*F.Source);
                return Op.Phase == (bAdmitHello ? FMtoURestartOperation::EPhase::Reconnecting
                    : FMtoURestartOperation::EPhase::Permitted)
                    && FMtoURestartTestAccess::HeldHelloPolls(*F.Source) > 0;
            }, 2.0)))
        {
            return false;
        }
        if (bAdmitHello)
        {
            MtoURequestStreamingSessionEnd(*F.Actor);
            const auto Ending = FMtoURestartTestAccess::Operation(*F.Source);
            TestTrue(TEXT("a further edit starts ending on the unacknowledged session"),
                Ending.Phase == FMtoURestartOperation::EPhase::Ending
                    && Ending.OldSession != static_cast<uint64>(Initial.SessionId));
        }
        UMtoULiveLinkBinding* Replacement = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
        Replacement->SkeletalMesh = F.Actor->GetBinding()->SkeletalMesh;
        F.Actor->SetBinding(Replacement);
        TArray<uint8> Payload;
        if (TestTrue(TEXT("actual Binding replacement delivers a pre-greeting error"),
            Next.Reader.Next(*Next.Socket, TEXT("error"), Payload, [&]() { F.Pump(); }, 2.0)))
        {
            TSharedPtr<FJsonObject> Error;
            if (TestTrue(TEXT("the refusal is a complete JSON message"), JsonObjectFromBytes(Payload, Error)))
            {
                TestEqual(TEXT("the error retains its terminal category"),
                    Error->GetStringField(TEXT("code")), FString(TEXT("SUBJECT_CHANGED")));
                TestTrue(TEXT("the error explains which identity changed"),
                    Error->GetStringField(TEXT("details")).Contains(TEXT("Binding")));
            }
        }
        TestTrue(TEXT("terminal reply closes the TCP"), Next.PeerClosed());
        TestFalse(TEXT("stopped greeting never grants the new identity"),
            Next.Reader.OtherTypes.Contains(TEXT("hello_ack")));
        const auto Stopped = FMtoURestartTestAccess::Operation(*F.Source);
        TestTrue(TEXT("the subject change consumes no reusable permission"),
            Stopped.Phase == FMtoURestartOperation::EPhase::Stopped && Stopped.Token.IsEmpty());
        TestFalse(TEXT("the replacement Binding never receives a Live Link subject"),
            F.Actor->IsInLiveLinkSet());
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartRemovedSecondaryTest,
    "MtoULiveLink.Source.Restart.RemovedSecondary",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartRemovedSecondaryTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const auto CheckRemoval = [&](bool bDeleteDuringAdmission)
    {
        FMtoUSessionEndFixture F;
        ON_SCOPE_EXIT { F.Close(); };
        if (!F.Open(*this)) { return false; }
        AMtoULiveLinkActor* Secondary = F.Place();
        if (!TestNotNull(TEXT("the secondary exists"), Secondary)
            || !TestTrue(TEXT("the secondary is paired"), PairLinkageTarget(Secondary, TEXT("secondary"))))
        {
            return false;
        }
        FMtoUSessionEndMaya Maya(F);
        const TCHAR* Both = TEXT("[\"character\",\"secondary\"]");
        TSharedPtr<FJsonObject> Ready;
        if (!Maya.Connect(*this, false)
            || !TestTrue(TEXT("the primary is Ready"), Maya.Send(F.InitPacket(Both)) && Maya.ReadReply(TEXT("ready"), Ready)))
        {
            return false;
        }
        const FString PrimaryInstance = Ready->GetStringField(TEXT("target_instance_id"));
        if (!TestTrue(TEXT("the secondary is Ready"),
            Maya.Send(F.InitPacket(Both, FMtoUObjectIds::Secondary)) && Maya.ReadReply(TEXT("ready"), Ready)))
        {
            return false;
        }
        TestEqual(TEXT("the second reply is for the secondary"), Ready->GetStringField(TEXT("object_id")), FString(TEXT("secondary")));

        const TArray<uint8> Remove = Packet(FString::Printf(
            TEXT("{\"type\":\"remove_object\",\"session_id\":%d,\"object_id\":\"secondary\","
                 "\"set_revision\":2,\"detail\":\"remove secondary\"}"), Maya.SessionId));
        TSharedPtr<FJsonObject> Removal;
        if (!TestTrue(TEXT("secondary removal is confirmed"),
            Maya.Send(Remove) && Maya.ReadReply(TEXT("object_removed"), Removal)))
        {
            return false;
        }
        TestTrue(TEXT("the removed target was restored"), Removal->GetBoolField(TEXT("restored")));
        TestFalse(TEXT("the secondary left the Live Link set"), Secondary->IsInLiveLinkSet());

        const FReferenceSkeleton& Skeleton = F.Actor->GetBinding()->SkeletalMesh->GetRefSkeleton();
        const auto PublishesFrame = [&](FMtoUSessionEndMaya& Connection, double Offset)
        {
            TArray<FString> Transforms;
            const double ExpectedX = Skeleton.GetRefBonePose()[0].GetTranslation().X + Offset;
            for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
            {
                FTransform Transform = Skeleton.GetRefBonePose()[Index];
                if (Index == 0) { Transform.AddToTranslation(FVector(Offset, 0, 0)); }
                Transforms.Add(TransformJson(Transform));
            }
            const TArray<uint8> Frame = Packet(FString::Printf(
                TEXT("{\"type\":\"frame\",\"transforms\":[%s],\"curves\":[]}"),
                *FString::Join(Transforms, TEXT(","))));
            return Connection.Send(Frame) && PollUntil([&]()
            {
                F.Pump();
                FLiveLinkSubjectFrameData Data;
                if (!F.LiveLink->EvaluateFrameFromSource_AnyThread(
                    FLiveLinkSubjectKey(F.SourceGuid, FName(TEXT("MtoU_Character"))),
                    ULiveLinkAnimationRole::StaticClass(), Data))
                {
                    return false;
                }
                const auto* FrameData = Data.FrameData.Cast<FLiveLinkAnimationFrameData>();
                return FrameData && FrameData->Transforms.Num() == Skeleton.GetNum()
                    && FMath::IsNearlyEqual(FrameData->Transforms[0].GetTranslation().X, ExpectedX, 1.0e-3);
            }, 2.0);
        };
        MtoUClearLinkageTarget(*Secondary);
        if (!TestTrue(TEXT("the same primary session publishes after unpairing the former secondary"),
            PublishesFrame(Maya, 10.0)))
        {
            return false;
        }
        TestEqual(TEXT("unpairing preserves the original session ID"), MtoUGetLinkageView().Identity.SessionId, Maya.SessionId);
        if (!bDeleteDuringAdmission
            && (!TestTrue(TEXT("the former secondary can be deleted while streaming"), Secondary->Destroy())
                || !TestTrue(TEXT("the primary still publishes after deletion"), PublishesFrame(Maya, 20.0))))
        {
            return false;
        }
        MtoURequestStreamingSessionEnd(*F.Actor);
        FString Permit;
        if (!Maya.FinishCoordination(*this, 2, Permit)) { return false; }
        Maya.Drop();
        FMtoUSessionEndMaya Next(F);
        if (!Next.SendGreeting(*this, Permit)) { return false; }
        if (bDeleteDuringAdmission)
        {
            if (!TestTrue(TEXT("replacement TCP is associated before hello admission"), PollUntil([&]()
                {
                    const auto Op = FMtoURestartTestAccess::Operation(*F.Source);
                    // We never pump the game thread between sending the greeting and deleting the Actor.
                    return Op.ActiveSession != Op.OldSession && Op.Phase == FMtoURestartOperation::EPhase::Permitted;
                }, 2.0))
                || !TestTrue(TEXT("the former secondary can be deleted during admission"), Secondary->Destroy()))
            {
                return false;
            }
            TestTrue(TEXT("deleting an Actor outside the permitted set leaves its token intact"),
                FMtoURestartTestAccess::Operation(*F.Source).Token == Permit);
        }
        if (!Next.ReceiveGreeting(*this)
            || !TestTrue(TEXT("the primary alone negotiates the new session"),
                Next.Send(F.InitPacket()) && Next.ReadReply(TEXT("ready"), Ready)))
        {
            return false;
        }
        TestTrue(TEXT("the restart uses a new session"), Next.SessionId > Maya.SessionId);
        TestEqual(TEXT("the restart keeps the original primary instance"),
            Ready->GetStringField(TEXT("target_instance_id")), PrimaryInstance);
        TestTrue(TEXT("the reconnected primary publishes its pose"), PublishesFrame(Next, 30.0));
        return true;
    };
    const bool bRemovedWhileStreaming = CheckRemoval(false);
    const bool bRemovedDuringAdmission = CheckRemoval(true);
    return bRemovedWhileStreaming && bRemovedDuringAdmission;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartIdentityTest,
    "MtoULiveLink.Source.Restart.TargetInstances",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURestartIdentityTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, false)) { return false; }
    TestTrue(TEXT("hello pins actual targets before init"), FMtoURestartTestAccess::ValidSubjects(*F.Source));
    UMtoULiveLinkBinding* Other = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
    Other->SkeletalMesh = F.Actor->GetBinding()->SkeletalMesh;
    F.Actor->SetBinding(Other);
    TestFalse(TEXT("same assets in another Binding are another subject"), FMtoURestartTestAccess::ValidSubjects(*F.Source));
    TestTrue(TEXT("changing Binding between hello and init closes transport"), Maya.PeerClosed());
    F.Pump();
    TestTrue(TEXT("surviving actor records subject change"), F.Actor->GetConnectionDetail().Contains(TEXT("SUBJECT_CHANGED")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartOperationTransitionsTest,
    "MtoULiveLink.Source.Restart.OperationTransitions",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURestartOperationTransitionsTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoURestartOperation Operation;
    TestTrue(TEXT("first actual input starts one intent"), Operation.Begin(4, 10));
    Operation.SourceRevision = 2;
    Operation.Phase = FMtoURestartOperation::EPhase::Permitted;
    Operation.bPermitDelivered = true;
    Operation.Token = TEXT("one-use");
    Operation.Phase = FMtoURestartOperation::EPhase::Reconnecting;
    Operation.ActiveSession = 5;
    TestTrue(TEXT("a real new input after init ends that transport"), Operation.Begin(5, 13));
    TestEqual(TEXT("new transport retains original total deadline"), Operation.OperationDeadline, 42.0);
    TestEqual(TEXT("continuous editing retains original coordination deadline"), Operation.CoordinationDeadline, 15.0);
    TestTrue(TEXT("an old permit never survives the new input"), Operation.Token.IsEmpty());
    Operation.Stop(TEXT("SUBJECT_CHANGED"), TEXT("actor instance replaced"));
    TestFalse(TEXT("late input cannot revive a stopped intent"), Operation.Begin(5, 14));
    TestFalse(TEXT("timeout cannot replace the concrete cause"), Operation.Expire(100));
    TestEqual(TEXT("specific subject reason remains"), Operation.Code, FString(TEXT("SUBJECT_CHANGED")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartImplicitIdentityTest,
    "MtoULiveLink.Source.Restart.ImplicitActorReplacement",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURestartImplicitIdentityTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    MtoUClearLinkageTarget(*F.Actor);
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true)) { return false; }
    FMtoURestartTestAccess::Clock(*F.Source, 300);
    MtoURequestStreamingSessionEnd(*F.Actor);
    F.Pump();
    const FString OldPath = F.Actor->GetPathName();
    const FName OldName = F.Actor->GetFName();
    F.Actor->Rename(TEXT("RetiredMtoUActor"), nullptr, REN_DontCreateRedirectors);
    F.Actor->Destroy();
    FActorSpawnParameters Spawn;
    Spawn.Name = OldName;
    AMtoULiveLinkActor* Replacement = F.World->SpawnActor<AMtoULiveLinkActor>(Spawn);
    TestNotNull(TEXT("same-path replacement exists"), Replacement);
    if (!Replacement) { return false; }
    Replacement->SetBinding(F.Actor->GetBinding());
    F.Placed.Add(Replacement);
    TestEqual(TEXT("replacement has exactly the old object path"), Replacement->GetPathName(), OldPath);
    const TArray<uint8> Prepared = Packet(FString::Printf(
        TEXT("{\"type\":\"restart_prepared\",\"session_id\":%d,\"source_revision\":2}"), Maya.SessionId));
    SendBytes(*Maya.Socket, Prepared.GetData(), Prepared.Num());
    TestTrue(TEXT("replacing the implicit actor closes coordination"), Maya.PeerClosed());
    F.Pump();
    const FMtoURestartOperation Op = FMtoURestartTestAccess::Operation(*F.Source);
    TestEqual(TEXT("the actual instance change is reported"), Op.Code, FString(TEXT("SUBJECT_CHANGED")));
    TestTrue(TEXT("replacement receives no permission or subject"), Op.Token.IsEmpty() && !Replacement->IsInLiveLinkSet());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartRecoveryRefusalTest,
    "MtoULiveLink.Source.Restart.RecoveryRefusal",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURestartRecoveryRefusalTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    AddExpectedMessagePlain(TEXT("could not be restored"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 1);
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true)) { return false; }
    FString Error;
    if (!TestTrue(TEXT("linkage borrows real boundary writers"), MtoURequestLinkageEnter(1, Error))
        || !Maya.ConfirmLinkage(*this, 1)) { return false; }
    F.Hooks.bRestoreSucceeds = false;
    FMtoURestartTestAccess::Clock(*F.Source, 400);
    MtoURequestStreamingSessionEnd(*F.Actor);
    F.Pump();
    TestTrue(TEXT("failed resource recovery closes without granting permission"), Maya.PeerClosed());
    F.Pump();
    const FMtoURestartOperation Op = FMtoURestartTestAccess::Operation(*F.Source);
    TestEqual(TEXT("recovery refusal stays specific"), Op.Code, FString(TEXT("RECOVERY_REFUSED")));
    TestTrue(TEXT("residual never creates a permit"), Op.Token.IsEmpty());
    TestEqual(TEXT("the linkage residual is retained"), F.Source->GetLinkageSession().GetView().RecoveryResidual,
        F.Hooks.RestoreResidual);
    TestTrue(TEXT("surviving Details keep concrete recovery reason"), F.Actor->GetConnectionDetail().Contains(TEXT("RECOVERY_REFUSED")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartTransportDeadlineTest,
    "MtoULiveLink.Source.Restart.TransportDeadline",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURestartTransportDeadlineTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Exercise all three places the intent can outlive its original TCP:
    // no replacement socket, an accepted socket without hello, and a new
    // greeting whose complete object set never reaches Ready.
    for (int32 Scenario = 0; Scenario < 5; ++Scenario)
    {
        FMtoUSessionEndFixture F;
        ON_SCOPE_EXIT { F.Close(); };
        if (!F.Open(*this)) { return false; }
        const bool bTwoObjects = Scenario == 2;
        if (bTwoObjects)
        {
            AMtoULiveLinkActor* Secondary = F.Place();
            FString Error;
            if (!TestTrue(TEXT("the second actual target is paired"),
                MtoUPairLinkageTarget(*Secondary, TEXT("secondary"), Error))) { return false; }
        }
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, !bTwoObjects)) { return false; }
        const TArray<uint8> Primary = F.InitPacket(TEXT("[\"character\",\"secondary\"]"));
        if (bTwoObjects)
        {
            TArray<uint8> Body = Primary;
            Body.RemoveAt(0, 8);
            const TArray<uint8> Secondary = Packet(FromUtf8(Body).Replace(
                TEXT("\"object_id\":\"character\""), TEXT("\"object_id\":\"secondary\"")));
            SendBytes(*Maya.Socket, Primary.GetData(), Primary.Num());
            SendBytes(*Maya.Socket, Secondary.GetData(), Secondary.Num());
            TArray<uint8> Ready;
            TestTrue(TEXT("old primary is ready"), Maya.Reader.Next(*Maya.Socket, TEXT("ready"), Ready, [&]() { F.Pump(); }));
            TestTrue(TEXT("old secondary is ready"), Maya.Reader.Next(*Maya.Socket, TEXT("ready"), Ready, [&]() { F.Pump(); }));
            TestTrue(TEXT("old full group streamed"), F.Source->GetTimeControlView().bConnected);
        }
        FMtoURestartTestAccess::Clock(*F.Source, 1000);
        MtoURequestStreamingSessionEnd(*F.Actor);
        F.Pump();
        const TArray<uint8> Prepared = Packet(FString::Printf(
            TEXT("{\"type\":\"restart_prepared\",\"session_id\":%d,\"source_revision\":2}"), Maya.SessionId));
        SendBytes(*Maya.Socket, Prepared.GetData(), Prepared.Num());
        FString Token;
        for (int32 State = 0; State < 2 && Token.IsEmpty(); ++State)
        {
            TArray<uint8> Payload;
            if (!TestTrue(TEXT("coordination is observed on actual TCP"), Maya.Reader.Next(*Maya.Socket,
                TEXT("restart_state"), Payload, [&]() { F.Pump(); }, 2.0))) { return false; }
            TSharedPtr<FJsonObject> Json;
            if (JsonObjectFromBytes(Payload, Json) && Json->GetStringField(TEXT("state")) == TEXT("permitted"))
            { Token = Json->GetStringField(TEXT("restart_token")); }
        }
        if (!TestTrue(TEXT("the socket received exactly one usable permit"), !Token.IsEmpty())) { return false; }
        TestTrue(TEXT("coordination TCP is closed"), Maya.PeerClosed());
        Maya.Drop();
        FMtoUSessionEndMaya Next(F);
        if (Scenario == 3) { FMtoURestartTestAccess::SmallSendBuffer(*F.Source); }
        if (Scenario > 0)
        {
            Next.Socket = ConnectLoopback(*F.Sockets, F.Port);
            TestNotNull(TEXT("replacement TCP is accepted"), Next.Socket);
            TestTrue(TEXT("the real worker owns the replacement before advancing its deadline"), PollUntil([&]()
            { const FMtoURestartOperation Op = FMtoURestartTestAccess::Operation(*F.Source);
              return Op.ActiveSession != Op.OldSession; }, 2.0));
        }
        if (Scenario == 4)
        {
            Next.Drop();
            TestTrue(TEXT("aborting the single replacement clears its intent without the game thread"), PollUntil([&]()
            { return FMtoURestartTestAccess::Operation(*F.Source).Phase == FMtoURestartOperation::EPhase::Stopped; }, 2.0));
            const FMtoURestartOperation Aborted = FMtoURestartTestAccess::Operation(*F.Source);
            TestTrue(TEXT("failed replacement never leaves a reusable permit"), Aborted.Token.IsEmpty());
            TestEqual(TEXT("no retry is disguised as a new input"), Aborted.Code, FString(TEXT("RESTART_CANCELLED")));
            F.Pump();
            continue;
        }
        if (Scenario >= 2)
        {
            const TArray<uint8> Hello = Packet(FString::Printf(TEXT("{\"type\":\"hello\"," MTOU_PROTOCOL_VERSION_FIELD
                ",\"maya_subject_id\":\"automation-subject\",\"restart_token\":\"%s\",\"host\":\"maya\",\"maya_version\":\"2024\","
                "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},\"capabilities\":{}}"), *Token));
            TArray<uint8> Payload;
            SendBytes(*Next.Socket, Hello.GetData(), Hello.Num());
            TestTrue(TEXT("the replacement hello is acknowledged"), Next.Reader.Next(*Next.Socket,
                TEXT("hello_ack"), Payload, [&]() { F.Pump(); }, 2.0));
            if (Scenario == 2)
            {
                SendBytes(*Next.Socket, Primary.GetData(), Primary.Num());
                TestTrue(TEXT("one object can become ready while the other is withheld"), Next.Reader.Next(*Next.Socket,
                    TEXT("ready"), Payload, [&]() { F.Pump(); }, 2.0));
                TestFalse(TEXT("partial Ready does not reopen publishing"), F.Source->GetTimeControlView().bConnected);
                TestTrue(TEXT("partial Ready retains reconnecting in the first Actor Details"),
                    F.Actor->GetConnectionState() == EMtoUConnectionState::Reconnecting);
            }
            else
            {
                int32 ReceiveBuffer = 0;
                TestTrue(TEXT("the real client accepts a bounded receive buffer"), Next.Socket->SetReceiveBufferSize(4096, ReceiveBuffer));
                FMtoURestartTestAccess::Backpressure(*F.Source);
                TestTrue(TEXT("the worker is inside a real backpressured socket write"), PollUntil([&]()
                    {
                        uint32 Arrived = 0;
                        return Next.Socket->HasPendingData(Arrived) && Arrived > 0
                            && Arrived < 32 * 1024 * 1024
                            && FMtoUControlBudgetTestAccess::OutgoingQueued(*F.Source) < 2;
                    }, 2.0));
            }
        }
        FMtoURestartTestAccess::Clock(*F.Source, 1032);
        if (Next.Socket)
        {
            int64 ReceivedBeforeClose = 0;
            TestTrue(TEXT("total deadline closes replacement without game-thread progress"), PollUntil([&]()
            {
                uint8 Buffer[65536];
                int32 Read = 0;
                bool bOpen = true;
                do
                {
                    bOpen = Next.Socket->Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read);
                    if (bOpen && Read > 0) { ReceivedBeforeClose += Read; }
                }
                while (bOpen && Read > 0);
                return !bOpen;
            }, 2.0));
            if (Scenario == 3)
            { TestTrue(TEXT("deadline interrupted a partially sent packet"), ReceivedBeforeClose < 32 * 1024 * 1024); }
        }
        else
        { TestTrue(TEXT("token-only intent also expires on the worker"), PollUntil([&]()
            { return FMtoURestartTestAccess::Operation(*F.Source).Phase == FMtoURestartOperation::EPhase::Stopped; }, 2.0)); }
        const FMtoURestartOperation Stopped = FMtoURestartTestAccess::Operation(*F.Source);
        TestEqual(TEXT("new TCP and partial Ready never renew total deadline"), Stopped.OperationDeadline, 1032.0);
        TestEqual(TEXT("every stalled phase retains the timeout reason"), Stopped.Code, FString(TEXT("RESTART_TIMEOUT")));
        TestTrue(TEXT("the permit cannot survive expiry"), Stopped.Token.IsEmpty());
        F.Pump();
        TestFalse(TEXT("late game-thread work cannot reopen the stream"), F.Source->GetTimeControlView().bConnected);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartPeerStopTest,
    "MtoULiveLink.Source.Restart.PeerStop",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURestartPeerStopTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true)) { return false; }
    const TArray<uint8> Cancel = Packet(FString::Printf(
        TEXT("{\"type\":\"restart_cancel\",\"session_id\":%d,\"code\":\"SUBJECT_CHANGED\",\"detail\":\"Maya scene replaced\"}"), Maya.SessionId));
    SendBytes(*Maya.Socket, Cancel.GetData(), Cancel.Num());
    TestTrue(TEXT("ordinary Ready accepts a concrete peer subject stop"), Maya.PeerClosed());
    F.Pump();
    TestTrue(TEXT("UE Details retain the peer-observed reason"), F.Actor->GetConnectionDetail().Contains(TEXT("Maya scene replaced")));
    TestTrue(TEXT("peer stop never leaves a permit"), FMtoURestartTestAccess::Operation(*F.Source).Token.IsEmpty());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURestartSourceInstanceTest,
    "MtoULiveLink.Source.Restart.SourceInstance",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoURestartSourceInstanceTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true)) { return false; }
    FMtoURestartTestAccess::Clock(*F.Source, 600);
    MtoURequestStreamingSessionEnd(*F.Actor);
    F.Pump();
    const TArray<uint8> Prepared = Packet(FString::Printf(
        TEXT("{\"type\":\"restart_prepared\",\"session_id\":%d,\"source_revision\":2}"), Maya.SessionId));
    SendBytes(*Maya.Socket, Prepared.GetData(), Prepared.Num());
    FString Token;
    for (int32 State = 0; State < 2 && Token.IsEmpty(); ++State)
    {
        TArray<uint8> Payload;
        if (!Maya.Reader.Next(*Maya.Socket, TEXT("restart_state"), Payload, [&]() { F.Pump(); }, 2.0)) { return false; }
        TSharedPtr<FJsonObject> Json;
        if (JsonObjectFromBytes(Payload, Json) && Json->GetStringField(TEXT("state")) == TEXT("permitted"))
        { Token = Json->GetStringField(TEXT("restart_token")); }
    }
    if (!TestTrue(TEXT("the old Source issued a real permit"), !Token.IsEmpty())) { return false; }
    TestTrue(TEXT("old coordination closed"), Maya.PeerClosed());
    Maya.Drop();
    F.Source->StopListener();
    F.LiveLink->RemoveSource(F.Source.ToSharedRef());
    F.Source = MakeShared<FMtoULiveLinkSource>(0);
    F.SourceGuid = F.LiveLink->AddSource(F.Source.ToSharedRef());
    MtoUSetActiveSource(F.Source);
    TestTrue(TEXT("the replacement Source listens independently"), WaitForStatus(F.Source.ToSharedRef(), TEXT("Listening on")));
    F.Port = static_cast<uint16>(ListeningPort(F.Source.ToSharedRef()));
    FMtoUSessionEndMaya Replay(F);
    Replay.Socket = ConnectLoopback(*F.Sockets, F.Port);
    const TArray<uint8> Hello = Packet(FString::Printf(TEXT("{\"type\":\"hello\"," MTOU_PROTOCOL_VERSION_FIELD
        ",\"maya_subject_id\":\"automation-subject\",\"restart_token\":\"%s\",\"host\":\"maya\",\"maya_version\":\"2024\","
        "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},\"capabilities\":{}}"), *Token));
    TArray<uint8> Payload;
    TestTrue(TEXT("the former permit can be delivered to a recreated Source"), Replay.Socket && SendBytes(*Replay.Socket, Hello.GetData(), Hello.Num()));
    TestTrue(TEXT("new Source refuses the former instance's permit"), Replay.Socket && Replay.Reader.Next(*Replay.Socket,
        TEXT("error"), Payload, [&]() { F.Pump(); }, 2.0));
    TestTrue(TEXT("Source identity refusal uses the stable subject code"), FromUtf8(Payload).Contains(TEXT("SUBJECT_CHANGED")));
    TestTrue(TEXT("the former token cannot initialize the replacement"), Replay.PeerClosed() && !F.Actor->IsInLiveLinkSet());
    return true;
}

class FMtoUPanelStateTestAccess
{
public:
    static void ReportLateEnd(FMtoULiveLinkSource& Source, uint64 SessionId)
    {
        Source.RecordSessionEnd({SessionId, TEXT("RECOVERY_REFUSED"), TEXT("late restore"), {},
            EMtoUDiagnosticSeverity::Error, TEXT("Linkage")});
    }
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelListenerTest, "MtoULiveLink.PanelState.Listener",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelListenerTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const TSharedPtr<FMtoULiveLinkSource> Previous = MtoUSetActiveSource(nullptr);
    ON_SCOPE_EXIT { MtoUSetActiveSource(Previous); };
    const FMtoUPanelSessionView Unavailable = MtoUGetPanelSessionView();
    TestFalse(TEXT("no source is active"), Unavailable.bSourceActive);
    TestTrue(TEXT("no source reports unavailable"), Unavailable.ListenerState == EMtoUListenerState::Unavailable);

    ISocketSubsystem* Sockets = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    if (!TestNotNull(TEXT("socket subsystem"), Sockets)) { return false; }
    FSocket* Reservation = BindLoopback(*Sockets, 0, true);
    if (!TestNotNull(TEXT("a separate listener reserves the port"), Reservation)) { return false; }
    ON_SCOPE_EXIT { DestroySocket(*Sockets, Reservation); };
    TSharedRef<FInternetAddr> Address = Sockets->CreateInternetAddr();
    Reservation->GetAddress(*Address);
    const uint16 Port = static_cast<uint16>(Address->GetPort());
    AddExpectedMessagePlain(TEXT("Failed to bind MtoU_LiveLink"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 1);
    const TSharedPtr<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    MtoUSetActiveSource(Source);
    TestTrue(TEXT("the reserved port reports failure"), PollUntil([]()
    {
        return MtoUGetPanelSessionView().ListenerState == EMtoUListenerState::Failed;
    }, 2.0));
    const FMtoUPanelSessionView Failed = MtoUGetPanelSessionView();
    TestEqual(TEXT("the bind failure has a stable code"), Failed.ListenerErrorCode,
        FString(TEXT("LISTENER_START_FAILED")));
    TestFalse(TEXT("the bind failure keeps the socket error"), Failed.ListenerRawError.IsEmpty());

    DestroySocket(*Sockets, Reservation);
    TestTrue(TEXT("listener retries the same port"), PollUntil([]()
    {
        return MtoUGetPanelSessionView().ListenerState == EMtoUListenerState::Listening;
    }, 2.0));
    const FMtoUPanelSessionView Listening = MtoUGetPanelSessionView();
    TestTrue(TEXT("listener is present and the error is cleared"),
        Listening.bSourceActive && Listening.ListenerErrorCode.IsEmpty()
            && Listening.ListenerRawError.IsEmpty() && Listening.LastDiagnostic.IsEmpty());
    TestEqual(TEXT("bound port is reported"), Listening.Port, Port);
    const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("MtoULiveLink"));
    if (TestTrue(TEXT("plugin descriptor exists"), Plugin.IsValid()))
    {
        TestEqual(TEXT("UPlug-in release comes from the descriptor"),
            Listening.UnrealPluginVersion, Plugin->GetDescriptor().VersionName);
    }
    TestEqual(TEXT("frozen protocol version"), Listening.ProtocolVersion, 12);
    TestTrue(TEXT("a new listener is idle without a peer"),
        Listening.Phase == EMtoUSessionPhase::Idle && Listening.Objects.IsEmpty()
            && !Listening.bConnected && !Listening.bEverConnected && Listening.MayaPluginVersion.IsEmpty());
    TestTrue(TEXT("listener recovery advances the revision"), Listening.DiagnosticRevision > Failed.DiagnosticRevision);
    Source->StopListener();
    const FMtoUPanelSessionView Stopped = MtoUGetPanelSessionView();
    TestTrue(TEXT("stopping the listener advances the snapshot"),
        Stopped.ListenerState == EMtoUListenerState::Stopped && !Stopped.bSourceActive
            && Stopped.DiagnosticRevision > Listening.DiagnosticRevision);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelDiagnosticsTest, "MtoULiveLink.PanelState.Diagnostics",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelDiagnosticsTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }

    AddExpectedMessagePlain(TEXT("Refused a connection of another protocol version"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, 1);
    uint64 LastRejected = 0;
    const auto Reject = [&](FMtoUSessionEndMaya& Maya, const TArray<uint8>& Bytes, const TCHAR* ExpectedCode)
    {
        TSharedPtr<FJsonObject> WireError;
        if (!TestTrue(TEXT("the attempted message is sent"), Maya.Send(Bytes))
            || !TestTrue(TEXT("the attempt receives an error"), Maya.ReadReply(TEXT("error"), WireError))
            || !TestTrue(TEXT("the peer closes after the refusal"), Maya.PeerClosed()))
        {
            return false;
        }
        const FMtoUPanelSessionView Panel = MtoUGetPanelSessionView();
        TestEqual(TEXT("wire error code"), WireError->GetStringField(TEXT("code")), FString(ExpectedCode));
        TestEqual(TEXT("the socket close keeps the explicit reason"), Panel.LastEndReason.Code, FString(ExpectedCode));
        TestEqual(TEXT("the most recent diagnostic names the same refusal"), Panel.LastDiagnostic.Code, FString(ExpectedCode));
        TestTrue(TEXT("the attempted session is newer"),
            Panel.Phase == EMtoUSessionPhase::Error && Panel.LastEndReason.SessionId > LastRejected
                && !Panel.LastEndReason.RawMessage.IsEmpty());
        LastRejected = Panel.LastEndReason.SessionId;
        return true;
    };
    {
        FMtoUSessionEndMaya Invalid(F);
        Invalid.Socket = ConnectLoopback(*F.Sockets, F.Port);
        if (!Reject(Invalid, Packet(TEXT("{")), TEXT("INVALID_MESSAGE"))) { return false; }
    }
    {
        FMtoUSessionEndMaya WrongVersion(F);
        WrongVersion.Socket = ConnectLoopback(*F.Sockets, F.Port);
        if (!Reject(WrongVersion, Packet(TEXT(
            "{\"type\":\"hello\",\"version\":11,\"plugin_version\":\"test-old\",\"host\":\"maya\","
            "\"maya_version\":\"2024\",\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},\"capabilities\":{}}")),
            TEXT("PROTOCOL_VERSION_MISMATCH"))) { return false; }
        TestEqual(TEXT("the rejected release is available for diagnosis"),
            MtoUGetPanelSessionView().MayaPluginVersion, FString(TEXT("test-old")));
    }
    UMtoULiveLinkBinding* const Binding = F.Actor->GetBinding();
    F.Actor->SetBinding(nullptr);
    {
        FMtoUSessionEndMaya NoBinding(F);
        if (!NoBinding.Connect(*this, false)
            || !Reject(NoBinding, F.InitPacket(), TEXT("INVALID_BINDING"))) { return false; }
        TestEqual(TEXT("the actor exposes the same stable rejection code"),
            F.Actor->GetConnectionErrorCode(), FString(TEXT("INVALID_BINDING")));
    }

    F.Actor->SetBinding(Binding);
    FMtoUSessionEndMaya Primary(F);
    Primary.Socket = ConnectLoopback(*F.Sockets, F.Port);
    if (!TestTrue(TEXT("a valid greeting names the new Maya release"), Primary.Send(Packet(TEXT(
        "{\"type\":\"hello\"," MTOU_PROTOCOL_VERSION_FIELD ",\"maya_subject_id\":\"automation-subject\","
        "\"plugin_version\":\"test-current\",\"host\":\"maya\",\"maya_version\":\"2024\","
        "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},\"capabilities\":{}}"))))
        || !Primary.ReceiveGreeting(*this) || !Primary.Negotiate(*this)) { return false; }
    if (!TestTrue(TEXT("the new session reports connected"), PollUntil([]()
        { return MtoUGetPanelSessionView().bConnected; }))) { return false; }
    const FMtoUPanelSessionView Connected = MtoUGetPanelSessionView();
    TestTrue(TEXT("connected clears the old failure and keeps the negotiated set"),
        Connected.bEverConnected && Connected.LastEndReason.IsEmpty() && Connected.LastDiagnostic.IsEmpty()
            && Connected.Phase == EMtoUSessionPhase::Connected && Connected.TimeControl.bConnected
            && Connected.Objects.Num() == 1 && static_cast<uint64>(Primary.SessionId) > LastRejected);
    TestEqual(TEXT("new Maya release replaces the old one"), Connected.MayaPluginVersion, FString(TEXT("test-current")));
    if (Connected.Objects.Num() == 1)
    {
        const FMtoUSessionObjectSummary& Object = Connected.Objects[0];
        TestTrue(TEXT("the summary identifies the actual Binding actor and workflow"),
            Object.Actor.Get() == F.Actor && Object.ActorPath == F.Actor->GetPathName()
                && Object.ActorLabel == F.Actor->GetActorNameOrLabel() && Object.BindingName == Binding->GetName()
                && Object.ObjectId == TEXT("character") && Object.Workflow == TEXT("animation")
                && Object.ConnectionState == F.Actor->GetConnectionState() && Object.DisplayTarget == F.Actor->GetDisplayTarget());
    }
    FMtoUPanelStateTestAccess::ReportLateEnd(*F.Source, LastRejected);
    TestEqual(TEXT("a delayed older end is ignored"), MtoUGetPanelSessionView().DiagnosticRevision,
        Connected.DiagnosticRevision);

    FMtoUSessionEndMaya Secondary(F);
    Secondary.Socket = ConnectLoopback(*F.Sockets, F.Port);
    TSharedPtr<FJsonObject> WireError;
    TestTrue(TEXT("a concurrent connection is refused"), Secondary.ReadReply(TEXT("error"), WireError));
    const FMtoUPanelSessionView AfterSecondary = MtoUGetPanelSessionView();
    TestTrue(TEXT("a secondary attempt has its own id and leaves the main session connected"),
        AfterSecondary.LastConnectionRefusal.Code == TEXT("SECOND_CLIENT_REJECTED")
            && AfterSecondary.LastConnectionRefusal.SessionId > static_cast<uint64>(Primary.SessionId)
            && AfterSecondary.bConnected && AfterSecondary.LastDiagnostic.IsEmpty()
            && AfterSecondary.LastEndReason.IsEmpty() && AfterSecondary.Objects.Num() == 1);
    Primary.Drop();
    TestTrue(TEXT("the transport close is observed"), F.WaitSessionOver());
    const FMtoUPanelSessionView Interrupted = MtoUGetPanelSessionView();
    TestTrue(TEXT("EOF records a transport interruption for the main session"),
        Interrupted.LastEndReason.Code == TEXT("STREAM_INTERRUPTED")
            && Interrupted.LastEndReason.SessionId == static_cast<uint64>(Primary.SessionId)
            && Interrupted.Phase == EMtoUSessionPhase::Ended && Interrupted.bEverConnected
            && !Interrupted.bConnected && Interrupted.Objects.IsEmpty());
    TestTrue(TEXT("the main session end updates its own diagnostic and retains the connection refusal"),
        Interrupted.LastDiagnostic.Code == Interrupted.LastEndReason.Code
            && Interrupted.LastDiagnostic.SessionId == Interrupted.LastEndReason.SessionId
            && Interrupted.LastConnectionRefusal.Code == AfterSecondary.LastConnectionRefusal.Code
            && Interrupted.LastConnectionRefusal.SessionId == AfterSecondary.LastConnectionRefusal.SessionId);

    FMtoUSessionEndMaya PeerStop(F);
    if (!PeerStop.Connect(*this, true)) { return false; }
    TestTrue(TEXT("Maya sends a concrete reason before closing"), PeerStop.Send(Packet(FString::Printf(
        TEXT("{\"type\":\"restart_cancel\",\"session_id\":%d,\"code\":\"SUBJECT_CHANGED\","
             "\"detail\":\"Maya scene replaced\"}"), PeerStop.SessionId))));
    TestTrue(TEXT("the peer-requested stop closes the transport"), PeerStop.PeerClosed());
    const FMtoUDiagnosticRecord PeerReason = MtoUGetPanelSessionView().LastEndReason;
    TestTrue(TEXT("the peer's reason and raw detail survive transport closure"),
        PeerReason.SessionId == static_cast<uint64>(PeerStop.SessionId) && PeerReason.Code == TEXT("SUBJECT_CHANGED")
            && (PeerReason.RawMessage == TEXT("Maya scene replaced") || PeerReason.RawDetails == TEXT("Maya scene replaced")));
    if (!TestTrue(TEXT("the stopped peer no longer owns the actor"), F.WaitSessionOver())) { return false; }

    Binding->PreviewStaticMesh = NewObject<UStaticMesh>(GetTransientPackage());
    USkeletalMesh* Generated = DuplicateObject<USkeletalMesh>(Binding->SkeletalMesh.Get(), F.Actor);
    if (!TestNotNull(TEXT("test generated preview"), Generated)) { return false; }
    Generated->ClearFlags(RF_Public | RF_Standalone);
    Generated->SetFlags(RF_Transient);
    if (!TestTrue(TEXT("the model preview is prepared"), FMtoUPreviewReadinessTestAccess::Begin(*F.Actor)
        && FMtoUPreviewReadinessTestAccess::Commit(*F.Actor, Generated, false, TEXT("test preview")))) { return false; }
    FMtoUSessionEndMaya BoneOnly(F);
    TSharedPtr<FJsonObject> ModelReady;
    if (!BoneOnly.Connect(*this, false) || !TestTrue(TEXT("bone-only Model preview reaches Ready"),
        BoneOnly.Send(Packet(FString::Printf(
            TEXT("{\"type\":\"init\"," MTOU_PROTOCOL_VERSION_FIELD ",\"revision\":9,\"workflow\":\"model\","
                 "\"blendshapes_enabled\":false,\"bones\":[%s],\"curves\":[],\"object_id\":\"character\","
                 "\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"]}"), *F.Bones)))
        && BoneOnly.ReadReply(TEXT("ready"), ModelReady)
        && PollUntil([]() { return MtoUGetPanelSessionView().bConnected; }))) { return false; }
    const FMtoUPanelSessionView Warning = MtoUGetPanelSessionView();
    TestTrue(TEXT("a usable negotiation warning replaces the old error and stays connected"),
        Warning.LastDiagnostic.Code == TEXT("PREVIEW_BONE_ONLY")
            && Warning.LastDiagnostic.Severity == EMtoUDiagnosticSeverity::Warning
            && Warning.LastEndReason.IsEmpty() && Warning.bConnected
            && F.Actor->GetConnectionErrorCode() == Warning.LastDiagnostic.Code);

    StartAndFailRefresh(*F.Actor);
    if (TestTrue(TEXT("refresh still sends the wire stop state"), BoneOnly.ReadReply(TEXT("restart_state"), ModelReady)))
    {
        TestEqual(TEXT("refresh uses the existing wire stop code"),
            ModelReady->GetStringField(TEXT("code")), FString(TEXT("RESTART_CANCELLED")));
    }
    TestEqual(TEXT("the panel distinguishes an explicit refresh"),
        MtoUGetPanelSessionView().LastEndReason.Code, FString(TEXT("PREVIEW_REFRESH_STOPPED")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelEndPreviewTest, "MtoULiveLink.PanelState.EndPreview",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelEndPreviewTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }

    FString Error;
    FString Code;
    TestFalse(TEXT("ending from idle fails"), MtoURequestEndPreview(Error, Code));
    TestEqual(TEXT("idle returns the stable code"), Code, FString(TEXT("NO_ACTIVE_SESSION")));
    TestEqual(TEXT("idle returns the request explanation"), Error, FString(TEXT("No active preview session to end.")));

    {
        FMtoUSessionEndMaya NoHello(F);
        NoHello.Socket = ConnectLoopback(*F.Sockets, F.Port);
        if (!TestTrue(TEXT("the socket is accepted before any greeting"), NoHello.Socket && PollUntil([]()
            { return MtoUGetPanelSessionView().Phase == EMtoUSessionPhase::Validating; }))) { return false; }
        TestTrue(TEXT("an accepted socket is enough to end preview"), MtoURequestEndPreview(Error, Code));
        TSharedPtr<FJsonObject> WireError;
        if (TestTrue(TEXT("a peer without a session identity gets a greeting error"),
            NoHello.ReadReply(TEXT("error"), WireError)))
        {
            TestEqual(TEXT("the pre-greeting stop retains the wire code"),
                WireError->GetStringField(TEXT("code")), FString(TEXT("RESTART_CANCELLED")));
        }
        TestTrue(TEXT("the ungreeted socket closes"), NoHello.PeerClosed());
        TestEqual(TEXT("the pre-greeting stop has the panel reason"),
            MtoUGetPanelSessionView().LastEndReason.Code, FString(TEXT("USER_STOPPED")));
    }

    for (const bool bNegotiate : {false, true})
    {
        FMtoUSessionEndMaya Maya(F);
        if (!Maya.Connect(*this, bNegotiate)) { return false; }
        TestTrue(TEXT("end accepts a validating or fully negotiated connection"), MtoURequestEndPreview(Error, Code));
        TestTrue(TEXT("acceptance clears output errors"), Error.IsEmpty() && Code.IsEmpty());
        const FMtoUPanelSessionView Ended = MtoUGetPanelSessionView();
        TestTrue(TEXT("the panel records the operator stop synchronously"),
            Ended.LastEndReason.Code == TEXT("USER_STOPPED") && Ended.Phase == EMtoUSessionPhase::Ended
                && Ended.LastEndReason.SessionId == static_cast<uint64>(Maya.SessionId));
        TSharedPtr<FJsonObject> WireState;
        if (TestTrue(TEXT("Maya receives the stop state"), Maya.ReadReply(TEXT("restart_state"), WireState)))
        {
            TestEqual(TEXT("the wire stop code keeps its existing meaning"),
                WireState->GetStringField(TEXT("code")), FString(TEXT("RESTART_CANCELLED")));
        }
        TestTrue(TEXT("the ended connection closes"), Maya.PeerClosed());
        TestTrue(TEXT("the ended session releases its actors"), F.WaitSessionOver());
        TestEqual(TEXT("close does not overwrite the local reason"),
            MtoUGetPanelSessionView().LastEndReason.Code, FString(TEXT("USER_STOPPED")));
    }

    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true)) { return false; }
    FMtoURestartTestAccess::Clock(*F.Source, 100.0);
    MtoURequestStreamingSessionEnd(*F.Actor);
    FString Permit;
    if (!Maya.FinishCoordination(*this, 1, Permit)) { return false; }
    Maya.Drop();
    const FMtoUPanelSessionView Waiting = MtoUGetPanelSessionView();
    TestTrue(TEXT("the reconnect owns the intent while both transports are absent"),
        FMtoURestartTestAccess::WorkerSession(*F.Source) == 0 && F.WaitSessionOver()
            && Waiting.Phase == EMtoUSessionPhase::Reconnecting && Waiting.LastEndReason.IsEmpty());
    TestTrue(TEXT("end accepts the waiting reconnect"), MtoURequestEndPreview(Error, Code));
    const FMtoURestartOperation Operation = FMtoURestartTestAccess::Operation(*F.Source);
    TestTrue(TEXT("the permit is revoked with the existing wire code"),
        Operation.Phase == FMtoURestartOperation::EPhase::Stopped && Operation.Token.IsEmpty()
            && Operation.Code == TEXT("RESTART_CANCELLED"));
    const FMtoUDiagnosticRecord Reason = MtoUGetPanelSessionView().LastEndReason;
    TestTrue(TEXT("waiting cancellation records the local reason and its session"),
        Reason.Code == TEXT("USER_STOPPED") && Reason.SessionId == static_cast<uint64>(Maya.SessionId));
    TestFalse(TEXT("ending again after cancellation is refused"), MtoURequestEndPreview(Error, Code));
    TestEqual(TEXT("the second request is idle"), Code, FString(TEXT("NO_ACTIVE_SESSION")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelLinkageTest, "MtoULiveLink.PanelState.Linkage",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelLinkageTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    FString Error;
    FString Code;
    const auto Refused = [&](bool bAccepted, const TCHAR* ExpectedCode)
    {
        return TestTrue(TEXT("refusal supplies a stable code and explanation"),
            !bAccepted && !Error.IsEmpty() && Code == ExpectedCode);
    };
    {
        const TSharedPtr<FMtoULiveLinkSource> Previous = MtoUSetActiveSource(nullptr);
        ON_SCOPE_EXIT { MtoUSetActiveSource(Previous); };
        Refused(MtoUPairLinkageTarget(*F.Actor, TEXT("character"), Error, Code), TEXT("SOURCE_UNAVAILABLE"));
        Refused(MtoURequestRemoveSecondaryObject(Error, Code), TEXT("SOURCE_UNAVAILABLE"));
        Refused(MtoURequestLinkageEnter(1, Error, Code), TEXT("SOURCE_UNAVAILABLE"));
        Refused(MtoURequestLinkageLeave(TEXT("realtime"), 1, Error, Code), TEXT("SOURCE_UNAVAILABLE"));
        Refused(MtoURequestEndPreview(Error, Code), TEXT("SOURCE_UNAVAILABLE"));
    }
    Refused(MtoUPairLinkageTarget(*F.Actor, TEXT("bad_id"), Error, Code), TEXT("INVALID_OBJECT_ID"));
    Refused(MtoURequestRemoveSecondaryObject(Error, Code), TEXT("NO_SECONDARY_OBJECT"));
    Refused(MtoURequestLinkageEnter(1, Error, Code), TEXT("LINKAGE_NOT_ACTIVE"));
    Refused(MtoURequestLinkageLeave(TEXT("realtime"), 1, Error, Code), TEXT("LINKAGE_NOT_ACTIVE"));
    AMtoULiveLinkActor* Secondary = F.Place();
    if (!TestNotNull(TEXT("a secondary Binding actor is placed"), Secondary)) { return false; }
    Refused(MtoUPairLinkageTarget(*Secondary, TEXT("character"), Error, Code), TEXT("TARGET_ALREADY_PAIRED"));
    TestTrue(TEXT("pairing the secondary object succeeds and clears previous errors"),
        MtoUPairLinkageTarget(*Secondary, TEXT("secondary"), Error, Code) && Error.IsEmpty() && Code.IsEmpty());

    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, false)) { return false; }
    const TCHAR* Set = TEXT("[\"character\",\"secondary\"]");
    TArray<uint8> Init = F.InitPacket(Set);
    Init.Append(F.InitPacket(Set, FMtoUObjectIds::Secondary));
    TSharedPtr<FJsonObject> Reply;
    if (!TestTrue(TEXT("both objects negotiate"),
        Maya.Send(Init) && Maya.ReadReply(TEXT("ready"), Reply) && Maya.ReadReply(TEXT("ready"), Reply)
            && PollUntil([]() { return MtoUGetPanelSessionView().bConnected; }))) { return false; }
    const FMtoUPanelSessionView FullSet = MtoUGetPanelSessionView();
    TestTrue(TEXT("the panel lists the negotiated secondary"),
        FullSet.Objects.Num() == 2 && FullSet.Objects[1].ObjectId == TEXT("secondary")
            && FullSet.Objects[1].Actor.Get() == Secondary);
    TestFalse(TEXT("the multi-object session has no cache controls"), MtoUGetSessionCachePlaybackView().bConnected);
    TestTrue(TEXT("removal reports accepted with no error"),
        MtoURequestRemoveSecondaryObject(Error, Code) && Error.IsEmpty() && Code.IsEmpty());
    TestTrue(TEXT("the peer confirms the secondary was removed"), Maya.ReadReply(TEXT("object_removed"), Reply));
    const FMtoUPanelSessionView Reduced = MtoUGetPanelSessionView();
    TestTrue(TEXT("the object set changes without disconnecting"),
        Reduced.Objects.Num() == 1 && Reduced.bConnected && Reduced.DiagnosticRevision > FullSet.DiagnosticRevision);

    for (const bool bReturnToRealtimeFirst : {true, false})
    {
        const int32 EnterRevision = MtoUGetLinkageView().Identity.ModeRevision + 1;
        if (!TestTrue(TEXT("enter linkage accepts its structured overload"),
                MtoURequestLinkageEnter(EnterRevision, Error, Code) && Error.IsEmpty() && Code.IsEmpty())
            || !TestTrue(TEXT("Maya receives the entry"), Maya.ReadReply(TEXT("mode_state"), Reply))
            || !Maya.ConfirmLinkage(*this, EnterRevision)
            || !TestTrue(TEXT("Maya receives the active mode"), Maya.ReadReply(TEXT("mode_state"), Reply))) { return false; }
        TestFalse(TEXT("Sequence authority hides realtime metrics"), MtoUGetSessionRealtimeMetrics().IsSet());
        int32 ExpectedRevision = EnterRevision + 1;
        if (bReturnToRealtimeFirst)
        {
            TestTrue(TEXT("returning to realtime keeps the writers borrowed"),
                MtoURequestLinkageLeave(TEXT("realtime"), ExpectedRevision++, Error, Code)
                    && Error.IsEmpty() && Code.IsEmpty() && MtoUGetTimeControlView().bTakeoverHeld);
        }
        const int32 PreviouslyRestored = F.Hooks.RestoreCalls;
        TestTrue(TEXT("ending preview accepts the existing leave path"),
            MtoURequestEndPreview(Error, Code) && Error.IsEmpty() && Code.IsEmpty());
        TestEqual(TEXT("end hands the writers back exactly once"), F.Hooks.RestoreCalls, PreviouslyRestored + 1);
        const FMtoUTimeControlView Time = MtoUGetTimeControlView();
        TestTrue(TEXT("the linkage leave advances revision and gives time back to Maya"),
            !Time.bTakeoverHeld && Time.ModeRevision == ExpectedRevision && Time.Authority == EMtoUTimeAuthority::Maya);
        if (bReturnToRealtimeFirst)
        {
            TestTrue(TEXT("Maya receives the return to realtime"), Maya.ReadReply(TEXT("mode_state"), Reply));
        }
        TestTrue(TEXT("Maya receives the end-mode state"), Maya.ReadReply(TEXT("mode_state"), Reply));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPanelCacheControlsTest, "MtoULiveLink.PanelState.CacheAndMetrics",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPanelCacheControlsTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUSessionEndFixture F;
    ON_SCOPE_EXIT { F.Close(); };
    if (!F.Open(*this)) { return false; }
    TestFalse(TEXT("idle provides no realtime metrics"), MtoUGetSessionRealtimeMetrics().IsSet());
    TestTrue(TEXT("idle cache commands safely decline"),
        !MtoUGetSessionCachePlaybackView().bConnected && !MtoUStartSessionCachedPlayback()
            && !MtoUPauseSessionCachedPlayback() && !MtoUResumeSessionCachedPlayback()
            && !MtoUStopSessionCachedPlayback() && !MtoUSeekSessionCachedPlayback(1)
            && !MtoUSetSessionCachedLoopEnabled(true));
    FMtoUSessionEndMaya Maya(F);
    if (!Maya.Connect(*this, true)) { return false; }
    TestTrue(TEXT("a realtime session has metrics without an actor argument"),
        PollUntil([]() { return MtoUGetSessionRealtimeMetrics().IsSet(); }));

    const USkeletalMesh* Mesh = F.Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset();
    if (!TestNotNull(TEXT("the negotiated skeletal mesh exists"), Mesh)) { return false; }
    const FString Transforms = PoseTransformsJson(Mesh->GetRefSkeleton());
    const TArray<uint8> First = Packet(FString::Printf(
        TEXT("{\"type\":\"cache_frame\",\"index\":0,\"transforms\":[%s],\"curves\":[]}"), *Transforms));
    const TArray<uint8> Second = Packet(FString::Printf(
        TEXT("{\"type\":\"cache_frame\",\"index\":1,\"transforms\":[%s],\"curves\":[]}"), *Transforms));
    TArray<uint8> Upload = Packet(FString::Printf(
        TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":24,"
             "\"start_frame\":1,\"end_frame\":2,\"frame_count\":2,\"payload_size\":%d}"),
        First.Num() + Second.Num()));
    Upload.Append(First);
    Upload.Append(Second);
    Upload.Append(Packet(TEXT("{\"type\":\"cache_end\"}")));
    TSharedPtr<FJsonObject> Reply;
    if (!TestTrue(TEXT("an actual cache upload reaches Ready"),
            Maya.Send(Upload) && Maya.ReadReply(TEXT("cache_ready"), Reply))) { return false; }
    const FMtoUCachePlaybackView Ready = MtoUGetSessionCachePlaybackView();
    TestTrue(TEXT("session and actor read the same cache"),
        Ready.CanPlay() && Ready.State == F.Actor->GetCachePlaybackView().State && Ready.FrameCount == 2);
    TestTrue(TEXT("cache controls time and hides the realtime snapshot"),
        MtoUGetPanelSessionView().TimeControl.Authority == EMtoUTimeAuthority::Cache
            && !MtoUGetSessionRealtimeMetrics().IsSet());
    TestFalse(TEXT("seeking outside the uploaded range is refused"), MtoUSeekSessionCachedPlayback(0));
    TestEqual(TEXT("a rejected cache command has a structured diagnostic"),
        MtoUGetPanelSessionView().LastDiagnostic.Code, FString(TEXT("CACHE_SEEK_INVALID")));
    TestTrue(TEXT("cache play is accepted"), MtoUStartSessionCachedPlayback());
    TestTrue(TEXT("one frame is applied while playback is running"), PollUntil([&]()
    {
        F.Pump();
        return MtoUGetSessionCachePlaybackView().CanPause()
            && MtoUGetSessionCachePlaybackView().bHasAppliedSourceFrame;
    }));
    TestTrue(TEXT("cache pause is accepted"), MtoUPauseSessionCachedPlayback());
    TestTrue(TEXT("cached seek is accepted"), MtoUSeekSessionCachedPlayback(1));
    TestTrue(TEXT("cached loop is accepted"), MtoUSetSessionCachedLoopEnabled(true));
    const FMtoUCachePlaybackView Positioned = MtoUGetSessionCachePlaybackView();
    TestTrue(TEXT("the cache snapshot reflects seek and loop"),
        Positioned.bLoopEnabled && Positioned.bPositionedBySeek && Positioned.CurrentSourceFrame == 1);
    TestTrue(TEXT("cache resume is accepted"), MtoUResumeSessionCachedPlayback());
    TestTrue(TEXT("cache stop is accepted"), MtoUStopSessionCachedPlayback());
    TestTrue(TEXT("actor and panel see the same stopped cache"),
        MtoUGetSessionCachePlaybackView().State == EMtoUCacheState::Stopped
            && F.Actor->GetCachePlaybackView().State == EMtoUCacheState::Stopped);
    return true;
}
#endif
