// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.

#if WITH_DEV_AUTOMATION_TESTS

#include "MtoULiveLinkActor.h"

#include "Components/SkeletalMeshComponent.h"
#include "Engine/Blueprint.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULegacyBlueprintPlacementTest,
    "MtoUOptIn.Editor.Actor.LegacyBlueprintPlacement",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULegacyBlueprintPlacementTest::RunTest(const FString& Parameters)
{
    // Use a Blueprint saved before placement and display became separate
    // components, with all three absolute transform flags on its mesh root.
    FString BlueprintPath;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoULegacyAbsoluteBlueprint="), BlueprintPath))
    {
        AddError(TEXT("Provide -MtoULegacyAbsoluteBlueprint=<old Blueprint object path>."));
        return false;
    }
    const UBlueprint* Blueprint = LoadObject<UBlueprint>(nullptr, *BlueprintPath);
    const AMtoULiveLinkActor* Defaults = Blueprint && Blueprint->GeneratedClass
        ? Cast<AMtoULiveLinkActor>(Blueprint->GeneratedClass->GetDefaultObject())
        : nullptr;
    if (!TestNotNull(TEXT("legacy Binding Blueprint defaults"), Defaults))
    {
        return false;
    }
    const USceneComponent* PlacementRoot = Defaults->GetRootComponent();
    const USkeletalMeshComponent* Mesh = Defaults->GetSkeletalMeshComponent();
    if (!TestNotNull(TEXT("placement root"), PlacementRoot) || !TestNotNull(TEXT("visible mesh"), Mesh))
    {
        return false;
    }
    TestEqual(TEXT("new native root name"), PlacementRoot->GetFName(), FName(TEXT("PlacementRoot")));
    TestTrue(TEXT("the new root preserves absolute location"), PlacementRoot->IsUsingAbsoluteLocation());
    TestTrue(TEXT("the new root preserves absolute rotation"), PlacementRoot->IsUsingAbsoluteRotation());
    TestTrue(TEXT("the new root preserves absolute scale"), PlacementRoot->IsUsingAbsoluteScale());
    TestEqual(TEXT("the mesh inherits the display root"), Mesh->GetAttachParent(), Defaults->GetCharacterDisplayRoot());
    TestTrue(TEXT("the mesh has no remaining placement"), Mesh->GetRelativeTransform().Equals(FTransform::Identity));
    TestFalse(TEXT("the mesh inherits location"), Mesh->IsUsingAbsoluteLocation());
    TestFalse(TEXT("the mesh inherits rotation"), Mesh->IsUsingAbsoluteRotation());
    TestFalse(TEXT("the mesh inherits scale"), Mesh->IsUsingAbsoluteScale());
    return true;
}

#endif
