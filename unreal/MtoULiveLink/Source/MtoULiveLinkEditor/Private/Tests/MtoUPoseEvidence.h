// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "MtoUGuiAcceptance.h"
#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkBinding.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Animation/MorphTarget.h"
#include "Rendering/SkeletalMeshRenderData.h"

namespace MtoUPoseEvidence
{
inline bool IsEnabled(const FJsonObject& Fixture)
{
    return Fixture.HasTypedField<EJson::Boolean>(TEXT("pose_evidence"))
        && Fixture.GetBoolField(TEXT("pose_evidence"));
}

inline TArray<TSharedPtr<FJsonValue>> Transform(const FTransform& Value)
{
    const FVector P = Value.GetLocation();
    const FQuat Q = Value.GetRotation();
    const FVector S = Value.GetScale3D();
    TArray<TSharedPtr<FJsonValue>> Values;
    for (const double Axis : {P.X, P.Y, P.Z, Q.X, Q.Y, Q.Z, Q.W, S.X, S.Y, S.Z})
    {
        Values.Add(MakeShared<FJsonValueNumber>(Axis));
    }
    return Values;
}

// The index overload queries the effective pose, including leader bone maps
// used by Model's Driver. A mesh may contain bones the current LOD never uses.
inline TSharedRef<FJsonObject> Component(USkeletalMeshComponent& Display)
{
    USkeletalMesh& Mesh = *Display.GetSkeletalMeshAsset();
    const FReferenceSkeleton& Skeleton = Mesh.GetRefSkeleton();
    const int32 Lod = Display.GetPredictedLODLevel();
    auto Row = MakeShared<FJsonObject>();
    Row->SetStringField(TEXT("name"), Display.GetName());
    Row->SetStringField(TEXT("mesh"), Mesh.GetPathName());
    Row->SetStringField(TEXT("pose_source"), Display.GetBaseComponent()->GetName());
    Row->SetNumberField(TEXT("lod"), Lod);
    Row->SetNumberField(TEXT("forced_lod"), Display.GetForcedLOD());
    Row->SetBoolField(TEXT("registered"), Display.IsRegistered());
    Row->SetBoolField(TEXT("visible"), Display.IsVisible());
    Row->SetBoolField(TEXT("hidden_in_game"), Display.bHiddenInGame);
    Row->SetNumberField(TEXT("pose_transform_count"), Display.GetBaseComponent()->GetNumComponentSpaceTransforms());
    Row->SetArrayField(TEXT("world"), Transform(Display.GetComponentTransform()));

    TArray<TSharedPtr<FJsonValue>> Bones;
    Bones.Reserve(Skeleton.GetNum());
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        auto Bone = MakeShared<FJsonObject>();
        Bone->SetStringField(TEXT("name"), Skeleton.GetBoneName(Index).ToString());
        Bone->SetNumberField(TEXT("parent"), Skeleton.GetParentIndex(Index));
        Bone->SetArrayField(TEXT("component"), Transform(Display.GetBoneTransform(Index, FTransform::Identity)));
        Bone->SetArrayField(TEXT("world"), Transform(Display.GetBoneTransform(Index)));
        Bones.Add(MakeShared<FJsonValueObject>(Bone));
    }
    Row->SetArrayField(TEXT("bones"), Bones);

