// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUShotSceneExport.h"

#include "MtoULiveLinkActor.h"

#include "AssetExportTask.h"
#include "Components/BrushComponent.h"
#include "Components/ChildActorComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Editor.h"
#include "Elements/Framework/EngineElementsLibrary.h"
#include "Elements/Framework/TypedElementSelectionSet.h"
#include "Engine/Brush.h"
#include "Engine/Level.h"
#include "Engine/Model.h"
#include "Engine/Polys.h"
#include "Engine/Selection.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "Exporters/FbxExportOption.h"
#include "Exporters/LevelExporterFBX.h"
#include "HAL/FileManager.h"
#include "LandscapeProxy.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "StaticMeshResources.h"

namespace
{
int64 StaticMeshTriangles(const UStaticMeshComponent& Component)
{
    const UStaticMesh* Mesh = Component.GetStaticMesh();
    if (!Mesh || !Mesh->HasValidRenderData() || Mesh->GetNumLODs() == 0)
    {
        return 0;
    }
    const int32 LOD = FMath::Clamp(Component.ForcedLodModel - 1, 0, Mesh->GetNumLODs() - 1);
    const auto* Instances = Cast<UInstancedStaticMeshComponent>(&Component);
    return static_cast<int64>(Mesh->GetRenderData()->LODResources[LOD].GetNumTriangles())
        * (Instances ? Instances->GetInstanceCount() : 1);
}

int64 SkeletalMeshTriangles(const USkeletalMeshComponent& Component)
{
    const USkeletalMesh* Mesh = Component.GetSkeletalMeshAsset();
    const FSkeletalMeshModel* Model = Mesh ? Mesh->GetImportedModel() : nullptr;
    if (!Model || Model->LODModels.IsEmpty())
    {
        return 0;
    }
    int64 Count = 0;
    for (const FSkelMeshSection& Section : Model->LODModels[0].Sections)
    {
        if (!Section.bDisabled && !Section.HasClothingData())
        {
            Count += Section.NumTriangles;
        }
    }
    return Count;
}

bool IsSceneActor(const AActor* Actor)
{
    return IsValid(Actor) && !Actor->HasAnyFlags(RF_Transient | RF_ClassDefaultObject)
        && !Actor->IsA<AMtoULiveLinkActor>();
}

int64 ActorTriangles(const AActor& Actor)
{
    if (const auto* Landscape = Cast<ALandscapeProxy>(&Actor))
    {
        const int64 Quads = ((Landscape->ComponentSizeQuads + 1) >> Landscape->ExportLOD) - 1;
        // A landscape's visibility paint can remove some of these triangles in the FBX.
        return 2 * FMath::Square(Quads) * Landscape->LandscapeComponents.Num();
    }
    if (const auto* Brush = Cast<ABrush>(&Actor))
    {
        // Collision volumes and the builder brush are editor helpers.
        if (Brush->IsVolumeBrush() || Brush == Brush->GetWorld()->GetDefaultBrush() || Brush->BrushType != Brush_Add)
        {
            return 0;
        }
        int64 Count = 0;
        if (const UModel* Model = Actor.GetLevel()->Model)
        {
            for (const FBspNode& Node : Model->Nodes)
            {
                if (Node.NumVertices >= 3 && Model->Surfs[Node.iSurf].Actor == Brush)
                {
                    Count += Node.NumVertices - 2;
                }
            }
        }
        return Count;
    }
    if (const auto* StaticActor = Cast<AStaticMeshActor>(&Actor);
        StaticActor && !Actor.GetClass()->ClassGeneratedBy)
    {
        return StaticMeshTriangles(*StaticActor->GetStaticMeshComponent());
    }

    int64 Count = 0;
    for (const UActorComponent* Component : Actor.GetComponents())
    {
        const USceneComponent* Scene = Cast<USceneComponent>(Component);
        if (!Scene || Scene->bHiddenInGame)
        {
            continue;
        }
        if (const auto* Static = Cast<UStaticMeshComponent>(Scene))
        {
            Count += StaticMeshTriangles(*Static);
        }
        else if (const auto* Skeletal = Cast<USkeletalMeshComponent>(Scene))
        {
            Count += SkeletalMeshTriangles(*Skeletal);
        }
        else if (const auto* Child = Cast<UChildActorComponent>(Scene))
        {
            if (const AActor* ChildActor = Child->GetChildActor(); IsValid(ChildActor))
            {
                Count += ActorTriangles(*ChildActor);
            }
        }
    }
    return Count;
}

/** The level exporter reads editor selection directly, including separate BSP surface flags. */
class FScopedSceneSelection
{
public:
    FScopedSceneSelection(UTypedElementSelectionSet& InSelectionSet, UModel* WorldModel)
        : SelectionSet(InSelectionSet)
        , PreviousSelection(SelectionSet.GetCurrentSelectionState())
        , SuppressNotifications(SelectionSet.GetScopedClearNewPendingChange())
        , Model(WorldModel)
    {
        if (Model)
        {
            for (int32 Index = 0; Index < Model->Surfs.Num(); ++Index)
            {
                FBspSurf& Surface = Model->Surfs[Index];
                if (Surface.PolyFlags & PF_Selected)
                {
                    Surface.PolyFlags &= ~PF_Selected;
                    PreviousSurfaces.Add(Index);
                }
            }
        }
    }

