// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUPoseDisplay.h"

#include "AnimationRuntime.h"
#include "Algo/BinarySearch.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimInstanceProxy.h"
#include "CoreGlobals.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "Misc/ScopeExit.h"
#include "MtoUCacheMemory.h"
#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkSource.h"
#include "MtoULiveLinkBinding.h"
#include "MtoUPoseAnimInstance.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalRenderPublic.h"
#include "UObject/StrongObjectPtrTemplates.h"
#include "UObject/UnrealType.h"

namespace
{
bool IsReady(const FMtoUDisplayTarget& Target, const UWorld* World)
{
    const USkeletalMeshComponent* Component = Target.Component;
    const USkeletalMesh* Mesh = Target.Mesh;
    return IsValid(Component) && Component->IsRegistered() && Component->GetWorld() == World
        && IsValid(Mesh) && Component->GetSkeletalMeshAsset() == Mesh
        && !Mesh->IsCompiling() && Mesh->GetSkeleton() && Component->bEnableAnimation
        && (Target.LeaderIndex != INDEX_NONE || Component->GetNumComponentSpaceTransforms() > 0);
}

void SetMorphs(USkeletalMeshComponent& Component, const TMap<FName, float>& Morphs)
{
    Component.ClearMorphTargets();
    for (const TPair<FName, float>& Morph : Morphs)
    {
        Component.SetMorphTarget(Morph.Key, Morph.Value, false);
    }
}

void QueueRenderUpdate(USkeletalMeshComponent& Component, bool bMorphsChanged)
{
    Component.MarkRenderDynamicDataDirty();
    const FSkeletalMeshObject* RenderMesh = Component.GetMeshObject();
    if (bMorphsChanged && RenderMesh && RenderMesh->IsGPUSkinMesh()
        && Component.MorphTargetWeights.ContainsByPredicate([](float Weight) { return Weight != 0.0f; }))
    {
        // UE 5.7 can bind the previous Morph stream before filling the other
        // GPU buffer on its first use. Queue the verified update now and let
        // the normal end-of-frame submission bind the populated stream before draw.
        Component.DoDeferredRenderUpdates_Concurrent();
        Component.MarkRenderDynamicDataDirty();
    }
}

struct FShownPose
{
    TArray<FTransform> Components;
    TArray<FTransform> Locals;
    TMap<FName, float> Overrides;
    FMorphTargetWeightMap ActiveMorphs;
    TArray<float> Weights;
    const FSkeletalMeshObject* RenderMesh;
    int32 LOD;

    explicit FShownPose(USkeletalMeshComponent& Component)
        : Components(Component.GetComponentSpaceTransforms())
        , Locals(Component.GetBoneSpaceTransforms())
        , Overrides(Component.GetMorphTargetCurves())
        , ActiveMorphs(Component.ActiveMorphTargets)
        , Weights(Component.MorphTargetWeights)
        , RenderMesh(Component.GetMeshObject())
        , LOD(Component.GetPredictedLODLevel())
    {
    }

    void Restore(USkeletalMeshComponent& Component, bool bFollower) const
    {
        const bool bMorphsChanged = !MatchesRenderMorphs(Component);
        SetMorphs(Component, Overrides);
        Component.ActiveMorphTargets = ActiveMorphs;
        Component.MorphTargetWeights = Weights;
        if (!bFollower && Component.IsRegistered() && !Components.IsEmpty()
            && Component.GetEditableComponentSpaceTransforms().Num() == Components.Num())
        {
            Component.GetEditableComponentSpaceTransforms() = Components;
PRAGMA_DISABLE_DEPRECATION_WARNINGS
            Component.BoneSpaceTransforms = Locals;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
            Component.ApplyEditedComponentSpaceTransforms();
            Component.UpdateChildTransforms();
        }
        QueueRenderUpdate(Component, bMorphsChanged);
    }

    bool MatchesRenderMorphs(const USkeletalMeshComponent& Component) const
    {
        return RenderMesh == Component.GetMeshObject() && LOD == Component.GetPredictedLODLevel()
            && Weights == Component.MorphTargetWeights;
    }
};

// UE exposes a read-only view of linked animation instances. Temporarily
// detach the reflected array so the original linked graphs stay alive and
// cannot be ticked by the skeletal component while the display drives it.
TArray<TObjectPtr<UAnimInstance>>& LinkedGraphs(USkeletalMeshComponent& Component)
{
    static const FArrayProperty* Property = FindFProperty<FArrayProperty>(
        USkeletalMeshComponent::StaticClass(), TEXT("LinkedInstances"));
    check(Property && CastField<FObjectPropertyBase>(Property->Inner));
    return *Property->ContainerPtrToValuePtr<TArray<TObjectPtr<UAnimInstance>>>(&Component);
}

struct FDisplayLease
{
    TWeakObjectPtr<USkeletalMeshComponent> Component;
    TWeakObjectPtr<USkeletalMesh> Mesh;
    TStrongObjectPtr<UAnimInstance> OriginalAnimation;
    TStrongObjectPtr<UAnimInstance> OriginalPostProcess;
    TArray<TStrongObjectPtr<UAnimInstance>> OriginalLinked;
    TWeakObjectPtr<UMtoUPoseAnimInstance> Driver;
    TSharedPtr<const FMtoUDisplayBonePose> HeldPose;
    FShownPose OriginalPose;
    TOptional<FShownPose> LastShown;
    bool bFollower;
    bool bTick;
    bool bUpdateInEditor;
    bool bPostProcessDisabled;
    bool bRateOptimization;
    bool bExternalRate;
    bool bForceRefPose;

    FDisplayLease(const FMtoUDisplayTarget& Target, FShownPose Before)
        : Component(Target.Component)
        , Mesh(Target.Mesh)
        , OriginalAnimation(Target.Component->GetAnimInstance())
        , OriginalPostProcess(Target.Component->GetPostProcessInstance())
        , OriginalPose(MoveTemp(Before))
        , bFollower(Target.LeaderIndex != INDEX_NONE)
        , bTick(Target.Component->IsComponentTickEnabled())
        , bUpdateInEditor(Target.Component->GetUpdateAnimationInEditor())
        , bPostProcessDisabled(Target.Component->GetDisablePostProcessBlueprint())
        , bRateOptimization(Target.Component->bEnableUpdateRateOptimizations)
        , bExternalRate(Target.Component->IsUsingExternalTickRateControl())
        , bForceRefPose(Target.Component->bForceRefpose)
    {
        for (UAnimInstance* Instance : AsConst(*Target.Component).GetLinkedAnimInstances())
        {
            OriginalLinked.Emplace(Instance);
        }
    }

