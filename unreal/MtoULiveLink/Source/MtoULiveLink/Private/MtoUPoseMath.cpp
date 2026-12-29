// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUPoseMath.h"

#include <cmath>
#include <limits>

namespace
{
bool Fail(FMtoUPoseMathFailure& OutFailure, EMtoUPoseMathError Error,
    int32 Bone, int32 Parent, const TCHAR* Detail)
{
    OutFailure = {Error, Bone, Parent, FString::Printf(TEXT("Bone %d, parent %d: %s"), Bone, Parent, Detail)};
    return false;
}

bool IsParentFirst(int32 Bone, int32 Parent)
{
    return Bone == 0 ? Parent == INDEX_NONE : Parent >= 0 && Parent < Bone;
}

// Solve Local * Parent = World directly. Subtract world origins before the
// solve so large, nearly equal translations do not amplify inverse error.
TOptional<EMtoUPoseMathError> SolveLocal(const FMatrix& World, const FMatrix& Parent, FMatrix& OutLocal)
{
    double Augmented[3][7];
    double ColumnScale[3] = {};
    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            Augmented[Row][Column] = Parent.M[Column][Row];
            ColumnScale[Column] = FMath::Max(ColumnScale[Column], FMath::Abs(Augmented[Row][Column]));
            Augmented[Row][3 + Column] = World.M[Column][Row];
        }
        Augmented[Row][6] = World.M[3][Row] - Parent.M[3][Row];
    }
    for (int32 Column = 0; Column < 3; ++Column)
    {
        int32 PivotRow = Column;
        for (int32 Row = Column + 1; Row < 3; ++Row)
        {
            if (FMath::Abs(Augmented[Row][Column]) > FMath::Abs(Augmented[PivotRow][Column]))
            {
                PivotRow = Row;
            }
        }
        const double Pivot = Augmented[PivotRow][Column];
        if (!FMath::IsFinite(Pivot))
        {
            return EMtoUPoseMathError::InvalidValue;
        }
        // Elimination can leave a roundoff residual for dependent axes. Measure
        // it against this original axis so independent small scales survive.
        constexpr double PivotRoundoff = 8.0 * std::numeric_limits<double>::epsilon();
        if (Pivot == 0.0 || FMath::Abs(Pivot) / ColumnScale[Column] <= PivotRoundoff)
        {
            return EMtoUPoseMathError::Singular;
        }
        if (Column != PivotRow)
        {
            for (int32 Entry = Column; Entry < 7; ++Entry)
            {
                Swap(Augmented[Column][Entry], Augmented[PivotRow][Entry]);
            }
        }
        for (int32 Entry = Column; Entry < 7; ++Entry)
        {
            Augmented[Column][Entry] /= Pivot;
        }
        for (int32 Row = 0; Row < 3; ++Row)
        {
            if (Row == Column)
            {
                continue;
            }
            const double Factor = Augmented[Row][Column];
            for (int32 Entry = Column; Entry < 7; ++Entry)
            {
                Augmented[Row][Entry] -= Factor * Augmented[Column][Entry];
            }
        }
    }

    OutLocal = FMatrix::Identity;
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            OutLocal.M[Row][Column] = Augmented[Column][3 + Row];
        }
    }
    if (OutLocal.ContainsNaN())
    {
        return EMtoUPoseMathError::InvalidValue;
    }
    return {};
}

bool RelativeLocal(const FMatrix& World, const FMatrix& ParentWorld, int32 Bone, int32 Parent,
    FMatrix& OutLocal, FMtoUPoseMathFailure& OutFailure)
{
    const TOptional<EMtoUPoseMathError> Error = SolveLocal(World, ParentWorld, OutLocal);
    if (Error.IsSet())
    {
        return Fail(OutFailure, *Error, Bone, Parent, *Error == EMtoUPoseMathError::Singular
            ? TEXT("Required parent matrix is singular.")
            : TEXT("Local matrix is outside the finite numeric range."));
    }
    return true;
}

double AxisLength(const FVector& Axis)
{
    return std::hypot(Axis.X, Axis.Y, Axis.Z);
}

// Observed MTransformationMatrix decomposition in Maya 2024.2. Its
// orientation thresholds do not zero out the measured scale of a small axis.
constexpr double MayaDecompositionEpsilon = 1.0e-10;
constexpr double MayaEulerEpsilon = 1.0e-5;

double NormalizeMayaAxis(FVector& Axis)
{
    const double Length = AxisLength(Axis);
    if (Length > MayaDecompositionEpsilon)
    {
        Axis /= Length;
    }
    return Length;
}

