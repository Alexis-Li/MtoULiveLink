// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUPoseWire.h"

#include "MtoULiveLinkProtocol.h"
#include "MtoUPoseMath.h"

namespace
{
constexpr int32 HeaderBytes = 40;
constexpr int32 RowHeaderBytes = 16;
constexpr uint64 MatrixBytes = 16 * sizeof(double);
constexpr uint64 CurveBytes = sizeof(float);
constexpr uint8 Magic[] = {'M', '2', 'U', 'P'};

uint32 ReadU32(const uint8* Bytes)
{
    return static_cast<uint32>(Bytes[0])
        | (static_cast<uint32>(Bytes[1]) << 8)
        | (static_cast<uint32>(Bytes[2]) << 16)
        | (static_cast<uint32>(Bytes[3]) << 24);
}

double ReadF64(const uint8* Bytes)
{
    const uint64 Bits = ReadU32(Bytes) | (static_cast<uint64>(ReadU32(Bytes + 4)) << 32);
    double Value;
    FMemory::Memcpy(&Value, &Bits, sizeof(Value));
    return Value;
}

float ReadF32(const uint8* Bytes)
{
    const uint32 Bits = ReadU32(Bytes);
    float Value;
    FMemory::Memcpy(&Value, &Bits, sizeof(Value));
    return Value;
}

bool ReadPositiveIdentity(const uint8* Bytes, int32& OutId)
{
    const uint32 Value = ReadU32(Bytes);
    if (Value == 0 || Value > MAX_int32)
    {
        return false;
    }
    OutId = static_cast<int32>(Value);
    return true;
}

uint64 RowDataBytes(const FMtoUPoseRowIdentity& Row)
{
    // Even both maximum u32 counts fit in 40 bits after scaling and adding.
    // The caller compares the result to remaining bytes before adding to an offset.
    return MatrixBytes * Row.BoneCount + CurveBytes * Row.CurveCount;
}

FMtoUPoseRejection CacheRejection(const FMtoUPosePacket& Packet,
    const TCHAR* Code, FString Detail, bool bDiscard = true)
{
    FMtoUPoseRejection Rejection;
    Rejection.Code = Code;
    Rejection.Detail = MoveTemp(Detail);
    Rejection.bDiscardUpload = bDiscard;
    Rejection.UploadId = Packet.UploadId;
    return Rejection;
}

FMtoUPoseRejection StructuralRejection(FString Detail)
{
    FMtoUPoseRejection Rejection;
    Rejection.Code = TEXT("INVALID_MESSAGE");
    Rejection.Detail = MoveTemp(Detail);
    Rejection.bClose = true;
    return Rejection;
}
}

bool MtoUPoseWire::HasMagic(TConstArrayView<uint8> Payload)
{
    return Payload.Num() >= UE_ARRAY_COUNT(Magic)
        && FMemory::Memcmp(Payload.GetData(), Magic, UE_ARRAY_COUNT(Magic)) == 0;
}

