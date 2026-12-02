// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoUSequenceCameraSampler.h"
#include "MtoUShotSceneExport.h"
#include "Tests/MtoUGuiAcceptance.h"

#include "ActorGroupingUtils.h"
#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "CineCameraActor.h"
#include "CineCameraComponent.h"
#include "Editor.h"
#include "Elements/Framework/TypedElementSelectionSet.h"
#include "Engine/Engine.h"
#include "Engine/Selection.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "FileHelpers.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "LevelSequence.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "MovieScene.h"
#include "MovieScenePossessable.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Sections/MovieSceneFloatSection.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Tracks/MovieSceneCameraCutTrack.h"
#include "Tracks/MovieSceneFloatTrack.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Engine/SceneCapture2D.h"
#include "LevelSequenceActor.h"
#include "LevelSequencePlayer.h"
#include "SceneView.h"
#include "UnrealClient.h"

namespace
{
using MtoUGuiAcceptance::ReadJsonFile;

bool WritePackage(FAutomationTestBase& Test, const FString& Directory, const FMtoUShotPackageData& Data,
    TFunctionRef<bool(const FString&, FString&)> ExportScene)
{
    FMtoUShotPackageError Error;
    if (FMtoUShotPackage::Write(Directory, Data, ExportScene, Error))
    {
        return true;
    }
    Test.AddError(Error.Code + TEXT(": ") + Error.Detail);
    return false;
}

FGuid Bind(ULevelSequence& Sequence, UObject& Object, UObject& Context)
{
    const FGuid Id = Sequence.GetMovieScene()->AddPossessable(Object.GetName(), Object.GetClass());
    Sequence.BindPossessableObject(Id, Object, &Context);
    return Id;
}

bool ExportGenerated(FAutomationTestBase& Test, const FString& Evidence)
{
    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    GEngine->CreateNewWorldContext(EWorldType::EditorPreview).SetCurrentWorld(World);
    ON_SCOPE_EXIT
    {
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
    };

    UPackage* AssetPackage = CreatePackage(*FString::Printf(TEXT("/Temp/MtoUShotRoundTrip/%s"),
        *FGuid::NewGuid().ToString(EGuidFormats::Digits)));
    ULevelSequence* Sequence = NewObject<ULevelSequence>(AssetPackage, TEXT("PerspectiveCuts"));
    Sequence->Initialize();
    UMovieScene& Scene = *Sequence->GetMovieScene();
    Scene.SetTickResolutionDirectly(FFrameRate(24000, 1));
    Scene.SetDisplayRate(FFrameRate(24000, 1001));
    Scene.SetPlaybackRange(TRange<FFrameNumber>(FFrameNumber(0), FFrameNumber(10010)));

    ACameraActor* Plain = World->SpawnActor<ACameraActor>(
        FVector(-200.0, 100.0, 150.0), FRotator(3.0, -20.0, 7.0));
    UCameraComponent* View = Plain->GetCameraComponent();
    View->SetFieldOfView(64.0f);
    View->AspectRatio = 1.6f;
    View->bConstrainAspectRatio = false;
    View->bOverrideAspectRatioAxisConstraint = true;
    View->AspectRatioAxisConstraint = AspectRatio_MajorAxisFOV;

    ACineCameraActor* Cine = World->SpawnActor<ACineCameraActor>(
        FVector(-300.0, -150.0, 220.0), FRotator(-8.0, 18.0, -5.0));
    UCineCameraComponent* Lens = Cine->GetCineCameraComponent();
    Lens->Filmback.SensorWidth = 36.0f;
    Lens->Filmback.SensorHeight = 24.0f;
    Lens->LensSettings.SqueezeFactor = 1.0f;
    Lens->CropSettings.AspectRatio = 2.35f;
    Lens->bConstrainAspectRatio = true;
    Lens->FocusSettings.FocusMethod = ECameraFocusMethod::Manual;
    Lens->FocusSettings.ManualFocusDistance = 750.0f;
    Lens->SetCurrentAperture(3.5f);
    const FGuid PlainId = Bind(*Sequence, *Plain, *World);
    const FGuid CineId = Bind(*Sequence, *Cine, *World);
    const FGuid LensId = Bind(*Sequence, *Lens, *Cine);
    Scene.FindPossessable(LensId)->SetParent(CineId, &Scene);

    auto* Cuts = CastChecked<UMovieSceneCameraCutTrack>(
        Scene.AddCameraCutTrack(UMovieSceneCameraCutTrack::StaticClass()));
    const auto AddCut = [Cuts](const FGuid& Id, int32 Start, int32 End)
    {
        auto* Section = CastChecked<UMovieSceneCameraCutSection>(Cuts->CreateNewSection());
        Section->SetCameraGuid(Id);
        Section->SetRange(TRange<FFrameNumber>(FFrameNumber(Start), FFrameNumber(End)));
        Cuts->AddSection(*Section);
    };
    AddCut(PlainId, 0, 3003);
    AddCut(CineId, 3003, 8008);
    AddCut(PlainId, 8008, 10010);

    auto* Move = Scene.AddTrack<UMovieScene3DTransformTrack>(CineId);
    auto* Transform = CastChecked<UMovieScene3DTransformSection>(Move->CreateNewSection());
    Transform->SetRange(TRange<FFrameNumber>::All());
    FMovieSceneDoubleChannel* Y = Transform->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(1);
    Y->AddLinearKey(FFrameNumber(3003), -150.0);
    Y->AddLinearKey(FFrameNumber(7007), 180.0);
    Move->AddSection(*Transform);

    auto* Focal = Scene.AddTrack<UMovieSceneFloatTrack>(LensId);
    Focal->SetPropertyNameAndPath(TEXT("CurrentFocalLength"), TEXT("CurrentFocalLength"));
    auto* Zoom = CastChecked<UMovieSceneFloatSection>(Focal->CreateNewSection());
    Zoom->SetRange(TRange<FFrameNumber>::All());
    Zoom->GetChannel().AddLinearKey(FFrameNumber(3003), 32.0f);
    Zoom->GetChannel().AddLinearKey(FFrameNumber(7007), 64.0f);
    Focal->AddSection(*Zoom);

    const TPair<const TCHAR*, FIntPoint> Canvases[] = {
        {TEXT("landscape"), FIntPoint(1920, 1080)}, {TEXT("square"), FIntPoint(1024, 1024)}};
    for (const auto& [Name, Resolution] : Canvases)
    {
        FMtoUShotPackageData Package;
        FMtoUShotPackageError Error;
        if (!FMtoUSequenceCameraSampler::SampleSequenceRange(*Sequence, *World, Resolution, Package, Error))
        {
            Test.AddError(Error.Code + TEXT(": ") + Error.Detail);
            return false;
        }
        if (!Test.TestEqual(TEXT("Three cuts use two cameras"), Package.Shots.Num(), 3)
            || !Test.TestEqual(TEXT("Every displayed frame is exported"), Package.Frames.Num(), 10)
            || !Test.TestEqual(TEXT("Ordinary camera uses MaintainMajorAxisFOV"),
                Package.Frames[0].Camera.AspectAxisConstraint, FString(TEXT("MaintainMajorAxisFOV")))
            || !Test.TestFalse(TEXT("Ordinary camera is unconstrained"), Package.Frames[0].Camera.bConstrainAspectRatio)
            || !Test.TestTrue(TEXT("Cinematic camera has a cropped constrained gate"),
                Package.Frames[3].Camera.bConstrainAspectRatio
                && FMath::IsNearlyEqual(Package.Frames[3].Camera.SensorAspectRatio, 2.35, 0.001))
            || !Test.TestTrue(TEXT("Transform and focal length change within the cinematic cut"),
                !Package.Frames[3].Camera.LocationCm.Equals(Package.Frames[7].Camera.LocationCm)
                && Package.Frames[3].Camera.FocalLengthMm < Package.Frames[7].Camera.FocalLengthMm))
        {
            return false;
        }
        if (!WritePackage(Test, FPaths::Combine(Evidence, Name), Package,
            [](const FString&, FString&) { return false; }))
        {
            return false;
        }
    }
    return true;
}

bool ExportNativeSelection(FAutomationTestBase& Test, UWorld& World, const TSet<AActor*>& Actors,
    const FString& Filename)
{
    UTypedElementSelectionSet* SelectionSet = GEditor->GetSelectedActors()->GetElementSelectionSet();
    const auto PreviousSelection = SelectionSet->GetCurrentSelectionState();
    const bool bGroupingWasActive = UActorGroupingUtils::IsGroupingActive();
    ON_SCOPE_EXIT
    {
        UActorGroupingUtils::SetGroupingActive(bGroupingWasActive);
        SelectionSet->RestoreSelectionState(PreviousSelection);
        GEditor->NoteSelectionChange();
    };

    UActorGroupingUtils::SetGroupingActive(false);
    GEditor->SelectNone(false, true, false);
    for (AActor* Actor : Actors)
    {
        GEditor->SelectActor(Actor, true, false);
    }
    for (TActorIterator<AActor> Actor(&World); Actor; ++Actor)
    {
        if (!Test.TestTrue(TEXT("Native editor selection exactly matches the fixture"),
            Actor->IsSelectedInEditor() == Actors.Contains(*Actor)))
        {
            return false;
        }
    }

    // File > Export Selected calls ExportMap after the file dialog. In unattended mode,
    // the native FBX exporter reads these options in place of showing its settings dialog.
    constexpr TCHAR Section[] = TEXT("FBX_Export_UI_Option_FbxExportOption");
    const TPair<const TCHAR*, const TCHAR*> Settings[] = {
        {TEXT("FbxExportCompatibility"), TEXT("FBX_2020")}, {TEXT("bASCII"), TEXT("False")},
        {TEXT("bForceFrontXAxis"), TEXT("False")}, {TEXT("VertexColor"), TEXT("True")},
        {TEXT("Collision"), TEXT("False")}, {TEXT("LevelOfDetail"), TEXT("False")},
        {TEXT("bExportSourceMesh"), TEXT("False")}, {TEXT("bExportMorphTargets"), TEXT("False")},
        {TEXT("bExportPreviewMesh"), TEXT("False")}, {TEXT("MapSkeletalMotionToRoot"), TEXT("False")},
        {TEXT("bExportLocalTime"), TEXT("False")}, {TEXT("BakeMaterialInputs"), TEXT("Disabled")},
        {TEXT("BakeCameraAndLightAnimation"), TEXT("None")}, {TEXT("BakeActorAnimation"), TEXT("None")},
    };
    TMap<FString, TOptional<FString>> PreviousSettings;
    for (const auto& [Key, Value] : Settings)
    {
        FString Old;
        const bool bPresent = GConfig->GetString(Section, Key, Old, GEditorPerProjectIni);
        PreviousSettings.Add(Key, bPresent ? TOptional<FString>(MoveTemp(Old)) : TOptional<FString>());
        GConfig->SetString(Section, Key, Value, GEditorPerProjectIni);
    }
    ON_SCOPE_EXIT
    {
        for (const auto& [Key, Old] : PreviousSettings)
        {
            if (Old.IsSet())
            {
                GConfig->SetString(Section, *Key, *Old.GetValue(), GEditorPerProjectIni);
            }
            else
            {
                GConfig->RemoveKey(Section, *Key, GEditorPerProjectIni);
            }
        }
    };

    GEditor->ExportMap(&World, *Filename, true);
    return Test.TestTrue(TEXT("Native Export Selected wrote a separate FBX"),
        IFileManager::Get().FileSize(*Filename) > 0);
}

bool CaptureProductionFrames(FAutomationTestBase& Test, UWorld& World, ULevelSequence& Sequence,
    const FMtoUShotPackageData& Package, const TSet<AActor*>& Actors, TArrayView<const TSharedPtr<FJsonValue>> Frames,
    const FString& Evidence)
{
    if (!Test.TestTrue(TEXT("Production thumbnails require a rendering editor"),
        FApp::CanEverRender() && !FParse::Param(FCommandLine::Get(), TEXT("NullRHI"))))
    {
        return false;
    }
    const FString Directory = FPaths::Combine(Evidence, TEXT("frames"));
    if (!IFileManager::Get().MakeDirectory(*Directory, true))
    {
        Test.AddError(TEXT("Could not create the thumbnail directory."));
        return false;
    }
    FMovieSceneSequencePlaybackSettings Settings;
    Settings.FinishCompletionStateOverride = EMovieSceneCompletionModeOverride::ForceRestoreState;
    ALevelSequenceActor* PlayerActor = nullptr;
    ULevelSequencePlayer* Player = ULevelSequencePlayer::CreateLevelSequencePlayer(&World, &Sequence, Settings, PlayerActor);
    if (!Test.TestNotNull(TEXT("Created a native Level Sequence playback actor"), Player))
    {
        return false;
    }
    ON_SCOPE_EXIT
    {
        Player->RestoreState();
        World.DestroyActor(PlayerActor, false, false);
    };

    FActorSpawnParameters Spawn;
    Spawn.ObjectFlags = RF_Transient;
    ASceneCapture2D* CameraActor = World.SpawnActor<ASceneCapture2D>(Spawn);
    ON_SCOPE_EXIT { World.DestroyActor(CameraActor, false, false); };
    USceneCaptureComponent2D* Capture = CameraActor->GetCaptureComponent2D();
    Capture->CaptureSource = ESceneCaptureSource::SCS_FinalColorLDR;
    Capture->PrimitiveRenderMode = ESceneCapturePrimitiveRenderMode::PRM_UseShowOnlyList;
    Capture->bCaptureEveryFrame = false;
    Capture->bCaptureOnMovement = false;
    Capture->bUseCustomProjectionMatrix = true;
    Capture->ShowFlags.SetLighting(false);
    Capture->ShowFlags.SetMaterials(false);
    Capture->ShowFlags.SetPostProcessing(false);
    Capture->ShowFlags.SetAntiAliasing(false);
    Capture->ShowFlags.SetFog(false);
    Capture->ShowFlags.SetSkyLighting(false);
    for (AActor* Actor : Actors)
    {
        Capture->ShowOnlyActorComponents(Actor, true);
    }

    constexpr int32 ThumbnailWidth = 960;
    const FIntPoint Resolution = Package.Source.OutputResolution;
    const FIntPoint Size(ThumbnailWidth, ThumbnailWidth * Resolution.Y / Resolution.X);
    const FIntRect FullRect(FIntPoint::ZeroValue, Size);
    TSharedRef<FJsonObject> RenderPlan = MakeShared<FJsonObject>();
    RenderPlan->SetNumberField(TEXT("width"), Size.X);
    RenderPlan->SetNumberField(TEXT("height"), Size.Y);
    TArray<TSharedPtr<FJsonValue>> Rendered;
    TSet<int32> RenderedFrames;
    bool bVisibleGeometry = false;
    UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>(CameraActor);
    Target->ClearColor = FLinearColor::Black;
    for (const TSharedPtr<FJsonValue>& Requested : Frames)
    {
        double Value = 0.0;
        if (!Requested->TryGetNumber(Value) || !FMath::IsFinite(Value)
            || Value < Package.Source.PlaybackRange.StartFrame || Value > Package.Source.PlaybackRange.EndFrame
            || Value != FMath::TruncToDouble(Value) || RenderedFrames.Contains(static_cast<int32>(Value)))
        {
            Test.AddError(TEXT("Visual comparison frames must be distinct integer display frames inside the exported range."));
            return false;
        }
        const int32 Frame = static_cast<int32>(Value);
        RenderedFrames.Add(Frame);
        Player->SetPlaybackPosition(FMovieSceneSequencePlaybackParams(FFrameTime(FFrameNumber(Frame)),
            EUpdatePositionMethod::Jump));
        UCameraComponent* Camera = Player->GetActiveCameraComponent();
        if (!Test.TestNotNull(FString::Printf(TEXT("Native Sequencer camera at visual frame %d"), Frame), Camera))
        {
            return false;
        }
        FMinimalViewInfo View;
        Camera->GetCameraView(0.0f, View);
        const FIntRect Aperture = FViewport::CalculateViewExtents(View.AspectRatio,
            static_cast<float>(Size.X) / Size.Y, FullRect, Size);
        FSceneViewProjectionData Projection;
        Projection.SetViewRectangle(FullRect);
        FMinimalViewInfo::CalculateProjectionMatrixGivenViewRectangle(View, AspectRatio_MaintainXFOV, Aperture, Projection);
        const FIntRect Gate = Projection.GetConstrainedViewRect();
        Capture->SetWorldLocationAndRotation(View.Location, View.Rotation);
        Capture->CustomProjectionMatrix = Projection.ProjectionMatrix;
        Target->InitCustomFormat(Gate.Width(), Gate.Height(), PF_B8G8R8A8, false);
        Target->UpdateResourceImmediate(true);
        Capture->TextureTarget = Target;
        Capture->CaptureScene();
        TArray<FColor> Picture;
        if (!Test.TestTrue(TEXT("Read actual Unreal rendered pixels"),
            Target->GameThread_GetRenderTargetResource()->ReadPixels(Picture)
            && Picture.Num() == Gate.Area()))
        {
            return false;
        }

        TArray<FColor> Composite;
        Composite.Init(FColor::Black, Size.X * Size.Y);
        for (int32 Y = 0; Y < Gate.Height(); ++Y)
        {
            for (int32 X = 0; X < Gate.Width(); ++X)
            {
                FColor Pixel = Picture[Y * Gate.Width() + X];
                Pixel.A = 255;
                bVisibleGeometry |= Pixel.R > 16 || Pixel.G > 16 || Pixel.B > 16;
                Composite[(Y + Gate.Min.Y) * Size.X + X + Gate.Min.X] = Pixel;
            }
        }
        TArray64<uint8> Png;
        FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Composite, Png);
        const FString Filename = FPaths::Combine(Directory, FString::Printf(TEXT("ue-%d.png"), Frame));
        if (!FFileHelper::SaveArrayToFile(Png, *Filename))
        {
            Test.AddError(TEXT("Could not write the Unreal thumbnail."));
            return false;
        }
        Rendered.Add(MakeShared<FJsonValueNumber>(Frame));
    }
    RenderPlan->SetArrayField(TEXT("frames"), Rendered);
    FString Json;
    FJsonSerializer::Serialize(RenderPlan, TJsonWriterFactory<>::Create(&Json));
    if (!FFileHelper::SaveStringToFile(Json, *FPaths::Combine(Directory, TEXT("plan.json")),
        FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
    {
        Test.AddError(TEXT("Could not write the thumbnail frame list."));
        return false;
    }
    return Test.TestTrue(TEXT("Selected production geometry is visible in at least one Unreal frame"), bVisibleGeometry);
}
bool ExportProduction(FAutomationTestBase& Test, const FJsonObject& Fixture, const FString& Evidence)
{
    FString Level;
    const TArray<TSharedPtr<FJsonValue>>* Sequences = nullptr;
    const TArray<TSharedPtr<FJsonValue>>* Labels = nullptr;
    if (!Fixture.TryGetStringField(TEXT("level"), Level) || !Fixture.TryGetArrayField(TEXT("sequences"), Sequences)
        || Sequences->IsEmpty() || !Fixture.TryGetArrayField(TEXT("scene_actor_labels"), Labels) || Labels->IsEmpty())
    {
        Test.AddError(TEXT("Production fixture requires level, sequences and scene_actor_labels."));
        return false;
    }
    UWorld* World = GEditor->GetEditorWorldContext().World();
    if (!World || World->GetPackage()->GetName() != Level)
    {
        World = UEditorLoadingAndSavingUtils::LoadMap(Level);
    }
    if (!Test.TestNotNull(TEXT("Loaded the production fixture level"), World))
    {
        return false;
    }
    World->FlushLevelStreaming(EFlushLevelStreamingType::Full);

    FMtoUShotPackageData Package;
    TArray<FString> Rejections;
    ULevelSequence* Sampled = nullptr;
    for (const auto& Candidate : *Sequences)
    {
        const FString SequencePath = Candidate->AsString();
        ULevelSequence* Sequence = LoadObject<ULevelSequence>(nullptr, *SequencePath);
        if (!Test.TestNotNull(TEXT("Loaded production sequence candidate"), Sequence))
        {
            return false;
        }
        FMtoUShotPackageError Error;
        if (FMtoUSequenceCameraSampler::SampleSequenceRange(*Sequence, *World, FIntPoint(1920, 1080), Package, Error))
        {
            Sampled = Sequence;
            break;
        }
        if (Error.Code != TEXT("SHOT_EXPORT_UNCOVERED_FRAMES")
            && Error.Code != TEXT("SHOT_EXPORT_ORTHOGRAPHIC_CAMERA")
            && Error.Code != TEXT("SHOT_EXPORT_NO_CAMERA_CUT"))
        {
            Test.AddError(Error.Code + TEXT(": ") + Error.Detail);
            return false;
        }
        Rejections.Add(SequencePath + TEXT(" ") + Error.Code + TEXT(": ") + Error.Detail);
        Test.AddInfo(Rejections.Last());
    }
    if (!Test.TestNotNull(TEXT("A production candidate has a full perspective-camera range"), Sampled))
    {
        return false;
    }

    TSet<AActor*> Actors;
    for (const auto& LabelValue : *Labels)
    {
        const FString Label = LabelValue->AsString();
        AActor* Match = nullptr;
        for (TActorIterator<AActor> Actor(World); Actor; ++Actor)
        {
            if (Actor->GetActorLabel() == Label)
            {
                if (!Test.TestNull(TEXT("Outliner label is unique across loaded levels"), Match))
                {
                    return false;
                }
                Match = *Actor;
            }
        }
        if (!Test.TestNotNull(FString::Printf(TEXT("Resolved fixture geometry %s"), *Label), Match))
        {
            return false;
        }
        Actors.Add(Match);
    }
    if (!Test.TestEqual(TEXT("Fixture names distinct actors"), Actors.Num(), Labels->Num()))
    {
        return false;
    }

    TArray<FMtoUShotSceneActor> Chosen;
    for (const auto& Item : MtoUShotSceneExport::Gather(*World))
    {
        if (Actors.Contains(Item.Actor.Get()))
        {
            Chosen.Add(Item);
            Package.Scene.TriangleCount += Item.TriangleCount;
        }
    }
    if (!Test.TestEqual(TEXT("All fixture actors appear in the plugin export selection"), Chosen.Num(), Actors.Num()))
    {
        return false;
    }
    Package.Scene.bIncluded = true;
    Package.Scene.ObjectCount = Chosen.Num();
    const FString NativeFbx = FPaths::Combine(Evidence, TEXT("native-selected.fbx"));
    if (!ExportNativeSelection(Test, *World, Actors, NativeFbx))
    {
        return false;
    }
    if (!WritePackage(Test, FPaths::Combine(Evidence, TEXT("production")), Package,
        [World, &Chosen](const FString& StagedFbx, FString& Detail)
        {
            return MtoUShotSceneExport::Write(*World, Chosen, StagedFbx, Detail);
        }))
    {
        return false;
    }

    const TArray<TSharedPtr<FJsonValue>>* Frames = nullptr;
    return !Fixture.TryGetArrayField(TEXT("visual_frames"), Frames) || Frames->IsEmpty()
        || CaptureProductionFrames(Test, *World, *Sampled, Package, Actors, *Frames, Evidence);
}

class FWaitForMayaShotResult : public IAutomationLatentCommand
{
public:
    FWaitForMayaShotResult(FAutomationTestBase& InTest, FProcHandle InProcess, void* InRead, void* InWrite,
        FString InEvidence)
        : Test(InTest), Process(InProcess), PipeRead(InRead), PipeWrite(InWrite), Evidence(MoveTemp(InEvidence))
        , Deadline(FPlatformTime::Seconds() + 600.0)
    {
    }

    ~FWaitForMayaShotResult() override
    {
        if (FPlatformProcess::IsProcRunning(Process))
        {
            FPlatformProcess::TerminateProc(Process, true);
        }
        FPlatformProcess::CloseProc(Process);
        FPlatformProcess::ClosePipe(PipeRead, PipeWrite);
    }

    bool Update() override
    {
        Output += FPlatformProcess::ReadPipe(PipeRead);
        if (FPlatformProcess::IsProcRunning(Process))
        {
            if (FPlatformTime::Seconds() < Deadline)
            {
                return false;
            }
            Test.AddError(TEXT("Maya 2024 did not finish the round trip in ten minutes."));
            SaveLog();
            return true;
        }

        Output += FPlatformProcess::ReadPipe(PipeRead);
        SaveLog();
        int32 Code = -1;
        FPlatformProcess::GetProcReturnCode(Process, &Code);
        Test.TestEqual(TEXT("Maya verifier exit status"), Code, 0);
        const auto Report = ReadJsonFile(FPaths::Combine(Evidence, TEXT("maya-roundtrip.json")));
        bool bPassed = false;
        if (!Report || !Report->TryGetBoolField(TEXT("passed"), bPassed) || !bPassed)
        {
            FString Detail;
            if (Report)
            {
                Report->TryGetStringField(TEXT("error"), Detail);
            }
            Test.AddError(TEXT("Maya verifier failed. See maya-roundtrip.json and mayapy.log. ") + Detail);
        }
        return true;
    }

private:
    void SaveLog() const
    {
        FFileHelper::SaveStringToFile(Output, *FPaths::Combine(Evidence, TEXT("mayapy.log")),
            FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
    }

    FAutomationTestBase& Test;
    FProcHandle Process;
    void* PipeRead;
    void* PipeWrite;
    FString Evidence;
    FString Output;
    double Deadline;
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUShotPackageRoundTrip,
    "MtoUOptIn.Editor.ShotPackage.RoundTrip",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FMtoUShotPackageRoundTrip::RunTest(const FString& Parameters)
{
    FString FixturePath;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUShotPackageRoundTripFixture="), FixturePath))
    {
        AddError(TEXT("Pass -MtoUShotPackageRoundTripFixture=<fixture JSON>."));
        return false;
    }
    FixturePath = FPaths::ConvertRelativePathToFull(FixturePath);
    const auto Fixture = ReadJsonFile(FixturePath);
    const TSharedPtr<FJsonObject>* Maya = nullptr;
    FString Evidence, Mode, MayaExe, Driver, Scripts;
    if (!Fixture || !Fixture->TryGetStringField(TEXT("evidence"), Evidence) || Evidence.IsEmpty()
        || !Fixture->TryGetStringField(TEXT("mode"), Mode)
        || !Fixture->TryGetObjectField(TEXT("maya"), Maya)
        || !(*Maya)->TryGetStringField(TEXT("exe"), MayaExe)
        || !(*Maya)->TryGetStringField(TEXT("driver"), Driver)
        || !(*Maya)->TryGetStringField(TEXT("scripts"), Scripts)
        || !FPaths::FileExists(MayaExe) || !FPaths::FileExists(Driver) || !FPaths::DirectoryExists(Scripts))
    {
        AddError(TEXT("A readable fixture with evidence, mode, Maya 2024 mayapy, driver and scripts paths is required."));
        return false;
    }
    Evidence = FPaths::ConvertRelativePathToFull(Evidence);
    IFileManager& Files = IFileManager::Get();
    if (Files.DirectoryExists(*Evidence) || Files.FileExists(*Evidence) || !Files.MakeDirectory(*Evidence, true))
    {
        AddError(TEXT("Choose a fresh evidence path so results cannot be reused."));
        return false;
    }
    if (Mode == TEXT("generated"))
    {
        if (!ExportGenerated(*this, Evidence))
        {
            return false;
        }
    }
    else if (Mode == TEXT("production"))
    {
        if (!ExportProduction(*this, *Fixture, Evidence))
        {
            return false;
        }
    }
    else
    {
        AddError(TEXT("Round-trip fixture mode must be generated or production."));
        return false;
    }

    void* PipeRead = nullptr;
    void* PipeWrite = nullptr;
    if (!TestTrue(TEXT("Create Maya verifier output pipe"), FPlatformProcess::CreatePipe(PipeRead, PipeWrite)))
    {
        return false;
    }
    const FString MayaApp = FPaths::Combine(Evidence, TEXT("mayaapp"));
    if (!Files.MakeDirectory(*MayaApp, true))
    {
        FPlatformProcess::ClosePipe(PipeRead, PipeWrite);
        AddError(TEXT("Could not create an isolated mayapy preferences directory."));
        return false;
    }
    const FString PreviousApp = FPlatformMisc::GetEnvironmentVariable(TEXT("MAYA_APP_DIR"));
    FPlatformMisc::SetEnvironmentVar(TEXT("MAYA_APP_DIR"), *MayaApp);
    const FString Args = FString::Printf(TEXT("\"%s\" \"%s\" \"%s\" \"%s\""),
        *FPaths::ConvertRelativePathToFull(Driver), *Mode, *Evidence, *FPaths::ConvertRelativePathToFull(Scripts));
    FProcHandle Process = FPlatformProcess::CreateProc(*MayaExe, *Args, false, true, true,
        nullptr, 0, *Evidence, PipeWrite, nullptr, PipeWrite);
    FPlatformMisc::SetEnvironmentVar(TEXT("MAYA_APP_DIR"), PreviousApp.IsEmpty() ? nullptr : *PreviousApp);
    if (!TestTrue(TEXT("Started the real Maya verifier"), Process.IsValid()))
    {
        FPlatformProcess::ClosePipe(PipeRead, PipeWrite);
        return false;
    }
    ADD_LATENT_AUTOMATION_COMMAND(FWaitForMayaShotResult(*this, Process, PipeRead, PipeWrite, Evidence));
    return true;
}

#endif
