// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "MtoULiveLinkProtocol.h"

class AMtoULiveLinkActor;

/**
 * True when two targets share one placement (the common anchor of a set);
 * false names how far the second stands from the primary.
 */
MTOULIVELINK_API bool MtoUSharesAnchor(
    const FTransform& Primary, const FTransform& Other, FString& OutDifference);

/** A transient association survives listener and connection restarts. */
struct FMtoUPairing
{
    TWeakObjectPtr<AMtoULiveLinkActor> Actor;
    FString ObjectId;
    FString BindingPath;
    FString Generation;
};

const FMtoUPairing* MtoUFindPairing(const FString& ObjectId);
TArray<FMtoUHelloTarget> MtoUPairedTargets();