bool MtoUPoseWire::Inspect(TConstArrayView<uint8> Payload, FMtoUPosePacket& OutPacket, FString& OutError)
{
    OutPacket = {};
    OutError.Reset();
    if (Payload.Num() < HeaderBytes || Payload.Num() > FMtoUProtocol::MaxMessageBytes
        || !HasMagic(Payload))
    {
        OutError = TEXT("Invalid binary pose header or payload length.");
        return false;
    }

    FMtoUPosePacket Packet;
    Packet.PayloadBytes = Payload.Num();
    const uint8* Bytes = Payload.GetData();
    const uint16 ObjectCount = Bytes[6] | (static_cast<uint16>(Bytes[7]) << 8);
    Packet.Kind = static_cast<EMtoUPoseKind>(Bytes[5]);
    if (Bytes[4] != 1
        || (Packet.Kind != EMtoUPoseKind::Realtime && Packet.Kind != EMtoUPoseKind::Cache)
        || ObjectCount == 0 || ObjectCount > FMtoUProtocol::MaxSetObjects)
    {
        OutError = TEXT("Invalid binary pose layout, kind or object count.");
        return false;
    }
    if (!ReadPositiveIdentity(Bytes + 8, Packet.SessionId)
        || !ReadPositiveIdentity(Bytes + 12, Packet.SetRevision)
        || !ReadPositiveIdentity(Bytes + 16, Packet.SpaceRevision))
    {
        OutError = TEXT("Binary pose session, set and space identities must be positive int32 values.");
        return false;
    }

    Packet.MayaFrame = ReadF64(Bytes + 24);
    Packet.SceneFps = ReadF64(Bytes + 32);
    if (!FMath::IsFinite(Packet.MayaFrame) || !FMath::IsFinite(Packet.SceneFps)
        || Packet.SceneFps < FMtoUProtocol::MinCacheFps || Packet.SceneFps > FMtoUProtocol::MaxCacheFps)
    {
        OutError = TEXT("Binary pose frame and scene rate must be finite; rate must be 1 through 60.");
        return false;
    }
    const uint64 MetadataBytes = ReadU32(Bytes + 20);
    const uint64 PayloadBytes = Packet.PayloadBytes;
    if (MetadataBytes > PayloadBytes - HeaderBytes
        || (Packet.Kind == EMtoUPoseKind::Realtime && MetadataBytes != 0 && MetadataBytes != 4)
        || (Packet.Kind == EMtoUPoseKind::Cache && MetadataBytes != 8))
    {
        OutError = TEXT("Invalid binary pose metadata length.");
        return false;
    }

    // The row boundaries belong to the packet, even when it names an obsolete
    // set. Do not let a stale identity hide an incomplete or oversized row.
    uint64 Offset = HeaderBytes + MetadataBytes;
    for (uint16 RowIndex = 0; RowIndex < ObjectCount; ++RowIndex)
    {
        if (PayloadBytes - Offset < RowHeaderBytes)
        {
            OutError = FString::Printf(TEXT("Binary pose object %u has a truncated row header."), RowIndex);
            return false;
        }
        const uint8* RowBytes = Bytes + Offset;
        Offset += RowHeaderBytes;
        const FMtoUPoseRowIdentity Row = {ReadU32(RowBytes), ReadU32(RowBytes + 4),
            ReadU32(RowBytes + 8), ReadU32(RowBytes + 12)};
        const uint64 DataBytes = RowDataBytes(Row);
        if (DataBytes > PayloadBytes - Offset)
        {
            OutError = FString::Printf(TEXT("Binary pose object %u has truncated matrix or curve bytes."), RowIndex);
            return false;
        }
        Packet.Rows.Add({Row, static_cast<int32>(Offset)});
        Offset += DataBytes;
    }
    if (Offset != PayloadBytes)
    {
        OutError = TEXT("Binary pose has trailing bytes after the last object.");
        return false;
    }

    const uint8* Metadata = Bytes + HeaderBytes;
    if (Packet.Kind == EMtoUPoseKind::Cache)
    {
        if (!ReadPositiveIdentity(Metadata, Packet.UploadId))
        {
            OutError = TEXT("Binary pose cache upload identity must be a positive int32.");
            return false;
        }
        Packet.CacheIndex = ReadU32(Metadata + 4);
    }
    else if (MetadataBytes == 4 && !ReadPositiveIdentity(Metadata, Packet.ModeRevision))
    {
        OutError = TEXT("Realtime pose mode revision must be a positive int32.");
        return false;
    }

    OutPacket = MoveTemp(Packet);
    return true;
}

