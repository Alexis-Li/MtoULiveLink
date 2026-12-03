// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "Animation/AnimInstance.h"
#include "Animation/MorphTarget.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "MtoULiveLinkSource.h"
#include "ReferenceSkeleton.h"
#include "Tests/MtoUPoseTestPackets.h"

namespace MtoUEditorPoseTest
{
inline FString BonesJson(const FReferenceSkeleton& Skeleton)
{
    TArray<int32> Parents;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        Parents.Add(Skeleton.GetParentIndex(Index));
    }
    const TArray<FMatrix> Worlds = MtoUPoseTestPackets::MayaWorlds(Skeleton.GetRefBonePose(), Parents);
    TArray<FString> Bones;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        Bones.Add(FString::Printf(TEXT("[\"%s\",%d,%s]"), *Skeleton.GetBoneName(Index).ToString(),
            Parents[Index], *MtoUPoseTestPackets::BindJson(Worlds[Index])));
    }
    return FString::Join(Bones, TEXT(","));
}

inline MtoUPoseTestPackets::FRow Row(const FReferenceSkeleton& Skeleton, uint32 Revision,
    const TOptional<FVector>& Root = {}, TArray<float> Curves = {})
{
    TArray<FTransform> Locals = Skeleton.GetRefBonePose();
    if (Root.IsSet())
    {
        Locals[0].SetTranslation(*Root);
    }
    TArray<int32> Parents;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        Parents.Add(Skeleton.GetParentIndex(Index));
    }
    return {0, Revision, MtoUPoseTestPackets::MayaWorlds(Locals, Parents), MoveTemp(Curves)};
}

inline MtoUPoseTestPackets::FSample Sample(const FMtoULiveLinkSource& Source,
    double MayaFrame = 1.0, double SceneFps = 24.0)
{
    return {static_cast<uint32>(Source.GetPanelSessionView().PrimarySessionId), 1, 1, MayaFrame, SceneFps};
}

// Synchronous socket tests block the engine loop and own a private test world.
// Give each real world tick its own engine frame, as the engine loop does.
inline void Tick(UWorld& World)
{
    ++GFrameCounter;
    World.Tick(LEVELTICK_All, 1.0f / 60.0f);
}

inline bool UsesMayaPose(const USkeletalMeshComponent& Component)
{
    const UAnimInstance* Instance = Component.GetAnimInstance();
    return Instance && Instance->GetClass()->GetFName() == FName(TEXT("MtoUPoseAnimInstance"));
}

inline float DisplayedMorph(const USkeletalMeshComponent& Component, const UMorphTarget& Morph)
{
    const int32* WeightIndex = Component.ActiveMorphTargets.Find(&Morph);
    return WeightIndex && Component.MorphTargetWeights.IsValidIndex(*WeightIndex)
        ? Component.MorphTargetWeights[*WeightIndex] : 0.0f;
}

inline bool DisplayedRoot(const FMtoULiveLinkSource& Source, AMtoULiveLinkActor& Actor, FVector& Out)
{
    const USkeletalMeshComponent* Display = Actor.GetSkeletalMeshComponent();
    if (!Display || !UsesMayaPose(*Display) || !Source.GetLastDisplayedSampleForTest(TEXT("character"))
        || Display->GetNumComponentSpaceTransforms() == 0)
    {
        return false;
    }
    Out = Display->GetBoneTransform(0, FTransform::Identity).GetTranslation();
    return true;
}
}
