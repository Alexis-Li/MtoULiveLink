// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "MtoUShotPackage.h"

class ISequencer;
class UCameraComponent;
class ULevelSequence;
class UWorld;
struct FMinimalViewInfo;

/** Evaluated camera values used to build shot frames and projection checkpoints. */
struct FMtoUCameraSample
{
    FString Name;
    bool bCineCamera = false;

    FVector LocationCm = FVector::ZeroVector;
    FVector Right = FVector::ForwardVector;
    FVector Up = FVector::UpVector;
    FVector Forward = FVector::ForwardVector;

    double FocalLengthMm = 0.0;
    double SensorWidthMm = 0.0;
    double SensorHeightMm = 0.0;
    double SensorHorizontalOffsetMm = 0.0;
    double SensorVerticalOffsetMm = 0.0;

    bool bConstrainAspectRatio = false;
    double RenderedAspectRatio = 0.0;

    double FStop = 0.0;
    FString FocusMethod = TEXT("DoNotOverride");
    double FocusDistanceCm = 0.0;
    bool bDepthOfField = false;

    double SqueezeFactor = 1.0;

    bool bCropEnabled = false;
    double CropAspectRatio = 0.0;

    double NearClipCm = 0.0;
    bool bHasFarClip = false;
    double FarClipCm = 0.0;
};

class FMtoUSequenceCameraSampler
{
public:
    static bool GetDefaultResolution(
        ISequencer& Sequencer, FIntPoint& OutResolution, FMtoUShotPackageError& OutError);

    static bool GetDefaultAspectRatio(
        ISequencer& Sequencer, double& OutAspectRatio, FMtoUShotPackageError& OutError);

    static bool SampleSequenceRange(
        ISequencer& Sequencer, const FIntPoint& OutputResolution,
        FMtoUShotPackageData& OutPackage, FMtoUShotPackageError& OutError);

    /** Evaluate an asset against its level without an open Sequencer. */
    static bool SampleSequenceRange(
        ULevelSequence& Sequence, UWorld& World, const FIntPoint& OutputResolution,
        FMtoUShotPackageData& OutPackage, FMtoUShotPackageError& OutError);

    /** Read an already evaluated camera for one frame of the shot package. */
    static bool CaptureCamera(
        UCameraComponent& Camera, const FIntPoint& OutputResolution,
        FMtoUCameraSample& Out, FMinimalViewInfo& OutView, FString& OutError);

    static FIntRect ComputeApertureRect(const FIntRect& FullRect, const FMinimalViewInfo& ViewInfo);
};
