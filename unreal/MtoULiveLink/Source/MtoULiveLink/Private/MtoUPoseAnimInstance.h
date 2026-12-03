// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "Animation/AnimInstance.h"
#include "MtoUPoseAnimInstance.generated.h"

struct FMtoUDisplayBonePose
{
    TArray<FBoneIndexType> MeshBones;
    TArray<FTransform> Locals;
    TMap<FName, float> Morphs;
};

UCLASS(Transient)
class UMtoUPoseAnimInstance final : public UAnimInstance
{
    GENERATED_BODY()

public:
    void SetPose(TSharedPtr<const FMtoUDisplayBonePose> Pose);
    bool Evaluated(const FMtoUDisplayBonePose& Pose, uint64 EngineFrame) const;
    virtual bool CanRunParallelWork() const override { return false; }

protected:
    virtual FAnimInstanceProxy* CreateAnimInstanceProxy() override;
    virtual void DestroyAnimInstanceProxy(FAnimInstanceProxy* Proxy) override;
};
