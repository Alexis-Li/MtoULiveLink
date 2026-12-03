// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "MtoUCacheSession.h"

// Cache intake in receive order. Frames use their own byte/slot limits;
// cache commands and other queued controls share the incoming control limit.
// The worker keeps at most one raw frame while TCP backpressure is active.
class FMtoUCacheCommandQueue
{
public:
    // Producer-side admission probe performed before parsing a cache frame:
    // parsing must never begin when queued parsed-frame ownership already
    // holds the frozen frame/byte budget.
    bool CanAdmitFrame(int64 EncodedBytes) const;

    // Never waits for capacity. When supplied, OutControlCount records the
    // shared control count at successful admission (zero for frames).
    bool TryEnqueue(FMtoUCacheCommand Command, int32* OutControlCount = nullptr);

    // The other incoming queues reserve and return slots from the same limit.
    int32 TryReserveControl();
    void ReleaseControl();
    int32 GetPendingControlCount() const;

    // Consumer (Game Thread) side. Returns false when nothing is queued.
    // The order limit is checked under the same lock as removal, so producer
    // cancellation cannot expose a later command across the consumer's bound.
    bool TryConsume(FMtoUCacheCommand& OutCommand, uint64 MaxOrder = MAX_uint64);
    bool PeekOrder(uint64& OutOrder) const;

    // Drops every pending command of one streaming session.
    int32 CancelSession(uint64 SessionId);

    // Drops pending Frame/End commands of one upload identity within one
    // streaming session.
    int32 CancelUpload(uint64 SessionId, int32 UploadId);

    int32 GetPendingFrameCount() const;
    int64 GetPendingBytes() const;
    // Queued commands through MaxOrder (frames plus controls) for deterministic
    // automation intake coordination. Never a production admission input.
    int32 GetPendingCommandCount(uint64 MaxOrder = MAX_uint64) const;

private:
    void ReleaseOwnership(const FMtoUCacheCommand& Command);

    mutable FCriticalSection Mutex;
    TArray<FMtoUCacheCommand> Pending;
    bool HasFrameCapacity(int64 EncodedBytes) const;

    int32 PendingFrames = 0;
    int32 PendingControls = 0;
    int64 PendingBytes = 0;
};
