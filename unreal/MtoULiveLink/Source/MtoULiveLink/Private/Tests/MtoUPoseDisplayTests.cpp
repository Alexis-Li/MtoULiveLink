// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Animation/MorphTarget.h"
#include "Animation/Skeleton.h"
#include "AssetCompilingManager.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Editor.h"
#include "Engine/SceneCapture2D.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkBinding.h"
#include "MtoULiveLinkTestAnimInstance.h"
#include "MtoUPoseAnimInstance.h"
#include "MtoUPoseDisplay.h"
#include "Factories/FbxFactory.h"
#include "Factories/FbxImportUI.h"
#include "Factories/FbxSkeletalMeshImportData.h"
#include "AssetImportTask.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "RenderingThread.h"
#include "SkeletalRenderPublic.h"
#include "SkeletalMeshAttributes.h"

class FMtoUPoseDisplayTestAccess
{
public:
    static bool InstallGenerated(AMtoULiveLinkActor& Actor, USkeletalMesh& Generated)
    {
        USkeletalMesh* Preview = DuplicateObject<USkeletalMesh>(&Generated, &Actor);
        Preview->ClearFlags(RF_Public | RF_Standalone);
        Preview->SetFlags(RF_Transient);
        return Actor.BeginPreviewBuild()
            && Actor.CompletePreviewBuild(Preview, false, FString(), FString(), {0});
    }
};

namespace
{
const FName WidthMorph(TEXT("MtoUTestWidth"));
const FName FollowerMorph(TEXT("MtoUTestFollower"));
const FName PartBoneName(TEXT("MtoUAdditionalPartBone"));

float Weight(const USkeletalMeshComponent& Display, FName Name)
{
    int32 Index = INDEX_NONE;
    Display.GetSkeletalMeshAsset()->FindMorphTargetAndIndex(Name, Index);
    return Display.MorphTargetWeights.IsValidIndex(Index) ? Display.MorphTargetWeights[Index] : -100.0f;
}

USkeletalMesh* BuildMesh(USkeletalMesh& Stock, USkeleton& Skeleton, FName ExtraMorph)
{
    USkeletalMesh* Mesh = DuplicateObject<USkeletalMesh>(&Stock, GetTransientPackage());
    Mesh->SetFlags(RF_Transient);
    Mesh->SetSkeleton(&Skeleton);
    const FBoxSphereBounds Bounds = Mesh->GetImportedBounds();
    for (int32 LOD = 0; LOD < Mesh->GetLODNum(); ++LOD)
    {
        FMeshDescription* Description = Mesh->GetMeshDescription(LOD);
        if (!Description)
        {
            return nullptr;
        }
        FSkeletalMeshAttributes Attributes(*Description);
        const auto Positions = Description->GetVertexPositions();
        const auto AddMorph = [&](FName Name, int32 Axis, float Factor)
        {
            if (!Attributes.RegisterMorphTargetAttribute(Name, false))
            {
                return false;
            }
            auto Deltas = Attributes.GetVertexMorphPositionDelta(Name);
            for (const FVertexID Vertex : Description->Vertices().GetElementIDs())
            {
                FVector3f Delta = FVector3f::ZeroVector;
                Delta[Axis] = (Positions[Vertex][Axis] - Bounds.Origin[Axis]) * Factor;
                Deltas[Vertex] = Delta;
            }
            return true;
        };
        if (!AddMorph(WidthMorph, 1, 0.8f) || (!ExtraMorph.IsNone() && !AddMorph(ExtraMorph, 2, 0.3f)))
        {
            return nullptr;
        }
        Mesh->CommitMeshDescription(LOD);
    }
    Mesh->Build();
    FAssetCompilingManager::Get().FinishCompilationForObjects({Mesh});
    return Mesh->FindMorphTarget(WidthMorph) && (!ExtraMorph.IsNone() ? Mesh->FindMorphTarget(ExtraMorph) != nullptr : true)
        ? Mesh : nullptr;
}

USkeletalMesh* ImportLodFixture(const FString& Path)
{
    UFbxFactory* Factory = NewObject<UFbxFactory>();
    Factory->SetDetectImportTypeOnImport(false);
    UFbxImportUI& Options = *Factory->ImportUI;
    Options.MeshTypeToImport = FBXIT_SkeletalMesh;
    Options.OriginalImportType = FBXIT_SkeletalMesh;
    Options.bImportMesh = true;
    Options.bImportAsSkeletal = true;
    Options.bImportAnimations = false;
    Options.bImportMaterials = false;
    Options.bImportTextures = false;
    Options.SkeletalMeshImportData->bImportMeshLODs = true;
    Factory->AssetImportTask = NewObject<UAssetImportTask>();
    Factory->AssetImportTask->bAutomated = true;
    Factory->AssetImportTask->Options = &Options;
    // The importer scans for a matching Skeleton in the content registry.
    // Use a unique package name for this run and leave the package unsaved.
    UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Game/MtoUTransientTests/%s"),
        *FGuid::NewGuid().ToString(EGuidFormats::Digits)));
    bool bCancelled = false;
    USkeletalMesh* Mesh = Cast<USkeletalMesh>(Factory->ImportObject(USkeletalMesh::StaticClass(),
        Package, TEXT("MtoUSmoke"), RF_Transient, Path, nullptr, bCancelled));
    if (Mesh)
    {
        FAssetCompilingManager::Get().FinishCompilationForObjects({Mesh});
    }
    return Mesh;
}

