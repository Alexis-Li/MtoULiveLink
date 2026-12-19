// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUPairing.h"

#include "Engine/World.h"
#include "MtoULiveLinkSource.h"
#include "MtoUSequenceFollow.h"

namespace
{
/** One placed Editor-world Binding actor is the only pairable target. */
bool IsEligiblePairingActor(const AMtoULiveLinkActor& Actor)
{
    if (Actor.HasAnyFlags(RF_ClassDefaultObject) || !IsValid(&Actor))
    {
        return false;
    }
    const UWorld* World = Actor.GetWorld();
    return World && World->WorldType == EWorldType::Editor;
}

bool IsSetObjectId(const FString& ObjectId)
{
    return ObjectId == FMtoUObjectIds::Character || ObjectId == FMtoUObjectIds::Secondary;
}
}

// The common anchor of a set is one placement: a translation within 0.01 cm
// and a rotation within 0.01 degrees of the primary target's.
constexpr double MtoUAnchorTranslationToleranceCm = 0.01;
constexpr double MtoUAnchorRotationToleranceDeg = 0.01;

bool MtoUSharesAnchor(const FTransform& Primary, const FTransform& Other, FString& OutDifference)
{
    const double Distance = FVector::Distance(Primary.GetLocation(), Other.GetLocation());
    const double Angle = FMath::RadiansToDegrees(
        Primary.GetRotation().AngularDistance(Other.GetRotation()));
    const bool bScale = Primary.GetScale3D().Equals(Other.GetScale3D(), 1.0e-4);
    if (Distance <= MtoUAnchorTranslationToleranceCm
        && Angle <= MtoUAnchorRotationToleranceDeg && bScale)
    {
        return true;
    }
    OutDifference = FString::Printf(
        TEXT("%.3f cm and %.3f degrees from the primary target%s"),
        Distance, Angle, bScale ? TEXT("") : TEXT(", at another scale"));
    return false;
}

// One listener serves the Editor session, so the pairing registry is
// process-wide: the user's pairing of a Binding actor with one Maya object id
// survives a source restart (module reload, automation host).
static TArray<FMtoUPairing> GMtoUPairings;
static int32 GMtoUPairingGeneration = 0;

static bool AssignMtoUPairing(
    const AMtoULiveLinkActor& Actor,
    const FString& ObjectId,
    FString& OutError,
    FString& OutErrorCode)
{
    OutError.Reset();
    OutErrorCode.Reset();
    if (ObjectId.IsEmpty() || !IsSetObjectId(ObjectId))
    {
        OutError = FString::Printf(
            TEXT("A pairing names the primary '%s' or the second object '%s'."),
            FMtoUObjectIds::Character, FMtoUObjectIds::Secondary);
        OutErrorCode = TEXT("INVALID_OBJECT_ID");
        return false;
    }
    if (!IsEligiblePairingActor(Actor))
    {
        OutError = TEXT("Pair a placed Editor-world MtoU_LiveLink binding actor; PIE is not supported.");
        OutErrorCode = TEXT("PAIRING_REFUSED");
        return false;
    }

    // Drop pairings whose actor no longer resolves, so a destroyed target can
    // never block a new pairing of the same object id.
    GMtoUPairings.RemoveAll([](const FMtoUPairing& Pairing)
    {
        return !Pairing.Actor.IsValid() || !IsEligiblePairingActor(*Pairing.Actor);
    });

    for (const FMtoUPairing& Existing : GMtoUPairings)
    {
        if (Existing.ObjectId == ObjectId && Existing.Actor.Get() != &Actor)
        {
            OutError = FString::Printf(
                TEXT("Maya object '%s' is already paired with %s; one target cannot serve two objects."),
                *ObjectId,
                *Existing.BindingPath);
            OutErrorCode = TEXT("TARGET_ALREADY_PAIRED");
            return false;
        }
    }

    ++GMtoUPairingGeneration;
    FMtoUPairing* Existing = nullptr;
    for (FMtoUPairing& Pairing : GMtoUPairings)
    {
        if (Pairing.Actor.Get() == &Actor)
        {
            Existing = &Pairing;
            break;
        }
    }
    if (!Existing)
    {
        Existing = &GMtoUPairings.AddDefaulted_GetRef();
        Existing->Actor = const_cast<AMtoULiveLinkActor*>(&Actor);
    }
    Existing->ObjectId = ObjectId;
    Existing->BindingPath = Actor.GetPathName();
    Existing->Generation = FString::FromInt(GMtoUPairingGeneration);
    return true;
}

