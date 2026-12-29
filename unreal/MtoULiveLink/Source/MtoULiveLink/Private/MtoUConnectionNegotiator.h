// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "Misc/Optional.h"

struct FMtoUDescriptionBone
{
    FName Name;
    int32 ParentIndex = INDEX_NONE;
};

struct FMtoUCharacterDescription
{
    TArray<FMtoUDescriptionBone> Bones;
    TArray<FName> CurveNames;
};

/** Required bones of the enabled meshes. Unused Maya branches are allowed. */
struct FMtoUTargetDescription
{
    TArray<FMtoUDescriptionBone> Bones;
    TArray<FName> MorphTargetNames;
    TArray<FString> BoneOwners;
};

/**
 * Root cause of the first blocking bone-mapping failure. It is rendered before
 * the detailed lists so the broken branch, its parent, and its impact are
 * visible without reading the descendant lists.
 */
struct FMtoUNegotiationFailure
{
    /** Complete published Maya path of the bone that could not be mapped. */
    FString MayaPath;
    /** Mapped Unreal parent the bone had to match, or `<root>` for a root bone. */
    FString ExpectedParent;
    /** Why this source could not be assigned uniquely. */
    FString Reason;
    /** Maya descendants that stay unpublished while this bone is unmapped. */
    int32 BlockedDescendants = 0;
    /** Unreal bones below an unmatched ancestor that were never examined. */
    int32 UnreachedUnreal = 0;
    /** Diagnostics only: import-rename shaped Unreal names considered for this
        bone, each with the reason the strict rules did not apply it. */
    TArray<FString> RenameHints;
};

struct FMtoUNegotiationOutcome
{
    bool bUsable = false;
    /** Target bone each published Maya bone maps to, by complete Maya snapshot index. */
    TArray<int32> TargetBoneIndices;
    TArray<FString> BoneNameMappings;
    TArray<int32> AcceptedCurveIndices;
    TArray<FName> AcceptedCurveNames;
    TArray<FName> MayaOnlyMorphNames;
    TArray<FName> UnrealOnlyMorphNames;
    FString FailureCategory;
    TArray<FString> ExtraBones;
    /** Unreal bones below an unmatched ancestor: never examined, so they are
        not confirmed extra bones. */
    TArray<FString> UnreachedUnrealBones;
    TArray<FString> ParentMismatches;
    TArray<FString> MappingAmbiguities;
    TArray<FString> DescendantsBlockedByParent;
    /** Root cause of the first blocking mapping failure. */
    TOptional<FMtoUNegotiationFailure> FirstFailure;

    FString TechnicalDetails() const;
};

class FMtoUConnectionNegotiator
{
public:
    static FMtoUNegotiationOutcome Negotiate(
        const FMtoUCharacterDescription& Character,
        const FMtoUTargetDescription& Target);
};