bool LodFixtureHasIndependentBone(const USkeletalMesh& Mesh, FAutomationTestBase& Test)
{
    const FSkeletalMeshRenderData* RenderData = Mesh.GetResourceForRendering();
    if (!Test.TestTrue(TEXT("two renderable LODs were imported"), RenderData && RenderData->LODRenderData.Num() == 2))
    {
        return false;
    }
    const int32 Bone = Mesh.GetRefSkeleton().FindBoneIndex(PartBoneName);
    const FSkeletalMeshLODRenderData& Lod0 = RenderData->LODRenderData[0];
    const FSkeletalMeshLODRenderData& Lod1 = RenderData->LODRenderData[1];
    Test.AddInfo(FString::Printf(TEXT("imported bone index %d; LOD0 active/required %d/%d, LOD1 active/required %d/%d"),
        Bone, Lod0.ActiveBoneIndices.Num(), Lod0.RequiredBones.Num(),
        Lod1.ActiveBoneIndices.Num(), Lod1.RequiredBones.Num()));
    return Bone != INDEX_NONE
        && !Lod0.ActiveBoneIndices.Contains(Bone)
        && Lod1.ActiveBoneIndices.Contains(Bone);
}

struct FDisplayRun
{
    FDisplayRun(FAutomationTestBase& InTest, UWorld& InWorld)
        : Test(InTest), World(InWorld), Started(FPlatformTime::Seconds())
    {
        FString LodSource;
        bUseLodPart = FParse::Value(FCommandLine::Get(), TEXT("MtoUPoseDisplayLODSource="), LodSource);
        USkeletalMesh* Stock = bUseLodPart ? ImportLodFixture(LodSource)
            : LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
        UStaticMesh* Static = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
        if (!Test.TestTrue(TEXT("stock source geometry loads"), Stock && Stock->GetSkeleton() && Static))
        {
            bDone = true;
            return;
        }
        USkeleton* Skeleton = DuplicateObject<USkeleton>(Stock->GetSkeleton(), GetTransientPackage());
        USkeletalMesh* Driver = BuildMesh(*Stock, *Skeleton, FollowerMorph);
        USkeletalMesh* Generated = BuildMesh(*Stock, *Skeleton, NAME_None);
        if (!Test.TestTrue(TEXT("real mesh Morphs build without skeleton curve registrations"), Driver && Generated
            && Skeleton->GetCurveMetaData(WidthMorph) == nullptr && Skeleton->GetCurveMetaData(FollowerMorph) == nullptr))
        {
            bDone = true;
            return;
        }
        if (bUseLodPart && !Test.TestTrue(TEXT("only the imported Additional Part's LOD1 uses its weighted bone"),
            LodFixtureHasIndependentBone(*Generated, Test)))
        {
            bDone = true;
            return;
        }

        FActorSpawnParameters Spawn;
        Spawn.ObjectFlags = RF_Transient;
        Main = World.SpawnActor<AMtoULiveLinkActor>(Spawn);
        Second = World.SpawnActor<AMtoULiveLinkActor>(Spawn);
        MainBinding = NewObject<UMtoULiveLinkBinding>(Main);
        MainBinding->SkeletalMesh = Driver;
        MainBinding->PreviewStaticMesh = Static;
        FMtoUCharacterPart& Enabled = MainBinding->AdditionalParts.AddDefaulted_GetRef();
        Enabled.SkeletalMesh = Generated;
        Enabled.PartName = TEXT("Enabled");
        FMtoUCharacterPart& Disabled = MainBinding->AdditionalParts.AddDefaulted_GetRef();
        Disabled.SkeletalMesh = Generated;
        Disabled.PartName = TEXT("Disabled");
        Disabled.bEnabled = false;
        MainBinding->EnsureCharacterPartIds();
        Main->SetBinding(MainBinding);
        UMtoULiveLinkBinding* Other = NewObject<UMtoULiveLinkBinding>(Second);
        Other->SkeletalMesh = Generated;
        Second->SetBinding(Other);
        if (!Test.TestEqual(TEXT("only the enabled Additional Part has a display"),
                Main->GetCharacterPartComponents().Num(), 1)
            || !Test.TestTrue(TEXT("the Actor owns its transient Generated Preview"),
                FMtoUPoseDisplayTestAccess::InstallGenerated(*Main, *Generated)))
        {
            bDone = true;
            return;
        }

        Main->ShowDriverMesh();

        const FBoxSphereBounds Bounds = Driver->GetImportedBounds();
        Scale = 36.0 / (2.0 * Bounds.BoxExtent.Y);
        Main->SetActorLocation(FVector(-Scale * Bounds.Origin.X, -65.0 - Scale * Bounds.Origin.Y, -Scale * Bounds.Origin.Z));
        Second->SetActorLocation(FVector(-Scale * Bounds.Origin.X, 65.0 - Scale * Bounds.Origin.Y, -Scale * Bounds.Origin.Z));
        Main->SetActorScale3D(FVector(Scale));
        Second->SetActorScale3D(FVector(Scale));
        FirstDisplay = Main->GetSkeletalMeshComponent();
        SecondDisplay = Second->GetSkeletalMeshComponent();
        PartDisplay = Main->GetCharacterPartComponents()[0];
        PartDisplay->SetRelativeLocation(FVector(0, 0, 44.0 / Scale));
        FirstDisplay->SetForcedLOD(1);
        SecondDisplay->SetForcedLOD(1);
        PartDisplay->SetForcedLOD(1);

        FirstDisplay->SetDisablePostProcessBlueprint(false);
        FirstDisplay->SetAnimInstanceClass(UMtoUPoseAnimInstance::StaticClass());
        FirstDisplay->SetOverridePostProcessAnimBP(UMtoULiveLinkConflictingPostProcess::StaticClass());
        NaturalGraph = CastChecked<UMtoUPoseAnimInstance>(FirstDisplay->GetAnimInstance());
        NaturalPost = FirstDisplay->GetPostProcessInstance();
        Test.TestNotNull(TEXT("real original post-process animation instance"), NaturalPost);
        FirstDisplay->SetUpdateAnimationInEditor(true);
        FirstDisplay->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
        FirstDisplay->SetComponentTickEnabled(true);
        auto NaturalPose = MakeShared<FMtoUDisplayBonePose>();
        NaturalPose->MeshBones.Add(0);
        NaturalPose->Locals.Add(Driver->GetRefSkeleton().GetRefBonePose()[0]);
        NaturalPose->Locals[0].AddToTranslation(FVector(0, 0, 9.0 / Scale));
        NaturalGraph->SetPose(MoveTemp(NaturalPose));
        FirstDisplay->SetMorphTarget(FollowerMorph, 0.25f);
        FirstDisplay->TickAnimation(0, false);
        FirstDisplay->RefreshBoneTransforms();
        NaturalRoot = FirstDisplay->GetComponentSpaceTransforms()[0];

        Targets = {{Main, {TEXT("main"), 4}}, {Second, {TEXT("second"), 7}}};
        Test.TestTrue(TEXT("the owner accepts the complete two-object set"),
            Display.Begin(World, 15, 1, EMtoUCharacterSpace::BindingOrigin, Targets));
        Display.SetWorldTick([this]() { Drive(); });
        WorldEnd = FWorldDelegates::OnWorldTickEnd.AddLambda([this](UWorld* Ticked, ELevelTick, float)
        {
            if (Ticked == &World && LastDrivenFrame == GFrameCounter)
            {
                ReadBack();
            }
        });

        if (FParse::Value(FCommandLine::Get(), TEXT("MtoUPoseDisplayEvidence="), Evidence))
        {
            IFileManager::Get().MakeDirectory(*Evidence, true);
            Camera = World.SpawnActor<ASceneCapture2D>(ASceneCapture2D::StaticClass(),
                FTransform(FRotator::ZeroRotator, FVector(-210, 0, 18)), Spawn);
            auto* Capture = Camera->GetCaptureComponent2D();
            Capture->ProjectionType = ECameraProjectionMode::Orthographic;
            Capture->OrthoWidth = 230.0f;
            Capture->bAutoCalculateOrthoPlanes = false;
            Capture->CaptureSource = SCS_FinalColorLDR;
            Capture->PrimitiveRenderMode = ESceneCapturePrimitiveRenderMode::PRM_UseShowOnlyList;
            Capture->bCaptureEveryFrame = false;
            Capture->bCaptureOnMovement = false;
            Capture->ShowFlags.SetLighting(false);
            Capture->ShowFlags.SetMaterials(false);
            Capture->ShowFlags.SetPostProcessing(false);
            Capture->ShowFlags.SetAntiAliasing(false);
            Capture->TextureTarget = NewObject<UTextureRenderTarget2D>(Camera);
            Capture->TextureTarget->ClearColor = FLinearColor::Black;
            Capture->TextureTarget->InitCustomFormat(384, 256, PF_B8G8R8A8, false);
            Capture->TextureTarget->UpdateResourceImmediate(true);
            for (USkeletalMeshComponent* Component : {FirstDisplay, SecondDisplay, PartDisplay,
                Main->GetModelFollowerComponent()})
            {
                Capture->ShowOnlyComponent(Component);
            }
            EndFrame = FCoreDelegates::OnEndFrame.AddLambda([this]() { Render(); });
        }
    }

