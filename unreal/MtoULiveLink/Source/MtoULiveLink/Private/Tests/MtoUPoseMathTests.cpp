// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoUCharacterComposition.h"
#include "MtoUPoseMath.h"
#include "MtoUPoseWire.h"

#include "Dom/JsonObject.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
FMatrix MatrixFromJson(const TArray<TSharedPtr<FJsonValue>>& Elements)
{
    FMatrix Matrix;
    for (int32 Entry = 0; Entry < 16; ++Entry)
    {
        Matrix.M[Entry / 4][Entry % 4] = Elements[Entry]->AsNumber();
    }
    return Matrix;
}

FMatrix Translated(double X, double Y = 0.0, double Z = 0.0)
{
    FMatrix Result = FMatrix::Identity;
    Result.SetOrigin(FVector(X, Y, Z));
    return Result;
}

bool ReadJson(const FString& Text, TSharedPtr<FJsonObject>& OutObject)
{
    return FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), OutObject) && OutObject.IsValid();
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUMayaMatrixReferenceTest, "MtoUOptIn.Runtime.PoseMath.MayaReference",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUMayaMatrixReferenceTest::RunTest(const FString& Parameters)
{
    FString Path;
    FString Text;
    TSharedPtr<FJsonObject> Reference;
    if (!FParse::Value(FCommandLine::Get(), TEXT("-MtoUPoseMatrixReference="), Path)
        || !FFileHelper::LoadFileToString(Text, *Path) || !ReadJson(Text, Reference))
    {
        AddError(TEXT("Pass -MtoUPoseMatrixReference=<checkout>/protocol/pose_matrix_reference/cases.json."));
        return false;
    }

    double MaxPositionCm = 0.0;
    double MaxOrientationDeg = 0.0;
    double MaxRelativeScale = 0.0;
    int32 ComparedBones = 0;
    int32 SingularCases = 0;
    for (const TSharedPtr<FJsonValue>& Value : Reference->GetArrayField(TEXT("cases")))
    {
        const TSharedPtr<FJsonObject>& Case = Value->AsObject();
        const FString Id = Case->GetStringField(TEXT("id"));
        const TArray<TSharedPtr<FJsonValue>>& Bones = Case->GetArrayField(TEXT("bones"));
        TArray<FMatrix> Worlds;
        TArray<int32> Parents;
        for (const TSharedPtr<FJsonValue>& BoneValue : Bones)
        {
            const TSharedPtr<FJsonObject>& Bone = BoneValue->AsObject();
            Worlds.Add(MatrixFromJson(Bone->GetArrayField(TEXT("world"))));
            Parents.Add(int32(Bone->GetNumberField(TEXT("parent"))));
        }
        TArray<FTransform> Actual;
        FMtoUPoseMathFailure Failure;
        const bool bConverted = MtoUPoseMath::BuildMayaLocalPose(Worlds, Parents, Actual, Failure);
        const TSharedPtr<FJsonObject>* ExpectedError = nullptr;
        if (Case->TryGetObjectField(TEXT("new_error"), ExpectedError))
        {
            ++SingularCases;
            TestFalse(Id + TEXT(" rejects singular parent"), bConverted);
            TestTrue(Id + TEXT(" exposes no partial locals"), Actual.IsEmpty());
            TestTrue(Id + TEXT(" classifies singularity"), Failure.Error == EMtoUPoseMathError::Singular);
            TestEqual(Id + TEXT(" identifies bone"),
                Failure.BoneIndex, int32((*ExpectedError)->GetNumberField(TEXT("bone_index"))));
            TestEqual(Id + TEXT(" identifies parent"),
                Failure.ParentIndex, int32((*ExpectedError)->GetNumberField(TEXT("parent_index"))));
            continue;
        }
        if (!TestTrue(Id + TEXT(" converts against Maya reference: ") + Failure.Detail, bConverted))
        {
            continue;
        }
        for (int32 Bone = 0; Bone < Actual.Num(); ++Bone)
        {
            ++ComparedBones;
            const TArray<TSharedPtr<FJsonValue>>& Expected = Bones[Bone]->AsObject()->GetArrayField(TEXT("legacy_ue_local"));
            const FVector ExpectedLocation(Expected[0]->AsNumber(), Expected[1]->AsNumber(), Expected[2]->AsNumber());
            const FQuat ExpectedRotation(Expected[3]->AsNumber(), Expected[4]->AsNumber(),
                Expected[5]->AsNumber(), Expected[6]->AsNumber());
            const FVector ExpectedScale(Expected[7]->AsNumber(), Expected[8]->AsNumber(), Expected[9]->AsNumber());
            const FString Label = Id + FString::Printf(TEXT(" bone %d"), Bone);
            const FTransform& Local = Actual[Bone];
            const double PositionError = FVector::Distance(Local.GetTranslation(), ExpectedLocation);
            const double Dot = FMath::Abs(Local.GetRotation().GetNormalized() | ExpectedRotation.GetNormalized());
            const double OrientationError = FMath::RadiansToDegrees(2.0 * FMath::Acos(FMath::Min(Dot, 1.0)));
            TestTrue(Label + TEXT(" within 0.01 cm"), PositionError <= 0.01);
            TestTrue(Label + TEXT(" within 0.05 degrees"), OrientationError <= 0.05);
            MaxPositionCm = FMath::Max(MaxPositionCm, PositionError);
            MaxOrientationDeg = FMath::Max(MaxOrientationDeg, OrientationError);
            for (int32 Axis = 0; Axis < 3; ++Axis)
            {
                const double ActualAxis = Local.GetScale3D()[Axis];
                const double ExpectedAxis = ExpectedScale[Axis];
                const bool bPreservedSign = (ActualAxis < 0.0) == (ExpectedAxis < 0.0);
                const bool bPreservedZero = (ActualAxis == 0.0) == (ExpectedAxis == 0.0);
                const double ScaleError = ExpectedAxis == 0.0 ? FMath::Abs(ActualAxis)
                    : FMath::Abs((ActualAxis - ExpectedAxis) / ExpectedAxis);
                TestTrue(Label + FString::Printf(TEXT(" scale axis %d"), Axis),
                    bPreservedSign && bPreservedZero && ScaleError <= 5.0e-4);
                MaxRelativeScale = FMath::Max(MaxRelativeScale, ScaleError);
            }
        }
    }

    TestTrue(TEXT("Maya reference includes both usable poses and singular parent"), ComparedBones > 0 && SingularCases > 0);
    AddInfo(FString::Printf(TEXT("Maya reference: %d bones, max %.10g cm, %.10g degrees, %.10g relative scale error; %d singular group."),
        ComparedBones, MaxPositionCm, MaxOrientationDeg, MaxRelativeScale, SingularCases));
    return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPoseBindingTest, "MtoULiveLink.Protocol.PoseBinding",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPoseBindingTest::RunTest(const FString& Parameters)
{
    TSharedPtr<FJsonObject> Json;
    if (!TestTrue(TEXT("Bind input is JSON"), ReadJson(TEXT(R"JSON(
        {"saved":{"world":[1,0,0,0,0,1,0,0,0,0,1,0,10,0,0,1]},
         "capture":{"capture_world":[1,0,0,0,0,1,0,0,0,0,1,0,105,0,0,1],
                    "capture_parent_world":[1,0,0,0,0,1,0,0,0,0,1,0,100,0,0,1]},
         "incomplete":{"capture_world":[1,0,0,0,0,1,0,0,0,0,1,0,105,0,0,1]},
         "nonaffine":{"world":[1,0,0,0.1,0,1,0,0,0,0,1,0,10,0,0,1]},
         "mixed":{"world":[],"capture_world":[],"capture_parent_world":[]}}
    )JSON"), Json)))
    {
        return false;
    }

    TArray<FMtoURawBind> RawBinds;
    RawBinds.SetNum(3);
    FString Error;
    if (!TestTrue(TEXT("Read saved raw binding"),
            ParseMtoURawBind(Json->TryGetField(TEXT("saved")), 0, RawBinds[0], Error))
        || !TestTrue(TEXT("Read captured raw binding"),
            ParseMtoURawBind(Json->TryGetField(TEXT("capture")), 1, RawBinds[1], Error)))
    {
        return false;
    }
    FMtoURawBind Refused;
    TestFalse(TEXT("Capture parent cannot be omitted"),
        ParseMtoURawBind(Json->TryGetField(TEXT("incomplete")), 1, Refused, Error));
    TestFalse(TEXT("Capture parent at the root must be identity"),
        ParseMtoURawBind(Json->TryGetField(TEXT("capture")), 0, Refused, Error));
    TestFalse(TEXT("Bind shapes are mutually exclusive"),
        ParseMtoURawBind(Json->TryGetField(TEXT("mixed")), 0, Refused, Error));
    TestFalse(TEXT("Reject projective bind matrix"),
        ParseMtoURawBind(Json->TryGetField(TEXT("nonaffine")), 0, Refused, Error));

    RawBinds[2].World = Translated(18.0);
    const TArray<int32> Parents = {INDEX_NONE, 0, 1};
    FMtoUSourcePoseBinding Source;
    FMtoUPoseMathFailure Failure;
    if (!TestTrue(TEXT("Build authoritative source snapshot"), Source.Build(RawBinds, Parents, Failure)))
    {
        AddError(Failure.Detail);
        return false;
    }
    TestEqual(TEXT("Use captured local offset with already resolved bind parent"),
        Source.GetBindComponents()[1].GetOrigin().X, 15.0);
    TestEqual(TEXT("Saved child resolves against the reconstructed captured parent"),
        Source.GetBindLocals()[2].GetTranslation().X, 3.0);
    TestEqual(TEXT("Source bind inverse is precomputed"),
        Source.GetBindComponentInverses()[2].GetOrigin().X, -18.0);

    const FTransform TargetRoot = FTransform(FVector(100.0, 0.0, 0.0));
    const TArray<FTransform> RefLocals = {TargetRoot,
        FTransform(FVector(7.0, 0.0, 0.0)), FTransform(FVector(11.0, 0.0, 0.0))};
    const TArray<int32> TargetToSourceBones = {0, 1, 2};
    const TArray<int32> AllCurves = {1, 0};
    FMtoUTargetPoseBinding Part;
    if (!TestTrue(TEXT("Per-component projection includes a part-only tip and chosen curve order"),
        Part.Build(Source, RefLocals, Parents, TargetToSourceBones, AllCurves, 2, Failure)))
    {
        AddError(Failure.Detail);
        return false;
    }
    FMtoUTargetPoseBinding DriverLod;
    const TArray<int32> DriverCurves = {0};
    const TArray<int32> DriverBones = {0, INDEX_NONE};
    if (!TestTrue(TEXT("Driver LOD freezes its own bone and curve projection"),
        DriverLod.Build(Source, MakeArrayView(RefLocals.GetData(), 2), MakeArrayView(Parents.GetData(), 2),
            DriverBones, DriverCurves, 2, Failure)))
    {
        AddError(Failure.Detail);
        return false;
    }

    const TArray<FMatrix> Worlds = {Translated(30.0), Translated(48.0), Translated(60.0)};
    const TArray<float> Curves = {0.25f, -0.75f};
    FMtoUEvaluatedSourcePose Current;
    if (!TestTrue(TEXT("Evaluate source world matrices once"), Source.Evaluate(Worlds, Current, Failure)))
    {
        AddError(Failure.Detail);
        return false;
    }

    FMtoUTargetPose BoundPose;
    if (TestTrue(TEXT("Binding origin retarget"),
        Part.Evaluate(Current, Curves, EMtoUCharacterSpace::BindingOrigin, {}, BoundPose, Failure)))
    {
        TestEqual(TEXT("Binding origin keeps the corrected root"), BoundPose.Locals[0].GetTranslation().X, 120.0);
        TestEqual(TEXT("Binding origin child follows corrected root"), BoundPose.Locals[1].GetTranslation().X, 20.0);
        TestEqual(TEXT("Part-only tip evaluates"), BoundPose.Locals[2].GetTranslation().X, 20.0);
        TestTrue(TEXT("Morphs use part's projected curve order"), BoundPose.Curves == TArray<float>{-0.75f, 0.25f});
    }

    const TArray<FMtoUWeightedBoneReference> References = {{1, Translated(110.0)}, {2, Translated(113.0)}};
    const TOptional<FMatrix> Correction = MtoUFindPoseStructuralRootCorrection(Source, TargetRoot, References,
        [](FMtoUStructuralRootImportEvidence& Import)
        {
            Import.DefaultPose = Translated(100.0);
            Import.AnimationStart = Import.DefaultPose;
            Import.SavedBindPoses.Add(Translated(105.0));
            return true;
        });
    TestTrue(TEXT("Structural root evidence confirms the saved-as-imported correction"), Correction.IsSet());
    FMtoUTargetPose WorldPose;
    if (TestTrue(TEXT("Level world retarget"),
        Part.Evaluate(Current, Curves, EMtoUCharacterSpace::LevelWorld, Correction, WorldPose, Failure)))
    {
        TestEqual(TEXT("Level world root takes Maya world translation"), WorldPose.Locals[0].GetTranslation().X, 30.0);
        TestEqual(TEXT("Children are reparented against the structural root correction"),
            WorldPose.Locals[1].GetTranslation().X, 15.0);
    }
    FMtoUTargetPose DriverPose;
    if (TestTrue(TEXT("Driver leaves unmapped bones in reference pose"),
        DriverLod.Evaluate(Current, Curves, EMtoUCharacterSpace::LevelWorld, Correction, DriverPose, Failure)))
    {
        TestEqual(TEXT("Unmapped compact bone remains reference local"), DriverPose.Locals[1].GetTranslation().X, 7.0);
        TestTrue(TEXT("Driver only receives its own Morph"), DriverPose.Curves == TArray<float>{0.25f});
    }

    FMtoUEvaluatedSourcePose Large = Current;
    Large.RootTranslation.X = 1.0e50;
    TestFalse(TEXT("Out-of-range display result drops the whole target pose"),
        Part.Evaluate(Large, Curves, EMtoUCharacterSpace::LevelWorld, Correction, WorldPose, Failure));
    TestTrue(TEXT("Output overflow is an invalid value, with no partial pose"),
        Failure.Error == EMtoUPoseMathError::InvalidValue && WorldPose.Locals.IsEmpty());

    const FMatrix DependentParent(FVector(2.0, 6.0, 1.0), FVector(1.0, 1.0, 1.0),
        FVector(3.0, 7.0, 2.0), FVector::ZeroVector);
    const TArray<int32> TwoBoneParents = {INDEX_NONE, 0};
    TArray<FTransform> RecoveredLocals;
    TestFalse(TEXT("Dependent nonzero world axes cannot be used as a parent"),
        MtoUPoseMath::BuildMayaLocalPose({DependentParent, FMatrix::Identity},
            TwoBoneParents, RecoveredLocals, Failure));
    TestTrue(TEXT("A dependent parent rejects the whole source pose at its child"),
        Failure.Error == EMtoUPoseMathError::Singular && Failure.BoneIndex == 1
            && Failure.ParentIndex == 0 && RecoveredLocals.IsEmpty());

    const FMatrix TinyParent(FVector(2e-12, 6e-12, 1e-12), FVector(1.0, 1.0, 1.0),
        FVector(0.0, 0.0, 1.0), FVector::ZeroVector);
    if (TestTrue(TEXT("A rotated independent tiny world axis is still invertible"),
        MtoUPoseMath::BuildMayaLocalPose({TinyParent, TinyParent}, TwoBoneParents, RecoveredLocals, Failure)))
    {
        TestTrue(TEXT("The child of a tiny parent recovers its identity local pose"),
            RecoveredLocals[1].Equals(FTransform::Identity, 1e-9));
    }

    const TArray<int32> SingleRoot = {INDEX_NONE};
    const TArray<int32> RootSourceBone = {0};
    const TArray<FMtoURawBind> UnitBind = {FMtoURawBind{}};
    const TArray<FTransform> RotatedReference = {
        FTransform(FQuat(FVector::UpVector, UE_PI / 4.0), FVector::ZeroVector, FVector::OneVector)};
    FMtoUSourcePoseBinding UnitSource;
    FMtoUTargetPoseBinding RotatedTarget;
    if (TestTrue(TEXT("Build a target whose reference rotates a source zero axis into two nonzero rows"),
        UnitSource.Build(UnitBind, SingleRoot, Failure)
            && RotatedTarget.Build(UnitSource, RotatedReference, SingleRoot, RootSourceBone, {}, 0, Failure)))
    {
        FMatrix FlatWorld = FMatrix::Identity;
        FlatWorld.M[0][0] = 0.0;
        TestFalse(TEXT("A source zero scale rejects the entire pose before rotated target correction"),
            UnitSource.Evaluate({FlatWorld}, Current, Failure)
                && RotatedTarget.Evaluate(Current, {}, EMtoUCharacterSpace::BindingOrigin, {}, BoundPose, Failure));
        TestTrue(TEXT("Zero scale reports a singular source bone without exposing pose components"),
            Failure.Error == EMtoUPoseMathError::Singular && Failure.BoneIndex == 0
                && Failure.ParentIndex == INDEX_NONE && Current.Components.IsEmpty());

        FlatWorld.M[0][0] = 1e-12;
        TestTrue(TEXT("The same rotated target accepts a representable nonzero source axis"),
            UnitSource.Evaluate({FlatWorld}, Current, Failure)
                && RotatedTarget.Evaluate(Current, {}, EMtoUCharacterSpace::BindingOrigin, {}, BoundPose, Failure));
    }

    FMtoURawBind TinyBind;
    TinyBind.World.M[0][0] = 1e-12;
    const TArray<FMtoURawBind> SmallBind = {TinyBind};
    const TArray<FMatrix> SmallWorlds = {TinyBind.World};
    const TArray<int32> RootParent = {INDEX_NONE};
    const TArray<int32> RootProjection = {0};
    const TArray<FTransform> SmallReference = {
        FTransform(FQuat::Identity, FVector::ZeroVector, FVector(1e-12, 1.0, 1.0))};
    FMtoUSourcePoseBinding SmallSource;
    FMtoUTargetPoseBinding SmallTarget;
    if (TestTrue(TEXT("Tiny source and target axes can be bound and evaluated"),
        SmallSource.Build(SmallBind, RootParent, Failure)
            && SmallSource.Evaluate(SmallWorlds, Current, Failure)
            && SmallTarget.Build(SmallSource, SmallReference, RootParent, RootProjection, {}, 0, Failure)
            && SmallTarget.Evaluate(Current, {}, EMtoUCharacterSpace::BindingOrigin, {}, BoundPose, Failure)))
    {
        TestTrue(TEXT("Final target axis preserves nonzero 1e-12 scale"),
            FMath::IsNearlyEqual(BoundPose.Locals[0].GetScale3D().X, 1e-12, 1e-24));
    }

    return !HasAnyErrors();
}

#endif
