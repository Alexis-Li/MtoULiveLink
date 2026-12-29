// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"

class AMtoULiveLinkActor;

enum class EMtoUTimeAuthority : uint8
{
    Maya,
    Cache,
};

/** Following never transfers Maya's clock to Unreal. */
struct MTOULIVELINK_API FMtoUTimeControlView
{
    bool bConnected = false;
    EMtoUTimeAuthority Authority = EMtoUTimeAuthority::Maya;
    bool bFollowing = false;
    bool bSequenceSupported = false;
    bool bCanSwitchFromCache = false;
    bool bWaitingForCheck = false;
    bool bExitPermitted = false;
    bool bSwitchCancelled = false;
    /** An editor request is waiting for Maya to reserve time control. */
    bool bTransitioning = false;
    int32 ModeRevision = 0;
    FString Error;
    FString ErrorCode;
};

/** Camera already imported in Maya. Empty path means no camera. */
struct MTOULIVELINK_API FMtoUCameraReference
{
    FString SequencePath;
    int32 Width = 0;
    int32 Height = 0;
    FString ShotsDigest;
};

struct MTOULIVELINK_API FMtoUSequenceScene
{
    /** Editor identity of the world, root instance and replacement choices. */
    uint64 SelectionId = 0;
    FString Level;
    TArray<FString> Sublevels;
    FString SequenceName;
    FString SequencePath;
    FString Target;
    FString ShotsDigest;
    FIntPoint DigestSize = FIntPoint::ZeroValue;

    bool operator==(const FMtoUSequenceScene&) const = default;
};

/** All calls run on the game thread. A failed Begin leaves no resources held. */
struct MTOULIVELINK_API FMtoUSequenceHooks
{
    TFunction<bool(double SceneFps, FString& OutError, FString& OutCode)> Preflight;
    TFunction<bool(double SceneFps, FString& OutError, FString& OutCode)> Begin;
    TFunction<void()> End;
    /** Called after all characters have been displayed, in that same update. */
    TFunction<bool(double Frame, double SceneFps, FString& OutError, FString& OutCode)> FollowFrame;
    TFunction<FMtoUSequenceScene(const FMtoUCameraReference& Reference)> Scene;
    TFunction<bool(const FMtoUCameraReference& Reference, const FString& SequencePath,
        FString& OutManifest, FString& OutError, FString& OutCode)> ExportCamera;
};

/** Refresh cancellation consequences on the same game-thread turn as the decision. */
MTOULIVELINK_API FSimpleMulticastDelegate& MtoUOnCacheSwitchChanged();
/** Register editor callbacks. An empty struct releases and detaches them. */
MTOULIVELINK_API void MtoUSetSequenceHooks(const FMtoUSequenceHooks& Hooks);
MTOULIVELINK_API FMtoUTimeControlView MtoUGetTimeControlView();
MTOULIVELINK_API bool MtoURequestSequenceFollow(bool bEnabled, FString& OutError, FString& OutCode, bool bExitCache = false);
/** The editor interrupted following, e.g. because a user scrubbed Sequencer. */
MTOULIVELINK_API void MtoUStopSequenceFollow(const FString& Error, const FString& Code);

/** Pair the actor's Binding with one Maya object id. */
MTOULIVELINK_API bool MtoUPairTarget(
    const AMtoULiveLinkActor& Actor, const FString& ObjectId, FString& OutError);
MTOULIVELINK_API bool MtoUPairTarget(
    const AMtoULiveLinkActor& Actor, const FString& ObjectId, FString& OutError, FString& OutErrorCode);

/** Drop the actor's pairing. Changing a negotiated pairing ends that session. */
MTOULIVELINK_API void MtoUClearTarget(const AMtoULiveLinkActor& Actor);

/** The object id the actor is paired as (`character` or `secondary`), or empty. */
MTOULIVELINK_API FString MtoUGetPairedObject(const AMtoULiveLinkActor& Actor);

/** The placed actor paired with one object id, or nullptr. */
MTOULIVELINK_API AMtoULiveLinkActor* MtoUFindPairedActor(const FString& ObjectId);

/**
 * Remove the second object from the running set: its displays
 * are restored and Maya continues with the primary character only.
 */
MTOULIVELINK_API bool MtoURequestRemoveSecondaryObject(FString& OutError);
MTOULIVELINK_API bool MtoURequestRemoveSecondaryObject(FString& OutError, FString& OutErrorCode);
