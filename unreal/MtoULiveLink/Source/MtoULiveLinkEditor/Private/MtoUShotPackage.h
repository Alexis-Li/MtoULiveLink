// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "Misc/FrameRate.h"
#include "Templates/Function.h"

struct FMtoUShotFrameRange
{
    int32 StartFrame = 0;
    int32 EndFrame = 0;

    bool operator==(const FMtoUShotFrameRange& Other) const = default;
};

struct FMtoUShotPackageSource
{
    FString SequenceName;
    FString SequencePath;
    FFrameRate DisplayRate;
    FFrameRate TickResolution;
    FMtoUShotFrameRange PlaybackRange;
    FIntPoint OutputResolution = FIntPoint::ZeroValue;
    FString ShotsDigest;
    FString ExportedAt;
    FString UEHostVersion;
    FString PluginVersion;
};

struct FMtoUShotDefinition
{
    FString ShotId;
    FString DisplayName;
    FString CameraName;
    FMtoUShotFrameRange Bounds;
    TArray<FMtoUShotFrameRange> Ranges;
    FString ContentDigest;
};

struct FMtoUShotCamera
{
    FString ProjectionMode = TEXT("perspective");
    FVector LocationCm = FVector::ZeroVector;
    FVector Right = FVector::RightVector;
    FVector Up = FVector::UpVector;
    FVector Forward = FVector::ForwardVector;
    double FocalLengthMm = 0.0;
    double SensorWidthMm = 0.0;
    double SensorHeightMm = 0.0;
    double SensorAspectRatio = 0.0;
    double RenderedAspectRatio = 0.0;
    double SqueezeFactor = 1.0;
    double FStop = 0.0;
    double NearClipCm = 0.0;
    double SensorHorizontalOffsetMm = 0.0;
    double SensorVerticalOffsetMm = 0.0;
    FString AspectAxisConstraint = TEXT("MaintainXFOV");
    bool bConstrainAspectRatio = false;
    FString FocusMethod;
    double FocusDistanceCm = 0.0;
    bool bDepthOfField = false;
    TOptional<double> FarClipCm;
};

struct FMtoUShotGate
{
    FIntPoint OutputResolution = FIntPoint::ZeroValue;
    FIntPoint ApertureResolution = FIntPoint::ZeroValue;
    double PixelAspectRatio = 1.0;
};

struct FMtoUShotCheckpoint
{
    FString Id;
    FVector WorldCm = FVector::ZeroVector;
    FVector2D Ndc = FVector2D::ZeroVector;
};

struct FMtoUShotFrame
{
    int32 DisplayFrame = 0;
    FString ShotId;
    FMtoUShotCamera Camera;
    FMtoUShotGate Gate;
    TArray<FMtoUShotCheckpoint> Checkpoints;
};

struct FMtoUShotPackageScene
{
    bool bIncluded = false;
    int64 ObjectCount = 0;
    int64 TriangleCount = 0;
};

struct FMtoUShotPackageData
{
    FMtoUShotPackageSource Source;
    TArray<FMtoUShotDefinition> Shots;
    TArray<FMtoUShotFrame> Frames;
    TArray<FString> Approximations;
    FMtoUShotPackageScene Scene;
};

struct FMtoUShotPackageError
{
    FString Code;
    FString Detail;
};

/** Snapshot of the two owned filenames, independent of the camera fingerprint. */
struct FMtoUShotDestination
{
    FString Directory;
    FString SequencePath;
    FString ManifestHash;
    FString SceneHash;

    bool operator==(const FMtoUShotDestination& Other) const = default;
};

class FMtoUShotPackage
{
public:
    /** Parse and validate the manifest. Unknown fields in the v1 schema are ignored. */
    static bool Parse(const FString& Json, FMtoUShotPackageData& OutData, FMtoUShotPackageError& OutError);

    /** Validate the in-memory data and fill the derived fingerprints before serializing. */
    static bool Serialize(const FMtoUShotPackageData& Data, FString& OutJson, FMtoUShotPackageError& OutError,
        FString* OutShotsDigest = nullptr);

    /** Same validated content fingerprint as Serialize, without writing a manifest. */
    static FString ShotsDigest(const FMtoUShotPackageData& Data);

    static bool Inspect(const FString& Directory, const FString& SequencePath,
        FMtoUShotDestination& OutDestination, FMtoUShotPackageError& OutError);

    /**
     * Publish a package to a selected directory. ExportScene writes to the supplied staged FBX path
     * when Scene.bIncluded is true. The final manifest is replaced atomically after staging.
     * Re-export may replace only a validated package whose sequence path matches Data.Source.
     */
    static bool Write(
        const FString& Directory,
        const FMtoUShotPackageData& Data,
        TFunctionRef<bool(const FString& StagedFbx, FString& OutDetail)> ExportScene,
        FMtoUShotPackageError& OutError,
        const FMtoUShotDestination* Expected = nullptr,
        bool bRemovePreviousScene = false);
};