    void Install(USkeletalMeshComponent& Display)
    {
        Display.SetComponentTickEnabled(false);
        Display.SetUpdateAnimationInEditor(false);
        Display.SetDisablePostProcessBlueprint(true);
        Display.bEnableUpdateRateOptimizations = false;
        Display.EnableExternalTickRateControl(false);
        Display.bForceRefpose = false;
        LinkedGraphs(Display).Reset();
        Display.PostProcessAnimInstance = nullptr;
        if (bFollower)
        {
            Display.AnimScriptInstance = nullptr;
        }
        else if (!Driver.IsValid() || Display.GetAnimInstance() != Driver.Get())
        {
            // Swap only the transient graph. Keep the configured class, mode,
            // old graph instance and its linked instances for exact handback.
            UMtoUPoseAnimInstance* Instance = NewObject<UMtoUPoseAnimInstance>(&Display);
            Display.AnimScriptInstance = Instance;
            Instance->InitializeAnimation();
            Instance->SetPose(HeldPose);
            Driver = Instance;
        }
    }

    bool Owns(const USkeletalMeshComponent& Display) const
    {
        return Component.Get() == &Display && Mesh.Get() == Display.GetSkeletalMeshAsset()
            && (bFollower ? Display.GetAnimInstance() == nullptr
                : Driver.IsValid() && Driver.Get() == Display.GetAnimInstance())
            && Display.GetPostProcessInstance() == nullptr
            && Display.GetLinkedAnimInstances().IsEmpty() && !Display.IsComponentTickEnabled()
            && !Display.GetUpdateAnimationInEditor() && Display.GetDisablePostProcessBlueprint();
    }

    void Release()
    {
        USkeletalMeshComponent* Display = Component.Get();
        if (!IsValid(Display))
        {
            return;
        }
        if (Display->IsRegistered())
        {
            Display->HandleExistingParallelEvaluationTask(true, true);
            if (!IsValid(Display))
            {
                return;
            }
        }
        const bool bSameMesh = Mesh.Get() == Display->GetSkeletalMeshAsset();
        if (bSameMesh)
        {
            Display->AnimScriptInstance = OriginalAnimation.Get();
            TArray<TObjectPtr<UAnimInstance>>& Linked = LinkedGraphs(*Display);
            Linked.Reset(OriginalLinked.Num());
            for (const TStrongObjectPtr<UAnimInstance>& Instance : OriginalLinked)
            {
                Linked.Add(Instance.Get());
            }
            // The engine reinitializes a present post process when reenabled.
            // Restore the flag first so the original instance stays intact.
            Display->PostProcessAnimInstance = nullptr;
            Display->SetDisablePostProcessBlueprint(bPostProcessDisabled);
            Display->PostProcessAnimInstance = OriginalPostProcess.Get();
            OriginalPose.Restore(*Display, bFollower);
            if (!bFollower)
            {
                // The display may have changed LOD while the graph was held.
                // Rebuild the shared required bones on its next natural update.
                Display->bRequiredBonesUpToDate = false;
            }
        }
        else
        {
            // SetSkeletalMesh already removed the old overrides. The new mesh
            // can have its own weights by now. Only remove our transient graph
            // if the engine reused it for the new mesh because they share a skeleton.
            if (Driver.IsValid() && Display->GetAnimInstance() == Driver.Get())
            {
                const FShownPose Replacement(*Display);
                const USkeletalMesh* ReplacementMesh = Display->GetSkeletalMeshAsset();
                Display->AnimScriptInstance = nullptr;
                Display->InitAnim(true);
                if (!IsValid(Display))
                {
                    return;
                }
                if (Display->GetSkeletalMeshAsset() == ReplacementMesh)
                {
                    Replacement.Restore(*Display, true);
                }
            }
            Display->SetDisablePostProcessBlueprint(bPostProcessDisabled);
        }

        Display->bForceRefpose = bForceRefPose;
        Display->bEnableUpdateRateOptimizations = bRateOptimization;
        Display->EnableExternalTickRateControl(bExternalRate);
        if (Display->IsRegistered())
        {
            Display->SetUpdateAnimationInEditor(bUpdateInEditor);
        }
        else
        {
            // The engine setter is a no-op until registration. Restore the
            // reflected field now so OnRegister starts with the user's setting.
            static const FBoolProperty* Property = FindFProperty<FBoolProperty>(
                USkeletalMeshComponent::StaticClass(), TEXT("bUpdateAnimationInEditor"));
            check(Property);
            Property->SetPropertyValue_InContainer(Display, bUpdateInEditor);
        }
        Display->SetComponentTickEnabled(bTick);
    }
};

struct FPreparedDisplay
{
    TSharedPtr<const FMtoUDisplayBonePose> Pose;
    TMap<FName, float> Morphs;
    TArray<float> ExpectedWeights;
    TArray<int32> FollowerBones;
};

bool MakePrepared(const FMtoUDisplayTarget& Target, FMtoUDisplayPose InPose, FPreparedDisplay& Out)
{
    if (InPose.Locals.Num() != Target.MeshBones.Num()
        || InPose.Locals.ContainsByPredicate([](const FTransform& Transform) { return !Transform.IsValid(); }))
    {
        return false;
    }
    for (const TPair<FName, float>& Morph : InPose.Morphs)
    {
        if (!FMath::IsFinite(Morph.Value))
        {
            return false;
        }
        if (Target.Mesh->FindMorphTarget(Morph.Key))
        {
            Out.Morphs.Add(Morph.Key, Morph.Value);
        }
    }
    FMorphTargetWeightMap ActiveMorphs;
    Out.ExpectedWeights.SetNumZeroed(Target.Mesh->GetMorphTargets().Num());
    FAnimationRuntime::AppendActiveMorphTargets(Target.Mesh, Out.Morphs, ActiveMorphs, Out.ExpectedWeights);
    if (Target.LeaderIndex == INDEX_NONE)
    {
        Out.Pose = MakeShared<FMtoUDisplayBonePose>(
            FMtoUDisplayBonePose{Target.MeshBones, MoveTemp(InPose.Locals), Out.Morphs});
    }
    return true;
}

bool VerifyPose(const FMtoUDisplayTarget& Target, const FPreparedDisplay& Prepared)
{
    USkeletalMeshComponent& Display = *Target.Component;
    if (Display.MorphTargetWeights != Prepared.ExpectedWeights)
    {
        return false;
    }
    if (!Prepared.Pose)
    {
        return true;
    }
    const TConstArrayView<FTransform> Locals = Display.GetBoneSpaceTransformsView();
    const TArray<FTransform>& Components = Display.GetComponentSpaceTransforms();
    const FReferenceSkeleton& Skeleton = Target.Mesh->GetRefSkeleton();
    for (int32 Index = 0; Index < Target.MeshBones.Num(); ++Index)
    {
        const int32 Bone = Target.MeshBones[Index];
        const int32 Parent = Skeleton.GetParentIndex(Bone);
        if (!Locals.IsValidIndex(Bone) || !Components.IsValidIndex(Bone)
            || (Parent != INDEX_NONE && !Components.IsValidIndex(Parent)))
        {
            return false;
        }
        const FTransform& Local = Prepared.Pose->Locals[Index];
        const FTransform Component = Parent == INDEX_NONE ? Local : Local * Components[Parent];
        if (!Locals[Bone].Equals(Local, UE_KINDA_SMALL_NUMBER)
            || !Components[Bone].Equals(Component, UE_KINDA_SMALL_NUMBER))
        {
            return false;
        }
    }
    return true;
}
}