    ~FDisplayRun()
    {
        FWorldDelegates::OnWorldTickEnd.Remove(WorldEnd);
        FCoreDelegates::OnEndFrame.Remove(EndFrame);
        Display.End();
        for (AActor* Actor : {static_cast<AActor*>(Main), static_cast<AActor*>(Second), static_cast<AActor*>(Camera)})
        {
            if (IsValid(Actor))
            {
                World.DestroyActor(Actor);
            }
        }
    }

    bool Finished()
    {
        if (!bDone && FPlatformTime::Seconds() - Started > 60.0)
        {
            Test.AddError(FString::Printf(TEXT("Editor World display did not complete stage %d: %s"), Stage, *LastReason));
            bDone = true;
        }
        return bDone;
    }

    void Submit(uint64 Generation, int32 Variant)
    {
        FMtoUDisplayGroup Group{15, Epoch, Generation, double(Variant)};
        for (const FMtoUDisplayObject& Object : Targets)
        {
            Group.Rows.Add(Object.Row);
        }
        Test.TestTrue(TEXT("realtime accepts the identified latest group"), Display.QueueRealtime(MoveTemp(Group),
            [this, Variant](TConstArrayView<FMtoUDisplayTarget> Layout, TArray<FMtoUDisplayPose>& Poses, FString& Reason)
            {
                if (bDefer)
                {
                    Reason = TEXT("A required binding is temporarily unavailable.");
                    return EMtoUPoseApplyResult::Retry;
                }
                const bool bModel = Main->GetDisplayTarget() != EMtoUDisplayTarget::Driver;
                Test.TestEqual(TEXT("complete target census includes only enabled displays"), Layout.Num(),
                    Stage >= 16 && Stage < 24 ? 2 : 3);
                for (const FMtoUDisplayTarget& Target : Layout)
                {
                    FMtoUDisplayPose& Pose = Poses.AddDefaulted_GetRef();
                    for (const int32 Bone : Target.MeshBones)
                    {
                        Pose.Locals.Add(Target.Mesh->GetRefSkeleton().GetRefBonePose()[Bone]);
                        if (Bone == 0)
                        {
                            Pose.Locals.Last().AddToTranslation(FVector(0, 0, Height(Target.Component, Variant) / Scale));
                        }
                        else if (Target.Component == PartDisplay
                            && Target.Mesh->GetRefSkeleton().GetBoneName(Bone) == PartBoneName)
                        {
                            // Imported root axes need not match component axes.
                            Pose.Locals.Last().AddToTranslation(
                                Pose.Locals[0].InverseTransformVector(FVector(0, 0, 6.0 / Scale)));
                        }
                    }
                    if (Target.LeaderIndex == INDEX_NONE || !bOmitFollowerWidth)
                    {
                        Pose.Morphs.Add(WidthMorph, Morph(Target.Component, Variant));
                    }
                    if (bModel && Target.LeaderIndex != INDEX_NONE)
                    {
                        Pose.Morphs.Add(FollowerMorph, 0.55f);
                    }
                }
                return EMtoUPoseApplyResult::Applied;
            },
            [this, Variant](const FMtoUDisplayGroup& Applied, EMtoUPoseApplyResult Result, const FString& Reason)
            {
                LastReason = Reason;
                if (Test.TestTrue(*FString::Printf(TEXT("queued group %d completes successfully (%s)"), Variant, *Reason),
                    Result == EMtoUPoseApplyResult::Applied))
                {
                    const FMtoUAppliedDisplayGroup* Shown = Display.GetLastApplied();
                    Test.TestTrue(TEXT("the successful generation and sample share the engine frame that finalized it"),
                        Shown && Shown->Group.Generation == Applied.Generation
                        && Shown->Group.SampleTime == Applied.SampleTime && Shown->EngineFrame == GFrameCounter);
                    ++Successes;
                    Visible = Variant;
                }
            }));
    }