void RejectMayaProjection(FVector& Axis, const FVector& Basis)
{
    const double Projection = Axis | Basis;
    if (FMath::Abs(Projection) > MayaDecompositionEpsilon)
    {
        Axis -= Projection * Basis;
    }
}

bool DecomposeMayaLocal(const FMatrix& Local, FTransform& OutLocal)
{
    FVector X = Local.GetScaledAxis(EAxis::X);
    FVector Y = Local.GetScaledAxis(EAxis::Y);
    FVector Z = Local.GetScaledAxis(EAxis::Z);
    const double ScaleX = NormalizeMayaAxis(X);
    RejectMayaProjection(Y, X);
    const double ScaleY = NormalizeMayaAxis(Y);
    RejectMayaProjection(Z, X);
    RejectMayaProjection(Z, Y);
    double ScaleZ = NormalizeMayaAxis(Z);
    if (!FMath::IsFinite(ScaleX) || !FMath::IsFinite(ScaleY) || !FMath::IsFinite(ScaleZ))
    {
        return false;
    }
    if (((X ^ Y) | Z) < 0.0)
    {
        Z = -Z;
        ScaleZ = -ScaleZ;
    }

    const double PlanarX = std::hypot(X.X, X.Y);
    const double Pitch = FMath::Atan2(-X.Z, PlanarX);
    const bool bGimbal = PlanarX <= MayaEulerEpsilon;
    const double Roll = bGimbal ? FMath::Atan2(-Z.Y, Y.Y) : FMath::Atan2(Y.Z, Z.Z);
    const double Yaw = bGimbal ? 0.0 : FMath::Atan2(X.Y, X.X);
    const double SX = FMath::Sin(0.5 * Roll);
    const double CX = FMath::Cos(0.5 * Roll);
    const double SY = FMath::Sin(0.5 * Pitch);
    const double CY = FMath::Cos(0.5 * Pitch);
    const double SZ = FMath::Sin(0.5 * Yaw);
    const double CZ = FMath::Cos(0.5 * Yaw);
    const FQuat MayaRotation(SX * CY * CZ - CX * SY * SZ, CX * SY * CZ + SX * CY * SZ,
        CX * CY * SZ - SX * SY * CZ, CX * CY * CZ + SX * SY * SZ);

    const FVector Translation = Local.GetOrigin();
    const FQuat UERotation(-MayaRotation.X, -MayaRotation.Z, -MayaRotation.Y, MayaRotation.W);
    OutLocal = FTransform(UERotation.GetNormalized(),
        FVector(Translation.X, Translation.Z, Translation.Y), FVector(ScaleX, ScaleZ, ScaleY));
    return true;
}

bool FitsRenderFloat(double Value)
{
    return FMath::Abs(Value) <= std::numeric_limits<float>::max();
}

bool FitsRenderTranslation(const FVector& Value)
{
    return FitsRenderFloat(Value.X) && FitsRenderFloat(Value.Y) && FitsRenderFloat(Value.Z);
}

bool FitsRenderScale(double Value)
{
    return FitsRenderFloat(Value) && (Value == 0.0 || static_cast<float>(Value) != 0.0f);
}

bool DecomposeTargetLocal(const FMatrix& Local, const FVector& Translation, int32 Bone, int32 Parent,
    FTransform& OutLocal, FMtoUPoseMathFailure& OutFailure)
{
    if (!MtoUPoseMath::IsFiniteAffine(Local))
    {
        return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
            TEXT("Target local matrix is outside the finite numeric range."));
    }
    const FVector X = Local.GetScaledAxis(EAxis::X);
    const FVector Y = Local.GetScaledAxis(EAxis::Y);
    const FVector Z = Local.GetScaledAxis(EAxis::Z);
    FVector Scale(AxisLength(X), AxisLength(Y), AxisLength(Z));
    if (!FitsRenderScale(Scale.X) || !FitsRenderScale(Scale.Y) || !FitsRenderScale(Scale.Z)
        || !FitsRenderTranslation(Translation))
    {
        return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
            TEXT("Target pose exceeds the display numeric range."));
    }
    if (Scale.X == 0.0 || Scale.Y == 0.0 || Scale.Z == 0.0)
    {
        return Fail(OutFailure, EMtoUPoseMathError::Singular, Bone, Parent,
            TEXT("Target local matrix has a zero axis."));
    }

    // Preserve the legacy UE target decomposition, including the negative X
    // scale convention. Normalize the rows without FTransform(Matrix)'s
    // absolute scale threshold.
    const FVector UnitX(X.X / Scale.X, X.Y / Scale.X, X.Z / Scale.X);
    const FVector UnitY(Y.X / Scale.Y, Y.Y / Scale.Y, Y.Z / Scale.Y);
    const FVector UnitZ(Z.X / Scale.Z, Z.Y / Scale.Z, Z.Z / Scale.Z);
    if (((UnitX ^ UnitY) | UnitZ) < 0.0)
    {
        Scale.X = -Scale.X;
    }
    const FMatrix Rotation(Scale.X < 0.0 ? -UnitX : UnitX, UnitY, UnitZ, FVector::ZeroVector);
    OutLocal = FTransform(FQuat(Rotation).GetNormalized(), Translation, Scale);
    return true;
}
}