struct FMtoUPoseDisplay::FState
{
    struct FExpectedTarget
    {
        TWeakObjectPtr<USkeletalMeshComponent> Component;
        TWeakObjectPtr<USkeletalMesh> Mesh;
    };

    struct FObject : FMtoUDisplayObject
    {
        EMtoUCharacterSpace PreviousSpace;
        TWeakObjectPtr<UMtoULiveLinkBinding> Binding;
        TArray<FExpectedTarget> Targets;
    };

    struct FPending
    {
        FMtoUDisplayGroup Group;
        FMtoUPrepareDisplayPose Prepare;
        FMtoUDisplayCompletion Complete;
    };

    bool Matches(const FMtoUDisplayGroup& Group) const
    {
        if (!World.IsValid() || bEndRequested || Group.Session != Session || Group.Epoch != Epoch
            || Group.Generation == 0
            || (LastApplied.IsSet() && Group.Generation <= LastApplied->Group.Generation)
            || Group.Rows.Num() != Objects.Num()
            || !FMath::IsFinite(Group.SampleTime))
        {
            return false;
        }
        for (int32 Index = 0; Index < Objects.Num(); ++Index)
        {
            if (Group.Rows[Index] != Objects[Index].Row)
            {
                return false;
            }
        }
        return true;
    }

    TWeakObjectPtr<UWorld> World;
    uint64 Session = 0;
    uint64 Epoch = 0;
    TOptional<FMtoUAppliedDisplayGroup> LastApplied;
    uint64 LatestRealtime = 0;
    TOptional<uint64> LastAttemptFrame;
    TOptional<uint64> LastWorldTick;
    EMtoUCharacterSpace Space = EMtoUCharacterSpace::BindingOrigin;
    TArray<FObject> Objects;
    TMap<TWeakObjectPtr<USkeletalMeshComponent>, FDisplayLease> Leases;
    TUniquePtr<FPending> Pending;
    TFunction<void()> WorldTick;
    uint64 RealtimeFence = 0;
    bool bInWorldTick = false;
    bool bApplying = false;
    bool bReturnWritersRequested = false;
    bool bEndRequested = false;

};

FMtoUPoseDisplay::FMtoUPoseDisplay() : State(MakeUnique<FState>()) {}

FMtoUPoseDisplay::~FMtoUPoseDisplay()
{
    End();
}

bool FMtoUPoseDisplay::Begin(UWorld& World, uint64 Session, uint64 Epoch, EMtoUCharacterSpace Space,
    TConstArrayView<FMtoUDisplayObject> Objects)
{
    check(IsInGameThread());
    if (State->Session || World.WorldType != EWorldType::Editor || !Session || !Epoch || Objects.IsEmpty())
    {
        return false;
    }
    TSet<AMtoULiveLinkActor*> Seen;
    TSet<FString> ObjectIds;
    TArray<FState::FObject> ExpectedObjects;
    for (const FMtoUDisplayObject& Object : Objects)
    {
        AMtoULiveLinkActor* Actor = Object.Actor.Get();
        if (!IsValid(Actor) || Actor->GetWorld() != &World || Actor->IsPoseDisplayActive()
            || Object.Row.ObjectId.IsEmpty() || Seen.Contains(Actor) || ObjectIds.Contains(Object.Row.ObjectId))
        {
            return false;
        }
        TArray<FMtoUDisplayTarget> Targets;
        if (!DescribeActor(*Actor, ExpectedObjects.Num(), Targets))
        {
            return false;
        }
        FState::FObject& Expected = ExpectedObjects.Add_GetRef(
            FState::FObject{Object, Actor->DisplayCharacterSpace, Actor->Binding.Get()});
        for (const FMtoUDisplayTarget& Target : Targets)
        {
            Expected.Targets.Add({Target.Component, Target.Mesh});
        }
        Seen.Add(Actor);
        ObjectIds.Add(Object.Row.ObjectId);
    }
    State->World = &World;
    State->Session = Session;
    State->Epoch = Epoch;
    State->Space = Space;
    State->Objects = MoveTemp(ExpectedObjects);
    for (const FState::FObject& Object : State->Objects)
    {
        Object.Actor->PoseDisplayOwner = this;
    }
    return true;
}

