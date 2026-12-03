// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "MtoULiveLinkProtocol.h"

namespace MtoUCacheMemory
{
constexpr int32 ReceiveChunkBytes = 64 * 1024;
constexpr int64 Limit = FMtoUProtocol::MaxCacheParsedMemoryBytes;
constexpr int64 OverLimit = Limit + 1;

// The size operands originate in engine container counts (int32). Size
// calculations use the platform's 64-bit allocator arithmetic and saturate
// before callers accumulate counts across arbitrary meshes and LODs.
template<typename Element>
int64 Array(int64 Count)
{
    if (Count <= 0)
    {
        return 0;
    }
    if (Count > Limit / sizeof(Element))
    {
        return OverLimit;
    }
    const SIZE_T Capacity = DefaultCalculateSlackGrow<SIZE_T>(
        static_cast<SIZE_T>(Count), static_cast<SIZE_T>(Count - 1), sizeof(Element), false, alignof(Element));
    return FMath::Min<int64>(OverLimit, FMemory::QuantizeSize(Capacity * sizeof(Element), alignof(Element)));
}

template<typename Element>
int64 Set(int32 Count)
{
    if (Count <= 0)
    {
        return 0;
    }
    // Element storage, collision chain, allocation bitmap and hash buckets.
    // The two indices and two buckets per element also bound compact sets.
    return Array<Element>(Count) + Array<int32>(4ll * Count)
        + Array<uint32>((static_cast<int64>(Count) + 31) / 32);
}

template<typename Key, typename Value>
int64 Map(int32 Count)
{
    return Set<TPair<Key, Value>>(Count);
}

int64 Required(int64 PayloadBytes, int32 SourceBones, int32 SourceCurves, int64 PlaybackBytes);
}
