// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "Camera/CameraShakeBase.h"
#include "LevelSequence.h"
#include "LevelSequenceDirector.h"
#include "MovieSceneDynamicBinding.h"
#include "MtoUShotExportTestShake.generated.h"

UCLASS(NotBlueprintable, HideDropdown)
class UMtoUShotExportTestShakePattern : public UCameraShakePattern
{
    GENERATED_BODY()

    void GetShakePatternInfoImpl(FCameraShakeInfo& OutInfo) const override;
    void ScrubShakePatternImpl(const FCameraShakePatternScrubParams& Params,
        FCameraShakePatternUpdateResult& OutResult) override;
    bool IsFinishedImpl() const override { return false; }
};

UCLASS(NotBlueprintable, HideDropdown)
class UMtoUShotExportTestShake : public UCameraShakeBase
{
    GENERATED_BODY()

public:
    explicit UMtoUShotExportTestShake(const FObjectInitializer& ObjectInitializer);
};

UCLASS()
class UMtoUShotExportTestDirector : public ULevelSequenceDirector
{
    GENERATED_BODY()

public:
    UFUNCTION(CallInEditor)
    FMovieSceneDynamicBindingResolveResult FindTaggedCamera() const;
};

UCLASS()
class UMtoUShotExportTestSequence : public ULevelSequence
{
    GENERATED_BODY()

public:
    explicit UMtoUShotExportTestSequence(const FObjectInitializer& ObjectInitializer);
};