bool FMtoUPoseDisplay::SetEpoch(uint64 Epoch, TConstArrayView<FMtoUDisplayObject> Objects)
{
    check(IsInGameThread());
    if (!State->Session || Epoch <= State->Epoch || Objects.IsEmpty() || State->bApplying)
    {
        return false;
    }
    TArray<FState::FObject> Retained;
    for (const FMtoUDisplayObject& Object : Objects)
    {
        const FState::FObject* Previous = State->Objects.FindByPredicate([&Object](const FState::FObject& Entry)
        {
            return Entry.Actor == Object.Actor && Entry.Row == Object.Row;
        });
        if (!Previous || !Object.Actor.IsValid() || Retained.ContainsByPredicate([&Object](const FState::FObject& Entry)
            { return Entry.Actor == Object.Actor; }))
        {
            return false;
        }
        Retained.Add(*Previous);
    }
    ClearRealtime();
    TGuardValue<bool> Returning(State->bApplying, true);
    ON_SCOPE_EXIT { FinishDeferredRelease(); };
    for (const FState::FObject& Object : State->Objects)
    {
        AMtoULiveLinkActor* Actor = Object.Actor.Get();
        if (Actor && !Retained.ContainsByPredicate([Actor](const FState::FObject& Entry)
            { return Entry.Actor.Get() == Actor; }))
        {
            ReleaseActor(*Actor);
            Actor->PoseDisplayOwner = nullptr;
        }
    }
    State->Objects = MoveTemp(Retained);
    State->Epoch = Epoch;
    State->LastApplied.Reset();
    State->LatestRealtime = 0;
    return true;
}

void FMtoUPoseDisplay::ReturnWriters()
{
    check(IsInGameThread());
    ClearRealtime();
    if (State->bApplying)
    {
        State->bReturnWritersRequested = true;
        return;
    }
    State->bReturnWritersRequested = false;
    State->LastApplied.Reset();
    if (State->Leases.IsEmpty())
    {
        return;
    }
    TGuardValue<bool> Returning(State->bApplying, true);
    ON_SCOPE_EXIT { FinishDeferredRelease(); };
    for (const FState::FObject& Object : State->Objects)
    {
        if (AMtoULiveLinkActor* Actor = Object.Actor.Get())
        {
            ReleaseActor(*Actor);
        }
    }
    State->Leases.Reset();
}

void FMtoUPoseDisplay::End()
{
    check(IsInGameThread());
    ClearRealtime();
    if (State->bApplying)
    {
        State->bEndRequested = true;
        return;
    }
    State->Session = 0;
    State->Epoch = 0;
    State->LastApplied.Reset();
    State->LatestRealtime = 0;
    State->World.Reset();
    TGuardValue<bool> Returning(State->bApplying, true);
    for (const FState::FObject& Object : State->Objects)
    {
        if (AMtoULiveLinkActor* Actor = Object.Actor.Get())
        {
            ReleaseActor(*Actor);
        }
    }
    for (const FState::FObject& Object : State->Objects)
    {
        if (AMtoULiveLinkActor* Actor = Object.Actor.Get())
        {
            Actor->PoseDisplayOwner = nullptr;
        }
    }
    State->Objects.Reset();
    State->Leases.Reset();
    State->bReturnWritersRequested = false;
    State->bEndRequested = false;
}

void FMtoUPoseDisplay::FinishDeferredRelease()
{
    if (State->bEndRequested)
    {
        State->bApplying = false;
        End();
    }
    else if (State->bReturnWritersRequested)
    {
        State->bApplying = false;
        ReturnWriters();
    }
}

bool FMtoUPoseDisplay::OwnsPrimaryWriter(const AMtoULiveLinkActor& Actor) const
{
    return State->Leases.Contains(Actor.GetSkeletalMeshComponent());
}

void FMtoUPoseDisplay::ReleaseActor(AMtoULiveLinkActor& Actor)
{
    const FState::FObject* Object = State->Objects.FindByPredicate([&Actor](const FState::FObject& Entry)
    {
        return Entry.Actor.Get() == &Actor;
    });
    if (Object)
    {
        Actor.SetDisplayCharacterSpace(Object->PreviousSpace);
    }
    // Restore independent displays before the Model follower, whose Morphs
    // must be the ones it held before takeover, after leader propagation.
    TArray<TWeakObjectPtr<USkeletalMeshComponent>> Removed;
    TArray<TWeakObjectPtr<USkeletalMeshComponent>> Followers;
    for (TPair<TWeakObjectPtr<USkeletalMeshComponent>, FDisplayLease>& Entry : State->Leases)
    {
        if (USkeletalMeshComponent* Component = Entry.Key.Get(); Component && Component->GetOwner() == &Actor)
        {
            if (Entry.Value.bFollower)
            {
                Followers.Add(Entry.Key);
            }
            else
            {
                Entry.Value.Release();
                Removed.Add(Entry.Key);
            }
        }
    }
    for (const TWeakObjectPtr<USkeletalMeshComponent>& Key : Followers)
    {
        State->Leases.FindChecked(Key).Release();
        Removed.Add(Key);
    }
    for (const TWeakObjectPtr<USkeletalMeshComponent>& Key : Removed)
    {
        State->Leases.Remove(Key);
    }
}

void FMtoUPoseDisplay::SetWorldTick(TFunction<void()> InTick)
{
    check(IsInGameThread());
    State->WorldTick = MoveTemp(InTick);
}

bool FMtoUPoseDisplay::DescribeActor(AMtoULiveLinkActor& Actor, int32 ObjectIndex,
    TArray<FMtoUDisplayTarget>& OutTargets)
{
    if (!Actor.Binding)
    {
        return false;
    }
    const bool bModel = Actor.DisplayTarget == EMtoUDisplayTarget::GeneratedPreview
        || Actor.DisplayTarget == EMtoUDisplayTarget::OriginalGarment;
    if (!bModel && Actor.DisplayTarget != EMtoUDisplayTarget::Driver)
    {
        return false;
    }

    const int32 Leader = OutTargets.Num();
    USkeletalMesh* MainMesh = bModel ? Actor.GeneratedPreviewMesh.Get() : Actor.Binding->SkeletalMesh.Get();
    OutTargets.Add({ObjectIndex, Actor.SkeletalMeshComponent, MainMesh});
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : Actor.CharacterPartComponents)
    {
        if (!IsValid(Part.Get()))
        {
            return false;
        }
        OutTargets.Add({ObjectIndex, Part, Part->PartMesh});
    }
    if (bModel && !Actor.DriverGarmentMaterialSlots.IsEmpty())
    {
        OutTargets.Add({ObjectIndex, Actor.DriverMeshComponent, Actor.Binding->SkeletalMesh,
            INDEX_NONE, {}, Leader});
    }
    return true;
}