    void BeginSingleDriver()
    {
        ++Epoch;
        Test.TestTrue(TEXT("Animation can reconnect after display ownership ends"),
            Display.Begin(World, 15, Epoch, EMtoUCharacterSpace::BindingOrigin, Targets));
    }

    void Drive()
    {
        LastDrivenFrame = GFrameCounter;
        switch (Stage)
        {
        case 0:
            Submit(1, 1);
            break;
        case 1:
            Failure = FirstDisplay->RegisterOnBoneTransformsFinalizedDelegate(
                FOnBoneTransformsFinalizedMultiCast::FDelegate::CreateLambda([this]()
                {
                    bInterrupted = true;
                    SecondDisplay->bForceRefpose = true;
                }));
            Submit(2, 2);
            break;
        case 2:
            FirstDisplay->UnregisterOnBoneTransformsFinalizedDelegate(Failure);
            SecondDisplay->bForceRefpose = false;
            SecondDisplay->bEnableAnimation = false;
            break;
        case 3:
            SecondDisplay->bEnableAnimation = true;
            break;
        case 4:
            // Rebuilding the component can replace its
            // transient graph even while the display holds the last result.
            FirstDisplay->AnimScriptInstance = NaturalGraph;
            FirstDisplay->SetComponentTickEnabled(true);
            FirstDisplay->TickAnimation(0, false);
            FirstDisplay->RefreshBoneTransforms();
            break;
        case 5:
            bDefer = true;
            Submit(3, 3);
            break;
        case 6:
            if (bUseLodPart)
            {
                PartDisplay->SetForcedLOD(2);
            }
            Submit(4, 4);
            bDefer = false;
            break;
        case 7:
            bDefer = true;
            Submit(5, 5);
            break;
        case 8:
            Display.ClearRealtime();
            bDefer = false;
            break;
        case 9:
            bDefer = true;
            Submit(6, 6);
            break;
        case 10:
            ++Epoch;
            Test.TestTrue(TEXT("new epoch invalidates the pending old group"), Display.SetEpoch(Epoch, Targets));
            bDefer = false;
            break;
        case 11:
            Display.End();
            Test.TestTrue(TEXT("handback restores the exact original animation graph, post-process, and tick settings"),
                FirstDisplay->GetAnimInstance() == NaturalGraph && FirstDisplay->GetPostProcessInstance() == NaturalPost
                && FirstDisplay->GetUpdateAnimationInEditor() && !FirstDisplay->GetDisablePostProcessBlueprint()
                && FirstDisplay->IsComponentTickEnabled());
            Test.TestTrue(TEXT("handback immediately restores the original pose and actual Morph weight"),
                FirstDisplay->GetComponentSpaceTransforms()[0].Equals(NaturalRoot, 0.0001)
                && Weight(*FirstDisplay, FollowerMorph) == 0.25f);
            Second->SetActorLocation(FVector(0, 1000, 0));
            Main->ShowGeneratedPreview(false);
            Test.TestFalse(TEXT("selecting Generated Preview preserves the user's enabled post-process before live display"),
                FirstDisplay->GetDisablePostProcessBlueprint());
            Targets.SetNum(1);
            ++Epoch;
            Test.TestTrue(TEXT("Model uses the same owner with one object"),
                Display.Begin(World, 15, Epoch, EMtoUCharacterSpace::BindingOrigin, Targets));
            break;
        case 12:
            Submit(1, 7);
            break;
        case 13:
            Test.TestTrue(TEXT("Model can show the original garment without changing the group"),
                Main->ShowOriginalGarment());
            break;
        case 14:
            Test.TestTrue(TEXT("Model can return to the generated garment without changing the group"),
                Main->RestoreGeneratedGarment());
            break;
        case 15:
            Test.TestTrue(TEXT("compare the original garment with its shared Morph omitted"), Main->ShowOriginalGarment());
            bOmitFollowerWidth = true;
            Submit(2, 7);
            break;
        case 16:
            Display.End();
            Test.TestFalse(TEXT("ending Model restores the user's enabled post-process"),
                FirstDisplay->GetDisablePostProcessBlueprint());
            Main->ShowDriverMesh();
            bOmitFollowerWidth = false;
            SetNaturalPartPose();
            BeginSingleDriver();
            break;
        case 17:
            Failure = FirstDisplay->RegisterOnBoneTransformsFinalizedDelegate(
                FOnBoneTransformsFinalizedMultiCast::FDelegate::CreateLambda([this]()
                {
                    PartDisplay->UnregisterComponent();
                }));
            Submit(1, 8);
            break;
        case 18:
            Display.ClearRealtime();
            FirstDisplay->UnregisterOnBoneTransformsFinalizedDelegate(Failure);
            PartDisplay->RegisterComponent();
            VerifyOriginalPart(TEXT("first interruption, cancel, register"));
            break;
        case 19:
            Submit(2, 8);
            break;
        case 20:
            PartDisplay->UnregisterComponent();
            Display.End();
            PartDisplay->RegisterComponent();
            VerifyOriginalPart(TEXT("successful display, unregister, end, register"));
            BeginSingleDriver();
            Submit(1, 8);
            break;
        case 21:
            FirstDisplay->SetSkeletalMeshAsset(PartDisplay->GetSkeletalMeshAsset());
            FirstDisplay->SetMorphTarget(WidthMorph, 0.31f);
            FirstDisplay->TickAnimation(0, false);
            FirstDisplay->RefreshBoneTransforms();
            Test.TestEqual(TEXT("the replacement mesh has its own displayed Morph before exit"),
                Weight(*FirstDisplay, WidthMorph), 0.31f);
            Display.End();
            Test.TestEqual(TEXT("ending display preserves the replacement mesh's actual Morph"),
                Weight(*FirstDisplay, WidthMorph), 0.31f);
            Test.TestEqual(TEXT("ending display preserves the replacement mesh's own Morph override"),
                FirstDisplay->GetMorphTarget(WidthMorph), 0.31f);
            Main->ShowDriverMesh();
            RefreshOriginalGraph = FirstDisplay->GetAnimInstance();
            BeginSingleDriver();
            Submit(1, 8);
            break;
        case 22:
            Submit(2, 7);
            Display.End();
            Test.TestTrue(TEXT("ending display clears queued work and restores the native tick"),
                !Main->IsPoseDisplayActive() && !Display.GetLastApplied() && FirstDisplay->IsComponentTickEnabled());
            VerifyOriginalPart(TEXT("ending preview with a pending sample"));
            BeginSingleDriver();
            Submit(3, 8);
            break;
        case 23:
            Test.TestTrue(TEXT("Refresh builds a new Generated Preview while a Driver session held the display"),
                FMtoUPoseDisplayTestAccess::InstallGenerated(*Main, *PartDisplay->GetSkeletalMeshAsset()));
            Test.TestTrue(TEXT("Refresh returns the display to the writer it held before live display"),
                !Main->IsPoseDisplayActive() && FirstDisplay->GetAnimInstance() == RefreshOriginalGraph);
            Main->ShowGeneratedPreview(false);
            Display.End();
            ComparisonGraph = CastChecked<UMtoUPoseAnimInstance>(FirstDisplay->GetAnimInstance());
            FirstDisplay->SetDisablePostProcessBlueprint(true);
            FirstDisplay->SetUpdateAnimationInEditor(false);
            FirstDisplay->SetComponentTickEnabled(false);
            Test.TestTrue(TEXT("the Model follower shows the original garment"),
                Main->ShowOriginalGarment());
            Test.TestTrue(TEXT("Model starts a new connected display"),
                Display.Begin(World, 15, ++Epoch, EMtoUCharacterSpace::BindingOrigin, Targets));
            break;
        case 24:
            Submit(1, 8);
            break;
        case 25:
            Test.TestFalse(TEXT("the held Model pose suppresses the actor's comparison refresh"),
                Main->ShouldTickIfViewportsOnly());
            Display.End();
            Test.TestTrue(TEXT("ending comparison restores the exact native graph and update settings"),
                !Main->IsPoseDisplayActive() && FirstDisplay->GetAnimInstance() == ComparisonGraph
                && !FirstDisplay->GetUpdateAnimationInEditor() && !FirstDisplay->IsComponentTickEnabled());
            Test.TestTrue(TEXT("ending preview restores the original garment's editor tick"),
                Main->ShouldTickIfViewportsOnly());
            TickNativeComparison(13.0);
            // Drive is called by this display's world tick. Reconnect now, but
            // leave native animation in control until the next sample.
            Test.TestTrue(TEXT("Model can reconnect after preview ended"),
                Display.Begin(World, 15, ++Epoch, EMtoUCharacterSpace::BindingOrigin, Targets));
            break;
        case 26:
            TickNativeComparison(17.0);
            Submit(2, 7);
            break;
        case 27:
            Test.TestTrue(TEXT("a new Model session displays the original garment"),
                Display.GetLastApplied() && Display.GetLastApplied()->Group.Generation == 2
                && Main->IsPoseDisplayActive() && !Main->ShouldTickIfViewportsOnly()
                && FirstDisplay->GetAnimInstance() != ComparisonGraph);
            VerifyDisplay(*FirstDisplay);
            Display.End();
            break;
        default:
            break;
        }
    }