bool MtoUPoseWire::ValidateIdentity(
    const FMtoUPosePacket& Packet, const FMtoUPoseIntake& Intake, FMtoUPoseRejection& OutRejection)
{
    OutRejection = {};
    const bool bCache = Packet.Kind == EMtoUPoseKind::Cache;
    const FMtoUPoseCacheIntake* Cache = Intake.Cache;
    if ((Packet.ModeRevision > 0 && !Intake.bSequenceNegotiated) || (bCache && !Intake.bCacheNegotiated))
    {
        OutRejection.Code = TEXT("CAPABILITY_NOT_NEGOTIATED");
        OutRejection.Detail = bCache ? TEXT("cache") : TEXT("sequence_follow");
        return false;
    }
    if (Packet.SessionId != Intake.SessionId)
    {
        const FString Detail = FString::Printf(
            TEXT("Pose session %d does not match the current session %d."), Packet.SessionId, Intake.SessionId);
        OutRejection = StructuralRejection(Detail);
        return false;
    }
    // A sample already in transit at a change of clock must not replace
    // a current sample. It is neither a protocol error nor a cache failure.
    if (!bCache && Packet.ModeRevision != Intake.ModeRevision)
    {
        return false;
    }
    if (bCache && Packet.UploadId == Intake.RejectedCacheUploadId)
    {
        return false;
    }
    if (bCache && (!Cache || Cache->UploadId != Packet.UploadId))
    {
        OutRejection = CacheRejection(Packet, TEXT("CACHE_INVALID_STATE"),
            FString::Printf(TEXT("Cache pose names inactive upload %d."), Packet.UploadId), false);
        return false;
    }
    if (Packet.SetRevision != Intake.SetRevision)
    {
        const bool bOlder = Packet.SetRevision < Intake.SetRevision;
        const FString Detail = FString::Printf(
            TEXT("Pose set revision %d, current set revision %d."), Packet.SetRevision, Intake.SetRevision);
        if (bCache)
        {
            OutRejection = CacheRejection(Packet, TEXT("CACHE_REVISION_MISMATCH"), Detail);
        }
        else if (!bOlder)
        {
            OutRejection = StructuralRejection(Detail);
        }
        return false;
    }

    FString RowMismatch;
    if (Packet.Rows.Num() != Intake.Objects.Num() || (bCache && Packet.Rows.Num() != 1))
    {
        RowMismatch = FString::Printf(TEXT("Pose carries %d objects; current set has %d."),
            Packet.Rows.Num(), Intake.Objects.Num());
    }
    else
    {
        for (int32 Index = 0; Index < Packet.Rows.Num(); ++Index)
        {
            const FMtoUPoseRowIdentity& Actual = Packet.Rows[Index].Identity;
            const FMtoUPoseRowIdentity& Expected = Intake.Objects[Index];
            if (Actual.Slot != static_cast<uint32>(Index) || !(Actual == Expected))
            {
                RowMismatch = FString::Printf(
                    TEXT("Pose row %d: slot/revision/bones/curves are %u/%u/%u/%u; expected %u/%u/%u/%u."),
                    Index, Actual.Slot, Actual.SnapshotRevision, Actual.BoneCount, Actual.CurveCount,
                    Expected.Slot, Expected.SnapshotRevision, Expected.BoneCount, Expected.CurveCount);
                break;
            }
        }
    }
    if (!RowMismatch.IsEmpty())
    {
        if (bCache)
        {
            OutRejection = CacheRejection(Packet, TEXT("CACHE_FRAME_CONTENTS_INVALID"), MoveTemp(RowMismatch));
        }
        else
        {
            OutRejection = StructuralRejection(MoveTemp(RowMismatch));
        }
        return false;
    }

    if (Packet.SpaceRevision != Intake.SpaceRevision)
    {
        const FString Detail = FString::Printf(
            TEXT("Pose space revision %d, current space revision %d."), Packet.SpaceRevision, Intake.SpaceRevision);
        OutRejection = bCache ? CacheRejection(Packet, TEXT("CACHE_REVISION_MISMATCH"), Detail)
            : StructuralRejection(Detail);
        return false;
    }
    if (bCache)
    {
        if (Packet.CacheIndex != Cache->NextIndex || Packet.CacheIndex >= Cache->FrameCount)
        {
            OutRejection = CacheRejection(Packet, TEXT("CACHE_FRAME_INDEX_INVALID"), FString::Printf(
                TEXT("Expected cache index %u of %u, got %u."),
                Cache->NextIndex, Cache->FrameCount, Packet.CacheIndex));
            return false;
        }
        if (Packet.MayaFrame != static_cast<double>(Cache->StartFrame) + Packet.CacheIndex
            || Packet.SceneFps != Cache->SceneFps)
        {
            OutRejection = CacheRejection(Packet, TEXT("CACHE_FRAME_CONTENTS_INVALID"),
                TEXT("Cache pose time or scene rate disagrees with the declared capture."));
            return false;
        }
        const int64 Limit = FMath::Min(Cache->PayloadSize, FMtoUProtocol::MaxCachePayloadBytes);
        if (Limit < Packet.PayloadBytes || Cache->ReceivedPayloadBytes > Limit - Packet.PayloadBytes)
        {
            OutRejection = CacheRejection(Packet, TEXT("CACHE_PAYLOAD_TOO_LARGE"),
                TEXT("Cache payload exceeds the declared or permitted byte count."));
            return false;
        }
    }
    return true;
}