bool FMtoUPoseDisplay::ReadTargets(TArray<FMtoUDisplayTarget>& OutTargets) const
{
    OutTargets.Reset();
    const UWorld* World = State->World.Get();
    for (int32 Index = 0; Index < State->Objects.Num(); ++Index)
    {
        const FState::FObject& Object = State->Objects[Index];
        AMtoULiveLinkActor* Actor = Object.Actor.Get();
        const int32 First = OutTargets.Num();
        if (!IsValid(Actor) || Actor->IsActorBeingDestroyed() || Actor->GetWorld() != World
            || Actor->PoseDisplayOwner != this || Object.Binding.Get() != Actor->Binding
            || !DescribeActor(*Actor, Index, OutTargets) || OutTargets.Num() - First != Object.Targets.Num())
        {
            return false;
        }
        for (int32 Offset = 0; Offset < Object.Targets.Num(); ++Offset)
        {
            const FState::FExpectedTarget& Expected = Object.Targets[Offset];
            const FMtoUDisplayTarget& Target = OutTargets[First + Offset];
            if (Expected.Component.Get() != Target.Component || Expected.Mesh.Get() != Target.Mesh)
            {
                return false;
            }
        }
    }
    return true;
}

int64 FMtoUPoseDisplay::CacheTargetMemoryBytes(int32 Bones, int32 MeshMorphs, int32 AcceptedMorphs,
    int32 LODs, int32 LinkedGraphs, int32 SavedMorphOverrides, bool bFollower)
{
    using namespace MtoUCacheMemory;
    const int64 BoneIndices = Array<FBoneIndexType>(Bones);
    const int64 BoneTransforms = Array<FTransform>(Bones);
    const int64 MorphWeights = Array<float>(MeshMorphs);
    const int64 MorphNames = Map<FName, float>(AcceptedMorphs);
    const int64 Overrides = Map<FName, float>(FMath::Max(MeshMorphs, SavedMorphOverrides));
    const int64 ActiveMorphs = Map<const UMorphTarget*, int32>(MeshMorphs);

    // A compact layout can include sockets, virtual bones, parents or editor
    // followers in addition to the LOD skin influences. The full reference
    // skeleton bounds every such layout. Projections persist across LOD changes
    // and the replaced entry can overlap its replacement while being built.
    const int64 Projection = BoneIndices + Array<int32>(Bones) + BoneTransforms
        + Array<FName>(AcceptedMorphs) + Array<int32>(AcceptedMorphs);
    const int64 Projections = (static_cast<int64>(LODs) + 1) * FMath::Min<int64>(Projection, OverLimit)
        + 2 * Array<FMtoUMeshPoseBinding>(static_cast<int64>(LODs) + 1) + 2 * Set<int32>(Bones);

    // The original writer snapshot and the last displayed snapshot coexist
    // with commit/rollback scratch. Each snapshot stores full component and
    // local transforms and the complete Morph state.
    const int64 Shown = 2 * BoneTransforms + Overrides + ActiveMorphs + MorphWeights;
    const int64 Snapshots = 3 * Shown + 2 * Array<TStrongObjectPtr<UAnimInstance>>(LinkedGraphs);
    // Target selection, the candidate and its predecessor, prepared Morphs,
    // verification weights and UE's synchronous bone/curve evaluation.
    const int64 Pose = bFollower ? Array<int32>(Bones) : 3 * BoneIndices + 5 * BoneTransforms;
    const int64 Commit = Pose + 5 * MorphNames + 2 * Overrides + 2 * ActiveMorphs + 3 * MorphWeights
        + 2 * BoneIndices + Array<FVector>(Bones);
    // Outer staging/lease entries, the transient driver and its proxy.
    constexpr int64 Entry = sizeof(FMtoUDisplayTarget) + sizeof(FMtoUDisplayPose)
        + sizeof(FDisplayLease) + sizeof(FPreparedDisplay) + sizeof(FMtoUDisplayBonePose)
        + sizeof(UMtoUPoseAnimInstance) + sizeof(FAnimInstanceProxy)
        + 8 * sizeof(TWeakObjectPtr<USkeletalMeshComponent>);
    return FMath::Min<int64>(OverLimit, Projections + Snapshots + Commit + 2 * Entry);
}

TOptional<int64> FMtoUPoseDisplay::GetCacheMemoryBytes(TConstArrayView<FName> AcceptedMorphs) const
{
    TArray<FMtoUDisplayTarget> Targets;
    if (!ReadTargets(Targets) || Targets.IsEmpty())
    {
        return {};
    }
    int64 Bytes = 0;
    for (const FMtoUDisplayTarget& Target : Targets)
    {
        if (!IsValid(Target.Component) || !IsValid(Target.Mesh))
        {
            return {};
        }
        USkeletalMeshComponent& Component = *Target.Component;
        const USkeletalMesh& Mesh = *Target.Mesh;
        const FDisplayLease* Lease = State->Leases.Find(Target.Component);
        const int32 Linked = FMath::Max(AsConst(Component).GetLinkedAnimInstances().Num(),
            Lease ? Lease->OriginalLinked.Num() : 0);
        const int32 OverrideCount = FMath::Max(Component.GetMorphTargetCurves().Num(),
            Lease ? Lease->OriginalPose.Overrides.Num() : 0);
        int32 Owned = 0;
        for (const FName Name : AcceptedMorphs)
        {
            Owned += Mesh.FindMorphTarget(Name) != nullptr;
        }
        const FSkeletalMeshRenderData* RenderData = Mesh.GetResourceForRendering();
        const int32 LODs = FMath::Max(Mesh.GetLODNum(), RenderData ? RenderData->LODRenderData.Num() : 0);
        // A Model follower can receive zero overrides for the accepted names
        // its leader owns, so use its full accepted intersection as well.
        Bytes += CacheTargetMemoryBytes(Mesh.GetRefSkeleton().GetNum(), Mesh.GetMorphTargets().Num(),
            Owned, LODs, Linked, OverrideCount, Target.LeaderIndex != INDEX_NONE);
        if (Bytes > MtoUCacheMemory::Limit)
        {
            return MtoUCacheMemory::OverLimit;
        }
    }
    return Bytes;
}

