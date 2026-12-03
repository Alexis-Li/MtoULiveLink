// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"

namespace MtoUPoseTestPackets
{
struct FRow
{
    uint32 Slot = 0;
    uint32 SnapshotRevision = 1;
    TArray<FMatrix> Worlds;
    TArray<float> Curves;
};

struct FSample
{
    uint32 SessionId = 1;
    uint32 SetRevision = 1;
    uint32 SpaceRevision = 1;
    double MayaFrame = 1.0;
    double SceneFps = 24.0;
};

inline FMatrix MayaAxes(const FMatrix& UnrealAxes)
{
    const FMatrix SwapYZ(FPlane(1, 0, 0, 0), FPlane(0, 0, 1, 0),
        FPlane(0, 1, 0, 0), FPlane(0, 0, 0, 1));
    return SwapYZ * UnrealAxes * SwapYZ;
}

inline TArray<FMatrix> MayaWorlds(TConstArrayView<FTransform> UnrealLocals,
    TConstArrayView<int32> Parents)
{
    check(UnrealLocals.Num() == Parents.Num());
    TArray<FMatrix> Worlds;
    for (int32 Index = 0; Index < UnrealLocals.Num(); ++Index)
    {
        const int32 Parent = Parents[Index];
        check(Parent >= INDEX_NONE && Parent < Index);
        const FMatrix Local = MayaAxes(UnrealLocals[Index].ToMatrixWithScale());
        const FMatrix World = Parent == INDEX_NONE ? Local : Local * Worlds[Parent];
        Worlds.Add(World);
    }
    return Worlds;
}

inline FString MatrixJson(const FMatrix& Matrix)
{
    FString Result(TEXT("["));
    for (int32 Index = 0; Index < 16; ++Index)
    {
        if (Index != 0)
        {
            Result += TEXT(",");
        }
        Result += FString::Printf(TEXT("%.17g"), Matrix.M[Index / 4][Index % 4]);
    }
    return Result + TEXT("]");
}

inline FString BindJson(const FMatrix& MayaWorld)
{
    return TEXT("{\"world\":") + MatrixJson(MayaWorld) + TEXT("}");
}

namespace Private
{
inline void AppendLittleEndian(TArray<uint8>& Bytes, uint64 Bits, int32 Width)
{
    for (int32 Byte = 0; Byte < Width; ++Byte)
    {
        Bytes.Add(static_cast<uint8>(Bits >> (Byte * 8)));
    }
}

inline void AppendDouble(TArray<uint8>& Bytes, double Value)
{
    uint64 Bits;
    FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
    AppendLittleEndian(Bytes, Bits, sizeof(Bits));
}

inline TArray<uint8> Payload(uint8 Kind, const FSample& Sample, TConstArrayView<FRow> Rows,
    TConstArrayView<uint8> Metadata)
{
    TArray<uint8> Bytes{'M', '2', 'U', 'P', 1, Kind};
    AppendLittleEndian(Bytes, Rows.Num(), 2);
    AppendLittleEndian(Bytes, Sample.SessionId, 4);
    AppendLittleEndian(Bytes, Sample.SetRevision, 4);
    AppendLittleEndian(Bytes, Sample.SpaceRevision, 4);
    AppendLittleEndian(Bytes, Metadata.Num(), 4);
    AppendDouble(Bytes, Sample.MayaFrame);
    AppendDouble(Bytes, Sample.SceneFps);
    Bytes.Append(Metadata.GetData(), Metadata.Num());
    for (const FRow& Row : Rows)
    {
        AppendLittleEndian(Bytes, Row.Slot, 4);
        AppendLittleEndian(Bytes, Row.SnapshotRevision, 4);
        AppendLittleEndian(Bytes, Row.Worlds.Num(), 4);
        AppendLittleEndian(Bytes, Row.Curves.Num(), 4);
        for (const FMatrix& Matrix : Row.Worlds)
        {
            for (const auto& MatrixRow : Matrix.M)
            {
                for (double Value : MatrixRow)
                {
                    AppendDouble(Bytes, Value);
                }
            }
        }
        for (float Value : Row.Curves)
        {
            uint32 Bits;
            FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
            AppendLittleEndian(Bytes, Bits, sizeof(Bits));
        }
    }
    return Bytes;
}
}

inline TArray<uint8> Frame(TConstArrayView<uint8> Payload)
{
    TArray<uint8> Packet;
    const uint64 Size = Payload.Num();
    for (int32 Byte = 7; Byte >= 0; --Byte)
    {
        Packet.Add(static_cast<uint8>(Size >> (Byte * 8)));
    }
    Packet.Append(Payload.GetData(), Payload.Num());
    return Packet;
}

inline TArray<uint8> Realtime(const FSample& Sample, TConstArrayView<FRow> Rows)
{
    return Frame(Private::Payload(1, Sample, Rows, {}));
}

inline TArray<uint8> CachePayload(const FSample& Sample, const FRow& Row, uint32 UploadId,
    uint32 Index)
{
    TArray<uint8> Metadata;
    Private::AppendLittleEndian(Metadata, UploadId, 4);
    Private::AppendLittleEndian(Metadata, Index, 4);
    return Private::Payload(2, Sample, MakeArrayView(&Row, 1), Metadata);
}

inline TArray<uint8> Cache(const FSample& Sample, const FRow& Row, uint32 UploadId,
    uint32 Index)
{
    return Frame(CachePayload(Sample, Row, UploadId, Index));
}

inline TArray<uint8> Linkage(const FSample& Sample, TConstArrayView<FRow> Rows,
    const FString& MetadataJson)
{
    const FTCHARToUTF8 Metadata(*MetadataJson);
    return Frame(Private::Payload(3, Sample, Rows, MakeArrayView(
        reinterpret_cast<const uint8*>(Metadata.Get()), Metadata.Length())));
}
}