namespace
{
FMtoUPoseRejection RejectPoseValue(
    const FMtoUPosePacket& Packet, FString Detail, bool bSingular)
{
    if (Packet.Kind == EMtoUPoseKind::Cache)
    {
        return CacheRejection(Packet, TEXT("CACHE_FRAME_CONTENTS_INVALID"), MoveTemp(Detail));
    }
    const TCHAR* Code = bSingular ? TEXT("BIND_POSE_INVALID") : TEXT("INVALID_MESSAGE");
    FMtoUPoseRejection Rejection;
    Rejection.Code = Code;
    Rejection.Detail = MoveTemp(Detail);
    Rejection.bClose = bSingular;
    return Rejection;
}

}

FMtoUPoseRejection MtoUPoseWire::RejectPoseMath(
    const FMtoUPosePacket& Packet, uint32 Slot, const FMtoUPoseMathFailure& Failure)
{
    const FString Detail = Failure.BoneIndex == INDEX_NONE
        ? FString::Printf(TEXT("Pose slot %u: %s"), Slot, *Failure.Detail)
        : FString::Printf(TEXT("Pose slot %u matrix %d: %s"), Slot, Failure.BoneIndex, *Failure.Detail);
    return RejectPoseValue(Packet, Detail, Failure.Error == EMtoUPoseMathError::Singular);
}

bool MtoUPoseWire::Decode(TConstArrayView<uint8> Payload, const FMtoUPosePacket& Packet,
    FMtoUDecodedPose& OutPose, FMtoUPoseRejection& OutRejection)
{
    OutPose = {};
    OutRejection = {};
    if (Payload.Num() != Packet.PayloadBytes || Packet.Rows.IsEmpty())
    {
        OutRejection = StructuralRejection(TEXT("Binary pose payload differs from the inspected packet."));
        return false;
    }

    FMtoUDecodedPose Pose;
    for (const FMtoUPoseRowHeader& Header : Packet.Rows)
    {
        const FMtoUPoseRowIdentity& Identity = Header.Identity;
        if (Header.DataOffset < HeaderBytes || Header.DataOffset > Payload.Num()
            || RowDataBytes(Identity) > static_cast<uint64>(Payload.Num() - Header.DataOffset))
        {
            OutRejection = StructuralRejection(TEXT("Binary pose data is outside the inspected packet."));
            return false;
        }
        const uint8* Bytes = Payload.GetData() + Header.DataOffset;
        FMtoUDecodedPoseRow& Row = Pose.Rows.AddDefaulted_GetRef();
        Row.Worlds.Reserve(static_cast<int32>(Identity.BoneCount));
        for (uint32 Index = 0; Index < Identity.BoneCount; ++Index)
        {
            FMatrix Value;
            for (int32 MatrixRow = 0; MatrixRow < 4; ++MatrixRow)
            {
                for (int32 Column = 0; Column < 4; ++Column)
                {
                    Value.M[MatrixRow][Column] = ReadF64(Bytes);
                    Bytes += sizeof(double);
                }
            }
            if (!MtoUPoseMath::IsFiniteAffine(Value))
            {
                OutRejection = RejectPoseValue(Packet, FString::Printf(
                    TEXT("Pose slot %u matrix %u must be finite and affine."), Identity.Slot, Index), false);
                return false;
            }
            Row.Worlds.Add(Value);
        }

        Row.Curves.Reserve(static_cast<int32>(Identity.CurveCount));
        for (uint32 Index = 0; Index < Identity.CurveCount; ++Index)
        {
            const float Value = ReadF32(Bytes);
            Bytes += sizeof(float);
            if (!FMath::IsFinite(Value))
            {
                OutRejection = RejectPoseValue(Packet, FString::Printf(
                    TEXT("Pose slot %u curve %u must be finite."), Identity.Slot, Index), false);
                return false;
            }
            Row.Curves.Add(Value);
        }
    }
    OutPose = MoveTemp(Pose);
    return true;
}