bool FMtoUPoseDisplay::CollectTargets(TArray<FMtoUDisplayTarget>& OutTargets) const
{
    if (!ReadTargets(OutTargets))
    {
        return false;
    }
    const UWorld* World = State->World.Get();
    for (FMtoUDisplayTarget& Target : OutTargets)
    {
        if (!IsReady(Target, World))
        {
            return false;
        }
        USkeletalMeshComponent& Component = *Target.Component;
        const USkinnedMeshComponent* Leader = Target.LeaderIndex == INDEX_NONE
            ? nullptr : OutTargets[Target.LeaderIndex].Component;
        if ((Component.LeaderPoseComponent.Get() != Leader))
        {
            return false;
        }
        Component.UpdateLODStatus();
        Target.LOD = Component.GetPredictedLODLevel();
        const FSkeletalMeshRenderData* RenderData = Component.GetSkeletalMeshRenderData();
        if (!RenderData || !RenderData->LODRenderData.IsValidIndex(Target.LOD))
        {
            return false;
        }
        if (!Leader)
        {
            TArray<FBoneIndexType> FillBones;
            Component.ComputeRequiredBones(Target.MeshBones, FillBones, Target.LOD, false);
            if (Target.MeshBones.IsEmpty())
            {
                return false;
            }
        }
    }
    return true;
}

