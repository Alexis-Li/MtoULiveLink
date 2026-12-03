// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoULiveLinkFactories.h"
#include "MtoULiveLinkPreview.h"
#include "MtoULiveLinkPreviewDetail.h"
#include "MtoULiveLinkEditorTestFixtures.h"

#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkBinding.h"
#include "MtoULinkage.h"
#include "MtoUBackgroundUpdates.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformApplicationMisc.h"
#include "Misc/App.h"
#include "Misc/CoreDelegates.h"
#include "Editor/EditorPerformanceSettings.h"

#include "Animation/AnimCurveMetadata.h"
#include "Animation/MorphTarget.h"
#include "AssetCompilingManager.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Components/PoseableMeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicVertexSkinWeightsAttribute.h"
#include "DynamicMeshEditor.h"
#include "Editor.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GeometryScript/GeometryScriptTypes.h"
#include "GeometryScript/MeshAssetFunctions.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/OutputDeviceNull.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/SecureHash.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/GarbageCollection.h"
#include "Misc/PackageName.h"
#include "PropertyEditorModule.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "SkeletalMeshAttributes.h"
#include "StaticMeshAttributes.h"
#include "Subsystems/ImportSubsystem.h"
#include "Subsystems/PlacementSubsystem.h"
#include "Tests/EnsureScope.h"
#include "UDynamicMesh.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

// Editor-private bridge for the Refresh-during-session integration test
// (Issue #39): real Live Link source negotiation plus public RefreshActor.
// Only this test includes the Runtime Private source; production code
// never does.
#include "MtoULiveLinkSource.h"

#include "Engine/Engine.h"
#include "Features/IModularFeatures.h"
#include "HAL/PlatformProcess.h"
#include "ILiveLinkClient.h"
#include "IPAddress.h"
#include "LevelEditorViewport.h"
#include "LiveLinkInstance.h"
#include "Roles/LiveLinkAnimationRole.h"
#include "Roles/LiveLinkAnimationTypes.h"
#include "ReferenceSkeleton.h"
#include "SocketSubsystem.h"
#include "Sockets.h"
#include "Input/Reply.h"
#include "Misc/ScopeExit.h"
#include "MtoULiveLinkActorDetails.h"

#include <limits>

// Deterministic observation for the Refresh-ends-session critical window
// (Issue #39). Reads Game Thread session state without disturbing it, so the
// test can prove the synchronous publish gate refuses old items while the
// worker still serves the replaced session. Only this test uses it.
class FMtoURefreshEndsSessionTestAccess
{
public:
    static uint64 Session(const FMtoULiveLinkSource& Source)
    {
        return Source.GameThreadSession;
    }
    static bool IsWorkerCurrent(const FMtoULiveLinkSource& Source, uint64 SessionId)
    {
        return Source.IsCurrentSession(SessionId);
    }
    static bool IsPublishable(FMtoULiveLinkSource& Source, uint64 SessionId)
    {
        return Source.IsSessionPublishableOnGameThread(SessionId);
    }
    static bool HasPendingLiveFrame(const FMtoULiveLinkSource& Source)
    {
        FScopeLock Lock(&Source.PendingMutex);
        return Source.PendingFrame.IsSet();
    }
    static int32 PendingCacheCommandCount(const FMtoULiveLinkSource& Source)
    {
        return Source.GetPendingCacheCommandCount();
    }
    static EMtoUCacheState CacheState(const FMtoULiveLinkSource& Source)
    {
        return Source.GetCacheSessionState();
    }
};

namespace
{
UStaticMesh* MakePreview(
    USkeletalMesh& Driver,
    UObject& Outer,
    bool bLocalRetopology = false,
    bool bDoubleLayer = false,
    bool bRemovePositiveXSurface = false,
    bool bMisaligned = false)
{
    UDynamicMesh* DynamicMesh = NewObject<UDynamicMesh>(&Outer);
    FGeometryScriptCopyMeshFromAssetOptions ReadOptions;
    FGeometryScriptMeshReadLOD ReadLOD;
    ReadLOD.LODType = EGeometryScriptLODType::SourceModel;
    EGeometryScriptOutcomePins ReadOutcome = EGeometryScriptOutcomePins::Failure;
    UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(
        &Driver, DynamicMesh, ReadOptions, ReadLOD, ReadOutcome);
    if (ReadOutcome != EGeometryScriptOutcomePins::Success)
    {
        return nullptr;
    }
    if (bMisaligned)
    {
        DynamicMesh->EditMesh([](UE::Geometry::FDynamicMesh3& Mesh)
        {
            const double Offset = Mesh.GetBounds().DiagonalLength() * 2.0;
            for (const int32 VertexID : Mesh.VertexIndicesItr())
            {
                Mesh.SetVertex(VertexID,
                    Mesh.GetVertex(VertexID) + FVector3d(Offset, 0.0, 0.0));
            }
        });
    }
    if (bRemovePositiveXSurface)
    {
        DynamicMesh->EditMesh([](UE::Geometry::FDynamicMesh3& Mesh)
        {
            const double CenterX = Mesh.GetBounds().Center().X;
            TArray<int32> TrianglesToRemove;
            for (const int32 TriangleID : Mesh.TriangleIndicesItr())
            {
                const UE::Geometry::FIndex3i Triangle = Mesh.GetTriangle(TriangleID);
                if (Mesh.GetVertex(Triangle.A).X > CenterX
                    || Mesh.GetVertex(Triangle.B).X > CenterX
                    || Mesh.GetVertex(Triangle.C).X > CenterX)
                {
                    TrianglesToRemove.Add(TriangleID);
                }
            }
            for (const int32 TriangleID : TrianglesToRemove)
            {
                Mesh.RemoveTriangle(TriangleID);
            }
        });
    }
    if (bLocalRetopology)
    {
        DynamicMesh->EditMesh([bDoubleLayer](UE::Geometry::FDynamicMesh3& Mesh)
        {
            for (const int32 TriangleID : Mesh.TriangleIndicesItr())
            {
                UE::Geometry::FDynamicMesh3::FPokeTriangleInfo PokeInfo;
                Mesh.PokeTriangle(TriangleID, PokeInfo);
                break;
            }
            if (bDoubleLayer)
            {
                const UE::Geometry::FDynamicMesh3 OuterLayer(Mesh);
                UE::Geometry::FDynamicMeshEditor Editor(&Mesh);
                UE::Geometry::FMeshIndexMappings Mappings;
                Editor.AppendMesh(
                    &OuterLayer,
                    Mappings,
                    [](int32, const FVector3d& Position) { return Position * 0.9; },
                    nullptr,
                    true);
            }
        });
    }

    UStaticMesh* Preview = NewObject<UStaticMesh>(&Outer, NAME_None, RF_Transient);
    FGeometryScriptCopyMeshToAssetOptions WriteOptions;
    WriteOptions.bEmitTransaction = false;
    WriteOptions.bReplaceMaterials = true;
    for (const FSkeletalMaterial& Material : Driver.GetMaterials())
    {
        WriteOptions.NewMaterials.Add(Material.MaterialInterface);
        WriteOptions.NewMaterialSlotNames.Add(Material.MaterialSlotName);
    }
    FGeometryScriptMeshWriteLOD WriteLOD;
    EGeometryScriptOutcomePins WriteOutcome = EGeometryScriptOutcomePins::Failure;
    UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshToStaticMesh(
        DynamicMesh, Preview, WriteOptions, WriteLOD, WriteOutcome, false);
    return WriteOutcome == EGeometryScriptOutcomePins::Success ? Preview : nullptr;
}

enum class EMtoUCorpusVariant : uint8
{
    SameTopology,
    LocalRetopology,
    DoubleLayerSeams,
    Misaligned,
    /** Whole-surface shift by 0.1% of the diagonal: aligned but nonzero distances. */
    SmallMisalignment
};

UStaticMesh* MakeCorpusPreview(
    USkeletalMesh& Driver,
    UStaticMesh* BasePreview,
    UObject& Outer,
    EMtoUCorpusVariant Variant)
{
    const bool bFullCharacterFixture = BasePreview != nullptr;
    UDynamicMesh* DynamicMesh = NewObject<UDynamicMesh>(&Outer);
    FGeometryScriptCopyMeshFromAssetOptions ReadOptions;
    ReadOptions.bApplyBuildSettings = false;
    ReadOptions.bRequestTangents = true;
    FGeometryScriptMeshReadLOD ReadLOD;
    ReadLOD.LODType = EGeometryScriptLODType::SourceModel;
    EGeometryScriptOutcomePins ReadOutcome = EGeometryScriptOutcomePins::Failure;
    if (BasePreview)
    {
        UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromStaticMeshV2(
            BasePreview, DynamicMesh, ReadOptions, ReadLOD, ReadOutcome, false);
    }
    else
    {
        UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(
            &Driver, DynamicMesh, ReadOptions, ReadLOD, ReadOutcome);
    }
    if (ReadOutcome != EGeometryScriptOutcomePins::Success)
    {
        return nullptr;
    }

    DynamicMesh->EditMesh([Variant, bFullCharacterFixture](UE::Geometry::FDynamicMesh3& Mesh)
    {
        switch (Variant)
        {
        case EMtoUCorpusVariant::Misaligned:
        {
            const double Offset = Mesh.GetBounds().DiagonalLength() * 2.0;
            for (const int32 VertexID : Mesh.VertexIndicesItr())
            {
                Mesh.SetVertex(VertexID,
                    Mesh.GetVertex(VertexID) + FVector3d(Offset, 0.0, 0.0));
            }
            break;
        }
        case EMtoUCorpusVariant::SmallMisalignment:
        {
            const double Offset = Mesh.GetBounds().DiagonalLength() * 0.001;
            for (const int32 VertexID : Mesh.VertexIndicesItr())
            {
                Mesh.SetVertex(VertexID,
                    Mesh.GetVertex(VertexID) + FVector3d(0.0, 0.0, Offset));
            }
            break;
        }
        case EMtoUCorpusVariant::LocalRetopology:
        case EMtoUCorpusVariant::DoubleLayerSeams:
        {
            if (Variant == EMtoUCorpusVariant::LocalRetopology
                && bFullCharacterFixture)
            {
                for (const int32 EdgeID : Mesh.EdgeIndicesItr())
                {
                    if (!Mesh.IsBoundaryEdge(EdgeID))
                    {
                        UE::Geometry::FDynamicMesh3::FEdgeFlipInfo FlipInfo;
                        if (Mesh.FlipEdge(EdgeID, FlipInfo)
                            == UE::Geometry::EMeshResult::Ok)
                        {
                            break;
                        }
                    }
                }
                break;
            }
            UE::Geometry::FDynamicMesh3::FPokeTriangleInfo PokeInfo;
            for (const int32 TriangleID : Mesh.TriangleIndicesItr())
            {
                Mesh.PokeTriangle(TriangleID, PokeInfo);
                break;
            }
            if (Variant == EMtoUCorpusVariant::DoubleLayerSeams)
            {
                const UE::Geometry::FDynamicMesh3 OuterLayer(Mesh);
                UE::Geometry::FDynamicMeshEditor Editor(&Mesh);
                UE::Geometry::FMeshIndexMappings Mappings;
                Editor.AppendMesh(
                    &OuterLayer,
                    Mappings,
                    [](int32, const FVector3d& Position) { return Position * 0.9; },
                    nullptr,
                    true);
            }
            break;
        }
        default:
            break;
        }
    });

    UStaticMesh* Preview = NewObject<UStaticMesh>(&Outer, NAME_None, RF_Transient);
    FGeometryScriptCopyMeshToAssetOptions WriteOptions;
    WriteOptions.bEmitTransaction = false;
    WriteOptions.bReplaceMaterials = true;
    if (BasePreview)
    {
        for (const FStaticMaterial& Material : BasePreview->GetStaticMaterials())
        {
            WriteOptions.NewMaterials.Add(Material.MaterialInterface);
            WriteOptions.NewMaterialSlotNames.Add(Material.MaterialSlotName);
        }
    }
    else
    {
        for (const FSkeletalMaterial& Material : Driver.GetMaterials())
        {
            WriteOptions.NewMaterials.Add(Material.MaterialInterface);
            WriteOptions.NewMaterialSlotNames.Add(Material.MaterialSlotName);
        }
    }
    FGeometryScriptMeshWriteLOD WriteLOD;
    EGeometryScriptOutcomePins WriteOutcome = EGeometryScriptOutcomePins::Failure;
    UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshToStaticMesh(
        DynamicMesh, Preview, WriteOptions, WriteLOD, WriteOutcome, false);
    return WriteOutcome == EGeometryScriptOutcomePins::Success ? Preview : nullptr;
}

bool AddUniformMorph(USkeletalMesh& Driver, FName Name, const FVector3f& PositionDelta)
{
    FSkeletalMeshModel* ImportedModel = Driver.GetImportedModel();
    if (!ImportedModel || !ImportedModel->LODModels.IsValidIndex(0))
    {
        return false;
    }

    const FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[0];
    TArray<FMorphTargetDelta> Deltas;
    Deltas.Reserve(LODModel.NumVertices);
    for (uint32 VertexIndex = 0; VertexIndex < LODModel.NumVertices; ++VertexIndex)
    {
        FMorphTargetDelta& Delta = Deltas.AddDefaulted_GetRef();
        Delta.SourceIdx = VertexIndex;
        Delta.PositionDelta = PositionDelta;
    }
    UMorphTarget* Morph = NewObject<UMorphTarget>(
        &Driver, Name, RF_Transient);
    Morph->PopulateDeltas(Deltas, 0, LODModel.Sections, false, false, 0.0f);
    return Driver.RegisterMorphTarget(Morph, false);
}

bool AddPositiveXMorph(USkeletalMesh& Driver, FName Name, const FVector3f& PositionDelta)
{
    FSkeletalMeshModel* ImportedModel = Driver.GetImportedModel();
    const FMeshDescription* Description = Driver.GetMeshDescription(0);
    if (!ImportedModel || !ImportedModel->LODModels.IsValidIndex(0) || !Description)
    {
        return false;
    }

    const TVertexAttributesConstRef<FVector3f> Positions = Description->GetVertexPositions();
    float MinX = TNumericLimits<float>::Max();
    float MaxX = TNumericLimits<float>::Lowest();
    for (const FVertexID VertexID : Description->Vertices().GetElementIDs())
    {
        MinX = FMath::Min(MinX, Positions[VertexID].X);
        MaxX = FMath::Max(MaxX, Positions[VertexID].X);
    }
    const float CenterX = (MinX + MaxX) * 0.5f;

    const FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[0];
    TArray<FMorphTargetDelta> Deltas;
    for (uint32 VertexIndex = 0; VertexIndex < LODModel.NumVertices; ++VertexIndex)
    {
        if (!LODModel.MeshToImportVertexMap.IsValidIndex(VertexIndex))
        {
            return false;
        }
        const FVertexID PointID(LODModel.MeshToImportVertexMap[VertexIndex]);
        if (Description->Vertices().IsValid(PointID) && Positions[PointID].X > CenterX)
        {
            FMorphTargetDelta& Delta = Deltas.AddDefaulted_GetRef();
            Delta.SourceIdx = VertexIndex;
            Delta.PositionDelta = PositionDelta;
        }
    }
    UMorphTarget* Morph = NewObject<UMorphTarget>(&Driver, Name, RF_Transient);
    Morph->PopulateDeltas(Deltas, 0, LODModel.Sections, false, false, 0.0f);
    return !Deltas.IsEmpty() && Driver.RegisterMorphTarget(Morph, false);
}

USkeletalMesh* MakeMorphDriver(UObject& Outer, bool bSplitMissingSurface = false)
{
    USkeletalMesh* Base = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    USkeletalMesh* Driver = nullptr;
    if (Base && bSplitMissingSurface)
    {
        UDynamicMesh* Source = NewObject<UDynamicMesh>(&Outer);
        FGeometryScriptCopyMeshFromAssetOptions ReadOptions;
        FGeometryScriptMeshReadLOD ReadLOD;
        ReadLOD.LODType = EGeometryScriptLODType::SourceModel;
        EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
        UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(
            Base, Source, ReadOptions, ReadLOD, Outcome);
        if (Outcome == EGeometryScriptOutcomePins::Success)
        {
            Source->EditMesh([](UE::Geometry::FDynamicMesh3& Mesh)
            {
                const double CenterX = Mesh.GetBounds().Center().X;
                for (const int32 TriangleID : Mesh.TriangleIndicesItr())
                {
                    const UE::Geometry::FIndex3i Triangle = Mesh.GetTriangle(TriangleID);
                    const bool bPositiveX = Mesh.GetVertex(Triangle.A).X > CenterX
                        || Mesh.GetVertex(Triangle.B).X > CenterX
                        || Mesh.GetVertex(Triangle.C).X > CenterX;
                    Mesh.SetTriangleGroup(TriangleID, bPositiveX ? 1 : 0);
                }
            });
            Driver = MtoUEditorTest::WriteTransientDriver(
                Outer, *Base, Source->GetMeshRef(),
                {FName(TEXT("MaterialSlot")), FName(TEXT("NoMatchingSurface"))});
        }
    }
    else if (Base)
    {
        Driver = DuplicateObject<USkeletalMesh>(Base, &Outer);
    }
    if (!Driver
        || !AddUniformMorph(*Driver, FName(TEXT("Corrective")), FVector3f(2.0f, 0.0f, 0.0f))
        || !AddUniformMorph(*Driver, FName(TEXT("CorrectiveNegative")), FVector3f(-2.0f, 0.0f, 0.0f))
        || !AddUniformMorph(*Driver, FName(TEXT("Left")), FVector3f(0.0f, 1.5f, 0.0f))
        || !AddUniformMorph(*Driver, FName(TEXT("Right")), FVector3f(0.0f, -1.5f, 0.0f))
        || !AddUniformMorph(*Driver, FName(TEXT("Stress")), FVector3f(0.0f, 0.0f, 0.75f)))
    {
        return nullptr;
    }
    Driver->InitMorphTargets();
    return Driver;
}
}

// Issue #48 redesign: the Details panel presents one unified status through
// the actor's public state and its existing Refresh/Delete/Display actions.
// The status vocabulary is asserted through that readout instead of through
// control text snapshots.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUDetailsNegativeSourceFrameTest,
    "MtoULiveLink.Editor.DetailsNegativeSourceFrame",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUDetailsNegativeSourceFrameTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUCachePlaybackView View;
    View.bConnected = true;
    View.State = EMtoUCacheState::Ready;
    View.StartFrame = -1;
    View.EndFrame = -1;
    View.FrameCount = 1;
    View.Fps = 24.0;
    TestTrue(TEXT("unplayed single frame shows no applied frame"),
        FMtoULiveLinkActorDetails::FormatCacheSummary(View).ToString()
            .Contains(TEXT("当前已应用帧 —")));
    View.State = EMtoUCacheState::Completed;
    View.bHasAppliedSourceFrame = true;
    View.CurrentSourceFrame = -1;
    View.AppliedFrames = 1;
    TestTrue(TEXT("completed -1 source frame is displayed"),
        FMtoULiveLinkActorDetails::FormatCacheSummary(View).ToString()
            .Contains(TEXT("当前已应用帧 -1")));

    View.StartFrame = -2;
    View.EndFrame = 0;
    View.FrameCount = 3;
    View.State = EMtoUCacheState::Stopped;
    View.CurrentSourceFrame = -2;
    TestTrue(TEXT("stopped negative source frame is displayed"),
        FMtoULiveLinkActorDetails::FormatCacheSummary(View).ToString()
            .Contains(TEXT("源帧 -2–0 · 24 fps · 当前已应用帧 -2")));
    View.State = EMtoUCacheState::Playing;
    View.AppliedFrames = 0;
    TestTrue(TEXT("replay before a new tick still shows held pose"),
        FMtoULiveLinkActorDetails::FormatCacheSummary(View).ToString()
            .Contains(TEXT("当前已应用帧 -2")));
    View.CurrentSourceFrame = -1;
    View.AppliedFrames = 2;
    TestTrue(TEXT("negative source frame -1 is displayed mid-range"),
        FMtoULiveLinkActorDetails::FormatCacheSummary(View).ToString()
            .Contains(TEXT("当前已应用帧 -1")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUDetailsInteractiveStateTextTest,
    "MtoULiveLink.Editor.DetailsInteractiveStateText",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUDetailsInteractiveStateTextTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FMtoUCachePlaybackView View;
    View.bConnected = true;
    View.StartFrame = 1;
    View.EndFrame = 24;
    View.FrameCount = 24;
    View.Fps = 30.0;

    View.State = EMtoUCacheState::Playing;
    View.CurrentSourceFrame = 7;
    View.bHasAppliedSourceFrame = true;
    View.AppliedFrames = 7;
    TestTrue(TEXT("playing names its own state"),
        FMtoULiveLinkActorDetails::FormatCacheState(View).ToString()
            .Contains(TEXT("正在播放")));

    View.bLoopEnabled = true;
    View.LoopRound = 1;
    TestTrue(TEXT("a looping attempt names its round"),
        FMtoULiveLinkActorDetails::FormatCacheState(View).ToString()
            .Contains(TEXT("正在循环播放（第 2 轮）")));
    View.bLoopEnabled = false;
    View.LoopRound = 0;

    View.State = EMtoUCacheState::Paused;
    TestTrue(TEXT("pause names the held source frame"),
        FMtoULiveLinkActorDetails::FormatCacheState(View).ToString()
            .Contains(TEXT("已暂停于源帧 7，姿势保留")));
    View.bPositionedBySeek = true;
    View.CurrentSourceFrame = 12;
    TestTrue(TEXT("a seek names its target and stays paused"),
        FMtoULiveLinkActorDetails::FormatCacheState(View).ToString()
            .Contains(TEXT("已定位到源帧 12，已暂停")));
    View.bPositionedBySeek = false;
    View.bHasAppliedSourceFrame = false;
    TestTrue(TEXT("a pause before its first pose still reads as paused"),
        FMtoULiveLinkActorDetails::FormatCacheState(View).ToString()
            .Contains(TEXT("已暂停，姿势保留")));
    View.bHasAppliedSourceFrame = true;

    View.State = EMtoUCacheState::Stopped;
    TestTrue(TEXT("stop keeps its own state"),
        FMtoULiveLinkActorDetails::FormatCacheState(View).ToString()
            .Contains(TEXT("已停止，缓存保留")));
    View.State = EMtoUCacheState::Completed;
    TestTrue(TEXT("completion keeps its own state"),
        FMtoULiveLinkActorDetails::FormatCacheState(View).ToString()
            .Contains(TEXT("已结束，停在最后一帧")));
    View.State = EMtoUCacheState::Ready;
    TestTrue(TEXT("ready keeps its own state"),
        FMtoULiveLinkActorDetails::FormatCacheState(View).ToString()
            .Contains(TEXT("已就绪，等待播放")));
    View.State = EMtoUCacheState::Failed;
    TestTrue(TEXT("a failed attempt keeps its own state"),
        FMtoULiveLinkActorDetails::FormatCacheState(View).ToString()
            .Contains(TEXT("播放失败，缓存保留")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUDetailsSeekInputTest,
    "MtoULiveLink.Editor.DetailsSeekInput",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUDetailsSeekInputTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const TCHAR* InvalidInputs[] = {
        TEXT("5.5"), TEXT("5abc"), TEXT(""), TEXT("  "), TEXT("+"), TEXT("-"),
        TEXT("2147483648"), TEXT("-2147483649"), TEXT("0x5")
    };
    for (const TCHAR* Input : InvalidInputs)
    {
        int32 Frame = 123;
        TestFalse(*FString::Printf(TEXT("reject invalid seek input '%s'"), Input),
            FMtoULiveLinkActorDetails::ParseSeekSourceFrame(Input, Frame));
        TestEqual(TEXT("rejected input leaves the frame untouched"), Frame, 123);
    }

    struct FValidInput { const TCHAR* Text; int32 Frame; };
    const FValidInput ValidInputs[] = {
        {TEXT("  +5 \t"), 5}, {TEXT("-1"), -1}, {TEXT("0"), 0},
        {TEXT("2147483647"), MAX_int32}, {TEXT("-2147483648"), MIN_int32}
    };
    for (const FValidInput& Input : ValidInputs)
    {
        int32 Frame = 123;
        TestTrue(*FString::Printf(TEXT("accept integer seek input '%s'"), Input.Text),
            FMtoULiveLinkActorDetails::ParseSeekSourceFrame(Input.Text, Frame));
        TestEqual(TEXT("accepted input preserves its exact frame"), Frame, Input.Frame);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUDetailsLinkageCompactTextTest,
    "MtoULiveLink.Editor.DetailsLinkageCompactText",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUDetailsLinkageCompactTextTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // A production eval_id: sequence time, the camera path, then the whole
    // camera description without a space or '/'.
    FString Description;
    for (int32 Index = 0; Index < 60; ++Index)
    {
        Description += FString::Printf(TEXT("field_%d=%d.000000;"), Index, Index);
    }
    const FString EvalId = TEXT("Main@1392000+000//Game/Level/Story/D003/Level_D003CP6_Act01.Level_D003CP6_Act01:")
        TEXT("PersistentLevel.CineCameraActor_4.CameraComponent#") + Description + TEXT("~e3");
    const FString Shown = FMtoULiveLinkActorDetails::CompactLinkageText(
        FText::FromString(TEXT("最新完整应用时间：") + EvalId + TEXT(" · 帧 1,740"))).ToString();

    // Slate wraps only at spaces, so every run between spaces must fit; a
    // '/' inside an object path is no break opportunity.
    TArray<FString> Runs;
    Shown.ParseIntoArray(Runs, TEXT(" "));
    for (const FString& Run : Runs)
    {
        {
            TestTrue(*FString::Printf(TEXT("run '%s' fits one line"), *Run.Left(60)), Run.Len() <= 52);
        }
    }
    TestTrue(TEXT("the sequence time stays readable"), Shown.StartsWith(TEXT("最新完整应用时间：Main@1392000+000//Game/")));
    TestTrue(TEXT("the elided run keeps its end"), Shown.Contains(TEXT("…")) && Shown.Contains(TEXT(";~e3")));
    TestTrue(TEXT("text after the run is unchanged"), Shown.EndsWith(TEXT(" · 帧 1,740")));
    TestTrue(TEXT("a short text is unchanged"), FMtoULiveLinkActorDetails::CompactLinkageText(
        FText::FromString(TEXT("恢复结果：无待处理恢复"))).ToString() == TEXT("恢复结果：无待处理恢复"));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUDetailsLinkageStatusTextTest,
    "MtoULiveLink.Editor.DetailsLinkageStatusText",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUDetailsLinkageStatusTextTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FString EvalId = TEXT("Main@1392000+000//Game/Level/Cam.CameraComponent#field_0=0.000000;~e3");
    auto Status = [](const FMtoULinkageView& View, const FMtoUTimeControlView& Time)
    {
        return FMtoULiveLinkActorDetails::FormatLinkageStatus(View, Time).ToString();
    };
    // Who drives time comes from the source's merged time-control view.
    const FMtoUTimeControlView MayaTime;
    FMtoUTimeControlView CacheTime;
    CacheTime.Authority = EMtoUTimeAuthority::Cache;
    FMtoUTimeControlView HeldTime;
    HeldTime.bTakeoverHeld = true;
    FMtoUTimeControlView SequenceTime;
    SequenceTime.Authority = EMtoUTimeAuthority::Sequence;
    FMtoUTimeControlView TransitionTime = SequenceTime;
    TransitionTime.bTransitioning = true;

    // Not in linkage: one line, nothing to report.
    FMtoULinkageView Idle;
    TestEqual(TEXT("realtime reads as not linked"), Status(Idle, MayaTime), FString(TEXT("未进入联动")));
    TestTrue(TEXT("no lag row while not linked"), FMtoULiveLinkActorDetails::FormatLinkageLag(Idle).IsEmpty());
    TestTrue(TEXT("no restore row without a residual"),
        FMtoULiveLinkActorDetails::FormatLinkageRecovery(Idle).IsEmpty());
    TestTrue(TEXT("an untouched linkage adds no diagnostics"),
        FMtoULiveLinkActorDetails::FormatLinkageDiagnostics(Idle).IsEmpty());

    TestEqual(TEXT("cached playback names itself"), Status(Idle, CacheTime),
        FString(TEXT("未进入联动 · 缓存播放中")));

    FMtoULinkageView Held;
    Held.bTakeoverHeld = true;
    TestTrue(TEXT("a held takeover says how to hand it back"),
        Status(Held, HeldTime).Contains(TEXT("结束预览")));

    // In linkage and keeping up: control and mode in one line, no read-back.
    FMtoULinkageView Synced;
    Synced.Mode = TEXT("linkage");
    Synced.Control = TEXT("unreal");
    Synced.bPaired = true;
    Synced.PairedObjectId = TEXT("character");
    Synced.Identity.ModeRevision = 7;
    Synced.TargetEvalId = EvalId;
    Synced.TargetDisplayFrame = 1740.0;
    Synced.AppliedEvalId = EvalId;
    Synced.AppliedDisplayFrame = 1739.0;
    Synced.AppliedSampleSerial = 412;
    Synced.AppliedLagSeconds = 0.13;
    TestEqual(TEXT("linkage that keeps up"), Status(Synced, SequenceTime),
        FString(TEXT("镜头联动中 · Unreal 控制时间 · 同步正常")));
    TestTrue(TEXT("a small lag is not reported"), FMtoULiveLinkActorDetails::FormatLinkageLag(Synced).IsEmpty());
    for (const TCHAR* Internal : {TEXT("Main@"), TEXT("revision"), TEXT("样本"), TEXT("eval")})
    {
        TestFalse(*FString::Printf(TEXT("the status line hides '%s'"), Internal),
            Status(Synced, SequenceTime).Contains(Internal));
    }

    FMtoULinkageView Syncing = Synced;
    Syncing.AppliedEvalId.Reset();
    TestEqual(TEXT("before the first complete application"), Status(Syncing, SequenceTime),
        FString(TEXT("镜头联动中 · Unreal 控制时间 · 正在同步")));

    FMtoULinkageView Transitioning = Synced;
    Transitioning.bTransitioning = true;
    TestTrue(TEXT("a transition says to wait"),
        Status(Transitioning, TransitionTime).Contains(TEXT("请稍候")));

    // Lagging: the status says so and the lag row gives the number and what to do.
    FMtoULinkageView Lagging = Synced;
    Lagging.AppliedLagSeconds = 0.8;
    TestEqual(TEXT("a lagging linkage"), Status(Lagging, SequenceTime),
        FString(TEXT("镜头联动中 · Unreal 控制时间 · Maya 跟不上")));
    const FString Lag = FMtoULiveLinkActorDetails::FormatLinkageLag(Lagging).ToString();
    TestTrue(TEXT("the lag row names the lag"), Lag.StartsWith(TEXT("Maya 跟不上，滞后 0.8 秒")));
    TestTrue(TEXT("the lag row says what to do"), Lag.Contains(TEXT("暂停 Sequencer")));

    // An overdue target is reported from the view's own field, whatever the
    // runtime detail currently says.
    FMtoULinkageView Overdue = Synced;
    Overdue.AppliedLagSeconds = 0.1;
    Overdue.TargetOverdueSeconds = 2.4;
    Overdue.Detail = TEXT("Greeted maya-host (Maya 2024).");
    TestEqual(TEXT("an overdue target makes the status lag"), Status(Overdue, SequenceTime),
        FString(TEXT("镜头联动中 · Unreal 控制时间 · Maya 跟不上")));
    TestTrue(TEXT("an overdue target reports its wait"),
        FMtoULiveLinkActorDetails::FormatLinkageLag(Overdue).ToString().StartsWith(TEXT("Maya 跟不上，滞后 2.4 秒")));
    FMtoULinkageView WordedOverdue = Synced;
    WordedOverdue.Detail = TEXT("Not converged: target x waiting 2.40 s.");
    TestTrue(TEXT("the detail wording alone does not decide the lag row"),
        FMtoULiveLinkActorDetails::FormatLinkageLag(WordedOverdue).IsEmpty());

    // A failed restore is shown with what to do; the residual stays in the clipboard report.
    FMtoULinkageView Residual = Held;
    Residual.RecoveryResidual = TEXT("BP_SequencePlayer transform track: still muted");
    const FString Recovery = FMtoULiveLinkActorDetails::FormatLinkageRecovery(Residual).ToString();
    TestTrue(TEXT("the restore row names the failure"), Recovery.StartsWith(TEXT("[RECOVERY_REFUSED] 恢复未完成")));
    TestTrue(TEXT("the restore row says where to look"), Recovery.Contains(TEXT("复制完整诊断")));

    // Everything the group leaves out is in the diagnostics.
    const FString Diagnostics = FMtoULiveLinkActorDetails::FormatLinkageDiagnostics(Synced).ToString();
    for (const FString& Expected : {FString(TEXT("mode_revision 7")), EvalId, FString(TEXT("样本 412")),
             FString(TEXT("帧 1740")), FString(TEXT("character"))})
    {
        TestTrue(*FString::Printf(TEXT("diagnostics keep '%s'"), *Expected.Left(40)), Diagnostics.Contains(Expected));
    }
    TestTrue(TEXT("diagnostics keep the restore residual"),
        FMtoULiveLinkActorDetails::FormatLinkageDiagnostics(Residual).ToString().Contains(Residual.RecoveryResidual));

    // 进入联动 is available only while Maya drives time and no transition waits.
    FMtoULinkageView Paired;
    Paired.bPaired = true;
    TestTrue(TEXT("a paired target can enter from realtime"),
        FMtoULiveLinkActorDetails::CanEnterLinkage(Paired, MayaTime));
    TestTrue(TEXT("a held takeover can enter again"),
        FMtoULiveLinkActorDetails::CanEnterLinkage(Paired, HeldTime));
    TestFalse(TEXT("Cached Playback disables the entry"),
        FMtoULiveLinkActorDetails::CanEnterLinkage(Paired, CacheTime));
    TestFalse(TEXT("an active linkage disables the entry"),
        FMtoULiveLinkActorDetails::CanEnterLinkage(Paired, SequenceTime));
    TestFalse(TEXT("a waiting transition disables the entry"),
        FMtoULiveLinkActorDetails::CanEnterLinkage(Paired, TransitionTime));
    TestFalse(TEXT("an unpaired target cannot enter"),
        FMtoULiveLinkActorDetails::CanEnterLinkage(Idle, MayaTime));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUDetailsStatusTest,
    "MtoULiveLink.Editor.DetailsStatus",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUDetailsStatusTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UWorld* ReadoutWorld = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    AMtoULiveLinkActor* ReadoutActor = ReadoutWorld
        ? ReadoutWorld->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    TestNotNull(TEXT("Details status actor is created"), ReadoutActor);
    if (!ReadoutActor)
    {
        if (ReadoutWorld)
        {
            ReadoutWorld->DestroyWorld(false);
        }
        return false;
    }

    // Every connection state must reach the same single readout with a Chinese
    // headline of its own, a state and a next step. A state with a detail (the
    // failure behind an error) keeps that detail visible in the diagnostics; the
    // other states carry the whole status in the headline.
    static const FString SkeletonFailure(TEXT("the Maya and Unreal skeletons do not match."));
    struct FCase
    {
        EMtoUConnectionState State;
        const TCHAR* Detail;
        const TCHAR* Headline;
        FMtoULiveLinkActorDetails::ESeverity Severity;
    };
    const FCase Cases[] = {
        { EMtoUConnectionState::Disconnected, TEXT(""), TEXT("未连接"),
            FMtoULiveLinkActorDetails::ESeverity::Neutral },
        { EMtoUConnectionState::Validating, TEXT(""), TEXT("连接中"),
            FMtoULiveLinkActorDetails::ESeverity::Info },
        { EMtoUConnectionState::Connected, TEXT(""), TEXT("已连接"),
            FMtoULiveLinkActorDetails::ESeverity::Success },
        { EMtoUConnectionState::ConnectedAsSecondObject, TEXT(""), TEXT("已连接（副对象）"),
            FMtoULiveLinkActorDetails::ESeverity::Success },
        { EMtoUConnectionState::ConnectedPartialMorph, TEXT(""), TEXT("已连接（部分 Morph）"),
            FMtoULiveLinkActorDetails::ESeverity::Warning },
        { EMtoUConnectionState::ConnectedBoneOnly, TEXT(""), TEXT("已连接（仅骨骼）"),
            FMtoULiveLinkActorDetails::ESeverity::Warning },
        { EMtoUConnectionState::PreviewNotReady, TEXT(""), TEXT("未连接（预览未就绪）"),
            FMtoULiveLinkActorDetails::ESeverity::Warning },
        { EMtoUConnectionState::PreviewMorphMismatch, TEXT(""), TEXT("连接出错（Morph 不匹配）"),
            FMtoULiveLinkActorDetails::ESeverity::Error },
        // A secondary object that left the set while the connection went on is
        // a known state, not an unknown one.
        { EMtoUConnectionState::RemovedFromSet, TEXT(""), TEXT("已移出对象集合"),
            FMtoULiveLinkActorDetails::ESeverity::Neutral },
        { EMtoUConnectionState::Error, *SkeletonFailure, TEXT("连接出错"),
            FMtoULiveLinkActorDetails::ESeverity::Error },
    };
    FString BaselineDiagnostics;
    bool bHaveBaseline = false;
    for (const FCase& Case : Cases)
    {
        const FString Name = UEnum::GetValueAsString(Case.State);
        ReadoutActor->SetConnectionState(Case.State, Case.Detail);
        const FMtoULiveLinkActorDetails::FStatusView View =
            FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor);
        TestEqual(FString::Printf(TEXT("%s has its own Chinese headline"), *Name),
            View.Connection.ToString().Left(FString(Case.Headline).Len()), FString(Case.Headline));
        const bool bConnected = Case.State == EMtoUConnectionState::Connected
            || Case.State == EMtoUConnectionState::ConnectedAsSecondObject
            || Case.State == EMtoUConnectionState::ConnectedPartialMorph
            || Case.State == EMtoUConnectionState::ConnectedBoneOnly;
        TestEqual(FString::Printf(TEXT("%s shows background updates only while connected"), *Name),
            View.Connection.ToString().Contains(TEXT("连接期间 UE 在后台保持更新")), bConnected);
        TestFalse(FString::Printf(TEXT("%s never reads as an unknown status"), *Name),
            View.State.ToString().Contains(TEXT("状态未知")));
        TestFalse(FString::Printf(TEXT("%s names the state"), *Name),
            View.State.ToString().TrimStartAndEnd().IsEmpty());
        TestFalse(FString::Printf(TEXT("%s names the next step"), *Name),
            View.NextStep.ToString().TrimStartAndEnd().IsEmpty());
        TestFalse(FString::Printf(TEXT("%s names the display source"), *Name),
            View.Display.ToString().TrimStartAndEnd().IsEmpty());
        TestTrue(FString::Printf(TEXT("%s reports its own severity"), *Name),
            View.Severity == Case.Severity);
        // The detail reaches the copyable diagnostics, and a state without one
        // adds nothing to them: they read exactly as they do for the first
        // state, which carries no detail either.
        const FString Diagnostics = View.RawDiagnostics.ToString();
        if (FString(Case.Detail).IsEmpty())
        {
            if (!bHaveBaseline)
            {
                BaselineDiagnostics = Diagnostics;
                bHaveBaseline = true;
            }
            TestEqual(FString::Printf(TEXT("%s adds nothing to the diagnostics"), *Name),
                Diagnostics, BaselineDiagnostics);
        }
        else
        {
            TestTrue(FString::Printf(TEXT("%s keeps its detail in the diagnostics"), *Name),
                Diagnostics.Contains(Case.Detail));
        }
    }

    // A blocking error keeps its own text instead of a generic headline.
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Error, SkeletonFailure);
    TestTrue(TEXT("a connection error keeps its own message"),
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).RawDiagnostics.ToString()
            .Contains(TEXT("skeletons do not match")));

    // The curated rows own the status text, so the raw properties are hidden by
    // name: both names must still be the actor's.
    TestTrue(TEXT("the panel hides the state property by its real name"),
        FindFProperty<FProperty>(AMtoULiveLinkActor::StaticClass(), TEXT("ConnectionState")) != nullptr
        && FindFProperty<FProperty>(AMtoULiveLinkActor::StaticClass(), TEXT("ConnectionDetail")) != nullptr);

    // A state replaces the detail of the one before it.
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Error, SkeletonFailure);
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Connected);
    TestTrue(TEXT("a later state carries no detail of an earlier error"),
        ReadoutActor->GetConnectionDetail().IsEmpty()
            && !FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).RawDiagnostics.ToString()
                .Contains(SkeletonFailure));

    // Distinct states cannot read as the same status.
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Connected);
    const FString ConnectedState =
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).State.ToString();
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Disconnected);
    TestTrue(TEXT("a disconnect reads differently from a connection"),
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).State.ToString() != ConnectedState);

    // The readout follows the public display selection.
    ReadoutActor->ShowDriverMesh();
    TestEqual(TEXT("the status readout follows the Driver display selection in the user's terms"),
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).Display.ToString(),
        FString(TEXT("当前显示：原始角色")));

    // The panel shares one presenter: it starts from the actor's current state
    // and still matches the actor after that state moves.
    FMtoULiveLinkActorDetails::FStatusPresenter Presenter(ReadoutActor);
    TestEqual(TEXT("the presenter starts from the actor's current state"),
        Presenter.Get().State.ToString(),
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).State.ToString());
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Connected);
    TestEqual(TEXT("the presenter follows a connection change"),
        Presenter.Get().State.ToString(),
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).State.ToString());

    // The Delete action is offered only while it can change something.
    TestFalse(TEXT("Delete Preview stays unavailable without a usable Generated Preview"),
        FMtoULiveLinkActorDetails::CanDeletePreview(ReadoutActor));

    // The real garment resolver emits these values in its raw error. The UI
    // parses candidates from that message without assuming the screenshot's
    // section IDs, triangle counts, or threshold are constants.
    FMtoUPreviewReadiness Ambiguous;
    Ambiguous.State = EMtoUPreviewState::Error;
    Ambiguous.Diagnostics = TEXT(
        "Automatic garment resolution found two indistinguishable source regions "
        "[86 tris in section 1] and [38 tris in section 4]. Their surfaces "
        "coincide within 0.0200 of the Preview scale, so the choice is ambiguous. "
        "Remove one duplicate or pin the intended imported slots with Driver Garment Slot Override.");
    Ambiguous.Summary = Ambiguous.Diagnostics;
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Disconnected);
    const FMtoULiveLinkActorDetails::FStatusView AmbiguousView =
        FMtoULiveLinkActorDetails::MakeStatusViewForReadiness(ReadoutActor, Ambiguous);
    TestEqual(TEXT("failed Preview has its own status"), AmbiguousView.Preview.ToString(),
        FString(TEXT("预览生成失败")));
    TestEqual(TEXT("disconnected link stays independent"), AmbiguousView.Connection.ToString(),
        FString(TEXT("未连接")));
    TestTrue(TEXT("ambiguity receives a Chinese summary"),
        AmbiguousView.Summary.ToString().Contains(TEXT("服装区域匹配冲突")));
    TestTrue(TEXT("first candidate comes from the raw error"),
        AmbiguousView.Candidates.ToString().Contains(TEXT("区段 1：86 个三角面")));
    TestTrue(TEXT("second candidate comes from the raw error"),
        AmbiguousView.Candidates.ToString().Contains(TEXT("区段 4：38 个三角面")));
    TestTrue(TEXT("the original Preview error starts the single raw log"),
        AmbiguousView.RawDiagnostics.ToString().StartsWith(Ambiguous.Diagnostics));
    TestEqual(TEXT("a duplicated Preview Summary is collected only once"),
        AmbiguousView.RawDiagnostics.ToString().Find(Ambiguous.Diagnostics, ESearchCase::CaseSensitive,
            ESearchDir::FromEnd), 0);
    TestTrue(TEXT("raw threshold stays available for copy"),
        AmbiguousView.RawDiagnostics.ToString().Contains(TEXT("0.0200")));

    FMtoUPreviewReadiness UnknownFailure;
    UnknownFailure.State = EMtoUPreviewState::Error;
    UnknownFailure.Diagnostics = TEXT("Unexpected native failure 12345");
    const auto UnknownView = FMtoULiveLinkActorDetails::MakeStatusViewForReadiness(
        ReadoutActor, UnknownFailure);
    TestTrue(TEXT("unknown errors use a Chinese fallback"),
        UnknownView.NextStep.ToString().Contains(TEXT("复制完整诊断")));
    TestTrue(TEXT("unknown raw error is preserved"),
        UnknownView.RawDiagnostics.ToString().StartsWith(UnknownFailure.Diagnostics));

    FMtoUPreviewReadiness Building;
    Building.State = EMtoUPreviewState::Building;
    Building.Stage = EMtoUPreviewBuildStage::WeightTransfer;
    const auto BuildingView = FMtoULiveLinkActorDetails::MakeStatusViewForReadiness(
        ReadoutActor, Building);
    TestTrue(TEXT("building state is shown in Chinese"),
        BuildingView.Preview.ToString().Contains(TEXT("正在生成")));
    TestFalse(TEXT("a new build does not retain the previous Preview error"),
        BuildingView.RawDiagnostics.ToString().Contains(Ambiguous.Diagnostics));

    // A session that ends and a session that never started leave the same
    // Disconnected state; the actor's session lifecycle separates them. The
    // transitions below are the ones MtoULiveLinkSource itself performs.
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Disconnected);
    TestEqual(TEXT("a link that never streamed reads as not connected"),
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).Connection.ToString(),
        FString(TEXT("未连接")));
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Connected);
    ReadoutActor->NoteSessionStreaming();
    TestEqual(TEXT("a negotiated session reads as connected"),
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).Connection.ToString(),
        FString(TEXT("已连接\n连接期间 UE 在后台保持更新")));

    // The cached presenter is built while streaming, so it has to follow the
    // same actor through the interruption instead of serving the old headline.
    FMtoULiveLinkActorDetails::FStatusPresenter InterruptPresenter(ReadoutActor);
    TestEqual(TEXT("the cached presenter starts on the connected headline"),
        InterruptPresenter.Get().Connection.ToString(), FString(TEXT("已连接\n连接期间 UE 在后台保持更新")));
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Disconnected);
    ReadoutActor->NoteSessionEnded();
    const FMtoULiveLinkActorDetails::FStatusView InterruptedView =
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor);
    TestEqual(TEXT("an ended session reads as interrupted"),
        InterruptedView.Connection.ToString(), FString(TEXT("连接已中断")));
    TestFalse(TEXT("an interrupted link never reads as a link that was never used"),
        InterruptedView.State.ToString().Contains(TEXT("未连接")));
    TestTrue(TEXT("an interruption is not a failure, so the row stays neutral"),
        InterruptedView.Severity == FMtoULiveLinkActorDetails::ESeverity::Neutral
            && InterruptedView.ConnectionSeverity == FMtoULiveLinkActorDetails::ESeverity::Neutral);
    TestTrue(TEXT("the cached presenter follows the session ending"),
        InterruptPresenter.Get().Connection.ToString() == FString(TEXT("连接已中断"))
            && InterruptPresenter.Get().State.ToString() == InterruptedView.State.ToString());

    // Reconnecting the same actor reports a live session again.
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Connected);
    ReadoutActor->NoteSessionStreaming();
    TestEqual(TEXT("a reconnected session reads as connected again"),
        FMtoULiveLinkActorDetails::MakeStatusView(ReadoutActor).Connection.ToString(),
        FString(TEXT("已连接\n连接期间 UE 在后台保持更新")));

    // A session that ends before it ever streamed is not an interruption.
    AMtoULiveLinkActor* NeverStreamedActor = ReadoutWorld
        ? ReadoutWorld->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    TestNotNull(TEXT("a second status actor is created"), NeverStreamedActor);
    if (NeverStreamedActor)
    {
        NeverStreamedActor->SetConnectionState(EMtoUConnectionState::Disconnected);
        NeverStreamedActor->NoteSessionEnded();
        TestEqual(TEXT("a session that never streamed leaves the actor idle"),
            FMtoULiveLinkActorDetails::MakeStatusView(NeverStreamedActor).Connection.ToString(),
            FString(TEXT("未连接")));
    }

    // A usable Preview with quality warnings and a blocking connection failure
    // can both be true at once. The first line and the detailed group must name
    // the same problem, so the blocking one wins in the summary and the step.
    FMtoUPreviewReadiness QualityWarning;
    QualityWarning.State = EMtoUPreviewState::Warning;
    struct FLadderCase
    {
        EMtoUConnectionState State;
        EMtoUPreviewState Preview;
        const TCHAR* NextStep;
        const TCHAR* Summary;
    };
    const FLadderCase LadderCases[] = {
        { EMtoUConnectionState::Error,
            EMtoUPreviewState::Warning, TEXT("请点击「复制完整诊断」查看原始详情。"),
            TEXT("发生未分类诊断") },
        { EMtoUConnectionState::PreviewMorphMismatch, EMtoUPreviewState::Warning,
            TEXT("检查连接诊断，然后在 Maya 中重新连接。"), TEXT("连接出错") },
        { EMtoUConnectionState::Connected, EMtoUPreviewState::Warning,
            TEXT("预览可用；请点击「复制完整诊断」查看质量警告。"), TEXT("质量警告") },
        { EMtoUConnectionState::Validating, EMtoUPreviewState::Warning,
            TEXT("预览可用；请点击「复制完整诊断」查看质量警告。"), TEXT("质量警告") },
        { EMtoUConnectionState::Error,
            EMtoUPreviewState::Error, TEXT("请点击「复制完整诊断」查看原始详情，修正输入后重新刷新预览。"),
            TEXT("预览生成失败") },
    };
    for (const FLadderCase& Case : LadderCases)
    {
        const FString Name = UEnum::GetValueAsString(Case.State);
        ReadoutActor->SetConnectionState(Case.State, Case.State == EMtoUConnectionState::Error
            ? SkeletonFailure : FString());
        FMtoUPreviewReadiness LadderReadiness = QualityWarning;
        LadderReadiness.State = Case.Preview;
        const FMtoULiveLinkActorDetails::FStatusView LadderView =
            FMtoULiveLinkActorDetails::MakeStatusViewForReadiness(
                ReadoutActor, LadderReadiness);
        TestEqual(
            FString::Printf(TEXT("%s names the blocking problem in the next step"), *Name),
            LadderView.NextStep.ToString(), FString(Case.NextStep));
        TestTrue(FString::Printf(TEXT("%s names the same problem in the summary"), *Name),
            LadderView.Summary.ToString().Contains(Case.Summary));
    }

    // Both axes stay visible under one blocking problem, and the row takes its
    // severity from the blocker rather than from the quality warning.
    ReadoutActor->SetConnectionState(EMtoUConnectionState::Error, SkeletonFailure);
    const FMtoULiveLinkActorDetails::FStatusView WarningErrorView =
        FMtoULiveLinkActorDetails::MakeStatusViewForReadiness(ReadoutActor, QualityWarning);
    TestTrue(TEXT("the Preview warning and the connection failure stay independent"),
        WarningErrorView.State.ToString().Contains(TEXT("预览已就绪（有警告）"))
            && WarningErrorView.State.ToString().Contains(TEXT("连接出错")));
    TestTrue(TEXT("the blocking problem sets the row severity"),
        WarningErrorView.Severity == FMtoULiveLinkActorDetails::ESeverity::Error);

    if (ReadoutWorld)
    {
        ReadoutWorld->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewPreparationPreflightTest,
    "MtoULiveLink.Editor.Preview.Preflight",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewPreparationPreflightTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>();
    TestNotNull(TEXT("preview owner is created"), Actor);

    TArray<EMtoUPreviewBuildStage> ObservedStages;
    const FMtoUPreviewPreparationResult Result = Actor && Binding
        ? MtoUPreparePreview(*Actor, *Binding,
            [&ObservedStages](EMtoUPreviewBuildStage Stage) { ObservedStages.Add(Stage); })
        : FMtoUPreviewPreparationResult();
    TestFalse(TEXT("missing binding inputs fail preparation"), Result.bSucceeded);
    TestNull(TEXT("a failed preparation returns no usable mesh"), Result.GeneratedPreview);
    TestEqual(TEXT("preflight is observable"), ObservedStages.Num(), 1);
    TestTrue(TEXT("the failure is attributed to preflight"),
        Result.FailureStage == EMtoUPreviewBuildStage::Preflight);

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewPreparationSuccessTest,
    "MtoULiveLink.Editor.Preview.Success",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewPreparationSuccessTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FProperty* LegacyProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(), GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, SkeletalMesh));
    const FProperty* PreviewProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, PreviewStaticMesh));
    TestNotNull(TEXT("legacy serialized SkeletalMesh field remains present"), LegacyProperty);
    TestEqual(TEXT("legacy field is labelled as the Primary Driver Skeletal Mesh"),
        LegacyProperty ? LegacyProperty->GetDisplayNameText().ToString() : FString(),
        FString(TEXT("Primary Driver Skeletal Mesh")));
    TestNotNull(TEXT("optional Preview Static Mesh field is present"), PreviewProperty);

    USkeletalMesh* Driver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    TestTrue(TEXT("stock Driver has LOD0 source data"),
        Driver && Driver->GetNumSourceModels() > 0 && Driver->HasMeshDescription(0));

    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUPreviewSuccessWorld"));
    const FString PackageFilename = FPackageName::LongPackageNameToFilename(
        WorldPackage->GetName(), FPackageName::GetAssetPackageExtension());
    TestFalse(TEXT("success fixture has no package file before Refresh"),
        IFileManager::Get().FileExists(*PackageFilename));
    UStaticMesh* Preview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    TestTrue(TEXT("fixed same-topology Preview has LOD0 source data"),
        Preview && Preview->IsSourceModelValid(0) && Preview->IsMeshDescriptionValid(0));
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUPreviewSuccessWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;
    UMtoULiveLinkBinding* LegacyRoundTrip = DuplicateObject<UMtoULiveLinkBinding>(
        Binding, WorldPackage, TEXT("LegacyBindingRoundTrip"));
    TestTrue(TEXT("legacy SkeletalMesh serialization survives object load/duplication"),
        LegacyRoundTrip && LegacyRoundTrip->SkeletalMesh == Driver);
    TArray<EMtoUPreviewBuildStage> ObservedStages;
    const FMtoUPreviewPreparationResult Result = Actor
        ? MtoUPreparePreview(*Actor, *Binding,
            [&ObservedStages](EMtoUPreviewBuildStage Stage) { ObservedStages.Add(Stage); })
        : FMtoUPreviewPreparationResult();

    AddInfo(Result.Diagnostics);
    TestTrue(TEXT("stock public APIs build the transient preview"), Result.bSucceeded);
    TestNotNull(TEXT("success returns the complete Generated Preview"), Result.GeneratedPreview);
    TestEqual(TEXT("all five preparation stages are observable"), ObservedStages.Num(), 5);
    TestTrue(TEXT("Generated Preview is actor-owned"),
        Result.GeneratedPreview && Result.GeneratedPreview->GetOuter() == Actor);
    TestTrue(TEXT("Generated Preview is transient"),
        Result.GeneratedPreview && Result.GeneratedPreview->HasAnyFlags(RF_Transient));
    TestFalse(TEXT("Generated Preview is not a persistent asset"),
        Result.GeneratedPreview && Result.GeneratedPreview->IsAsset());
    TestFalse(TEXT("Generated Preview has no public or standalone asset flags"),
        Result.GeneratedPreview
        && Result.GeneratedPreview->HasAnyFlags(RF_Public | RF_Standalone));
    TArray<FAssetData> PackageAssets;
    FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry")
        .Get().GetAssetsByPackageName(WorldPackage->GetFName(), PackageAssets);
    TestFalse(TEXT("Asset Registry does not expose Generated Preview as a package asset"),
        PackageAssets.ContainsByPredicate([&Result](const FAssetData& Asset)
        {
            return Result.GeneratedPreview && Asset.AssetName == Result.GeneratedPreview->GetFName();
        }));
    TestFalse(TEXT("normal Refresh creates no .uasset on the filesystem"),
        IFileManager::Get().FileExists(*PackageFilename));

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewLifecycleTest,
    "MtoULiveLink.Editor.Preview.Lifecycle",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewLifecycleTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    // Ignored: the engine notes the context-free test world on actor teardown.
    AddExpectedMessagePlain(TEXT("World has no context"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, -1);
    USkeletalMesh* Driver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUPreviewLifecycleWorld"));
    UStaticMesh* Preview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUPreviewLifecycleWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;
    if (!Actor || !Driver || !Preview)
    {
        AddError(TEXT("lifecycle fixtures were not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }

    Actor->SetBinding(Binding);
    TestTrue(TEXT("placement marks configured inputs Dirty"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty);
    TestTrue(TEXT("binding selects the Driver display target"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver);
    TestTrue(TEXT("MtoU display component bypasses post-process animation"),
        Actor->GetSkeletalMeshComponent()->GetDisablePostProcessBlueprint());
    TestFalse(TEXT("placement never invokes Refresh automatically"),
        Actor->GetPreviewReadiness().IsUsable());
    TestTrue(TEXT("legacy Animation target remains visible before first Refresh"),
        Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);
    Actor->OnConstruction(Actor->GetActorTransform());
    TestFalse(TEXT("PostEdit construction never invokes Refresh automatically"),
        Actor->GetPreviewReadiness().IsUsable());

    const FMtoUPreviewReadiness First =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    USkeletalMesh* FirstMesh = First.GeneratedPreview;
    TestTrue(TEXT("explicit Refresh commits one complete preview"),
        First.IsUsable() && Actor->GetPreviewReadiness().IsUsable());
    TestTrue(TEXT("inpainted vertices become Warning rather than failure"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Ready
        || Actor->GetPreviewReadiness().State == EMtoUPreviewState::Warning);
    TestTrue(TEXT("successful Refresh displays the Generated Preview"),
        Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == FirstMesh);
    TestTrue(TEXT("successful Refresh records the Generated Preview display target"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview);

    Actor->GetSkeletalMeshComponent()->SetDisablePostProcessBlueprint(false);
    Actor->OnConstruction(Actor->GetActorTransform());
    TestTrue(TEXT("construction preserves the Generated Preview target and isolation"),
        Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == FirstMesh
        && Actor->GetSkeletalMeshComponent()->GetDisablePostProcessBlueprint());
    Actor->GetSkeletalMeshComponent()->SetDisablePostProcessBlueprint(false);
    Actor->PostRegisterAllComponents();
    TestTrue(TEXT("registration preserves the Generated Preview target and isolation"),
        Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == FirstMesh
        && Actor->GetSkeletalMeshComponent()->GetDisablePostProcessBlueprint());

    TWeakObjectPtr<USkeletalMesh> ReplacedMesh = FirstMesh;
    const FMtoUPreviewReadiness Second =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("repeated Refresh replaces the previous transient mesh"),
        Second.IsUsable() && Second.GeneratedPreview != FirstMesh);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestFalse(TEXT("replacement releases the previous transient mesh"), ReplacedMesh.IsValid());
    TestTrue(TEXT("GC retains the actor-owned current preview"),
        Actor->GetPreviewReadiness().IsUsable());

    AMtoULiveLinkActor* ReloadedActor = DuplicateObject<AMtoULiveLinkActor>(
        Actor, World->GetCurrentLevel());
    TestTrue(TEXT("level save/reload drops transient preview and requires Refresh"),
        ReloadedActor
        && !ReloadedActor->GetPreviewReadiness().IsUsable()
        && ReloadedActor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && ReloadedActor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);
    if (ReloadedActor)
    {
        ReloadedActor->Destroy();
    }

    Actor->SetConnectionState(EMtoUConnectionState::Disconnected);
    TestTrue(TEXT("disconnect keeps the Generated Preview"),
        Actor->GetPreviewReadiness().IsUsable());
    TestTrue(TEXT("disconnect preserves the Generated Preview display target"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Second.GeneratedPreview);
    if (GEditor)
    {
        GEditor->GetEditorSubsystem<UImportSubsystem>()->BroadcastAssetReimport(Preview);
    }
    TestTrue(TEXT("Reimport marks Dirty and releases stale preview"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == nullptr);

    TestTrue(TEXT("Refresh can recover after Reimport invalidation"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());
    Preview->OnPostMeshBuild().Broadcast(Preview);
    TestTrue(TEXT("source rebuild notification marks Dirty and hides stale preview"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == nullptr);
    TestTrue(TEXT("Refresh can recover after source rebuild invalidation"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());

    Binding->PreviewStaticMesh = nullptr;
    FProperty* PreviewInputProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, PreviewStaticMesh));
    FPropertyChangedEvent PreviewInputChanged(PreviewInputProperty);
    Actor->ShowDriverMesh();
    Binding->PostEditChangeProperty(PreviewInputChanged);
    TestEqual(TEXT("removing a required input produces the unconfigured None state"),
        Actor->GetPreviewReadiness().State, EMtoUPreviewState::None);
    TestTrue(TEXT("Binding input edits preserve the Driver display target"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);
    TestFalse(TEXT("Binding input changes release and hide stale preview"),
        Actor->GetPreviewReadiness().IsUsable());
    const FMtoUPreviewReadiness Failed =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("failed Refresh is transactional"),
        !Failed.IsUsable()
        && Failed.GeneratedPreview == nullptr
        && Failed.State == EMtoUPreviewState::Error
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);

    const FProperty* GeneratedProperty = FindFProperty<FProperty>(
        AMtoULiveLinkActor::StaticClass(), TEXT("GeneratedPreviewMesh"));
    TestTrue(TEXT("level save/reload cannot serialize the Generated Preview"),
        GeneratedProperty
        && GeneratedProperty->HasAllPropertyFlags(CPF_Transient | CPF_DuplicateTransient));

    Binding->PreviewStaticMesh = Preview;
    Binding->PostEditChangeProperty(PreviewInputChanged);
    TestTrue(TEXT("editor shutdown cleanup seam releases the preview"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());
    TWeakObjectPtr<USkeletalMesh> ShutdownMesh = Actor->GetPreviewReadiness().GeneratedPreview;
    Actor->NotifyTransientPreviewReleased();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestFalse(TEXT("editor shutdown releases transient preview data"),
        ShutdownMesh.IsValid());
    TestTrue(TEXT("manual delete fixture has a ready preview"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());
    TWeakObjectPtr<USkeletalMesh> DeletedMesh = Actor->GetPreviewReadiness().GeneratedPreview;
    Actor->NotifyGeneratedPreviewDeleted();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("manual delete releases the preview and restores the Driver"),
        !DeletedMesh.IsValid()
        && !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);
    TestTrue(TEXT("final Refresh succeeds before actor destruction"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());
    TWeakObjectPtr<USkeletalMesh> DestroyedMesh = Actor->GetPreviewReadiness().GeneratedPreview;
    Actor->Destroy();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestFalse(TEXT("actor destruction releases transient preview data"),
        DestroyedMesh.IsValid());

    AMtoULiveLinkActor* WorldUnloadActor = World->SpawnActor<AMtoULiveLinkActor>();
    WorldUnloadActor->SetBinding(Binding);
    TestTrue(TEXT("world-unload fixture has a ready preview"),
        FMtoUPreviewPreparation::RefreshActor(*WorldUnloadActor).IsUsable());
    TWeakObjectPtr<USkeletalMesh> WorldUnloadMesh = WorldUnloadActor->GetPreviewReadiness().GeneratedPreview;
    World->DestroyWorld(false);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestFalse(TEXT("world unload releases transient preview data"),
        WorldUnloadMesh.IsValid());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewLocalRetopologyTest,
    "MtoULiveLink.Editor.Preview.LocalRetopology",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewLocalRetopologyTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    USkeletalMesh* Driver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUPreviewRetopologyWorld"));
    UStaticMesh* Preview = Driver ? MakePreview(*Driver, *WorldPackage, true) : nullptr;
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUPreviewRetopologyWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;

    const FMeshDescription* DriverDescription = Driver ? Driver->GetMeshDescription(0) : nullptr;
    const FMeshDescription* PreviewDescription = Preview ? Preview->GetMeshDescription(0) : nullptr;
    TestTrue(TEXT("fixed local-retopology garment changes LOD0 topology"),
        DriverDescription && PreviewDescription
        && PreviewDescription->Vertices().Num() == DriverDescription->Vertices().Num() + 1);

    const FMtoUPreviewPreparationResult Result = Actor
        ? MtoUPreparePreview(*Actor, *Binding)
        : FMtoUPreviewPreparationResult();
    AddInfo(Result.Diagnostics);
    TestTrue(TEXT("local-retopology garment builds a skinned LOD0 preview"),
        Result.bSucceeded && Result.GeneratedPreview);
    TestTrue(TEXT("selected V1 Inpaint comparison records both public modes"),
        Result.ClosestTransferMilliseconds > 0.0
        && Result.InpaintTransferMilliseconds > 0.0);

    UDynamicMesh* GeneratedDynamic = NewObject<UDynamicMesh>(WorldPackage);
    FGeometryScriptCopyMeshFromAssetOptions ReadOptions;
    FGeometryScriptMeshReadLOD ReadLOD;
    ReadLOD.LODType = EGeometryScriptLODType::SourceModel;
    EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
    if (Result.GeneratedPreview)
    {
        UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(
            Result.GeneratedPreview, GeneratedDynamic, ReadOptions, ReadLOD, Outcome);
    }
    bool bEveryVertexSkinned = Outcome == EGeometryScriptOutcomePins::Success;
    int32 RepresentativeBoneIndex = INDEX_NONE;
    if (bEveryVertexSkinned)
    {
        GeneratedDynamic->ProcessMesh([&](const UE::Geometry::FDynamicMesh3& Mesh)
        {
            const UE::Geometry::FDynamicMeshVertexSkinWeightsAttribute* SkinWeights =
                Mesh.Attributes()->GetSkinWeightsAttribute(
                    FSkeletalMeshAttributes::DefaultSkinWeightProfileName);
            for (const int32 VertexID : Mesh.VertexIndicesItr())
            {
                UE::AnimationCore::FBoneWeights Weights;
                if (!SkinWeights)
                {
                    bEveryVertexSkinned = false;
                    break;
                }
                SkinWeights->GetValue(VertexID, Weights);
                bEveryVertexSkinned &= Weights.Num() > 0;
                for (int32 Index = 0; Index < Weights.Num(); ++Index)
                {
                    if (Weights[Index].GetBoneIndex() > 0 && Weights[Index].GetWeight() > 0.0f)
                    {
                        RepresentativeBoneIndex = Weights[Index].GetBoneIndex();
                    }
                }
            }
        });
    }
    TestTrue(TEXT("every local-retopology vertex receives skin weights"), bEveryVertexSkinned);
    bool bRepresentativeBoneMovesPreview = false;
    UPoseableMeshComponent* Poseable = Actor
        ? NewObject<UPoseableMeshComponent>(Actor)
        : nullptr;
    const FSkeletalMeshRenderData* RenderData = Result.GeneratedPreview
        ? Result.GeneratedPreview->GetResourceForRendering()
        : nullptr;
    if (Poseable && World && Result.GeneratedPreview && RenderData
        && RenderData->LODRenderData.IsValidIndex(0)
        && Result.GeneratedPreview->GetRefSkeleton().IsValidIndex(RepresentativeBoneIndex))
    {
        Poseable->SetSkinnedAssetAndUpdate(Result.GeneratedPreview, true);
        Poseable->RegisterComponentWithWorld(World);
        Poseable->RefreshBoneTransforms();

        const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[0];
        const FSkinWeightVertexBuffer* SkinWeights = LODData.GetSkinWeightVertexBuffer();
        if (SkinWeights)
        {
            TArray<FVector3f> ReferencePositions;
            TArray<FMatrix44f> RefToLocals;
            Poseable->GetCurrentRefToLocalMatrices(RefToLocals, 0);
            USkinnedMeshComponent::ComputeSkinnedPositions(
                Poseable, ReferencePositions, RefToLocals, LODData, *SkinWeights);

            const FName BoneName = Result.GeneratedPreview->GetRefSkeleton()
                .GetBoneName(RepresentativeBoneIndex);
            FTransform PosedTransform = Poseable->GetBoneTransformByName(
                BoneName, EBoneSpaces::ComponentSpace);
            PosedTransform.AddToTranslation(FVector(10.0, 0.0, 0.0));
            Poseable->SetBoneTransformByName(
                BoneName, PosedTransform, EBoneSpaces::ComponentSpace);
            Poseable->RefreshBoneTransforms();

            TArray<FVector3f> PosedPositions;
            RefToLocals.Reset();
            Poseable->GetCurrentRefToLocalMatrices(RefToLocals, 0);
            USkinnedMeshComponent::ComputeSkinnedPositions(
                Poseable, PosedPositions, RefToLocals, LODData, *SkinWeights);
            if (ReferencePositions.Num() == PosedPositions.Num())
            {
                for (int32 Index = 0; Index < ReferencePositions.Num(); ++Index)
                {
                    if (!ReferencePositions[Index].Equals(PosedPositions[Index]))
                    {
                        bRepresentativeBoneMovesPreview = true;
                        break;
                    }
                }
            }
        }
        Poseable->DestroyComponent();
    }
    TestTrue(TEXT("a representative non-root bone pose deforms the preview"),
        bRepresentativeBoneMovesPreview);

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewMorphProjectionTest,
    "MtoULiveLink.Editor.Preview.MorphProjection",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewMorphProjectionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUPreviewMorphWorld"));
    USkeletalMesh* Driver = MakeMorphDriver(*WorldPackage);
    UStaticMesh* Preview = Driver ? MakePreview(*Driver, *WorldPackage, true, true) : nullptr;
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUPreviewMorphWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;

    const FMtoUPreviewPreparationResult Result = Actor
        ? MtoUPreparePreview(*Actor, *Binding)
        : FMtoUPreviewPreparationResult();
    AddInfo(Result.Diagnostics);
    const TMap<FName, FVector3f> ExpectedDeltas = {
        {FName(TEXT("Corrective")), FVector3f(2.0f, 0.0f, 0.0f)},
        {FName(TEXT("CorrectiveNegative")), FVector3f(-2.0f, 0.0f, 0.0f)},
        {FName(TEXT("Left")), FVector3f(0.0f, 1.5f, 0.0f)},
        {FName(TEXT("Right")), FVector3f(0.0f, -1.5f, 0.0f)},
        {FName(TEXT("Stress")), FVector3f(0.0f, 0.0f, 0.75f)},
    };
    TestEqual(TEXT("Refresh generates the complete Driver Morph library"),
        Result.MorphTargetCount, ExpectedDeltas.Num());
    TestTrue(TEXT("acceptance diagnostics report Preview triangle count"),
        Result.TriangleCount > 0);

    bool bDirectionAndAmplitudePreserved = Result.GeneratedPreview != nullptr;
    const FSkeletalMeshModel* GeneratedModel = Result.GeneratedPreview
        ? Result.GeneratedPreview->GetImportedModel()
        : nullptr;
    const FSkeletalMeshLODModel* GeneratedLOD = GeneratedModel
        && GeneratedModel->LODModels.IsValidIndex(0)
        ? &GeneratedModel->LODModels[0]
        : nullptr;
    const FMeshDescription* GeneratedDescription = Result.GeneratedPreview
        ? Result.GeneratedPreview->GetMeshDescription(0)
        : nullptr;
    bool bHasSplitPosition = false;
    if (GeneratedDescription)
    {
        const TVertexAttributesConstRef<FVector3f> Positions =
            GeneratedDescription->GetVertexPositions();
        for (const FVertexID A : GeneratedDescription->Vertices().GetElementIDs())
        {
            for (const FVertexID B : GeneratedDescription->Vertices().GetElementIDs())
            {
                if (A < B && Positions[A].Equals(Positions[B]))
                {
                    bHasSplitPosition = true;
                }
            }
        }
    }
    bool bSeamsRemainContinuous = GeneratedLOD && bHasSplitPosition;
    for (const TPair<FName, FVector3f>& Expected : ExpectedDeltas)
    {
        UMorphTarget* GeneratedMorph = Result.GeneratedPreview
            ? Result.GeneratedPreview->FindMorphTarget(Expected.Key)
            : nullptr;
        bDirectionAndAmplitudePreserved &= GeneratedMorph != nullptr;
        if (!GeneratedMorph)
        {
            continue;
        }
        for (const FMorphTargetDelta& Delta : GeneratedMorph->GetMorphTargetDeltas(0))
        {
            bDirectionAndAmplitudePreserved &= Delta.PositionDelta.Equals(
                Expected.Value, 1.0e-3f)
                && !Delta.PositionDelta.ContainsNaN();
        }
        bDirectionAndAmplitudePreserved &= GeneratedMorph->GetNumDeltasForLOD(0) > 0;
        bSeamsRemainContinuous &= GeneratedLOD
            && GeneratedMorph->GetNumDeltasForLOD(0) == static_cast<int32>(GeneratedLOD->NumVertices);
    }
    TestTrue(TEXT("positive/negative and left/right Morphs preserve direction and amplitude"),
        bDirectionAndAmplitudePreserved);
    TestTrue(TEXT("dense UV seam duplicates receive continuous projected deltas"),
        bSeamsRemainContinuous);
    TestTrue(TEXT("double-layer thickness geometry is retained"),
        Result.VertexCount == 50 && Result.TriangleCount == 28);

    UMorphTarget* Corrective = Result.GeneratedPreview
        ? Result.GeneratedPreview->FindMorphTarget(FName(TEXT("Corrective")))
        : nullptr;
    const TConstArrayView<FMorphTargetDelta> CorrectiveDeltas = Corrective
        ? Corrective->GetMorphTargetDeltas(0)
        : TConstArrayView<FMorphTargetDelta>();
    TestTrue(TEXT("representative Morph has linear visual progression from weight 0 to 1"),
        !CorrectiveDeltas.IsEmpty()
        && (CorrectiveDeltas[0].PositionDelta * 0.5f).Equals(FVector3f(1.0f, 0.0f, 0.0f))
        && CorrectiveDeltas[0].PositionDelta.Equals(FVector3f(2.0f, 0.0f, 0.0f)));

    Actor->SetBinding(Binding);
    const auto SparseDeltaCount = [](const USkeletalMesh* Mesh)
    {
        int64 Total = 0;
        if (Mesh)
        {
            for (const TObjectPtr<UMorphTarget>& Morph : Mesh->GetMorphTargets())
            {
                if (Morph)
                {
                    Total += Morph->GetNumDeltasForLOD(0);
                }
            }
        }
        return Total;
    };
    const FMtoUPreviewReadiness FirstRefresh = FMtoUPreviewPreparation::RefreshActor(*Actor);
    TWeakObjectPtr<USkeletalMesh> FirstLibrary = FirstRefresh.GeneratedPreview;
    const FMtoUPreviewReadiness SecondRefresh = FMtoUPreviewPreparation::RefreshActor(*Actor);
    TWeakObjectPtr<USkeletalMesh> SecondLibrary = SecondRefresh.GeneratedPreview;
    const int32 FirstMorphCount = FirstRefresh.GeneratedPreview
        ? FirstRefresh.GeneratedPreview->GetMorphTargets().Num() : 0;
    const int64 FirstSparse = SparseDeltaCount(FirstRefresh.GeneratedPreview);
    const int32 SecondMorphCount = SecondRefresh.GeneratedPreview
        ? SecondRefresh.GeneratedPreview->GetMorphTargets().Num() : 0;
    const int64 SecondSparse = SparseDeltaCount(SecondRefresh.GeneratedPreview);
    TestTrue(TEXT("repeated Refresh replaces the complete transient Morph library"),
        FirstRefresh.IsUsable() && SecondRefresh.IsUsable()
        && FirstLibrary != SecondLibrary
        && FirstMorphCount == SecondMorphCount
        && FirstSparse == SecondSparse);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestFalse(TEXT("repeated Refresh releases the previous transient Morph library"),
        FirstLibrary.IsValid());

    Driver->GetMorphTargets().Add(NewObject<UMorphTarget>(
        Driver, FName(TEXT("BrokenRequired")), RF_Transient));
    const FMtoUPreviewReadiness FailedRefresh = FMtoUPreviewPreparation::RefreshActor(*Actor);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("one required Morph failure transactionally discards stale preview and restores the Driver"),
        !FailedRefresh.IsUsable()
        && FailedRefresh.GeneratedPreview == nullptr
        && FailedRefresh.Stage == EMtoUPreviewBuildStage::SkeletalMeshBuild
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
        && !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver
        && !SecondLibrary.IsValid());

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewMissingMorphSurfaceTest,
    "MtoULiveLink.Editor.Preview.MissingMorphSurface",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewMissingMorphSurfaceTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUMissingMorphSurfaceWorld"));
    USkeletalMesh* Driver = MakeMorphDriver(*WorldPackage, true);
    TestTrue(TEXT("localized Driver Morph fixture is created"), Driver
        && AddPositiveXMorph(
            *Driver, FName(TEXT("NoMatchingSurface")), FVector3f(1.0f, 0.0f, 0.0f)));
    UStaticMesh* Preview = Driver
        ? MakePreview(*Driver, *WorldPackage, false, false, true)
        : nullptr;
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false,
        TEXT("MtoUMissingMorphSurfaceWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;
    Binding->DriverGarmentSlotOverride.Add(FName(TEXT("MaterialSlot")));
    if (Actor)
    {
        Actor->SetBinding(Binding);
    }

    const FMtoUPreviewPreparationResult Result = Actor
        ? MtoUPreparePreview(*Actor, *Binding)
        : FMtoUPreviewPreparationResult();
    AddInfo(Result.Diagnostics);
    TestTrue(TEXT("Refresh succeeds when a local Driver Morph has no Preview surface"),
        Result.bSucceeded && Result.GeneratedPreview);
    TestEqual(TEXT("only the unsupported local Morph is skipped"),
        Result.SkippedMorphTargetCount, 1);
    TestEqual(TEXT("all supported Morphs remain projected"), Result.MorphTargetCount, 5);
    TestNull(TEXT("the unsupported Morph is absent from the Generated library"),
        Result.GeneratedPreview
            ? Result.GeneratedPreview->FindMorphTarget(FName(TEXT("NoMatchingSurface")))
            : nullptr);

    const FMtoUPreviewReadiness Readiness = FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("the warning readiness is usable and displayed"),
        Readiness.State == EMtoUPreviewState::Warning
        && Readiness.IsUsable()
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
            == Readiness.GeneratedPreview);

    FMtoUPreviewQualityThresholds UnsafeThresholds;
    UnsafeThresholds.MaxWarningInpaintRatio = Result.InpaintLowConfidenceRatio - 0.01;
    const FMtoUPreviewPreparationResult UnsafeResult = Actor
        ? MtoUPreparePreview(*Actor, *Binding, {}, UnsafeThresholds)
        : FMtoUPreviewPreparationResult();
    TestTrue(TEXT("an Error quality verdict transactionally discards the generated preview"),
        !UnsafeResult.bSucceeded
        && UnsafeResult.GeneratedPreview == nullptr
        && UnsafeResult.FailureStage == EMtoUPreviewBuildStage::Validation
        && UnsafeResult.Quality == EMtoUPreviewQuality::Error);

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

// Issue #91: repeated failed refreshes of one actor must return to the same
// object baseline. A refresh copies the Driver and Preview into transient
// Dynamic Meshes and may build an actor-owned Generated Preview before it
// fails; none of these may survive a forced GC, and their geometry must
// already be released when the refresh returns instead of waiting for GC.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewFailedRefreshReleaseTest,
    "MtoULiveLink.Editor.Preview.FailedRefreshRelease",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewFailedRefreshReleaseTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    AddExpectedMessagePlain(TEXT("World has no context"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, -1);
    // Ignored: the failed refresh shows the source-only malformed Driver.
    AddExpectedMessagePlain(TEXT("has no render data"), ELogVerbosity::Warning,
        EAutomationExpectedMessageFlags::Contains, -1);
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUFailedRefreshReleaseWorld"));
    USkeletalMesh* Driver = MakeMorphDriver(*WorldPackage);
    UStaticMesh* Preview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    UStaticMesh* MisalignedPreview = Driver
        ? MakePreview(*Driver, *WorldPackage, false, false, false, true)
        : nullptr;
    UStaticMesh* SourcelessPreview = NewObject<UStaticMesh>(WorldPackage);
    USkeletalMesh* MalformedDriver = Driver
        ? NewObject<USkeletalMesh>(WorldPackage, NAME_None, RF_Transient)
        : nullptr;
    if (MalformedDriver)
    {
        MalformedDriver->SetSkeleton(Driver->GetSkeleton());
        MalformedDriver->SetRefSkeleton(Driver->GetRefSkeleton());
        FMeshDescription IndependentDescription;
        if (Driver->CloneMeshDescription(0, IndependentDescription))
        {
            MalformedDriver->SetNumSourceModels(1);
            MalformedDriver->CreateMeshDescription(0, MoveTemp(IndependentDescription));
        }
    }
    FMeshDescription* MalformedDescription = MalformedDriver
        ? MalformedDriver->GetMeshDescription(0)
        : nullptr;
    if (MalformedDescription)
    {
        FSkeletalMeshAttributes(*MalformedDescription).GetBoneNames().Set(
            0, FName(TEXT("MissingInfluenceBone")));
    }
    USkeletalMesh* BrokenMorphDriver = Driver
        ? DuplicateObject<USkeletalMesh>(Driver, WorldPackage)
        : nullptr;
    if (BrokenMorphDriver)
    {
        BrokenMorphDriver->GetMorphTargets().Add(NewObject<UMorphTarget>(
            BrokenMorphDriver, FName(TEXT("BrokenRequired")), RF_Transient));
    }
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUFailedRefreshReleaseWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    // The census forces GC, which would otherwise collect the fixtures that
    // the Binding does not reference at that moment.
    TArray<TStrongObjectPtr<UObject>> FixtureGuards;
    for (UObject* Fixture : TArray<UObject*>{Binding, Driver, Preview, MisalignedPreview,
        SourcelessPreview, MalformedDriver, BrokenMorphDriver})
    {
        FixtureGuards.Emplace(Fixture);
    }
    if (!Actor || !Driver || !Preview || !MisalignedPreview || !MalformedDescription
        || !BrokenMorphDriver)
    {
        AddError(TEXT("failed-refresh fixtures were not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;
    Actor->SetBinding(Binding);

    // The census counts every refresh-created object that still exists,
    // including garbage-marked ones, and the data each one still holds, so
    // data left in an object that is only waiting for GC is detected.
    struct FCensus
    {
        int32 Meshes = 0;
        int64 MeshVertices = 0;
        int32 Generated = 0;
        /** Vertices and Morph deltas held by actor-owned meshes other than the current preview. */
        int64 GeneratedData = 0;
    };
    const auto Census = [Actor]()
    {
        FCensus Result;
        for (TObjectIterator<UDynamicMesh> It; It; ++It)
        {
            if (It->GetOuter() == GetTransientPackage())
            {
                ++Result.Meshes;
                Result.MeshVertices += It->GetMeshRef().VertexCount();
            }
        }
        const USkeletalMesh* Current = Actor->GetPreviewReadiness().GeneratedPreview;
        for (TObjectIterator<USkeletalMesh> It; It; ++It)
        {
            if (It->GetOuter() != Actor)
            {
                continue;
            }
            ++Result.Generated;
            if (*It == Current)
            {
                continue;
            }
            if (const FSkeletalMeshModel* Model = It->GetImportedModel())
            {
                for (const FSkeletalMeshLODModel& LOD : Model->LODModels)
                {
                    Result.GeneratedData += LOD.NumVertices;
                }
            }
            for (int32 LODIndex = 0; LODIndex < It->GetNumSourceModels(); ++LODIndex)
            {
                if (It->HasMeshDescription(LODIndex))
                {
                    Result.GeneratedData += It->GetMeshDescription(LODIndex)->Vertices().Num();
                }
            }
            if (const FSkeletalMeshRenderData* RenderData = It->GetResourceForRendering())
            {
                for (const FSkeletalMeshLODRenderData& LOD : RenderData->LODRenderData)
                {
                    Result.GeneratedData += LOD.GetNumVertices();
                }
            }
        }
        for (TObjectIterator<UMorphTarget> It; It; ++It)
        {
            if (It->GetOuter() && It->GetOuter()->GetOuter() == Actor && It->GetOuter() != Current)
            {
                for (const FMorphTargetLODModel& LOD : It->GetMorphLODModels())
                {
                    Result.GeneratedData += LOD.Vertices.Num();
                }
            }
        }
        return Result;
    };
    const auto Describe = [](const FCensus& Value)
    {
        return FString::Printf(
            TEXT("%d meshes (%lld vertices), %d generated (%lld held vertices and deltas)"),
            Value.Meshes, Value.MeshVertices, Value.Generated, Value.GeneratedData);
    };
    const auto UsedPhysicalMiB = []()
    {
        return static_cast<double>(FPlatformMemory::GetStats().UsedPhysical) / (1024.0 * 1024.0);
    };

    constexpr int32 Repeats = 5;
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    const FCensus Baseline = Census();
    AddInfo(TEXT("baseline: ") + Describe(Baseline));

    // Control: data in garbage-marked objects counts until GC destroys them.
    UDynamicMesh* ControlMesh = NewObject<UDynamicMesh>(GetTransientPackage());
    ControlMesh->ResetToCube();
    ControlMesh->MarkAsGarbage();
    USkeletalMesh* ControlGenerated = DuplicateObject<USkeletalMesh>(Driver, Actor);
    ControlGenerated->MarkAsGarbage();
    const FCensus Control = Census();
    AddInfo(TEXT("garbage-marked control: ") + Describe(Control));
    TestTrue(TEXT("the census counts data held by garbage-marked objects"),
        Control.MeshVertices > Baseline.MeshVertices
        && Control.GeneratedData > Baseline.GeneratedData);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    const FCensus ControlCollected = Census();
    TestTrue(TEXT("GC removes the garbage-marked control"),
        ControlCollected.Meshes == Baseline.Meshes
        && ControlCollected.Generated == Baseline.Generated);

    struct FFailureCase
    {
        const TCHAR* Name;
        USkeletalMesh* Driver;
        UStaticMesh* Preview;
        TArray<FName> SlotOverride;
        EMtoUPreviewBuildStage Stage;
    };
    const FFailureCase Cases[] = {
        { TEXT("missing Preview source data"), Driver, SourcelessPreview, {},
            EMtoUPreviewBuildStage::Preflight },
        { TEXT("source influence absent from the skeleton"), MalformedDriver, Preview, {},
            EMtoUPreviewBuildStage::GeometryConversion },
        { TEXT("unknown garment slot"), Driver, Preview, {FName(TEXT("M_NoSuchSlot"))},
            EMtoUPreviewBuildStage::GeometryConversion },
        { TEXT("misaligned Preview"), Driver, MisalignedPreview, {},
            EMtoUPreviewBuildStage::GeometryConversion },
        { TEXT("invalid required Morph"), BrokenMorphDriver, Preview, {},
            EMtoUPreviewBuildStage::SkeletalMeshBuild },
    };
    for (const FFailureCase& Case : Cases)
    {
        Binding->SkeletalMesh = Case.Driver;
        Binding->PreviewStaticMesh = Case.Preview;
        Binding->DriverGarmentSlotOverride = Case.SlotOverride;
        const double MemoryBefore = UsedPhysicalMiB();
        FMtoUPreviewReadiness Failed;
        bool bConsistent = true;
        for (int32 Attempt = 0; Attempt < Repeats; ++Attempt)
        {
            Failed = FMtoUPreviewPreparation::RefreshActor(*Actor);
            bConsistent &= Failed.State == EMtoUPreviewState::Error
                && Failed.Stage == Case.Stage
                && Failed.GeneratedPreview == nullptr
                && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
                && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Case.Driver;
        }
        AddInfo(FString::Printf(TEXT("%s: %s"), Case.Name, *Failed.Diagnostics.Left(200)));
        TestTrue(FString::Printf(
            TEXT("%s fails at its stage every time and shows the original garment"), Case.Name),
            bConsistent);
        const FCensus Returned = Census();
        const double MemoryReturned = UsedPhysicalMiB();
        CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
        const FCensus Collected = Census();
        AddInfo(FString::Printf(
            TEXT("%s x%d: on return %s; after GC %s; used physical %.1f -> %.1f -> %.1f MiB"),
            Case.Name, Repeats, *Describe(Returned), *Describe(Collected),
            MemoryBefore, MemoryReturned, UsedPhysicalMiB()));
        TestTrue(FString::Printf(TEXT("%s holds no mesh data after it returns"), Case.Name),
            Returned.MeshVertices == Baseline.MeshVertices
            && Returned.GeneratedData == Baseline.GeneratedData);
        TestTrue(FString::Printf(TEXT("%s leaves no object after GC"), Case.Name),
            Collected.Meshes == Baseline.Meshes
            && Collected.Generated == Baseline.Generated);
    }

    // A Validation failure is a quality verdict that the default thresholds
    // cannot reach with these inputs; the preparation seam takes stricter
    // thresholds and discards a fully built Generated Preview.
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;
    Binding->DriverGarmentSlotOverride.Reset();
    FMtoUPreviewQualityThresholds UnsafeThresholds;
    UnsafeThresholds.MaxWarningInpaintRatio = -1.0;
    const FMtoUPreviewPreparationResult Unsafe =
        MtoUPreparePreview(*Actor, *Binding, {}, UnsafeThresholds);
    const FCensus UnsafeReturned = Census();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    const FCensus UnsafeCollected = Census();
    AddInfo(TEXT("validation failure: on return ") + Describe(UnsafeReturned)
        + TEXT("; after GC ") + Describe(UnsafeCollected));
    TestTrue(TEXT("a Validation failure releases the built Generated Preview"),
        !Unsafe.bSucceeded
        && Unsafe.FailureStage == EMtoUPreviewBuildStage::Validation
        && UnsafeReturned.MeshVertices == Baseline.MeshVertices
        && UnsafeReturned.GeneratedData == Baseline.GeneratedData
        && UnsafeCollected.Meshes == Baseline.Meshes
        && UnsafeCollected.Generated == Baseline.Generated);

    // Success then success keeps only the latest Generated Preview.
    const FMtoUPreviewReadiness First = FMtoUPreviewPreparation::RefreshActor(*Actor);
    const FMtoUPreviewReadiness Second = FMtoUPreviewPreparation::RefreshActor(*Actor);
    const FCensus SuccessReturned = Census();
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    const FCensus SuccessCollected = Census();
    AddInfo(TEXT("success twice: on return ") + Describe(SuccessReturned)
        + TEXT("; after GC ") + Describe(SuccessCollected));
    TestTrue(TEXT("two successful refreshes keep only the latest Generated Preview"),
        First.IsUsable() && Second.IsUsable()
        && First.GeneratedPreview != Second.GeneratedPreview
        && Actor->GetPreviewReadiness().GeneratedPreview == Second.GeneratedPreview
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
        && SuccessReturned.MeshVertices == Baseline.MeshVertices
        && SuccessCollected.Meshes == Baseline.Meshes
        && SuccessCollected.Generated == Baseline.Generated + 1
        && SuccessCollected.GeneratedData == Baseline.GeneratedData);

    // Success then failure releases the committed preview and shows the Driver.
    Binding->DriverGarmentSlotOverride = {FName(TEXT("M_NoSuchSlot"))};
    const FMtoUPreviewReadiness AfterSuccess = FMtoUPreviewPreparation::RefreshActor(*Actor);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    const FCensus AfterSuccessCollected = Census();
    AddInfo(TEXT("failure after success, after GC: ") + Describe(AfterSuccessCollected));
    TestTrue(TEXT("a failure after success releases the Generated Preview and shows the Driver"),
        AfterSuccess.State == EMtoUPreviewState::Error
        && AfterSuccess.GeneratedPreview == nullptr
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver
        && AfterSuccessCollected.Meshes == Baseline.Meshes
        && AfterSuccessCollected.Generated == Baseline.Generated);

    World->DestroyWorld(false);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewMeshDataTest,
    "MtoULiveLink.Editor.Preview.MeshData",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewMeshDataTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    USkeletalMesh* Driver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUPreviewMeshDataWorld"));
    UStaticMesh* Preview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    FMeshDescription* SourceDescription = Preview ? Preview->GetMeshDescription(0) : nullptr;
    if (!SourceDescription)
    {
        AddError(TEXT("mesh-data fixture has no source description"));
        return false;
    }

    FStaticMeshAttributes SourceAttributes(*SourceDescription);
    TVertexInstanceAttributesRef<FVector4f> SourceColors =
        SourceAttributes.GetVertexInstanceColors();
    TVertexInstanceAttributesRef<FVector2f> SourceUVs =
        SourceAttributes.GetVertexInstanceUVs();
    SourceUVs.SetNumChannels(FMath::Max(2, SourceUVs.GetNumChannels()));
    const FVector4f ExpectedColor(0.25f, 0.5f, 0.75f, 1.0f);
    const FVector2f ExpectedSecondUV(0.125f, 0.875f);
    for (const FVertexInstanceID VertexInstanceID
        : SourceDescription->VertexInstances().GetElementIDs())
    {
        SourceColors.Set(VertexInstanceID, ExpectedColor);
        SourceUVs.Set(VertexInstanceID, 1, ExpectedSecondUV);
    }
    Preview->CommitMeshDescription(0);

    UMaterialInterface* DefaultMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
    TArray<FStaticMaterial> Materials;
    Materials.Emplace(DefaultMaterial, FName(TEXT("Outer")));
    Materials.Emplace(nullptr, FName(TEXT("Empty")));
    Materials.Emplace(DefaultMaterial, FName(TEXT("Inner")));
    Preview->SetStaticMaterials(Materials);

    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUPreviewMeshDataWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;
    const FMtoUPreviewPreparationResult Result = Actor
        ? MtoUPreparePreview(*Actor, *Binding)
        : FMtoUPreviewPreparationResult();
    AddInfo(Result.Diagnostics);
    FMeshDescription* GeneratedDescription = Result.GeneratedPreview
        ? Result.GeneratedPreview->GetMeshDescription(0)
        : nullptr;
    TestNotNull(TEXT("mesh-data preview builds LOD0 source data"), GeneratedDescription);
    if (GeneratedDescription)
    {
        FSkeletalMeshAttributes GeneratedAttributes(*GeneratedDescription);
        TVertexInstanceAttributesRef<FVector3f> SourceNormals =
            SourceAttributes.GetVertexInstanceNormals();
        TVertexInstanceAttributesRef<FVector3f> SourceTangents =
            SourceAttributes.GetVertexInstanceTangents();
        TVertexInstanceAttributesRef<float> SourceBinormalSigns =
            SourceAttributes.GetVertexInstanceBinormalSigns();
        TVertexInstanceAttributesRef<FVector3f> GeneratedNormals =
            GeneratedAttributes.GetVertexInstanceNormals();
        TVertexInstanceAttributesRef<FVector3f> GeneratedTangents =
            GeneratedAttributes.GetVertexInstanceTangents();
        TVertexInstanceAttributesRef<float> GeneratedBinormalSigns =
            GeneratedAttributes.GetVertexInstanceBinormalSigns();
        TVertexInstanceAttributesRef<FVector4f> GeneratedColors =
            GeneratedAttributes.GetVertexInstanceColors();
        TVertexInstanceAttributesRef<FVector2f> GeneratedUVs =
            GeneratedAttributes.GetVertexInstanceUVs();
        TestEqual(TEXT("UV channel count is preserved"),
            GeneratedUVs.GetNumChannels(), SourceUVs.GetNumChannels());
        for (const FVertexInstanceID VertexInstanceID
            : SourceDescription->VertexInstances().GetElementIDs())
        {
            TestTrue(TEXT("normal is preserved"),
                GeneratedNormals.Get(VertexInstanceID).Equals(
                    SourceNormals.Get(VertexInstanceID)));
            TestTrue(TEXT("tangent is preserved"),
                GeneratedTangents.Get(VertexInstanceID).Equals(
                    SourceTangents.Get(VertexInstanceID)));
            TestEqual(TEXT("binormal sign is preserved"),
                GeneratedBinormalSigns.Get(VertexInstanceID),
                SourceBinormalSigns.Get(VertexInstanceID));
            TestTrue(TEXT("vertex color is preserved"),
                GeneratedColors.Get(VertexInstanceID).Equals(ExpectedColor));
            TestTrue(TEXT("second UV channel is preserved"),
                GeneratedUVs.Get(VertexInstanceID, 1).Equals(ExpectedSecondUV));
        }
    }

    const TArray<FSkeletalMaterial>& GeneratedMaterials = Result.GeneratedPreview
        ? Result.GeneratedPreview->GetMaterials()
        : TArray<FSkeletalMaterial>();
    TestEqual(TEXT("material slot count and empty slots are preserved"),
        GeneratedMaterials.Num(), Materials.Num());
    for (int32 Index = 0; Index < FMath::Min(GeneratedMaterials.Num(), Materials.Num()); ++Index)
    {
        TestTrue(TEXT("asset material assignment is preserved"),
            GeneratedMaterials[Index].MaterialInterface == Materials[Index].MaterialInterface);
        TestEqual(TEXT("material slot order and names are preserved"),
            GeneratedMaterials[Index].MaterialSlotName, Materials[Index].MaterialSlotName);
    }

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewSourceFailuresTest,
    "MtoULiveLink.Editor.Preview.SourceFailures",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewSourceFailuresTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    USkeletalMesh* Driver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUPreviewFailureWorld"));
    UStaticMesh* ValidPreview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUPreviewFailureWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = NewObject<UStaticMesh>(WorldPackage);

    const FMtoUPreviewPreparationResult MissingSource = Actor
        ? MtoUPreparePreview(*Actor, *Binding)
        : FMtoUPreviewPreparationResult();
    TestTrue(TEXT("missing LOD0 source data fails without RenderData fallback"),
        !MissingSource.bSucceeded
        && MissingSource.GeneratedPreview == nullptr
        && MissingSource.FailureStage == EMtoUPreviewBuildStage::Preflight
        && MissingSource.Diagnostics.Contains(TEXT("source data is unavailable")));

    USkeletalMesh* MalformedDriver = Driver
        ? NewObject<USkeletalMesh>(WorldPackage, NAME_None, RF_Transient)
        : nullptr;
    if (MalformedDriver && Driver)
    {
        MalformedDriver->SetSkeleton(Driver->GetSkeleton());
        MalformedDriver->SetRefSkeleton(Driver->GetRefSkeleton());
        FMeshDescription IndependentDescription;
        if (Driver->CloneMeshDescription(0, IndependentDescription))
        {
            MalformedDriver->SetNumSourceModels(1);
            MalformedDriver->CreateMeshDescription(0, MoveTemp(IndependentDescription));
        }
    }
    FMeshDescription* MalformedDescription = MalformedDriver
        ? MalformedDriver->GetMeshDescription(0)
        : nullptr;
    if (MalformedDescription)
    {
        FSkeletalMeshAttributes MalformedAttributes(*MalformedDescription);
        MalformedAttributes.GetBoneNames().Set(0, FName(TEXT("MissingInfluenceBone")));
    }
    Binding->SkeletalMesh = MalformedDriver;
    Binding->PreviewStaticMesh = ValidPreview;
    const FMtoUPreviewPreparationResult MissingInfluence = Actor
        ? MtoUPreparePreview(*Actor, *Binding)
        : FMtoUPreviewPreparationResult();
    AddInfo(MissingInfluence.Diagnostics);
    TestTrue(TEXT("a source influence bone absent from target skeleton is blocking"),
        !MissingInfluence.bSucceeded
        && MissingInfluence.GeneratedPreview == nullptr
        && MissingInfluence.FailureStage == EMtoUPreviewBuildStage::GeometryConversion
        && MissingInfluence.Diagnostics.Contains(TEXT("absent from the target skeleton")));

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewQualityBoundaryTest,
    "MtoULiveLink.Editor.Preview.QualityBoundaries",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewQualityBoundaryTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FMtoUPreviewQualityThresholds Thresholds;
    const double Epsilon = 1.0e-6;
    FString Reason;

    TestEqual(TEXT("average distance immediately below the misalignment bound is not an error by itself"),
        static_cast<uint8>(MtoUEvaluatePreviewQuality(
            0.0, Thresholds.MisalignedNormalizedDistanceAverage - Epsilon, Thresholds, Reason)),
        static_cast<uint8>(EMtoUPreviewQuality::Ready));
    TestEqual(TEXT("average distance immediately above the misalignment bound fails"),
        static_cast<uint8>(MtoUEvaluatePreviewQuality(
            0.0, Thresholds.MisalignedNormalizedDistanceAverage + Epsilon, Thresholds, Reason)),
        static_cast<uint8>(EMtoUPreviewQuality::Error));
    TestTrue(TEXT("the misaligned reason names the boundary"),
        Reason.Contains(TEXT("misaligned")));

    TestEqual(TEXT("ratio immediately below the ready boundary stays Ready"),
        static_cast<uint8>(MtoUEvaluatePreviewQuality(
            Thresholds.MaxReadyInpaintRatio - Epsilon, 0.0, Thresholds, Reason)),
        static_cast<uint8>(EMtoUPreviewQuality::Ready));
    TestEqual(TEXT("ratio immediately above the ready boundary warns"),
        static_cast<uint8>(MtoUEvaluatePreviewQuality(
            Thresholds.MaxReadyInpaintRatio + Epsilon, 0.0, Thresholds, Reason)),
        static_cast<uint8>(EMtoUPreviewQuality::Warning));
    TestEqual(TEXT("ratio immediately below the warning boundary still warns"),
        static_cast<uint8>(MtoUEvaluatePreviewQuality(
            Thresholds.MaxWarningInpaintRatio - Epsilon, 0.0, Thresholds, Reason)),
        static_cast<uint8>(EMtoUPreviewQuality::Warning));
    TestEqual(TEXT("ratio immediately above the warning boundary fails"),
        static_cast<uint8>(MtoUEvaluatePreviewQuality(
            Thresholds.MaxWarningInpaintRatio + Epsilon, 0.0, Thresholds, Reason)),
        static_cast<uint8>(EMtoUPreviewQuality::Error));
    TestTrue(TEXT("every verdict carries a measured reason"),
        !Reason.IsEmpty() && Reason.Contains(FString::SanitizeFloat(Thresholds.MaxWarningInpaintRatio)));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewMisalignmentTest,
    "MtoULiveLink.Editor.Preview.Misalignment",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewMisalignmentTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    USkeletalMesh* Driver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUMisalignedWorld"));
    UStaticMesh* AlignedPreview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    UStaticMesh* MisalignedPreview = Driver ? MakePreview(*Driver, *WorldPackage, false, false, false, true) : nullptr;
    // The binding input drops each preview mid-test; keep the transient fixtures alive.
    TStrongObjectPtr<UStaticMesh> AlignedGuard(AlignedPreview);
    TStrongObjectPtr<UStaticMesh> MisalignedGuard(MisalignedPreview);
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUMisalignedWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = MisalignedPreview;
    if (!Driver || !AlignedPreview || !MisalignedPreview || !Actor)
    {
        AddError(TEXT("misalignment fixtures were not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    Actor->SetBinding(Binding);

    FProperty* PreviewInputProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, PreviewStaticMesh));
    FPropertyChangedEvent PreviewInputChanged(PreviewInputProperty);

    const FMtoUPreviewPreparationResult Misaligned =
        MtoUPreparePreview(*Actor, *Binding);
    AddInfo(Misaligned.Diagnostics);
    TestFalse(TEXT("an intentionally misaligned input cannot produce a usable preview"),
        Misaligned.bSucceeded);
    TestNull(TEXT("the misaligned preparation returns no mesh"), Misaligned.GeneratedPreview);
    TestEqual(TEXT("misalignment is rejected at quality validation of the converted inputs"),
        Misaligned.FailureStage, EMtoUPreviewBuildStage::GeometryConversion);
    TestTrue(TEXT("the misaligned reason names the calibrated bound"),
        Misaligned.Diagnostics.Contains(TEXT("misaligned"))
        && Misaligned.Diagnostics.Contains(*FString::SanitizeFloat(
            FMtoUPreviewQualityThresholds().MisalignedNormalizedDistanceAverage)));

    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = AlignedPreview;
    {
        const FMtoUPreviewReadiness Aligned =
            FMtoUPreviewPreparation::RefreshActor(*Actor);
        TestTrue(TEXT("the aligned input recovers with a complete preview"),
            Aligned.IsUsable() && Actor->GetPreviewReadiness().IsUsable());
    }

    Binding->PreviewStaticMesh = MisalignedPreview;
    Binding->PostEditChangeProperty(PreviewInputChanged);
    TWeakObjectPtr<USkeletalMesh> StaleMesh = Actor->GetPreviewReadiness().GeneratedPreview;
    const FMtoUPreviewReadiness Failed =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("a misaligned Refresh transactionally discards stale preview and restores the Driver"),
        !Failed.IsUsable()
        && Failed.GeneratedPreview == nullptr
        && Failed.State == EMtoUPreviewState::Error
        && Failed.Stage == EMtoUPreviewBuildStage::GeometryConversion
        && !StaleMesh.IsValid()
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);

    Binding->PreviewStaticMesh = AlignedPreview;
    Binding->PostEditChangeProperty(PreviewInputChanged);
    TestTrue(TEXT("Refresh recovers after a misaligned attempt"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

namespace
{
using MtoUEditorTest::AppendPartCopy;
using MtoUEditorTest::FMtoUFullCharacterFixtures;
using MtoUEditorTest::MakeFullCharacterFixtures;
using MtoUEditorTest::SetUniformBoneWeights;
using MtoUEditorTest::WriteTransientDriver;
using UE::Geometry::FAxisAlignedBox3d;
using UE::Geometry::FDynamicMesh3;
using UE::Geometry::FIndex3i;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewFullCharacterTest,
    "MtoULiveLink.Editor.Preview.FullCharacter",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewFullCharacterTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUFullCharacterWorld"));
    const FString PackageFilename = FPackageName::LongPackageNameToFilename(
        WorldPackage->GetName(), FPackageName::GetAssetPackageExtension());
    FMtoUFullCharacterFixtures Fixtures;
    TestTrue(TEXT("full-character fixtures are created"),
        MakeFullCharacterFixtures(*WorldPackage, *this, Fixtures));
    if (!Fixtures.IsValid())
    {
        AddError(TEXT("full-character fixtures were not created"));
        return false;
    }
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUFullCharacterWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    Binding->SkeletalMesh = Fixtures.FullDriver;
    Binding->PreviewStaticMesh = Fixtures.Preview;
    if (!Actor || World == nullptr)
    {
        AddError(TEXT("full-character world was not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    Actor->SetBinding(Binding);
    TestTrue(TEXT("Animation preview keeps showing the complete Driver before Refresh"),
        Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Fixtures.FullDriver);

    TArray<EMtoUPreviewBuildStage> ObservedStages;
    const FMtoUPreviewPreparationResult Result = MtoUPreparePreview(
        *Actor, *Binding,
        [&ObservedStages](EMtoUPreviewBuildStage Stage) { ObservedStages.Add(Stage); });
    AddInfo(Result.Diagnostics);
    AddInfo(Result.Summary);
    TestTrue(TEXT("full-character Driver builds a garment-only Generated Preview"),
        Result.bSucceeded && Result.GeneratedPreview != nullptr);
    TestTrue(TEXT("resolved garment slots are retained for full-character display"),
        Result.DriverGarmentMaterialSlotIndices == TArray<int32>({3, 4, 5}));
    TestEqual(TEXT("all five preparation stages remain observable"),
        ObservedStages.Num(), 5);
    TestTrue(TEXT("diagnostics identify the resolved regions and verdict"),
        Result.Diagnostics.Contains(TEXT("garment region"))
        && Result.Diagnostics.Contains(TEXT("matched Preview coverage"))
        && Result.Diagnostics.Contains(TEXT("verdict")));
    TestTrue(TEXT("artist summary names the modified Preview parts"),
        Result.Summary.Contains(TEXT("Cloth09_Top_1"))
        && Result.Summary.Contains(TEXT("Cloth09_Bottom_2")));
    TestFalse(TEXT("artist summary omits technical metrics"),
        Result.Summary.Contains(TEXT("tris"))
        || Result.Summary.Contains(TEXT("vertices"))
        || Result.Summary.Contains(TEXT("ms"))
        || Result.Summary.Contains(TEXT("ratio")));
    TestTrue(TEXT("artist summary puts each modified part on its own line"),
        Result.Summary.Contains(TEXT("\n"))
        && !Result.Summary.Contains(TEXT(",")));
    for (const TCHAR* Part : { TEXT("Cloth09_Top_1"), TEXT("Cloth09_Bottom_2") })
    {
        TestEqual(FString::Printf(TEXT("artist summary lists %s once"), Part),
            Result.Summary.Find(Part),
            Result.Summary.Find(Part, ESearchCase::CaseSensitive, ESearchDir::FromEnd));
    }

    // Generated geometry: garment surface only, nothing from other parts.
    const FAxisAlignedBox3d GarmentCheckBounds(
        Fixtures.GarmentBounds.Min - 0.5, Fixtures.GarmentBounds.Max + 0.5);
    bool bGarmentOnlyGeometry = false;
    int32 GeneratedTriangleCount = -1;
    int32 OutsideGarmentCount = 0;
    int32 InsideBodyCount = 0;
    if (Result.GeneratedPreview && Result.GeneratedPreview->HasMeshDescription(0))
    {
        const FMeshDescription* GeneratedDescription =
            Result.GeneratedPreview->GetMeshDescription(0);
        GeneratedTriangleCount = GeneratedDescription->Triangles().Num();
        const TVertexAttributesConstRef<FVector3f> Positions =
            GeneratedDescription->GetVertexPositions();
        bGarmentOnlyGeometry = GeneratedTriangleCount == Fixtures.PreviewTriangleCount;
        for (const FVertexID VertexID : GeneratedDescription->Vertices().GetElementIDs())
        {
            const FVector3d Position(Positions[VertexID]);
            if (!GarmentCheckBounds.Contains(Position))
            {
                ++OutsideGarmentCount;
            }
            if (Fixtures.BodyCoreBounds.Contains(Position))
            {
                ++InsideBodyCount;
            }
        }
        bGarmentOnlyGeometry &= OutsideGarmentCount == 0 && InsideBodyCount == 0;
        AddInfo(FString::Printf(
            TEXT("purity probe: %d generated triangles (preview %d), %d outside garment bounds, %d inside body core"),
            GeneratedTriangleCount, Fixtures.PreviewTriangleCount,
            OutsideGarmentCount, InsideBodyCount));
    }
    TestTrue(TEXT("Generated Preview contains only the Preview garment surface"),
        bGarmentOnlyGeometry);

    TestTrue(TEXT("Generated Preview retains the complete Driver reference skeleton"),
        Result.GeneratedPreview
        && Result.GeneratedPreview->GetRefSkeleton().GetNum()
            == Fixtures.FullDriver->GetRefSkeleton().GetNum()
        && Result.GeneratedPreview->GetSkeleton() == Fixtures.FullDriver->GetSkeleton());

    const TArray<FSkeletalMaterial>& GeneratedMaterials =
        Result.GeneratedPreview ? Result.GeneratedPreview->GetMaterials()
            : TArray<FSkeletalMaterial>();
    TestEqual(TEXT("Generated Preview uses only the Preview material slots"),
        GeneratedMaterials.Num(), 2);
    TestEqual(TEXT("Preview slot names replace the Driver section names"),
        GeneratedMaterials.Num() == 2
            ? GeneratedMaterials[0].MaterialSlotName.ToString()
            : FString(),
        FString(TEXT("Cloth09_Top_1")));
    TestEqual(TEXT("second Preview slot name is preserved"),
        GeneratedMaterials.Num() == 2
            ? GeneratedMaterials[1].MaterialSlotName.ToString()
            : FString(),
        FString(TEXT("Cloth09_Bottom_2")));

    // Morph filtering: only the garment morph reaches the generated library.
    const auto GeneratedMorph = [&Result](const TCHAR* Name) -> UMorphTarget*
    {
        return Result.GeneratedPreview
            ? Result.GeneratedPreview->FindMorphTarget(FName(Name))
            : nullptr;
    };
    TestEqual(TEXT("only nonzero garment-surface Morphs are generated"),
        Result.MorphTargetCount, 1);
    TestEqual(TEXT("body, face, and hair Morphs are skipped entirely"),
        Result.SkippedMorphTargetCount, 3);
    TestNotNull(TEXT("garment Morph is present in the Generated library"),
        GeneratedMorph(TEXT("GarmentFlare")));
    TestNull(TEXT("arm attachment Morph is absent from the Generated library"),
        GeneratedMorph(TEXT("ArmRaise")));
    TestNull(TEXT("face Morph is absent from the Generated library"),
        GeneratedMorph(TEXT("FaceBlink")));
    TestNull(TEXT("hair Morph is absent from the Generated library"),
        GeneratedMorph(TEXT("HairSway")));

    // Model preview layers the generated garment over the Driver's untouched
    // body, face, hair, and attachment material slots.
    Actor->GetSkeletalMeshComponent()->SetLightingChannels(false, true, false);
    Actor->GetSkeletalMeshComponent()->SetCastInsetShadow(true);
    const FMtoUPreviewReadiness RefreshResult =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("explicit Refresh readies the garment preview"),
        RefreshResult.IsUsable()
        && (RefreshResult.State == EMtoUPreviewState::Ready
            || RefreshResult.State == EMtoUPreviewState::Warning)
        && Actor->GetPreviewReadiness().IsUsable());
    TestTrue(TEXT("Model preview displays the Generated Preview garment"),
        Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
            == RefreshResult.GeneratedPreview);
    TArray<USkeletalMeshComponent*> DisplayMeshes;
    Actor->GetComponents(DisplayMeshes);
    USkeletalMeshComponent** DriverDisplayEntry = DisplayMeshes.FindByPredicate(
        [Actor](const USkeletalMeshComponent* Component)
        {
            return Component != Actor->GetSkeletalMeshComponent();
        });
    USkeletalMeshComponent* DriverDisplay =
        DriverDisplayEntry ? *DriverDisplayEntry : nullptr;
    TestTrue(TEXT("Model preview keeps the original Driver as the character display"),
        DriverDisplay && DriverDisplay->GetSkeletalMeshAsset() == Fixtures.FullDriver);
    TestEqual(TEXT("Driver character display stays on the generated garment's LOD0"),
        DriverDisplay ? DriverDisplay->GetForcedLOD() : 0, 1);
    TestTrue(TEXT("hidden Driver display inherits the editable display lighting settings"),
        DriverDisplay
        && !DriverDisplay->LightingChannels.bChannel0
        && DriverDisplay->LightingChannels.bChannel1
        && !DriverDisplay->LightingChannels.bChannel2
        && DriverDisplay->bCastInsetShadow);
    for (const int32 VisibleSlot : {0, 1, 2, 6})
    {
        TestTrue(FString::Printf(TEXT("Driver slot %d remains visible"), VisibleSlot),
            DriverDisplay && DriverDisplay->IsMaterialSectionShown(VisibleSlot, 0));
    }
    for (const int32 HiddenSlot : {3, 4, 5})
    {
        TestFalse(FString::Printf(TEXT("original garment slot %d is hidden"), HiddenSlot),
            DriverDisplay && DriverDisplay->IsMaterialSectionShown(HiddenSlot, 0));
    }

    const FTransform ComparisonTransform = Actor->GetActorTransform();
    TestTrue(TEXT("ready Generated Preview enables garment comparison"),
        Actor->CanCompareGarments());
    for (int32 Switch = 0; Switch < 3; ++Switch)
    {
        FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(Actor);
        TestTrue(TEXT("Details switches to the original garment without replacing the Preview"),
            Actor->GetDisplayTarget() == EMtoUDisplayTarget::OriginalGarment
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == RefreshResult.GeneratedPreview
            && DriverDisplay && DriverDisplay->GetSkeletalMeshAsset() == Fixtures.FullDriver
            && Actor->GetPreviewReadiness().GeneratedPreview == RefreshResult.GeneratedPreview
            && Actor->GetPreviewReadiness().State == RefreshResult.State
            && Actor->GetActorTransform().Equals(ComparisonTransform));
        for (int32 Slot = 0; Slot < GeneratedMaterials.Num(); ++Slot)
        {
            TestFalse(TEXT("Generated garment is hidden during original comparison"),
                Actor->GetSkeletalMeshComponent()->IsMaterialSectionShown(Slot, 0));
        }
        for (const int32 Slot : {0, 1, 2, 3, 4, 5, 6})
        {
            TestTrue(TEXT("original garment and body remain visible"),
                DriverDisplay && DriverDisplay->IsMaterialSectionShown(Slot, 0));
        }
        FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(Actor);
        TestTrue(TEXT("Details restores the same Generated Preview"),
            Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetPreviewReadiness().GeneratedPreview == RefreshResult.GeneratedPreview);
        for (int32 Slot = 0; Slot < GeneratedMaterials.Num(); ++Slot)
        {
            TestTrue(TEXT("Generated garment is visible again"),
                Actor->GetSkeletalMeshComponent()->IsMaterialSectionShown(Slot, 0));
        }
        for (const int32 Slot : {3, 4, 5})
        {
            TestFalse(TEXT("only resolved original garment slots hide again"),
                DriverDisplay && DriverDisplay->IsMaterialSectionShown(Slot, 0));
        }
    }

    TestTrue(TEXT("original garment can be selected before an input invalidation"),
        Actor->ShowOriginalGarment());
    // Reimport invalidates and requires explicit Refresh again.
    if (GEditor)
    {
        GEditor->GetEditorSubsystem<UImportSubsystem>()->BroadcastAssetReimport(Fixtures.Preview);
    }
    TestTrue(TEXT("source Reimport marks Dirty and hides the stale garment"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == nullptr
        && DriverDisplay && DriverDisplay->GetSkeletalMeshAsset() == nullptr);
    TestFalse(TEXT("dirty Preview cannot compare or restore stale geometry"),
        Actor->CanCompareGarments() || Actor->ShowOriginalGarment()
        || Actor->RestoreGeneratedGarment());
    TestTrue(TEXT("Refresh restores comparison after input invalidation"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable()
        && Actor->ShowOriginalGarment());
    Actor->NotifyGeneratedPreviewDeleted();
    TestTrue(TEXT("deleting Preview during original comparison clears both displays"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Fixtures.FullDriver
        && DriverDisplay && DriverDisplay->GetSkeletalMeshAsset() == nullptr
        && !Actor->CanCompareGarments());
    TestFalse(TEXT("normal Refresh creates no .uasset on the filesystem"),
        IFileManager::Get().FileExists(*PackageFilename));

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewGarmentOverrideTest,
    "MtoULiveLink.Editor.Preview.GarmentOverride",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewGarmentOverrideTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUGarmentOverrideWorld"));
    FMtoUFullCharacterFixtures Fixtures;
    TestTrue(TEXT("garment-override fixtures are created"),
        MakeFullCharacterFixtures(*WorldPackage, *this, Fixtures));
    if (!Fixtures.IsValid())
    {
        AddError(TEXT("garment-override fixtures were not created"));
        return false;
    }
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUGarmentOverrideWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    if (!Actor || World == nullptr)
    {
        AddError(TEXT("garment-override world was not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    Binding->SkeletalMesh = Fixtures.FullDriver;
    Binding->PreviewStaticMesh = Fixtures.Preview;
    Actor->SetBinding(Binding);

    const FProperty* OverrideProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, DriverGarmentSlotOverride));
    TestTrue(TEXT("the advanced Driver garment slot override property exists and is editor-visible"),
        OverrideProperty != nullptr && OverrideProperty->HasAnyPropertyFlags(CPF_Edit));
    FPropertyChangedEvent OverrideChanged(
        const_cast<FProperty*>(OverrideProperty));

    const FName UpperA(TEXT("Garment_Upper_A"));
    const FName UpperB(TEXT("Garment_Upper_B"));
    const FName Lower(TEXT("Garment_Lower"));

    // Serialization: the override persists stable imported slot names, never
    // numeric section indices.
    Binding->DriverGarmentSlotOverride = {UpperA, UpperB, Lower};
    UMtoULiveLinkBinding* RoundTrip = DuplicateObject<UMtoULiveLinkBinding>(
        Binding, WorldPackage, TEXT("GarmentOverrideRoundTrip"));
    TestTrue(TEXT("saving/loading a binding preserves the unambiguous override unchanged"),
        RoundTrip
            && RoundTrip->DriverGarmentSlotOverride == TArray<FName>({UpperA, UpperB, Lower}));

    // Manual success crosses the whole Preview preparation seam: conversion,
    // transfer against the resolved surface, Morph filtering, Generated
    // Preview ownership, and readiness propagation.
    const FMtoUPreviewPreparationResult Manual =
        MtoUPreparePreview(*Actor, *Binding);
    AddInfo(Manual.Diagnostics);
    TestTrue(TEXT("a valid multi-slot override builds the complete preview"),
        Manual.bSucceeded && Manual.GeneratedPreview != nullptr);
    TestTrue(TEXT("diagnostics distinguish manual from automatic selection"),
        Manual.bManualGarmentSource
            && Manual.Diagnostics.Contains(TEXT("Manual"))
            && Manual.Diagnostics.Contains(TEXT("manual slots")));
    TestTrue(TEXT("the manual result keeps full matched coverage"),
        Manual.MatchedPreviewCoverage > 0.999);
    TestTrue(TEXT("the manual result projects only garment Morphs"),
        Manual.MorphTargetCount == 1 && Manual.SkippedMorphTargetCount == 3);
    TestTrue(TEXT("the manual Generated Preview keeps the complete Driver skeleton"),
        Manual.GeneratedPreview
            && Manual.GeneratedPreview->GetRefSkeleton().GetNum()
                == Fixtures.FullDriver->GetRefSkeleton().GetNum());

    const FMtoUPreviewReadiness Ready =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("the ready override preview is displayed"),
        Ready.IsUsable()
        && Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Ready.GeneratedPreview);

    // A partial multi-slot selection fails transactionally across the seam
    // instead of transferring against the full character.
    Binding->DriverGarmentSlotOverride = {UpperA};
    Binding->PostEditChangeProperty(OverrideChanged);
    const FMtoUPreviewReadiness Partial =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    AddInfo(Partial.Diagnostics);
    TestTrue(TEXT("a partial override fails transactionally through the refresh seam"),
        !Partial.IsUsable()
        && Partial.GeneratedPreview == nullptr
        && Partial.State == EMtoUPreviewState::Error
        && Partial.Stage == EMtoUPreviewBuildStage::GeometryConversion
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Fixtures.FullDriver);

    // Driver Reimport invalidates readiness, and a stale override keeps
    // failing through RefreshActor instead of silently returning to Auto.
    Binding->DriverGarmentSlotOverride = {UpperA, UpperB, Lower};
    Binding->PostEditChangeProperty(OverrideChanged);
    for (FSkeletalMaterial& Slot : Fixtures.FullDriver->GetMaterials())
    {
        if (Slot.MaterialSlotName == UpperA || Slot.MaterialSlotName == UpperB
            || Slot.MaterialSlotName == Lower)
        {
            Slot.ImportedMaterialSlotName =
                *(Slot.MaterialSlotName.ToString() + TEXT("_Renamed"));
            Slot.MaterialSlotName = Slot.ImportedMaterialSlotName;
        }
    }
    if (GEditor)
    {
        GEditor->GetEditorSubsystem<UImportSubsystem>()->BroadcastAssetReimport(
            Fixtures.FullDriver);
    }
    TestTrue(TEXT("Driver Reimport marks readiness Dirty and hides the stale garment"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && !Actor->GetPreviewReadiness().IsUsable());
    const FMtoUPreviewReadiness Stale =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    AddInfo(Stale.Diagnostics);
    TestTrue(TEXT("a stale override keeps failing after Reimport instead of returning to Auto"),
        !Stale.IsUsable()
        && Stale.GeneratedPreview == nullptr
        && Stale.Diagnostics.Contains(TEXT("unknown Driver material slot"))
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Fixtures.FullDriver);

    // Clearing the override recovers the safe automatic preview.
    Binding->DriverGarmentSlotOverride.Reset();
    Binding->PostEditChangeProperty(OverrideChanged);
    TestTrue(TEXT("clearing the override leaves readiness Dirty"),
        Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
        && !Actor->GetPreviewReadiness().IsUsable());
    const FMtoUPreviewReadiness AutoAgain =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    AddInfo(AutoAgain.Diagnostics);
    TestTrue(TEXT("clearing back to Auto recovers the safe automatic preview"),
        AutoAgain.IsUsable()
            && AutoAgain.GeneratedPreview != nullptr
            && AutoAgain.Diagnostics.Contains(TEXT("Auto selection"))
            && Actor->GetPreviewReadiness().IsUsable());

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUFullCharacterQualityCorpusTest,
    "MtoULiveLink.Editor.Preview.FullCharacterQualityCorpus",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUFullCharacterQualityCorpusTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUFullCharacterQuality"));
    FMtoUFullCharacterFixtures Fixtures;
    TestTrue(TEXT("full-character quality fixtures are created"),
        MakeFullCharacterFixtures(*WorldPackage, *this, Fixtures));
    if (!Fixtures.IsValid())
    {
        AddError(TEXT("full-character quality fixtures were not created"));
        return false;
    }
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUFullCharacterQuality"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    if (!Actor || World == nullptr)
    {
        AddError(TEXT("full-character quality world was not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    Binding->SkeletalMesh = Fixtures.FullDriver;

    struct FMtoUCase { const TCHAR* Name; EMtoUCorpusVariant Variant; bool bExpectFailure; };
    const FMtoUCase Cases[] = {
        {TEXT("SameTopology"), EMtoUCorpusVariant::SameTopology, false},
        {TEXT("LocalRetopology"), EMtoUCorpusVariant::LocalRetopology, false},
        {TEXT("DoubleLayerSeams"), EMtoUCorpusVariant::DoubleLayerSeams, false},
        {TEXT("MisalignedNegative"), EMtoUCorpusVariant::Misaligned, true},
    };
    for (const FMtoUCase& Case : Cases)
    {
        UStaticMesh* VariantPreview = MakeCorpusPreview(
            *Fixtures.FullDriver, Fixtures.Preview, *WorldPackage, Case.Variant);
        TStrongObjectPtr<UStaticMesh> VariantGuard(VariantPreview);
        if (!VariantPreview)
        {
            AddError(FString::Printf(
                TEXT("full-character corpus variant %s was not created"), Case.Name));
            continue;
        }
        Binding->PreviewStaticMesh = VariantPreview;
        FEnsureScope InpaintEnsureScope;
        const double StartSeconds = FPlatformTime::Seconds();
        const FMtoUPreviewPreparationResult Result =
            MtoUPreparePreview(*Actor, *Binding);
        const double TotalMilliseconds = (FPlatformTime::Seconds() - StartSeconds) * 1000.0;

        AddInfo(FString::Printf(
            TEXT("{\"corpus\":\"full-character\",\"case\":\"%s\",\"vertices\":%d,"
                "\"inpaint_ratio\":%.5f,\"distance_avg\":%.6f,\"distance_max\":%.6f,"
                "\"garment_source_regions\":%d,\"garment_source_triangles\":%d,"
                "\"matched_preview_coverage\":%.4f,\"total_refresh_ms\":%.1f}"),
            Case.Name,
            Result.VertexCount,
            Result.InpaintLowConfidenceRatio,
            Result.SurfaceDistanceAverage,
            Result.SurfaceDistanceMax,
            Result.GarmentSourceRegionCount,
            Result.GarmentSourceTriangleCount,
            Result.MatchedPreviewCoverage,
            TotalMilliseconds));
        AddInfo(Result.Diagnostics);

        if (Case.bExpectFailure)
        {
            TestTrue(FString::Printf(TEXT("%s fails transactionally through the full character"), Case.Name),
                !Result.bSucceeded
                && Result.GeneratedPreview == nullptr
                && Result.FailureStage == EMtoUPreviewBuildStage::GeometryConversion
                && Result.Diagnostics.Contains(TEXT("misaligned")));
        }
        else
        {
            TestTrue(FString::Printf(TEXT("%s stays inside the calibrated envelope"), Case.Name),
                Result.bSucceeded
                && Result.GeneratedPreview != nullptr
                && Result.Quality != EMtoUPreviewQuality::Error
                && Result.MatchedPreviewCoverage > 0.999
                && Result.SurfaceDistanceAverage
                    <= FMtoUPreviewQualityThresholds().MisalignedNormalizedDistanceAverage);
        }
    }

    // Metric normalization evidence: the full-character and garment-only
    // fixtures contain identical garment pieces, so a whole-surface
    // 0.1%-diagonal shift must yield identical normalized metrics despite the
    // full character's larger bounds.
    {
        TStrongObjectPtr<UStaticMesh> ShiftedPreview(MakeCorpusPreview(
            *Fixtures.FullDriver, Fixtures.Preview, *WorldPackage,
            EMtoUCorpusVariant::SmallMisalignment));
        Binding->DriverGarmentSlotOverride = {
            FName(TEXT("Garment_Upper_A")),
            FName(TEXT("Garment_Upper_B")),
            FName(TEXT("Garment_Lower"))};
        Binding->SkeletalMesh = Fixtures.FullDriver;
        Binding->PreviewStaticMesh = ShiftedPreview.Get();
        const FMtoUPreviewPreparationResult Full =
            MtoUPreparePreview(*Actor, *Binding);
        Binding->DriverGarmentSlotOverride = {
            FName(TEXT("Garment_Upper_A"))};
        Binding->SkeletalMesh = Fixtures.GarmentOnlyDriver;
        const FMtoUPreviewPreparationResult Legacy =
            MtoUPreparePreview(*Actor, *Binding);
        Binding->DriverGarmentSlotOverride.Reset();
        Binding->SkeletalMesh = Fixtures.FullDriver;
        AddInfo(Full.Diagnostics);
        AddInfo(Legacy.Diagnostics);
        AddInfo(FString::Printf(
            TEXT("normalization equivalence (0.001 shift): full avg %.12f rms %.12f vs legacy avg %.12f rms %.12f"),
            Full.SurfaceDistanceAverage, Full.SurfaceDistanceRms,
            Legacy.SurfaceDistanceAverage, Legacy.SurfaceDistanceRms));
        TestTrue(TEXT("resolved-garment normalization is unaffected by complete-character bounds"),
            Full.bSucceeded && Legacy.bSucceeded
            && Full.GarmentSourceTriangleCount == Legacy.GarmentSourceTriangleCount
            && Full.SurfaceDistanceAverage > 0.0
            && FMath::Abs(Full.SurfaceDistanceAverage
                - Legacy.SurfaceDistanceAverage) < 1.0e-9
            && FMath::Abs(Full.SurfaceDistanceRms
                - Legacy.SurfaceDistanceRms) < 1.0e-9);
    }

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUReducedTopologyTest,
    "MtoULiveLink.Editor.Preview.ReducedTopology",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUReducedTopologyTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UPackage* Package = CreatePackage(TEXT("/Temp/MtoUReducedTopology"));
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUReducedTopology"), Package, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    if (!Actor)
    {
        if (World) { World->DestroyWorld(false); }
        return false;
    }
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(Package);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    Actor->SetBinding(Binding);
    const TArray<FName> GarmentSlots = {
        FName(TEXT("Garment_Upper_A")), FName(TEXT("Garment_Upper_B")),
        FName(TEXT("Garment_Lower"))};
    struct FRow { int32 Pokes; int32 Triangles; bool bAutoAccepted; };
    // Nearest attainable even triangle counts on either side of 72 / 1.7,
    // plus the original and a threefold density difference.
    const FRow Rows[] = {{-1, 72, true}, {10, 44, true}, {9, 42, false}, {0, 24, false}};
    for (const FRow& Row : Rows)
    {
        FMtoUFullCharacterFixtures Fixtures;
        if (!MakeFullCharacterFixtures(*Package, *this, Fixtures, Row.Pokes))
        {
            AddError(TEXT("reduced-topology fixture creation failed"));
            continue;
        }
        TestEqual(TEXT("Preview density is deterministic"), Fixtures.PreviewTriangleCount, Row.Triangles);
        Binding->SkeletalMesh = Fixtures.FullDriver;
        Binding->PreviewStaticMesh = Fixtures.Preview;
        Binding->DriverGarmentSlotOverride.Reset();
        FEnsureScope InpaintEnsureScope;
        const FMtoUPreviewPreparationResult Auto = MtoUPreparePreview(*Actor, *Binding);
        AddInfo(Auto.Diagnostics);
        TestEqual(TEXT("Auto respects the measured reduction boundary"), Auto.bSucceeded, Row.bAutoAccepted);
        if (Row.bAutoAccepted)
        {
            TestTrue(TEXT("Auto selects only the two garment regions and their slots"),
                Auto.GeneratedPreview && Auto.Quality != EMtoUPreviewQuality::Error
                && Auto.GarmentSourceRegionCount == 2 && Auto.GarmentSourceTriangleCount == 72
                && Auto.DriverGarmentMaterialSlotIndices == TArray<int32>({3, 4, 5}));
        }
        else
        {
            TestTrue(TEXT("the reduction limit fails transactionally in the source-mass category"),
                !Auto.GeneratedPreview && Auto.Quality == EMtoUPreviewQuality::Error
                && Auto.FailureStage == EMtoUPreviewBuildStage::GeometryConversion
                && Auto.Diagnostics.Contains(TEXT("source-mass boundary"))
                && Auto.Diagnostics.Contains(TEXT("legitimate same-surface reduction"))
                && Auto.Diagnostics.Contains(TEXT("triangle count alone does not prove"))
                && Auto.Diagnostics.Contains(TEXT("Driver Garment Slot Override")));
        }
        const FMtoUPreviewReadiness AutoRefresh = FMtoUPreviewPreparation::RefreshActor(*Actor);
        TestEqual(TEXT("public readiness agrees with the Auto operation"),
            AutoRefresh.IsUsable(), Row.bAutoAccepted);
        if (!Row.bAutoAccepted)
        {
            TestTrue(TEXT("rejected reduction restores Driver with no stale preview"),
                AutoRefresh.State == EMtoUPreviewState::Error && !AutoRefresh.GeneratedPreview
                && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver);
        }

        Binding->DriverGarmentSlotOverride = GarmentSlots;
        const FMtoUPreviewPreparationResult Manual = MtoUPreparePreview(*Actor, *Binding);
        AddInfo(Manual.Diagnostics);
        TestTrue(TEXT("manual control recovers exactly the garment surface at every density"),
            Manual.bSucceeded && Manual.GeneratedPreview && Manual.bManualGarmentSource
            && Manual.Quality != EMtoUPreviewQuality::Error
            && Manual.GarmentSourceRegionCount == 2 && Manual.GarmentSourceTriangleCount == 72
            && Manual.DriverGarmentMaterialSlotIndices == TArray<int32>({3, 4, 5})
            && Manual.MatchedPreviewCoverage > 0.999
            && Manual.SurfaceDistanceMax < 1.e-6);
        TestTrue(TEXT("manual remedy restores usable public readiness"),
            FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());
        AddInfo(FString::Printf(
            TEXT("reduction corpus: Driver=216 garment=72 Preview=%d ratio=%.6f Auto=%s "
                "ManualQuality=%d regions=%d slots=3,4,5 coverage=%.6f distance_max=%.9f inpaint=%.6f"),
            Row.Triangles, 72.0 / Row.Triangles, Auto.bSucceeded ? TEXT("accepted") : TEXT("rejected"),
            static_cast<int32>(Manual.Quality), Manual.GarmentSourceRegionCount,
            Manual.MatchedPreviewCoverage, Manual.SurfaceDistanceMax, Manual.InpaintLowConfidenceRatio));
    }
    World->DestroyWorld(false);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCorpusMeasurementTest,
    "MtoULiveLink.Editor.Preview.QualityCorpus",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCorpusMeasurementTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    const FString OverrideDriverPath
        = FPlatformMisc::GetEnvironmentVariable(TEXT("MTOU_QUALITY_DRIVER"));
    const FString OverridePreviewPath
        = FPlatformMisc::GetEnvironmentVariable(TEXT("MTOU_QUALITY_PREVIEW"));
    // Optional comma-separated Driver Garment Slot Override so external
    // production measurements can exercise the manual resolution path without
    // code changes; an empty value keeps automatic resolution.
    const FString OverrideSlotsRaw
        = FPlatformMisc::GetEnvironmentVariable(TEXT("MTOU_QUALITY_SLOTS"));
    TArray<FName> OverrideSlots;
    if (!OverrideSlotsRaw.IsEmpty())
    {
        TArray<FString> SlotNames;
        OverrideSlotsRaw.ParseIntoArray(SlotNames, TEXT(","), true);
        for (const FString& SlotName : SlotNames)
        {
            OverrideSlots.Add(FName(*SlotName));
        }
    }
    if (!OverrideDriverPath.IsEmpty() || !OverridePreviewPath.IsEmpty())
    {
        // Private production projects reference optional host plugins that
        // headless acceptance hosts may not mount; those loader errors are
        // unrelated to the measured assets and must not fail these rows.
        // Negative occurrence count suppresses every matching loader error.
        AddExpectedError(TEXT("Unknown structure"),
            EAutomationExpectedErrorFlags::Contains, -1);
    }
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUQualityCorpusWorld"));
    USkeletalMesh* Driver = OverrideDriverPath.IsEmpty()
        ? MakeMorphDriver(*WorldPackage)
        : LoadObject<USkeletalMesh>(nullptr, *OverrideDriverPath);
    UStaticMesh* BasePreview = OverridePreviewPath.IsEmpty()
        ? nullptr
        : LoadObject<UStaticMesh>(nullptr, *OverridePreviewPath);
    const FString CorpusName = OverrideDriverPath.IsEmpty()
        ? TEXT("stock-SkeletalCube")
        : FPaths::GetBaseFilename(OverrideDriverPath);
    if (!Driver || (!BasePreview && !OverridePreviewPath.IsEmpty()))
    {
        AddError(TEXT("corpus fixture assets were not loaded"));
        return false;
    }
    TStrongObjectPtr<USkeletalMesh> DriverGuard(Driver);
    TStrongObjectPtr<UStaticMesh> BasePreviewGuard(BasePreview);

    struct FMtoUCorpusCase
    {
        const TCHAR* Name;
        EMtoUCorpusVariant Variant;
        bool bExpectFailure;
    };
    const FMtoUCorpusCase Cases[] = {
        {TEXT("SameTopology"), EMtoUCorpusVariant::SameTopology, false},
        {TEXT("LocalRetopology"), EMtoUCorpusVariant::LocalRetopology, false},
        // The production BasePreview's deliberately inset duplicate layer is
        // outside whole-garment coverage; the stock synthetic shell remains a
        // supported layered warning fixture.
        {TEXT("DoubleLayerSeams"), EMtoUCorpusVariant::DoubleLayerSeams,
            BasePreview != nullptr},
        {TEXT("MisalignedNegative"), EMtoUCorpusVariant::Misaligned, true},
    };

    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUQualityCorpusWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    if (!Actor)
    {
        AddError(TEXT("corpus world was not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    Binding->SkeletalMesh = Driver;
    Binding->DriverGarmentSlotOverride = OverrideSlots;

    for (const FMtoUCorpusCase& Case : Cases)
    {
        UStaticMesh* VariantPreview = MakeCorpusPreview(
            *Driver, BasePreview, *WorldPackage, Case.Variant);
        if (!VariantPreview)
        {
            AddError(FString::Printf(TEXT("corpus variant %s was not created"), Case.Name));
            continue;
        }
        Binding->PreviewStaticMesh = VariantPreview;
        // The public inpaint QP solve fails with a handled ensure on large
        // layered inputs; Refresh falls back to closest-point weights.
        FEnsureScope InpaintEnsureScope;
        const double StartSeconds = FPlatformTime::Seconds();
        const FMtoUPreviewPreparationResult Result =
            MtoUPreparePreview(*Actor, *Binding);
        const double TotalMilliseconds = (FPlatformTime::Seconds() - StartSeconds) * 1000.0;
        const FPlatformMemoryStats Stats = FPlatformMemory::GetStats();

        AddInfo(FString::Printf(
            TEXT("{\"corpus\":\"%s\",\"case\":\"%s\",\"vertices\":%d,\"triangles\":%d,"
                "\"low_confidence\":%d,\"inpaint_ratio\":%.5f,"
                "\"distance_min\":%.6f,\"distance_max\":%.6f,\"distance_avg\":%.6f,\"distance_rms\":%.6f,"
                "\"garment_source_regions\":%d,\"garment_source_triangles\":%d,"
                "\"matched_preview_coverage\":%.4f,\"manual_source\":%s,"
                "\"morph_count\":%d,\"skipped_morphs\":%d,\"sparse_deltas\":%lld,"
                "\"closest_ms\":%.3f,\"inpaint_ms\":%.3f,\"morph_projection_ms\":%.3f,"
                "\"total_refresh_ms\":%.1f,\"peak_physical_mib\":%.1f,\"status\":\"%s\"}"),
            *CorpusName,
            Case.Name,
            Result.VertexCount,
            Result.TriangleCount,
            Result.LowConfidenceVertexCount,
            Result.InpaintLowConfidenceRatio,
            Result.SurfaceDistanceMin,
            Result.SurfaceDistanceMax,
            Result.SurfaceDistanceAverage,
            Result.SurfaceDistanceRms,
            Result.GarmentSourceRegionCount,
            Result.GarmentSourceTriangleCount,
            Result.MatchedPreviewCoverage,
            Result.bManualGarmentSource ? TEXT("true") : TEXT("false"),
            Result.MorphTargetCount,
            Result.SkippedMorphTargetCount,
            Result.SparseMorphDeltaCount,
            Result.ClosestTransferMilliseconds,
            Result.InpaintTransferMilliseconds,
            Result.MorphProjectionMilliseconds,
            TotalMilliseconds,
            Stats.PeakUsedPhysical / (1024.0 * 1024.0),
            Result.bSucceeded
                ? (Result.Quality == EMtoUPreviewQuality::Ready ? TEXT("Ready") : TEXT("Warning"))
                : TEXT("Error")));
        AddInfo(Result.Diagnostics);

        if (OverrideSlots.Num() > 0)
        {
            // External measurement rows collect evidence only: the manual
            // override paths are asserted by the focused GarmentOverride
            // automation, so this harness stays non-fatal per case.
            TestTrue(FString::Printf(TEXT("%s produced a usable preview or an actionable diagnostic"), Case.Name),
                (Result.bSucceeded && Result.GeneratedPreview != nullptr)
                || (!Result.bSucceeded && !Result.Diagnostics.IsEmpty()));
            continue;
        }
        if (Case.bExpectFailure)
        {
            TestTrue(FString::Printf(TEXT("%s fails rather than producing a misleading preview"), Case.Name),
                !Result.bSucceeded
                && Result.GeneratedPreview == nullptr
                && Result.FailureStage == EMtoUPreviewBuildStage::GeometryConversion
                && Result.Diagnostics.Contains(TEXT("misaligned")));
        }
        else
        {
            TestTrue(FString::Printf(TEXT("%s builds within the calibrated envelope"), Case.Name),
                Result.bSucceeded
                && Result.GeneratedPreview != nullptr
                && Result.Quality != EMtoUPreviewQuality::Error
                && Result.SurfaceDistanceAverage
                    <= FMtoUPreviewQualityThresholds().MisalignedNormalizedDistanceAverage);
        }
    }

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULiveLinkFactoriesTest,
    "MtoULiveLink.Editor.Factories",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULiveLinkFactoriesTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UMtoULiveLinkBindingFactory* BindingFactory = NewObject<UMtoULiveLinkBindingFactory>();
    UMtoULiveLinkBinding* Binding = Cast<UMtoULiveLinkBinding>(BindingFactory->FactoryCreateNew(
        UMtoULiveLinkBinding::StaticClass(), GetTransientPackage(), NAME_None,
        RF_Transient, nullptr, GWarn));
    TestNotNull(TEXT("binding factory creates its supported asset"), Binding);
    TestTrue(TEXT("new binding participates in editor transactions"),
        Binding && Binding->HasAnyFlags(RF_Transactional));

    UPlacementSubsystem* PlacementSubsystem = GEditor
        ? GEditor->GetEditorSubsystem<UPlacementSubsystem>()
        : nullptr;
    TestNotNull(TEXT("placement subsystem is available"), PlacementSubsystem);
    UMtoULiveLinkActorFactory* ActorFactory = PlacementSubsystem
        ? Cast<UMtoULiveLinkActorFactory>(PlacementSubsystem
            ->GetAssetFactoryFromFactoryClass(UMtoULiveLinkActorFactory::StaticClass())
            .GetObject())
        : nullptr;
    TestNotNull(TEXT("actor factory is registered with the placement subsystem"),
        ActorFactory);
    if (!ActorFactory)
    {
        return false;
    }
    FText Error;
    TestFalse(TEXT("an empty binding cannot be placed"),
        Binding && ActorFactory->CanCreateActorFrom(FAssetData(Binding), Error));
    TestEqual(TEXT("empty binding gives the actionable placement error"), Error.ToString(),
        FString(TEXT("Select a Skeletal Mesh on the binding before placing it.")));

    if (!Binding)
    {
        return false;
    }
    USkeletalMesh* TemplateMesh = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    TestNotNull(TEXT("stock skeletal mesh template is available"), TemplateMesh);
    if (!TemplateMesh)
    {
        return false;
    }
    Binding->SkeletalMesh = NewObject<USkeletalMesh>(GetTransientPackage(),
        USkeletalMesh::StaticClass(), NAME_None, RF_Transient, TemplateMesh);
    TestTrue(TEXT("placement fixture is transient"),
        Binding->SkeletalMesh->HasAnyFlags(RF_Transient));
    TestTrue(TEXT("a binding with a skeletal mesh can be placed"),
        ActorFactory->CanCreateActorFrom(FAssetData(Binding), Error));

    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    TestNotNull(TEXT("editor world is created"), World);
    const FTransform DropTransform(FRotator(10.0, 20.0, 30.0), FVector(100.0, 200.0, 300.0));
    AddExpectedError(TEXT("has no render data"),
        EAutomationExpectedErrorFlags::Contains, 3);
    AMtoULiveLinkActor* Actor = World
        ? Cast<AMtoULiveLinkActor>(ActorFactory->CreateActor(
            Binding, World->GetCurrentLevel(), DropTransform))
        : nullptr;
    TestNotNull(TEXT("configured binding creates the binding actor"), Actor);
    if (Actor)
    {
        TestTrue(TEXT("spawned actor retains the binding"), Actor->GetBinding() == Binding);
        TestTrue(TEXT("actor factory preserves the drop transform"),
            Actor->GetActorTransform().Equals(DropTransform));
        TestTrue(TEXT("actor factory resolves the asset from the actor"),
            ActorFactory->GetAssetFromActorInstance(Actor) == Binding);

        USkeletalMesh* ReplacementMesh = NewObject<USkeletalMesh>(GetTransientPackage(),
            USkeletalMesh::StaticClass(), NAME_None, RF_Transient, TemplateMesh);
        FProperty* SkeletalMeshProperty = FindFProperty<FProperty>(
            UMtoULiveLinkBinding::StaticClass(),
            GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, SkeletalMesh));
        Binding->PreEditChange(SkeletalMeshProperty);
        Binding->SkeletalMesh = ReplacementMesh;
        FPropertyChangedEvent ChangedEvent(SkeletalMeshProperty);
        Binding->PostEditChangeProperty(ChangedEvent);
        TestTrue(TEXT("placed actor follows skeletal mesh changes on its binding"),
            Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == ReplacementMesh);
    }
    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewInvalidGeometryTest,
    "MtoULiveLink.Editor.Preview.InvalidGeometry",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewInvalidGeometryTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    USkeletalMesh* Driver = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUInvalidGeometryWorld"));
    UStaticMesh* ValidPreview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUInvalidGeometryWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    FProperty* PreviewInputProperty = FindFProperty<FProperty>(
        UMtoULiveLinkBinding::StaticClass(),
        GET_MEMBER_NAME_CHECKED(UMtoULiveLinkBinding, PreviewStaticMesh));
    FPropertyChangedEvent PreviewInputChanged(PreviewInputProperty);
    if (!Driver || !ValidPreview || !Actor)
    {
        AddError(TEXT("invalid-geometry fixtures were not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = ValidPreview;
    Actor->SetBinding(Binding);
    TestTrue(TEXT("valid geometry prepares and readies the preview"),
        MtoUPreparePreview(*Actor, *Binding).bSucceeded
            && FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());

    // NaN Preview coordinates fail at geometry admission, before any weight
    // transfer, Morph projection, or Generated Preview allocation.
    UStaticMesh* NaNPreview = MakePreview(*Driver, *WorldPackage);
    TStrongObjectPtr<UStaticMesh> NaNPreviewGuard(NaNPreview);
    TestNotNull(TEXT("NaN Preview fixture is created"), NaNPreview);
    if (NaNPreview)
    {
        FMeshDescription* Description = NaNPreview->GetMeshDescription(0);
        TVertexAttributesRef<FVector3f> Positions = Description->GetVertexPositions();
        for (const FVertexID VertexID : Description->Vertices().GetElementIDs())
        {
            Positions[VertexID] = FVector3f(std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f);
            break;
        }
        NaNPreview->CommitMeshDescription(0);
    }
    Binding->PreviewStaticMesh = NaNPreview;
    const FMtoUPreviewPreparationResult NaNPreparation = MtoUPreparePreview(*Actor, *Binding);
    AddInfo(NaNPreparation.Diagnostics);
    TestFalse(TEXT("a NaN Preview fails preparation"), NaNPreparation.bSucceeded);
    TestNull(TEXT("a NaN Preview returns no Generated Preview"), NaNPreparation.GeneratedPreview);
    TestEqual(TEXT("a NaN Preview is rejected at geometry conversion"),
        NaNPreparation.FailureStage, EMtoUPreviewBuildStage::GeometryConversion);
    TestTrue(TEXT("the NaN diagnostic names non-finite geometry"),
        NaNPreparation.Diagnostics.Contains(TEXT("non-finite")));

    Binding->PostEditChangeProperty(PreviewInputChanged);
    const FMtoUPreviewReadiness NaNRefresh =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("a NaN Refresh discards stale preview and restores the Driver"),
        !NaNRefresh.IsUsable()
        && NaNRefresh.GeneratedPreview == nullptr
        && NaNRefresh.State == EMtoUPreviewState::Error
        && NaNRefresh.Stage == EMtoUPreviewBuildStage::GeometryConversion
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
        && !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);

    Binding->PreviewStaticMesh = ValidPreview;
    Binding->PostEditChangeProperty(PreviewInputChanged);
    TestTrue(TEXT("Refresh recovers after non-finite geometry rejection"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());

    // NaN Driver coordinates fail the same shared admission gate.
    USkeletalMesh* NaNDriver = NewObject<USkeletalMesh>(
        WorldPackage, NAME_None, RF_Transient);
    TStrongObjectPtr<USkeletalMesh> NaNDriverGuard(NaNDriver);
    NaNDriver->SetSkeleton(Driver->GetSkeleton());
    NaNDriver->SetRefSkeleton(Driver->GetRefSkeleton());
    NaNDriver->CalculateInvRefMatrices();
    FMeshDescription IndependentDescription;
    if (Driver->CloneMeshDescription(0, IndependentDescription))
    {
        NaNDriver->SetNumSourceModels(1);
        NaNDriver->CreateMeshDescription(0, MoveTemp(IndependentDescription));
    }
    FMeshDescription* NaNDriverDescription = NaNDriver->GetMeshDescription(0);
    TestNotNull(TEXT("NaN Driver fixture has LOD0 source data"), NaNDriverDescription);
    if (NaNDriverDescription)
    {
        TVertexAttributesRef<FVector3f> Positions =
            NaNDriverDescription->GetVertexPositions();
        for (const FVertexID VertexID : NaNDriverDescription->Vertices().GetElementIDs())
        {
            Positions[VertexID] = FVector3f(std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f);
            break;
        }
    }
    Binding->SkeletalMesh = NaNDriver;
    Binding->PreviewStaticMesh = ValidPreview;
    const FMtoUPreviewPreparationResult NaNDriverPreparation =
        MtoUPreparePreview(*Actor, *Binding);
    AddInfo(NaNDriverPreparation.Diagnostics);
    TestFalse(TEXT("a NaN Driver fails preparation"), NaNDriverPreparation.bSucceeded);
    TestNull(TEXT("a NaN Driver returns no Generated Preview"),
        NaNDriverPreparation.GeneratedPreview);
    TestEqual(TEXT("a NaN Driver is rejected at geometry conversion"),
        NaNDriverPreparation.FailureStage, EMtoUPreviewBuildStage::GeometryConversion);
    TestTrue(TEXT("the NaN Driver diagnostic names non-finite geometry"),
        NaNDriverPreparation.Diagnostics.Contains(TEXT("non-finite")));
    Binding->SkeletalMesh = Driver;

    // A valid source mesh whose LOD0 has vertices but no triangles fails
    // cleanly instead of entering mass accounting or reporting Ready.
    UStaticMesh* ZeroTrianglePreview = NewObject<UStaticMesh>(
        WorldPackage, NAME_None, RF_Transient);
    TStrongObjectPtr<UStaticMesh> ZeroTriangleGuard(ZeroTrianglePreview);
    FMeshDescription ZeroDescription;
    FStaticMeshAttributes ZeroAttributes(ZeroDescription);
    ZeroAttributes.Register();
    TVertexAttributesRef<FVector3f> ZeroPositions = ZeroAttributes.GetVertexPositions();
    for (const FVector3f Position : {
            FVector3f(0.0f, 0.0f, 0.0f), FVector3f(1.0f, 0.0f, 0.0f),
            FVector3f(0.0f, 1.0f, 0.0f), FVector3f(1.0f, 1.0f, 0.0f) })
    {
        ZeroPositions[ZeroDescription.CreateVertex()] = Position;
    }
    ZeroTrianglePreview->SetNumSourceModels(1);
    ZeroTrianglePreview->CreateMeshDescription(0, MoveTemp(ZeroDescription));
    ZeroTrianglePreview->CommitMeshDescription(0);
    TestTrue(TEXT("zero-triangle Preview exposes LOD0 source data"),
        ZeroTrianglePreview->IsSourceModelValid(0)
            && ZeroTrianglePreview->IsMeshDescriptionValid(0));
    Binding->PreviewStaticMesh = ZeroTrianglePreview;
    const FMtoUPreviewPreparationResult ZeroTrianglePreparation =
        MtoUPreparePreview(*Actor, *Binding);
    AddInfo(ZeroTrianglePreparation.Diagnostics);
    TestFalse(TEXT("a zero-triangle Preview fails preparation"),
        ZeroTrianglePreparation.bSucceeded);
    TestNull(TEXT("a zero-triangle Preview returns no Generated Preview"),
        ZeroTrianglePreparation.GeneratedPreview);
    TestEqual(TEXT("a zero-triangle Preview is rejected at geometry conversion"),
        ZeroTrianglePreparation.FailureStage, EMtoUPreviewBuildStage::GeometryConversion);
    TestTrue(TEXT("the zero-triangle diagnostic names the missing triangles"),
        ZeroTrianglePreparation.Diagnostics.Contains(TEXT("no LOD0 triangles")));

    Binding->PreviewStaticMesh = ValidPreview;
    Binding->PostEditChangeProperty(PreviewInputChanged);
    TestTrue(TEXT("Refresh recovers after the zero-triangle rejection"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());

    // A collinear LOD0 triangle keeps a nonzero bounding box, finite
    // coordinates, and a positive triangle count, but spans no surface; the
    // shared admission gate must reject it transactionally instead of letting
    // a degenerate input reach coverage or mass accounting (#32).
    UDynamicMesh* CollinearSource = NewObject<UDynamicMesh>(WorldPackage);
    CollinearSource->EditMesh([](UE::Geometry::FDynamicMesh3& Mesh)
    {
        const int32 A = Mesh.AppendVertex(FVector3d(0.0, 0.0, 0.0));
        const int32 B = Mesh.AppendVertex(FVector3d(1.0, 0.0, 0.0));
        const int32 C = Mesh.AppendVertex(FVector3d(2.0, 0.0, 0.0));
        Mesh.AppendTriangle(A, B, C);
    });
    UStaticMesh* CollinearPreview = NewObject<UStaticMesh>(
        WorldPackage, NAME_None, RF_Transient);
    TStrongObjectPtr<UStaticMesh> CollinearPreviewGuard(CollinearPreview);
    FGeometryScriptCopyMeshToAssetOptions CollinearWriteOptions;
    CollinearWriteOptions.bEmitTransaction = false;
    CollinearWriteOptions.bReplaceMaterials = true;
    CollinearWriteOptions.NewMaterials.Add(UMaterial::GetDefaultMaterial(MD_Surface));
    CollinearWriteOptions.NewMaterialSlotNames.Add(FName(TEXT("Collinear_Preview")));
    FGeometryScriptMeshWriteLOD CollinearWriteLOD;
    EGeometryScriptOutcomePins CollinearOutcome = EGeometryScriptOutcomePins::Failure;
    UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshToStaticMesh(
        CollinearSource, CollinearPreview, CollinearWriteOptions,
        CollinearWriteLOD, CollinearOutcome, false);
    TestTrue(TEXT("collinear Preview fixture is written with LOD0 source data"),
        CollinearOutcome == EGeometryScriptOutcomePins::Success
            && CollinearPreview->IsSourceModelValid(0)
            && CollinearPreview->IsMeshDescriptionValid(0));
    Binding->PreviewStaticMesh = CollinearPreview;
    const FMtoUPreviewPreparationResult CollinearPreparation =
        MtoUPreparePreview(*Actor, *Binding);
    AddInfo(CollinearPreparation.Diagnostics);
    TestFalse(TEXT("a collinear Preview fails preparation"),
        CollinearPreparation.bSucceeded);
    TestNull(TEXT("a collinear Preview returns no Generated Preview"),
        CollinearPreparation.GeneratedPreview);
    TestEqual(TEXT("a collinear Preview is rejected at geometry conversion"),
        CollinearPreparation.FailureStage, EMtoUPreviewBuildStage::GeometryConversion);
    TestTrue(TEXT("the collinear diagnostic names the missing triangle area"),
        CollinearPreparation.Diagnostics.Contains(TEXT("no usable triangle area")));

    Binding->PostEditChangeProperty(PreviewInputChanged);
    const FMtoUPreviewReadiness CollinearRefresh =
        FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("a collinear Refresh discards stale preview and restores the Driver"),
        !CollinearRefresh.IsUsable()
        && CollinearRefresh.GeneratedPreview == nullptr
        && CollinearRefresh.State == EMtoUPreviewState::Error
        && CollinearRefresh.Stage == EMtoUPreviewBuildStage::GeometryConversion
        && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
        && !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);

    Binding->PreviewStaticMesh = ValidPreview;
    Binding->PostEditChangeProperty(PreviewInputChanged);
    TestTrue(TEXT("Refresh recovers after the collinear rejection"),
        FMtoUPreviewPreparation::RefreshActor(*Actor).IsUsable());

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewRefreshBenchmarkTest,
    "MtoUOptIn.Editor.Preview.RefreshBenchmark",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewRefreshBenchmarkTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUPreviewBenchmarkWorld"));
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUPreviewBenchmarkWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    if (!Actor || !Binding)
    {
        AddError(TEXT("benchmark world was not created"));
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }

    // A selector allows each case's first refresh to be measured in a fresh
    // Editor process. Without it, only the first case is process-cold.
    FString SelectedCase;
    FParse::Value(FCommandLine::Get(), TEXT("MtoUBenchmarkCase="), SelectedCase);
    struct FCase
    {
        const TCHAR* Name;
        int32 GarmentCells;
        int32 OtherCells;
        int32 Morphs;
    };
    const FCase Cases[] = {
        {TEXT("Small"), 0, 0, 5},
        {TEXT("Representative"), 0, 0, 4},
        {TEXT("Library64"), 0, 0, 64},
        {TEXT("GeometryMedium4"), 10, 15, 4},
        {TEXT("GeometryMedium32"), 10, 15, 32},
        {TEXT("GeometryMedium64"), 10, 15, 64},
        {TEXT("GeometryLarge4"), 34, 50, 4},
        {TEXT("GeometryLarge32"), 34, 50, 32},
        {TEXT("GeometryLarge64"), 34, 50, 64},
    };
    bool bFirstRefresh = true;
    bool bMatchedCase = false;
    for (const FCase& Case : Cases)
    {
        if (!SelectedCase.IsEmpty() && SelectedCase != Case.Name)
        {
            continue;
        }
        bMatchedCase = true;
        const bool bSmall = FString(Case.Name) == TEXT("Small");
        FMtoUFullCharacterFixtures Fixtures;
        if (bSmall)
        {
            Fixtures.FullDriver = MakeMorphDriver(*WorldPackage);
            Fixtures.Preview = Fixtures.FullDriver
                ? MakePreview(*Fixtures.FullDriver, *WorldPackage) : nullptr;
        }
        else if (!MakeFullCharacterFixtures(*WorldPackage, *this, Fixtures,
            -1, Case.GarmentCells, Case.OtherCells))
        {
            AddError(FString::Printf(TEXT("%s fixture creation failed"), Case.Name));
            continue;
        }
        USkeletalMesh* Driver = Fixtures.FullDriver;
        UStaticMesh* Preview = Fixtures.Preview;
        TStrongObjectPtr<USkeletalMesh> DriverGuard(Driver);
        TStrongObjectPtr<USkeletalMesh> GarmentGuard(Fixtures.GarmentOnlyDriver);
        TStrongObjectPtr<UStaticMesh> PreviewGuard(Preview);
        if (!Driver || !Preview)
        {
            AddError(TEXT("benchmark input assets are missing"));
            continue;
        }
        for (int32 Index = 0; Index < Case.Morphs - (bSmall ? 5 : 4); ++Index)
        {
            TestTrue(TEXT("benchmark uniform Morph is registered"), AddUniformMorph(*Driver,
                FName(*FString::Printf(TEXT("BenchMorph%02d"), Index)),
                FVector3f(0.1f * (Index + 1), 0.05f * (Index + 1), 0.02f * (Index + 1))));
        }
        Driver->InitMorphTargets();
        TestEqual(TEXT("input library size"), Driver->GetMorphTargets().Num(), Case.Morphs);
        // Fix the selected garment independently of dense proximity sampling,
        // matching the explicit garment-slot workflow in the historical C01 run.
        Binding->DriverGarmentSlotOverride.Reset();
        if (Case.GarmentCells > 0)
        {
            Binding->DriverGarmentSlotOverride = {FName(TEXT("Garment_Upper_A")),
                FName(TEXT("Garment_Upper_B")), FName(TEXT("Garment_Lower"))};
        }
        Binding->SkeletalMesh = Driver;
        Binding->PreviewStaticMesh = Preview;
        Actor->SetBinding(nullptr);
        Actor->SetBinding(Binding);
        const FMeshDescription* Input = Preview->GetMeshDescription(0);
        const FMeshDescription* DriverInput = Driver->GetMeshDescription(0);
        if (!Input || !DriverInput)
        {
            AddError(TEXT("benchmark inputs have no LOD0 descriptions"));
            continue;
        }
        if (Case.GarmentCells > 0)
        {
            TestEqual(TEXT("declared garment geometry scale"), Input->Triangles().Num(),
                24 * Case.GarmentCells * Case.GarmentCells);
            TestEqual(TEXT("declared full-character geometry scale"), DriverInput->Triangles().Num(),
                24 * Case.GarmentCells * Case.GarmentCells + 48 * Case.OtherCells * Case.OtherCells);
        }
        for (int32 Run = 0; Run < 4; ++Run)
        {
            // Release abandoned scratch/output from previous runs before sampling.
            // The actor still retains the previous committed output for warmed runs.
            CollectGarbage(RF_NoFlags);
            const FPlatformMemoryStats Before = FPlatformMemory::GetStats();
            double Stages[6] = {};
            EMtoUPreviewBuildStage PreviousStage = EMtoUPreviewBuildStage::None;
            const double Start = FPlatformTime::Seconds();
            double StageStart = Start;
            const FMtoUPreviewReadiness Result = FMtoUPreviewPreparation::RefreshActor(*Actor,
                [&](EMtoUPreviewBuildStage Stage)
                {
                    const double Now = FPlatformTime::Seconds();
                    Stages[static_cast<int32>(PreviousStage)] += (Now - StageStart) * 1000.0;
                    PreviousStage = Stage;
                    StageStart = Now;
                });
            const double End = FPlatformTime::Seconds();
            Stages[static_cast<int32>(PreviousStage)] += (End - StageStart) * 1000.0;
            const FPlatformMemoryStats After = FPlatformMemory::GetStats();
            AddInfo(FString::Printf(TEXT("%s run %d: %s"), Case.Name, Run, *Result.Diagnostics));
            USkeletalMesh* Generated = Result.GeneratedPreview;
            bool bOutputOK = Result.IsUsable() && Generated
                && Generated->HasAnyFlags(RF_Transient) && Generated->GetOuter() == Actor
                && Actor->GetPreviewReadiness().GeneratedPreview == Generated
                && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
                && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Generated;
            const FMeshDescription* Output = Generated ? Generated->GetMeshDescription(0) : nullptr;
            bOutputOK &= Output && Output->Vertices().Num() == Input->Vertices().Num()
                && Output->Triangles().Num() == Input->Triangles().Num();
            if (Output)
            {
                // Compare the complete position multiset, independent of vertex reindexing.
                TArray<FVector3f> ExpectedPositions, ActualPositions;
                for (const FVertexID ID : Input->Vertices().GetElementIDs())
                {
                    ExpectedPositions.Add(Input->GetVertexPositions()[ID]);
                }
                for (const FVertexID ID : Output->Vertices().GetElementIDs())
                {
                    ActualPositions.Add(Output->GetVertexPositions()[ID]);
                }
                const auto PositionLess = [](const FVector3f& A, const FVector3f& B)
                {
                    return A.X != B.X ? A.X < B.X : (A.Y != B.Y ? A.Y < B.Y : A.Z < B.Z);
                };
                ExpectedPositions.Sort(PositionLess);
                ActualPositions.Sort(PositionLess);
                for (int32 Index = 0; Index < FMath::Min(ExpectedPositions.Num(), ActualPositions.Num()); ++Index)
                {
                    bOutputOK &= ExpectedPositions[Index].Equals(ActualPositions[Index], 0.001f);
                }
            }
            UDynamicMesh* Readback = NewObject<UDynamicMesh>(GetTransientPackage());
            FGeometryScriptCopyMeshFromAssetOptions ReadOptions;
            FGeometryScriptMeshReadLOD ReadLOD;
            ReadLOD.LODType = EGeometryScriptLODType::SourceModel;
            EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
            if (Generated)
            {
                UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(
                    Generated, Readback, ReadOptions, ReadLOD, Outcome);
            }
            bool bWeightsOK = Outcome == EGeometryScriptOutcomePins::Success;
            const FDynamicMesh3& Mesh = Readback->GetMeshRef();
            const auto* Weights = Mesh.HasAttributes() ? Mesh.Attributes()->GetSkinWeightsAttribute(
                FSkeletalMeshAttributes::DefaultSkinWeightProfileName) : nullptr;
            bWeightsOK &= Weights != nullptr;
            if (Weights)
            {
                for (const int32 VertexID : Mesh.VertexIndicesItr())
                {
                    UE::AnimationCore::FBoneWeights Influences;
                    Weights->GetValue(VertexID, Influences);
                    float Sum = 0.0f;
                    bWeightsOK &= Influences.Num() > 0;
                    for (const auto& Influence : Influences)
                    {
                        Sum += Influence.GetWeight();
                        bWeightsOK &= Generated->GetRefSkeleton().IsValidIndex(Influence.GetBoneIndex());
                        if (!bSmall)
                        {
                            bWeightsOK &= Influence.GetBoneIndex() == 0;
                        }
                    }
                    bWeightsOK &= FMath::IsNearlyEqual(Sum, 1.0f, 0.001f);
                }
            }
            int64 SparseDeltas = 0;
            int32 Projected = 0;
            bool bMorphsOK = Generated != nullptr;
            const TSet<FName> Skipped = {FName(TEXT("ArmRaise")), FName(TEXT("FaceBlink")), FName(TEXT("HairSway"))};
            if (Generated)
            {
                Projected = Generated->GetMorphTargets().Num();
                bMorphsOK &= Projected == Case.Morphs - (bSmall ? 0 : 3);
                for (const UMorphTarget* SourceMorph : Driver->GetMorphTargets())
                {
                    const FName Name = SourceMorph->GetFName();
                    const UMorphTarget* Morph = Generated->FindMorphTarget(Name);
                    if (!bSmall && Skipped.Contains(Name))
                    {
                        bMorphsOK &= Morph == nullptr;
                        continue;
                    }
                    if (!Morph || !Morph->HasDataForLOD(0))
                    {
                        bMorphsOK = false;
                        continue;
                    }
                    const FMorphTargetLODModel& LOD = Morph->GetMorphLODModels()[0];
                    const FVector3f ExpectedDelta = SourceMorph->GetMorphLODModels()[0].Vertices[0].PositionDelta;
                    SparseDeltas += LOD.Vertices.Num();
                    bMorphsOK &= !LOD.Vertices.IsEmpty();
                    const FSkeletalMeshLODModel& GeneratedLOD = Generated->GetImportedModel()->LODModels[0];
                    TMap<uint32, FVector3f> ActualDeltas;
                    for (const FMorphTargetDelta& Delta : LOD.Vertices)
                    {
                        bMorphsOK &= Delta.SourceIdx < GeneratedLOD.NumVertices
                            && !ActualDeltas.Contains(Delta.SourceIdx)
                            && !Delta.PositionDelta.ContainsNaN() && !Delta.TangentZDelta.ContainsNaN();
                        ActualDeltas.Add(Delta.SourceIdx, Delta.PositionDelta);
                    }
                    // Same-topology inputs give an independent analytic oracle:
                    // uniform translations everywhere, or +2 X inside Flare's box.
                    // UE also emits normal-only deltas near that box boundary;
                    // those sparse entries legitimately have zero position delta.
                    const FAxisAlignedBox3d FlareBox(
                        Fixtures.GarmentABounds.Min - 2.0, Fixtures.GarmentABounds.Max + 2.0);
                    bool bDeltasOK = Output != nullptr;
                    for (uint32 Index = 0; Output && Index < GeneratedLOD.NumVertices; ++Index)
                    {
                        if (!GeneratedLOD.MeshToImportVertexMap.IsValidIndex(Index))
                        {
                            bDeltasOK = false;
                            continue;
                        }
                        const FVertexID PointID(GeneratedLOD.MeshToImportVertexMap[Index]);
                        if (!Output->Vertices().IsValid(PointID))
                        {
                            bDeltasOK = false;
                            continue;
                        }
                        const FVector3f Expected = Name == FName(TEXT("GarmentFlare"))
                            ? (FlareBox.Contains(FVector3d(Output->GetVertexPositions()[PointID]))
                                ? FVector3f(2.0f, 0.0f, 0.0f) : FVector3f::ZeroVector)
                            : ExpectedDelta;
                        const FVector3f* Actual = ActualDeltas.Find(Index);
                        bDeltasOK &= (Actual ? *Actual : FVector3f::ZeroVector).Equals(Expected, 0.001f);
                    }
                    bMorphsOK &= TestTrue(*FString::Printf(TEXT("%s complete expected position deltas"),
                        *Name.ToString()), bDeltasOK);
                }
            }
            TestTrue(FString::Printf(TEXT("%s run %d geometry, ownership and readiness"), Case.Name, Run), bOutputOK);
            TestTrue(FString::Printf(TEXT("%s run %d normalized skin weights"), Case.Name, Run), bWeightsOK);
            TestTrue(FString::Printf(TEXT("%s run %d Morph names, coverage and deltas"), Case.Name, Run), bMorphsOK);
            TSharedRef<FJsonObject> Row = MakeShared<FJsonObject>();
            Row->SetStringField(TEXT("benchmark"), TEXT("PreviewRefresh"));
            Row->SetStringField(TEXT("scale"), Case.Name);
            Row->SetStringField(TEXT("diagnostics"), Result.Diagnostics);
            Row->SetStringField(TEXT("phase"), Run == 0
                ? (bFirstRefresh ? TEXT("process_first_refresh") : TEXT("case_first_refresh")) : TEXT("warmed"));
            Row->SetStringField(TEXT("selection"), Case.GarmentCells > 0 ? TEXT("Manual") : TEXT("Auto"));
            Row->SetNumberField(TEXT("run"), Run);
            Row->SetNumberField(TEXT("garment_grid_cells"), Case.GarmentCells);
            Row->SetNumberField(TEXT("other_grid_cells"), Case.OtherCells);
            Row->SetNumberField(TEXT("driver_vertices"), DriverInput->Vertices().Num());
            Row->SetNumberField(TEXT("driver_triangles"), DriverInput->Triangles().Num());
            Row->SetNumberField(TEXT("vertices"), Input->Vertices().Num());
            Row->SetNumberField(TEXT("triangles"), Input->Triangles().Num());
            Row->SetNumberField(TEXT("output_vertices"), Output ? Output->Vertices().Num() : 0);
            Row->SetNumberField(TEXT("output_triangles"), Output ? Output->Triangles().Num() : 0);
            Row->SetNumberField(TEXT("driver_morphs"), Case.Morphs);
            Row->SetNumberField(TEXT("morph_count"), Projected);
            Row->SetNumberField(TEXT("skipped_morphs"), Case.Morphs - Projected);
            Row->SetNumberField(TEXT("sparse_deltas"), SparseDeltas);
            const TCHAR* StageNames[] = {TEXT("begin_ms"), TEXT("preflight_ms"), TEXT("geometry_resolution_ms"),
                TEXT("weight_transfer_ms"), TEXT("build_and_morph_ms"), TEXT("validation_commit_display_ms")};
            for (int32 Index = 0; Index < 6; ++Index)
            {
                Row->SetNumberField(StageNames[Index], Stages[Index]);
            }
            Row->SetNumberField(TEXT("total_refresh_ms"), (End - Start) * 1000.0);
            Row->SetNumberField(TEXT("before_used_physical_mib"), Before.UsedPhysical / (1024.0 * 1024.0));
            Row->SetNumberField(TEXT("after_used_physical_mib"), After.UsedPhysical / (1024.0 * 1024.0));
            Row->SetNumberField(TEXT("used_physical_change_mib"),
                (static_cast<double>(After.UsedPhysical) - Before.UsedPhysical) / (1024.0 * 1024.0));
            Row->SetNumberField(TEXT("before_process_peak_mib"), Before.PeakUsedPhysical / (1024.0 * 1024.0));
            Row->SetNumberField(TEXT("after_process_peak_mib"), After.PeakUsedPhysical / (1024.0 * 1024.0));
            Row->SetBoolField(TEXT("output_checks_passed"), bOutputOK && bWeightsOK && bMorphsOK);
            Row->SetStringField(TEXT("status"), Result.State == EMtoUPreviewState::Ready ? TEXT("Ready")
                : (Result.State == EMtoUPreviewState::Warning ? TEXT("Warning") : TEXT("Error")));
            FString Json;
            const auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Json);
            FJsonSerializer::Serialize(Row, Writer);
            AddInfo(Json);
            bFirstRefresh = false;
        }
        Actor->SetBinding(nullptr);
    }
    TestTrue(TEXT("benchmark selector matches a known fixture"), bMatchedCase);

    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewRenamedSlotTest,
    "MtoULiveLink.Editor.Preview.RenamedSlot",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewRenamedSlotTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUPreviewRenamedSlotWorld"));
    MtoUEditorTest::FMtoUFullCharacterFixtures Fixtures;
    TestTrue(TEXT("renamed preview fixtures are created"),
        MtoUEditorTest::MakeFullCharacterFixtures(*WorldPackage, *this, Fixtures));
    if (!Fixtures.IsValid())
    {
        AddError(TEXT("renamed preview fixtures were not created"));
        return false;
    }
    // Production shape: source group _EyeShadow2 with one displayed match and
    // a different non-empty imported identity; all other groups stay 1-1.
    // Body lives at slot/group 0 in the deterministic fixture.
    const FName EyeShadowGroup(TEXT("_EyeShadow2"));
    const FName EyeShadowImported(TEXT("M_C01_EyeShadow1"));
    FMeshDescription* Description = Fixtures.FullDriver->GetMeshDescription(0);
    TestNotNull(TEXT("renamed preview Driver has LOD0 source data"), Description);
    if (!Description)
    {
        return false;
    }
    FStaticMeshAttributes DescAttributes(*Description);
    TPolygonGroupAttributesRef<FName> GroupNames = DescAttributes.GetPolygonGroupMaterialSlotNames();
    FPolygonGroupID BodyGroupID(0);
    bool bFoundBodyGroup = false;
    const FName BodyImported = Fixtures.FullDriver->GetMaterials()[0].ImportedMaterialSlotName != NAME_None
        ? Fixtures.FullDriver->GetMaterials()[0].ImportedMaterialSlotName
        : Fixtures.FullDriver->GetMaterials()[0].MaterialSlotName;
    for (const FPolygonGroupID GroupID : Description->PolygonGroups().GetElementIDs())
    {
        if (GroupNames[GroupID] == BodyImported)
        {
            BodyGroupID = GroupID;
            bFoundBodyGroup = true;
            break;
        }
    }
    TestTrue(TEXT("renamed preview finds the Body source group"), bFoundBodyGroup);
    if (!bFoundBodyGroup)
    {
        return false;
    }
    const FName OriginalGroup0 = GroupNames[BodyGroupID];
    GroupNames[BodyGroupID] = EyeShadowGroup;
    TArray<FSkeletalMaterial> OriginalMaterials = Fixtures.FullDriver->GetMaterials();
    Fixtures.FullDriver->GetMaterials()[0].MaterialSlotName = EyeShadowGroup;
    Fixtures.FullDriver->GetMaterials()[0].ImportedMaterialSlotName = EyeShadowImported;
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUPreviewRenamedSlotWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    Binding->SkeletalMesh = Fixtures.FullDriver;
    Binding->PreviewStaticMesh = Fixtures.Preview;
    if (!Actor)
    {
        AddError(TEXT("renamed preview world was not created"));
        return false;
    }
    Actor->SetBinding(Binding);
    const FMtoUPreviewPreparationResult Prepared = MtoUPreparePreview(*Actor, *Binding);
    AddInfo(Prepared.Diagnostics);
    TestTrue(TEXT("renamed production shape prepares a usable preview"),
        Prepared.bSucceeded && Prepared.GeneratedPreview != nullptr);
    TestTrue(TEXT("renamed preview keeps body/face/hair/garment composition"),
        Prepared.DriverGarmentMaterialSlotIndices == TArray<int32>({3, 4, 5})
            && Prepared.GarmentSourceRegionCount >= 2
            && Prepared.MatchedPreviewCoverage > 0.999);
    const FMtoUPreviewReadiness Ready = FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("renamed Refresh completes with a usable Generated Preview"),
        Ready.IsUsable() && Ready.GeneratedPreview != nullptr
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Ready.GeneratedPreview);
    TWeakObjectPtr<USkeletalMesh> StalePreview = Ready.GeneratedPreview;
    UStaticMesh* MisalignedPreview = MakePreview(*Fixtures.FullDriver, *WorldPackage, false, false, false, true);
    TestNotNull(TEXT("misaligned failure preview is created"), MisalignedPreview);
    TStrongObjectPtr<UStaticMesh> MisalignedGuard(MisalignedPreview);
    UStaticMesh* AlignedPreview = Fixtures.Preview;
    TStrongObjectPtr<UStaticMesh> AlignedGuard(AlignedPreview);
    Binding->PreviewStaticMesh = MisalignedPreview;
    const FMtoUPreviewReadiness Failed = FMtoUPreviewPreparation::RefreshActor(*Actor);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestTrue(TEXT("failed Refresh keeps Error, no usable preview, and Driver display"),
        !Failed.IsUsable()
            && Failed.GeneratedPreview == nullptr
            && Failed.State == EMtoUPreviewState::Error
            && !Actor->GetPreviewReadiness().IsUsable()
            && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Fixtures.FullDriver
            && !StalePreview.IsValid());
    TestTrue(TEXT("Binding Driver and Preview references remain intact after failure"),
        Binding->SkeletalMesh == Fixtures.FullDriver && Binding->PreviewStaticMesh == MisalignedPreview);
    TestTrue(TEXT("Model remains blocked without a usable preview"),
        !Actor->GetPreviewReadiness().IsUsable());
    Actor->ShowDriverMesh();
    TestTrue(TEXT("Animation connection continues to select the bound Driver"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Fixtures.FullDriver);
    // Correct the input and retry without recreating the actor.
    Binding->PreviewStaticMesh = AlignedPreview;
    const FMtoUPreviewReadiness Recovered = FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("retry after correcting metadata recovers without a new actor"),
        Recovered.IsUsable()
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview);
    GroupNames[BodyGroupID] = OriginalGroup0;
    Fixtures.FullDriver->GetMaterials() = OriginalMaterials;
    if (World)
    {
        World->DestroyWorld(false);
    }
    return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoURefreshEndsSessionTest,
    "MtoULiveLink.Editor.Preview.RefreshEndsSession",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoURefreshEndsSessionTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    auto PollUntil = [](TFunctionRef<bool()> Predicate)
    {
        const double Deadline = FPlatformTime::Seconds() + 2.0;
        do
        {
            if (Predicate())
            {
                return true;
            }
            FPlatformProcess::Sleep(0.005f);
        }
        while (FPlatformTime::Seconds() < Deadline);
        return Predicate();
    };
    auto Utf8 = [](const FString& Text)
    {
        FTCHARToUTF8 Converted(*Text);
        TArray<uint8> Bytes;
        Bytes.Append(reinterpret_cast<const uint8*>(Converted.Get()), Converted.Length());
        return Bytes;
    };
    auto FromUtf8 = [](const TArray<uint8>& Bytes)
    {
        FUTF8ToTCHAR Converted(reinterpret_cast<const ANSICHAR*>(Bytes.GetData()), Bytes.Num());
        return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
    };
    auto Prefix = [](uint64 Length)
    {
        TArray<uint8> Bytes;
        Bytes.SetNumUninitialized(8);
        for (int32 Index = 0; Index < 8; ++Index)
        {
            Bytes[Index] = static_cast<uint8>(Length >> ((7 - Index) * 8));
        }
        return Bytes;
    };
    auto PacketFor = [&](const FString& Text)
    {
        TArray<uint8> Payload = Utf8(Text);
        TArray<uint8> Bytes = Prefix(Payload.Num());
        Bytes.Append(Payload);
        return Bytes;
    };
    auto TransformJson = [](const FTransform& Transform)
    {
        const FVector Translation = Transform.GetTranslation();
        const FQuat Rotation = Transform.GetRotation();
        const FVector Scale = Transform.GetScale3D();
        return FString::Printf(
            TEXT("[%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g]"),
            Translation.X, Translation.Y, Translation.Z,
            Rotation.X, Rotation.Y, Rotation.Z, Rotation.W,
            Scale.X, Scale.Y, Scale.Z);
    };
    auto BonesJsonFor = [&](const FReferenceSkeleton& Skeleton)
    {
        FString Bones;
        for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
        {
            if (Index > 0)
            {
                Bones += TEXT(",");
            }
            Bones += FString::Printf(
                TEXT("[\"%s\",%d,%s]"),
                *Skeleton.GetBoneName(Index).ToString(),
                Skeleton.GetParentIndex(Index),
                *TransformJson(Skeleton.GetRefBonePose()[Index]));
        }
        return Bones;
    };
    auto FrameJsonFor = [&](const FReferenceSkeleton& Skeleton, const FVector& RootTranslation, const FString& CurvesJson)
    {
        FString Transforms;
        for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
        {
            if (Index > 0)
            {
                Transforms += TEXT(",");
            }
            FTransform Pose = Skeleton.GetRefBonePose()[Index];
            if (Index == 0)
            {
                Pose.SetTranslation(RootTranslation);
            }
            Transforms += TransformJson(Pose);
        }
        return FString::Printf(TEXT("{\"type\":\"frame\",\"transforms\":[%s],\"curves\":%s}"), *Transforms, *CurvesJson);
    };
    auto CacheFrameJsonFor = [&](const FReferenceSkeleton& Skeleton, int32 FrameIndex, const FVector& RootTranslation, const FString& CurvesJson)
    {
        FString Transforms;
        for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
        {
            if (Index > 0)
            {
                Transforms += TEXT(",");
            }
            FTransform Pose = Skeleton.GetRefBonePose()[Index];
            if (Index == 0)
            {
                Pose.SetTranslation(RootTranslation);
            }
            Transforms += TransformJson(Pose);
        }
        return FString::Printf(TEXT("{\"type\":\"cache_frame\",\"index\":%d,\"transforms\":[%s],\"curves\":%s}"), FrameIndex, *Transforms, *CurvesJson);
    };
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoURefreshEndsSessionWorld"));
    USkeletalMesh* Driver = MakeMorphDriver(*WorldPackage);
    UStaticMesh* Preview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    TestNotNull(TEXT("refresh-session Driver with Morphs is created"), Driver);
    TestNotNull(TEXT("refresh-session Preview is created"), Preview);
    if (!Driver || !Preview)
    {
        return false;
    }
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false, TEXT("MtoURefreshEndsSessionWorld"), WorldPackage, true);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World)
    {
        return false;
    }
    if (GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;
    TestNotNull(TEXT("binding actor is created"), Actor);
    if (!Actor)
    {
        return false;
    }
    Actor->SetBinding(Binding);
    // v10 negotiation names one explicitly paired object; the runtime refuses an
    // init for an object the user has not paired.
    {
        FString PairError;
        TestTrue(TEXT("the character target is paired"),
            MtoUPairLinkageTarget(*Actor, TEXT("character"), PairError));
        if (!PairError.IsEmpty())
        {
            AddError(PairError);
        }
    }
    const FReferenceSkeleton* TestSkeleton = &Driver->GetRefSkeleton();
    const FString BonesJson = BonesJsonFor(*TestSkeleton);
    const FMtoUPreviewReadiness DisconnectedFirst = FMtoUPreviewPreparation::RefreshActor(*Actor);
    USkeletalMesh* FirstMesh = DisconnectedFirst.GeneratedPreview;
    TestTrue(TEXT("disconnected Refresh shows Generated Preview immediately"),
        DisconnectedFirst.IsUsable() && FirstMesh != nullptr
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == FirstMesh);
    TWeakObjectPtr<USkeletalMesh> ReplacedWeak = FirstMesh;
    const FMtoUPreviewReadiness DisconnectedSecond = FMtoUPreviewPreparation::RefreshActor(*Actor);
    USkeletalMesh* SecondMesh = DisconnectedSecond.GeneratedPreview;
    TestTrue(TEXT("repeated disconnected Refresh replaces the transient mesh"),
        DisconnectedSecond.IsUsable() && SecondMesh != nullptr && SecondMesh != FirstMesh
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestFalse(TEXT("replacement releases the previous transient mesh"), ReplacedWeak.IsValid());
    auto Loopback = [&](uint16 Port)
    {
        TSharedRef<FInternetAddr> Address = SocketSubsystem->CreateInternetAddr();
        bool bValid = false;
        Address->SetIp(TEXT("127.0.0.1"), bValid);
        check(bValid);
        Address->SetPort(Port);
        return Address;
    };
    auto DestroySocket = [&](FSocket*& Socket)
    {
        if (Socket)
        {
            Socket->Close();
            SocketSubsystem->DestroySocket(Socket);
            Socket = nullptr;
        }
    };
    auto SendBytes = [&](FSocket& Socket, const uint8* Data, int32 Num)
    {
        int32 Offset = 0;
        const double Deadline = FPlatformTime::Seconds() + 2.0;
        while (Offset < Num && FPlatformTime::Seconds() < Deadline)
        {
            int32 Sent = 0;
            if (Socket.Send(Data + Offset, Num - Offset, Sent) && Sent > 0)
            {
                Offset += Sent;
            }
            else
            {
                Socket.Wait(ESocketWaitConditions::WaitForWrite, FTimespan::FromMilliseconds(5));
            }
        }
        return Offset == Num;
    };
    FSocket* Reservation = SocketSubsystem->CreateSocket(NAME_Stream, TEXT("MtoURefreshEndsSession reservation"));
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    Reservation->Bind(*Loopback(0));
    Reservation->Listen(1);
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(Reservation);
    TestTrue(TEXT("ephemeral listening port is reported"), Port > 0);
    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    // The Binding actors end a connection through the active source.
    const TSharedPtr<FMtoULiveLinkSource> PreviousActiveSource = MtoUSetActiveSource(Source);
    ON_SCOPE_EXIT { MtoUSetActiveSource(PreviousActiveSource); };
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    const FLiveLinkSubjectKey LiveSubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));
    TestTrue(TEXT("source reaches listening state"),
        PollUntil([&]() { return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED"))); }));
    auto ReceiveOne = [&](FSocket& Socket, TArray<uint8>& OutPayload, TFunctionRef<void()> Pump)
    {
        // Minimal length-prefix framing without depending on Runtime Private
        // protocol internals: 8-byte big-endian length plus JSON payload.
        TArray<uint8> Pending;
        return PollUntil([&]()
        {
            Pump();
            uint8 Buffer[65536];
            int32 Read = 0;
            if (Socket.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read) && Read > 0)
            {
                Pending.Append(Buffer, Read);
            }
            if (Pending.Num() < 8)
            {
                return false;
            }
            uint64 Length = 0;
            for (int32 Index = 0; Index < 8; ++Index)
            {
                Length = (Length << 8) | Pending[Index];
            }
            if ((uint64)Pending.Num() < 8 + Length)
            {
                return false;
            }
            OutPayload.SetNumUninitialized((int32)Length);
            if (Length > 0)
            {
                FMemory::Memcpy(OutPayload.GetData(), Pending.GetData() + 8, (int32)Length);
            }
            return true;
        });
    };
    auto WaitForClose = [&](FSocket& Socket)
    {
        return PollUntil([&]()
        {
            uint8 Buffer[1024];
            int32 Read = 0;
            return !Socket.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read);
        });
    };
    auto TryReceiveOnce = [&](FSocket& Socket, TArray<uint8>& Pending, TArray<uint8>& OutPayload)
    {
        // One non-blocking pass over the same framing: true only when a full
        // packet is already available, so silence is observable without a
        // timing assumption.
        uint8 Buffer[65536];
        int32 Read = 0;
        if (Socket.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read) && Read > 0)
        {
            Pending.Append(Buffer, Read);
        }
        if (Pending.Num() < 8)
        {
            return false;
        }
        uint64 Length = 0;
        for (int32 Index = 0; Index < 8; ++Index)
        {
            Length = (Length << 8) | Pending[Index];
        }
        if (Length > 1024 * 1024 || (uint64)Pending.Num() < 8 + Length)
        {
            return false;
        }
        OutPayload.SetNumUninitialized((int32)Length);
        if (Length > 0)
        {
            FMemory::Memcpy(OutPayload.GetData(), Pending.GetData() + 8, (int32)Length);
        }
        Pending.RemoveAt(0, (int32)(8 + Length), EAllowShrinking::No);
        return true;
    };
    auto ConnectClient = [&]()
    {
        FSocket* Socket = SocketSubsystem->CreateSocket(NAME_Stream, TEXT("MtoURefreshEndsSession client"));
        if (!Socket || !Socket->Connect(*Loopback(Port)))
        {
            DestroySocket(Socket);
            return (FSocket*)nullptr;
        }
        Socket->SetNonBlocking(true);
        const TArray<uint8> Hello = PacketFor(TEXT("{\"type\":\"hello\"," MTOU_SPACE_CONTRACT_FIELD "," MTOU_PROTOCOL_VERSION_FIELD
            ",\"maya_subject_id\":\"editor-automation-subject\",\"host\":\"maya\",\"maya_version\":\"2024\","
            "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},"
            "\"capabilities\":{\"linkage\":true,\"cache\":true,\"model\":true}}"));
        TArray<uint8> Ack;
        if (!SendBytes(*Socket, Hello.GetData(), Hello.Num())
            || !ReceiveOne(*Socket, Ack, [&]() { Source->Update(); }))
        { DestroySocket(Socket); }
        return Socket;
    };
    auto EvaluateRoot = [&](FVector& OutRoot)
    {
        FLiveLinkSubjectFrameData Evaluated;
        if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                LiveSubjectKey, ULiveLinkAnimationRole::StaticClass(), Evaluated))
        {
            return false;
        }
        const FLiveLinkAnimationFrameData* Animation =
            Evaluated.FrameData.Cast<FLiveLinkAnimationFrameData>();
        if (!Animation || !Animation->Transforms.IsValidIndex(0))
        {
            return false;
        }
        OutRoot = Animation->Transforms[0].GetTranslation();
        return true;
    };
    FSocket* AnimClient = ConnectClient();
    TestNotNull(TEXT("animation client connects"), AnimClient);
    const TArray<uint8> AnimInit = PacketFor(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
        *BonesJson));
    TestTrue(TEXT("animation init is sent"), AnimClient && SendBytes(*AnimClient, AnimInit.GetData(), AnimInit.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("animation negotiation produces ready"), AnimClient && ReceiveOne(*AnimClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("animation ready selects the Driver workflow"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\""))
            && FromUtf8(Payload).Contains(TEXT("\"workflow\":\"animation\"")));
    TestTrue(TEXT("animation connection selects the Driver display"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver
            && Actor->GetConnectionState() == EMtoUConnectionState::Connected);
    const TArray<uint8> AnimFrame = PacketFor(FrameJsonFor(*TestSkeleton, FVector(11.0, 12.0, 13.0), TEXT("[]")));
    TestTrue(TEXT("animation frame is sent"), AnimClient && SendBytes(*AnimClient, AnimFrame.GetData(), AnimFrame.Num()));
    FVector AnimRoot = FVector::ZeroVector;
    TestTrue(TEXT("animation frame reaches Live Link"),
        PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            return EvaluateRoot(AnimRoot) && AnimRoot.Equals(FVector(11.0, 12.0, 13.0));
        }));
    // Critical window W1: queued old-session items must fail the synchronous
    // publish gate before any worker disconnect cleanup. The test-only hold
    // below keeps the worker serving the old socket and session, so anything
    // refused from here is refused by the gate, not by asynchronous close
    // handling. No Update runs between intake and the public refresh, and no
    // Sleep sizes the window: intake is observed, not waited out.
    MtoUSetDeferStreamingSessionEndCleanup(true);
    const uint64 AnimSession = FMtoURefreshEndsSessionTestAccess::Session(*Source);
    TestTrue(TEXT("animation session is established on the Game Thread"), AnimSession != 0);
    const TArray<uint8> StaleAnimFrame = PacketFor(FrameJsonFor(*TestSkeleton, FVector(21.0, 22.0, 23.0), TEXT("[]")));
    TestTrue(TEXT("stale animation frame is sent before refresh"),
        AnimClient && SendBytes(*AnimClient, StaleAnimFrame.GetData(), StaleAnimFrame.Num()));
    // A real stale cached upload for the same old session, in wire order:
    // enter, begin, one frame and end.
    const TArray<uint8> StaleAnimCacheEnter = PacketFor(TEXT("{\"type\":\"cache_enter\"}"));
    TestTrue(TEXT("stale animation cache entry is sent before refresh"),
        AnimClient && SendBytes(*AnimClient, StaleAnimCacheEnter.GetData(), StaleAnimCacheEnter.Num()));
    const TArray<uint8> StaleAnimCacheBegin = PacketFor(
        TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30,\"start_frame\":1001,\"end_frame\":1001,\"frame_count\":1,\"payload_size\":512}"));
    TestTrue(TEXT("stale animation cache begin is sent before refresh"),
        AnimClient && SendBytes(*AnimClient, StaleAnimCacheBegin.GetData(), StaleAnimCacheBegin.Num()));
    const TArray<uint8> StaleAnimCacheFrame = PacketFor(CacheFrameJsonFor(*TestSkeleton, 0, FVector(61.0, 62.0, 63.0), TEXT("[]")));
    TestTrue(TEXT("stale animation cache frame is sent before refresh"),
        AnimClient && SendBytes(*AnimClient, StaleAnimCacheFrame.GetData(), StaleAnimCacheFrame.Num()));
    const TArray<uint8> StaleAnimCacheEnd = PacketFor(TEXT("{\"type\":\"cache_end\"}"));
    TestTrue(TEXT("stale animation cache end is sent before refresh"),
        AnimClient && SendBytes(*AnimClient, StaleAnimCacheEnd.GetData(), StaleAnimCacheEnd.Num()));
    TestTrue(TEXT("worker admits the stale live frame and cached upload before refresh"),
        PollUntil([&]()
        {
            return FMtoURefreshEndsSessionTestAccess::HasPendingLiveFrame(*Source)
                && Source->GetQueuedCacheFrameCount() == 1
                && FMtoURefreshEndsSessionTestAccess::PendingCacheCommandCount(*Source) == 4;
        }));
    TWeakObjectPtr<USkeletalMesh> AnimReplaced = SecondMesh;
    const FMtoUPreviewReadiness AfterAnimRefresh = FMtoUPreviewPreparation::RefreshActor(*Actor);
    USkeletalMesh* AnimRefreshedMesh = AfterAnimRefresh.GeneratedPreview;
    TestTrue(TEXT("refresh during Animation ends the session but still shows Generated Preview disconnected"),
        AfterAnimRefresh.IsUsable() && AnimRefreshedMesh != nullptr && AnimRefreshedMesh != SecondMesh
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == AnimRefreshedMesh);
    // The distinguishing pair: the worker still serves the replaced session
    // (cleanup held above), yet the session no longer owns Game Thread
    // publication. Without the synchronous epoch gate this would read
    // true/true and every stale item below would publish.
    TestTrue(TEXT("worker still serves the replaced animation session"),
        FMtoURefreshEndsSessionTestAccess::IsWorkerCurrent(*Source, AnimSession));
    TestFalse(TEXT("replaced animation session loses publication at the refresh boundary"),
        FMtoURefreshEndsSessionTestAccess::IsPublishable(*Source, AnimSession));
    TestTrue(TEXT("stale items are still queued at the refresh boundary"),
        FMtoURefreshEndsSessionTestAccess::HasPendingLiveFrame(*Source)
            && FMtoURefreshEndsSessionTestAccess::PendingCacheCommandCount(*Source) == 4);
    // Drive consumption/publication at the boundary: one Update must refuse
    // the stale live frame and the whole cached upload without publishing
    // anything.
    Source->Update();
    LiveLinkClient.ForceTick();
    FVector AnimHeldRoot = FVector::ZeroVector;
    TestTrue(TEXT("pre-refresh pose is held, never replaced by the stale frame"),
        EvaluateRoot(AnimHeldRoot) && AnimHeldRoot.Equals(FVector(11.0, 12.0, 13.0)));
    TestFalse(TEXT("stale live frame slot is consumed without publishing"),
        FMtoURefreshEndsSessionTestAccess::HasPendingLiveFrame(*Source));
    TestTrue(TEXT("stale cached upload gains no ownership and cache never enters"),
        Source->GetQueuedCacheFrameCount() == 0
            && FMtoURefreshEndsSessionTestAccess::PendingCacheCommandCount(*Source) == 0
            && FMtoURefreshEndsSessionTestAccess::CacheState(*Source) == EMtoUCacheState::Idle);
    // The old socket is still open (cleanup held): prove nothing was queued
    // for it to send.
    TArray<uint8> AnimDrainPending;
    TArray<uint8> AnimDrainPayload;
    TestFalse(TEXT("no reply is produced for the replaced animation session"),
        TryReceiveOnce(*AnimClient, AnimDrainPending, AnimDrainPayload));
    MtoUSetDeferStreamingSessionEndCleanup(false);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestFalse(TEXT("animation refresh releases the replaced preview"), AnimReplaced.IsValid());
    TestTrue(TEXT("animation refresh closes the old socket"), AnimClient && WaitForClose(*AnimClient));
    TestTrue(TEXT("animation refresh returns source to listening"),
        PollUntil([&]() { return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED"))); }));
    TestTrue(TEXT("animation refresh requires explicit reconnection"),
        PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            FLiveLinkSubjectFrameData Stale;
            return !LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                LiveSubjectKey, ULiveLinkAnimationRole::StaticClass(), Stale);
        }));
    TestTrue(TEXT("stale animation frame never publishes after refresh"),
        PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            FVector Root = FVector::ZeroVector;
            if (EvaluateRoot(Root))
            {
                return !Root.Equals(FVector(21.0, 22.0, 23.0));
            }
            return true;
        }));
    TestTrue(TEXT("animation refresh keeps usable readiness and Generated Preview display"),
        Actor->GetPreviewReadiness().IsUsable()
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetConnectionState() == EMtoUConnectionState::Disconnected);
    DestroySocket(AnimClient);
    FSocket* AnimReconnect = ConnectClient();
    TestNotNull(TEXT("animation reconnects explicitly"), AnimReconnect);
    TestTrue(TEXT("animation reconnect init is sent"),
        AnimReconnect && SendBytes(*AnimReconnect, AnimInit.GetData(), AnimInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("animation reconnect produces ready"), AnimReconnect && ReceiveOne(*AnimReconnect, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("reconnecting in Animation selects the Driver, never generated readiness"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);
    const TArray<uint8> AnimFrameAfter = PacketFor(FrameJsonFor(*TestSkeleton, FVector(31.0, 32.0, 33.0), TEXT("[]")));
    TestTrue(TEXT("post-refresh animation frame is sent"),
        AnimReconnect && SendBytes(*AnimReconnect, AnimFrameAfter.GetData(), AnimFrameAfter.Num()));
    FVector AnimAfterRoot = FVector::ZeroVector;
    TestTrue(TEXT("post-refresh animation session streams again"),
        PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            return EvaluateRoot(AnimAfterRoot) && AnimAfterRoot.Equals(FVector(31.0, 32.0, 33.0));
        }));
    DestroySocket(AnimReconnect);
    TestTrue(TEXT("source returns to listening after animation disconnect"),
        PollUntil([&]()
        {
            Source->Update();
            return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED")));
        }));
    FSocket* ModelClient = ConnectClient();
    TestNotNull(TEXT("model client connects"), ModelClient);
    const TArray<uint8> ModelInit = PacketFor(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"model\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[\"Corrective\"]}"),
        *BonesJson));
    TestTrue(TEXT("model init is sent"), ModelClient && SendBytes(*ModelClient, ModelInit.GetData(), ModelInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("model negotiation produces ready"), ModelClient && ReceiveOne(*ModelClient, Payload, [&]() { Source->Update(); }));
    const FString ModelReady = FromUtf8(Payload);
    TestTrue(TEXT("model ready renegotiates Morph coverage"),
        ModelReady.Contains(TEXT("\"type\":\"ready\""))
            && ModelReady.Contains(TEXT("\"workflow\":\"model\""))
            && ModelReady.Contains(TEXT("\"accepted_morph_count\":1")));
    TestTrue(TEXT("model connection selects Generated Preview with coverage diagnostics"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == AnimRefreshedMesh
            && (Actor->GetModelDiagnosticLevel() == EMtoUModelDiagnosticLevel::Full
                || Actor->GetModelDiagnosticLevel() == EMtoUModelDiagnosticLevel::Partial));
    const FString ModelFrameText = FrameJsonFor(*TestSkeleton, FVector(41.0, 42.0, 43.0), TEXT("[0.5]"));
    const TArray<uint8> ModelFramePacket = PacketFor(ModelFrameText);
    TestTrue(TEXT("model frame is sent"), ModelClient && SendBytes(*ModelClient, ModelFramePacket.GetData(), ModelFramePacket.Num()));
    FVector ModelRoot = FVector::ZeroVector;
    TestTrue(TEXT("model frame reaches Live Link"),
        PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            return EvaluateRoot(ModelRoot) && ModelRoot.Equals(FVector(41.0, 42.0, 43.0));
        }));
    TArray<USkeletalMeshComponent*> ModelDisplayMeshes;
    Actor->GetComponents(ModelDisplayMeshes);
    USkeletalMeshComponent** ModelDriverEntry = ModelDisplayMeshes.FindByPredicate(
        [Actor](const USkeletalMeshComponent* Component)
        {
            return Component != Actor->GetSkeletalMeshComponent();
        });
    USkeletalMeshComponent* ModelDriverDisplay = ModelDriverEntry ? *ModelDriverEntry : nullptr;
    const uint64 ComparisonSession = FMtoURefreshEndsSessionTestAccess::Session(*Source);
    UAnimInstance* ComparisonAnimInstance = Actor->GetSkeletalMeshComponent()->GetAnimInstance();
    TestTrue(TEXT("accepted nonzero Morph reaches the original Driver follower"),
        ModelDriverDisplay
        && FMath::IsNearlyEqual(ModelDriverDisplay->GetMorphTarget(FName(TEXT("Corrective"))), 0.5f));
    for (int32 Switch = 0; Switch < 2; ++Switch)
    {
        FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(Actor);
        TestTrue(TEXT("Details comparison preserves the Model session and animation instance"),
            Actor->GetDisplayTarget() == EMtoUDisplayTarget::OriginalGarment
            && FMtoURefreshEndsSessionTestAccess::Session(*Source) == ComparisonSession
            && Actor->GetSkeletalMeshComponent()->GetAnimInstance() == ComparisonAnimInstance
            && Actor->GetPreviewReadiness().GeneratedPreview == AnimRefreshedMesh
            && Actor->GetConnectionState() == EMtoUConnectionState::ConnectedPartialMorph);
        FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(Actor);
        TestTrue(TEXT("Details restores Generated Preview in the same session"),
            Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && FMtoURefreshEndsSessionTestAccess::Session(*Source) == ComparisonSession);
    }
    FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(Actor);
    const TArray<uint8> ComparedFrame = PacketFor(FrameJsonFor(
        *TestSkeleton, FVector(44.0, 45.0, 46.0), TEXT("[0.75]")));
    TestTrue(TEXT("model frame is sent while the original garment is displayed"),
        ModelClient && SendBytes(*ModelClient, ComparedFrame.GetData(), ComparedFrame.Num()));
    FVector ComparedRoot = FVector::ZeroVector;
    TestTrue(TEXT("original comparison still receives pose and nonzero Morph"),
        PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            return EvaluateRoot(ComparedRoot)
                && ComparedRoot.Equals(FVector(44.0, 45.0, 46.0))
                && ModelDriverDisplay
                && FMath::IsNearlyEqual(ModelDriverDisplay->GetMorphTarget(
                    FName(TEXT("Corrective"))), 0.75f);
        }));
    TestTrue(TEXT("new frame did not replace the comparison session or Preview revision"),
        FMtoURefreshEndsSessionTestAccess::Session(*Source) == ComparisonSession
        && Actor->GetPreviewReadiness().GeneratedPreview == AnimRefreshedMesh);
    FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(Actor);
    // Critical window W2: an in-flight cached playback must freeze at the
    // refresh boundary. Drive a real upload to Ready, then to Playing, while
    // the session is still live.
    const TArray<uint8> ModelCacheEnter = PacketFor(TEXT("{\"type\":\"cache_enter\"}"));
    TestTrue(TEXT("model cache entry is sent"),
        ModelClient && SendBytes(*ModelClient, ModelCacheEnter.GetData(), ModelCacheEnter.Num()));
    // A three-frame upload: a one-frame replay would complete inside the
    // dispatch Update itself, so Playing would never survive to the refresh
    // boundary this window must freeze.
    const TArray<uint8> ModelCacheBegin = PacketFor(
        TEXT("{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":30,\"start_frame\":2001,\"end_frame\":2003,\"frame_count\":3,\"payload_size\":2048}"));
    TestTrue(TEXT("model cache begin is sent"),
        ModelClient && SendBytes(*ModelClient, ModelCacheBegin.GetData(), ModelCacheBegin.Num()));
    for (int32 CacheFrameIndex = 0; CacheFrameIndex < 3; ++CacheFrameIndex)
    {
        const TArray<uint8> ModelCacheFrame = PacketFor(CacheFrameJsonFor(*TestSkeleton, CacheFrameIndex, FVector(61.0, 62.0, 63.0), TEXT("[0.9]")));
        TestTrue(TEXT("model cache frame is sent before refresh"),
            ModelClient && SendBytes(*ModelClient, ModelCacheFrame.GetData(), ModelCacheFrame.Num()));
    }
    const TArray<uint8> ModelCacheEnd = PacketFor(TEXT("{\"type\":\"cache_end\"}"));
    TestTrue(TEXT("model cache end is sent"),
        ModelClient && SendBytes(*ModelClient, ModelCacheEnd.GetData(), ModelCacheEnd.Num()));
    TestTrue(TEXT("model cache upload reaches Ready before refresh"),
        PollUntil([&]()
        {
            Source->Update();
            return FMtoURefreshEndsSessionTestAccess::CacheState(*Source) == EMtoUCacheState::Ready;
        }));
    TestTrue(TEXT("model cache Ready reply is received"),
        ModelClient && ReceiveOne(*ModelClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("model cache Ready reply is well formed"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"cache_ready\"")));
    TestTrue(TEXT("model cache play is started from the actor"),
        Source->StartActorCachedPlayback(*Actor));
    TestTrue(TEXT("model cached playback starts before refresh"),
        PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            return FMtoURefreshEndsSessionTestAccess::CacheState(*Source) == EMtoUCacheState::Playing;
        }));
    // Drain pre-refresh progress so the window below observes only
    // post-boundary traffic.
    TArray<uint8> ModelDrainPending;
    TArray<uint8> ModelDrainPayload;
    for (int32 Drain = 0; Drain < 50 && TryReceiveOnce(*ModelClient, ModelDrainPending, ModelDrainPayload); ++Drain)
    {
    }
    // Hold worker disconnect cleanup for the boundary, then deliver a real
    // stale live frame over the still-served old socket. No Update runs
    // until after the public refresh below.
    MtoUSetDeferStreamingSessionEndCleanup(true);
    const uint64 ModelSession = FMtoURefreshEndsSessionTestAccess::Session(*Source);
    TestTrue(TEXT("model session is established on the Game Thread"), ModelSession != 0);
    const TArray<uint8> StaleModelFrame = PacketFor(FrameJsonFor(*TestSkeleton, FVector(51.0, 52.0, 53.0), TEXT("[0.9]")));
    TestTrue(TEXT("stale model frame is sent before refresh"),
        ModelClient && SendBytes(*ModelClient, StaleModelFrame.GetData(), StaleModelFrame.Num()));
    TestTrue(TEXT("worker admits the stale model frame before refresh"),
        PollUntil([&]() { return FMtoURefreshEndsSessionTestAccess::HasPendingLiveFrame(*Source); }));
    TWeakObjectPtr<USkeletalMesh> ModelReplaced = AnimRefreshedMesh;
    const FMtoUPreviewReadiness AfterModelRefresh = FMtoUPreviewPreparation::RefreshActor(*Actor);
    USkeletalMesh* ModelRefreshedMesh = AfterModelRefresh.GeneratedPreview;
    TestTrue(TEXT("refresh during Model ends the old session but still shows Generated Preview disconnected"),
        AfterModelRefresh.IsUsable() && ModelRefreshedMesh != nullptr && ModelRefreshedMesh != AnimRefreshedMesh
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview);
    // Same distinguishing pair as W1: worker still serves the old Model
    // session, yet it no longer owns publication. The in-flight replay must
    // neither advance nor report an outcome from this boundary.
    TestTrue(TEXT("worker still serves the replaced model session"),
        FMtoURefreshEndsSessionTestAccess::IsWorkerCurrent(*Source, ModelSession));
    TestFalse(TEXT("replaced model session loses publication at the refresh boundary"),
        FMtoURefreshEndsSessionTestAccess::IsPublishable(*Source, ModelSession));
    TestTrue(TEXT("stale model frame is still queued at the refresh boundary"),
        FMtoURefreshEndsSessionTestAccess::HasPendingLiveFrame(*Source));
    TestTrue(TEXT("in-flight playback is untouched at the refresh boundary"),
        FMtoURefreshEndsSessionTestAccess::CacheState(*Source) == EMtoUCacheState::Playing);
    // Freeze window: many gated Updates over wall-clock time that would
    // finish a three-frame replay at 30 fps. The replay must stay Playing,
    // the stale live frame must never evaluate, and no completion may reach
    // the still-open old socket. Without the gate the replay would complete
    // here and report cache_complete, so this window is the regression.
    bool bModelStaleEvaluated = false;
    bool bModelCompleteReply = false;
    int32 ModelProgressReplies = 0;
    const double ModelWindowEnd = FPlatformTime::Seconds() + 0.5;
    do
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        FVector WindowRoot = FVector::ZeroVector;
        if (EvaluateRoot(WindowRoot) && WindowRoot.Equals(FVector(51.0, 52.0, 53.0)))
        {
            bModelStaleEvaluated = true;
        }
        while (TryReceiveOnce(*ModelClient, ModelDrainPending, ModelDrainPayload))
        {
            const FString ReplyText = FromUtf8(ModelDrainPayload);
            if (ReplyText.Contains(TEXT("cache_complete")))
            {
                bModelCompleteReply = true;
            }
            else if (ReplyText.Contains(TEXT("cache_progress")))
            {
                // A pre-refresh progress packet can still be in flight from
                // the live replay above; it is reported, not failed on.
                ++ModelProgressReplies;
            }
        }
        FPlatformProcess::Sleep(0.005f);
    }
    while (FPlatformTime::Seconds() < ModelWindowEnd);
    TestFalse(TEXT("stale model frame never publishes during the freeze window"), bModelStaleEvaluated);
    TestFalse(TEXT("in-flight playback reports no completion during the freeze window"), bModelCompleteReply);
    AddInfo(FString::Printf(TEXT("progress packets observed during the freeze window: %d"), ModelProgressReplies));
    TestTrue(TEXT("in-flight playback stays frozen, never completing on the replaced session"),
        FMtoURefreshEndsSessionTestAccess::CacheState(*Source) == EMtoUCacheState::Playing);
    TestTrue(TEXT("frozen upload holds no parsed queue ownership after the window"),
        Source->GetQueuedCacheFrameCount() == 0);
    MtoUSetDeferStreamingSessionEndCleanup(false);
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    TestFalse(TEXT("model refresh releases the replaced preview"), ModelReplaced.IsValid());
    TestTrue(TEXT("model refresh closes the old socket"), ModelClient && WaitForClose(*ModelClient));
    TestTrue(TEXT("model refresh returns source to listening"),
        PollUntil([&]() { return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED"))); }));
    TestTrue(TEXT("stale model frame and cached upload never publish after refresh"),
        PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            FVector Root = FVector::ZeroVector;
            if (EvaluateRoot(Root))
            {
                return !Root.Equals(FVector(51.0, 52.0, 53.0));
            }
            return true;
        }));
    TestEqual(TEXT("stale cached upload gains no parsed queue ownership"), Source->GetQueuedCacheFrameCount(), 0);
    DestroySocket(ModelClient);
    FSocket* FailingClient = ConnectClient();
    TestNotNull(TEXT("model session for failed refresh connects"), FailingClient);
    TestTrue(TEXT("failing-session model init is sent"),
        FailingClient && SendBytes(*FailingClient, ModelInit.GetData(), ModelInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("failing-session model ready is received"),
        FailingClient && ReceiveOne(*FailingClient, Payload, [&]() { Source->Update(); }));
    UStaticMesh* MisalignedPreview = MakePreview(*Driver, *WorldPackage, false, false, false, true);
    TestNotNull(TEXT("misaligned failure preview is created"), MisalignedPreview);
    TStrongObjectPtr<UStaticMesh> MisalignedGuard(MisalignedPreview);
    UStaticMesh* AlignedPreview = Preview;
    TStrongObjectPtr<UStaticMesh> AlignedGuard(AlignedPreview);
    Binding->PreviewStaticMesh = MisalignedPreview;
    const FMtoUPreviewReadiness Failed = FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("failed Refresh keeps Error readiness and restores the Driver"),
        !Failed.IsUsable() && Failed.GeneratedPreview == nullptr
            && Failed.State == EMtoUPreviewState::Error
            && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);
    TestTrue(TEXT("failed refresh terminates the Model session"), FailingClient && WaitForClose(*FailingClient));
    TestTrue(TEXT("failed refresh returns source to listening"),
        PollUntil([&]() { return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED"))); }));
    TestTrue(TEXT("failed refresh keeps Error and Driver for inspection"),
        PollUntil([&]()
        {
            Source->Update();
            return Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
                && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver;
        }));
    DestroySocket(FailingClient);
    Binding->PreviewStaticMesh = AlignedPreview;
    const FMtoUPreviewReadiness Recovered = FMtoUPreviewPreparation::RefreshActor(*Actor);
    USkeletalMesh* RecoveredMesh = Recovered.GeneratedPreview;
    TestTrue(TEXT("failed-refresh recovery restores Generated Preview"),
        Recovered.IsUsable() && RecoveredMesh != nullptr
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview);
    FSocket* ModelReconnect = ConnectClient();
    TestNotNull(TEXT("model reconnects explicitly after recovery"), ModelReconnect);
    TestTrue(TEXT("model reconnect init is sent"),
        ModelReconnect && SendBytes(*ModelReconnect, ModelInit.GetData(), ModelInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("model reconnect produces ready"), ModelReconnect && ReceiveOne(*ModelReconnect, Payload, [&]() { Source->Update(); }));
    const FString ModelReconnectReady = FromUtf8(Payload);
    TestTrue(TEXT("model reconnect renegotiates Morph coverage on the new display"),
        ModelReconnectReady.Contains(TEXT("\"accepted_morph_count\":1"))
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == RecoveredMesh);
    DestroySocket(ModelReconnect);
    // The previous socket close is observed asynchronously: a new client
    // connecting first would be rejected as a second client.
    TestTrue(TEXT("source returns to listening before the animation failure session"),
        PollUntil([&]()
        {
            Source->Update();
            return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED")));
        }));
    // Failed refresh during an active Animation session: the same
    // termination applies, Error readiness keeps the Driver for inspection,
    // and a later refresh recovers without a new actor.
    FSocket* AnimFailClient = ConnectClient();
    TestNotNull(TEXT("animation session for failed refresh connects"), AnimFailClient);
    TestTrue(TEXT("failing-session animation init is sent"),
        AnimFailClient && SendBytes(*AnimFailClient, AnimInit.GetData(), AnimInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("failing-session animation ready is received"),
        AnimFailClient && ReceiveOne(*AnimFailClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("failing animation session selects the Driver display"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver
            && Actor->GetConnectionState() == EMtoUConnectionState::Connected);
    UStaticMesh* AnimMisalignedPreview = MakePreview(*Driver, *WorldPackage, false, false, false, true);
    TestNotNull(TEXT("misaligned animation-failure preview is created"), AnimMisalignedPreview);
    TStrongObjectPtr<UStaticMesh> AnimMisalignedGuard(AnimMisalignedPreview);
    Binding->PreviewStaticMesh = AnimMisalignedPreview;
    const FMtoUPreviewReadiness AnimFailed = FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("failed Refresh during Animation keeps Error readiness and restores the Driver"),
        !AnimFailed.IsUsable() && AnimFailed.GeneratedPreview == nullptr
            && AnimFailed.State == EMtoUPreviewState::Error
            && Actor->GetPreviewReadiness().State == EMtoUPreviewState::Error
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);
    TestTrue(TEXT("failed Animation refresh terminates the session"), AnimFailClient && WaitForClose(*AnimFailClient));
    TestTrue(TEXT("failed Animation refresh returns source to listening"),
        PollUntil([&]() { return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED"))); }));
    DestroySocket(AnimFailClient);
    Binding->PreviewStaticMesh = AlignedPreview;
    const FMtoUPreviewReadiness AnimRecovered = FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("animation failed-refresh recovery restores Generated Preview"),
        AnimRecovered.IsUsable() && AnimRecovered.GeneratedPreview != nullptr
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview);
    TestTrue(TEXT("source returns to listening after final disconnect"),
        PollUntil([&]()
        {
            Source->Update();
            return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED")));
        }));
    Source->StopListener();
    LiveLinkClient.RemoveSource(Source);
    if (World)
    {
        World->DestroyWorld(false);
        if (GEngine)
        {
            GEngine->DestroyWorldContext(World);
        }
    }
    return true;
}

// Explicit opt-in: the ordinary Editor suite never assumes Maya is installed.
// A real Maya host runs the real sender transport through an Animation
// session while this test performs the public explicit refresh, so the
// dual-host half of Issue #39 is observed from Maya itself: transport loss,
// no automatic reconnect, and streaming resumed only by an explicit connect.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUMayaRefreshPeerTest,
    "MtoUOptIn.Editor.Preview.MayaRefreshPeer",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUMayaRefreshPeerTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FString Mayapy;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUMayapy="), Mayapy))
    {
        AddError(TEXT("Real Maya peer check requires -MtoUMayapy=, -MtoURefreshPeer= and -MtoUEvidence=."));
        return false;
    }
    FString Peer;
    FString Evidence;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoURefreshPeer="), Peer)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUEvidence="), Evidence)
        || !FPaths::FileExists(Mayapy) || !FPaths::FileExists(Peer))
    {
        AddError(TEXT("Real Maya peer requires existing mayapy/peer paths and an evidence directory."));
        return false;
    }
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);
    // Issue #39 re-review: this host test must not leak its world, source,
    // or Maya process into later tests in the same UE process. The guard
    // covers normal completion and every early return below.
    TSharedPtr<FMtoULiveLinkSource> PeerSource;
    UWorld* PeerWorld = nullptr;
    FProcHandle PeerProcess;
    ON_SCOPE_EXIT
    {
        if (PeerProcess.IsValid())
        {
            if (FPlatformProcess::IsProcRunning(PeerProcess))
            {
                FPlatformProcess::TerminateProc(PeerProcess, true);
            }
            FPlatformProcess::CloseProc(PeerProcess);
        }
        if (PeerSource.IsValid())
        {
            PeerSource->StopListener();
            LiveLinkClient.RemoveSource(PeerSource.ToSharedRef());
        }
        if (PeerWorld)
        {
            PeerWorld->DestroyWorld(false);
            if (GEngine)
            {
                GEngine->DestroyWorldContext(PeerWorld);
            }
        }
    };
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUMayaRefreshPeerWorld"));
    USkeletalMesh* Driver = MakeMorphDriver(*WorldPackage);
    UStaticMesh* Preview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    TestNotNull(TEXT("peer Driver with Morphs is created"), Driver);
    TestNotNull(TEXT("peer Preview is created"), Preview);
    if (!Driver || !Preview)
    {
        return false;
    }
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false, TEXT("MtoUMayaRefreshPeerWorld"), WorldPackage, true);
    PeerWorld = World;
    TestNotNull(TEXT("editor world is created"), World);
    if (!World)
    {
        return false;
    }
    if (GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;
    TestNotNull(TEXT("binding actor is created"), Actor);
    if (!Actor)
    {
        return false;
    }
    Actor->SetBinding(Binding);
    const FReferenceSkeleton& Skeleton = Driver->GetRefSkeleton();
    FString Bones;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        if (Index)
        {
            Bones += TEXT(",");
        }
        Bones += FString::Printf(TEXT("[\"%s\",%d]"),
            *Skeleton.GetBoneName(Index).ToString(), Skeleton.GetParentIndex(Index));
    }
    IFileManager::Get().MakeDirectory(*Evidence, true);
    const FString FixturePath = FPaths::Combine(Evidence, TEXT("maya-refresh-fixture.json"));
    const FString ResultPath = FPaths::Combine(Evidence, TEXT("maya-refresh-result.json"));
    const FString CommandPath = FPaths::Combine(Evidence, TEXT("maya-refresh-command.json"));
    FSocket* Reservation = SocketSubsystem->CreateSocket(NAME_Stream, TEXT("MtoUMayaRefreshPeer reservation"));
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    auto Loopback = [&](uint16 Port)
    {
        TSharedRef<FInternetAddr> Address = SocketSubsystem->CreateInternetAddr();
        bool bValid = false;
        Address->SetIp(TEXT("127.0.0.1"), bValid);
        check(bValid);
        Address->SetPort(Port);
        return Address;
    };
    Reservation->Bind(*Loopback(0));
    Reservation->Listen(1);
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    Reservation->Close();
    SocketSubsystem->DestroySocket(Reservation);
    TestTrue(TEXT("ephemeral listening port is reported"), Port > 0);
    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    PeerSource = Source;
    // The Binding actors end a connection through the active source.
    const TSharedPtr<FMtoULiveLinkSource> PreviousActiveSource = MtoUSetActiveSource(Source);
    ON_SCOPE_EXIT { MtoUSetActiveSource(PreviousActiveSource); };
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    const FLiveLinkSubjectKey LiveSubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));
    auto WriteCommand = [&](const FString& Action, int32 Time)
    {
        return FFileHelper::SaveStringToFile(
            FString::Printf(TEXT("{\"action\":\"%s\",\"time\":%d}"), *Action, Time), *CommandPath);
    };
    auto ReadResult = [&]() -> TSharedPtr<FJsonObject>
    {
        FString Text;
        if (!FFileHelper::LoadFileToString(Text, *ResultPath))
        {
            return nullptr;
        }
        TSharedPtr<FJsonObject> Object;
        const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Text);
        if (!FJsonSerializer::Deserialize(Reader, Object) || !Object.IsValid())
        {
            return nullptr;
        }
        return Object;
    };
    auto EvaluateRootX = [&](double& OutX)
    {
        FLiveLinkSubjectFrameData Evaluated;
        if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                LiveSubjectKey, ULiveLinkAnimationRole::StaticClass(), Evaluated))
        {
            return false;
        }
        const FLiveLinkAnimationFrameData* Animation =
            Evaluated.FrameData.Cast<FLiveLinkAnimationFrameData>();
        if (!Animation || !Animation->Transforms.IsValidIndex(0))
        {
            return false;
        }
        OutX = Animation->Transforms[0].GetTranslation().X;
        return true;
    };
    TestTrue(TEXT("peer fixture is written"),
        FFileHelper::SaveStringToFile(
            FString::Printf(TEXT("{\"port\":%d,\"bones\":[%s],\"command\":\"%s\"}"),
                Port, *Bones, *CommandPath.Replace(TEXT("\\"), TEXT("/"))),
            *FixturePath));
    // Empty result so the first poll cannot read a stale file.
    TestTrue(TEXT("peer result is initialized"),
        FFileHelper::SaveStringToFile(TEXT("{\"phase\":\"starting\"}"), *ResultPath));
    TestTrue(TEXT("initial stream command is written"), WriteCommand(TEXT("stream"), 1));
    const FString ProcArgs = FString::Printf(TEXT("\"%s\" --fixture \"%s\" --result \"%s\""),
        *Peer, *FixturePath, *ResultPath);
    FProcHandle Process = FPlatformProcess::CreateProc(*Mayapy, *ProcArgs, false, true, true,
        nullptr, 0, nullptr, nullptr);
    PeerProcess = Process;
    TestTrue(TEXT("real Maya process starts"), Process.IsValid());
    int32 Stage = 0;
    bool bSawFirstPose = false;
    bool bSawSecondPose = false;
    bool bRefreshed = false;
    bool bPeerDisconnected = false;
    bool bReconnectCommanded = false;
    const double Deadline = FPlatformTime::Seconds() + 300.0;
    while (Process.IsValid() && FPlatformProcess::IsProcRunning(Process)
        && FPlatformTime::Seconds() < Deadline && Stage < 5)
    {
        Source->Update();
        LiveLinkClient.ForceTick();
        double RootX = 0.0;
        const bool bEvaluated = EvaluateRootX(RootX);
        TSharedPtr<FJsonObject> ResultObject = ReadResult();
        const FString Phase = ResultObject.IsValid()
            ? ResultObject->GetStringField(TEXT("phase")) : FString();
        switch (Stage)
        {
            case 0:
                if (Phase == TEXT("streaming") && bEvaluated
                    && FMath::IsNearlyEqual(RootX, 10.0, 0.1))
                {
                    bSawFirstPose = true;
                    WriteCommand(TEXT("stream"), 2);
                    Stage = 1;
                }
                break;
            case 1:
                if (bEvaluated && FMath::IsNearlyEqual(RootX, 20.0, 0.1))
                {
                    bSawSecondPose = true;
                    const FMtoUPreviewReadiness Readiness =
                        FMtoUPreviewPreparation::RefreshActor(*Actor);
                    bRefreshed = Readiness.IsUsable() && Readiness.GeneratedPreview != nullptr
                        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
                        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()
                            == Readiness.GeneratedPreview;
                    Stage = 2;
                }
                break;
            case 2:
                if (Phase == TEXT("disconnected"))
                {
                    Stage = 3;
                }
                break;
            case 3:
                if ((Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED"))))
                {
                    // The actor's Disconnected status lands on the Update that
                    // drains the ended session, after the refresh itself.
                    Source->Update();
                    LiveLinkClient.ForceTick();
                    bPeerDisconnected = Actor->GetConnectionState() == EMtoUConnectionState::Disconnected;
                    WriteCommand(TEXT("reconnect"), 0);
                    bReconnectCommanded = true;
                    Stage = 4;
                }
                break;
            case 4:
                if (Phase == TEXT("reconnected") && bEvaluated
                    && FMath::IsNearlyEqual(RootX, 30.0, 0.1)
                    && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver)
                {
                    WriteCommand(TEXT("stop"), 0);
                    Stage = 5;
                }
                break;
            default:
                break;
        }
        FPlatformProcess::Sleep(0.005f);
    }
    TestTrue(TEXT("real Maya animation streams before refresh"), bSawFirstPose);
    TestTrue(TEXT("real Maya animation advances while streaming"), bSawSecondPose);
    TestTrue(TEXT("public refresh ends the Maya session and shows Generated Preview"), bRefreshed);
    TestTrue(TEXT("Unreal observes Disconnected after the ended session drains"), bPeerDisconnected);
    TestTrue(TEXT("reconnect was commanded only after Maya observed the disconnect"), bReconnectCommanded);
    const double PeerExitDeadline = FPlatformTime::Seconds() + 60.0;
    while (Process.IsValid() && FPlatformProcess::IsProcRunning(Process)
        && FPlatformTime::Seconds() < PeerExitDeadline)
    {
        FPlatformProcess::Sleep(0.05f);
    }
    int32 ExitCode = -1;
    if (Process.IsValid())
    {
        if (FPlatformProcess::IsProcRunning(Process))
        {
            FPlatformProcess::TerminateProc(Process, true);
            AddError(TEXT("Real Maya peer timed out"));
        }
        FPlatformProcess::GetProcReturnCode(Process, &ExitCode);
        FPlatformProcess::CloseProc(Process);
        PeerProcess.Reset();
    }
    TestEqual(TEXT("real Maya peer exits cleanly"), ExitCode, 0);
    TSharedPtr<FJsonObject> FinalResult = ReadResult();
    TestTrue(TEXT("Maya result is readable"), FinalResult.IsValid());
    if (FinalResult.IsValid())
    {
        TestTrue(TEXT("Maya peer completed all phases"), FinalResult->GetBoolField(TEXT("ok")));
        const TSharedPtr<FJsonObject>* Disconnected = nullptr;
        if (FinalResult->TryGetObjectField(TEXT("disconnected"), Disconnected) && Disconnected)
        {
            TestTrue(TEXT("Maya observed the refresh disconnect"),
                (*Disconnected)->GetBoolField(TEXT("observed")));
            TestFalse(TEXT("Maya never reconnected on its own"),
                (*Disconnected)->GetBoolField(TEXT("auto_reconnect")));
            FString DiagnosticCode;
            (*Disconnected)->TryGetStringField(TEXT("diagnostic_code"), DiagnosticCode);
            AddInfo(FString::Printf(TEXT("Maya terminal diagnostic: %s"), *DiagnosticCode));
        }
        else
        {
            AddError(TEXT("Maya result lacks the disconnect record"));
        }
        const TSharedPtr<FJsonObject>* Reconnected = nullptr;
        if (FinalResult->TryGetObjectField(TEXT("reconnected"), Reconnected) && Reconnected)
        {
            TestTrue(TEXT("Maya reconnected with a new explicit session"),
                (*Reconnected)->GetBoolField(TEXT("new_session")));
        }
        else
        {
            AddError(TEXT("Maya result lacks the reconnect record"));
        }
        FString FinalText;
        FFileHelper::LoadFileToString(FinalText, *ResultPath);
        AddInfo(FString::Printf(TEXT("Maya result: %s"), *FinalText));
    }
    return true;
}

// Issue #39 re-review: the Details "Refresh Preview" button body (scoped
// slow task plus public RefreshActor with stage progress) must end the
// active Animation session. Automation executes the exact click handler the
// button invokes and proves the customization stays registered; a synthetic
// Slate click is unreliable headless (an unhosted DetailsView materializes
// no property rows in NullRHI), so one physical click still needs manual
// confirmation.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUDetailsRefreshClickTest,
    "MtoULiveLink.Editor.Details.RefreshClick",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUDetailsRefreshClickTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    auto PollUntil = [](TFunctionRef<bool()> Predicate)
    {
        const double Deadline = FPlatformTime::Seconds() + 2.0;
        do
        {
            if (Predicate())
            {
                return true;
            }
            FPlatformProcess::Sleep(0.005f);
        }
        while (FPlatformTime::Seconds() < Deadline);
        return Predicate();
    };
    auto Utf8 = [](const FString& Text)
    {
        FTCHARToUTF8 Converted(*Text);
        TArray<uint8> Bytes;
        Bytes.Append(reinterpret_cast<const uint8*>(Converted.Get()), Converted.Length());
        return Bytes;
    };
    auto FromUtf8 = [](const TArray<uint8>& Bytes)
    {
        FUTF8ToTCHAR Converted(reinterpret_cast<const ANSICHAR*>(Bytes.GetData()), Bytes.Num());
        return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
    };
    auto Prefix = [](uint64 Length)
    {
        TArray<uint8> Bytes;
        Bytes.SetNumUninitialized(8);
        for (int32 Index = 0; Index < 8; ++Index)
        {
            Bytes[Index] = static_cast<uint8>(Length >> ((7 - Index) * 8));
        }
        return Bytes;
    };
    auto PacketFor = [&](const FString& Text)
    {
        TArray<uint8> Payload = Utf8(Text);
        TArray<uint8> Bytes = Prefix(Payload.Num());
        Bytes.Append(Payload);
        return Bytes;
    };
    auto TransformJson = [](const FTransform& Transform)
    {
        const FVector Translation = Transform.GetTranslation();
        const FQuat Rotation = Transform.GetRotation();
        const FVector Scale = Transform.GetScale3D();
        return FString::Printf(
            TEXT("[%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g]"),
            Translation.X, Translation.Y, Translation.Z,
            Rotation.X, Rotation.Y, Rotation.Z, Rotation.W,
            Scale.X, Scale.Y, Scale.Z);
    };
    auto BonesJsonFor = [&](const FReferenceSkeleton& Skeleton)
    {
        FString Bones;
        for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
        {
            if (Index > 0)
            {
                Bones += TEXT(",");
            }
            Bones += FString::Printf(
                TEXT("[\"%s\",%d,%s]"),
                *Skeleton.GetBoneName(Index).ToString(),
                Skeleton.GetParentIndex(Index),
                *TransformJson(Skeleton.GetRefBonePose()[Index]));
        }
        return Bones;
    };
    auto FrameJsonFor = [&](const FReferenceSkeleton& Skeleton, const FVector& RootTranslation)
    {
        FString Transforms;
        for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
        {
            if (Index > 0)
            {
                Transforms += TEXT(",");
            }
            FTransform Pose = Skeleton.GetRefBonePose()[Index];
            if (Index == 0)
            {
                Pose.SetTranslation(RootTranslation);
            }
            Transforms += TransformJson(Pose);
        }
        return FString::Printf(TEXT("{\"type\":\"frame\",\"transforms\":[%s],\"curves\":[]}"), *Transforms);
    };
    ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
    if (!SocketSubsystem)
    {
        return false;
    }
    IModularFeatures& Features = IModularFeatures::Get();
    TestTrue(TEXT("Live Link client feature is available"),
        Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName));
    if (!Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName))
    {
        return false;
    }
    ILiveLinkClient& LiveLinkClient =
        Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);
    TSharedPtr<FMtoULiveLinkSource> GuardSource;
    UWorld* GuardWorld = nullptr;
    ON_SCOPE_EXIT
    {
        if (GuardSource.IsValid())
        {
            GuardSource->StopListener();
            LiveLinkClient.RemoveSource(GuardSource.ToSharedRef());
        }
        if (GuardWorld)
        {
            GuardWorld->DestroyWorld(false);
            if (GEngine)
            {
                GEngine->DestroyWorldContext(GuardWorld);
            }
        }
    };
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUDetailsRefreshClickWorld"));
    USkeletalMesh* Driver = MakeMorphDriver(*WorldPackage);
    UStaticMesh* Preview = Driver ? MakePreview(*Driver, *WorldPackage) : nullptr;
    TestNotNull(TEXT("click Driver with Morphs is created"), Driver);
    TestNotNull(TEXT("click Preview is created"), Preview);
    if (!Driver || !Preview)
    {
        return false;
    }
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false, TEXT("MtoUDetailsRefreshClickWorld"), WorldPackage, true);
    TestNotNull(TEXT("editor world is created"), World);
    if (!World)
    {
        return false;
    }
    GuardWorld = World;
    if (GEngine)
    {
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
    }
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    Binding->SkeletalMesh = Driver;
    Binding->PreviewStaticMesh = Preview;
    TestNotNull(TEXT("binding actor is created"), Actor);
    if (!Actor)
    {
        return false;
    }
    Actor->SetBinding(Binding);
    // v10 negotiation names one explicitly paired object; the runtime refuses an
    // init for an object the user has not paired.
    {
        FString PairError;
        TestTrue(TEXT("the character target is paired"),
            MtoUPairLinkageTarget(*Actor, TEXT("character"), PairError));
        if (!PairError.IsEmpty())
        {
            AddError(PairError);
        }
    }
    // Nothing has streamed to this actor yet, so it reads as not connected
    // rather than as a link that was lost.
    TestEqual(TEXT("a fresh actor reads as not connected"),
        FMtoULiveLinkActorDetails::MakeStatusView(Actor).Connection.ToString(),
        FString(TEXT("未连接")));
    const FReferenceSkeleton* TestSkeleton = &Driver->GetRefSkeleton();
    const FString BonesJson = BonesJsonFor(*TestSkeleton);
    auto Loopback = [&](uint16 Port)
    {
        TSharedRef<FInternetAddr> Address = SocketSubsystem->CreateInternetAddr();
        bool bValid = false;
        Address->SetIp(TEXT("127.0.0.1"), bValid);
        check(bValid);
        Address->SetPort(Port);
        return Address;
    };
    auto DestroySocket = [&](FSocket*& Socket)
    {
        if (Socket)
        {
            Socket->Close();
            SocketSubsystem->DestroySocket(Socket);
            Socket = nullptr;
        }
    };
    auto SendBytes = [&](FSocket& Socket, const uint8* Data, int32 Num)
    {
        int32 Offset = 0;
        const double Deadline = FPlatformTime::Seconds() + 2.0;
        while (Offset < Num && FPlatformTime::Seconds() < Deadline)
        {
            int32 Sent = 0;
            if (Socket.Send(Data + Offset, Num - Offset, Sent) && Sent > 0)
            {
                Offset += Sent;
            }
            else
            {
                Socket.Wait(ESocketWaitConditions::WaitForWrite, FTimespan::FromMilliseconds(5));
            }
        }
        return Offset == Num;
    };
    FSocket* Reservation = SocketSubsystem->CreateSocket(NAME_Stream, TEXT("MtoUDetailsRefreshClick reservation"));
    TestNotNull(TEXT("test port can be reserved"), Reservation);
    if (!Reservation)
    {
        return false;
    }
    Reservation->Bind(*Loopback(0));
    Reservation->Listen(1);
    TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
    Reservation->GetAddress(*ReservedAddress);
    const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
    DestroySocket(Reservation);
    TestTrue(TEXT("ephemeral listening port is reported"), Port > 0);
    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
    GuardSource = Source;
    // The Binding actors end a connection through the active source.
    const TSharedPtr<FMtoULiveLinkSource> PreviousActiveSource = MtoUSetActiveSource(Source);
    ON_SCOPE_EXIT { MtoUSetActiveSource(PreviousActiveSource); };
    TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
    const FLiveLinkSubjectKey LiveSubjectKey(SourceGuid, FName(TEXT("MtoU_Character")));
    TestTrue(TEXT("source reaches listening state"),
        PollUntil([&]() { return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED"))); }));
    auto ReceiveOne = [&](FSocket& Socket, TArray<uint8>& OutPayload, TFunctionRef<void()> Pump)
    {
        TArray<uint8> Pending;
        return PollUntil([&]()
        {
            Pump();
            uint8 Buffer[65536];
            int32 Read = 0;
            if (Socket.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read) && Read > 0)
            {
                Pending.Append(Buffer, Read);
            }
            if (Pending.Num() < 8)
            {
                return false;
            }
            uint64 Length = 0;
            for (int32 Index = 0; Index < 8; ++Index)
            {
                Length = (Length << 8) | Pending[Index];
            }
            if ((uint64)Pending.Num() < 8 + Length)
            {
                return false;
            }
            OutPayload.SetNumUninitialized((int32)Length);
            if (Length > 0)
            {
                FMemory::Memcpy(OutPayload.GetData(), Pending.GetData() + 8, (int32)Length);
            }
            return true;
        });
    };
    auto WaitForClose = [&](FSocket& Socket)
    {
        return PollUntil([&]()
        {
            uint8 Buffer[1024];
            int32 Read = 0;
            return !Socket.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read);
        });
    };
    auto ConnectClient = [&]()
    {
        FSocket* Socket = SocketSubsystem->CreateSocket(NAME_Stream, TEXT("MtoUDetailsRefreshClick client"));
        if (!Socket || !Socket->Connect(*Loopback(Port)))
        {
            DestroySocket(Socket);
            return (FSocket*)nullptr;
        }
        Socket->SetNonBlocking(true);
        const TArray<uint8> Hello = PacketFor(TEXT("{\"type\":\"hello\"," MTOU_SPACE_CONTRACT_FIELD "," MTOU_PROTOCOL_VERSION_FIELD
            ",\"maya_subject_id\":\"editor-automation-subject\",\"host\":\"maya\",\"maya_version\":\"2024\","
            "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},"
            "\"capabilities\":{\"linkage\":true,\"cache\":true,\"model\":true}}"));
        TArray<uint8> Ack;
        if (!SendBytes(*Socket, Hello.GetData(), Hello.Num())
            || !ReceiveOne(*Socket, Ack, [&]() { Source->Update(); }))
        { DestroySocket(Socket); }
        return Socket;
    };
    auto EvaluateRootX = [&](double& OutX)
    {
        FLiveLinkSubjectFrameData Evaluated;
        if (!LiveLinkClient.EvaluateFrameFromSource_AnyThread(
                LiveSubjectKey, ULiveLinkAnimationRole::StaticClass(), Evaluated))
        {
            return false;
        }
        const FLiveLinkAnimationFrameData* Animation =
            Evaluated.FrameData.Cast<FLiveLinkAnimationFrameData>();
        if (!Animation || !Animation->Transforms.IsValidIndex(0))
        {
            return false;
        }
        OutX = Animation->Transforms[0].GetTranslation().X;
        return true;
    };
    FSocket* AnimClient = ConnectClient();
    TestNotNull(TEXT("animation client connects"), AnimClient);
    const TArray<uint8> AnimInit = PacketFor(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
        *BonesJson));
    TestTrue(TEXT("animation init is sent"), AnimClient && SendBytes(*AnimClient, AnimInit.GetData(), AnimInit.Num()));
    TArray<uint8> Payload;
    TestTrue(TEXT("animation negotiation produces ready"), AnimClient && ReceiveOne(*AnimClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("animation ready selects the Driver display"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\""))
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
            && Actor->GetConnectionState() == EMtoUConnectionState::Connected);
    TestEqual(TEXT("a negotiated session reads as connected"),
        FMtoULiveLinkActorDetails::MakeStatusView(Actor).Connection.ToString(),
        FString(TEXT("已连接\n连接期间 UE 在后台保持更新")));
    const TArray<uint8> AnimFrame = PacketFor(FrameJsonFor(*TestSkeleton, FVector(11.0, 12.0, 13.0)));
    TestTrue(TEXT("animation frame is sent"), AnimClient && SendBytes(*AnimClient, AnimFrame.GetData(), AnimFrame.Num()));
    TestTrue(TEXT("animation frame reaches Live Link"),
        PollUntil([&]()
        {
            Source->Update();
            LiveLinkClient.ForceTick();
            double RootX = 0.0;
            return EvaluateRootX(RootX) && FMath::IsNearlyEqual(RootX, 11.0, 0.1);
        }));
    FPropertyEditorModule& PropertyEditor =
        FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
    TestTrue(TEXT("Details keeps the MtoU Preview customization registered for the Binding actor"),
        PropertyEditor.GetClassNameToDetailLayoutNameMap().Contains(
            AMtoULiveLinkActor::StaticClass()->GetFName()));
    // The Details status cache exists before the refresh, so the same instance
    // has to follow the readiness and display flip the click causes.
    FMtoULiveLinkActorDetails::FStatusPresenter StatusPresenter(Actor);
    const FString StatusBeforeRefresh = StatusPresenter.Get().State.ToString();
    // Execute the exact code the Details button invokes, including the
    // FScopedSlowTask/stage-callback path a direct RefreshActor call skips.
    FMtoULiveLinkActorDetails::HandleRefreshPreviewClicked(Actor);
    TestTrue(TEXT("Details click terminates the Animation session"), AnimClient && WaitForClose(*AnimClient));
    DestroySocket(AnimClient);
    TestTrue(TEXT("Details click returns source to listening"),
        PollUntil([&]()
        {
            Source->Update();
            return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED")));
        }));
    TestTrue(TEXT("Details click shows Generated Preview while disconnected"),
        PollUntil([&]()
        {
            Source->Update();
            return Actor->GetConnectionState() == EMtoUConnectionState::Disconnected
                && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
                && Actor->GetPreviewReadiness().GeneratedPreview != nullptr
                && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Actor->GetPreviewReadiness().GeneratedPreview;
        }));
    // The session that just ended is the real Source termination path, so the
    // panel reports an interruption instead of a link that never connected.
    TestEqual(TEXT("the terminated session reads as interrupted"),
        FMtoULiveLinkActorDetails::MakeStatusView(Actor).Connection.ToString(),
        FString(TEXT("连接已中断")));
    TestTrue(TEXT("the cached Details status follows the refreshed actor"),
        StatusPresenter.Get().State.ToString() != StatusBeforeRefresh
            && StatusPresenter.Get().State.ToString()
                == FMtoULiveLinkActorDetails::MakeStatusView(Actor).State.ToString()
            && StatusPresenter.Get().Display.ToString().Contains(TEXT("生成的预览网格")));
    FSocket* ReconnectClient = ConnectClient();
    TestNotNull(TEXT("animation reconnects explicitly after the Details click"), ReconnectClient);
    TestTrue(TEXT("reconnect init is sent"),
        ReconnectClient && SendBytes(*ReconnectClient, AnimInit.GetData(), AnimInit.Num()));
    Payload.Reset();
    TestTrue(TEXT("reconnect produces ready"), ReconnectClient && ReceiveOne(*ReconnectClient, Payload, [&]() { Source->Update(); }));
    TestTrue(TEXT("reconnect selects the Driver display"),
        FromUtf8(Payload).Contains(TEXT("\"type\":\"ready\""))
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::Driver
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Driver);
    TestEqual(TEXT("the reconnected session reads as connected again"),
        FMtoULiveLinkActorDetails::MakeStatusView(Actor).Connection.ToString(),
        FString(TEXT("已连接\n连接期间 UE 在后台保持更新")));
    // A peer that simply closes the socket is the same interruption, produced
    // by the worker's own disconnect detection.
    DestroySocket(ReconnectClient);
    TestTrue(TEXT("a peer disconnect ends the session"),
        PollUntil([&]()
        {
            Source->Update();
            return Actor->GetConnectionState() == EMtoUConnectionState::Disconnected;
        }));
    TestEqual(TEXT("a peer disconnect reads as interrupted"),
        FMtoULiveLinkActorDetails::MakeStatusView(Actor).Connection.ToString(),
        FString(TEXT("连接已中断")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterPartsPreviewTest,
    "MtoULiveLink.Editor.Preview.CharacterParts",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUCharacterPartsPreviewTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUCharacterPartsWorld"));
    FMtoUFullCharacterFixtures Fixtures;
    TestTrue(TEXT("full-character fixtures are created"),
        MakeFullCharacterFixtures(*WorldPackage, *this, Fixtures));
    if (!Fixtures.IsValid())
    {
        AddError(TEXT("full-character fixtures were not created"));
        return false;
    }
    UWorld* World = UWorld::CreateWorld(
        EWorldType::EditorPreview, false, TEXT("MtoUCharacterPartsWorld"), WorldPackage, true);
    AMtoULiveLinkActor* Actor = World ? World->SpawnActor<AMtoULiveLinkActor>() : nullptr;
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard(Binding);
    TestTrue(TEXT("character part world and binding are created"), Actor && Binding);
    if (!Actor || !Binding)
    {
        if (World)
        {
            World->DestroyWorld(false);
        }
        return false;
    }

    // The Head is a separate mesh of the same character: it shares the Primary
    // Driver's Skeleton and reference pose and owns a Morph the Driver has not.
    USkeletalMesh* Head = DuplicateObject<USkeletalMesh>(Fixtures.FullDriver, WorldPackage);
    TestNotNull(TEXT("separated Head mesh is created"), Head);
    if (!Head)
    {
        World->DestroyWorld(false);
        return false;
    }
    Head->ClearFlags(RF_Public | RF_Standalone);
    Head->SetSkeleton(Fixtures.FullDriver->GetSkeleton());
    Head->SetRefSkeleton(Fixtures.FullDriver->GetRefSkeleton());
    TestTrue(TEXT("the Head owns a part-only Morph"),
        AddUniformMorph(*Head, FName(TEXT("HeadSway")), FVector3f(0.0f, 0.0f, 1.5f)));

    Binding->SkeletalMesh = Fixtures.FullDriver;
    Binding->PreviewStaticMesh = Fixtures.Preview;
    FMtoUCharacterPart& HeadPart = Binding->AdditionalParts.AddDefaulted_GetRef();
    HeadPart.PartId = FGuid::NewGuid();
    HeadPart.PartName = TEXT("Head");
    HeadPart.SkeletalMesh = Head;
    HeadPart.bEnabled = true;
    Actor->SetBinding(Binding);
    Actor->PostRegisterAllComponents();

    const TArray<TObjectPtr<UMtoUCharacterPartComponent>>& PartComponents =
        Actor->GetCharacterPartComponents();
    TestTrue(TEXT("the Head joins the displayed character before any Refresh"),
        PartComponents.Num() == 1
        && PartComponents[0]->GetSkeletalMeshAsset() == Head
        && Actor->GetCharacterPartDiagnostics().IsEmpty());

    const FMtoUPreviewReadiness Refresh = FMtoUPreviewPreparation::RefreshActor(*Actor);
    TestTrue(TEXT("Model preview readies the garment with a separated part present"),
        Refresh.IsUsable() && Actor->GetPreviewReadiness().IsUsable());
    TestNotNull(TEXT("the garment Preview is generated"), Refresh.GeneratedPreview);
    const USkeletalMesh* Generated = Refresh.GeneratedPreview;
    if (!Generated)
    {
        World->DestroyWorld(false);
        return false;
    }

    // Garment identification, weight transfer, and Preview Morph transfer stay
    // Primary-only: the part's geometry and Morph library never enter the
    // Generated Preview.
    const auto GeneratedMorph = [Generated](const TCHAR* Name)
    {
        return Generated ? Generated->FindMorphTarget(FName(Name)) : nullptr;
    };
    TestNotNull(TEXT("the garment Morph still reaches the Generated Preview"),
        GeneratedMorph(TEXT("GarmentFlare")));
    TestNull(TEXT("the part-only Morph never enters the Generated Preview"),
        GeneratedMorph(TEXT("HeadSway")));
    TestNull(TEXT("a non-garment Driver Morph stays out of the Generated Preview"),
        GeneratedMorph(TEXT("FaceBlink")));

    TestTrue(TEXT("Model preview shows the garment, the Primary, and the part together"),
        Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Generated
        && PartComponents.Num() == 1
        && PartComponents[0]->GetSkeletalMeshAsset() == Head
        && PartComponents[0]->GetSkeletalMeshAsset()->GetSkeleton()
            == Fixtures.FullDriver->GetSkeleton());
    TestTrue(TEXT("original comparison keeps the separated part displayed"),
        Actor->ShowOriginalGarment()
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::OriginalGarment
        && PartComponents[0]->GetSkeletalMeshAsset() == Head);
    TestTrue(TEXT("Generated comparison restores without changing the part"),
        Actor->RestoreGeneratedGarment()
        && Actor->GetPreviewReadiness().GeneratedPreview == Generated
        && PartComponents[0]->GetSkeletalMeshAsset() == Head);

    // A composition change is not a Preview revision change: the generated
    // garment survives while the character composition resynchronizes.
    Binding->AdditionalParts[0].bEnabled = false;
    Actor->NotifyCharacterPartsChanged();
    const FMtoUPreviewReadiness AfterDisable = Actor->GetPreviewReadiness();
    TestTrue(TEXT("disabling a part keeps the current garment Preview ready"),
        AfterDisable.IsUsable()
        && AfterDisable.GeneratedPreview == Generated
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview);
    TestTrue(TEXT("a disabled part leaves the character display"),
        Actor->GetCharacterPartComponents().IsEmpty());
    TestTrue(TEXT("the disabled part stays visible in the Binding configuration"),
        Actor->GetCharacterPartSummary().Contains(TEXT("Head (disabled)")));

    // A reimported part is not a Preview revision change either: the session
    // must end for the next negotiation, while the generated garment and its
    // readiness survive and the part keeps its display component.
    Binding->AdditionalParts[0].bEnabled = true;
    Actor->NotifyCharacterPartsChanged();
    TestTrue(TEXT("re-enabling the part restores its display component"),
        Actor->GetCharacterPartComponents().Num() == 1
        && Actor->GetCharacterPartComponents()[0]->GetSkeletalMeshAsset() == Head);
    if (GEditor)
    {
        GEditor->GetEditorSubsystem<UImportSubsystem>()->BroadcastAssetReimport(Head);
    }
    const FMtoUPreviewReadiness AfterPartReimport = Actor->GetPreviewReadiness();
    TestTrue(TEXT("a part reimport keeps the current garment Preview ready"),
        AfterPartReimport.IsUsable()
        && AfterPartReimport.GeneratedPreview == Generated
        && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
        && Actor->GetCharacterPartComponents().Num() == 1
        && Actor->GetCharacterPartComponents()[0]->GetSkeletalMeshAsset() == Head);

    // The Preview revision boundary is unchanged: a Primary Driver reimport
    // still invalidates the garment Preview.
    if (GEditor)
    {
        GEditor->GetEditorSubsystem<UImportSubsystem>()->BroadcastAssetReimport(Fixtures.FullDriver);
    }
    TestTrue(TEXT("a Primary Driver reimport still invalidates the Preview"),
        !Actor->GetPreviewReadiness().IsUsable()
        && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == nullptr);

    World->DestroyWorld(false);
    return true;
}

// ---------------------------------------------------------------------------
// Issue #51 natural-tick comparison regression.
//
// The earlier comparison tests drive the actor, its animation, and a transient
// world directly. This one proves the same comparison through the editor's own
// loop: the Binding actor lives in the real editor world, the Details control
// performs every switch, and each displayed-bone and evaluated-Morph
// observation below reads the components after the editor advanced them. No
// command here calls Actor::Tick, TickAnimation, RefreshBoneTransforms, or
// World::Tick; between a socket send and its observation only the editor main
// loop (the Live Link client tick that updates the source, plus the natural
// component and actor tick behind the plugin's realtime override) may advance
// the display. Control-plane steps (negotiation, Details clicks, invalidation)
// still pump Source->Update for determinism and draw no display conclusion.
// ---------------------------------------------------------------------------
namespace
{
const TCHAR* const ComparisonGarmentMorph = TEXT("GarmentFlare");
const TCHAR* const ComparisonDriverOnlyMorph = TEXT("FaceBlink");
const TCHAR* const ComparisonPartOnlyMorph = TEXT("HeadSway");

FString ComparisonTransformJson(const FTransform& Transform)
{
    const FVector Translation = Transform.GetTranslation();
    const FQuat Rotation = Transform.GetRotation();
    const FVector Scale = Transform.GetScale3D();
    return FString::Printf(
        TEXT("[%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g,%.17g]"),
        Translation.X, Translation.Y, Translation.Z,
        Rotation.X, Rotation.Y, Rotation.Z, Rotation.W,
        Scale.X, Scale.Y, Scale.Z);
}

/** One Model frame in manifest order: garment, Driver-only, and part-only values. */
FString ComparisonFrameJson(const FReferenceSkeleton& Skeleton,
    const FVector& RootTranslation, const float GarmentFlare, const float FaceBlink,
    const float HeadSway)
{
    FString Transforms;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        if (Index > 0)
        {
            Transforms += TEXT(",");
        }
        FTransform Pose = Skeleton.GetRefBonePose()[Index];
        if (Index == 0)
        {
            Pose.SetTranslation(RootTranslation);
        }
        Transforms += ComparisonTransformJson(Pose);
    }
    return FString::Printf(
        TEXT("{\"type\":\"frame\",\"transforms\":[%s],\"curves\":[%.17g,%.17g,%.17g]}"),
        *Transforms, GarmentFlare, FaceBlink, HeadSway);
}

/**
 * Final evaluated Morph weight of the component's own mesh: the weight the
 * current animation evaluation left for skinning, not a value the test set.
 * False when the displayed mesh does not own the name at all.
 */
bool ComparisonEvaluatedMorphWeight(const USkeletalMeshComponent* Component,
    const TCHAR* Name, float& OutWeight)
{
    const USkeletalMesh* Mesh = Component ? Component->GetSkeletalMeshAsset() : nullptr;
    const UMorphTarget* Morph = Mesh ? Mesh->FindMorphTarget(FName(Name)) : nullptr;
    if (!Morph)
    {
        return false;
    }
    const int32* WeightIndex = Component->ActiveMorphTargets.Find(Morph);
    if (!WeightIndex || !Component->MorphTargetWeights.IsValidIndex(*WeightIndex))
    {
        return false;
    }
    OutWeight = Component->MorphTargetWeights[*WeightIndex];
    return true;
}

bool ComparisonPollUntil(TFunctionRef<bool()> Predicate, const double Timeout = 2.0)
{
    const double Deadline = FPlatformTime::Seconds() + Timeout;
    do
    {
        if (Predicate())
        {
            return true;
        }
        FPlatformProcess::Sleep(0.005f);
    }
    while (FPlatformTime::Seconds() < Deadline);
    return Predicate();
}

TArray<uint8> ComparisonPacket(const FString& Text)
{
    FTCHARToUTF8 Converted(*Text);
    TArray<uint8> Payload;
    Payload.Append(reinterpret_cast<const uint8*>(Converted.Get()), Converted.Length());
    TArray<uint8> Bytes;
    Bytes.SetNumUninitialized(8);
    const uint64 Length = static_cast<uint64>(Payload.Num());
    for (int32 Index = 0; Index < 8; ++Index)
    {
        Bytes[Index] = static_cast<uint8>(Length >> ((7 - Index) * 8));
    }
    Bytes.Append(Payload);
    return Bytes;
}

FString ComparisonFromUtf8(const TArray<uint8>& Bytes)
{
    FUTF8ToTCHAR Converted(reinterpret_cast<const ANSICHAR*>(Bytes.GetData()), Bytes.Num());
    return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
}

bool ComparisonSend(FSocket& Socket, const uint8* Data, const int32 Num)
{
    int32 Offset = 0;
    const double Deadline = FPlatformTime::Seconds() + 2.0;
    while (Offset < Num && FPlatformTime::Seconds() < Deadline)
    {
        int32 Sent = 0;
        if (Socket.Send(Data + Offset, Num - Offset, Sent) && Sent > 0)
        {
            Offset += Sent;
        }
        else
        {
            Socket.Wait(ESocketWaitConditions::WaitForWrite, FTimespan::FromMilliseconds(5));
        }
    }
    return Offset == Num;
}

bool ComparisonReceive(FSocket& Socket, TArray<uint8>& OutPayload,
    TFunctionRef<void()> Pump, const double Timeout = 2.0)
{
    TArray<uint8> Pending;
    return ComparisonPollUntil([&]()
    {
        Pump();
        uint8 Buffer[65536];
        int32 Read = 0;
        if (Socket.Recv(Buffer, UE_ARRAY_COUNT(Buffer), Read) && Read > 0)
        {
            Pending.Append(Buffer, Read);
        }
        while (Pending.Num() >= 8)
        {
        if (Pending.Num() < 8)
        {
            return false;
        }
        uint64 Length = 0;
        for (int32 Index = 0; Index < 8; ++Index)
        {
            Length = (Length << 8) | Pending[Index];
        }
        if (static_cast<uint64>(Pending.Num()) < 8 + Length)
        {
            return false;
        }
        OutPayload.SetNumUninitialized(static_cast<int32>(Length));
        if (Length > 0)
        {
            FMemory::Memcpy(OutPayload.GetData(), Pending.GetData() + 8,
                static_cast<int32>(Length));
        }
        Pending.RemoveAt(0, static_cast<int32>(8 + Length), EAllowShrinking::No);
        if (!ComparisonFromUtf8(OutPayload).Contains(TEXT("\"type\":\"hello_ack\""))) { return true; }
        }
        return false;
    }, Timeout);
}

FSocket* ComparisonConnect(ISocketSubsystem& SocketSubsystem, const uint16 Port)
{
    TSharedRef<FInternetAddr> Address = SocketSubsystem.CreateInternetAddr();
    bool bValid = false;
    Address->SetIp(TEXT("127.0.0.1"), bValid);
    Address->SetPort(Port);
    FSocket* Socket = SocketSubsystem.CreateSocket(
        NAME_Stream, TEXT("MtoUComparisonNaturalTick client"));
    if (!Socket || !Socket->Connect(*Address))
    {
        if (Socket)
        {
            SocketSubsystem.DestroySocket(Socket);
        }
        return nullptr;
    }
    Socket->SetNonBlocking(true);
    const TArray<uint8> Hello = ComparisonPacket(TEXT("{\"type\":\"hello\"," MTOU_SPACE_CONTRACT_FIELD "," MTOU_PROTOCOL_VERSION_FIELD
        ",\"maya_subject_id\":\"editor-comparison-subject\",\"host\":\"maya\",\"maya_version\":\"2024\","
        "\"scene\":{\"linear_unit\":\"cm\",\"unit_scale_cm\":1,\"fps\":24},"
        "\"capabilities\":{\"linkage\":true,\"cache\":true,\"model\":true}}"));
    ComparisonSend(*Socket, Hello.GetData(), Hello.Num());
    return Socket;
}

struct FMtoUComparisonExpectation
{
    FVector Pose = FVector::ZeroVector;
    float GarmentFlare = 0.0f;
    float FaceBlink = 0.0f;
    float HeadSway = 0.0f;
};

struct FMtoUComparisonNaturalTickState
{
    ISocketSubsystem* SocketSubsystem = nullptr;
    FSocket* Client = nullptr;
    TSharedPtr<FMtoULiveLinkSource> Source;
    // The source the editor had before this test made its own the active one.
    TSharedPtr<FMtoULiveLinkSource> PreviousActiveSource;
    bool bActiveSourceSet = false;
    UWorld* EditorWorld = nullptr;
    AMtoULiveLinkActor* Actor = nullptr;
    TStrongObjectPtr<UMtoULiveLinkBinding> BindingGuard;
    USkeletalMeshComponent* DriverDisplay = nullptr;
    UMtoUCharacterPartComponent* PartComponent = nullptr;
    UStaticMesh* PreviewInput = nullptr;
    const FReferenceSkeleton* Skeleton = nullptr;
    USkeletalMesh* PreviewMesh = nullptr;
    EMtoUPreviewState ReadinessState = EMtoUPreviewState::None;
    FName RootBoneId = NAME_None;
    uint64 Session = 0;
    FTransform ActorTransform = FTransform::Identity;
    TArray<TPair<FLevelEditorViewportClient*, bool>> SavedRealtime;
    bool bSetupFailed = false;
};

/** The visible character state the editor loop must reach on its own. */
bool ComparisonDisplayMatches(const FMtoUComparisonNaturalTickState& State,
    const FMtoUComparisonExpectation& Expected)
{
    USkeletalMeshComponent* Leader =
        State.Actor ? State.Actor->GetSkeletalMeshComponent() : nullptr;
    USkeletalMeshComponent* Driver = State.DriverDisplay;
    UMtoUCharacterPartComponent* Part = State.PartComponent;
    if (!Leader || !Driver || !Part
        || !Leader->IsRegistered() || !Driver->IsRegistered() || !Part->IsRegistered())
    {
        return false;
    }
    float Garment = 0.0f;
    float LeaderGarment = 0.0f;
    float DriverOnly = 0.0f;
    float PartOnly = 0.0f;
    return Leader->GetBoneTransform(State.RootBoneId, RTS_World).GetTranslation()
            .Equals(Expected.Pose, 1.0f)
        && Driver->GetBoneTransform(State.RootBoneId, RTS_World).GetTranslation()
            .Equals(Expected.Pose, 1.0f)
        && Part->GetBoneTransform(State.RootBoneId, RTS_World).GetTranslation()
            .Equals(Expected.Pose, 1.0f)
        && ComparisonEvaluatedMorphWeight(Leader, ComparisonGarmentMorph, LeaderGarment)
        && FMath::IsNearlyEqual(LeaderGarment, Expected.GarmentFlare, 1.e-3f)
        && ComparisonEvaluatedMorphWeight(Driver, ComparisonGarmentMorph, Garment)
        && FMath::IsNearlyEqual(Garment, Expected.GarmentFlare, 1.e-3f)
        && ComparisonEvaluatedMorphWeight(Driver, ComparisonDriverOnlyMorph, DriverOnly)
        && FMath::IsNearlyEqual(DriverOnly, Expected.FaceBlink, 1.e-3f)
        && ComparisonEvaluatedMorphWeight(Part, ComparisonPartOnlyMorph, PartOnly)
        && FMath::IsNearlyEqual(PartOnly, Expected.HeadSway, 1.e-3f);
}

/** Every value the predicate above observes, for a failed wait. */
FString ComparisonDisplayReport(const FMtoUComparisonNaturalTickState& State,
    const FMtoUComparisonExpectation& Expected)
{
    USkeletalMeshComponent* Leader =
        State.Actor ? State.Actor->GetSkeletalMeshComponent() : nullptr;
    USkeletalMeshComponent* Driver = State.DriverDisplay;
    UMtoUCharacterPartComponent* Part = State.PartComponent;
    const auto BoneText = [&](const USkeletalMeshComponent* Component)
    {
        return Component && Component->IsRegistered() && !State.RootBoneId.IsNone()
            ? Component->GetBoneTransform(State.RootBoneId, RTS_World).GetTranslation().ToString()
            : FString(TEXT("<not displayed>"));
    };
    const auto WeightText = [](const USkeletalMeshComponent* Component, const TCHAR* Name)
    {
        if (!Component)
        {
            return FString(TEXT("<no component>"));
        }
        const USkeletalMesh* Mesh = Component->GetSkeletalMeshAsset();
        const UMorphTarget* Morph = Mesh ? Mesh->FindMorphTarget(FName(Name)) : nullptr;
        const int32* WeightIndex = Morph ? Component->ActiveMorphTargets.Find(Morph) : nullptr;
        const FString Weight = WeightIndex && Component->MorphTargetWeights.IsValidIndex(*WeightIndex)
            ? FString::Printf(TEXT("%.4f"), Component->MorphTargetWeights[*WeightIndex])
            : FString(TEXT("<none>"));
        float CurveValue = 0.0f;
        const bool bCurveValue = Component->GetCurveValue(FName(Name), 0.0f, CurveValue);
        const FString Curve = bCurveValue
            ? FString::Printf(TEXT("%.4f"), CurveValue)
            : FString(TEXT("<none>"));
        return FString::Printf(TEXT("weight %s (mesh %s, owns Morph %s, active %s, curve %s)"),
            *Weight,
            Mesh ? *Mesh->GetName() : TEXT("<null>"),
            Morph ? TEXT("yes") : TEXT("no"),
            WeightIndex ? TEXT("yes") : TEXT("no"),
            *Curve);
    };
    return FString::Printf(
        TEXT("expected pose %s with garment %.4f, Driver-only %.4f, part-only %.4f; saw Generated %s, Driver %s, part %s; evaluated weights: Generated garment %s, Driver garment %s, Driver-only %s, part-only %s"),
        *Expected.Pose.ToString(), Expected.GarmentFlare, Expected.FaceBlink, Expected.HeadSway,
        *BoneText(Leader), *BoneText(Driver), *BoneText(Part),
        *WeightText(Leader, ComparisonGarmentMorph),
        *WeightText(Driver, ComparisonGarmentMorph),
        *WeightText(Driver, ComparisonDriverOnlyMorph),
        *WeightText(Part, ComparisonPartOnlyMorph));
}

/** Session, Preview revision, readiness, and actor transform survive every switch. */
void CheckComparisonInvariants(FAutomationTestBase& Test,
    const FMtoUComparisonNaturalTickState& State, const TCHAR* Stage)
{
    const AMtoULiveLinkActor* Actor = State.Actor;
    Test.TestTrue(FString::Printf(
            TEXT("%s: the switch changed neither the session, the Preview revision, nor readiness"),
            Stage),
        Actor
        && Actor->GetPreviewReadiness().GeneratedPreview == State.PreviewMesh
        && Actor->GetPreviewReadiness().State == State.ReadinessState
        && State.Source.IsValid()
        && FMtoURefreshEndsSessionTestAccess::Session(*State.Source) == State.Session
        && Actor->GetActorTransform().Equals(State.ActorTransform));
}

/** Records the reached display state as report evidence for this observation. */
void AddComparisonObservation(FAutomationTestBase& Test,
    const FMtoUComparisonNaturalTickState& State, const TCHAR* Stage,
    const FMtoUComparisonExpectation& Expected)
{
    Test.AddInfo(FString::Printf(TEXT("%s: %s"), Stage, *ComparisonDisplayReport(State, Expected)));
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPreviewComparisonNaturalTickTest,
    "MtoULiveLink.Editor.Preview.ComparisonNaturalTick",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPreviewComparisonNaturalTickTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
#if !WITH_EDITOR
    AddError(TEXT("the comparison natural-tick regression requires an editor build."));
    return false;
#else
    if (!GEditor)
    {
        AddError(TEXT("the comparison natural-tick regression requires GEditor."));
        return false;
    }
    FMtoUPreviewComparisonNaturalTickTest* Self = this;
    TSharedRef<FMtoUComparisonNaturalTickState> State =
        MakeShared<FMtoUComparisonNaturalTickState>();

    const FMtoUComparisonExpectation GeneratedPose{
        FVector(21.0, 22.0, 23.0), 0.35f, 0.45f, 0.55f};
    const FMtoUComparisonExpectation OriginalPose{
        FVector(31.0, 32.0, 33.0), 0.40f, 0.50f, 0.60f};
    const FMtoUComparisonExpectation OriginalPoseAgain{
        FVector(41.0, 42.0, 43.0), 0.45f, 0.55f, 0.65f};
    const FMtoUComparisonExpectation RestoredPose{
        FVector(51.0, 52.0, 53.0), 0.50f, 0.60f, 0.70f};

    // Setup: negotiate the Model workflow with the Generated, Driver-only, and
    // part-only Morph manifest in the real editor world. This control plane
    // pumps Source->Update for determinism; no display conclusion is drawn here.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State]()
    {
        ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
        Self->TestNotNull(TEXT("platform socket subsystem is available"), SocketSubsystem);
        IModularFeatures& Features = IModularFeatures::Get();
        const bool bLiveLinkClient =
            Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName);
        Self->TestTrue(TEXT("Live Link client feature is available"), bLiveLinkClient);
        UWorld* EditorWorld = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
        Self->TestNotNull(TEXT("real editor world is available"), EditorWorld);
        Self->TestTrue(TEXT("real editor world is an editor world"),
            EditorWorld && EditorWorld->WorldType == EWorldType::Editor);
        int32 ViewportCount = 0;
        if (GEditor)
        {
            for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
            {
                if (ViewportClient)
                {
                    ++ViewportCount;
                }
            }
        }
        Self->TestTrue(TEXT("at least one real level viewport drives the editor tick"),
            ViewportCount > 0);
        int32 ExistingPlaced = 0;
        if (EditorWorld)
        {
            for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
            {
                if (!It->HasAnyFlags(RF_ClassDefaultObject) && IsValid(*It)
                    && It->GetWorld() == EditorWorld)
                {
                    ++ExistingPlaced;
                }
            }
        }
        Self->TestEqual(TEXT("editor world starts without a stale binding actor"), ExistingPlaced, 0);
        // A world an earlier test destroyed is only collected on the next GC,
        // while the plugin requires exactly one placed editor-world binding
        // actor for a Model connection. Collecting here keeps this regression
        // independent of test order instead of inheriting that pending world.
        CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
        int32 ExistingPlacedElsewhere = 0;
        for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
        {
            if (!It->HasAnyFlags(RF_ClassDefaultObject) && IsValid(*It) && It->GetWorld()
                && It->GetWorld() != EditorWorld
                && It->GetWorld()->WorldType == EWorldType::Editor)
            {
                ++ExistingPlacedElsewhere;
            }
        }
        Self->TestEqual(TEXT("no other placed editor-world binding actor survives collection"),
            ExistingPlacedElsewhere, 0);
        if (!SocketSubsystem || !bLiveLinkClient || !EditorWorld
            || EditorWorld->WorldType != EWorldType::Editor || ViewportCount == 0
            || ExistingPlaced != 0 || ExistingPlacedElsewhere != 0)
        {
            State->bSetupFailed = true;
            return true;
        }
        State->SocketSubsystem = SocketSubsystem;
        State->EditorWorld = EditorWorld;
        for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
        {
            if (ViewportClient)
            {
                State->SavedRealtime.Add(TPair<FLevelEditorViewportClient*, bool>(
                    ViewportClient, ViewportClient->IsRealtime()));
            }
        }
        ILiveLinkClient& LiveLinkClient =
            Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName);

        UPackage* WorldPackage = CreatePackage(TEXT("/Temp/MtoUComparisonNaturalTickWorld"));
        FMtoUFullCharacterFixtures Fixtures;
        const bool bFixtures = MakeFullCharacterFixtures(*WorldPackage, *Self, Fixtures);
        // An FBX-imported character carries Morph Target curve metadata, so its
        // streamed Morph values reach the evaluated Morph weights. The
        // transient fixtures get the same metadata on their own Skeleton
        // duplicate, which keeps the shared engine asset untouched and is
        // inherited by the Generated Preview the driver builds.
        USkeleton* FixtureSkeleton = bFixtures
            ? DuplicateObject<USkeleton>(Fixtures.FullDriver->GetSkeleton(), WorldPackage)
            : nullptr;
        if (FixtureSkeleton)
        {
            Fixtures.FullDriver->SetSkeleton(FixtureSkeleton);
            for (const TCHAR* Morph : {ComparisonGarmentMorph, ComparisonDriverOnlyMorph,
                     TEXT("ArmRaise"), TEXT("HairSway"), ComparisonPartOnlyMorph})
            {
                FixtureSkeleton->AddCurveMetaData(FName(Morph), false);
                if (FCurveMetaData* MetaData = FixtureSkeleton->GetCurveMetaData(FName(Morph)))
                {
                    MetaData->Type.bMorphtarget = true;
                }
            }
        }
        const FCurveMetaData* FixtureMorphMetaData = FixtureSkeleton
            ? FixtureSkeleton->GetCurveMetaData(FName(ComparisonGarmentMorph))
            : nullptr;
        Self->TestTrue(TEXT("the fixture Skeleton carries imported Morph curve metadata"),
            FixtureMorphMetaData && FixtureMorphMetaData->Type.bMorphtarget);
        USkeletalMesh* PartMesh = bFixtures
            ? DuplicateObject<USkeletalMesh>(Fixtures.FullDriver, WorldPackage)
            : nullptr;
        if (PartMesh)
        {
            PartMesh->ClearFlags(RF_Public | RF_Standalone);
            PartMesh->SetSkeleton(FixtureSkeleton);
            PartMesh->SetRefSkeleton(Fixtures.FullDriver->GetRefSkeleton());
        }
        const bool bPartMorph = PartMesh && AddUniformMorph(
            *PartMesh, FName(ComparisonPartOnlyMorph), FVector3f(0.0f, 0.0f, 1.5f));
        Self->TestTrue(TEXT("full-character fixtures and a part-only Morph are created"),
            bFixtures && Fixtures.IsValid() && bPartMorph);
        if (!bFixtures || !Fixtures.IsValid() || !bPartMorph)
        {
            State->bSetupFailed = true;
            return true;
        }
        // RegisterMorphTarget(..., bInvalidateRenderData=false) leaves the morph
        // name lookup unbuilt. A loaded character has it, and the engine
        // resolves streamed Morph values through it, so the fixtures build it
        // exactly as loading would.
        Fixtures.FullDriver->InitMorphTargets();
        PartMesh->InitMorphTargets();
        Self->TestTrue(TEXT("the fixture meshes resolve their Morph names"),
            Fixtures.FullDriver->FindMorphTarget(FName(ComparisonGarmentMorph)) != nullptr
            && Fixtures.FullDriver->FindMorphTarget(FName(ComparisonDriverOnlyMorph)) != nullptr
            && PartMesh->FindMorphTarget(FName(ComparisonPartOnlyMorph)) != nullptr);

        AMtoULiveLinkActor* Actor = EditorWorld->SpawnActor<AMtoULiveLinkActor>();
        UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(WorldPackage);
        State->BindingGuard.Reset(Binding);
        Binding->SkeletalMesh = Fixtures.FullDriver;
        Binding->PreviewStaticMesh = Fixtures.Preview;
        FMtoUCharacterPart& HeadPart = Binding->AdditionalParts.AddDefaulted_GetRef();
        HeadPart.PartId = FGuid::NewGuid();
        HeadPart.PartName = TEXT("Head");
        HeadPart.SkeletalMesh = PartMesh;
        HeadPart.bEnabled = true;
        Self->TestNotNull(TEXT("binding actor is placed in the real editor world"), Actor);
        if (!Actor)
        {
            State->bSetupFailed = true;
            return true;
        }
        State->Actor = Actor;
        State->PreviewInput = Fixtures.Preview;
        Actor->SetBinding(Binding);
        // v10 negotiation names one explicitly paired object; the runtime refuses an
        // init for an object the user has not paired.
        {
            FString PairError;
            Self->TestTrue(TEXT("the character target is paired"),
                MtoUPairLinkageTarget(*Actor, TEXT("character"), PairError));
            if (!PairError.IsEmpty())
            {
                Self->AddError(PairError);
            }
        }
        Actor->PostRegisterAllComponents();
        State->PartComponent = Actor->GetCharacterPartComponents().IsEmpty()
            ? nullptr
            : Actor->GetCharacterPartComponents()[0].Get();
        TArray<USkeletalMeshComponent*> DisplayMeshes;
        Actor->GetComponents(DisplayMeshes);
        USkeletalMeshComponent** DriverEntry = DisplayMeshes.FindByPredicate(
            [Actor](const USkeletalMeshComponent* Component)
            {
                return Component != Actor->GetSkeletalMeshComponent()
                    && !Component->IsA<UMtoUCharacterPartComponent>();
            });
        State->DriverDisplay = DriverEntry ? *DriverEntry : nullptr;
        Self->TestTrue(TEXT("the enabled part joins the character display"),
            State->PartComponent
            && State->PartComponent->GetSkeletalMeshAsset() == PartMesh
            && PartMesh->GetSkeleton() == FixtureSkeleton);

        // The fixture meshes build their render data asynchronously; a build
        // that completes after the Refresh would invalidate the Preview through
        // its own source-rebuild rule, so the test settles it first.
        FAssetCompilingManager::Get().FinishAllCompilation();
        const FMtoUPreviewReadiness Refresh = FMtoUPreviewPreparation::RefreshActor(*Actor);
        Self->TestTrue(TEXT("the comparison fixture reaches a Ready Generated Preview"),
            Refresh.IsUsable() && Refresh.GeneratedPreview
            && Refresh.GeneratedPreview->GetSkeleton() == FixtureSkeleton
            && Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Refresh.GeneratedPreview);
        Self->TestTrue(TEXT("the original Driver follower shows the same character"),
            State->DriverDisplay
            && State->DriverDisplay->GetSkeletalMeshAsset() == Fixtures.FullDriver);
        Self->TestTrue(TEXT("a Ready Generated Preview enables garment comparison"),
            Actor->CanCompareGarments());
        if (!Refresh.IsUsable() || !Actor->CanCompareGarments()
            || !State->DriverDisplay || !State->PartComponent)
        {
            State->bSetupFailed = true;
            return true;
        }
        Self->TestTrue(TEXT("the editor world drives this actor's component animation"),
            Actor->GetSkeletalMeshComponent()->IsRegistered()
            && Actor->GetSkeletalMeshComponent()->IsComponentTickEnabled()
            && Actor->GetSkeletalMeshComponent()->GetUpdateAnimationInEditor()
            && State->PartComponent->GetUpdateAnimationInEditor());
        State->PreviewMesh = Refresh.GeneratedPreview;
        State->ReadinessState = Refresh.State;
        State->Skeleton = &Refresh.GeneratedPreview->GetRefSkeleton();
        State->RootBoneId = State->Skeleton->GetBoneName(0);
        State->ActorTransform = Actor->GetActorTransform();

        FSocket* Reservation = SocketSubsystem->CreateSocket(
            NAME_Stream, TEXT("MtoUComparisonNaturalTick reservation"));
        Self->TestNotNull(TEXT("test port can be reserved"), Reservation);
        if (!Reservation)
        {
            State->bSetupFailed = true;
            return true;
        }
        TSharedRef<FInternetAddr> ReservationAddress = SocketSubsystem->CreateInternetAddr();
        bool bValidAddress = false;
        ReservationAddress->SetIp(TEXT("127.0.0.1"), bValidAddress);
        ReservationAddress->SetPort(0);
        Reservation->Bind(*ReservationAddress);
        Reservation->Listen(1);
        TSharedRef<FInternetAddr> ReservedAddress = SocketSubsystem->CreateInternetAddr();
        Reservation->GetAddress(*ReservedAddress);
        const uint16 Port = static_cast<uint16>(ReservedAddress->GetPort());
        Reservation->Close();
        SocketSubsystem->DestroySocket(Reservation);

        TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
        State->Source = Source;
        // The Binding actor ends a connection through the active source.
        State->PreviousActiveSource = MtoUSetActiveSource(Source);
        State->bActiveSourceSet = true;
        const FGuid SourceGuid = LiveLinkClient.AddSource(Source);
        Self->TestTrue(TEXT("Live Link source receives a guid"), SourceGuid.IsValid());
        Self->TestTrue(TEXT("source reaches listening state"), ComparisonPollUntil(
            [Source]() { return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED"))); }));

        FSocket* Client = ComparisonConnect(*SocketSubsystem, Port);
        Self->TestNotNull(TEXT("Maya Model client connects"), Client);
        if (!Client)
        {
            State->bSetupFailed = true;
            return true;
        }
        State->Client = Client;
        FString BonesJson;
        for (int32 Index = 0; Index < State->Skeleton->GetNum(); ++Index)
        {
            if (Index > 0)
            {
                BonesJson += TEXT(",");
            }
            BonesJson += FString::Printf(TEXT("[\"%s\",%d,%s]"),
                *State->Skeleton->GetBoneName(Index).ToString(),
                State->Skeleton->GetParentIndex(Index),
                *ComparisonTransformJson(State->Skeleton->GetRefBonePose()[Index]));
        }
        const FString Init = FString::Printf(
            TEXT("{\"type\":\"init\",\"revision\":12," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\",\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],\"workflow\":\"model\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[\"%s\",\"%s\",\"%s\"]}"),
            *BonesJson, ComparisonGarmentMorph, ComparisonDriverOnlyMorph,
            ComparisonPartOnlyMorph);
        const TArray<uint8> InitBytes = ComparisonPacket(Init);
        Self->TestTrue(TEXT("Model init is sent"),
            ComparisonSend(*Client, InitBytes.GetData(), InitBytes.Num()));
        TArray<uint8> Payload;
        Self->TestTrue(TEXT("Model negotiation reaches ready"),
            ComparisonReceive(*Client, Payload, [&Source]() { Source->Update(); }));
        const FString Reply = ComparisonFromUtf8(Payload);
        Self->TestTrue(TEXT("the Preview is still ready when the Model session negotiates"),
            Actor->GetPreviewReadiness().IsUsable());
        Self->TestTrue(FString::Printf(
                TEXT("the accepted Preview Morph set is the Generated, Driver, and part union (reply %s, status %s)"),
                *Reply.Left(512), *UEnum::GetValueAsString(Actor->GetConnectionState())),
            Reply.Contains(TEXT("\"type\":\"ready\""))
            && Reply.Contains(TEXT("\"target_morph_count\":5"))
            && Reply.Contains(TEXT("\"accepted_morph_count\":3")));
        Self->TestTrue(TEXT("Model readiness keeps the Generated display and the same Preview revision"),
            Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetPreviewReadiness().GeneratedPreview == State->PreviewMesh
            && Actor->GetPreviewReadiness().State == State->ReadinessState);
        State->Session = FMtoURefreshEndsSessionTestAccess::Session(*Source);
        Self->TestTrue(TEXT("the negotiated session is streaming"), State->Session != 0);
        Self->TestTrue(TEXT("the connected stream requests background updates"),
            MtoUGetTimeControlView().bConnected);
        return true;
    }));

    // Natural observation 1: the Generated display reaches the first pose.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, GeneratedPose]()
    {
        if (State->bSetupFailed || !State->Client || !State->Skeleton)
        {
            return true;
        }
        const TArray<uint8> Bytes = ComparisonPacket(ComparisonFrameJson(
            *State->Skeleton, GeneratedPose.Pose, GeneratedPose.GarmentFlare,
            GeneratedPose.FaceBlink, GeneratedPose.HeadSway));
        Self->TestTrue(TEXT("the first Model frame is sent"),
            ComparisonSend(*State->Client, Bytes.GetData(), Bytes.Num()));
        return true;
    }));
    ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand(
        [State, GeneratedPose]() -> bool
        {
            return State->bSetupFailed || ComparisonDisplayMatches(*State, GeneratedPose);
        },
        [Self, State, GeneratedPose]() -> bool
        {
            Self->AddError(FString::Printf(TEXT("Generated display did not reach the first pose: %s"),
                *ComparisonDisplayReport(*State, GeneratedPose)));
            return true;
        },
        5.0f));
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, GeneratedPose]()
    {
        if (!State->bSetupFailed)
        {
            AddComparisonObservation(*Self, *State, TEXT("Generated display, first pose"), GeneratedPose);
            CheckComparisonInvariants(*Self, *State, TEXT("Generated display, first pose"));
        }
        return true;
    }));

    // Details switch to the original garment. The switch itself is a control
    // action; the display it leaves behind is observed naturally below.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State]()
    {
        if (State->bSetupFailed || !State->Actor)
        {
            return true;
        }
        AMtoULiveLinkActor* Actor = State->Actor;
        FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(Actor);
        Self->TestTrue(TEXT("the Details control shows the original garment without replacing the Preview"),
            Actor->GetDisplayTarget() == EMtoUDisplayTarget::OriginalGarment
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == State->PreviewMesh
            && Actor->GetConnectionState() == EMtoUConnectionState::ConnectedPartialMorph);
        Self->TestTrue(TEXT("the Generated garment is hidden and the whole original character is displayed"),
            !Actor->GetSkeletalMeshComponent()->IsMaterialSectionShown(0, 0)
            && !Actor->GetSkeletalMeshComponent()->IsMaterialSectionShown(1, 0)
            && State->DriverDisplay
            && State->DriverDisplay->IsMaterialSectionShown(0, 0)
            && State->DriverDisplay->IsMaterialSectionShown(3, 0)
            && State->DriverDisplay->IsMaterialSectionShown(4, 0)
            && State->DriverDisplay->IsMaterialSectionShown(5, 0)
            && State->DriverDisplay->IsMaterialSectionShown(6, 0)
            && State->PartComponent
            && State->PartComponent->IsMaterialSectionShown(0, 0));
        Self->TestTrue(TEXT("the actor asks the editor viewport to tick while the original garment is displayed"),
            Actor->ShouldTickIfViewportsOnly());
        CheckComparisonInvariants(*Self, *State, TEXT("Details switch to the original garment"));
        return true;
    }));

    // Natural observation 2: the visible original garment and the part reach a
    // new pose and new Morph values through the editor loop alone.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, OriginalPose]()
    {
        if (State->bSetupFailed || !State->Client || !State->Skeleton)
        {
            return true;
        }
        const TArray<uint8> Bytes = ComparisonPacket(ComparisonFrameJson(
            *State->Skeleton, OriginalPose.Pose, OriginalPose.GarmentFlare,
            OriginalPose.FaceBlink, OriginalPose.HeadSway));
        Self->TestTrue(TEXT("the first original-garment Model frame is sent"),
            ComparisonSend(*State->Client, Bytes.GetData(), Bytes.Num()));
        return true;
    }));
    ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand(
        [State, OriginalPose]() -> bool
        {
            return State->bSetupFailed || ComparisonDisplayMatches(*State, OriginalPose);
        },
        [Self, State, OriginalPose]() -> bool
        {
            Self->AddError(FString::Printf(
                TEXT("original-garment display did not reach the first pose: %s"),
                *ComparisonDisplayReport(*State, OriginalPose)));
            return true;
        },
        5.0f));
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, OriginalPose]()
    {
        if (!State->bSetupFailed)
        {
            AddComparisonObservation(*Self, *State,
                TEXT("original garment, first pose"), OriginalPose);
            CheckComparisonInvariants(*Self, *State, TEXT("first original-garment pose"));
        }
        return true;
    }));

    // Natural observation 3: a second, distinct pose proves the comparison
    // keeps refreshing instead of holding the pose it was switched with.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, OriginalPoseAgain]()
    {
        if (State->bSetupFailed || !State->Client || !State->Skeleton)
        {
            return true;
        }
        const TArray<uint8> Bytes = ComparisonPacket(ComparisonFrameJson(
            *State->Skeleton, OriginalPoseAgain.Pose, OriginalPoseAgain.GarmentFlare,
            OriginalPoseAgain.FaceBlink, OriginalPoseAgain.HeadSway));
        Self->TestTrue(TEXT("the second original-garment Model frame is sent"),
            ComparisonSend(*State->Client, Bytes.GetData(), Bytes.Num()));
        return true;
    }));
    ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand(
        [State, OriginalPoseAgain]() -> bool
        {
            return State->bSetupFailed || ComparisonDisplayMatches(*State, OriginalPoseAgain);
        },
        [Self, State, OriginalPoseAgain]() -> bool
        {
            Self->AddError(FString::Printf(
                TEXT("original-garment display did not reach the second pose: %s"),
                *ComparisonDisplayReport(*State, OriginalPoseAgain)));
            return true;
        },
        5.0f));
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, OriginalPoseAgain]()
    {
        if (!State->bSetupFailed)
        {
            AddComparisonObservation(*Self, *State,
                TEXT("original garment, second pose"), OriginalPoseAgain);
            CheckComparisonInvariants(*Self, *State, TEXT("second original-garment pose"));
        }
        return true;
    }));

    // Details switch back: the Generated display returns with the same session
    // and Preview, and only the resolved original garment slots hide again.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State]()
    {
        if (State->bSetupFailed || !State->Actor)
        {
            return true;
        }
        AMtoULiveLinkActor* Actor = State->Actor;
        FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(Actor);
        Self->TestTrue(TEXT("the Details control restores the same Generated Preview"),
            Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == State->PreviewMesh
            && Actor->GetSkeletalMeshComponent()->IsMaterialSectionShown(0, 0)
            && Actor->GetSkeletalMeshComponent()->IsMaterialSectionShown(1, 0)
            && State->DriverDisplay
            && !State->DriverDisplay->IsMaterialSectionShown(3, 0)
            && !State->DriverDisplay->IsMaterialSectionShown(4, 0)
            && !State->DriverDisplay->IsMaterialSectionShown(5, 0)
            && State->DriverDisplay->IsMaterialSectionShown(0, 0)
            && State->PartComponent
            && State->PartComponent->GetSkeletalMeshAsset() != nullptr);
        CheckComparisonInvariants(*Self, *State, TEXT("Details switch back to the Generated Preview"));
        return true;
    }));

    // Natural observation 4: the restored Generated display reaches the last pose.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, RestoredPose]()
    {
        if (State->bSetupFailed || !State->Client || !State->Skeleton)
        {
            return true;
        }
        const TArray<uint8> Bytes = ComparisonPacket(ComparisonFrameJson(
            *State->Skeleton, RestoredPose.Pose, RestoredPose.GarmentFlare,
            RestoredPose.FaceBlink, RestoredPose.HeadSway));
        Self->TestTrue(TEXT("the restored Model frame is sent"),
            ComparisonSend(*State->Client, Bytes.GetData(), Bytes.Num()));
        return true;
    }));
    ADD_LATENT_AUTOMATION_COMMAND(FUntilCommand(
        [State, RestoredPose]() -> bool
        {
            return State->bSetupFailed || ComparisonDisplayMatches(*State, RestoredPose);
        },
        [Self, State, RestoredPose]() -> bool
        {
            Self->AddError(FString::Printf(
                TEXT("restored Generated display did not reach the last pose: %s"),
                *ComparisonDisplayReport(*State, RestoredPose)));
            return true;
        },
        5.0f));
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State, RestoredPose]()
    {
        if (State->bSetupFailed || !State->Actor)
        {
            return true;
        }
        USkeletalMeshComponent* Leader = State->Actor->GetSkeletalMeshComponent();
        float Unused = 0.0f;
        Self->TestFalse(TEXT("the Driver-only Morph is not a Generated Preview Morph"),
            ComparisonEvaluatedMorphWeight(Leader, ComparisonDriverOnlyMorph, Unused));
        Self->TestFalse(TEXT("the part-only Morph is not a Generated Preview Morph"),
            ComparisonEvaluatedMorphWeight(Leader, ComparisonPartOnlyMorph, Unused));
        Self->TestTrue(TEXT("the body and attachment material slots stay displayed on the original character"),
            State->DriverDisplay
            && State->DriverDisplay->IsMaterialSectionShown(0, 0)
            && State->DriverDisplay->IsMaterialSectionShown(1, 0)
            && State->DriverDisplay->IsMaterialSectionShown(2, 0)
            && State->DriverDisplay->IsMaterialSectionShown(6, 0));
        CheckComparisonInvariants(*Self, *State, TEXT("restored Generated pose"));
        AddComparisonObservation(*Self, *State, TEXT("restored Generated display"), RestoredPose);
        return true;
    }));

    // The input change that invalidates the Preview keeps its existing rule: no
    // comparison and no stale generated geometry survive it.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State]()
    {
        if (State->bSetupFailed || !State->Actor || !State->PreviewInput)
        {
            return true;
        }
        AMtoULiveLinkActor* Actor = State->Actor;
        FMtoULiveLinkActorDetails::HandleGarmentComparisonClicked(Actor);
        Self->TestTrue(TEXT("the original garment is displayed before the Preview input changes"),
            Actor->GetDisplayTarget() == EMtoUDisplayTarget::OriginalGarment);
        GEditor->GetEditorSubsystem<UImportSubsystem>()->BroadcastAssetReimport(State->PreviewInput);
        Self->TestTrue(TEXT("a changed Preview input invalidates comparison and clears both displays"),
            Actor->GetPreviewReadiness().State == EMtoUPreviewState::Dirty
            && !Actor->GetPreviewReadiness().IsUsable()
            && !Actor->CanCompareGarments()
            && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == nullptr
            && State->DriverDisplay && State->DriverDisplay->GetSkeletalMeshAsset() == nullptr
            && !Actor->ShouldTickIfViewportsOnly());
        return true;
    }));

    // Cleanup always runs: the actor, source, socket, and update demand
    // leave no trace in the real editor world.
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Self, State]()
    {
        if (State->bActiveSourceSet)
        {
            MtoUSetActiveSource(State->PreviousActiveSource);
            State->PreviousActiveSource.Reset();
            State->bActiveSourceSet = false;
        }
        if (State->Source.IsValid())
        {
            State->Source->StopListener();
            if (IModularFeatures::Get().IsModularFeatureAvailable(
                    ILiveLinkClient::ModularFeatureName))
            {
                IModularFeatures::Get().GetModularFeature<ILiveLinkClient>(
                    ILiveLinkClient::ModularFeatureName).RemoveSource(State->Source.ToSharedRef());
            }
        }
        Self->TestTrue(TEXT("shutdown releases background update demand"),
            !State->Source.IsValid() || !State->Source->GetTimeControlView().bConnected);
        State->Source.Reset();
        if (State->Actor && State->EditorWorld)
        {
            State->EditorWorld->DestroyActor(State->Actor);
        }
        State->Actor = nullptr;
        State->DriverDisplay = nullptr;
        State->PartComponent = nullptr;
        if (State->SocketSubsystem && State->Client)
        {
            FSocket* Client = State->Client;
            State->Client = nullptr;
            Client->Close();
            State->SocketSubsystem->DestroySocket(Client);
        }
        if (GEditor)
        {
            for (const TPair<FLevelEditorViewportClient*, bool>& Saved : State->SavedRealtime)
            {
                if (Saved.Key)
                {
                    Saved.Key->SetRealtime(Saved.Value);
                }
            }
        }
        int32 RemainingPlaced = 0;
        if (State->EditorWorld)
        {
            for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
            {
                if (!It->HasAnyFlags(RF_ClassDefaultObject) && IsValid(*It)
                    && It->GetWorld() == State->EditorWorld)
                {
                    ++RemainingPlaced;
                }
            }
        }
        Self->TestEqual(TEXT("cleanup leaves no binding actor in the editor world"),
            RemainingPlaced, 0);
        return true;
    }));
    return true;
#endif
}

// ---------------------------------------------------------------------------
// Protocol v10 linkage: the editor half of the boundary (writer takeover,
// camera/time evaluation).
// ---------------------------------------------------------------------------

#include "MtoULinkageEditor.h"

#include "Camera/CameraComponent.h"
#include "CineCameraActor.h"
#include "CineCameraComponent.h"
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "LevelSequence.h"
#include "LevelSequenceActor.h"
#include "LevelSequencePlayer.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "MovieSceneSection.h"
#include "MovieSceneTrack.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Tracks/MovieSceneCameraCutTrack.h"

namespace
{
/** One disposable editor world, created and destroyed inside one test. */
UWorld* CreateLinkageWorld(const TCHAR* Name)
{
    UPackage* WorldPackage = CreatePackage(*FString::Printf(TEXT("/Temp/MtoULinkage/%s"), Name));
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false,
        FName(Name), WorldPackage, true);
    if (World)
    {
        World->InitializeActorsForPlay(FURL());
    }
    return World;
}

/** A plain actor anchor with a root component, the way the product hangs its target. */
AActor* SpawnLinkageAnchor(UWorld& World, const TCHAR* Label)
{
    FActorSpawnParameters Params;
    Params.ObjectFlags |= RF_Transient;
    Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
    AActor* Anchor = World.SpawnActor<AActor>(FVector::ZeroVector, FRotator::ZeroRotator, Params);
    if (!Anchor)
    {
        return nullptr;
    }
    USceneComponent* Root = NewObject<USceneComponent>(Anchor, TEXT("AnchorRoot"));
    Anchor->SetRootComponent(Root);
    Root->RegisterComponent();
    Anchor->SetActorLabel(Label);
    return Anchor;
}

USkeletalMeshComponent* AttachTargetMesh(AActor* Anchor, USkeletalMesh& Mesh,
    FName SocketName = NAME_None)
{
    USkeletalMeshComponent* Component =
        NewObject<USkeletalMeshComponent>(Anchor, TEXT("SkeletalMeshComponent"));
    Component->SetupAttachment(Anchor->GetRootComponent(), SocketName);
    Component->SetSkeletalMeshAsset(&Mesh);
    Component->RegisterComponent();
    return Component;
}

UMovieScene3DTransformTrack* AddTransformTrack(UMovieScene& MovieScene, const FGuid& Binding,
    int32 StartTick, int32 EndTick)
{
    UMovieScene3DTransformTrack* Track = MovieScene.AddTrack<UMovieScene3DTransformTrack>(Binding);
    if (!Track)
    {
        return nullptr;
    }
    UMovieSceneSection* Section = Track->CreateNewSection();
    if (!Section)
    {
        return nullptr;
    }
    Section->SetRange(TRange<FFrameNumber>(
        TRangeBound<FFrameNumber>::Inclusive(FFrameNumber(StartTick)),
        TRangeBound<FFrameNumber>::Inclusive(FFrameNumber(EndTick))));
    Track->AddSection(*Section);
    return Track;
}

FGuid PossessAndBind(UMovieScene& MovieScene, ULevelSequence& Sequence, UWorld& World,
    UObject& Object, const TCHAR* Name)
{
    const FGuid Binding = MovieScene.AddPossessable(FString(Name), Object.GetClass());
    Sequence.BindPossessableObject(Binding, Object, &World);
    return Binding;
}

UMovieSceneCameraCutTrack* EnsureCameraCutTrack(UMovieScene& MovieScene)
{
    UMovieSceneTrack* Track = MovieScene.GetCameraCutTrack();
    if (!Track)
    {
        Track = MovieScene.AddCameraCutTrack(UMovieSceneCameraCutTrack::StaticClass());
    }
    return Cast<UMovieSceneCameraCutTrack>(Track);
}

void AddCameraCut(ULevelSequence& Sequence, const FGuid& CameraBinding,
    int32 StartTick, int32 EndTick)
{
    UMovieScene* MovieScene = Sequence.GetMovieScene();
    UMovieSceneCameraCutTrack* Track = EnsureCameraCutTrack(*MovieScene);
    if (!Track)
    {
        return;
    }
    UMovieSceneCameraCutSection* Section =
        Cast<UMovieSceneCameraCutSection>(Track->CreateNewSection());
    if (!Section)
    {
        return;
    }
    Section->SetRange(TRange<FFrameNumber>(
        TRangeBound<FFrameNumber>::Inclusive(FFrameNumber(StartTick)),
        TRangeBound<FFrameNumber>::Exclusive(FFrameNumber(EndTick))));
    Section->SetCameraGuid(CameraBinding);
    Track->AddSection(*Section);
}

ACineCameraActor* SpawnCineCamera(UWorld& World, const FVector& Location,
    const FRotator& Rotation, float FocalLengthMm, float Aperture)
{
    FActorSpawnParameters Params;
    Params.ObjectFlags |= RF_Transient;
    Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
    ACineCameraActor* Camera = World.SpawnActor<ACineCameraActor>(Location, Rotation, Params);
    if (!Camera)
    {
        return nullptr;
    }
    UCineCameraComponent* Component = Camera->GetCineCameraComponent();
    Component->SetCurrentFocalLength(FocalLengthMm);
    Component->SetCurrentAperture(Aperture);
    Component->FocusSettings.FocusMethod = ECameraFocusMethod::Manual;
    Component->FocusSettings.ManualFocusDistance = 400.0f;
    return Camera;
}

ULevelSequence* MakeLinkageSequence(int32 StartTick, int32 EndTick)
{
    ULevelSequence* Sequence =
        NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient);
    Sequence->Initialize();
    UMovieScene* MovieScene = Sequence->GetMovieScene();
    MovieScene->SetDisplayRate(FFrameRate(30, 1));
    MovieScene->SetTickResolutionDirectly(FFrameRate(30000, 1));
    MovieScene->SetPlaybackRange(TRange<FFrameNumber>(
        TRangeBound<FFrameNumber>::Inclusive(FFrameNumber(StartTick)),
        TRangeBound<FFrameNumber>::Inclusive(FFrameNumber(EndTick))));
    return Sequence;
}

ULevelSequencePlayer* StartLinkagePlayer(UWorld& World, ULevelSequence& Sequence,
    double DisplayFrame)
{
    FMovieSceneSequencePlaybackSettings Settings;
    Settings.bAutoPlay = false;
    Settings.bDisableCameraCuts = false;
    Settings.bPauseAtEnd = true;
    ALevelSequenceActor* SpawnedActor = nullptr;
    ULevelSequencePlayer* Player = ULevelSequencePlayer::CreateLevelSequencePlayer(
        &World, &Sequence, Settings, SpawnedActor);
    if (!Player)
    {
        return nullptr;
    }
    if (SpawnedActor)
    {
        SpawnedActor->SetFlags(RF_Transient);
    }
    Player->SetPlaybackPosition(FMovieSceneSequencePlaybackParams(
        FFrameTime::FromDecimal(DisplayFrame), EUpdatePositionMethod::Jump));
    return Player;
}
}

// The writer inventory, the takeover and the restore of one fixture sequence.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoULinkageWriterTakeoverTest,
    "MtoULiveLinkEditor.LinkageWriterTakeover",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageWriterTakeoverTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UWorld* World = CreateLinkageWorld(TEXT("LinkageTakeover"));
    if (!TestNotNull(TEXT("editor world"), World))
    {
        return false;
    }
    USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    if (!TestNotNull(TEXT("fixture SkeletalCube"), Mesh))
    {
        return false;
    }

    AActor* Anchor = SpawnLinkageAnchor(*World, TEXT("Character"));
    USkeletalMeshComponent* TargetMesh = AttachTargetMesh(Anchor, *Mesh);
    if (!TestTrue(TEXT("target mesh attached"), TargetMesh != nullptr))
    {
        return false;
    }
    // A writer outside the target: the takeover must never mute it.
    ACineCameraActor* Camera = SpawnCineCamera(*World,
        FVector(100.0, 0.0, 200.0), FRotator::ZeroRotator, 35.0f, 2.8f);
    if (!TestNotNull(TEXT("camera actor"), Camera))
    {
        return false;
    }

    ULevelSequence* Sequence = MakeLinkageSequence(0, 100 * 30000 / 30);
    UMovieScene* MovieScene = Sequence->GetMovieScene();
    const FGuid AnchorBinding = PossessAndBind(*MovieScene, *Sequence, *World,
        *Anchor, TEXT("CharacterActor"));
    const FGuid MeshBinding = PossessAndBind(*MovieScene, *Sequence, *World,
        *TargetMesh, TEXT("CharacterMesh"));
    const FGuid CameraBinding = PossessAndBind(*MovieScene, *Sequence, *World,
        *Camera, TEXT("SequenceCamera"));
    UMovieScene3DTransformTrack* AnchorTrack =
        AddTransformTrack(*MovieScene, AnchorBinding, 0, 100 * 30000 / 30);
    UMovieScene3DTransformTrack* MeshTrack =
        AddTransformTrack(*MovieScene, MeshBinding, 0, 100 * 30000 / 30);
    UMovieScene3DTransformTrack* CameraTrack =
        AddTransformTrack(*MovieScene, CameraBinding, 0, 100 * 30000 / 30);
    if (!TestTrue(TEXT("fixture tracks built"), AnchorTrack && MeshTrack && CameraTrack))
    {
        return false;
    }

    FMtoULinkageEditor::FEvaluationSource Source;
    Source.Sequence = Sequence;
    Source.World = World;
    Source.Player = StartLinkagePlayer(*World, *Sequence, 10.0);
    if (!TestNotNull(TEXT("fixture player"), Source.Player))
    {
        return false;
    }

    FString InventoryError;
    const TArray<FMtoULinkageEditor::FWriterRecord> Writers =
        FMtoULinkageEditor::CollectTargetWriters(
            Source, { TargetMesh }, Anchor, InventoryError);
    TestTrue(TEXT("the inventory refuses nothing"), InventoryError.IsEmpty());
    TestEqual(TEXT("the inventory holds the two target writers"), Writers.Num(), 2);
    bool bHasAnchorWriter = false;
    bool bHasMeshWriter = false;
    for (const FMtoULinkageEditor::FWriterRecord& Writer : Writers)
    {
        TestEqual(TEXT("a transform writer kind"), Writer.Kind, FString(TEXT("transform")));
        if (Writer.Track == AnchorTrack)
        {
            bHasAnchorWriter = true;
        }
        if (Writer.Track == MeshTrack)
        {
            bHasMeshWriter = true;
        }
        if (Writer.Track == CameraTrack)
        {
            AddError(TEXT("a writer of the camera was collected as a target writer"));
        }
    }
    TestTrue(TEXT("the anchor drive is a target writer"), bHasAnchorWriter);
    TestTrue(TEXT("the mesh writer is a target writer"), bHasMeshWriter);

    FString TakeOverError;
    FString TakeOverCode;
    const bool bTakenOver = FMtoULinkageEditor::TakeOverTarget(
        Source, { TargetMesh }, Anchor, TakeOverError, TakeOverCode);
    if (!TestTrue(TEXT("the takeover succeeds"), bTakenOver))
    {
        AddError(TakeOverError);
        return false;
    }
    TestTrue(TEXT("the anchor drive is editor-locally muted"),
        AnchorTrack->IsLocalEvalDisabled());
    TestTrue(TEXT("the mesh writer is editor-locally muted"), MeshTrack->IsLocalEvalDisabled());
    TestFalse(TEXT("the camera writer keeps driving"), CameraTrack->IsLocalEvalDisabled());

    FString RestoreError;
    FString RestoreCode;
    const bool bRestored = FMtoULinkageEditor::RestoreTarget(RestoreError, RestoreCode);
    if (!TestTrue(TEXT("the restore succeeds"), bRestored))
    {
        AddError(RestoreError);
    }
    TestFalse(TEXT("the anchor drive is unmuted again"), AnchorTrack->IsLocalEvalDisabled());
    TestFalse(TEXT("the mesh writer is unmuted again"), MeshTrack->IsLocalEvalDisabled());
    const bool bSecondRestore =
        FMtoULinkageEditor::RestoreTarget(RestoreError, RestoreCode);
    TestTrue(TEXT("a second restore is idempotent"), bSecondRestore);

    // A repeated takeover records the prior state once, so the restore returns
    // the sequence to exactly the state it had before the first takeover.
    const bool bTakeOverAgain = FMtoULinkageEditor::TakeOverTarget(
        Source, { TargetMesh }, Anchor, TakeOverError, TakeOverCode);
    TestTrue(TEXT("a repeated takeover succeeds"), bTakeOverAgain);
    TestTrue(TEXT("the repeated takeover keeps the writer muted"),
        MeshTrack->IsLocalEvalDisabled());
    FMtoULinkageEditor::RestoreTarget(RestoreError, RestoreCode);
    TestFalse(TEXT("the writer returns after the repeated takeover"),
        MeshTrack->IsLocalEvalDisabled());

    FMtoULinkageEditor::SetObservedLinkageActor(nullptr);
    return true;
}

// The two refusals of the writer boundary.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoULinkageWriterRefusalTest,
    "MtoULiveLinkEditor.LinkageWriterRefusal",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageWriterRefusalTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    if (!TestNotNull(TEXT("fixture SkeletalCube"), Mesh))
    {
        return false;
    }

    // A writer that drives the target and another object of the same anchor.
    {
        UWorld* World = CreateLinkageWorld(TEXT("LinkageShared"));
        if (!TestNotNull(TEXT("editor world"), World))
        {
            return false;
        }
        AActor* Anchor = SpawnLinkageAnchor(*World, TEXT("SharedAnchor"));
        USkeletalMeshComponent* TargetMesh = AttachTargetMesh(Anchor, *Mesh);
        USceneComponent* Prop = NewObject<USceneComponent>(Anchor, TEXT("PropRoot"));
        Prop->SetupAttachment(Anchor->GetRootComponent());
        Prop->RegisterComponent();

        ULevelSequence* Sequence = MakeLinkageSequence(0, 100 * 30000 / 30);
        UMovieScene* MovieScene = Sequence->GetMovieScene();
        const FGuid RootBinding = PossessAndBind(*MovieScene, *Sequence, *World,
            *Anchor->GetRootComponent(), TEXT("SharedRoot"));
        UMovieScene3DTransformTrack* RootTrack =
            AddTransformTrack(*MovieScene, RootBinding, 0, 100 * 30000 / 30);
        if (!TestTrue(TEXT("shared fixture track built"), RootTrack != nullptr))
        {
            return false;
        }

        FMtoULinkageEditor::FEvaluationSource Source;
        Source.Sequence = Sequence;
        Source.World = World;
        Source.Player = StartLinkagePlayer(*World, *Sequence, 10.0);
        FString Error;
        FString Code;
        const bool bTakenOver = FMtoULinkageEditor::TakeOverTarget(
            Source, { TargetMesh }, Anchor, Error, Code);
        TestFalse(TEXT("a shared writer refuses the takeover"), bTakenOver);
        TestEqual(TEXT("the refusal names SHARED_WRITER"), Code, FString(TEXT("SHARED_WRITER")));
        TestFalse(TEXT("nothing was muted"), RootTrack->IsLocalEvalDisabled());
    }

    // A target that hangs from a moving socket.
    {
        UWorld* World = CreateLinkageWorld(TEXT("LinkageSocket"));
        if (!TestNotNull(TEXT("editor world"), World))
        {
            return false;
        }
        AActor* Anchor = SpawnLinkageAnchor(*World, TEXT("SocketAnchor"));
        USkeletalMeshComponent* TargetMesh =
            AttachTargetMesh(Anchor, *Mesh, FName(TEXT("attach_socket")));
        if (!TestTrue(TEXT("socket target attached"), TargetMesh != nullptr))
        {
            return false;
        }

        ULevelSequence* Sequence = MakeLinkageSequence(0, 100 * 30000 / 30);
        UMovieScene* MovieScene = Sequence->GetMovieScene();
        const FGuid MeshBinding = PossessAndBind(*MovieScene, *Sequence, *World,
            *TargetMesh, TEXT("SocketMesh"));
        UMovieScene3DTransformTrack* MeshTrack =
            AddTransformTrack(*MovieScene, MeshBinding, 0, 100 * 30000 / 30);
        if (!TestTrue(TEXT("socket fixture track built"), MeshTrack != nullptr))
        {
            return false;
        }

        FMtoULinkageEditor::FEvaluationSource Source;
        Source.Sequence = Sequence;
        Source.World = World;
        Source.Player = StartLinkagePlayer(*World, *Sequence, 10.0);
        FString Error;
        FString Code;
        const bool bTakenOver = FMtoULinkageEditor::TakeOverTarget(
            Source, { TargetMesh }, Anchor, Error, Code);
        TestFalse(TEXT("a socket target refuses the takeover"), bTakenOver);
        TestEqual(TEXT("the refusal names MOVING_SOCKET"), Code, FString(TEXT("MOVING_SOCKET")));
        TestFalse(TEXT("nothing was muted"), MeshTrack->IsLocalEvalDisabled());
    }
    return true;
}

// A sequence binding that drives the Binding Actor itself, as in a production
// shot whose character binding possesses the actor: every display it owns,
// the Model follower included, belongs to the paired character.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoULinkageBindingActorTakeoverTest,
    "MtoULiveLinkEditor.LinkageBindingActorTakeover",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageBindingActorTakeoverTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UWorld* World = CreateLinkageWorld(TEXT("LinkageBindingActor"));
    USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(
        nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    if (!TestNotNull(TEXT("editor world"), World) || !TestNotNull(TEXT("fixture SkeletalCube"), Mesh))
    {
        return false;
    }
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
    Binding->SkeletalMesh = Mesh;
    FActorSpawnParameters Params;
    Params.ObjectFlags |= RF_Transient;
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>(
        FVector(60.0, 40.0, 0.0), FRotator(-4.0, 37.0, 3.0), Params);
    if (!TestNotNull(TEXT("Binding Actor"), Actor))
    {
        return false;
    }
    Actor->SetBinding(Binding);
    TestNotNull(TEXT("the Binding Actor owns a Model follower"), Actor->GetModelFollowerComponent());

    ULevelSequence* Sequence = MakeLinkageSequence(0, 100 * 30000 / 30);
    UMovieScene* MovieScene = Sequence->GetMovieScene();
    const FGuid ActorBinding = PossessAndBind(*MovieScene, *Sequence, *World,
        *Actor, TEXT("CharacterBinding"));
    UMovieScene3DTransformTrack* ActorTrack =
        AddTransformTrack(*MovieScene, ActorBinding, 0, 100 * 30000 / 30);
    if (!TestNotNull(TEXT("fixture track built"), ActorTrack))
    {
        return false;
    }
    FMtoULinkageEditor::FEvaluationSource Source;
    Source.Sequence = Sequence;
    Source.World = World;
    Source.Player = StartLinkagePlayer(*World, *Sequence, 10.0);

    const TArray<UObject*> Targets = FMtoULinkageEditor::ResolveTargetComponents(Actor);
    TestTrue(TEXT("the paired target includes the Model follower"),
        Targets.Contains(Actor->GetModelFollowerComponent()));
    FString InventoryError;
    const TArray<FMtoULinkageEditor::FWriterRecord> Writers =
        FMtoULinkageEditor::CollectTargetWriters(Source, Targets, Actor, InventoryError);
    TestTrue(TEXT("the character's own binding is not a shared writer"), InventoryError.IsEmpty());
    TestEqual(TEXT("the inventory holds the binding's writer"), Writers.Num(), 1);

    FString Error;
    FString Code;
    const bool bTakenOver = FMtoULinkageEditor::TakeOverTarget(Source, Targets, Actor, Error, Code);
    if (!TestTrue(TEXT("the takeover of the Binding Actor's binding succeeds"), bTakenOver))
    {
        AddError(Error + TEXT(" ") + Code);
        return false;
    }
    TestTrue(TEXT("the binding's writer is muted"), ActorTrack->IsLocalEvalDisabled());
    TestTrue(TEXT("the restore succeeds"), FMtoULinkageEditor::RestoreTarget(Error, Code));
    TestFalse(TEXT("the binding's writer drives again"), ActorTrack->IsLocalEvalDisabled());
    return true;
}

// The camera/time target of one fixture sequence, across a cut.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoULinkageCameraTimeTest,
    "MtoULiveLinkEditor.LinkageCameraTime",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkageCameraTimeTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    UWorld* World = CreateLinkageWorld(TEXT("LinkageCameraTime"));
    if (!TestNotNull(TEXT("editor world"), World))
    {
        return false;
    }
    ACineCameraActor* CameraA = SpawnCineCamera(*World,
        FVector(0.0, 0.0, 100.0), FRotator::ZeroRotator, 50.0f, 2.0f);
    ACineCameraActor* CameraB = SpawnCineCamera(*World,
        FVector(300.0, 200.0, 150.0), FRotator(0.0, -10.0, 20.0), 85.0f, 4.0f);
    if (!TestTrue(TEXT("fixture cameras"), CameraA && CameraB))
    {
        return false;
    }
    // The panel and the target name the camera by its actor label.
    CameraA->SetActorLabel(TEXT("CamA"));
    CameraB->SetActorLabel(TEXT("CamB"));
    CameraA->GetCineCameraComponent()->Filmback.SensorWidth = 36.0f;
    CameraA->GetCineCameraComponent()->Filmback.SensorHeight = 24.0f;

    const int32 StartTick = 0;
    // Display rate 30 with tick resolution 30000 is 1000 ticks per display frame,
    // so the two cuts cover display frames 0-50 and 50-100.
    const int32 EndTick = 100 * 1000;
    ULevelSequence* Sequence = MakeLinkageSequence(StartTick, EndTick);
    UMovieScene* MovieScene = Sequence->GetMovieScene();
    const FGuid BindingA = PossessAndBind(*MovieScene, *Sequence, *World, *CameraA, TEXT("CamA"));
    const FGuid BindingB = PossessAndBind(*MovieScene, *Sequence, *World, *CameraB, TEXT("CamB"));
    AddCameraCut(*Sequence, BindingA, StartTick, 50 * 1000);
    AddCameraCut(*Sequence, BindingB, 50 * 1000, EndTick);

    ULevelSequencePlayer* Player = StartLinkagePlayer(*World, *Sequence, 10.0);
    if (!TestNotNull(TEXT("fixture player"), Player))
    {
        return false;
    }
    FMtoULinkageEditor::FEvaluationSource Source;
    Source.Sequence = Sequence;
    Source.World = World;
    Source.Player = Player;

    FMtoUCameraTimeTarget Target;
    FString Error;
    if (!TestTrue(TEXT("the target evaluates inside the first cut"),
            FMtoULinkageEditor::EvaluateCameraTime(Source, Target, Error)))
    {
        AddError(Error);
        return false;
    }
    TestNearlyEqual(TEXT("the display frame is the sampled one"), Target.DisplayFrame, 10.0, 1e-4);
    TestNearlyEqual(TEXT("seconds start at the range start"), Target.Seconds, 10.0 / 30.0, 1e-4);
    TestEqual(TEXT("the playback range start"), Target.PlaybackRangeStart, 0);
    // The range lives in ticks; the target reports it in display frames.
    TestEqual(TEXT("the playback range end"), Target.PlaybackRangeEnd, 100);
    TestEqual(TEXT("the display rate numerator"), Target.DisplayRateNumerator, 30);
    TestEqual(TEXT("the display rate denominator"), Target.DisplayRateDenominator, 1);
    TestEqual(TEXT("the tick resolution numerator"), Target.TickNumerator, 30000);
    TestEqual(TEXT("the tick resolution denominator"), Target.TickDenominator, 1);
    TestEqual(TEXT("the cut stage is the root sequence"), Target.CutStage, FString(TEXT("root")));
    TestEqual(TEXT("the cut names the evaluated camera"), Target.CutName, FString(TEXT("CamA")));
    if (TestTrue(TEXT("the camera payload exists"), Target.Camera.IsValid()))
    {
        double FocalLength = 0.0;
        TestTrue(TEXT("the camera payload carries the focal length"),
            Target.Camera->TryGetNumberField(TEXT("focal_length_mm"), FocalLength));
        TestNearlyEqual(TEXT("the first camera focal length"), FocalLength, 50.0, 1e-3);
        double SensorWidth = 0.0;
        TestTrue(TEXT("the camera payload carries the filmback"),
            Target.Camera->TryGetNumberField(TEXT("sensor_width_mm"), SensorWidth));
        TestNearlyEqual(TEXT("the first camera sensor width"), SensorWidth, 36.0, 1e-3);
        double NearClip = 0.0;
        TestTrue(TEXT("the camera payload carries the near clip"),
            Target.Camera->TryGetNumberField(TEXT("near_clip_cm"), NearClip));
        TestTrue(TEXT("the near clip is positive"), NearClip > 0.0);
        double FocusDistance = 0.0;
        TestTrue(TEXT("the camera payload carries the focus distance"),
            Target.Camera->TryGetNumberField(TEXT("focus_distance_cm"), FocusDistance));
        TestNearlyEqual(TEXT("the first camera focus distance"), FocusDistance, 400.0, 1e-3);
    }
    if (TestTrue(TEXT("the gate payload exists"), Target.Gate.IsValid()))
    {
        const TSharedPtr<FJsonObject>* Output = nullptr;
        TestTrue(TEXT("the gate carries the output resolution"),
            Target.Gate->TryGetObjectField(TEXT("output_resolution"), Output));
        if (Output && Output->IsValid())
        {
            double Width = 0.0;
            double Height = 0.0;
            TestTrue(TEXT("the gate output resolution is positive"),
                (*Output)->TryGetNumberField(TEXT("x"), Width)
                && (*Output)->TryGetNumberField(TEXT("y"), Height)
                && Width > 0.0 && Height > 0.0);
        }
        double GateWidth = 0.0;
        TestTrue(TEXT("the gate carries the flat width spelling"),
            Target.Gate->TryGetNumberField(TEXT("width"), GateWidth));
        TestTrue(TEXT("the flat gate width is positive"), GateWidth > 0.0);
        double PixelAspect = 0.0;
        TestTrue(TEXT("the gate declares its pixel aspect"),
            Target.Gate->TryGetNumberField(TEXT("pixel_aspect_ratio"), PixelAspect));
        TestNearlyEqual(TEXT("Unreal pixels are square"), PixelAspect, 1.0, 1e-9);
    }

    const FString FirstIdentity = Target.EvalId;
    const int32 FirstSerial = Target.EvalSerial;
    FMtoUCameraTimeTarget Heartbeat;
    if (!TestTrue(TEXT("the target repeats at the same time"),
            FMtoULinkageEditor::EvaluateCameraTime(Source, Heartbeat, Error)))
    {
        AddError(Error);
        return false;
    }
    TestEqual(TEXT("an unchanged target keeps its identity"),
        Heartbeat.EvalId, FirstIdentity);
    TestEqual(TEXT("an unchanged target keeps its serial"), Heartbeat.EvalSerial, FirstSerial);

    // A cut changes the evaluated camera, so the identity moves with it.
    Player->SetPlaybackPosition(FMovieSceneSequencePlaybackParams(
        FFrameTime::FromDecimal(60.0), EUpdatePositionMethod::Jump));
    FMtoUCameraTimeTarget Second;
    if (!TestTrue(TEXT("the target evaluates inside the second cut"),
            FMtoULinkageEditor::EvaluateCameraTime(Source, Second, Error)))
    {
        AddError(Error);
        return false;
    }
    TestNotEqual(TEXT("a cut is a new evaluation identity"), Second.EvalId, FirstIdentity);
    TestTrue(TEXT("the identity change raises the serial"), Second.EvalSerial > FirstSerial);
    TestEqual(TEXT("the second cut names the second camera"),
        Second.CutName, FString(TEXT("CamB")));
    TestNearlyEqual(TEXT("the display frame follows the playhead"),
        Second.DisplayFrame, 60.0, 1e-4);
    double SecondFocal = 0.0;
    if (TestTrue(TEXT("the second camera payload exists"), Second.Camera.IsValid())
        && Second.Camera->TryGetNumberField(TEXT("focal_length_mm"), SecondFocal))
    {
        TestNearlyEqual(TEXT("the second camera focal length"), SecondFocal, 85.0, 1e-3);
    }

    // ---- the editor names discrete events itself -------------------------
    const auto Evaluate = [&](const TCHAR* What, FMtoUCameraTimeTarget& Out)
    {
        const bool bEvaluated = FMtoULinkageEditor::EvaluateCameraTime(Source, Out, Error);
        TestTrue(What, bEvaluated);
        return bEvaluated;
    };
    TestTrue(TEXT("a jump while paused is a discrete event"), Second.bDiscontinuous);
    FMtoUCameraTimeTarget PausedHeartbeat;
    if (Evaluate(TEXT("a paused heartbeat evaluates"), PausedHeartbeat))
    {
        TestFalse(TEXT("a paused heartbeat is not an event"), PausedHeartbeat.bDiscontinuous);
    }
    Player->Play();
    FMtoUCameraTimeTarget PlayStart;
    if (Evaluate(TEXT("playback start evaluates"), PlayStart))
    {
        TestFalse(TEXT("starting playback where it paused is continuous"),
            PlayStart.bDiscontinuous);
    }
    // A step the elapsed playback time cannot explain is a jump, also within
    // one shot.
    Player->SetPlaybackPosition(FMovieSceneSequencePlaybackParams(
        FFrameTime::FromDecimal(70.0), EUpdatePositionMethod::Jump));
    FMtoUCameraTimeTarget PlayingJump;
    if (Evaluate(TEXT("a jump during playback evaluates"), PlayingJump))
    {
        TestTrue(TEXT("a jump during playback is a discrete event"),
            PlayingJump.bDiscontinuous);
    }
    // An edit of the evaluated camera during playback is one too, even
    // though the time did not move.
    if (!Player->IsPlaying())
    {
        Player->Play();
        FMtoUCameraTimeTarget Resumed;
        Evaluate(TEXT("playback resumes"), Resumed);
    }
    UCineCameraComponent* EditedCamera = CameraB->GetCineCameraComponent();
    EditedCamera->CurrentFocalLength = 70.0f;
    EditedCamera->PostEditChange();
    FMtoUCameraTimeTarget Edited;
    if (Evaluate(TEXT("a camera edit evaluates"), Edited))
    {
        TestTrue(TEXT("a camera edit during playback is a discrete event"),
            Edited.bDiscontinuous);
    }
    // A pause cancels the work in flight even without a new time.
    Player->Pause();
    FMtoUCameraTimeTarget Paused;
    if (Evaluate(TEXT("the pause evaluates"), Paused))
    {
        TestTrue(TEXT("a pause is a discrete event"), Paused.bDiscontinuous);
        // The pause stops on the time already in flight, yet it names new
        // work, so the runtime cannot take it for a heartbeat of that target.
        TestNearlyEqual(TEXT("the pause keeps the time"),
            Paused.DisplayFrame, Edited.DisplayFrame, 1e-4);
        TestNotEqual(TEXT("a pause on the target in flight is a new evaluation identity"),
            Paused.EvalId, Edited.EvalId);
        FMtoUCameraTimeTarget PausedAgain;
        if (Evaluate(TEXT("a heartbeat after the pause evaluates"), PausedAgain))
        {
            TestEqual(TEXT("a heartbeat after the pause keeps its identity"),
                PausedAgain.EvalId, Paused.EvalId);
            TestFalse(TEXT("a heartbeat after the pause is not an event"),
                PausedAgain.bDiscontinuous);
        }
        // The camera travels relative to the paired actor's placement: with a
        // rotated, offset anchor Maya receives the anchor-local camera.
        FMtoUCameraTimeTarget WorldSpace;
        FMtoULinkageEditor::FEvaluationSource Anchored = Source;
        Anchored.Anchor = FTransform(FRotator(-4.0, 37.0, 3.0), FVector(60.0, 40.0, 0.0));
        FMtoUCameraTimeTarget Local;
        if (Evaluate(TEXT("the world-space camera evaluates"), WorldSpace)
            && TestTrue(TEXT("the anchored camera evaluates"),
                FMtoULinkageEditor::EvaluateCameraTime(Anchored, Local, Error)))
        {
            const auto Vec = [](const TSharedPtr<FJsonObject>& Camera, const TCHAR* Field)
            {
                const TSharedPtr<FJsonObject> V = Camera->GetObjectField(Field);
                return FVector(V->GetNumberField(TEXT("x")), V->GetNumberField(TEXT("y")),
                    V->GetNumberField(TEXT("z")));
            };
            const FTransform& A = Anchored.Anchor;
            TestTrue(TEXT("the camera location is anchor-local"),
                Vec(Local.Camera, TEXT("location")).Equals(
                    A.InverseTransformPosition(Vec(WorldSpace.Camera, TEXT("location"))), 1.e-3));
            TestTrue(TEXT("the camera forward is anchor-local"),
                Vec(Local.Camera, TEXT("forward")).Equals(
                    A.InverseTransformVectorNoScale(Vec(WorldSpace.Camera, TEXT("forward"))), 1.e-5));
            TestTrue(TEXT("the camera up is anchor-local"),
                Vec(Local.Camera, TEXT("up")).Equals(
                    A.InverseTransformVectorNoScale(Vec(WorldSpace.Camera, TEXT("up"))), 1.e-5));
        }
    }
    Player->Stop();
    return true;
}


/** Private owner observations shared by Automation and the ordinary-host snapshot. */
class FMtoUBackgroundUpdatesTestAccess
{
public:
    static void BeginFrame() { FMtoUBackgroundUpdates::Get().BeginFrame(); }
    static int32 RegistrationCount()
    {
        const FMtoUBackgroundUpdates& Owner = FMtoUBackgroundUpdates::Get();
        const UEditorEngine* Editor = Owner.RegisteringEditor.Get();
        int32 Count = 0;
        if (Editor)
        {
            for (const UEditorEngine::FShouldDisableCPUThrottling& Delegate : Editor->ShouldDisableCPUThrottlingDelegates)
            {
                if (Delegate.GetHandle() == Owner.CPUHandle)
                {
                    ++Count;
                }
            }
        }
        return Count;
    }
    static bool CPUCallback()
    {
        const FMtoUBackgroundUpdates& Owner = FMtoUBackgroundUpdates::Get();
        if (const UEditorEngine* Editor = Owner.RegisteringEditor.Get())
        {
            for (const UEditorEngine::FShouldDisableCPUThrottling& Delegate : Editor->ShouldDisableCPUThrottlingDelegates)
            {
                if (Delegate.GetHandle() == Owner.CPUHandle)
                {
                    return Delegate.Execute();
                }
            }
        }
        return false;
    }
    static bool HasListeners()
    {
        const FMtoUBackgroundUpdates& Owner = FMtoUBackgroundUpdates::Get();
        return Owner.FrameHandle.IsValid() && Owner.PreExitHandle.IsValid();
    }
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUBackgroundUpdatesTest,
    "MtoULiveLink.Editor.BackgroundUpdates",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUBackgroundUpdatesTest::RunTest(const FString& Parameters)
{
    if (!GEditor)
    {
        AddError(TEXT("Background updates require an editor and real level viewport clients."));
        return false;
    }
    CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    ISocketSubsystem* Sockets = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
    ILiveLinkClient& Client = IModularFeatures::Get().GetModularFeature<ILiveLinkClient>(
        ILiveLinkClient::ModularFeatureName);
    auto Address = Sockets->CreateInternetAddr();
    Address->SetIp(0x7f000001);
    Address->SetPort(0);
    FSocket* Reservation = Sockets->CreateSocket(NAME_Stream, TEXT("MtoUBackgroundUpdates reservation"));
    if (!TestNotNull(TEXT("port reservation exists"), Reservation))
    {
        return false;
    }
    Reservation->Bind(*Address);
    Reservation->GetAddress(*Address);
    const uint16 Port = static_cast<uint16>(Address->GetPort());
    Sockets->DestroySocket(Reservation);

    FMtoUBackgroundUpdates& Owner = FMtoUBackgroundUpdates::Get();
    Owner.Stop();
    TSharedRef<FMtoULiveLinkSource> Source = MakeShared<FMtoULiveLinkSource>(Port);
    const TSharedPtr<FMtoULiveLinkSource> Previous = MtoUSetActiveSource(Source);
    Client.AddSource(Source);
    UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
    FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Editor);
    Context.SetCurrentWorld(World);
    World->InitializeActorsForPlay(FURL());
    AMtoULiveLinkActor* Actor = World->SpawnActor<AMtoULiveLinkActor>();
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(World);
    Binding->SkeletalMesh = LoadObject<USkeletalMesh>(nullptr,
        TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
    Actor->SetBinding(Binding);
    FString PairError;
    TestTrue(TEXT("normal actor pairing succeeds"), MtoUPairLinkageTarget(*Actor, TEXT("character"), PairError));
    FSocket* Peer = nullptr;
    const uint64 OriginalFrame = GFrameCounter;
    UEditorPerformanceSettings* Settings = GetMutableDefault<UEditorPerformanceSettings>();
    const bool OriginalPreference = Settings->bThrottleCPUWhenNotForeground;
    UEditorEngine::FShouldDisableCPUThrottling Other =
        UEditorEngine::FShouldDisableCPUThrottling::CreateLambda([]() { return false; });
    const FDelegateHandle OtherHandle = Other.GetHandle();
    GEditor->ShouldDisableCPUThrottlingDelegates.Add(MoveTemp(Other));
    const int32 CPUCountWithoutOwner = GEditor->ShouldDisableCPUThrottlingDelegates.Num();
    ON_SCOPE_EXIT
    {
        GFrameCounter = OriginalFrame;
        Owner.Stop();
        MtoUSetDeferStreamingSessionEndCleanup(false);
        GEditor->ShouldDisableCPUThrottlingDelegates.RemoveAll(
            [OtherHandle](const UEditorEngine::FShouldDisableCPUThrottling& Delegate)
            { return Delegate.GetHandle() == OtherHandle; });
        Settings->bThrottleCPUWhenNotForeground = OriginalPreference;
        if (Peer)
        {
            Peer->Close();
            Sockets->DestroySocket(Peer);
        }
        Source->StopListener();
        Client.RemoveSource(Source);
        MtoUSetActiveSource(Previous);
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
        Owner.Start();
        CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
    };
    Settings->bThrottleCPUWhenNotForeground = true;
    Owner.Start();
    Owner.Start();
    TestTrue(TEXT("start registers frame and pre-exit cleanup"), FMtoUBackgroundUpdatesTestAccess::HasListeners());
    FMtoUBackgroundUpdatesTestAccess::BeginFrame();
    TestEqual(TEXT("listener alone has no CPU registration"), FMtoUBackgroundUpdatesTestAccess::RegistrationCount(), 0);
    if (!TestTrue(TEXT("listener is ready"), ComparisonPollUntil([&]()
        { return (Source->GetSourceStatus().ToString().Contains(TEXT("Listening on"))
            || Source->GetSourceStatus().ToString().Contains(TEXT("RESTART_CANCELLED"))); })))
    {
        return false;
    }
    Peer = ComparisonConnect(*Sockets, Port);
    if (!TestNotNull(TEXT("Maya socket connects"), Peer) || !Binding->SkeletalMesh)
    {
        return false;
    }
    const FReferenceSkeleton& Skeleton = Binding->SkeletalMesh->GetRefSkeleton();
    FString Bones;
    for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
    {
        if (!Bones.IsEmpty())
        {
            Bones += TEXT(",");
        }
        Bones += FString::Printf(TEXT("[\"%s\",%d,%s]"),
            *Skeleton.GetBoneName(Index).ToString(), Skeleton.GetParentIndex(Index),
            *ComparisonTransformJson(Skeleton.GetRefBonePose()[Index]));
    }
    const TArray<uint8> Init = ComparisonPacket(FString::Printf(
        TEXT("{\"type\":\"init\",\"revision\":9," MTOU_PROTOCOL_VERSION_FIELD ",\"object_id\":\"character\","
             "\"set_revision\":1,\"space_revision\":1,\"set_objects\":[\"character\"],"
             "\"workflow\":\"animation\",\"blendshapes_enabled\":true,\"bones\":[%s],\"curves\":[]}"),
        *Bones));
    TArray<uint8> Reply;
    if (!TestTrue(TEXT("init is sent"), ComparisonSend(*Peer, Init.GetData(), Init.Num()))
        || !TestTrue(TEXT("normal negotiation succeeds"), ComparisonReceive(*Peer, Reply, [&]() { Source->Update(); }))
        || !TestTrue(TEXT("complete session requests updates"), Source->GetTimeControlView().bConnected))
    {
        return false;
    }

    // Construct real level viewport clients. Each constructor registers with
    // GEditor, including the one opened after the connection has begun.
    FLevelEditorViewportClient Viewport(nullptr);
    const FText Background = FText::FromString(TEXT("MtoU test background"));
    for (bool bBase : {false, true})
    {
        Viewport.SetRealtime(bBase);
        Viewport.AddRealtimeOverride(false, Background);
        FMtoUBackgroundUpdatesTestAccess::BeginFrame();
        FMtoUBackgroundUpdatesTestAccess::BeginFrame();
        TestEqual(TEXT("active frames add exactly one delegate to the editor array"),
            GEditor->ShouldDisableCPUThrottlingDelegates.Num(), CPUCountWithoutOwner + 1);
        TestEqual(TEXT("repeated active frame owns one CPU delegate"), FMtoUBackgroundUpdatesTestAccess::RegistrationCount(), 1);
        TestTrue(TEXT("CPU callback reads connected source"), FMtoUBackgroundUpdatesTestAccess::CPUCallback());
        TestFalse(TEXT("owned delegate disables throttling"), GEditor->ShouldThrottleCPUUsage());
        TestTrue(TEXT("one-frame request defeats a false background override"), Viewport.IsRealtime());
        bool Saved = !bBase;
        Viewport.SaveRealtimeStateToConfig(Saved);
        TestEqual(TEXT("configured viewport realtime is unchanged"), Saved, bBase);
        TestTrue(TEXT("background CPU preference is unchanged"), Settings->bThrottleCPUWhenNotForeground);
        ++GFrameCounter;
        TestFalse(TEXT("without renewal the one-frame realtime request expires"), Viewport.IsRealtime());
        Viewport.RemoveRealtimeOverride(Background, false);
    }
    FLevelEditorViewportClient NewViewport(nullptr);
    NewViewport.SetRealtime(false);
    NewViewport.AddRealtimeOverride(false, Background);
    FMtoUBackgroundUpdatesTestAccess::BeginFrame();
    TestTrue(TEXT("a newly opened viewport receives the next frame request"), NewViewport.IsRealtime());

    Owner.Stop();
    Owner.Stop();
    TestEqual(TEXT("active stop removes exactly its delegate from the editor array"),
        GEditor->ShouldDisableCPUThrottlingDelegates.Num(), CPUCountWithoutOwner);
    TestEqual(TEXT("stop removes an active CPU registration"), FMtoUBackgroundUpdatesTestAccess::RegistrationCount(), 0);
    TestFalse(TEXT("stop removes both owned listeners"), FMtoUBackgroundUpdatesTestAccess::HasListeners());
    Owner.Start();
    FMtoUBackgroundUpdatesTestAccess::BeginFrame();
    TestEqual(TEXT("restart reacquires one active CPU registration"), FMtoUBackgroundUpdatesTestAccess::RegistrationCount(), 1);

    // Cache ownership retains the same connection-scoped editor demand.
    const auto SendCache = [&](const FString& Text)
    {
        const TArray<uint8> Bytes = ComparisonPacket(Text);
        return ComparisonSend(*Peer, Bytes.GetData(), Bytes.Num());
    };
    const auto WaitCache = [&](EMtoUCacheState State)
    {
        return ComparisonPollUntil([&]()
        {
            Source->Update();
            return Source->GetActorCachePlaybackView(*Actor).State == State;
        });
    };
    TestTrue(TEXT("cache entry is sent"), SendCache(TEXT("{\"type\":\"cache_enter\"}")));
    TestTrue(TEXT("cache entry is applied"), WaitCache(EMtoUCacheState::Entered));
    TestTrue(TEXT("cache entry retains background updates"), Source->GetTimeControlView().bConnected);
    TestTrue(TEXT("cache begin is sent"), SendCache(TEXT(
        "{\"type\":\"cache_begin\",\"upload_id\":1,\"revision\":9,\"fps\":1,\"start_frame\":1,"
        "\"end_frame\":2,\"frame_count\":2,\"payload_size\":8192}")));
    TestTrue(TEXT("upload begins"), WaitCache(EMtoUCacheState::Receiving));
    TestTrue(TEXT("cache receiving retains background updates"), Source->GetTimeControlView().bConnected);
    FString Transforms;
    for (const FTransform& Transform : Skeleton.GetRefBonePose())
    {
        if (!Transforms.IsEmpty())
        {
            Transforms += TEXT(",");
        }
        Transforms += ComparisonTransformJson(Transform);
    }
    for (int32 Index = 0; Index < 2; ++Index)
    {
        TestTrue(TEXT("cached pose is sent"), SendCache(FString::Printf(
            TEXT("{\"type\":\"cache_frame\",\"index\":%d,\"transforms\":[%s],\"curves\":[]}"), Index, *Transforms)));
    }
    TestTrue(TEXT("cache end is sent"), SendCache(TEXT("{\"type\":\"cache_end\"}")));
    TestTrue(TEXT("cache is ready"), WaitCache(EMtoUCacheState::Ready));
    TestTrue(TEXT("ready cache retains background updates"), Source->GetTimeControlView().bConnected);
    TestTrue(TEXT("local cache play starts"), Source->StartActorCachedPlayback(*Actor));
    TestTrue(TEXT("local cache pauses"), Source->PauseActorCachedPlayback(*Actor));
    TestTrue(TEXT("paused cache retains background updates"), Source->GetTimeControlView().bConnected);
    FMtoUBackgroundUpdatesTestAccess::BeginFrame();
    TestTrue(TEXT("CPU callback keeps updating during a paused cache"), FMtoUBackgroundUpdatesTestAccess::CPUCallback());
    TestTrue(TEXT("local cache stops"), Source->StopActorCachedPlayback(*Actor));
    TestTrue(TEXT("stopped cache retains background updates"), Source->GetTimeControlView().bConnected);

    // An end request is synchronous even while worker/display cleanup is held.
    MtoUSetDeferStreamingSessionEndCleanup(true);
    Actor->NotifyBindingInputsChanged();
    TestFalse(TEXT("CPU callback refuses the ended source before another frame"), FMtoUBackgroundUpdatesTestAccess::CPUCallback());
    FMtoUBackgroundUpdatesTestAccess::BeginFrame();
    TestEqual(TEXT("inactive frame preserves other CPU delegates"),
        GEditor->ShouldDisableCPUThrottlingDelegates.Num(), CPUCountWithoutOwner);
    TestEqual(TEXT("next frame removes the owned CPU delegate"), FMtoUBackgroundUpdatesTestAccess::RegistrationCount(), 0);
    ++GFrameCounter;
    TestFalse(TEXT("ended session leaves no realtime request on a new viewport"), NewViewport.IsRealtime());
    NewViewport.RemoveRealtimeOverride(Background, false);
    MtoUSetDeferStreamingSessionEndCleanup(false);
    Owner.Stop();
    Owner.Stop();
    TestFalse(TEXT("stop removes frame and pre-exit listeners"), FMtoUBackgroundUpdatesTestAccess::HasListeners());
    TestTrue(TEXT("stop preserves another system's CPU delegate"),
        GEditor->ShouldDisableCPUThrottlingDelegates.ContainsByPredicate(
            [OtherHandle](const UEditorEngine::FShouldDisableCPUThrottling& Delegate)
            { return Delegate.GetHandle() == OtherHandle; }));
    Owner.Start();
    TestTrue(TEXT("owner restarts after repeated stop"), FMtoUBackgroundUpdatesTestAccess::HasListeners());
    return true;
}

namespace
{
void WriteBackgroundSnapshot(const TArray<FString>& Args, UWorld*, FOutputDevice& Output)
{
    // ConsoleManager splits quoted paths on whitespace and keeps the quotes.
    const FString OutputPath = FString::Join(Args, TEXT(" ")).TrimQuotes();
    if (OutputPath.IsEmpty())
    {
        Output.Logf(ELogVerbosity::Error, TEXT("Usage: MtoU.BackgroundSnapshot <output.json>"));
        return;
    }
    const TSharedRef<FJsonObject> Snapshot = MakeShared<FJsonObject>();
    Snapshot->SetBoolField(TEXT("automation_testing"), GIsAutomationTesting);
    Snapshot->SetBoolField(TEXT("unattended"), FApp::IsUnattended());
    Snapshot->SetBoolField(TEXT("has_focus"), FApp::HasFocus());
    Snapshot->SetBoolField(TEXT("foreground"), FPlatformApplicationMisc::IsThisApplicationForeground());
    Snapshot->SetNumberField(TEXT("frame"), static_cast<double>(GFrameCounter));
    Snapshot->SetBoolField(TEXT("editor_available"), GEditor != nullptr);
    Snapshot->SetBoolField(TEXT("should_throttle_cpu_usage"), GEditor && GEditor->ShouldThrottleCPUUsage());
    Snapshot->SetBoolField(TEXT("throttle_cpu_when_not_foreground"),
        GetDefault<UEditorPerformanceSettings>()->bThrottleCPUWhenNotForeground);
    Snapshot->SetBoolField(TEXT("connected"), MtoUGetTimeControlView().bConnected);
    Snapshot->SetNumberField(TEXT("owner_cpu_delegate_count"), FMtoUBackgroundUpdatesTestAccess::RegistrationCount());
    TArray<TSharedPtr<FJsonValue>> Viewports;
    if (GEditor)
    {
        for (const FLevelEditorViewportClient* Viewport : GEditor->GetLevelViewportClients())
        {
            if (Viewport)
            {
                const TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
                bool bBase = false;
                Viewport->SaveRealtimeStateToConfig(bBase);
                Entry->SetBoolField(TEXT("realtime"), Viewport->IsRealtime());
                Entry->SetBoolField(TEXT("base_realtime"), bBase);
                Viewports.Add(MakeShared<FJsonValueObject>(Entry));
            }
        }
    }
    Snapshot->SetArrayField(TEXT("viewports"), Viewports);
    TArray<TSharedPtr<FJsonValue>> Actors;
    for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
    {
        if (It->HasAnyFlags(RF_ClassDefaultObject) || !IsValid(*It))
        {
            continue;
        }
        const TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
        Entry->SetStringField(TEXT("actor"), It->GetPathName());
        TArray<USkeletalMeshComponent*> Components;
        It->GetComponents(Components);
        TArray<TSharedPtr<FJsonValue>> Displays;
        for (USkeletalMeshComponent* Component : Components)
        {
            const TSharedRef<FJsonObject> Display = MakeShared<FJsonObject>();
            Display->SetStringField(TEXT("component"), Component->GetName());
            Display->SetBoolField(TEXT("visible"), Component->IsVisible());
            Display->SetBoolField(TEXT("registered"), Component->IsRegistered());
            Display->SetNumberField(TEXT("bone_transform_revision"), Component->GetBoneTransformRevisionNumber());
            Display->SetNumberField(TEXT("bone_transform_frame"), static_cast<double>(Component->GetCurrentBoneTransformFrame()));
            Displays.Add(MakeShared<FJsonValueObject>(Display));
        }
        Entry->SetArrayField(TEXT("displays"), Displays);
        Actors.Add(MakeShared<FJsonValueObject>(Entry));
    }
    Snapshot->SetArrayField(TEXT("actors"), Actors);
    FString Json;
    if (!FJsonSerializer::Serialize(Snapshot, TJsonWriterFactory<>::Create(&Json))
        || !FFileHelper::SaveStringToFile(Json, *OutputPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
    {
        Output.Logf(ELogVerbosity::Error,
            TEXT("MtoU.BackgroundSnapshot could not write '%s'. Supply a writable file path with an existing parent directory."), *OutputPath);
        return;
    }
    Output.Logf(TEXT("MtoU.BackgroundSnapshot wrote '%s'."), *OutputPath);
}

FAutoConsoleCommandWithWorldArgsAndOutputDevice BackgroundSnapshotCommand(
    TEXT("MtoU.BackgroundSnapshot"),
    TEXT("Write a read-only editor/session/viewport/display snapshot to <output.json>."),
    FConsoleCommandWithWorldArgsAndOutputDeviceDelegate::CreateStatic(&WriteBackgroundSnapshot));
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUBackgroundSnapshotPathTest,
    "MtoULiveLink.Editor.BackgroundSnapshotPath",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUBackgroundSnapshotPathTest::RunTest(const FString&)
{
    const FString OutputPath = FPaths::CreateTempFilename(
        *FPaths::ProjectSavedDir(), TEXT("MtoU Background "), TEXT(".json"));
    ON_SCOPE_EXIT { IFileManager::Get().Delete(*OutputPath); };
    const FString Command = FString::Printf(TEXT("MtoU.BackgroundSnapshot \"%s\""), *OutputPath);
    FOutputDeviceNull Output;
    TestTrue(TEXT("the console accepts a quoted path containing spaces"),
        IConsoleManager::Get().ProcessUserConsoleInput(*Command, Output, GEditor->GetEditorWorldContext().World()));
    FString Json;
    if (!TestTrue(TEXT("the snapshot is written to the unquoted filename"),
        FFileHelper::LoadFileToString(Json, *OutputPath)))
    {
        return false;
    }
    TSharedPtr<FJsonObject> Snapshot;
    if (!TestTrue(TEXT("the snapshot contains valid JSON"),
        FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Snapshot)))
    {
        return false;
    }
    TestTrue(TEXT("the command records the actual editor state"), Snapshot->GetBoolField(TEXT("editor_available")));
    return true;
}

#endif
