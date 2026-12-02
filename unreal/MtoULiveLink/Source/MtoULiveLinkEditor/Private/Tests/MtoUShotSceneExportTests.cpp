// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoUShotSceneExport.h"

#include "MtoULiveLinkActor.h"

#include "ActorGroupingUtils.h"
#include "Builders/CubeBuilder.h"
#include "Components/BrushComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Editor/GroupActor.h"
#include "Engine/Brush.h"
#include "Model.h"
#include "Engine/Polys.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "FbxImporter.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "PhysicsEngine/BodySetup.h"
#include "Tests/AutomationEditorCommon.h"

namespace
{
void FindMeshNodes(fbxsdk::FbxNode* Node, TArray<fbxsdk::FbxNode*>& MeshNodes)
{
    if (Node->GetMesh())
    {
        MeshNodes.Add(Node);
    }
    for (int32 Index = 0; Index < Node->GetChildCount(); ++Index)
    {
        FindMeshNodes(Node->GetChild(Index), MeshNodes);
    }
}

AStaticMeshActor* SpawnMesh(UWorld& World, UStaticMesh& Mesh, const TCHAR* Label)
{
    auto* Actor = World.SpawnActor<AStaticMeshActor>();
    Actor->SetActorLabel(Label);
    Actor->GetStaticMeshComponent()->SetStaticMesh(&Mesh);
    return Actor;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUShotSceneFbxTest,
    "MtoULiveLinkEditor.ShotExport.SceneFbx",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FMtoUShotSceneFbxTest::RunTest(const FString& Parameters)
{
    UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
    UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
    if (!TestNotNull(TEXT("Editor world"), World) || !TestNotNull(TEXT("Engine cube"), Cube))
    {
        return false;
    }
    if (!TestTrue(TEXT("Fixture has collision to exclude"),
        Cube->GetBodySetup() && Cube->GetBodySetup()->AggGeom.GetElementCount() > 0))
    {
        return false;
    }

    AStaticMeshActor* Chosen = SpawnMesh(*World, *Cube, TEXT("ChosenMesh"));
    AStaticMeshActor* Unchecked = SpawnMesh(*World, *Cube, TEXT("UncheckedMesh"));
    AStaticMeshActor* Previous = SpawnMesh(*World, *Cube, TEXT("PreviousSelection"));
    Chosen->SetFolderPath(TEXT("Environment/Foreground"));
    Unchecked->SetFolderPath(TEXT("Environment/Background"));
    const FTransform ExpectedTransform(FRotator(0.0, 25.0, 0.0), FVector(123.0, 45.0, 67.0),
        FVector(1.5, 2.0, 0.75));
    Chosen->SetActorTransform(ExpectedTransform);
    Chosen->AttachToActor(Unchecked, FAttachmentTransformRules::KeepWorldTransform);

    // A group member and an already-selected BSP face must not enter the export.
    AGroupActor* Group = World->SpawnActor<AGroupActor>();
    Group->Add(*Chosen);
    Group->Add(*Unchecked);
    const bool bGroupingWasActive = UActorGroupingUtils::IsGroupingActive();
    UActorGroupingUtils::SetGroupingActive(true);
    ON_SCOPE_EXIT
    {
        UActorGroupingUtils::SetGroupingActive(bGroupingWasActive);
        GEditor->SelectNone(false, true, false);
    };

    ABrush* Brush = World->SpawnBrush();
    Brush->SetActorLabel(TEXT("UncheckedBsp"));
    Brush->Brush = NewObject<UModel>(Brush, NAME_None, RF_Transactional);
    Brush->Brush->Initialize(Brush, true);
    Brush->GetBrushComponent()->Brush = Brush->Brush;
    UCubeBuilder* BrushBuilder = NewObject<UCubeBuilder>();
    if (!TestTrue(TEXT("Build BSP fixture"), BrushBuilder->Build(World, Brush)))
    {
        return false;
    }
    Brush->BrushType = Brush_Add;
    UModel* Model = World->GetModel();
    GEditor->bspBrushCSG(Brush, Model, 0, Brush_Add, CSG_Add, true, true, true, false);
    if (!TestTrue(TEXT("Actual BSP face and geometry"), Model->Surfs.Num() > 0 && Model->Nodes.Num() > 0))
    {
        return false;
    }
    GEditor->SelectNone(false, true, false);
    GEditor->SelectActor(Previous, true, false);
    Model->Surfs[0].PolyFlags |= PF_Selected;

    AStaticMeshActor* Transient = SpawnMesh(*World, *Cube, TEXT("TransientMesh"));
    Transient->SetFlags(RF_Transient);
    AMtoULiveLinkActor* Binding = World->SpawnActor<AMtoULiveLinkActor>();
    const TArray<FMtoUShotSceneActor> Available = MtoUShotSceneExport::Gather(*World);
    const auto* Entry = Available.FindByPredicate([Chosen](const FMtoUShotSceneActor& Item)
    {
        return Item.Actor.Get() == Chosen;
    });
    if (!TestNotNull(TEXT("Chosen mesh is listed"), Entry))
    {
        return false;
    }
    TestEqual(TEXT("Folder path"), Entry->FolderPath, FString(TEXT("Environment/Foreground")));
    TestEqual(TEXT("Level path"), Entry->LevelPath, World->PersistentLevel->GetOutermost()->GetName());
    const int32 FixtureTriangles = Cube->GetNumTriangles(0);
    TestTrue(TEXT("Fixture has renderable triangles"), FixtureTriangles > 0);
    TestEqual(TEXT("Cube triangles"), Entry->TriangleCount, static_cast<int64>(FixtureTriangles));
    TestFalse(TEXT("Transient geometry and Binding are absent"), Available.ContainsByPredicate(
        [Transient, Binding](const FMtoUShotSceneActor& Item)
        {
            return Item.Actor.Get() == Transient || Item.Actor.Get() == Binding;
        }));

    IFileManager& Files = IFileManager::Get();
    const FString Directory = FPaths::Combine(FPaths::ProjectIntermediateDir(),
        TEXT("MtoUShotScene-") + FGuid::NewGuid().ToString(EGuidFormats::Digits));
    const FString Filename = FPaths::ConvertRelativePathToFull(FPaths::Combine(Directory, TEXT("scene.fbx")));
    Files.MakeDirectory(*Directory, true);
    ON_SCOPE_EXIT
    {
        Files.Delete(*Filename);
        Files.DeleteDirectory(*Directory);
    };

    World->GetPackage()->SetDirtyFlag(false);
    FString Detail;
    const TArray<FMtoUShotSceneActor> Selection{*Entry};
    const bool bExported = MtoUShotSceneExport::Write(*World, Selection, Filename, Detail);
    TestTrue(TEXT("Previous actor selection restored"), Previous->IsSelectedInEditor());
    TestFalse(TEXT("Temporary selection cleared"), Chosen->IsSelectedInEditor());
    TestTrue(TEXT("Previously selected BSP face restored"), !!(Model->Surfs[0].PolyFlags & PF_Selected));
    TestTrue(TEXT("Grouping setting remains on"), UActorGroupingUtils::IsGroupingActive());
    TestFalse(TEXT("Scene export does not dirty a clean level"), World->GetPackage()->IsDirty());
    if (!TestTrue(FString::Printf(TEXT("Wrote a real selected scene file (%s)"), *Detail), bExported))
    {
        return false;
    }

    fbxsdk::FbxManager* Manager = fbxsdk::FbxManager::Create();
    ON_SCOPE_EXIT { Manager->Destroy(); };
    Manager->SetIOSettings(fbxsdk::FbxIOSettings::Create(Manager, IOSROOT));
    auto* Reader = fbxsdk::FbxImporter::Create(Manager, "");
    auto* Scene = fbxsdk::FbxScene::Create(Manager, "Readback");
    if (!TestTrue(TEXT("FBX SDK can read the file"), Reader->Initialize(TCHAR_TO_UTF8(*Filename), -1,
        Manager->GetIOSettings()) && Reader->Import(Scene)))
    {
        return false;
    }

    int32 Major = 0;
    int32 Minor = 0;
    int32 Revision = 0;
    Reader->GetFileVersion(Major, Minor, Revision);
    TestEqual(TEXT("FBX 2020 file version"), Major * 1000 + Minor * 100 + Revision, 7700);
    TestEqual(TEXT("FBX uses centimeters"), Scene->GetGlobalSettings().GetSystemUnit().GetScaleFactor(), 1.0);
    TArray<fbxsdk::FbxNode*> MeshNodes;
    FindMeshNodes(Scene->GetRootNode(), MeshNodes);
    if (!TestEqual(TEXT("One checked mesh, no collision, unchecked geometry or BSP"), MeshNodes.Num(), 1))
    {
        return false;
    }

    fbxsdk::FbxNode* Node = MeshNodes[0];
    TestEqual(TEXT("Checked actor name in FBX"), FString(UTF8_TO_TCHAR(Node->GetName())), FString(TEXT("ChosenMesh")));
    TestEqual(TEXT("FBX mesh triangle count matches listing"), Node->GetMesh()->GetPolygonCount(),
        static_cast<int32>(Entry->TriangleCount));
    const fbxsdk::FbxAMatrix Transform = Node->EvaluateGlobalTransform();
    const fbxsdk::FbxVector4 Position = Transform.GetT();
    const fbxsdk::FbxVector4 Rotation = Transform.GetR();
    const fbxsdk::FbxVector4 Scale = Transform.GetS();
    TestTrue(TEXT("FBX world position stays in the Unreal coordinate conversion"),
        FVector(Position[0], -Position[1], Position[2]).Equals(ExpectedTransform.GetLocation(), 0.01));
    TestTrue(TEXT("FBX world rotation and nonuniform scale are preserved"),
        FMath::IsNearlyEqual(Rotation[2], -25.0, 0.01)
        && FVector(Scale[0], Scale[1], Scale[2]).Equals(ExpectedTransform.GetScale3D(), 0.01));

    const TArray<FMtoUShotSceneActor> NoSelection;
    TestFalse(TEXT("An empty scene selection fails"), MtoUShotSceneExport::Write(*World, NoSelection, Filename, Detail));
    TestTrue(TEXT("Failure explains the scene selection problem"), !Detail.IsEmpty());
    TestTrue(TEXT("Failed export leaves the previous actor and surface selected"),
        Previous->IsSelectedInEditor() && (Model->Surfs[0].PolyFlags & PF_Selected));
    return true;
}

#endif