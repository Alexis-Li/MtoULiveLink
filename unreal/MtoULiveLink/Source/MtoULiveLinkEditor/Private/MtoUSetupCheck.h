// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "MtoULiveLinkActorDetails.h"
#include "MtoUPanelState.h"

enum class EMtoUSetupCheckStatus : uint8
{
    Ready,
    InProgress,
    Warning,
    Missing,
};

struct FMtoUSetupCheckItem
{
    FName Id;
    FText Title;
    EMtoUSetupCheckStatus Status = EMtoUSetupCheckStatus::Missing;
    FText StatusText;
    FText NextStep;
};

struct FMtoUSetupCheckResult
{
    TArray<FMtoUSetupCheckItem> Items;
    bool bAllReady = false;
};

struct FMtoULevelBindingEntry
{
    TWeakObjectPtr<AMtoULiveLinkActor> Actor;
    FString ActorLabel;
    FString ActorPath;
    FString BindingName;
    FString PrimaryMeshName;
    bool bHasValidBinding = false;
    bool bHasIncompatibleParts = false;
    FString PairedRole;
    bool bInActiveSession = false;
    FMtoULiveLinkActorDetails::FStatusView StatusView;
};

struct FMtoUSetupCheckInput
{
    bool bLiveLinkPluginEnabled = false;
    bool bLiveLinkClientAvailable = false;
    FMtoUPanelSessionView Session;
    TArray<FMtoULevelBindingEntry> BindingActors;
    FString PairedPrimaryPath;
    FString PairedSecondaryPath;
    bool bPrimaryPaired = false;
    bool bSecondaryPaired = false;
};

FMtoUSetupCheckResult MtoUEvaluateSetupChecks(const FMtoUSetupCheckInput& Input);
TArray<FMtoULevelBindingEntry> MtoUCollectLevelBindingActors(UWorld* World);
FMtoUSetupCheckInput MtoUCollectSetupCheckInput(UWorld* World);
UWorld* MtoUGetPanelEditorWorld();
void MtoUSelectBindingActor(AMtoULiveLinkActor* Actor);
void MtoUFocusBindingActor(AMtoULiveLinkActor* Actor);

