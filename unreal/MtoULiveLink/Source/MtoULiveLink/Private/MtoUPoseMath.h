// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "MtoUCharacterSpace.h"

struct FMtoUStructuralRootImportEvidence;
struct FMtoUWeightedBoneReference;

struct FMtoURawBind
{
    // For a saved bind this is its world matrix. For a fallback it is the
    // captured world matrix, paired with its original captured parent.
    FMatrix World = FMatrix::Identity;
    TOptional<FMatrix> CaptureParentWorld;
};

enum class EMtoUPoseMathError : uint8
{
    InvalidValue,
    Singular,
};

struct FMtoUPoseMathFailure
{
    EMtoUPoseMathError Error = EMtoUPoseMathError::InvalidValue;
    int32 BoneIndex = INDEX_NONE;
    int32 ParentIndex = INDEX_NONE;
    FString Detail;
};

namespace MtoUPoseMath
{
    bool IsFiniteAffine(const FMatrix& Matrix);

    /** Compute the source local transforms before reconstructing the rig, in UE axes. */
    bool BuildMayaLocalPose(TConstArrayView<FMatrix> Worlds, TConstArrayView<int32> Parents,
        TArray<FTransform>& OutLocal, FMtoUPoseMathFailure& OutFailure);
}

struct FMtoUEvaluatedSourcePose
{
    TArray<FMatrix> Components;
    FVector RootTranslation = FVector::ZeroVector;
};

/** Immutable source snapshot after Build. All indices are in Maya wire order. */
class FMtoUSourcePoseBinding
{
public:
    bool Build(TConstArrayView<FMtoURawBind> RawBind, TConstArrayView<int32> InParents,
        FMtoUPoseMathFailure& OutFailure);

    bool Evaluate(TConstArrayView<FMatrix> Worlds, FMtoUEvaluatedSourcePose& OutPose,
        FMtoUPoseMathFailure& OutFailure) const;

    TConstArrayView<int32> GetParents() const { return Parents; }
    TConstArrayView<FTransform> GetBindLocals() const { return Locals; }
    TConstArrayView<FMatrix> GetBindComponents() const { return Components; }
    TConstArrayView<FMatrix> GetBindComponentInverses() const { return ComponentInverses; }

private:
    TArray<int32> Parents;
    TArray<FTransform> Locals;
    TArray<FMatrix> Components;
    TArray<FMatrix> ComponentInverses;
};

struct FMtoUTargetPose
{
    TArray<FTransform> Locals;
    // Values in the same order as the caller's frozen target curve list.
    TArray<float> Curves;
};

/** Immutable mapping for one target hierarchy in parent-first order. */
class FMtoUTargetPoseBinding
{
public:
    bool Build(const FMtoUSourcePoseBinding& Source,
        TConstArrayView<FTransform> TargetRefLocals, TConstArrayView<int32> TargetParents,
        TConstArrayView<int32> TargetToSourceBones, TConstArrayView<int32> InSourceCurves,
        int32 SourceCurveCount, FMtoUPoseMathFailure& OutFailure);

    bool Evaluate(const FMtoUEvaluatedSourcePose& Source, TConstArrayView<float> SourceCurveValues,
        EMtoUCharacterSpace Space, const TOptional<FMatrix>& StructuralRootCorrection,
        FMtoUTargetPose& OutPose, FMtoUPoseMathFailure& OutFailure) const;
    TConstArrayView<int32> GetParents() const { return Parents; }

private:
    TArray<int32> Parents;
    TArray<int32> SourceBones;
    TArray<int32> SourceCurves;
    // Reference locals for unmapped branches and precomputed mapped bone offsets.
    TArray<FTransform> RefLocals;
    TArray<FMatrix> BindCorrections;
    int32 SourceBoneCount = 0;
    int32 SourceCurveCount = 0;
};

/** #41's structural root evidence. Weighted references index the source snapshot. */
TOptional<FMatrix> MtoUFindPoseStructuralRootCorrection(
    const FMtoUSourcePoseBinding& Source, const FTransform& TargetRefRoot,
    TConstArrayView<FMtoUWeightedBoneReference> WeightedReferences,
    TFunctionRef<bool(FMtoUStructuralRootImportEvidence&)> ReadImportEvidence);