    TArray<TSharedPtr<FJsonValue>> Lods;
    if (const FSkeletalMeshRenderData* Data = Mesh.GetResourceForRendering())
    {
        for (int32 Index = 0; Index < Data->LODRenderData.Num(); ++Index)
        {
            const FSkeletalMeshLODRenderData& RenderLod = Data->LODRenderData[Index];
            auto LodRow = MakeShared<FJsonObject>();
            TArray<TSharedPtr<FJsonValue>> Used, Required, Sections;
            for (const FBoneIndexType Bone : RenderLod.ActiveBoneIndices)
            {
                Used.Add(MakeShared<FJsonValueNumber>(Bone));
            }
            for (const FBoneIndexType Bone : RenderLod.RequiredBones)
            {
                Required.Add(MakeShared<FJsonValueNumber>(Bone));
            }
            for (const FSkelMeshRenderSection& Section : RenderLod.RenderSections)
            {
                auto SectionRow = MakeShared<FJsonObject>();
                SectionRow->SetNumberField(TEXT("material"), Section.MaterialIndex);
                if (Mesh.GetMaterials().IsValidIndex(Section.MaterialIndex))
                {
                    SectionRow->SetStringField(TEXT("material_slot"),
                        Mesh.GetMaterials()[Section.MaterialIndex].ImportedMaterialSlotName.ToString());
                }
                SectionRow->SetBoolField(TEXT("shown"), Display.IsMaterialSectionShown(Section.MaterialIndex, Index));
                SectionRow->SetBoolField(TEXT("disabled"), Section.bDisabled);
                Sections.Add(MakeShared<FJsonValueObject>(SectionRow));
            }
            LodRow->SetArrayField(TEXT("active_bones"), Used);
            LodRow->SetArrayField(TEXT("required_bones"), Required);
            LodRow->SetArrayField(TEXT("sections"), Sections);
            Lods.Add(MakeShared<FJsonValueObject>(LodRow));
        }
    }
    Row->SetArrayField(TEXT("render_lods"), Lods);

    auto Morphs = MakeShared<FJsonObject>();
    for (const UMorphTarget* Morph : Mesh.GetMorphTargets())
    {
        const int32* WeightIndex = Display.ActiveMorphTargets.Find(Morph);
        const bool bActive = WeightIndex && Display.MorphTargetWeights.IsValidIndex(*WeightIndex);
        Morphs->SetNumberField(Morph->GetName(), bActive ? Display.MorphTargetWeights[*WeightIndex] : 0.0);
    }
    Row->SetObjectField(TEXT("morphs"), Morphs);
    return Row;
}

inline TSharedRef<FJsonObject> Actor(AMtoULiveLinkActor& Owner)
{
    auto Row = MakeShared<FJsonObject>();
    Row->SetArrayField(TEXT("actor_world"), Transform(Owner.GetActorTransform()));
    Row->SetStringField(TEXT("space"), UEnum::GetValueAsString(Owner.GetDisplayedCharacterSpace()));
    Row->SetStringField(TEXT("display_target"), UEnum::GetValueAsString(Owner.GetDisplayTarget()));
    const auto* Binding = Owner.GetBinding();
    if (Binding)
    {
        if (Binding->GetOutermost() != GetTransientPackage())
        {
            Row->SetStringField(TEXT("binding"), Binding->GetPathName());
        }
        if (Binding->SkeletalMesh)
        {
            Row->SetStringField(TEXT("driver_mesh"), Binding->SkeletalMesh->GetPathName());
        }
    }
    TArray<TSharedPtr<FJsonValue>> Components;
    auto Add = [&Components](USkeletalMeshComponent* Display, const TCHAR* Role)
    {
        if (Display && Display->GetSkeletalMeshAsset())
        {
            auto Sample = Component(*Display);
            Sample->SetStringField(TEXT("role"), Role);
            Components.Add(MakeShared<FJsonValueObject>(Sample));
        }
    };
    Add(Owner.GetSkeletalMeshComponent(), TEXT("primary"));
    for (const auto& Part : Owner.GetCharacterPartComponents())
    {
        if (Part && Part->GetSkeletalMeshAsset())
        {
            auto Sample = Component(*Part);
            Sample->SetStringField(TEXT("role"), TEXT("part"));
            Sample->SetStringField(TEXT("part_id"), Part->PartId.ToString());
            if (Binding)
            {
                const int32 Index = Binding->AdditionalParts.IndexOfByPredicate(
                    [&Part](const FMtoUCharacterPart& Entry) { return Entry.PartId == Part->PartId; });
                Sample->SetNumberField(TEXT("part_index"), Index);
            }
            Components.Add(MakeShared<FJsonValueObject>(Sample));
        }
    }
    Add(Owner.GetModelFollowerComponent(), TEXT("model_driver"));
    Row->SetArrayField(TEXT("components"), Components);
    return Row;
}
}
