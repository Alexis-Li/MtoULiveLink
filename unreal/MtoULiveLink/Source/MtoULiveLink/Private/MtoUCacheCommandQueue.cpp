// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUCacheCommandQueue.h"

bool FMtoUCacheCommandQueue::HasFrameCapacity(int64 EncodedBytes) const
{
    return EncodedBytes >= 0 && PendingFrames < FMtoUProtocol::MaxQueuedCacheFrames
        && EncodedBytes <= FMtoUProtocol::MaxQueuedCacheBytes - PendingBytes;
}

bool FMtoUCacheCommandQueue::CanAdmitFrame(int64 EncodedBytes) const
{
    FScopeLock Lock(&Mutex);
    return HasFrameCapacity(EncodedBytes);
}

bool FMtoUCacheCommandQueue::TryEnqueue(FMtoUCacheCommand Command, int32* OutControlCount)
{
    FScopeLock Lock(&Mutex);
    if (Command.Kind == FMtoUCacheCommand::EKind::Frame)
    {
        if (!HasFrameCapacity(Command.EncodedBytes))
        {
            return false;
        }
        ++PendingFrames;
        PendingBytes += Command.EncodedBytes;
        if (OutControlCount)
        {
            *OutControlCount = 0;
        }
    }
    else
    {
        if (PendingControls == FMtoUProtocol::MaxControlQueue)
        {
            return false;
        }
        ++PendingControls;
        if (OutControlCount)
        {
            *OutControlCount = PendingControls;
        }
    }
    Pending.Add(MoveTemp(Command));
    return true;
}

int32 FMtoUCacheCommandQueue::TryReserveControl()
{
    FScopeLock Lock(&Mutex);
    return PendingControls < FMtoUProtocol::MaxControlQueue ? ++PendingControls : 0;
}

void FMtoUCacheCommandQueue::ReleaseControl()
{
    FScopeLock Lock(&Mutex);
    check(PendingControls > 0);
    --PendingControls;
}

int32 FMtoUCacheCommandQueue::GetPendingControlCount() const
{
    FScopeLock Lock(&Mutex);
    return PendingControls;
}

bool FMtoUCacheCommandQueue::TryConsume(FMtoUCacheCommand& OutCommand, uint64 MaxOrder)
{
    FScopeLock Lock(&Mutex);
    if (Pending.Num() == 0 || Pending[0].IntakeOrder > MaxOrder)
    {
        return false;
    }
    OutCommand = MoveTemp(Pending[0]);
    Pending.RemoveAt(0, 1, EAllowShrinking::No);
    ReleaseOwnership(OutCommand);
    return true;
}

bool FMtoUCacheCommandQueue::PeekOrder(uint64& OutOrder) const
{
    FScopeLock Lock(&Mutex);
    if (Pending.IsEmpty())
    {
        return false;
    }
    OutOrder = Pending[0].IntakeOrder;
    return true;
}

// ponytail: O(n) scans over a <=528-entry TArray under one lock (n=frame+control
// budget); a ring-buffer with head/tail accounting only matters if profiling
// ever shows intake cancellation showing up on the Game Thread clock.
int32 FMtoUCacheCommandQueue::CancelSession(uint64 SessionId)
{
    FScopeLock Lock(&Mutex);
    int32 Removed = 0;
    for (int32 Index = Pending.Num() - 1; Index >= 0; --Index)
    {
        if (Pending[Index].SessionId == SessionId)
        {
            ReleaseOwnership(Pending[Index]);
            Pending.RemoveAt(Index, 1, EAllowShrinking::No);
            ++Removed;
        }
    }
    return Removed;
}

int32 FMtoUCacheCommandQueue::CancelUpload(uint64 SessionId, int32 UploadId)
{
    FScopeLock Lock(&Mutex);
    int32 Removed = 0;
    for (int32 Index = Pending.Num() - 1; Index >= 0; --Index)
    {
        const FMtoUCacheCommand& Command = Pending[Index];
        const bool bFrameLike = Command.Kind == FMtoUCacheCommand::EKind::Frame
            || Command.Kind == FMtoUCacheCommand::EKind::End;
        if (bFrameLike && Command.SessionId == SessionId && Command.UploadId == UploadId)
        {
            ReleaseOwnership(Pending[Index]);
            Pending.RemoveAt(Index, 1, EAllowShrinking::No);
            ++Removed;
        }
    }
    return Removed;
}

int32 FMtoUCacheCommandQueue::GetPendingFrameCount() const
{
    FScopeLock Lock(&Mutex);
    return PendingFrames;
}

int64 FMtoUCacheCommandQueue::GetPendingBytes() const
{
    FScopeLock Lock(&Mutex);
    return PendingBytes;
}

int32 FMtoUCacheCommandQueue::GetPendingCommandCount(uint64 MaxOrder) const
{
    FScopeLock Lock(&Mutex);
    int32 Count = 0;
    for (const FMtoUCacheCommand& Command : Pending)
    {
        if (Command.IntakeOrder <= MaxOrder)
        {
            ++Count;
        }
    }
    return Count;
}

void FMtoUCacheCommandQueue::ReleaseOwnership(const FMtoUCacheCommand& Command)
{
    if (Command.Kind == FMtoUCacheCommand::EKind::Frame)
    {
        --PendingFrames;
        PendingBytes -= Command.EncodedBytes;
        check(PendingFrames >= 0 && PendingBytes >= 0);
    }
    else
    {
        check(PendingControls > 0);
        --PendingControls;
    }
}