    ~FScopedSceneSelection()
    {
        for (const int32 Index : PreviousSurfaces)
        {
            Model->Surfs[Index].PolyFlags |= PF_Selected;
        }
        SelectionSet.RestoreSelectionState(PreviousSelection);
    }

    void Select(const TArray<FTypedElementHandle>& Elements)
    {
        SelectionSet.SetSelection(Elements, FTypedElementSelectionOptions()
            .SetAllowHidden(true)
            .SetAllowGroups(false)
            .SetAllowLegacyNotifications(false)
            .SetWarnIfLocked(false));
    }

private:
    UTypedElementSelectionSet& SelectionSet;
    FTypedElementSelectionSetState PreviousSelection;
    FTypedElementList::FScopedClearNewPendingChange SuppressNotifications;
    UModel* Model;
    TArray<int32> PreviousSurfaces;
};
}

TArray<FMtoUShotSceneActor> MtoUShotSceneExport::Gather(const UWorld& World)
{
    TArray<FMtoUShotSceneActor> Actors;
    for (const ULevel* Level : World.GetLevels())
    {
        if (!Level || (Level->HasAnyFlags(RF_Transient) && Level != World.PersistentLevel))
        {
            continue;
        }
        for (AActor* Actor : Level->Actors)
        {
            if (!IsSceneActor(Actor) || Actor->IsChildActor() || !Actor->IsEditable())
            {
                continue;
            }
            if (const int64 Triangles = ActorTriangles(*Actor); Triangles > 0)
            {
                const FName Folder = Actor->GetFolderPath();
                Actors.Add({Actor, Actor->GetActorLabel(), Level->GetOutermost()->GetName(),
                    Folder.IsNone() ? FString() : Folder.ToString(), Triangles});
            }
        }
    }
    Actors.Sort([](const FMtoUShotSceneActor& A, const FMtoUShotSceneActor& B)
    {
        if (A.LevelPath != B.LevelPath)
        {
            return A.LevelPath < B.LevelPath;
        }
        if (A.FolderPath != B.FolderPath)
        {
            return A.FolderPath < B.FolderPath;
        }
        return A.Label < B.Label;
    });
    return Actors;
}

bool MtoUShotSceneExport::Write(
    UWorld& World, TArrayView<const FMtoUShotSceneActor> Actors, const FString& Filename, FString& OutDetail)
{
    OutDetail.Reset();
    if (!GEditor || World.WorldType != EWorldType::Editor || Actors.IsEmpty())
    {
        OutDetail = TEXT("No scene objects were selected in the editor world.");
        return false;
    }

    TArray<FTypedElementHandle> Elements;
    TSet<AActor*> Chosen;
    for (const FMtoUShotSceneActor& Entry : Actors)
    {
        AActor* Actor = Entry.Actor.Get();
        if (!IsSceneActor(Actor) || Actor->GetWorld() != &World || ActorTriangles(*Actor) == 0)
        {
            OutDetail = FString::Printf(TEXT("Scene object is no longer exportable: %s"), *Entry.Label);
            return false;
        }
        if (!Chosen.Contains(Actor))
        {
            FTypedElementHandle Element = UEngineElementsLibrary::AcquireEditorActorElementHandle(Actor);
            if (!Element)
            {
                OutDetail = FString::Printf(TEXT("Cannot select scene object: %s"), *Entry.Label);
                return false;
            }
            Chosen.Add(Actor);
            Elements.Add(MoveTemp(Element));
        }
    }

    USelection* EditorActors = GEditor->GetSelectedActors();
    FScopedSceneSelection Selection(*EditorActors->GetElementSelectionSet(), World.GetModel());
    Selection.Select(Elements);
    // The FBX exporter iterates actors (not handles). Check this exact set before it writes.
    for (const ULevel* Level : World.GetLevels())
    {
        if (!Level)
        {
            continue;
        }
        for (const AActor* Actor : Level->Actors)
        {
            if (IsValid(Actor) && Actor->IsSelectedInEditor() != Chosen.Contains(Actor))
            {
                OutDetail = FString::Printf(TEXT("Editor could not select the requested objects exactly: %s"),
                    *Actor->GetActorLabel());
                return false;
            }
        }
    }

    UAssetExportTask* Task = NewObject<UAssetExportTask>();
    Task->Object = &World;
    Task->Exporter = NewObject<ULevelExporterFBX>(Task);
    Task->Filename = Filename;
    Task->bSelected = true;
    Task->bAutomated = true;
    Task->bPrompt = false;
    Task->bReplaceIdentical = true;
    Task->bWriteEmptyFiles = false;

    UFbxExportOption* Options = NewObject<UFbxExportOption>(Task);
    Options->FbxExportCompatibility = EFbxExportCompatibility::FBX_2020;
    Options->bASCII = false;
    Options->bForceFrontXAxis = false;
    Options->Collision = false;
    Options->LevelOfDetail = false;
    Options->bExportSourceMesh = false;
    Options->BakeMaterialInputs = EFbxMaterialBakeMode::Disabled;
    Options->BakeCameraAndLightAnimation = EMovieSceneBakeType::None;
    Options->BakeActorAnimation = EMovieSceneBakeType::None;
    Task->Options = Options;

    if (!UExporter::RunAssetExportTask(Task) || IFileManager::Get().FileSize(*Filename) <= 0)
    {
        OutDetail = Task->Errors.IsEmpty() ? TEXT("Unreal did not write the scene FBX.") : FString::Join(Task->Errors, TEXT("\n"));
        return false;
    }
    return true;
}