    double Height(const USkeletalMeshComponent* Component, int32 Variant) const
    {
        return (Variant % 2 == 0 ? -1.0 : 1.0) * (Component == SecondDisplay ? -21.0 : 25.0);
    }

    float Morph(const USkeletalMeshComponent* Component, int32 Variant) const
    {
        return Variant * (Component == SecondDisplay ? 0.12f : 0.1f);
    }

    void SetNaturalPartPose()
    {
        PartDisplay->SetAnimInstanceClass(UMtoUPoseAnimInstance::StaticClass());
        NaturalPartGraph = CastChecked<UMtoUPoseAnimInstance>(PartDisplay->GetAnimInstance());
        PartDisplay->SetUpdateAnimationInEditor(true);
        PartDisplay->SetComponentTickEnabled(true);
        PartDisplay->bEnableUpdateRateOptimizations = true;
        auto PartPose = MakeShared<FMtoUDisplayBonePose>();
        PartPose->MeshBones.Add(0);
        PartPose->Locals.Add(PartDisplay->GetSkeletalMeshAsset()->GetRefSkeleton().GetRefBonePose()[0]);
        PartPose->Locals[0].AddToTranslation(FVector(0, 0, 9.0 / Scale));
        NaturalPartGraph->SetPose(MoveTemp(PartPose));
        PartDisplay->SetMorphTarget(WidthMorph, 0.18f);
        PartDisplay->TickAnimation(0, false);
        PartDisplay->RefreshBoneTransforms();
        NaturalPartRoot = PartDisplay->GetComponentSpaceTransforms()[0];
    }

