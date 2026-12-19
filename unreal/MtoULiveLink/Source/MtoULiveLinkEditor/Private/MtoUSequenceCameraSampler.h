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

/** Every camera value the payload publishes, as the camera-sync prototype names them. */
struct FMtoUCameraSample
{
    FString Name;
    FString ActorName;
    FString ComponentName;
    FString Path;
    bool bCineCamera = false;

    FVector LocationCm = FVector::ZeroVector;
    FRotator Rotation = FRotator::ZeroRotator;
    FVector Right = FVector::ForwardVector;
    FVector Up = FVector::UpVector;
    FVector Forward = FVector::ForwardVector;
    FVector ComponentLocationCm = FVector::ZeroVector;
    bool bViewTransformDiffers = false;
    FString ProjectionMode = TEXT("perspective");

    double FocalLengthMm = 0.0;
    double HorizontalFovDeg = 0.0;
    double VerticalFovDeg = 0.0;

    double SensorWidthMm = 0.0;
    double SensorHeightMm = 0.0;
    double SensorAspectRatio = 0.0;
    double SensorHorizontalOffsetMm = 0.0;
    double SensorVerticalOffsetMm = 0.0;

    FString AspectAxisConstraint = TEXT("MaintainXFOV");
    bool bConstrainAspectRatio = false;
    double RenderedAspectRatio = 0.0;

    double FStop = 0.0;
    FString FocusMethod = TEXT("DoNotOverride");
    double FocusDistanceCm = 0.0;
    double ManualFocusDistanceCm = 0.0;
    bool bDepthOfField = false;

    double SqueezeFactor = 1.0;
    double MinFocalMm = 0.0;
    double MaxFocalMm = 0.0;
    double MinFStop = 0.0;
    double MaxFStop = 0.0;
    double MinimumFocusDistanceCm = 0.0;

    bool bCropEnabled = false;
    double CropAspectRatio = 0.0;

    double NearClipCm = 0.0;
    FString NearClipSource = TEXT("view_info");
    double CustomNearClipCm = 0.0;
    bool bOverrideCustomNearClip = false;
    bool bHasFarClip = false;
    double FarClipCm = 0.0;

    FVector2D OffCenterProjectionOffset = FVector2D::ZeroVector;
    double Overscan = 0.0;
    double OverscanResolutionFraction = 1.0;
    double PostProcessBlendWeight = 1.0;

    bool bOverrideFocalDistance = false;
    double DofFocalDistanceCm = 0.0;
    bool bOverrideFStop = false;
    double DofFStop = 0.0;
    bool bOverrideSensorWidth = false;
    double DofSensorWidthMm = 0.0;
    bool bOverrideSqueezeFactor = false;
    double DofSqueezeFactor = 1.0;
    bool bOverrideMinFStop = false;
    double DofMinFStop = 0.0;
    bool bOverrideBladeCount = false;
    int32 DofBladeCount = 0;
    bool bOverrideDepthBlurRadius = false;
    double DofDepthBlurRadius = 0.0;
    bool bOverrideDepthBlurAmount = false;
    double DofDepthBlurAmount = 0.0;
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
