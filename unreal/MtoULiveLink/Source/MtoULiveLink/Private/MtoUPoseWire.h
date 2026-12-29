// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"

class FJsonValue;
struct FMtoURawBind;
struct FMtoUPoseMathFailure;

enum class EMtoUPoseKind : uint8
{
    Realtime = 1,
    Cache = 2,
};

struct FMtoUPoseRowIdentity
{
    uint32 Slot = 0;
    uint32 SnapshotRevision = 0;
    uint32 BoneCount = 0;
    uint32 CurveCount = 0;

    bool operator==(const FMtoUPoseRowIdentity& Other) const = default;
};

struct FMtoUPoseRowHeader
{
    FMtoUPoseRowIdentity Identity;
    int32 DataOffset = 0;
};

/** Validated byte layout and metadata. The matrix and curve bytes stay in the payload. */
struct FMtoUPosePacket
{
    EMtoUPoseKind Kind = EMtoUPoseKind::Realtime;
    int32 SessionId = 0;
    int32 SetRevision = 0;
    int32 SpaceRevision = 0;
    double MayaFrame = 0.0;
    double SceneFps = 0.0;
    int32 PayloadBytes = 0;
    TArray<FMtoUPoseRowHeader, TInlineAllocator<2>> Rows;
    int32 UploadId = 0;
    uint32 CacheIndex = 0;
    // Zero is ordinary realtime. Only a following sample carries this tag.
    int32 ModeRevision = 0;
};

struct FMtoUPoseCacheIntake
{
    int32 UploadId = 0;
    uint32 NextIndex = 0;
    uint32 FrameCount = 0;
    int32 StartFrame = 0;
    double SceneFps = 0.0;
    int64 PayloadSize = 0;
    int64 ReceivedPayloadBytes = 0;
};

/** Values from the current owners, read together when admitting a packet. */
struct FMtoUPoseIntake
{
    int32 SessionId = 0;
    int32 SetRevision = 0;
    int32 SpaceRevision = 0;
    TConstArrayView<FMtoUPoseRowIdentity> Objects;
    bool bCacheNegotiated = false;
    bool bSequenceNegotiated = false;
    // Expected realtime tag: non-zero only while actively following.
    int32 ModeRevision = 0;
    const FMtoUPoseCacheIntake* Cache = nullptr;
    // A refused begin can still have its own frames in flight.
    int32 RejectedCacheUploadId = 0;
};

struct FMtoUPoseRejection
{
    // An empty code is a silent drop. Discard applies to the active upload
    // only when its identity matches the rejected packet.
    const TCHAR* Code = nullptr;
    FString Detail;
    bool bClose = false;
    bool bDiscardUpload = false;
    int32 UploadId = 0;
};

struct FMtoUDecodedPoseRow
{
    TArray<FMatrix> Worlds;
    TArray<float> Curves;
};

struct FMtoUDecodedPose
{
    TArray<FMtoUDecodedPoseRow, TInlineAllocator<2>> Rows;
};

namespace MtoUPoseWire
{
    bool HasMagic(TConstArrayView<uint8> Payload);

    // Use after FMtoUFrameDecoder extracts one length-bounded payload. Failure
    // is always structural INVALID_MESSAGE and closes the session.
    bool Inspect(TConstArrayView<uint8> Payload, FMtoUPosePacket& OutPacket, FString& OutError);

    // Admission is read-only. Apply any rejection to the owning session
    // or upload before presenting another payload for admission.
    bool ValidateIdentity(
        const FMtoUPosePacket& Packet, const FMtoUPoseIntake& Intake, FMtoUPoseRejection& OutRejection);

    // After Inspect and ValidateIdentity, pass the same, still immutable payload.
    bool Decode(TConstArrayView<uint8> Payload, const FMtoUPosePacket& Packet,
        FMtoUDecodedPose& OutPose, FMtoUPoseRejection& OutRejection);

    // Use the same failure routing for a numerical conversion after decoding.
    FMtoUPoseRejection RejectPoseMath(
        const FMtoUPosePacket& Packet, uint32 Slot, const FMtoUPoseMathFailure& Failure);
}

bool ParseMtoURawBind(const TSharedPtr<FJsonValue>& Value, int32 BoneIndex,
    FMtoURawBind& OutBind, FString& OutError);
