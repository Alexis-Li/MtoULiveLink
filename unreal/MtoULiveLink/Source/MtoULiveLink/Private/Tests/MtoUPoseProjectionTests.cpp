// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoULiveLinkSource.h"

#include "Misc/AutomationTest.h"
#include "ReferenceSkeleton.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPoseProjectionTest, "MtoULiveLink.Display.CompositionPoseProjection",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPoseProjectionTest::RunTest(const FString& Parameters)
{
    const FName Root(TEXT("Root"));
    const FName Shared(TEXT("Shared"));
    const FName PartTip(TEXT("PartTip"));
    const FName MeshOnly(TEXT("MeshOnly"));
    const FTransform SharedRef(FRotator(0, 12, 0), FVector(10, 0, 0));
    const FTransform PartSharedRef(FRotator(0, 17, 0), FVector(10.14, 0, 0));
    constexpr double SmallScale = 1.0e-15;
    const FTransform MeshOnlyRef(FQuat::Identity, FVector(2, 3, 4), FVector(-1, SmallScale, 1));
    const FTransform RootRef(FVector(5, 0, 0));
    const FTransform TipRef(FVector(3, 0, 0));
    FReferenceSkeleton PrimarySkeleton;
    {
        FReferenceSkeletonModifier Modifier(PrimarySkeleton, nullptr);
        Modifier.Add(FMeshBoneInfo(Root, Root.ToString(), INDEX_NONE), RootRef);
        Modifier.Add(FMeshBoneInfo(Shared, Shared.ToString(), 0), SharedRef);
    }
    FReferenceSkeleton PartSkeleton;
    {
        FReferenceSkeletonModifier Modifier(PartSkeleton, nullptr);
        Modifier.Add(FMeshBoneInfo(Root, Root.ToString(), INDEX_NONE), RootRef);
        Modifier.Add(FMeshBoneInfo(MeshOnly, MeshOnly.ToString(), 0), MeshOnlyRef);
        Modifier.Add(FMeshBoneInfo(Shared, Shared.ToString(), 0), PartSharedRef);
        Modifier.Add(FMeshBoneInfo(PartTip, PartTip.ToString(), 2), TipRef);
    }

    const TMap<FName, int32> CompositionBones = {{Root, 0}, {Shared, 1}, {PartTip, 2}};
    const TArray<int32> Parents = {INDEX_NONE, 0, 1};
    FString Reason;
    FMtoUMeshPoseBinding Primary;
    Primary.MeshBones = {0, 1};
    FMtoUMeshPoseBinding Part;
    Part.MeshBones = {0, 1, 2, 3};
    FMtoUMeshPoseBinding PartLod;
    PartLod.MeshBones = {0, 2, 3};
    if (!TestTrue(TEXT("Primary maps its displayed bones"),
            Primary.BuildBoneProjection(PrimarySkeleton, CompositionBones, Parents, Reason) == EMtoUPoseApplyResult::Applied)
        || !TestTrue(TEXT("Part maps its displayed bones"),
            Part.BuildBoneProjection(PartSkeleton, CompositionBones, Parents, Reason) == EMtoUPoseApplyResult::Applied)
        || !TestTrue(TEXT("LOD omits a sibling without shifting the compact parent"),
            PartLod.BuildBoneProjection(PartSkeleton, CompositionBones, Parents, Reason) == EMtoUPoseApplyResult::Applied))
    {
        AddError(Reason);
        return false;
    }

    const TArray<int32> SourceBones = {0, 1, 2};
    const TArray<FTransform> CompositionRef = {RootRef, SharedRef, TipRef};
    const TArray<FMtoURawBind> RawBind = {{FMatrix::Identity, {}},
        {FTransform(FVector(10, 0, 0)).ToMatrixWithScale(), {}},
        {FTransform(FVector(13, 0, 0)).ToMatrixWithScale(), {}}};
    const TArray<FMatrix> Worlds = {FTransform(FVector(30, 0, 0)).ToMatrixWithScale(),
        FTransform(FRotator(0, 25, 0), FVector(41, 1, 0)).ToMatrixWithScale(),
        FTransform(FRotator(0, 30, 0), FVector(45, 4, 0)).ToMatrixWithScale()};
    FMtoUPoseMathFailure Failure;
    FMtoUSourcePoseBinding Source;
    FMtoUEvaluatedSourcePose Current;
    FMtoUTargetPoseBinding Composition;
    if (!TestTrue(TEXT("Freeze the source bind"), Source.Build(RawBind, Parents, Failure))
        || !TestTrue(TEXT("Freeze the shared reference"),
            Composition.Build(Source, CompositionRef, Parents, SourceBones, {}, 0, Failure))
        || !TestTrue(TEXT("Evaluate incoming worlds"), Source.Evaluate(Worlds, Current, Failure)))
    {
        AddError(Failure.Detail);
        return false;
    }

    for (const EMtoUCharacterSpace Space : {EMtoUCharacterSpace::BindingOrigin, EMtoUCharacterSpace::LevelWorld})
    {
        FMtoUTargetPose Pose;
        if (!TestTrue(TEXT("Evaluate the composition once"), Composition.Evaluate(Current, {}, Space, {}, Pose, Failure)))
        {
            AddError(Failure.Detail);
            return false;
        }
        TArray<FTransform> PrimaryLocals, PartLocals, PartLodLocals;
        Primary.ProjectBones(Pose.Locals, PrimaryLocals);
        Part.ProjectBones(Pose.Locals, PartLocals);
        PartLod.ProjectBones(Pose.Locals, PartLodLocals);
        TestTrue(TEXT("Part and primary share the same evaluated local despite different imported references"),
            PartLocals[2].Equals(PrimaryLocals[1], 1.0e-8));
        TestTrue(TEXT("Part-only bone is driven at both mesh detail levels"),
            PartLocals[3].Equals(Pose.Locals[2], 1.0e-8) && PartLodLocals[2].Equals(Pose.Locals[2], 1.0e-8)
            && !PartLocals[3].Equals(TipRef));
        TestTrue(TEXT("Mesh-only bone keeps its local including the negative scale"),
            PartLocals[1].Equals(MeshOnlyRef, 1.0e-8));
        TestTrue(TEXT("Mesh-only bone keeps its small nonzero scale exactly"),
            PartLocals[1].GetScale3D().Y == SmallScale);
        TestTrue(TEXT("LOD keeps the shared parent at its compact index"),
            PartLodLocals[1].Equals(PrimaryLocals[1], 1.0e-8));
        TestEqual(TEXT("The character space controls root placement"), PartLocals[0].GetTranslation().X,
            Space == EMtoUCharacterSpace::LevelWorld ? 30.0 : 35.0);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPoseProjectionInputTest, "MtoULiveLink.Display.CompositionPoseProjectionInputs",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPoseProjectionInputTest::RunTest(const FString& Parameters)
{
    const FName Root(TEXT("Root"));
    const FName OtherParent(TEXT("OtherParent"));
    const FName SocketBone(TEXT("SocketBone"));
    const FName ZeroScale(TEXT("ZeroScale"));
    const FName InvalidRotation(TEXT("InvalidRotation"));
    const TMap<FName, int32> CompositionBones = {{Root, 0}, {SocketBone, 1}, {OtherParent, 2}};
    const TArray<int32> Parents = {INDEX_NONE, 0, 0};
    FReferenceSkeleton Skeleton;
    {
        FReferenceSkeletonModifier Modifier(Skeleton, nullptr);
        Modifier.Add(FMeshBoneInfo(Root, Root.ToString(), INDEX_NONE), FTransform::Identity);
        Modifier.Add(FMeshBoneInfo(OtherParent, OtherParent.ToString(), 0), FTransform::Identity);
        // A socket can include this unweighted bone even though the composition took it from another mesh.
        Modifier.Add(FMeshBoneInfo(SocketBone, SocketBone.ToString(), 1), FTransform::Identity);
        Modifier.Add(FMeshBoneInfo(ZeroScale, ZeroScale.ToString(), 0),
            FTransform(FQuat::Identity, FVector::ZeroVector, FVector(1, 0, 1)));
        Modifier.Add(FMeshBoneInfo(InvalidRotation, InvalidRotation.ToString(), 0), FTransform::Identity);
        Modifier.UpdateRefPoseTransform(4, FTransform(FQuat(0, 0, 0, 2), FVector::ZeroVector));
    }

    FMtoUMeshPoseBinding Binding;
    FString Reason;
    Binding.MeshBones = {0, 1};
    TestTrue(TEXT("Bones outside the current display do not block it"),
        Binding.BuildBoneProjection(Skeleton, CompositionBones, Parents, Reason) == EMtoUPoseApplyResult::Applied);

    Binding.MeshBones = {0, 2};
    TestTrue(TEXT("An incomplete display still waits for its direct parent"),
        Binding.BuildBoneProjection(Skeleton, CompositionBones, Parents, Reason) == EMtoUPoseApplyResult::Retry);

    Binding.MeshBones = {0, 1, 2};
    TestTrue(TEXT("The same socket bone under a different direct parent rejects the group"),
        Binding.BuildBoneProjection(Skeleton, CompositionBones, Parents, Reason) == EMtoUPoseApplyResult::Rejected);
    TestTrue(TEXT("The parent diagnostic identifies the conflicting bone"), Reason.Contains(SocketBone.ToString()));

    Binding.MeshBones = {0, 3};
    TestTrue(TEXT("A displayed mesh-only reference with an exact zero scale axis rejects the group"),
        Binding.BuildBoneProjection(Skeleton, CompositionBones, Parents, Reason) == EMtoUPoseApplyResult::Rejected);
    TestTrue(TEXT("The reference diagnostic identifies the zero-scale bone"), Reason.Contains(ZeroScale.ToString()));

    Binding.MeshBones = {0, 4};
    TestTrue(TEXT("An invalid displayed mesh-only reference rotation rejects the group"),
        Binding.BuildBoneProjection(Skeleton, CompositionBones, Parents, Reason) == EMtoUPoseApplyResult::Rejected);
    return true;
}

#endif