bool MtoUPoseMath::IsFiniteAffine(const FMatrix& Matrix)
{
    return Matrix.M[0][3] == 0.0 && Matrix.M[1][3] == 0.0 && Matrix.M[2][3] == 0.0
        && Matrix.M[3][3] == 1.0 && !Matrix.ContainsNaN();
}

bool MtoUPoseMath::BuildMayaLocalPose(TConstArrayView<FMatrix> Worlds, TConstArrayView<int32> Parents,
    TArray<FTransform>& OutLocal, FMtoUPoseMathFailure& OutFailure)
{
    OutLocal.Reset();
    OutFailure = {};
    if (Worlds.IsEmpty() || Worlds.Num() != Parents.Num())
    {
        return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, INDEX_NONE, INDEX_NONE,
            TEXT("World matrix and snapshot parent counts disagree."));
    }

    TArray<FTransform> Locals;
    Locals.SetNumUninitialized(Worlds.Num());
    for (int32 Bone = 0; Bone < Worlds.Num(); ++Bone)
    {
        const int32 Parent = Parents[Bone];
        if (!IsParentFirst(Bone, Parent) || !IsFiniteAffine(Worlds[Bone]))
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                TEXT("World matrix is not finite affine or its parent index is invalid."));
        }
        FMatrix Local = Worlds[Bone];
        if (Parent != INDEX_NONE && !RelativeLocal(Worlds[Bone], Worlds[Parent], Bone, Parent, Local, OutFailure))
        {
            return false;
        }
        if (!DecomposeMayaLocal(Local, Locals[Bone]))
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                TEXT("Maya local matrix cannot be represented as a finite transform."));
        }
    }

    OutLocal = MoveTemp(Locals);
    return true;
}

bool FMtoUSourcePoseBinding::Build(TConstArrayView<FMtoURawBind> RawBind, TConstArrayView<int32> InParents,
    FMtoUPoseMathFailure& OutFailure)
{
    *this = {};
    OutFailure = {};
    if (RawBind.IsEmpty() || RawBind.Num() != InParents.Num())
    {
        return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, INDEX_NONE, INDEX_NONE,
            TEXT("Bind matrix and snapshot parent counts disagree."));
    }

    FMtoUSourcePoseBinding Binding;
    Binding.Parents = TArray<int32>(InParents);
    Binding.Locals.SetNumUninitialized(RawBind.Num());
    Binding.Components.SetNumUninitialized(RawBind.Num());
    Binding.ComponentInverses.SetNumUninitialized(RawBind.Num());

    TArray<FMatrix> ResolvedWorlds;
    ResolvedWorlds.SetNumUninitialized(RawBind.Num());
    for (int32 Bone = 0; Bone < RawBind.Num(); ++Bone)
    {
        const int32 Parent = InParents[Bone];
        const FMtoURawBind& Raw = RawBind[Bone];
        if (!IsParentFirst(Bone, Parent) || !MtoUPoseMath::IsFiniteAffine(Raw.World))
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                TEXT("Bind world matrix is not finite affine or its parent index is invalid."));
        }
        const FMatrix& ParentWorld = Parent == INDEX_NONE ? FMatrix::Identity : ResolvedWorlds[Parent];
        ResolvedWorlds[Bone] = Raw.World;
        FMatrix Local = Raw.World;
        if (Raw.CaptureParentWorld.IsSet())
        {
            if (!MtoUPoseMath::IsFiniteAffine(*Raw.CaptureParentWorld)
                || (Parent == INDEX_NONE && !Raw.CaptureParentWorld->Equals(FMatrix::Identity, 0.0)))
            {
                return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                    TEXT("Captured bind parent must be finite affine, and identity at the root."));
            }
            if (!RelativeLocal(Raw.World, *Raw.CaptureParentWorld, Bone, Parent, Local, OutFailure))
            {
                return false;
            }
            ResolvedWorlds[Bone] = Local * ParentWorld;
            if (!MtoUPoseMath::IsFiniteAffine(ResolvedWorlds[Bone]))
            {
                return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                    TEXT("Resolved bind world matrix exceeds the finite numeric range."));
            }
        }
        else if (Parent != INDEX_NONE && !RelativeLocal(Raw.World, ParentWorld, Bone, Parent, Local, OutFailure))
        {
            return false;
        }
        if (!DecomposeMayaLocal(Local, Binding.Locals[Bone]))
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                TEXT("Maya bind local matrix cannot be represented as a finite transform."));
        }

        const FMatrix LocalTRS = Binding.Locals[Bone].ToMatrixWithScale();
        FMatrix& Component = Binding.Components[Bone];
        Component = Parent == INDEX_NONE ? LocalTRS : LocalTRS * Binding.Components[Parent];
        if (!MtoUPoseMath::IsFiniteAffine(Component))
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                TEXT("Source bind component matrix exceeds the finite numeric range."));
        }
        if (!RelativeLocal(FMatrix::Identity, Component, Bone, Parent,
            Binding.ComponentInverses[Bone], OutFailure))
        {
            return false;
        }
    }
    *this = MoveTemp(Binding);
    return true;
}