EMtoUPoseApplyResult FMtoUPoseDisplay::TryApply(const FMtoUDisplayGroup& Group,
    FMtoUPrepareDisplayPoseRef Prepare, FString& OutReason)
{
    check(IsInGameThread());
    OutReason.Reset();
    if (!State->Matches(Group))
    {
        return EMtoUPoseApplyResult::Stale;
    }
    if (!State->bInWorldTick || State->bApplying || State->LastAttemptFrame == GFrameCounter)
    {
        return EMtoUPoseApplyResult::Retry;
    }
    const uint64 Fence = State->RealtimeFence;
    const auto StillCurrent = [&]() { return State->RealtimeFence == Fence && State->Matches(Group); };
    State->LastAttemptFrame = GFrameCounter;
    TGuardValue<bool> Applying(State->bApplying, true);
    ON_SCOPE_EXIT { FinishDeferredRelease(); };

    TArray<FMtoUDisplayTarget> Targets;
    if (!CollectTargets(Targets))
    {
        OutReason = TEXT("A display or its current LOD is not ready.");
        return EMtoUPoseApplyResult::Retry;
    }
    TArray<FMtoUDisplayPose> Poses;
    const EMtoUPoseApplyResult Preparation = Prepare(Targets, Poses, OutReason);
    if (!StillCurrent())
    {
        return EMtoUPoseApplyResult::Stale;
    }
    if (Preparation != EMtoUPoseApplyResult::Applied)
    {
        return Preparation;
    }
    if (Poses.Num() != Targets.Num())
    {
        OutReason = TEXT("A pose group did not prepare every display.");
        return EMtoUPoseApplyResult::Rejected;
    }

    TArray<FPreparedDisplay> Prepared;
    Prepared.SetNum(Targets.Num());
    for (int32 Index = 0; Index < Targets.Num(); ++Index)
    {
        const FMtoUDisplayTarget& Target = Targets[Index];
        if (!IsReady(Target, State->World.Get()) || Target.Component->GetPredictedLODLevel() != Target.LOD)
        {
            OutReason = TEXT("A display changed during pose preparation.");
            return EMtoUPoseApplyResult::Retry;
        }
        if (!MakePrepared(Target, MoveTemp(Poses[Index]), Prepared[Index]))
        {
            OutReason = TEXT("A prepared display has invalid transforms or Morph values.");
            return EMtoUPoseApplyResult::Rejected;
        }
        if (Target.LeaderIndex != INDEX_NONE)
        {
            const FMtoUDisplayTarget& Leader = Targets[Target.LeaderIndex];
            // UE merges leader curves into followers before applying their
            // overrides. An omitted name in this complete group is zero.
            for (const TPair<FName, float>& Morph : Prepared[Target.LeaderIndex].Morphs)
            {
                if (Target.Mesh->FindMorphTarget(Morph.Key) && !Prepared[Index].Morphs.Contains(Morph.Key))
                {
                    Prepared[Index].Morphs.Add(Morph.Key, 0.0f);
                }
            }
            const TArray<int32>& BoneMap = Target.Component->GetLeaderBoneMap();
            const FSkeletalMeshLODRenderData& LOD = Target.Component->GetSkeletalMeshRenderData()->LODRenderData[Target.LOD];
            for (const FBoneIndexType Bone : LOD.ActiveBoneIndices)
            {
                if (!BoneMap.IsValidIndex(Bone)
                    || Algo::BinarySearch(Leader.MeshBones, static_cast<FBoneIndexType>(BoneMap[Bone])) == INDEX_NONE)
                {
                    OutReason = TEXT("The original garment's current LOD has no complete leader bone mapping.");
                    return EMtoUPoseApplyResult::Retry;
                }
                Prepared[Index].FollowerBones.Add(Bone);
            }
        }
    }

    TArray<TWeakObjectPtr<USkeletalMeshComponent>> Displays;
    TArray<TWeakObjectPtr<USkeletalMesh>> Meshes;
    TArray<EMtoUCharacterSpace> BeforeSpace;
    TArray<TWeakObjectPtr<USkeletalMeshComponent>> Acquired;
    Displays.Reserve(Targets.Num());
    Meshes.Reserve(Targets.Num());
    for (const FMtoUDisplayTarget& Target : Targets)
    {
        Displays.Add(Target.Component);
        Meshes.Add(Target.Mesh);
        Target.Component->HandleExistingParallelEvaluationTask(true, true);
        if (!StillCurrent() || !Displays.Last().IsValid() || !Meshes.Last().IsValid()
            || !IsReady(Target, State->World.Get()))
        {
            OutReason = TEXT("A display changed while its previous animation finished.");
            return EMtoUPoseApplyResult::Retry;
        }
    }

    for (const FState::FObject& Object : State->Objects)
    {
        AMtoULiveLinkActor* Actor = Object.Actor.Get();
        if (!IsValid(Actor))
        {
            return EMtoUPoseApplyResult::Stale;
        }
        BeforeSpace.Add(Actor->DisplayCharacterSpace);
    }

    bool bCommitted = false;
    bool bEvaluating = false;
    ON_SCOPE_EXIT
    {
        if (!bCommitted)
        {
            for (int32 Index = 0; Index < Displays.Num(); ++Index)
            {
                USkeletalMeshComponent* Display = Displays[Index].Get();
                if (!IsValid(Display))
                {
                    continue;
                }
                FDisplayLease* Lease = State->Leases.Find(Displays[Index]);
                if (Acquired.Contains(Displays[Index]))
                {
                    Lease->Release();
                    State->Leases.Remove(Displays[Index]);
                }
                else if (Lease && Display->IsRegistered() && Display->GetSkeletalMeshAsset() == Meshes[Index].Get())
                {
                    if (UMtoUPoseAnimInstance* Instance = Lease->Driver.Get())
                    {
                        Instance->SetPose(Lease->HeldPose);
                    }
                    const FShownPose& Held = Lease->LastShown.IsSet()
                        ? Lease->LastShown.GetValue() : Lease->OriginalPose;
                    Held.Restore(*Display, Lease->bFollower);
                }
                if (bEvaluating && Display->IsRegistered() && Display->GetSkeletalMeshAsset() == Meshes[Index].Get())
                {
                    // A failed evaluation can leave an intermediate Morph
                    // upload cached even though the visible pose was restored.
                    Display->MarkRenderStateDirty();
                }
            }
            for (int32 Index = 0; Index < BeforeSpace.Num(); ++Index)
            {
                if (AMtoULiveLinkActor* Actor = State->Objects[Index].Actor.Get())
                {
                    Actor->SetDisplayCharacterSpace(BeforeSpace[Index]);
                }
            }
        }
    };
    for (const FState::FObject& Object : State->Objects)
    {
        if (AMtoULiveLinkActor* Actor = Object.Actor.Get())
        {
            if (Actor->DisplayCharacterSpace != State->Space)
            {
                Actor->SetDisplayCharacterSpace(State->Space);
            }
        }
    }

    for (int32 Index = 0; Index < Targets.Num(); ++Index)
    {
        const FMtoUDisplayTarget& Target = Targets[Index];
        if (!StillCurrent() || !Displays[Index].IsValid() || !Meshes[Index].IsValid()
            || !IsReady(Target, State->World.Get()))
        {
            OutReason = TEXT("A display became unavailable before evaluation.");
            return EMtoUPoseApplyResult::Retry;
        }
        FDisplayLease* Lease = State->Leases.Find(Displays[Index]);
        if (!Lease)
        {
            Lease = &State->Leases.Add(Displays[Index], FDisplayLease(Target, FShownPose(*Target.Component)));
            Acquired.Add(Displays[Index]);
        }
        Lease->Install(*Target.Component);
        SetMorphs(*Target.Component, Prepared[Index].Morphs);
        if (UMtoUPoseAnimInstance* Instance = Lease->Driver.Get())
        {
            Instance->SetPose(Prepared[Index].Pose);
        }
    }

    bEvaluating = true;
    for (int32 Index = 0; Index < Targets.Num(); ++Index)
    {
        const FMtoUDisplayTarget& Target = Targets[Index];
        if (!StillCurrent() || !Displays[Index].IsValid() || !Meshes[Index].IsValid()
            || !IsReady(Target, State->World.Get()))
        {
            OutReason = TEXT("A display became unavailable during evaluation.");
            return EMtoUPoseApplyResult::Retry;
        }
        USkeletalMeshComponent& Display = *Target.Component;
        if (Target.LeaderIndex != INDEX_NONE)
        {
            Display.UpdateFollowerComponent();
        }
        else
        {
            Display.TickAnimation(0.0f, false);
            if (!Displays[Index].IsValid() || !Meshes[Index].IsValid() || !IsReady(Target, State->World.Get()))
            {
                return EMtoUPoseApplyResult::Retry;
            }
            bool bFinalized = false;
            const FDelegateHandle FinalizedHandle = Display.RegisterOnBoneTransformsFinalizedDelegate(
                FOnBoneTransformsFinalizedMultiCast::FDelegate::CreateLambda([&bFinalized]()
                {
                    bFinalized = true;
                }));
            ON_SCOPE_EXIT
            {
                if (USkeletalMeshComponent* Remaining = Displays[Index].Get())
                {
                    Remaining->UnregisterOnBoneTransformsFinalizedDelegate(FinalizedHandle);
                }
            };
            Display.RefreshBoneTransforms(nullptr);
            if (!bFinalized)
            {
                OutReason = TEXT("A display did not finish its synchronous bone update.");
                return EMtoUPoseApplyResult::Retry;
            }
        }
    }

    for (int32 Index = 0; Index < Targets.Num(); ++Index)
    {
        const FMtoUDisplayTarget& Target = Targets[Index];
        const FPreparedDisplay& Candidate = Prepared[Index];
        if (!StillCurrent() || !Displays[Index].IsValid() || !Meshes[Index].IsValid()
            || !IsReady(Target, State->World.Get()) || Target.Component->GetPredictedLODLevel() != Target.LOD
            || !State->Leases.FindChecked(Displays[Index]).Owns(*Target.Component)
            || !VerifyPose(Target, Candidate))
        {
            OutReason = TEXT("A display did not finalize the prepared bone transforms and Morph weights.");
            return EMtoUPoseApplyResult::Retry;
        }
        if (Candidate.Pose)
        {
            const UMtoUPoseAnimInstance* Instance = State->Leases.FindChecked(Displays[Index]).Driver.Get();
            if (!Instance || !Instance->Evaluated(*Candidate.Pose, GFrameCounter))
            {
                OutReason = TEXT("A display did not evaluate this group's compact pose.");
                return EMtoUPoseApplyResult::Retry;
            }
        }
        else
        {
            const FMtoUDisplayTarget& Leader = Targets[Target.LeaderIndex];
            const TArray<FTransform>& LeaderComponents = Leader.Component->GetComponentSpaceTransforms();
            const TArray<int32>& BoneMap = Target.Component->GetLeaderBoneMap();
            if (Target.Component->LeaderPoseComponent.Get() != Leader.Component
                || Candidate.FollowerBones.ContainsByPredicate([&](int32 Bone)
                {
                    return !BoneMap.IsValidIndex(Bone) || !LeaderComponents.IsValidIndex(BoneMap[Bone])
                        || !Target.Component->GetBoneTransform(Bone, FTransform::Identity)
                            .Equals(LeaderComponents[BoneMap[Bone]], UE_KINDA_SMALL_NUMBER);
                }))
            {
                OutReason = TEXT("The original garment did not finalize the leader bones.");
                return EMtoUPoseApplyResult::Retry;
            }
        }
    }

    for (int32 Index = 0; Index < Targets.Num(); ++Index)
    {
        FDisplayLease& Lease = State->Leases.FindChecked(Displays[Index]);
        Lease.HeldPose = Prepared[Index].Pose;
        USkeletalMeshComponent& Component = *Targets[Index].Component;
        const bool bMorphsChanged = !Lease.LastShown || !Lease.LastShown->MatchesRenderMorphs(Component);
        Lease.LastShown.Emplace(Component);
        QueueRenderUpdate(Component, bMorphsChanged);
    }
    State->LastApplied.Emplace(FMtoUAppliedDisplayGroup{Group, GFrameCounter});
    bCommitted = true;
    return EMtoUPoseApplyResult::Applied;
}

