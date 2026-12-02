// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "UObject/Object.h"
#include "MtoUShotEvaluationContext.generated.h"

/**
 * Movie Scene uses GetWorld for spawning and viewport updates. A Level
 * Sequence Director resolves its world from its outer level, so binding
 * scripts still find the actors in the original level.
 */
UCLASS(Transient)
class UMtoUShotEvaluationContext : public UObject
{
    GENERATED_BODY()

public:
    UWorld* GetWorld() const override;

    UPROPERTY(Transient)
    TObjectPtr<UWorld> PreviewWorld;
};