static void ClearMtoUPairing(const AMtoULiveLinkActor& Actor)
{
    GMtoUPairings.RemoveAll([&Actor](const FMtoUPairing& Pairing)
    {
        return Pairing.Actor.Get() == &Actor;
    });
}

const FMtoUPairing* MtoUFindPairing(const FString& ObjectId)
{
    for (const FMtoUPairing& Pairing : GMtoUPairings)
    {
        if (Pairing.ObjectId == ObjectId && Pairing.Actor.IsValid())
        {
            return &Pairing;
        }
    }
    return nullptr;
}

TArray<FMtoUHelloTarget> MtoUPairedTargets()
{
    GMtoUPairings.RemoveAll([](const FMtoUPairing& Pairing)
    {
        return !Pairing.Actor.IsValid() || !IsEligiblePairingActor(*Pairing.Actor);
    });

    // Every explicitly paired target, primary first; the list stays empty
    // until the user pairs one.
    TArray<FMtoUHelloTarget> Targets;
    for (const TCHAR* ObjectId : {FMtoUObjectIds::Character, FMtoUObjectIds::Secondary})
    {
        if (const FMtoUPairing* Pairing = MtoUFindPairing(ObjectId))
        {
            FMtoUHelloTarget& Target = Targets.AddDefaulted_GetRef();
            Target.ObjectId = Pairing->ObjectId;
            Target.Kind = TEXT("binding_actor");
            Target.BindingPath = Pairing->BindingPath;
            Target.Generation = Pairing->Generation;
        }
    }
    return Targets;
}

bool MtoUPairTarget(
    const AMtoULiveLinkActor& Actor, const FString& ObjectId, FString& OutError)
{
    FString ErrorCode;
    return MtoUPairTarget(Actor, ObjectId, OutError, ErrorCode);
}

bool MtoUPairTarget(
    const AMtoULiveLinkActor& Actor, const FString& ObjectId, FString& OutError, FString& OutErrorCode)
{
    check(IsInGameThread());
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin())
    {
        if (!AssignMtoUPairing(Actor, ObjectId, OutError, OutErrorCode))
        {
            Source->RecordSequenceRefusal(OutErrorCode, OutError);
            return false;
        }
        Source->NotePairingChangedOnGameThread();
        return true;
    }
    OutError = TEXT("The MtoU_LiveLink listener is unavailable.");
    OutErrorCode = TEXT("SOURCE_UNAVAILABLE");
    return false;
}

void MtoUClearTarget(const AMtoULiveLinkActor& Actor)
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin())
    {
        ClearMtoUPairing(Actor);
        Source->NotePairingChangedOnGameThread();
    }
}

FString MtoUGetPairedObject(const AMtoULiveLinkActor& Actor)
{
    for (const FMtoUPairing& Pairing : GMtoUPairings)
    {
        if (Pairing.Actor.Get() == &Actor)
        {
            return Pairing.ObjectId;
        }
    }
    return FString();
}

AMtoULiveLinkActor* MtoUFindPairedActor(const FString& ObjectId)
{
    // While a session streams the object, its target is the actor it
    // negotiated, even when a single character needed no explicit pairing.
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin())
    {
        if (AMtoULiveLinkActor* Negotiated = Source->FindNegotiatedActorOnGameThread(ObjectId))
        {
            return IsEligiblePairingActor(*Negotiated) ? Negotiated : nullptr;
        }
    }
    for (const FMtoUPairing& Pairing : GMtoUPairings)
    {
        if (Pairing.ObjectId == ObjectId && Pairing.Actor.IsValid()
            && IsEligiblePairingActor(*Pairing.Actor))
        {
            return Pairing.Actor.Get();
        }
    }
    return nullptr;
}

bool MtoURequestRemoveSecondaryObject(FString& OutError)
{
    FString ErrorCode;
    return MtoURequestRemoveSecondaryObject(OutError, ErrorCode);
}

bool MtoURequestRemoveSecondaryObject(FString& OutError, FString& OutErrorCode)
{
    check(IsInGameThread());
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin())
    {
        if (Source->RequestRemoveObject(OutError, OutErrorCode))
        {
            return true;
        }
        Source->RecordSequenceRefusal(OutErrorCode, OutError);
        return false;
    }
    OutError = TEXT("The MtoU_LiveLink listener is unavailable.");
    OutErrorCode = TEXT("SOURCE_UNAVAILABLE");
    return false;
}