bool FMtoUSourcePoseBinding::Evaluate(TConstArrayView<FMatrix> Worlds, FMtoUEvaluatedSourcePose& OutPose,
    FMtoUPoseMathFailure& OutFailure) const
{
    OutPose = {};
    TArray<FTransform> CurrentLocals;
    if (!MtoUPoseMath::BuildMayaLocalPose(Worlds, Parents, CurrentLocals, OutFailure))
    {
        return false;
    }

    FMtoUEvaluatedSourcePose Pose;
    Pose.RootTranslation = CurrentLocals[0].GetTranslation();
    Pose.Components.SetNumUninitialized(Parents.Num());
    for (int32 Bone = 0; Bone < Parents.Num(); ++Bone)
    {
        const int32 Parent = Parents[Bone];
        const FTransform& Local = CurrentLocals[Bone];
        const FVector Scale = Local.GetScale3D();
        // Target correction can mix the remaining axes and hide a source zero scale.
        if (Scale.X == 0.0 || Scale.Y == 0.0 || Scale.Z == 0.0)
        {
            return Fail(OutFailure, EMtoUPoseMathError::Singular, Bone, Parent,
                TEXT("Source current local transform has a zero scale axis."));
        }
        const FMatrix LocalTRS = Local.ToMatrixWithScale();
        Pose.Components[Bone] = Parent == INDEX_NONE ? LocalTRS : LocalTRS * Pose.Components[Parent];
        if (!MtoUPoseMath::IsFiniteAffine(Pose.Components[Bone]))
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                TEXT("Source current component matrix exceeds the finite numeric range."));
        }
    }
    OutPose = MoveTemp(Pose);
    return true;
}

