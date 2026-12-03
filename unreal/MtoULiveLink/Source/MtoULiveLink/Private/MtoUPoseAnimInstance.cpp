// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUPoseAnimInstance.h"

#include "Animation/AnimInstanceProxy.h"
#include "CoreGlobals.h"

namespace
{
class FMtoUPoseAnimProxy final : public FAnimInstanceProxy
{
public:
    explicit FMtoUPoseAnimProxy(UAnimInstance* Instance) : FAnimInstanceProxy(Instance) {}

    bool Evaluate(FPoseContext& Output) override
    {
        check(IsInGameThread());
        Output.ResetToRefPose();
        if (!Pose)
        {
            return true;
        }

        const TArray<FBoneIndexType>& OutputBones = Output.Pose.GetBoneContainer().GetBoneIndicesArray();
        if (OutputBones == Pose->MeshBones)
        {
            for (const FCompactPoseBoneIndex Bone : Output.Pose.ForEachBoneIndex())
            {
                Output.Pose[Bone] = Pose->Locals[Bone.GetInt()];
            }
            LastEvaluation = GFrameCounter;
        }
        else
        {
            // An editor refresh can ask for a new compact layout before the
            // next group. Keep the held pose on bones that both layouts contain.
            int32 HeldIndex = 0;
            for (const FCompactPoseBoneIndex Bone : Output.Pose.ForEachBoneIndex())
            {
                const FBoneIndexType MeshBone = OutputBones[Bone.GetInt()];
                while (Pose->MeshBones.IsValidIndex(HeldIndex) && Pose->MeshBones[HeldIndex] < MeshBone)
                {
                    ++HeldIndex;
                }
                if (Pose->MeshBones.IsValidIndex(HeldIndex) && Pose->MeshBones[HeldIndex] == MeshBone)
                {
                    Output.Pose[Bone] = Pose->Locals[HeldIndex];
                }
            }
            LastEvaluation.Reset();
        }

        for (const TPair<FName, float>& Morph : Pose->Morphs)
        {
            Output.Curve.Set(Morph.Key, Morph.Value);
            Output.Curve.SetFlags(Morph.Key, UE::Anim::ECurveElementFlags::MorphTarget);
        }
        return true;
    }

    TSharedPtr<const FMtoUDisplayBonePose> Pose;
    TOptional<uint64> LastEvaluation;
};
}

void UMtoUPoseAnimInstance::SetPose(TSharedPtr<const FMtoUDisplayBonePose> Pose)
{
    FMtoUPoseAnimProxy& Proxy = GetProxyOnGameThread<FMtoUPoseAnimProxy>();
    Proxy.Pose = MoveTemp(Pose);
    Proxy.LastEvaluation.Reset();
}

bool UMtoUPoseAnimInstance::Evaluated(const FMtoUDisplayBonePose& Pose, uint64 EngineFrame) const
{
    const FMtoUPoseAnimProxy& Proxy = GetProxyOnGameThread<FMtoUPoseAnimProxy>();
    return Proxy.Pose.Get() == &Pose && Proxy.LastEvaluation == EngineFrame;
}

FAnimInstanceProxy* UMtoUPoseAnimInstance::CreateAnimInstanceProxy()
{
    return new FMtoUPoseAnimProxy(this);
}

void UMtoUPoseAnimInstance::DestroyAnimInstanceProxy(FAnimInstanceProxy* Proxy)
{
    delete static_cast<FMtoUPoseAnimProxy*>(Proxy);
}