    void TickNativeComparison(double Offset)
    {
        auto Pose = MakeShared<FMtoUDisplayBonePose>();
        Pose->MeshBones.Add(0);
        Pose->Locals.Add(FirstDisplay->GetSkeletalMeshAsset()->GetRefSkeleton().GetRefBonePose()[0]);
        Pose->Locals[0].AddToTranslation(FVector(0, 0, Offset / Scale));
        const FTransform Expected = Pose->Locals[0];
        ComparisonGraph->SetPose(MoveTemp(Pose));
        Main->Tick(1.0f / 60.0f);
        Test.TestTrue(TEXT("the original garment evaluates the next native pose with no incoming group"),
            Main->GetModelFollowerComponent()->GetBoneTransform(0, FTransform::Identity).Equals(Expected, 0.0001));
    }

    void VerifyDisplay(const USkeletalMeshComponent& Component)
    {
        const double Z = Component.GetComponentSpaceTransforms()[0].GetTranslation().Z
            - Component.GetSkeletalMeshAsset()->GetRefSkeleton().GetRefBonePose()[0].GetTranslation().Z;
        Test.TestTrue(TEXT("the real game-thread bone remains on the complete group at world tick end"),
            FMath::IsNearlyEqual(Z * Scale, Height(&Component, Visible), 0.0001));
        Test.TestEqual(TEXT("the actual non-registered mesh Morph remains on the complete group"),
            Weight(Component, WidthMorph), Morph(&Component, Visible));
    }

    void VerifyOriginalPart(const TCHAR* Scenario)
    {
        Test.TestTrue(*FString::Printf(TEXT("%s restores the part's own animation and editor tick settings"), Scenario),
            PartDisplay->GetAnimInstance() == NaturalPartGraph && PartDisplay->GetUpdateAnimationInEditor()
            && PartDisplay->IsComponentTickEnabled() && PartDisplay->bEnableUpdateRateOptimizations);
        Test.TestTrue(*FString::Printf(TEXT("%s restores the part's displayed bone and Morph"), Scenario),
            PartDisplay->GetComponentSpaceTransforms()[0].Equals(NaturalPartRoot, 0.0001)
            && Weight(*PartDisplay, WidthMorph) == 0.18f);
    }

