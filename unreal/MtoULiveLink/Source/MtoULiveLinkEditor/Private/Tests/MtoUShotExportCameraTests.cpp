// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "Tests/MtoUShotExportTestShake.h"

#include "Camera/CameraActor.h"
#include "EngineUtils.h"

UMtoUShotExportTestShake::UMtoUShotExportTestShake(const FObjectInitializer& ObjectInitializer)
    : Super(ObjectInitializer)
{
    SetRootShakePattern(CreateDefaultSubobject<UMtoUShotExportTestShakePattern>(TEXT("Pattern")));
}

void UMtoUShotExportTestShakePattern::GetShakePatternInfoImpl(FCameraShakeInfo& OutInfo) const
{
    OutInfo.Duration = FCameraShakeDuration(1.0f);
}

void UMtoUShotExportTestShakePattern::ScrubShakePatternImpl(const FCameraShakePatternScrubParams& Params,
    FCameraShakePatternUpdateResult& OutResult)
{
    OutResult.Location.Y = 12.0f;
    OutResult.Rotation.Roll = 2.0f;
    OutResult.FOV = 3.0f;
}

FMovieSceneDynamicBindingResolveResult UMtoUShotExportTestDirector::FindTaggedCamera() const
{
    FMovieSceneDynamicBindingResolveResult Result;
    for (TActorIterator<ACameraActor> It(GetWorld()); It; ++It)
    {
        if (It->ActorHasTag(TEXT("MtoUTestDynamicCamera")))
        {
            Result.Objects.Add(*It);
        }
    }
    return Result;
}

UMtoUShotExportTestSequence::UMtoUShotExportTestSequence(const FObjectInitializer& ObjectInitializer)
    : Super(ObjectInitializer)
{
    DirectorClass = UMtoUShotExportTestDirector::StaticClass();
}

#if WITH_DEV_AUTOMATION_TESTS

#include "MtoUSequenceCameraSampler.h"

#include "Bindings/MovieSceneReplaceableDirectorBlueprintBinding.h"
#include "Bindings/MovieSceneSpawnableActorBinding.h"
#include "Camera/CameraComponent.h"
#include "Camera/CameraShakeSourceActor.h"
#include "Camera/CameraShakeSourceComponent.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "CineCameraActor.h"
#include "CineCameraComponent.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/Selection.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "ISequencer.h"
#include "ISequencerModule.h"
#include "LevelSequence.h"
#include "LevelSequenceSpawnRegister.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/LevelSequenceEditorSpawnRegister.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "MovieScene.h"
#include "MovieSceneBindingReferences.h"
#include "MovieScenePossessable.h"
#include "MovieSceneSpawnable.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Sections/MovieSceneCinematicShotSection.h"
#include "Sections/MovieSceneFloatSection.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Tracks/MovieSceneCameraCutTrack.h"
#include "Tracks/MovieSceneCameraShakeSourceShakeTrack.h"
#include "Tracks/MovieSceneCameraShakeTrack.h"
#include "Tracks/MovieSceneCinematicShotTrack.h"
#include "Tracks/MovieSceneFloatTrack.h"
#include "Tracks/MovieSceneSpawnTrack.h"

namespace
{
struct FShotTestWorld
{
    UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
    UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/MtoUShotCameraTests/%s"),
        *FGuid::NewGuid().ToString(EGuidFormats::Digits)));

    FShotTestWorld()
    {
        GEngine->CreateNewWorldContext(EWorldType::EditorPreview).SetCurrentWorld(World);
    }

    ~FShotTestWorld()
    {
        World->DestroyWorld(false);
        GEngine->DestroyWorldContext(World);
    }

    ULevelSequence& MakeSequence(FName Name, FFrameRate TickRate, int32 Start, int32 End,
        UClass* SequenceClass = ULevelSequence::StaticClass()) const
    {
        ULevelSequence* Sequence = NewObject<ULevelSequence>(Package, SequenceClass, Name);
        Sequence->Initialize();
        UMovieScene& Scene = *Sequence->GetMovieScene();
        Scene.SetTickResolutionDirectly(TickRate);
        Scene.SetDisplayRate(FFrameRate(24000, 1001));
        Scene.SetPlaybackRange(TRange<FFrameNumber>(FFrameNumber(Start), FFrameNumber(End)));
        return *Sequence;
    }
};

FGuid Bind(ULevelSequence& Sequence, UObject& Object, UObject& Context)
{
    const FGuid Id = Sequence.GetMovieScene()->AddPossessable(Object.GetName(), Object.GetClass());
    Sequence.BindPossessableObject(Id, Object, &Context);
    return Id;
}

UMovieSceneCameraCutSection& AddCut(ULevelSequence& Sequence, FGuid CameraId, int32 Start, int32 End)
{
    UMovieScene& Scene = *Sequence.GetMovieScene();
    UMovieSceneCameraCutTrack* Track = Cast<UMovieSceneCameraCutTrack>(Scene.GetCameraCutTrack());
    if (!Track)
    {
        Track = CastChecked<UMovieSceneCameraCutTrack>(Scene.AddCameraCutTrack(UMovieSceneCameraCutTrack::StaticClass()));
    }
    UMovieSceneCameraCutSection* Section = CastChecked<UMovieSceneCameraCutSection>(Track->CreateNewSection());
    Section->SetCameraGuid(CameraId);
    Section->SetRange(TRange<FFrameNumber>(FFrameNumber(Start), FFrameNumber(End)));
    Track->AddSection(*Section);
    return *Section;
}

UMovieSceneCinematicShotSection& AddShot(UMovieSceneCinematicShotTrack& Track, ULevelSequence& Sequence,
    int32 Start, int32 Duration, const TCHAR* Label)
{
    UMovieSceneCinematicShotSection* Section = CastChecked<UMovieSceneCinematicShotSection>(
        Track.AddSequence(&Sequence, FFrameNumber(Start), Duration));
    Section->SetShotDisplayName(Label);
    return *Section;
}

void AddParentMotion(ULevelSequence& Sequence, FGuid Binding)
{
    UMovieScene3DTransformTrack* Track = Sequence.GetMovieScene()->AddTrack<UMovieScene3DTransformTrack>(Binding);
    UMovieScene3DTransformSection* Section = CastChecked<UMovieScene3DTransformSection>(Track->CreateNewSection());
    Section->SetRange(TRange<FFrameNumber>::All());
    FMovieSceneDoubleChannel* X = Section->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
    X->AddLinearKey(FFrameNumber(1250), 100.0);
    X->AddLinearKey(FFrameNumber(2251), 200.0);
    Track->AddSection(*Section);
}