bool FMtoUTargetPoseBinding::Build(const FMtoUSourcePoseBinding& Source,
    TConstArrayView<FTransform> TargetRefLocals, TConstArrayView<int32> TargetParents,
    TConstArrayView<int32> TargetToSourceBones, TConstArrayView<int32> InSourceCurves,
    int32 InSourceCurveCount, FMtoUPoseMathFailure& OutFailure)
{
    *this = {};
    OutFailure = {};
    const TConstArrayView<int32> SourceParents = Source.GetParents();
    const TConstArrayView<FMatrix> SourceBindInverses = Source.GetBindComponentInverses();
    if (SourceParents.IsEmpty() || TargetParents.IsEmpty() || TargetParents.Num() != TargetToSourceBones.Num()
        || TargetParents.Num() != TargetRefLocals.Num() || TargetToSourceBones[0] != 0 || InSourceCurveCount < 0)
    {
        return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, INDEX_NONE, INDEX_NONE,
            TEXT("Target reference, snapshot or projection dimensions disagree."));
    }

    FMtoUTargetPoseBinding Binding;
    Binding.SourceBoneCount = SourceParents.Num();
    Binding.SourceCurveCount = InSourceCurveCount;
    Binding.Parents = TArray<int32>(TargetParents);
    Binding.RefLocals = TArray<FTransform>(TargetRefLocals);
    Binding.SourceBones = TArray<int32>(TargetToSourceBones);
    Binding.BindCorrections.SetNumUninitialized(TargetParents.Num());

    TArray<FMatrix> TargetRefComponents;
    TargetRefComponents.SetNumUninitialized(TargetParents.Num());
    for (int32 Bone = 0; Bone < TargetParents.Num(); ++Bone)
    {
        const int32 Parent = TargetParents[Bone];
        const int32 SourceBone = TargetToSourceBones[Bone];
        const FTransform& Ref = TargetRefLocals[Bone];
        if (!IsParentFirst(Bone, Parent) || !Ref.IsValid()
            || (SourceBone != INDEX_NONE && (!SourceParents.IsValidIndex(SourceBone)
                || (Parent != INDEX_NONE && (TargetToSourceBones[Parent] == INDEX_NONE
                    || SourceParents[SourceBone] != TargetToSourceBones[Parent])))))
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                TEXT("Invalid target reference transform, parent index or source bone projection."));
        }
        if (Ref.GetScale3D().X == 0.0 || Ref.GetScale3D().Y == 0.0 || Ref.GetScale3D().Z == 0.0)
        {
            return Fail(OutFailure, EMtoUPoseMathError::Singular, Bone, Parent,
                TEXT("Target reference transform has a zero axis."));
        }
        const FMatrix Local = Ref.ToMatrixWithScale();
        FMatrix& Component = TargetRefComponents[Bone];
        Component = Parent == INDEX_NONE ? Local : Local * TargetRefComponents[Parent];
        FMatrix& Correction = Binding.BindCorrections[Bone];
        Correction = SourceBone == INDEX_NONE ? FMatrix::Identity : Component * SourceBindInverses[SourceBone];
        if (!MtoUPoseMath::IsFiniteAffine(Component) || !MtoUPoseMath::IsFiniteAffine(Correction))
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                TEXT("Target reference component or bind correction exceeds the finite numeric range."));
        }
    }
    for (const int32 SourceCurve : InSourceCurves)
    {
        if (SourceCurve < 0 || SourceCurve >= InSourceCurveCount)
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, INDEX_NONE, INDEX_NONE,
                TEXT("Source curve projection index is outside the negotiated snapshot."));
        }
    }
    Binding.SourceCurves = TArray<int32>(InSourceCurves);
    *this = MoveTemp(Binding);
    return true;
}

bool FMtoUTargetPoseBinding::Evaluate(const FMtoUEvaluatedSourcePose& Source,
    TConstArrayView<float> SourceCurveValues, EMtoUCharacterSpace Space,
    const TOptional<FMatrix>& StructuralRootCorrection, FMtoUTargetPose& OutPose,
    FMtoUPoseMathFailure& OutFailure) const
{
    OutPose = {};
    OutFailure = {};
    if (Parents.IsEmpty() || Source.Components.Num() != SourceBoneCount || SourceCurveValues.Num() != SourceCurveCount)
    {
        return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, INDEX_NONE, INDEX_NONE,
            TEXT("Pose content does not match the frozen target projection."));
    }

    FMtoUTargetPose Pose;
    Pose.Locals.SetNumUninitialized(Parents.Num());
    TArray<FMatrix> Components;
    Components.SetNumUninitialized(Parents.Num());
    const bool bWorld = Space == EMtoUCharacterSpace::LevelWorld;
    for (int32 Bone = 0; Bone < Parents.Num(); ++Bone)
    {
        const int32 Parent = Parents[Bone];
        const int32 SourceBone = SourceBones[Bone];
        if (SourceBone == INDEX_NONE)
        {
            Pose.Locals[Bone] = RefLocals[Bone];
            continue;
        }

        FMatrix& Component = Components[Bone];
        const FMatrix& Offset = Bone == 0 && bWorld && StructuralRootCorrection.IsSet()
            ? *StructuralRootCorrection : BindCorrections[Bone];
        Component = Offset * Source.Components[SourceBone];
        if (!MtoUPoseMath::IsFiniteAffine(Component))
        {
            return Fail(OutFailure, EMtoUPoseMathError::InvalidValue, Bone, Parent,
                TEXT("Target current component matrix exceeds the finite numeric range."));
        }

        FMatrix Local = Component;
        if (Parent != INDEX_NONE && !RelativeLocal(Component, Components[Parent], Bone, Parent, Local, OutFailure))
        {
            return false;
        }
        const FVector Translation = Bone == 0 && bWorld ? Source.RootTranslation : Local.GetOrigin();
        if (!DecomposeTargetLocal(Local, Translation, Bone, Parent, Pose.Locals[Bone], OutFailure))
        {
            return false;
        }
    }
    Pose.Curves.Reserve(SourceCurves.Num());
    for (const int32 Curve : SourceCurves)
    {
        const float Value = SourceCurveValues[Curve];
        if (!FMath::IsFinite(Value))
        {
            OutFailure.Detail = FString::Printf(TEXT("Source curve %d is not finite."), Curve);
            return false;
        }
        Pose.Curves.Add(Value);
    }
    OutPose = MoveTemp(Pose);
    return true;
}
