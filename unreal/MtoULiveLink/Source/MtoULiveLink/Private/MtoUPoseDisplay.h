// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "MtoUCharacterSpace.h"
#include "Tickable.h"

class AMtoULiveLinkActor;
class USkeletalMesh;
class USkeletalMeshComponent;

struct FMtoUDisplayRow
{
    FString ObjectId;
    int32 SnapshotRevision = 0;

    bool operator==(const FMtoUDisplayRow&) const = default;
};

struct FMtoUDisplayObject
{
    TWeakObjectPtr<AMtoULiveLinkActor> Actor;
    FMtoUDisplayRow Row;
};

struct FMtoUDisplayGroup
{
    uint64 Session = 0;
    uint64 Epoch = 0;
    uint64 Generation = 0;
    double SampleTime = 0;
    double SceneFps = 0;
    TArray<FMtoUDisplayRow> Rows;
};

struct FMtoUAppliedDisplayGroup
{
    FMtoUDisplayGroup Group;
    uint64 EngineFrame = 0;
};

struct FMtoUDisplayTarget
{
    int32 ObjectIndex = INDEX_NONE;
    USkeletalMeshComponent* Component = nullptr;
    USkeletalMesh* Mesh = nullptr;
    int32 LOD = INDEX_NONE;
    // Compact pose order, using mesh-pose bone indices.
    TArray<FBoneIndexType> MeshBones;
    // The Model Driver follows this target's bones and only takes Morph input.
    int32 LeaderIndex = INDEX_NONE;
};

struct FMtoUDisplayPose
{
    TArray<FTransform> Locals;
    TMap<FName, float> Morphs;
};

enum class EMtoUPoseApplyResult : uint8
{
    Applied,
    Retry,
    Stale,
    Rejected,
};

// Preparation returns Applied after filling one output per target in target order.
// Retry means a transient mapping or asset readiness issue, with no scene changes.
// A follower supplies Morphs only. The display ignores names absent from its mesh.
using FMtoUPrepareDisplayPose = TUniqueFunction<EMtoUPoseApplyResult(
    TConstArrayView<FMtoUDisplayTarget>, TArray<FMtoUDisplayPose>&, FString&)>;
using FMtoUPrepareDisplayPoseRef = TFunctionRef<EMtoUPoseApplyResult(
    TConstArrayView<FMtoUDisplayTarget>, TArray<FMtoUDisplayPose>&, FString&)>;
using FMtoUDisplayCompletion = TUniqueFunction<void(
    const FMtoUDisplayGroup&, EMtoUPoseApplyResult, const FString&)>;

/** The editor-world owner of a negotiated set's on-screen pose. All methods use the game thread. */
class FMtoUPoseDisplay final : public FTickableGameObject
{
public:
    FMtoUPoseDisplay();
    virtual ~FMtoUPoseDisplay() override;

    // The caller first selects Driver or Generated Preview on every Actor.
    bool Begin(UWorld& World, uint64 Session, uint64 Epoch, EMtoUCharacterSpace Space,
        TConstArrayView<FMtoUDisplayObject> Objects);
    // Fence all outstanding groups. Release removed objects and keep the last whole pose on survivors.
    bool SetEpoch(uint64 Epoch, TConstArrayView<FMtoUDisplayObject> Objects);
    // Return the components to their native writers while keeping this session's negotiated displays.
    void ReturnWriters();
    void End();

    // Session work that needs to apply cache or linkage poses runs here, before the realtime attempt.
    void SetWorldTick(TFunction<void()> InTick);
    EMtoUPoseApplyResult TryApply(const FMtoUDisplayGroup& Group, FMtoUPrepareDisplayPoseRef Prepare,
        FString& OutReason);
    // Keeps only the latest group. A Retry retains this group without calling Complete.
    bool QueueRealtime(FMtoUDisplayGroup Group, FMtoUPrepareDisplayPose Prepare,
        FMtoUDisplayCompletion Complete = {});
    void ClearRealtime();
    // Sum over the negotiated displays and all LODs they can use during replay.
    TOptional<int64> GetCacheMemoryBytes(TConstArrayView<FName> AcceptedMorphs) const;
    static int64 CacheTargetMemoryBytes(int32 Bones, int32 MeshMorphs, int32 AcceptedMorphs,
        int32 LODs, int32 LinkedGraphs, int32 SavedMorphOverrides, bool bFollower);
    // The complete group displayed in this epoch. The pointer lasts until the next modifying call.
    const FMtoUAppliedDisplayGroup* GetLastApplied() const;

    virtual UWorld* GetTickableGameObjectWorld() const override;
    virtual bool IsTickable() const override;
    virtual bool IsTickableInEditor() const override { return true; }
    virtual TStatId GetStatId() const override;
    virtual void Tick(float DeltaTime) override;

private:
    friend class AMtoULiveLinkActor;
    struct FState;
    TUniquePtr<FState> State;

    static bool DescribeActor(AMtoULiveLinkActor& Actor, int32 ObjectIndex,
        TArray<FMtoUDisplayTarget>& OutTargets);
    bool ReadTargets(TArray<FMtoUDisplayTarget>& OutTargets) const;
    bool CollectTargets(TArray<FMtoUDisplayTarget>& OutTargets) const;
    void FinishDeferredRelease();
    void RepairHeldDisplays();
    bool OwnsPrimaryWriter(const AMtoULiveLinkActor& Actor) const;
    void ReleaseActor(AMtoULiveLinkActor& Actor);

};