    void ReadBack()
    {
        if (Stage == 17)
        {
            Test.TestFalse(TEXT("first application interrupted after the primary evaluated"), PartDisplay->IsRegistered());
            Test.TestTrue(TEXT("rollback releases the unregistered part's animation immediately"),
                PartDisplay->GetAnimInstance() == NaturalPartGraph);
        }
        const int32 ExpectedSuccesses = Stage < 3 ? 1 : Stage < 6 ? 2 : Stage < 12 ? 3
            : Stage < 15 ? 4 : Stage < 19 ? 5 : Stage < 20 ? 6 : Stage < 21 ? 7 : Stage < 22 ? 8
            : Stage < 24 ? 9 : Stage < 26 ? 10 : 11;
        Test.TestEqual(TEXT("successful applications advance exactly once per complete group"), Successes, ExpectedSuccesses);
        if (Stage == 1)
        {
            Test.TestTrue(TEXT("rollback was triggered after a real first-component finalization"), bInterrupted);
        }
        if (Stage < 11)
        {
            VerifyDisplay(*FirstDisplay);
            VerifyDisplay(*SecondDisplay);
            VerifyDisplay(*PartDisplay);
        }
        else if (Stage >= 12 && Stage <= 15)
        {
            VerifyDisplay(*FirstDisplay);
            VerifyDisplay(*PartDisplay);
            USkeletalMeshComponent* Follower = Main->GetModelFollowerComponent();
            Test.TestTrue(TEXT("original garment uses actual generated leader bone"),
                Follower->GetBoneTransform(0, FTransform::Identity).Equals(
                    FirstDisplay->GetComponentSpaceTransforms()[0], 0.0001));
            Test.TestEqual(TEXT("follower applies its own mesh-only Morph"), Weight(*Follower, FollowerMorph), 0.55f);
            Test.TestEqual(TEXT("follower applies the group's own shared Morph value, including omission"),
                Weight(*Follower, WidthMorph), Stage == 15 ? 0.0f : Morph(Follower, Visible));
        }
        if (bUseLodPart && Stage == 6)
        {
            const int32 Bone = PartDisplay->GetBoneIndex(PartBoneName);
            const TArray<FTransform>& Bones = PartDisplay->GetComponentSpaceTransforms();
            const TArray<FTransform>& Reference = PartDisplay->GetSkeletalMeshAsset()->GetRefSkeleton().GetRefBonePose();
            Test.TestTrue(TEXT("LOD1 uses the part-only bone with its own animated component-space movement"),
                PartDisplay->GetPredictedLODLevel() == 1 && Bones.IsValidIndex(Bone) && Reference.IsValidIndex(Bone)
                && FMath::IsNearlyEqual(
                    (Bones[Bone].GetTranslation().Z - (Reference[Bone] * Bones[0]).GetTranslation().Z) * Scale,
                    6.0, 0.0001));
        }
        CaptureStage = Stage;
        CaptureVariant = Visible;
        ++Stage;
        if (Stage == 28)
        {
            bDone = true;
        }
    }

    void VerifyPixels(const FImage& Image)
    {
        if (CaptureStage == 11 || CaptureStage > 15)
        {
            return;
        }
        const int32 Width = Image.SizeX;
        const int32 Height = Image.SizeY;
        const TArrayView64<const FColor> Pixels = Image.AsBGRA8();
        const bool bTwoActors = CaptureStage < 11;
        for (int32 Half = 0; Half < (bTwoActors ? 2 : 1); ++Half)
        {
            TArray<FIntRect> Silhouettes;
            FIntRect* Open = nullptr;
            for (int32 Y = 0; Y < Height; ++Y)
            {
                int32 Left = Width;
                int32 Right = INDEX_NONE;
                for (int32 X = Half * Width / 2; X < (Half + 1) * Width / 2; ++X)
                {
                    const FColor Color = Pixels[Y * Width + X];
                    if (FMath::Max3(Color.R, Color.G, Color.B) > 40)
                    {
                        Left = FMath::Min(Left, X);
                        Right = FMath::Max(Right, X);
                    }
                }
                if (Right == INDEX_NONE)
                {
                    Open = nullptr;
                }
                else if (Open)
                {
                    Open->Min.X = FMath::Min(Open->Min.X, Left);
                    Open->Max.X = FMath::Max(Open->Max.X, Right + 1);
                    Open->Max.Y = Y + 1;
                }
                else
                {
                    Open = &Silhouettes.Add_GetRef(FIntRect(Left, Y, Right + 1, Y + 1));
                }
            }
            if (!Test.TestEqual(*FString::Printf(TEXT("frame %d half %d rendered component count"), CaptureStage, Half),
                Silhouettes.Num(), Half == 0 ? 2 : 1))
            {
                continue;
            }
            for (int32 Index = 0; Index < Silhouettes.Num(); ++Index)
            {
                const USkeletalMeshComponent* Component = Half == 1 ? SecondDisplay
                    : Index == 0 ? PartDisplay : FirstDisplay;
                const float Weight = CaptureStage == 15 && Component == FirstDisplay ? 0.0f : Morph(Component, CaptureVariant);
                const double Expected = 36.0 * (1.0 + 0.8 * Weight) * Width / 230.0;
                const double PartOffset = Component == PartDisplay
                    ? 44.0 + (bUseLodPart && CaptureStage >= 6 ? 6.0 : 0.0) : 0.0;
                const double ExpectedCenterY = Height / 2.0
                    - (this->Height(Component, CaptureVariant) + PartOffset - 18.0) * Width / 230.0;
                const double ObservedCenterY = (Silhouettes[Index].Min.Y + Silhouettes[Index].Max.Y) / 2.0;
                Test.TestTrue(*FString::Printf(
                    TEXT("frame %d half %d display %d shows this group's bone position in the same rendered frame (actual %.2f expected %.2f)"),
                    CaptureStage, Half, Index, ObservedCenterY, ExpectedCenterY),
                    FMath::Abs(ObservedCenterY - ExpectedCenterY) <= 2.0);
                Test.TestTrue(*FString::Printf(
                    TEXT("frame %d half %d display %d shows this group's Morph in the same rendered frame (actual %d expected %.2f)"),
                    CaptureStage, Half, Index, Silhouettes[Index].Width(), Expected),
                    FMath::Abs(Silhouettes[Index].Width() - Expected) <= 2.0);
            }
        }
    }

