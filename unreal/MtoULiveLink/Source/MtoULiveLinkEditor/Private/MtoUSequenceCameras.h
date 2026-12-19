// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "MtoUSequenceFollow.h"

class ISequencer;
class UMovieSceneSequence;
struct FMtoUShotPackageError;

namespace MtoUSequence
{
/** Observe the open editor only. Never resolve a sequence path supplied by the peer. */
class FCameras
{
public:
    FCameras();
    ~FCameras();
    FCameras(const FCameras&) = delete;
    FCameras& operator=(const FCameras&) = delete;

    void Reset();
    FString Digest(ISequencer& Sequencer, const FMtoUCameraReference& Reference);
    bool Export(ISequencer& Sequencer, const FMtoUCameraReference& Reference, const FString& SequencePath,
        FString& Manifest, FString& Error, FString& Code);
    uint64 Samples() const { return SampleCount; }

private:
    void Edited(UObject* Object);
    void Watch(ISequencer& Sequencer);
    bool Sample(ISequencer& Sequencer, FIntPoint Resolution, FString* Manifest, FMtoUShotPackageError& Error);

    TWeakPtr<ISequencer> Editor;
    TWeakObjectPtr<UMovieSceneSequence> Root;
    TArray<FGuid> SequenceSignatures;
    struct FTiming
    {
        uint32 Instance;
        FFrameRate Display;
        FFrameRate Tick;
        TRange<FFrameNumber> Range;

        bool operator==(const FTiming&) const = default;
    };
    TArray<FTiming> Timing;
    TArray<FGuid> CameraSignatures;
    TArray<uint32> CameraLocators;
    TSet<TWeakObjectPtr<AActor>> Actors;
    TSet<FGuid> CameraBindings;
    FIntPoint Output = FIntPoint::ZeroValue;
    FString LastDigest;
    uint64 SampleCount = 0;
    bool bDirty = true;
    bool bSampling = false;
    FDelegateHandle Changed, Transacted, Moved;
};
}