void FMtoUPoseDisplay::RepairHeldDisplays()
{
    if (State->Leases.IsEmpty())
    {
        return;
    }

    TArray<FMtoUDisplayTarget> Layout;
    if (!ReadTargets(Layout))
    {
        return;
    }
    TGuardValue<bool> Repairing(State->bApplying, true);
    ON_SCOPE_EXIT { FinishDeferredRelease(); };

    // Sequencer may restore its previous graph when a muted track is flushed.
    // Reinstall the held pose without consuming a sample or advancing its count.
    TSet<int32> Repaired;
    for (int32 Index = 0; Index < Layout.Num(); ++Index)
    {
        const FMtoUDisplayTarget& Target = Layout[Index];
        if (!IsReady(Target, State->World.Get()))
        {
            continue;
        }
        USkeletalMeshComponent& Component = *Target.Component;
        FDisplayLease* Lease = State->Leases.Find(Target.Component);
        if (!Lease || !Lease->LastShown.IsSet()
            || (Lease->Owns(Component) && !Repaired.Contains(Target.LeaderIndex)))
        {
            continue;
        }
        Component.HandleExistingParallelEvaluationTask(true, true);
        if (State->bEndRequested || State->bReturnWritersRequested)
        {
            return;
        }
        if (IsReady(Target, State->World.Get()))
        {
            Lease->Install(Component);
            Lease->LastShown->Restore(Component, Lease->bFollower);
            Repaired.Add(Index);
        }
    }
}

bool FMtoUPoseDisplay::QueueRealtime(FMtoUDisplayGroup Group, FMtoUPrepareDisplayPose Prepare,
    FMtoUDisplayCompletion Complete)
{
    check(IsInGameThread());
    if (!State->Matches(Group) || !Prepare || Group.Generation <= State->LatestRealtime)
    {
        return false;
    }
    State->LatestRealtime = Group.Generation;
    State->Pending = MakeUnique<FState::FPending>(
        FState::FPending{MoveTemp(Group), MoveTemp(Prepare), MoveTemp(Complete)});
    return true;
}

void FMtoUPoseDisplay::ClearRealtime()
{
    check(IsInGameThread());
    ++State->RealtimeFence;
    State->Pending.Reset();
}

const FMtoUAppliedDisplayGroup* FMtoUPoseDisplay::GetLastApplied() const
{
    check(IsInGameThread());
    return State->LastApplied.GetPtrOrNull();
}

UWorld* FMtoUPoseDisplay::GetTickableGameObjectWorld() const
{
    return State->World.Get();
}

bool FMtoUPoseDisplay::IsTickable() const
{
    return State->World.IsValid();
}

TStatId FMtoUPoseDisplay::GetStatId() const
{
    RETURN_QUICK_DECLARE_CYCLE_STAT(FMtoUPoseDisplay, STATGROUP_Tickables);
}

void FMtoUPoseDisplay::Tick(float DeltaTime)
{
    check(IsInGameThread());
    if (!State->World.IsValid() || State->LastWorldTick == GFrameCounter)
    {
        return;
    }
    State->LastWorldTick = GFrameCounter;
    TGuardValue<bool> WorldTick(State->bInWorldTick, true);
    if (State->WorldTick)
    {
        State->WorldTick();
    }

    ON_SCOPE_EXIT { RepairHeldDisplays(); };
    if (TUniquePtr<FState::FPending> Pending = MoveTemp(State->Pending))
    {
        const uint64 Fence = State->RealtimeFence;
        FString Reason;
        const EMtoUPoseApplyResult Result = TryApply(Pending->Group, Pending->Prepare, Reason);
        if (State->RealtimeFence == Fence)
        {
            if (Result == EMtoUPoseApplyResult::Retry && !State->Pending)
            {
                State->Pending = MoveTemp(Pending);
            }
            else if (Result != EMtoUPoseApplyResult::Retry && Pending->Complete)
            {
                Pending->Complete(Pending->Group, Result, Reason);
            }
        }
    }
}