void AddFocalMotion(ULevelSequence& Sequence, FGuid Binding)
{
    UMovieSceneFloatTrack* Track = Sequence.GetMovieScene()->AddTrack<UMovieSceneFloatTrack>(Binding);
    Track->SetPropertyNameAndPath(TEXT("CurrentFocalLength"), TEXT("CurrentFocalLength"));
    UMovieSceneFloatSection* Section = CastChecked<UMovieSceneFloatSection>(Track->CreateNewSection());
    Section->SetRange(TRange<FFrameNumber>::All());
    Section->GetChannel().AddLinearKey(FFrameNumber(1250), 40.0f);
    Section->GetChannel().AddLinearKey(FFrameNumber(2251), 60.0f);
    Track->AddSection(*Section);
}

FString CutId(const FString& SectionPath, const UMovieSceneCameraCutSection& Cut, const FGuid& Binding)
{
    return FString::Printf(TEXT("%s/%s:%s"), *SectionPath, *Cut.GetName(), *Binding.ToString());
}

const FIntPoint Canvas(1920, 1080);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoUShotExportCamerasTest, "MtoULiveLinkEditor.ShotExport.Cameras",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotExportCamerasTest::RunTest(const FString& Parameters)
{
    FShotTestWorld Fixture;
    UWorld& World = *Fixture.World;
    ACameraActor* Plain = World.SpawnActor<ACameraActor>();
    Plain->SetActorLabel(TEXT("Reused"));
    Plain->GetCameraComponent()->AspectRatio = 1.5f;
    Plain->GetCameraComponent()->SetFieldOfView(60.0f);
    Plain->GetCameraComponent()->bConstrainAspectRatio = false;

    AActor* Parent = World.SpawnActor<AActor>();
    USceneComponent* RootComponent = NewObject<USceneComponent>(Parent, TEXT("AnimatedParent"));
    Parent->SetRootComponent(RootComponent);
    RootComponent->RegisterComponent();
    Parent->SetActorLocation(FVector(22.0, 0.0, 0.0));
    ACineCameraActor* Cine = World.SpawnActor<ACineCameraActor>();
    Cine->SetActorLabel(TEXT("Animated"));
    Cine->AttachToActor(Parent, FAttachmentTransformRules::KeepRelativeTransform);
    Cine->SetActorRelativeLocation(FVector(10.0, 0.0, 0.0));
    UCineCameraComponent* Lens = Cine->GetCineCameraComponent();
    Lens->Filmback.SensorWidth = 36.0f;
    Lens->Filmback.SensorHeight = 24.0f;
    Lens->LensSettings.SqueezeFactor = 2.0f;
    Lens->CropSettings.AspectRatio = 2.0f;
    Lens->SetCurrentFocalLength(28.0f);
    Lens->SetCurrentAperture(2.8f);
    Lens->FocusSettings.FocusMethod = ECameraFocusMethod::Manual;
    Lens->FocusSettings.ManualFocusDistance = 700.0f;
    Lens->bConstrainAspectRatio = true;
    Lens->bOverride_CustomNearClippingPlane = true;
    Lens->CustomNearClippingPlane = 50.0f;

    ULevelSequence& Leaf = Fixture.MakeSequence(TEXT("Leaf"), FFrameRate(12000, 1), 1000, 9600);
    const FGuid CineId = Bind(Leaf, *Cine, World);
    const FGuid LensId = Bind(Leaf, *Lens, *Cine);
    Leaf.GetMovieScene()->FindPossessable(LensId)->SetParent(CineId, Leaf.GetMovieScene());
    AddParentMotion(Leaf, Bind(Leaf, *Parent, World));
    AddFocalMotion(Leaf, LensId);
    UMovieSceneCameraShakeTrack* Shake = Leaf.GetMovieScene()->AddTrack<UMovieSceneCameraShakeTrack>(CineId);
    Shake->AddNewCameraShake(FFrameNumber(1000), UMtoUShotExportTestShake::StaticClass());
    const UMovieSceneCameraCutSection& LeafCut = AddCut(Leaf, CineId, 1000, 9600);

    ULevelSequence& Mid = Fixture.MakeSequence(TEXT("Mid"), FFrameRate(48000, 1), 0, 8000);
    UMovieSceneCinematicShotTrack* MidTrack = Mid.GetMovieScene()->AddTrack<UMovieSceneCinematicShotTrack>();
    UMovieSceneCinematicShotSection& LeafInstance = AddShot(*MidTrack, Leaf, 0, 8000, TEXT("Camera Move"));
    LeafInstance.Parameters.StartFrameOffset = FFrameNumber(250);
    LeafInstance.Parameters.TimeScale = FMovieSceneTimeWarpVariant(2.0);

    ULevelSequence& Root = Fixture.MakeSequence(TEXT("Root"), FFrameRate(24000, 1), -500, 6500);
    const FGuid PlainId = Bind(Root, *Plain, World);
    UMovieSceneCameraCutSection& RootFirst = AddCut(Root, PlainId, -500, 4004);
    UMovieSceneCameraCutSection& RootSecond = AddCut(Root, PlainId, 4004, 6500);
    UMovieSceneCinematicShotTrack* RootTrack = Root.GetMovieScene()->AddTrack<UMovieSceneCinematicShotTrack>();
    UMovieSceneCinematicShotSection& FirstInstance = AddShot(*RootTrack, Mid, 2002, 2002, TEXT("Pass A"));
    UMovieSceneCinematicShotSection& SecondInstance = AddShot(*RootTrack, Mid, 5005, 1495, TEXT("Pass B"));

    FSequencerInitParams Init;
    Init.RootSequence = &Root;
    Init.PlaybackContext.BindLambda([&World]() -> UObject* { return &World; });
    Init.ViewParams.UniqueName = TEXT("MtoUShotExportCameraTests");
    Init.SpawnRegister = MakeShared<FLevelSequenceSpawnRegister>();
    TSharedRef<ISequencer> Sequencer = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer"))
        .CreateSequencer(Init);
    ON_SCOPE_EXIT { Sequencer->Close(); };
    Sequencer->SetGlobalTime(FFrameTime(FFrameNumber(1001)));
    Sequencer->SelectSection(&RootSecond);
    Sequencer->SetPlaybackStatus(EMovieScenePlayerStatus::Playing);
    const FQualifiedFrameTime TimeBefore = Sequencer->GetGlobalTime();
    const TWeakObjectPtr<UCameraComponent> CameraBefore = Sequencer->GetLastEvaluatedCameraCut();
    TArray<UMovieSceneSection*> SectionsBefore;
    Sequencer->GetSelectedSections(SectionsBefore);
    const int32 ActorSelectionBefore = GEditor->GetSelectedActors()->Num();
    Fixture.Package->SetDirtyFlag(false);
    World.GetPackage()->SetDirtyFlag(false);
    const FTransform ParentBefore = Parent->GetActorTransform();
    const FTransform CineBefore = Cine->GetActorTransform();
    const float FocalBefore = Lens->CurrentFocalLength;
    const int32 ActorsBefore = World.GetActorCount();
    const FGuid RootSignature = Root.GetSignature();
    const FGuid MidSignature = Mid.GetSignature();
    const FGuid LeafSignature = Leaf.GetSignature();

    FMtoUShotPackageError Error;
    double DefaultAspect = 0.0;
    TestTrue(TEXT("default aspect comes from the first evaluated camera"),
        FMtoUSequenceCameraSampler::GetDefaultAspectRatio(*Sequencer, DefaultAspect, Error));
    TestNearlyEqual(TEXT("the default camera aspect"), DefaultAspect, 1.5, 1e-6);

    FMtoUShotPackageData Package;
    if (!FMtoUSequenceCameraSampler::SampleSequenceRange(*Sequencer, Canvas, Package, Error))
    {
        AddError(FString::Printf(TEXT("%s %s"), *Error.Code, *Error.Detail));
        return false;
    }
    TestEqual(TEXT("original edit time"), Sequencer->GetGlobalTime().Time, TimeBefore.Time);
    TestEqual(TEXT("original playback state"), Sequencer->GetPlaybackStatus(), EMovieScenePlayerStatus::Playing);
    TestTrue(TEXT("original cut camera"), Sequencer->GetLastEvaluatedCameraCut() == CameraBefore);
    TArray<UMovieSceneSection*> SectionsAfter;
    Sequencer->GetSelectedSections(SectionsAfter);
    TestTrue(TEXT("original section selection"), SectionsBefore == SectionsAfter && SectionsBefore.Contains(&RootSecond));
    TestEqual(TEXT("original actor selection count"), GEditor->GetSelectedActors()->Num(), ActorSelectionBefore);
    TestFalse(TEXT("sequence package remains clean"), Fixture.Package->IsDirty());
    TestFalse(TEXT("level package remains clean"), World.GetPackage()->IsDirty());
    TestTrue(TEXT("source sequence signatures unchanged"), Root.GetSignature() == RootSignature
        && Mid.GetSignature() == MidSignature && Leaf.GetSignature() == LeafSignature);
    TestTrue(TEXT("parent and camera return to their original transforms"),
        Parent->GetActorTransform().Equals(ParentBefore) && Cine->GetActorTransform().Equals(CineBefore));
    TestEqual(TEXT("the source camera focal length is restored"), Lens->CurrentFocalLength, FocalBefore);
    TestEqual(TEXT("no extra actors in the source world"), World.GetActorCount(), ActorsBefore);

    if (!TestEqual(TEXT("whole fractional playback range"), Package.Frames.Num(), 7)
        || !TestEqual(TEXT("root cuts and repeated nested instances"), Package.Shots.Num(), 4))
    {
        return false;
    }
    TestEqual(TEXT("fractional display rate numerator"), Package.Source.DisplayRate.Numerator, 24000);
    TestEqual(TEXT("fractional display rate denominator"), Package.Source.DisplayRate.Denominator, 1001);
    TestEqual(TEXT("first included display frame"), Package.Frames[0].DisplayFrame, 0);
    TestEqual(TEXT("last included display frame"), Package.Frames[6].DisplayFrame, 6);
    const FString FirstRootId = CutId(TEXT("root"), RootFirst, PlainId);
    const FString SecondRootId = CutId(TEXT("root"), RootSecond, PlainId);
    const FString FirstNestedId = CutId(
        FirstInstance.GetPathNameInMovieScene() + TEXT("/") + LeafInstance.GetPathNameInMovieScene(), LeafCut, CineId);
    const FString SecondNestedId = CutId(
        SecondInstance.GetPathNameInMovieScene() + TEXT("/") + LeafInstance.GetPathNameInMovieScene(), LeafCut, CineId);
    const FString ExpectedIds[] = {FirstRootId, FirstRootId, FirstNestedId, FirstNestedId,
        SecondRootId, SecondNestedId, SecondNestedId};
    for (int32 Index = 0; Index < Package.Frames.Num(); ++Index)
    {
        TestEqual(FString::Printf(TEXT("evaluated cut on frame %d"), Index),
            Package.Frames[Index].ShotId, ExpectedIds[Index]);
    }
    TestEqual(TEXT("reused actor name remains the same"), Package.Shots[0].CameraName, Package.Shots[2].CameraName);
    TestEqual(TEXT("nested shot label"), Package.Shots[1].DisplayName, FString(TEXT("Camera Move")));
    const FMtoUShotFrame& First = Package.Frames[2];
    const FMtoUShotFrame& Next = Package.Frames[3];
    TestNearlyEqual(TEXT("parent's first animated location"), First.Camera.LocationCm.X, 110.0, 0.1);
    TestNearlyEqual(TEXT("parent's second animated location"), Next.Camera.LocationCm.X, 210.0, 0.1);
    TestTrue(TEXT("actual shake enters world view"), FMath::Abs(First.Camera.LocationCm.Y) > 5.0
        && FMath::Abs(First.Camera.Right.Z) > 0.01);
    TestNearlyEqual(TEXT("focal length at offset child time"), First.Camera.FocalLengthMm, 40.0, 0.01);
    TestNearlyEqual(TEXT("focal length after changed speed and tick rate"), Next.Camera.FocalLengthMm, 60.0, 0.01);
    TestTrue(TEXT("repeated child time resets per instance"),
        Package.Frames[5].Camera.LocationCm.Equals(First.Camera.LocationCm, 0.1));
    TestNearlyEqual(TEXT("cropped sensor width before desqueeze"), First.Camera.SensorWidthMm, 24.0, 0.001);
    TestNearlyEqual(TEXT("sensor height"), First.Camera.SensorHeightMm, 24.0, 0.001);
    TestNearlyEqual(TEXT("anamorphic squeeze"), First.Camera.SqueezeFactor, 2.0, 0.001);
    TestNearlyEqual(TEXT("evaluated f-stop"), First.Camera.FStop, 2.8, 0.001);
    TestNearlyEqual(TEXT("evaluated focus distance"), First.Camera.FocusDistanceCm, 700.0, 0.001);
    TestNearlyEqual(TEXT("custom near clipping"), First.Camera.NearClipCm, 50.0, 0.001);
    TestFalse(TEXT("perspective far clipping left unbounded"), First.Camera.FarClipCm.IsSet());
    TestEqual(TEXT("constrained aperture"), First.Gate.ApertureResolution, FIntPoint(1920, 960));
    TestTrue(TEXT("letterbox approximation"), Package.Approximations.Contains(TEXT("constrained_letterbox")));
    TestTrue(TEXT("camera shake approximation"), Package.Approximations.Contains(TEXT("camera_shake")));
    TestNearlyEqual(TEXT("ordinary perspective camera equivalent sensor"), Package.Frames[0].Camera.SensorWidthMm,
        36.0, 0.001);
    TestNearlyEqual(TEXT("ordinary perspective camera equivalent focal length"),
        Package.Frames[0].Camera.FocalLengthMm, 18.0 / FMath::Tan(UE_PI / 6.0), 0.001);

    // Read the real open Sequencer separately, after all unchanged-state
    // assertions. Native viewport evaluation is the source of this oracle.
    Sequencer->SetPlaybackStatus(EMovieScenePlayerStatus::Stopped);
    for (const FMtoUShotFrame& Frame : Package.Frames)
    {
        Sequencer->SetGlobalTime(FFrameNumber(Frame.DisplayFrame * 1001));
        Sequencer->ForceEvaluate();
        UCameraComponent* Native = Sequencer->GetLastEvaluatedCameraCut().Get();
        if (!TestNotNull(TEXT("native Sequencer resolves a camera"), Native))
        {
            return false;
        }
        FMinimalViewInfo View;
        Native->GetCameraView(0.0f, View);
        TestTrue(FString::Printf(TEXT("world location agrees with Sequencer on frame %d"), Frame.DisplayFrame),
            Frame.Camera.LocationCm.Equals(View.Location, 0.01));
        TestTrue(FString::Printf(TEXT("shake rotation agrees with Sequencer on frame %d"), Frame.DisplayFrame),
            Frame.Camera.Right.Equals(View.Rotation.RotateVector(FVector::RightVector), 0.001));
        if (const UCineCameraComponent* NativeLens = Cast<UCineCameraComponent>(Native))
        {
            TestNearlyEqual(TEXT("focal animation agrees with Sequencer"), Frame.Camera.FocalLengthMm,
                static_cast<double>(NativeLens->CurrentFocalLength), 0.01);
        }
    }

    const FString Directory = FPaths::CreateTempFilename(*FPaths::ProjectSavedDir(), TEXT("MtoUShotExportCameras"), TEXT(""));
    ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Directory, false, true); };
    FString Json;
    FMtoUShotPackageData Reloaded;
    if (!TestTrue(TEXT("write actual camera package"), FMtoUShotPackage::Write(Directory, Package,
            [](const FString&, FString&) { return false; }, Error))
        || !TestTrue(TEXT("read written shot_package.json"),
            FFileHelper::LoadFileToString(Json, *(Directory / TEXT("shot_package.json"))))
        || !TestTrue(TEXT("validate the written JSON"), FMtoUShotPackage::Parse(Json, Reloaded, Error)))
    {
        AddError(FString::Printf(TEXT("%s %s"), *Error.Code, *Error.Detail));
        return false;
    }
    TestEqual(TEXT("the active cut survives write and read"), Reloaded.Frames[2].ShotId, FirstNestedId);
    TestEqual(TEXT("the checksums are populated"), Reloaded.Source.ShotsDigest.Len(), 64);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoUShotExportCameraStartingStateTest, "MtoULiveLinkEditor.ShotExport.CameraStartingState",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotExportCameraStartingStateTest::RunTest(const FString& Parameters)
{
    FShotTestWorld Fixture;
    UWorld& World = *Fixture.World;
    ACineCameraActor* Camera = World.SpawnActor<ACineCameraActor>();
    UCineCameraComponent* Lens = Camera->GetCineCameraComponent();
    Camera->SetActorLocation(FVector(12.0, 3.0, 4.0));
    Lens->SetCurrentFocalLength(35.0f);

    ULevelSequence& Root = Fixture.MakeSequence(TEXT("Root"), FFrameRate(24000, 1), 0, 6006);
    const FGuid CameraId = Bind(Root, *Camera, World);
    UMovieSceneCameraCutSection& CutSection = AddCut(Root, CameraId, 0, 6006);
    ULevelSequence& Child = Fixture.MakeSequence(TEXT("Child"), FFrameRate(24000, 1), 0, 2002);
    const FGuid ChildCameraId = Bind(Child, *Camera, World);
    const FGuid ChildLensId = Bind(Child, *Lens, *Camera);
    Child.GetMovieScene()->FindPossessable(ChildLensId)->SetParent(ChildCameraId, Child.GetMovieScene());
    auto* Focal = Child.GetMovieScene()->AddTrack<UMovieSceneFloatTrack>(ChildLensId);
    Focal->SetPropertyNameAndPath(TEXT("CurrentFocalLength"), TEXT("CurrentFocalLength"));
    auto* FocalSection = CastChecked<UMovieSceneFloatSection>(Focal->CreateNewSection());
    FocalSection->SetRange(TRange<FFrameNumber>::All());
    FocalSection->SetCompletionMode(EMovieSceneCompletionMode::RestoreState);
    FocalSection->GetChannel().SetDefault(85.0f);
    Focal->AddSection(*FocalSection);
    auto* Transform = Child.GetMovieScene()->AddTrack<UMovieScene3DTransformTrack>(ChildCameraId);
    auto* TransformSection = CastChecked<UMovieScene3DTransformSection>(Transform->CreateNewSection());
    TransformSection->SetRange(TRange<FFrameNumber>::All());
    TransformSection->SetCompletionMode(EMovieSceneCompletionMode::RestoreState);
    TransformSection->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0)->SetDefault(94.0);
    Transform->AddSection(*TransformSection);
    AddShot(*Root.GetMovieScene()->AddTrack<UMovieSceneCinematicShotTrack>(), Child, 3003, 2002, TEXT("Lens and truck"));

    ACineCameraActor* OtherCamera = World.SpawnActor<ACineCameraActor>();
    UCineCameraComponent* OtherLens = OtherCamera->GetCineCameraComponent();
    const FGuid OtherCameraId = Bind(Root, *OtherCamera, World);
    const FGuid OtherLensId = Bind(Root, *OtherLens, *OtherCamera);
    Root.GetMovieScene()->FindPossessable(OtherLensId)->SetParent(OtherCameraId, Root.GetMovieScene());
    auto* RetainedFocal = Root.GetMovieScene()->AddTrack<UMovieSceneFloatTrack>(OtherLensId);
    RetainedFocal->SetPropertyNameAndPath(TEXT("CurrentFocalLength"), TEXT("CurrentFocalLength"));
    auto* RetainedSection = CastChecked<UMovieSceneFloatSection>(RetainedFocal->CreateNewSection());
    RetainedSection->SetRange(TRange<FFrameNumber>(FFrameNumber(0), FFrameNumber(1001)));
    RetainedSection->SetCompletionMode(EMovieSceneCompletionMode::KeepState);
    RetainedSection->GetChannel().SetDefault(70.0f);
    RetainedFocal->AddSection(*RetainedSection);
    auto* ActiveAperture = Root.GetMovieScene()->AddTrack<UMovieSceneFloatTrack>(OtherLensId);
    ActiveAperture->SetPropertyNameAndPath(TEXT("CurrentAperture"), TEXT("CurrentAperture"));
    auto* ApertureSection = CastChecked<UMovieSceneFloatSection>(ActiveAperture->CreateNewSection());
    ApertureSection->SetRange(TRange<FFrameNumber>(FFrameNumber(3003), FFrameNumber(6006)));
    ApertureSection->SetCompletionMode(EMovieSceneCompletionMode::RestoreState);
    ApertureSection->GetChannel().SetDefault(8.0f);
    ActiveAperture->AddSection(*ApertureSection);

    FSequencerInitParams Init;
    Init.RootSequence = &Root;
    Init.PlaybackContext.BindLambda([&World]() -> UObject* { return &World; });
    Init.ViewParams.UniqueName = TEXT("MtoUShotExportCameraStartingStateTests");
    Init.SpawnRegister = MakeShared<FLevelSequenceSpawnRegister>();
    TSharedRef<ISequencer> Sequencer = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer"))
        .CreateSequencer(Init);
    ON_SCOPE_EXIT { Sequencer->Close(); };
    const auto GoTo = [&](int32 DisplayFrame)
    {
        Sequencer->SetGlobalTime(FFrameNumber(DisplayFrame * 1001));
        Sequencer->ForceEvaluate();
    };

    GoTo(0);
    GoTo(4);
    TestNearlyEqual(TEXT("native lens keeps a completed animation value"), OtherLens->CurrentFocalLength, 70.0f);
    TestNearlyEqual(TEXT("the same lens has active aperture animation"), OtherLens->CurrentAperture, 8.0f);
    TestNearlyEqual(TEXT("native lens at the late playhead"), Lens->CurrentFocalLength, 85.0f);
    TestNearlyEqual(TEXT("native X at the late playhead"), Camera->GetActorLocation().X, 94.0);
    Lens->SetCurrentAperture(5.6f);
    World.GetPackage()->MarkPackageDirty();
    Fixture.Package->SetDirtyFlag(false);

    FString LateDigest;
    for (const int32 Start : {4, 1})
    {
        GoTo(Start);
        const FQualifiedFrameTime Time = Sequencer->GetGlobalTime();
        const auto Status = Sequencer->GetPlaybackStatus();
        const auto Cut = Sequencer->GetLastEvaluatedCameraCut();
        const FVector Location = Camera->GetActorLocation();
        const float FocalLength = Lens->CurrentFocalLength;
        const float OtherAperture = OtherLens->CurrentAperture;
        FMtoUShotPackageData Exported;
        FMtoUShotPackageError Error;
        if (!FMtoUSequenceCameraSampler::SampleSequenceRange(*Sequencer, Canvas, Exported, Error))
        {
            AddError(FString::Printf(TEXT("%s %s"), *Error.Code, *Error.Detail));
            return false;
        }
        TestEqual(TEXT("playhead restored"), Sequencer->GetGlobalTime().Time, Time.Time);
        TestEqual(TEXT("playback status restored"), Sequencer->GetPlaybackStatus(), Status);
        TestTrue(TEXT("active editor cut restored"), Sequencer->GetLastEvaluatedCameraCut() == Cut);
        TestEqual(TEXT("live focal length restored"), Lens->CurrentFocalLength, FocalLength);
        TestEqual(TEXT("live position restored"), Camera->GetActorLocation(), Location);
        TestEqual(TEXT("unsaved aperture edit preserved"), Lens->CurrentAperture, 5.6f);
        TestNearlyEqual(TEXT("completed Keep State value preserved"), OtherLens->CurrentFocalLength, 70.0f);
        TestEqual(TEXT("aperture on the same lens preserved"), OtherLens->CurrentAperture, OtherAperture);
        TestTrue(TEXT("level keeps its unsaved edit"), World.GetPackage()->IsDirty());
        TestFalse(TEXT("sequence package stays clean"), Fixture.Package->IsDirty());

        for (const FMtoUShotFrame& Frame : Exported.Frames)
        {
            GoTo(Frame.DisplayFrame);
            const UCineCameraComponent* Native = Cast<UCineCameraComponent>(Sequencer->GetLastEvaluatedCameraCut().Get());
            if (!TestTrue(TEXT("native Sequencer resolves the level camera"), Native == Lens))
            {
                return false;
            }
            const FString AtFrame = FString::Printf(TEXT(" (started %d, frame %d)"), Start, Frame.DisplayFrame);
            TestNearlyEqual(TEXT("focal length matches native Sequencer") + AtFrame, Frame.Camera.FocalLengthMm,
                static_cast<double>(Native->CurrentFocalLength));
            TestTrue(TEXT("location matches native Sequencer") + AtFrame,
                Frame.Camera.LocationCm.Equals(Native->GetComponentLocation(), 0.001));
            TestNearlyEqual(TEXT("export includes unsaved aperture") + AtFrame, Frame.Camera.FStop, 5.6, 0.001);
        }

        const FString Directory = FPaths::CreateTempFilename(*FPaths::ProjectSavedDir(), TEXT("MtoUShotStartingState"), TEXT(""));
        ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Directory, false, true); };
        FString Json;
        FMtoUShotPackageData Reloaded;
        if (!FMtoUShotPackage::Write(Directory, Exported, [](const FString&, FString&) { return false; }, Error)
            || !FFileHelper::LoadFileToString(Json, *(Directory / TEXT("shot_package.json")))
            || !FMtoUShotPackage::Parse(Json, Reloaded, Error))
        {
            AddError(FString::Printf(TEXT("Unable to reload the exported package: %s %s"), *Error.Code, *Error.Detail));
            return false;
        }
        if (Start == 4)
        {
            LateDigest = Reloaded.Source.ShotsDigest;
        }
        else
        {
            TestEqual(TEXT("camera fingerprint independent of the editor playhead"), Reloaded.Source.ShotsDigest, LateDigest);
        }
    }
    CutSection.SetRange(TRange<FFrameNumber>(FFrameNumber(0), FFrameNumber(5005)));
    GoTo(0);
    GoTo(4);
    TestNearlyEqual(TEXT("native focal length stays at Keep State before failed export"), OtherLens->CurrentFocalLength, 70.0f);
    FMtoUShotPackageData FailedPackage;
    FMtoUShotPackageError Error;
    TestFalse(TEXT("a later cut gap makes export fail"), FMtoUSequenceCameraSampler::SampleSequenceRange(
        *Sequencer, Canvas, FailedPackage, Error));
    TestEqual(TEXT("missing frame diagnostic"), Error.Code, FString(TEXT("SHOT_EXPORT_UNCOVERED_FRAMES")));
    TestEqual(TEXT("failed export leaves the original playhead"), Sequencer->GetGlobalTime().Time, FFrameTime(4004));
    TestNearlyEqual(TEXT("failed export restores the active focal length"), Lens->CurrentFocalLength, 85.0f);
    TestNearlyEqual(TEXT("failed export restores the active position"), Camera->GetActorLocation().X, 94.0);
    TestNearlyEqual(TEXT("failed export preserves the unsaved aperture"), Lens->CurrentAperture, 5.6f);
    TestNearlyEqual(TEXT("failed export preserves completed focal length"), OtherLens->CurrentFocalLength, 70.0f);
    TestNearlyEqual(TEXT("failed export preserves active aperture on the same lens"), OtherLens->CurrentAperture, 8.0f);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoUShotExportCameraShakeSourceTest, "MtoULiveLinkEditor.ShotExport.CameraShakeSource",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotExportCameraShakeSourceTest::RunTest(const FString& Parameters)
{
    FShotTestWorld Fixture;
    UWorld& World = *Fixture.World;
    ACameraActor* Camera = World.SpawnActor<ACameraActor>();
    ACameraShakeSourceActor* Source = World.SpawnActor<ACameraShakeSourceActor>();
    UCameraShakeSourceComponent* Component = Source->GetCameraShakeSourceComponent();
    const FFrameRate Rate(24000, 1);
    ULevelSequence& Root = Fixture.MakeSequence(TEXT("Root"), Rate, 0, 4004);
    AddCut(Root, Bind(Root, *Camera, World), 0, 4004);
    ULevelSequence& Mid = Fixture.MakeSequence(TEXT("Mid"), Rate, 0, 2002);
    ULevelSequence& Leaf = Fixture.MakeSequence(TEXT("Leaf"), Rate, 0, 1001);
    UMovieSceneCinematicShotSection& NestedShot = AddShot(
        *Mid.GetMovieScene()->AddTrack<UMovieSceneCinematicShotTrack>(), Leaf, 1001, 1001, TEXT("Leaf"));
    UMovieSceneCinematicShotSection& OuterShot = AddShot(
        *Root.GetMovieScene()->AddTrack<UMovieSceneCinematicShotTrack>(), Mid, 1001, 2002, TEXT("Mid"));

    const auto AddSourceTrack = [&](ULevelSequence& Sequence)
    {
        const FGuid SourceId = Bind(Sequence, *Source, World);
        const FGuid ComponentId = Bind(Sequence, *Component, *Source);
        Sequence.GetMovieScene()->FindPossessable(ComponentId)->SetParent(SourceId, Sequence.GetMovieScene());
        auto* Track = Sequence.GetMovieScene()->AddTrack<UMovieSceneCameraShakeSourceShakeTrack>(ComponentId);
        Track->AddNewCameraShake(FFrameNumber(0), UMtoUShotExportTestShake::StaticClass(), false);
    };
    const auto CheckExport = [&](const TCHAR* Label, bool bExpectedShake)
    {
        FMtoUShotPackageData Package;
        FMtoUShotPackageError Error;
        if (!FMtoUSequenceCameraSampler::SampleSequenceRange(Root, World, Canvas, Package, Error))
        {
            AddError(FString::Printf(TEXT("%s: %s %s"), Label, *Error.Code, *Error.Detail));
            return;
        }
        TestEqual(Label, Package.Approximations.Contains(TEXT("camera_shake")), bExpectedShake);
        for (const FMtoUShotFrame& Frame : Package.Frames)
        {
            TestTrue(TEXT("level shake source does not offset the camera component"),
                Frame.Camera.LocationCm.Equals(Camera->GetActorLocation(), 0.001)
                && Frame.Camera.Right.Equals(Camera->GetActorRightVector(), 0.001));
        }
    };

    AddSourceTrack(Leaf);
    CheckExport(TEXT("a nested shake source is reported while its root cut stays active"), true);
    NestedShot.SetIsActive(false);
    CheckExport(TEXT("a muted nested shot does not contribute a shake warning"), false);
    NestedShot.SetIsActive(true);
    OuterShot.SetRange(TRange<FFrameNumber>(FFrameNumber(5005), FFrameNumber(7007)));
    CheckExport(TEXT("a nested shot outside the export range does not contribute a shake warning"), false);
    AddSourceTrack(Root);
    CheckExport(TEXT("a root-level shake source is reported without offsetting the camera"), true);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoUShotExportCameraProjectionTest, "MtoULiveLinkEditor.ShotExport.CameraProjection",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotExportCameraProjectionTest::RunTest(const FString& Parameters)
{
    FShotTestWorld Fixture;
    ACameraActor* Actor = Fixture.World->SpawnActor<ACameraActor>();
    UCameraComponent* Camera = Actor->GetCameraComponent();
    Camera->AspectRatio = 2.0f;
    Camera->SetFieldOfView(90.0f);
    Camera->bConstrainAspectRatio = false;
    Camera->SetWorldLocation(FVector(20.0, 40.0, -30.0));
    Camera->SetWorldRotation(FRotator(23.0, -130.0, 15.0));
    ULevelSequence& Sequence = Fixture.MakeSequence(TEXT("Projection"), FFrameRate(24000, 1), 0, 1001);
    AddCut(Sequence, Bind(Sequence, *Actor, *Fixture.World), 0, 1001);

    const struct { EAspectRatioAxisConstraint Axis; const TCHAR* Name; FIntPoint Size; bool bUseX; } Cases[] = {
        {AspectRatio_MaintainXFOV, TEXT("MaintainXFOV"), FIntPoint(900, 1600), true},
        {AspectRatio_MaintainYFOV, TEXT("MaintainYFOV"), FIntPoint(1600, 900), false},
        {AspectRatio_MajorAxisFOV, TEXT("MaintainMajorAxisFOV"), FIntPoint(900, 1600), false},
        {AspectRatio_MajorAxisFOV, TEXT("MaintainMajorAxisFOV"), FIntPoint(1600, 900), true},
    };
    for (const auto& Case : Cases)
    {
        Camera->bOverrideAspectRatioAxisConstraint = true;
        Camera->AspectRatioAxisConstraint = Case.Axis;
        FMtoUShotPackageData Package;
        FMtoUShotPackageError Error;
        if (!FMtoUSequenceCameraSampler::SampleSequenceRange(Sequence, *Fixture.World, Case.Size, Package, Error))
        {
            AddError(FString::Printf(TEXT("%s %s"), *Error.Code, *Error.Detail));
            return false;
        }
        const FMtoUShotFrame& Frame = Package.Frames[0];
        TestEqual(TEXT("recorded camera constraint"), Frame.Camera.AspectAxisConstraint, FString(Case.Name));
        TestEqual(TEXT("unconstrained aperture fills output"), Frame.Gate.ApertureResolution, Case.Size);
        const double CanvasAspect = static_cast<double>(Case.Size.X) / Case.Size.Y;
        const double HalfWidthAtDepth = Case.bUseX ? 500.0 : 250.0 * CanvasAspect;
        const double HalfHeightAtDepth = Case.bUseX ? 500.0 / CanvasAspect : 250.0;
        const FVector Location = Camera->GetComponentLocation();
        const FRotator Rotation = Camera->GetComponentRotation();
        for (const FMtoUShotCheckpoint& Point : Frame.Checkpoints)
        {
            const FVector Local = Rotation.UnrotateVector(Point.WorldCm - Location);
            TestNearlyEqual(TEXT("checkpoint lies at specified depth"), Local.X, 500.0, 0.001);
            TestNearlyEqual(TEXT("UE horizontal projection"), Local.Y / HalfWidthAtDepth, Point.Ndc.X, 0.0001);
            TestNearlyEqual(TEXT("UE vertical projection"), Local.Z / HalfHeightAtDepth, Point.Ndc.Y, 0.0001);
        }
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoUShotExportCameraFailuresTest, "MtoULiveLinkEditor.ShotExport.CameraFailures",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotExportCameraFailuresTest::RunTest(const FString& Parameters)
{
    FShotTestWorld Fixture;
    ULevelSequence& Sequence = Fixture.MakeSequence(TEXT("Failure"), FFrameRate(24000, 1), 0, 3003);
    FMtoUShotPackageData Package;
    FMtoUShotPackageError Error;
    TestFalse(TEXT("no cut is rejected"),
        FMtoUSequenceCameraSampler::SampleSequenceRange(Sequence, *Fixture.World, Canvas, Package, Error));
    TestEqual(TEXT("no cut code"), Error.Code, FString(TEXT("SHOT_EXPORT_NO_CAMERA_CUT")));

    ACameraActor* Camera = Fixture.World->SpawnActor<ACameraActor>();
    const FGuid Id = Bind(Sequence, *Camera, *Fixture.World);
    UMovieSceneCameraCutSection& Opening = AddCut(Sequence, Id, 0, 1001);
    AddCut(Sequence, Id, 2002, 3003);

    FSequencerInitParams Init;
    Init.RootSequence = &Sequence;
    Init.PlaybackContext.BindLambda([&Fixture]() -> UObject* { return Fixture.World; });
    Init.ViewParams.UniqueName = TEXT("MtoUShotExportFailureTests");
    TSharedRef<ISequencer> Sequencer = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer"))
        .CreateSequencer(Init);
    ON_SCOPE_EXIT { Sequencer->Close(); };
    Sequencer->SetGlobalTime(FFrameNumber(2002));
    Sequencer->SelectSection(&Opening);
    Fixture.Package->SetDirtyFlag(false);
    TestFalse(TEXT("a gap following a valid cut cannot reuse its camera"),
        FMtoUSequenceCameraSampler::SampleSequenceRange(*Sequencer, Canvas, Package, Error));
    TestEqual(TEXT("gap code"), Error.Code, FString(TEXT("SHOT_EXPORT_UNCOVERED_FRAMES")));
    TestEqual(TEXT("uncovered display frame"), Error.Detail, FString(TEXT("1")));
    TestTrue(TEXT("no partial output on rejection"), Package.Frames.IsEmpty());
    TestEqual(TEXT("playhead stays at its original frame after a failure"),
        Sequencer->GetGlobalTime().Time, FFrameTime(FFrameNumber(2002)));
    TArray<UMovieSceneSection*> Sections;
    Sequencer->GetSelectedSections(Sections);
    TestTrue(TEXT("selection remains after a failure"), Sections.Contains(&Opening));
    TestFalse(TEXT("sequence stays clean on failure"), Fixture.Package->IsDirty());

    Camera->GetCameraComponent()->SetProjectionMode(ECameraProjectionMode::Orthographic);
    TestFalse(TEXT("orthographic camera is rejected"),
        FMtoUSequenceCameraSampler::SampleSequenceRange(*Sequencer, Canvas, Package, Error));
    TestEqual(TEXT("orthographic code"), Error.Code, FString(TEXT("SHOT_EXPORT_ORTHOGRAPHIC_CAMERA")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoUShotExportSpawnableTest, "MtoULiveLinkEditor.ShotExport.CameraSpawnable",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotExportSpawnableTest::RunTest(const FString& Parameters)
{
    FShotTestWorld Fixture;
    ULevelSequence& Sequence = Fixture.MakeSequence(TEXT("Spawnable"), FFrameRate(24000, 1), 0, 2002);
    UMovieScene& Scene = *Sequence.GetMovieScene();
    const FVector TemplateLocation(40.0, 70.0, 100.0);
    ACameraActor* Camera = Fixture.World->SpawnActor<ACameraActor>(TemplateLocation, FRotator::ZeroRotator);
    const FGuid Id = Scene.AddSpawnable(TEXT("Temporary Camera"), *Camera);
    const FMovieSceneSpawnable* Spawnable = Scene.FindSpawnable(Id);
    if (!TestNotNull(TEXT("camera spawnable template"), Spawnable))
    {
        return false;
    }
    const ACameraActor* ObjectTemplate = CastChecked<ACameraActor>(Spawnable->GetObjectTemplate());
    UMovieSceneSpawnTrack* SpawnTrack = Scene.AddTrack<UMovieSceneSpawnTrack>(Id);
    SpawnTrack->AddSection(*SpawnTrack->CreateNewSection());
    AddCut(Sequence, Id, 0, 1001);
    ACameraActor* Second = Fixture.World->SpawnActor<ACameraActor>();
    AddCut(Sequence, Bind(Sequence, *Second, *Fixture.World), 1001, 2002);

    FSequencerInitParams Init;
    Init.RootSequence = &Sequence;
    Init.PlaybackContext.BindLambda([&Fixture]() -> UObject* { return Fixture.World; });
    Init.ViewParams.UniqueName = TEXT("MtoUShotExportSpawnableTests");
    const TSharedRef<FLevelSequenceEditorSpawnRegister> Register = MakeShared<FLevelSequenceEditorSpawnRegister>();
    Init.SpawnRegister = Register;
    TSharedRef<ISequencer> Sequencer = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer"))
        .CreateSequencer(Init);
    Register->SetSequencer(Sequencer);
    ON_SCOPE_EXIT { Sequencer->Close(); };
    Sequencer->ForceEvaluate();
    ACameraActor* InEditor = Cast<ACameraActor>(Register->FindSpawnedObject(Id, MovieSceneSequenceID::Root, 0).Get());
    if (!TestNotNull(TEXT("editor has its own spawned camera"), InEditor))
    {
        return false;
    }
    InEditor->Modify();
    const FVector UnsavedLocation(80.0, 110.0, 120.0);
    InEditor->SetActorLocation(UnsavedLocation);
    Fixture.Package->SetDirtyFlag(false);
    const FGuid Signature = Sequence.GetSignature();

    FMtoUShotPackageData Package;
    FMtoUShotPackageError Error;
    if (!FMtoUSequenceCameraSampler::SampleSequenceRange(*Sequencer, Canvas, Package, Error))
    {
        AddError(FString::Printf(TEXT("%s %s"), *Error.Code, *Error.Detail));
        return false;
    }
    TestFalse(TEXT("the original sequence was not dirtied"), Fixture.Package->IsDirty());
    TestEqual(TEXT("the original sequence signature was not changed"), Sequence.GetSignature(), Signature);
    TestTrue(TEXT("the editor spawnable is still alive"),
        Register->FindSpawnedObject(Id, MovieSceneSequenceID::Root, 0).Get() == InEditor);
    TestTrue(TEXT("the editor spawnable still holds its unsaved edit"), InEditor->GetActorLocation().Equals(UnsavedLocation));
    TestTrue(TEXT("the camera template was not overwritten"), ObjectTemplate->GetActorLocation().Equals(TemplateLocation));
    TestTrue(TEXT("offline evaluation includes the unsaved static camera edit"),
        Package.Frames[0].Camera.LocationCm.Equals(UnsavedLocation));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FMtoUShotExportDynamicCameraTest, "MtoULiveLinkEditor.ShotExport.CameraDynamicBinding",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotExportDynamicCameraTest::RunTest(const FString& Parameters)
{
    FShotTestWorld Fixture;
    ACameraActor* Camera = Fixture.World->SpawnActor<ACameraActor>(FVector(150.0, -20.0, 40.0), FRotator(5.0, 20.0, 0.0));
    Camera->Tags.Add(TEXT("MtoUTestDynamicCamera"));
    ULevelSequence& Sequence = Fixture.MakeSequence(TEXT("DynamicCamera"), FFrameRate(24000, 1), 0, 1001,
        UMtoUShotExportTestSequence::StaticClass());
    UMovieScene& Scene = *Sequence.GetMovieScene();
    const FGuid BindingId = Scene.AddPossessable(TEXT("Resolve at evaluation"), ACameraActor::StaticClass());
    UMovieSceneReplaceableDirectorBlueprintBinding* Binding = NewObject<UMovieSceneReplaceableDirectorBlueprintBinding>(&Scene);
    Binding->DynamicBinding.Function = UMtoUShotExportTestDirector::StaticClass()->FindFunctionByName(
        GET_FUNCTION_NAME_CHECKED(UMtoUShotExportTestDirector, FindTaggedCamera));
    static_cast<UMovieSceneSequence&>(Sequence).GetBindingReferences()->AddBinding(BindingId, Binding);
    AddCut(Sequence, BindingId, 0, 1001);

    FSequencerInitParams Init;
    Init.RootSequence = &Sequence;
    Init.PlaybackContext.BindLambda([&Fixture]() -> UObject* { return Fixture.World; });
    Init.ViewParams.UniqueName = TEXT("MtoUShotExportDynamicTests");
    TSharedRef<ISequencer> Sequencer = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer"))
        .CreateSequencer(Init);
    ON_SCOPE_EXIT { Sequencer->Close(); };
    Sequencer->ForceEvaluate();
    UCameraComponent* Native = Sequencer->GetLastEvaluatedCameraCut().Get();
    if (!TestTrue(TEXT("native Sequencer finds the tagged camera from the binding endpoint"),
        Native == Camera->GetCameraComponent()))
    {
        return false;
    }
    Fixture.Package->SetDirtyFlag(false);
    FMinimalViewInfo NativeView;
    Native->GetCameraView(0.0f, NativeView);
    const int32 ActorsBefore = Fixture.World->GetActorCount();
    FMtoUShotPackageData Package;
    FMtoUShotPackageError Error;
    if (!FMtoUSequenceCameraSampler::SampleSequenceRange(*Sequencer, Canvas, Package, Error))
    {
        AddError(FString::Printf(TEXT("%s %s"), *Error.Code, *Error.Detail));
        return false;
    }
    TestTrue(TEXT("export binds to the same real actor as Sequencer"), Package.Frames[0].Camera.LocationCm.Equals(NativeView.Location));
    TestEqual(TEXT("no extra actors in the source world"), Fixture.World->GetActorCount(), ActorsBefore);
    TestFalse(TEXT("dynamic binding leaves the original sequence clean"), Fixture.Package->IsDirty());
    TestTrue(TEXT("dynamic binding leaves the original actor alive"), IsValid(Camera));
    return true;
}

#endif