    void Render()
    {
        if (!Camera || CaptureStage == INDEX_NONE || CaptureStage > 15 || CaptureStage == LastCapturedStage)
        {
            return;
        }
        LastCapturedStage = CaptureStage;
        auto* Capture = Camera->GetCaptureComponent2D();
        Capture->CaptureScene();
        if (bUseLodPart && CaptureStage >= 6)
        {
            int32 RenderedLOD = INDEX_NONE;
            const FSkeletalMeshObject* MeshObject = PartDisplay->GetMeshObject();
            ENQUEUE_RENDER_COMMAND(MtoUReadRenderedLOD)([&RenderedLOD, MeshObject](FRHICommandListImmediate&)
            {
                if (MeshObject)
                {
                    RenderedLOD = MeshObject->GetLOD();
                }
            });
            FlushRenderingCommands();
            Test.TestEqual(*FString::Printf(TEXT("frame %d render object uses LOD1"), CaptureStage), RenderedLOD, 1);
            if (CaptureStage == 6 || CaptureStage == 12)
            {
                Test.TestEqual(TEXT("the mesh retains its actual sample Morph through render submission"),
                    Weight(*PartDisplay, WidthMorph), Morph(PartDisplay, CaptureVariant));
                const USkeletalMesh* Mesh = PartDisplay->GetSkeletalMeshAsset();
                const UMorphTarget* Target = Mesh->FindMorphTarget(WidthMorph);
                const TArray<FMorphTargetLODModel>& LODModels = Target->GetMorphLODModels();
                Test.TestTrue(TEXT("the mesh contains LOD1 Morph deltas"),
                    LODModels.IsValidIndex(1) && !LODModels[1].Vertices.IsEmpty());
                Test.AddInfo(FString::Printf(TEXT("frame %d submitted game-thread Morph %.4f and LOD1 GPU Morph count %u"),
                    CaptureStage, Weight(*PartDisplay, WidthMorph),
                    Mesh->GetResourceForRendering()->LODRenderData[1].MorphTargetVertexInfoBuffers.GetNumMorphs()));
            }
        }
        FImage Image;
        TArray64<uint8> Bytes;
        if (Test.TestTrue(TEXT("render the final frame to PNG"),
            FImageUtils::GetRenderTargetImage(Capture->TextureTarget, Image)
            && FImageUtils::CompressImage(Bytes, TEXT("png"), Image)
            && FFileHelper::SaveArrayToFile(Bytes, *FPaths::Combine(Evidence,
                CaptureStage == 15 ? TEXT("regression-follower.png") : *FString::Printf(TEXT("frame-%02d.png"), CaptureStage)))))
        {
            VerifyPixels(Image);
        }
    }

    FAutomationTestBase& Test;
    UWorld& World;
    double Started;
    FMtoUPoseDisplay Display;
    AMtoULiveLinkActor* Main = nullptr;
    AMtoULiveLinkActor* Second = nullptr;
    UMtoULiveLinkBinding* MainBinding = nullptr;
    USkeletalMeshComponent* FirstDisplay = nullptr;
    USkeletalMeshComponent* SecondDisplay = nullptr;
    USkeletalMeshComponent* PartDisplay = nullptr;
    UMtoUPoseAnimInstance* NaturalGraph = nullptr;
    UMtoUPoseAnimInstance* NaturalPartGraph = nullptr;
    UMtoUPoseAnimInstance* ComparisonGraph = nullptr;
    UAnimInstance* RefreshOriginalGraph = nullptr;
    UAnimInstance* NaturalPost = nullptr;
    ASceneCapture2D* Camera = nullptr;
    TArray<FMtoUDisplayObject> Targets;
    FTransform NaturalRoot;
    FTransform NaturalPartRoot;
    FDelegateHandle WorldEnd;
    FDelegateHandle EndFrame;
    FDelegateHandle Failure;
    FString Evidence;
    FString LastReason;
    double Scale = 1.0;
    uint64 Epoch = 1;
    uint64 LastDrivenFrame = 0;
    int32 Stage = 0;
    int32 CaptureStage = INDEX_NONE;
    int32 CaptureVariant = 0;
    int32 LastCapturedStage = INDEX_NONE;
    int32 Successes = 0;
    int32 Visible = 0;
    bool bUseLodPart = false;
    bool bOmitFollowerWidth = false;
    bool bDefer = false;
    bool bInterrupted = false;
    bool bDone = false;
};

DEFINE_LATENT_AUTOMATION_COMMAND_ONE_PARAMETER(FWaitForMtoUDisplay, TSharedPtr<FDisplayRun>, Run);
bool FWaitForMtoUDisplay::Update()
{
    return Run->Finished();
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUDisplayGroupTest, "MtoULiveLink.Display.CompleteEditorWorldGroup",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUDisplayGroupTest::RunTest(const FString& Parameters)
{
    UWorld* World = GEditor->GetEditorWorldContext().World();
    if (!TestTrue(TEXT("a normal Editor World is available"), World && World->WorldType == EWorldType::Editor))
    {
        return false;
    }
    ADD_LATENT_AUTOMATION_COMMAND(FWaitForMtoUDisplay(MakeShared<FDisplayRun>(*this, *World)));
    return true;
}

#endif
