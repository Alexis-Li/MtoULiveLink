// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS
#include "MtoUGuiAcceptance.h"
#include "MtoUPoseEvidence.h"
#include "MtoUEditorPoseTest.h"
#include "MtoULinkage.h"
#include "MtoULiveLinkBinding.h"
#include "MtoURealtimeMetrics.h"

#include "Camera/CameraComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Editor.h"
#include "Engine/SceneCapture2D.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "Evaluation/MovieSceneSequenceHierarchy.h"
#include "FileHelpers.h"
#include "LevelSequence.h"
#include "LevelSequenceActor.h"
#include "LevelSequencePlayer.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "MovieScene.h"
#include "ReferenceSkeleton.h"
#include "MovieSceneBinding.h"
#include "MovieScenePossessable.h"
#include "MovieSceneSpawnable.h"
#include "UObject/StrongObjectPtr.h"

#include <limits>

namespace
{
using MtoUGuiAcceptance::ReadJsonFile;
using MtoUGuiAcceptance::WriteJsonFile;

TArray<TSharedPtr<FJsonValue>> Numbers(std::initializer_list<double> Values)
{
    TArray<TSharedPtr<FJsonValue>> Result;
    for (double Value : Values)
    {
        Result.Add(MakeShared<FJsonValueNumber>(Value));
    }
    return Result;
}

bool TryReadVector(const FJsonObject& Object, const TCHAR* Key, FVector& Out)
{
    const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
    double Components[3];
    constexpr int32 ComponentCount = UE_ARRAY_COUNT(Components);
    if (!Object.TryGetArrayField(Key, Array) || Array->Num() != ComponentCount)
    {
        return false;
    }
    for (int32 Index = 0; Index < ComponentCount; ++Index)
    {
        const auto& Value = (*Array)[Index];
        if (!Value.IsValid() || Value->Type != EJson::Number
            || !Value->TryGetNumber(Components[Index]) || !FMath::IsFinite(Components[Index]))
        {
            return false;
        }
    }
    Out = FVector(Components[0], Components[1], Components[2]);
    return true;
}

bool ReadPlacement(FAutomationTestBase& Test, const FJsonObject& Fixture, const TCHAR* Key, FTransform& Out)
{
    const TSharedPtr<FJsonObject>* Object = nullptr;
    if (!Fixture.TryGetObjectField(Key, Object) || !Object->IsValid())
    {
        Test.AddError(FString::Printf(TEXT("Fixture field '%s' must be an object"), Key));
        return false;
    }
    FVector Location = FVector::ZeroVector;
    FVector Rotation = FVector::ZeroVector;
    if (!Test.AddErrorIfFalse(TryReadVector(**Object, TEXT("location_cm"), Location),
            FString::Printf(TEXT("Fixture field '%s.location_cm' must contain exactly three finite numbers"), Key))
        || !Test.AddErrorIfFalse(TryReadVector(**Object, TEXT("pitch_yaw_roll"), Rotation),
            FString::Printf(TEXT("Fixture field '%s.pitch_yaw_roll' must contain exactly three finite numbers"), Key)))
    {
        return false;
    }
    Out = FTransform(FRotator(Rotation.X, Rotation.Y, Rotation.Z), Location);
    return true;
}

TSharedRef<FJsonObject> TransformRecord(const FTransform& Transform)
{
    auto Object = MakeShared<FJsonObject>();
    const FVector Position = Transform.GetTranslation(), Scale = Transform.GetScale3D();
    const FQuat Rotation = Transform.GetRotation();
    Object->SetArrayField(TEXT("position_cm"), Numbers({Position.X, Position.Y, Position.Z}));
    Object->SetArrayField(TEXT("rotation_xyzw"), Numbers({Rotation.X, Rotation.Y, Rotation.Z, Rotation.W}));
    Object->SetArrayField(TEXT("scale"), Numbers({Scale.X, Scale.Y, Scale.Z}));
    return Object;
}

double Angle(const FQuat& A, const FQuat& B)
{
    return FMath::RadiansToDegrees(A.AngularDistance(B));
}

struct FPose
{
    TMap<FName, FTransform> Bones;
    TSharedPtr<FJsonObject> Record;
};

struct FSample
{
    int32 SequenceFrame = 0;
    double MayaFrame = 0;
    bool bMoveBinding = false;
    bool bPicture = false;
    FPose Native, Live;
};

class FWorldAlignmentCommand : public IAutomationLatentCommand
{
public:
    FWorldAlignmentCommand(FAutomationTestBase& InTest, FString InPath)
        : Test(InTest), FixturePath(MoveTemp(InPath)) {}

    ~FWorldAlignmentCommand() override
    {
        Driver.Terminate();
        if (Player.IsValid())
        {
            Player->RestoreState();
        }
        for (AActor* Temporary : {static_cast<AActor*>(LiveActor.Get()), static_cast<AActor*>(PlayerActor.Get())})
        {
            if (IsValid(Temporary))
            {
                Temporary->Destroy(false, false);
            }
        }
    }

    bool Update() override
    {
        if (Steps.IsEmpty() && !Prepare())
        {
            return true;
        }
        if (const auto& Maya = Driver.Poll())
        {
            const TArray<TSharedPtr<FJsonValue>>* Errors = nullptr;
            if (Maya->TryGetArrayField(TEXT("errors"), Errors) && !Errors->IsEmpty())
            {
                for (const auto& Error : *Errors)
                {
                    Test.AddError(TEXT("Maya: ") + Error->AsString());
                }
                return Finish();
            }
        }
        if (!Steps.IsValidIndex(Step) || bAbort)
        {
            return Finish();
        }
        const double Now = FPlatformTime::Seconds();
        if (StepStart == 0)
        {
            StepStart = Now;
            Test.AddInfo(Steps[Step].Name);
        }
        if (Now - StepStart > Steps[Step].Timeout)
        {
            Test.AddError(TEXT("Timed out: ") + Steps[Step].Name);
            return Finish();
        }
        if (Steps[Step].Run())
        {
            ++Step;
            StepStart = 0;
            WaitUntil = 0;
            CommandId = -1;
        }
        return false;
    }

private:
    struct FStep
    {
        FString Name;
        double Timeout;
        TFunction<bool()> Run;
    };

    void Add(FString Name, double Timeout, TFunction<bool()> Run)
    {
        Steps.Add({MoveTemp(Name), Timeout, MoveTemp(Run)});
    }

    bool Abort(const FString& Reason)
    {
        Test.AddError(Reason);
        bAbort = true;
        return true;
    }

    bool Prepare()
    {
        Fixture = ReadJsonFile(FixturePath);
        if (!Test.TestTrue(TEXT("Read the WorldAlignment fixture"), Fixture.IsValid()))
        {
            return false;
        }
        if (!ReadPlacement(Test, *Fixture, TEXT("placement"), InitialPlacement)
            || !ReadPlacement(Test, *Fixture, TEXT("moved_placement"), MovedPlacement)
            || (Fixture->HasField(TEXT("camera")) && !ReadPlacement(Test, *Fixture, TEXT("camera"), FixedCameraView.Emplace())))
        {
            return false;
        }
        EvidenceDir = Fixture->GetStringField(TEXT("evidence"));
        const auto Maya = Fixture->GetObjectField(TEXT("maya"));
        bPoseEvidence = MtoUPoseEvidence::IsEnabled(*Fixture);
        Maya->SetBoolField(TEXT("pose_evidence"), bPoseEvidence);
        const auto& Frames = Fixture->GetArrayField(TEXT("frames"));
        const auto& Joints = Maya->GetArrayField(TEXT("oracle_joints"));
        if (!Test.TestTrue(TEXT("Use a new evidence directory with at least three frames and landmarks"),
                !EvidenceDir.IsEmpty() && !IFileManager::Get().DirectoryExists(*EvidenceDir)
                && Frames.Num() >= 3 && Joints.Num() >= 3)
            || !Test.TestFalse(TEXT("The source animation is used without fixture keys or attribute edits"),
                Maya->HasField(TEXT("keyed_joints")) || Maya->HasField(TEXT("keyed_morphs"))
                || Maya->HasField(TEXT("initial_edits")) || Maya->HasField(TEXT("legacy_display"))))
        {
            return false;
        }
        IFileManager::Get().MakeDirectory(*EvidenceDir, true);
        for (const auto& Value : Joints)
        {
            Landmarks.Add(FName(*Value->AsString()));
        }
        Root = FName(*Fixture->GetStringField(TEXT("root_bone")));
        int32 MovementCount = 0;
        for (const auto& Value : Frames)
        {
            const auto Row = Value->AsObject();
            FSample& Sample = Samples.AddDefaulted_GetRef();
            Sample.SequenceFrame = static_cast<int32>(Row->GetNumberField(TEXT("sequence")));
            Sample.MayaFrame = Row->GetNumberField(TEXT("maya"));
            Row->TryGetBoolField(TEXT("move_binding"), Sample.bMoveBinding);
            Row->TryGetBoolField(TEXT("picture"), Sample.bPicture);
            MovementCount += Sample.bMoveBinding ? 1 : 0;
        }
        if (!Test.TestTrue(TEXT("The root is a landmark"), Landmarks.Contains(Root))
            || !Test.TestEqual(TEXT("Move the Binding once while Maya is stopped"), MovementCount, 1))
        {
            return false;
        }

        Add(TEXT("Open the original map and native sequence"), 120, [this]() { return OpenReference(); });
        for (int32 Index = 0; Index < Samples.Num(); ++Index)
        {
            Add(FString::Printf(TEXT("Read original Sequencer frame %d"), Samples[Index].SequenceFrame), 30,
                [this, Index]() { return CaptureReference(Samples[Index]); });
        }
        Add(TEXT("Confirm that native Sequencer actually changed the displayed pose"), 30, [this]()
        {
            for (const FSample& Sample : Samples)
            {
                for (FName Bone : Landmarks)
                {
                    const FTransform& Start = Samples[0].Native.Bones[Bone];
                    const FTransform& Pose = Sample.Native.Bones[Bone];
                    if (FVector::Distance(Start.GetLocation(), Pose.GetLocation()) > 0.1
                        || Angle(Start.GetRotation(), Pose.GetRotation()) > 0.5)
                    {
                        return true;
                    }
                }
            }
            return Abort(TEXT("The selected fixed frames showed no native character motion"));
        });
        Add(TEXT("Spawn the transient Binding at a different placement"), 30, [this]() { return SpawnBinding(); });
        Add(TEXT("Open Maya and connect through its real panel"), 30, [this, Maya]()
        {
            return Driver.Start(Test, Maya, EvidenceDir) || Abort(TEXT("Maya did not start"));
        });
        Add(TEXT("Wait for the first applied real-time pose"), 600, [this]()
        {
            const auto Maya = Driver.GetResult();
            const TArray<TSharedPtr<FJsonValue>>* Connections = nullptr;
            if (Maya.IsValid() && Maya->TryGetArrayField(TEXT("connections"), Connections) && !Connections->IsEmpty())
            {
                const auto Latest = Connections->Last()->AsObject();
                FString Code, Message;
                if (Latest->TryGetStringField(TEXT("code"), Code) && !Code.IsEmpty()
                    && Code != TEXT("BLENDSHAPE_MISMATCH") && !Latest->GetBoolField(TEXT("open")))
                {
                    Latest->TryGetStringField(TEXT("status"), Message);
                    return Abort(TEXT("Maya's native connection was rejected: ") + Code + TEXT(" / ") + Message);
                }
            }
            bool bConnected = false;
            return Maya.IsValid() && Maya->TryGetBoolField(TEXT("connected"), bConnected)
                && bConnected && MtoUActorIsConnected(*LiveActor) && Applied() > 0;
        });
        for (int32 Index = 0; Index < Samples.Num(); ++Index)
        {
            Add(FString::Printf(TEXT("Compare live display at Sequencer frame %d"), Samples[Index].SequenceFrame), 45,
                [this, Index]() { return CompareLive(Index); });
            if (bPoseEvidence)
            {
                Add(FString::Printf(TEXT("Export all pose rows at frame %d"), Samples[Index].SequenceFrame), 45,
                    [this, Index]() { return ExportLive(Samples[Index]); });
            }
            if (Samples[Index].bMoveBinding)
            {
                Add(TEXT("Move and rotate the Binding while holding the same pose"), 15,
                    [this, Index]() { return CompareAfterMove(Index); });
            }
        }
        Add(TEXT("Close the Maya test window"), 60, [this]()
        {
            if (CommandId < 0)
            {
                CommandId = Driver.Send(TEXT("quit"));
            }
            return !Driver.IsRunning();
        });
        return true;
    }


    bool OpenReference()
    {
        UWorld* World = UEditorLoadingAndSavingUtils::LoadMap(Fixture->GetStringField(TEXT("level")));
        ULevelSequence* Sequence = LoadObject<ULevelSequence>(nullptr, *Fixture->GetStringField(TEXT("sequence")));
        if (!World || !Sequence)
        {
            return Abort(TEXT("The original map or sequence did not load"));
        }
        ReferenceWorld = World;
        FString BindingPath, ComponentName;
        Fixture->TryGetStringField(TEXT("binding_sequence"), BindingPath);
        Fixture->TryGetStringField(TEXT("reference_component"), ComponentName);
        ReferenceComponentName = FName(*ComponentName);
        ULevelSequence* BindingSequence = BindingPath.IsEmpty() ? Sequence : LoadObject<ULevelSequence>(nullptr, *BindingPath);
        if (!BindingSequence)
        {
            return Abort(TEXT("The original binding sequence did not load"));
        }
        const FString Name = Fixture->GetStringField(TEXT("reference_binding"));
        int32 Matches = 0;
        UMovieScene* Scene = BindingSequence->GetMovieScene();
        for (const FMovieSceneBinding& OriginalBinding : AsConst(*Scene).GetBindings())
        {
            const FGuid& Id = OriginalBinding.GetObjectGuid();
            const FMovieScenePossessable* Possessable = Scene->FindPossessable(Id);
            const FMovieSceneSpawnable* Spawnable = Scene->FindSpawnable(Id);
            if (Id.ToString() == Name || (Possessable && Possessable->GetName() == Name)
                || (Spawnable && Spawnable->GetName() == Name))
            {
                ReferenceBinding = Id;
                ++Matches;
            }
        }
        if (Matches != 1)
        {
            return Abort(TEXT("The original character binding must resolve to one original object ID"));
        }
        OriginalSequence = Sequence;
        OriginalBindingSequence = BindingSequence;
        FMovieSceneSequencePlaybackSettings Settings;
        Settings.FinishCompletionStateOverride = EMovieSceneCompletionModeOverride::ForceRestoreState;
        ALevelSequenceActor* SpawnedPlayer = nullptr;
        Player = ULevelSequencePlayer::CreateLevelSequencePlayer(World, Sequence, Settings, SpawnedPlayer);
        PlayerActor = SpawnedPlayer;
        if (!Player.IsValid())
        {
            return Abort(TEXT("The original Sequence Player did not start"));
        }
        DisplayRate = Sequence->GetMovieScene()->GetDisplayRate();
        if (BindingSequence != Sequence)
        {
            FString SectionPath;
            Fixture->TryGetStringField(TEXT("sequence_instance_section_path"), SectionPath);
            const FMovieSceneSequenceHierarchy* Hierarchy = Player->GetEvaluationTemplate().GetHierarchy();
            Matches = 0;
            if (Hierarchy)
            {
                for (const auto& Sub : Hierarchy->AllSubSequenceData())
                {
                    if (Sub.Value.GetSequence() == BindingSequence
                        && (SectionPath.IsEmpty() || Sub.Value.SectionPath.ToString() == SectionPath))
                    {
                        ReferenceSequenceId = Sub.Key;
                        ++Matches;
                    }
                }
            }
            if (Matches != 1)
            {
                return Abort(TEXT("Identify exactly one compiled instance of the original subsequence"));
            }
        }
        return true;
    }

    void SetSequenceFrame(int32 Frame)
    {
        Player->SetPlaybackPosition(FMovieSceneSequencePlaybackParams(FFrameTime(FFrameNumber(Frame)),
            EUpdatePositionMethod::Scrub));
    }

    USkeletalMeshComponent* ResolveOriginal() const
    {
        USkeletalMeshComponent* Found = nullptr;
        for (const auto& Object : Player->FindBoundObjects(ReferenceBinding, ReferenceSequenceId))
        {
            TArray<USkeletalMeshComponent*> Components;
            if (USkeletalMeshComponent* Mesh = Cast<USkeletalMeshComponent>(Object.Get()))
            {
                Components.Add(Mesh);
            }
            else if (AActor* Actor = Cast<AActor>(Object.Get()))
            {
                Actor->GetComponents(Components);
            }
            for (USkeletalMeshComponent* Component : Components)
            {
                if (Component->GetBoneIndex(Root) != INDEX_NONE
                    && (ReferenceComponentName.IsNone() || Component->GetFName() == ReferenceComponentName))
                {
                    if (Found)
                    {
                        return nullptr;
                    }
                    Found = Component;
                }
            }
        }
        return Found;
    }

    bool CaptureReference(FSample& Sample)
    {
        if (WaitUntil == 0)
        {
            SetSequenceFrame(Sample.SequenceFrame);
            WaitUntil = FPlatformTime::Seconds() + 0.3;
            return false;
        }
        if (FPlatformTime::Seconds() < WaitUntil)
        {
            return false;
        }
        USkeletalMeshComponent* Original = ResolveOriginal();
        if (!Original)
        {
            return Abort(TEXT("The original sequence binding did not resolve to one skeletal display"));
        }
        // An off-screen actor in an editor world may skip the ordinary skeletal
        // tick. Finalize the original Sequencer playback pose at zero delta time.
        // Neither the animation instance's sequence positions nor its tracks change here.
        Original->HandleExistingParallelEvaluationTask(true, true);
        Original->TickAnimation(0.0f, false);
        Original->RefreshBoneTransforms();
        Original->FinalizeBoneTransform();
        Original->MarkRenderDynamicDataDirty();
        if (!ReadPose(*Original, Sample.Native))
        {
            return Abort(TEXT("The original display is missing fixed-frame landmarks"));
        }
        const auto Time = Player->GetCurrentTime();
        const double ObservedFrame = FFrameRate::TransformTime(Time.Time, Time.Rate, DisplayRate).AsDecimal();
        Test.TestTrue(TEXT("Native sequence holds the requested display frame"),
            FMath::IsNearlyEqual(ObservedFrame, static_cast<double>(Sample.SequenceFrame), 1e-4));
        Sample.Native.Record->SetNumberField(TEXT("observed_sequence_frame"), ObservedFrame);
        if (bPoseEvidence)
        {
            auto Row = MakeShared<FJsonObject>();
            Row->SetNumberField(TEXT("frame"), ObservedFrame);
            Row->SetObjectField(TEXT("display"), MtoUPoseEvidence::Component(*Original));
            WriteJsonFile(FPaths::Combine(EvidenceDir,
                FString::Printf(TEXT("ue-native-%d.json"), Sample.SequenceFrame)), Row);
        }
        NativeMesh = Original->GetSkeletalMeshAsset();
        if (Sample.bPicture)
        {
            Capture(*Original, Sample.SequenceFrame, TEXT("original"));
        }
        NativeRows.Add(MakeShared<FJsonValueObject>(Sample.Native.Record));
        return true;
    }

    bool SpawnBinding()
    {
        FString BindingPath;
        if (Fixture->TryGetStringField(TEXT("binding"), BindingPath))
        {
            Binding.Reset(LoadObject<UMtoULiveLinkBinding>(nullptr, *BindingPath));
        }
        else
        {
            Binding.Reset(NewObject<UMtoULiveLinkBinding>(GetTransientPackage()));
            Binding->SkeletalMesh = NativeMesh.Get();
        }
        if (!Binding.IsValid() || Binding->SkeletalMesh != NativeMesh.Get())
        {
            return Abort(TEXT("The live and native characters must use the same imported Driver mesh"));
        }
        FActorSpawnParameters Spawn;
        Spawn.ObjectFlags |= RF_Transient;
        LiveActor = ReferenceWorld->SpawnActor<AMtoULiveLinkActor>(AMtoULiveLinkActor::StaticClass(), InitialPlacement, Spawn);
        if (!LiveActor.IsValid())
        {
            return Abort(TEXT("The transient Binding Actor did not spawn"));
        }
        LiveActor->SetBinding(Binding.Get());
        Test.TestTrue(TEXT("The Binding starts away from the original display"),
            FVector::Distance(LiveActor->GetActorLocation(),
                Samples[0].Native.Bones[Root].GetLocation()) >= 100);
        Test.TestTrue(TEXT("The new Binding defaults to level world"),
            LiveActor->GetCharacterSpace() == EMtoUCharacterSpace::LevelWorld);
        FString Error;
        if (!MtoUPairLinkageTarget(*LiveActor, TEXT("character"), Error))
        {
            return Abort(TEXT("The transient Binding Actor did not pair: ") + Error);
        }
        return true;
    }

    const FMtoUAppliedDisplayGroup* DisplayedGroup() const
    {
        const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin();
        return Source && LiveActor.IsValid() && MtoUEditorPoseTest::UsesMayaPose(*LiveActor->GetSkeletalMeshComponent())
            ? Source->GetLastDisplayedSampleForTest(TEXT("character")) : nullptr;
    }

    uint64 Applied() const
    {
        const TOptional<FMtoURealtimeMetrics> Metrics = MtoUGetRealtimeMetrics(*LiveActor);
        return Metrics.IsSet() ? Metrics->Apply.Count : 0;
    }

    bool ReadPose(USkeletalMeshComponent& Component, FPose& Out)
    {
        if (!Component.GetSkeletalMeshAsset())
        {
            return false;
        }
        Out.Record = MakeShared<FJsonObject>();
        Out.Record->SetStringField(TEXT("mesh"), Component.GetSkeletalMeshAsset()->GetPathName());
        Out.Record->SetStringField(TEXT("component"), Component.GetPathName());
        Out.Record->SetObjectField(TEXT("component_world"), TransformRecord(Component.GetComponentTransform()));
        auto Bones = MakeShared<FJsonObject>();
        for (FName Bone : Landmarks)
        {
            if (Component.GetBoneIndex(Bone) == INDEX_NONE)
            {
                return false;
            }
            const FTransform Transform = Component.GetSocketTransform(Bone, RTS_World);
            Out.Bones.Add(Bone, Transform);
            Bones->SetObjectField(Bone.ToString(), TransformRecord(Transform));
        }
        Out.Record->SetObjectField(TEXT("bones"), Bones);
        return true;
    }

    bool CompareLive(int32 Index)
    {
        FSample& Sample = Samples[Index];
        if (CommandId < 0)
        {
            SetSequenceFrame(Sample.SequenceFrame);
            AppliedBefore = Applied();
            const auto Maya = Driver.GetResult();
            bAwaitApply = !Maya.IsValid()
                || !FMath::IsNearlyEqual(Maya->GetNumberField(TEXT("maya_time")), Sample.MayaFrame, 1e-4);
            auto Fields = MakeShared<FJsonObject>();
            Fields->SetNumberField(TEXT("frame"), Sample.MayaFrame);
            CommandId = Driver.Send(TEXT("time"), Fields);
            return false;
        }
        if (!Driver.Acked(CommandId))
        {
            return false;
        }
        const FMtoUAppliedDisplayGroup* Displayed = DisplayedGroup();
        if (!Displayed || (bAwaitApply && (Applied() <= AppliedBefore
            || !FMath::IsNearlyEqual(Displayed->Group.SampleTime, Sample.MayaFrame, 1e-4))))
        {
            return false;
        }
        if (!bSnapshotRequested)
        {
            bSnapshotRequested = true;
            CommandId = Driver.Send(TEXT("world_snapshot"));
            return false;
        }
        bSnapshotRequested = false;
        const auto Snapshot = Driver.GetResult()->GetObjectField(TEXT("world_snapshot"));
        if (!ReadPose(*LiveActor->GetSkeletalMeshComponent(), Sample.Live))
        {
            return Abort(TEXT("The live display is required to have every original landmark"));
        }
        Test.TestTrue(TEXT("Maya holds the mapped source frame"),
            FMath::IsNearlyEqual(Snapshot->GetNumberField(TEXT("time")), Sample.MayaFrame, 1e-4));
        if (Sample.bPicture)
        {
            Capture(*LiveActor->GetSkeletalMeshComponent(), Sample.SequenceFrame, TEXT("live"));
        }
        auto Record = MakeShared<FJsonObject>();
        Record->SetNumberField(TEXT("sequence_frame"), Sample.SequenceFrame);
        Record->SetNumberField(TEXT("maya_frame"), Sample.MayaFrame);
        Record->SetObjectField(TEXT("maya"), Snapshot);
        Record->SetObjectField(TEXT("native"), Sample.Native.Record);
        Record->SetObjectField(TEXT("live"), Sample.Live.Record);
        RecordActor(*Record);
        if (Index == 0)
        {
            FirstMaya = Snapshot;
            const FReferenceSkeleton& Reference = NativeMesh->GetRefSkeleton();
            Record->SetObjectField(TEXT("target_reference_root"), TransformRecord(
                Reference.GetRefBonePose()[Reference.FindBoneIndex(Root)]));
        }
        Measure(Sample, Snapshot, *Record);
        EvidenceRows.Add(MakeShared<FJsonValueObject>(Record));
        return true;
    }

    bool ExportLive(const FSample& Sample)
    {
        const FString Label = FString::Printf(TEXT("world-%d"), Sample.SequenceFrame);
        if (PoseEvidenceId < 0)
        {
            auto Fields = MakeShared<FJsonObject>();
            Fields->SetStringField(TEXT("name"), Label);
            PoseEvidenceId = Driver.Send(TEXT("pose_evidence"), Fields);
            return false;
        }
        if (!Driver.Acked(PoseEvidenceId))
        {
            return false;
        }
        PoseEvidenceId = -1;
        ExportLiveDisplay(Sample, Label);
        return true;
    }

    void ExportLiveDisplay(const FSample& Sample, const FString& Label)
    {
        auto Row = MakeShared<FJsonObject>();
        Row->SetNumberField(TEXT("frame"), Sample.MayaFrame);
        if (const FMtoUAppliedDisplayGroup* Displayed = DisplayedGroup())
        {
            Row->SetNumberField(TEXT("applied_maya_frame"), Displayed->Group.SampleTime);
            Row->SetNumberField(TEXT("display_engine_frame"), Displayed->EngineFrame);
        }
        auto Objects = MakeShared<FJsonObject>();
        Objects->SetObjectField(TEXT("character"), MtoUPoseEvidence::Actor(*LiveActor));
        Row->SetObjectField(TEXT("objects"), Objects);
        WriteJsonFile(FPaths::Combine(EvidenceDir, TEXT("ue-") + Label + TEXT(".json")), Row);
    }


    void RecordActor(FJsonObject& Record) const
    {
        Record.SetObjectField(TEXT("binding_actor_world"), TransformRecord(LiveActor->GetActorTransform()));
        Record.SetNumberField(TEXT("session_id"), MtoUGetLinkageView().Identity.SessionId);
        Record.SetNumberField(TEXT("apply_count"), Applied());
        Record.SetStringField(TEXT("mode"), UEnum::GetValueAsString(LiveActor->GetDisplayedCharacterSpace()));
    }

    void Measure(const FSample& Sample, const TSharedPtr<FJsonObject>& Snapshot, FJsonObject& Record)
    {
        auto Errors = MakeShared<FJsonObject>();
        for (FName Bone : Landmarks)
        {
            const auto& Native = Sample.Native.Bones[Bone];
            const auto& Live = Sample.Live.Bones[Bone];
            const auto Joints = Snapshot->GetObjectField(TEXT("joints"));
            const auto StartJoints = FirstMaya->GetObjectField(TEXT("joints"));
            const FString Name = Bone.ToString();
            if (!Joints->HasTypedField<EJson::Object>(Name) || !StartJoints->HasTypedField<EJson::Object>(Name))
            {
                Test.AddError(TEXT("The raw Maya snapshot is missing ") + Name);
                continue;
            }
            const auto Joint = Joints->GetObjectField(Name);
            FVector Maya;
            if (!TryReadVector(*Joint, TEXT("world"), Maya))
            {
                Test.AddError(FString::Printf(TEXT("Maya snapshot field 'joints.%s.world' must contain exactly three finite numbers"), *Name));
                continue;
            }
            const FVector Converted(Maya.X, Maya.Z, Maya.Y);
            FQuat MayaQ, MayaStartQ;
            if (!MtoUGuiAcceptance::MayaWorldRotation(Joint, FQuat::Identity, MayaQ)
                || !MtoUGuiAcceptance::MayaWorldRotation(StartJoints->GetObjectField(Name), FQuat::Identity, MayaStartQ))
            {
                Test.AddError(TEXT("Maya sent no world axes for ") + Name);
                continue;
            }

            const FQuat NativeQ = Native.GetRotation(), LiveQ = Live.GetRotation();
            const FQuat NativeChange = NativeQ * Samples[0].Native.Bones[Bone].GetRotation().Inverse();
            const FQuat LiveChange = LiveQ * Samples[0].Live.Bones[Bone].GetRotation().Inverse();
            const FQuat MayaChange = MayaQ * MayaStartQ.Inverse();
            auto Row = MakeShared<FJsonObject>();
            const FString Where = FString::Printf(TEXT("Frame %d %s"), Sample.SequenceFrame, *Name);
            const double Cm = Fixture->GetNumberField(TEXT("position_tolerance_cm"));
            const double Degrees = Fixture->GetNumberField(TEXT("rotation_tolerance_deg"));
            const auto MeasureError = [this, &Row, &Where](const TCHAR* Field, double Error, double Limit)
            {
                Row->SetNumberField(Field, Error);
                CheckError(Where, Field, Error, Limit);
            };
            MeasureError(TEXT("native_to_maya_cm"), FVector::Distance(Native.GetLocation(), Converted), Cm);
            MeasureError(TEXT("live_to_maya_cm"), FVector::Distance(Live.GetLocation(), Converted), Cm);
            MeasureError(TEXT("live_to_native_cm"), FVector::Distance(Live.GetLocation(), Native.GetLocation()), Cm);
            MeasureError(TEXT("native_to_maya_change_deg"), Angle(NativeChange, MayaChange), Degrees);
            MeasureError(TEXT("live_to_maya_change_deg"), Angle(LiveChange, MayaChange), Degrees);
            MeasureError(TEXT("live_to_native_change_deg"), Angle(LiveChange, NativeChange), Degrees);
            Row->SetNumberField(TEXT("native_to_maya_absolute_deg"), Angle(NativeQ, MayaQ));
            Row->SetNumberField(TEXT("live_to_maya_absolute_deg"), Angle(LiveQ, MayaQ));
            // Both Unreal displays use the same imported reference skeleton.
            MeasureError(TEXT("live_to_native_absolute_deg"), Angle(LiveQ, NativeQ), Degrees);
            Errors->SetObjectField(Name, Row);
        }
        Record.SetObjectField(TEXT("errors"), Errors);
    }

    void CheckError(const FString& Where, const TCHAR* Measurement, double Error, double Limit)
    {
        if (Error > Limit)
        {
            Test.AddError(FString::Printf(TEXT("%s: %s %.6f exceeds %.6f"), *Where, Measurement, Error, Limit));
        }
    }

    bool CompareAfterMove(int32 Index)
    {
        FSample& Sample = Samples[Index];
        if (WaitUntil == 0)
        {
            AppliedBefore = Applied();
            PoseBeforeMove = LiveActor->GetActorTransform();
            LiveActor->SetActorTransform(MovedPlacement);
            WaitUntil = FPlatformTime::Seconds() + 0.5;
            return false;
        }
        if (FPlatformTime::Seconds() < WaitUntil)
        {
            return false;
        }
        const FTransform Now = LiveActor->GetActorTransform();
        Test.TestTrue(TEXT("The Binding moved at least one metre and turned at least 20 degrees"),
            FVector::Distance(Now.GetLocation(), PoseBeforeMove.GetLocation()) >= 100
            && Angle(Now.GetRotation(), PoseBeforeMove.GetRotation()) >= 20);
        Test.TestEqual(TEXT("Moving the Binding did not require another applied Maya pose"), Applied(), AppliedBefore);
        const auto Maya = Driver.GetResult();
        Test.TestTrue(TEXT("Maya still holds the same frame"),
            Maya.IsValid() && FMath::IsNearlyEqual(Maya->GetNumberField(TEXT("maya_time")), Sample.MayaFrame, 1e-4));
        FPose Moved;
        if (!ReadPose(*LiveActor->GetSkeletalMeshComponent(), Moved))
        {
            return Abort(TEXT("The live skeletal display is missing after the Binding moves"));
        }
        for (FName Bone : Landmarks)
        {
            const auto& Before = Sample.Live.Bones[Bone];
            const auto& After = Moved.Bones[Bone];
            CheckError(Bone.ToString(), TEXT("world drift after moving Binding"),
                FVector::Distance(Before.GetLocation(), After.GetLocation()), 0.01);
            CheckError(Bone.ToString(), TEXT("rotation drift after moving Binding"),
                Angle(Before.GetRotation(), After.GetRotation()), 0.01);
        }
        if (Sample.bPicture)
        {
            Capture(*LiveActor->GetSkeletalMeshComponent(), Sample.SequenceFrame, TEXT("moved"));
        }
        if (bPoseEvidence)
        {
            ExportLiveDisplay(Sample, FString::Printf(TEXT("world-moved-%d"), Sample.SequenceFrame));
        }
        auto Record = MakeShared<FJsonObject>();
        Record->SetNumberField(TEXT("sequence_frame"), Sample.SequenceFrame);
        Record->SetObjectField(TEXT("binding_before"), TransformRecord(PoseBeforeMove));
        Record->SetObjectField(TEXT("live_after_move"), Moved.Record);
        RecordActor(*Record);
        EvidenceRows.Add(MakeShared<FJsonValueObject>(Record));
        return true;
    }

    bool Finish()
    {
        const auto Maya = Driver.GetResult();
        if (Maya.IsValid())
        {
            MtoUGuiAcceptance::CheckMayaDialogs(Test, Maya, {{TEXT("startup"), TEXT("BLENDSHAPE_MISMATCH")}},
                [this](const FString& Line) { Test.AddInfo(Line); });
        }
        for (ULevelSequence* Sequence : {OriginalSequence.Get(), OriginalBindingSequence.Get()})
        {
            if (Sequence)
            {
                Test.TestFalse(TEXT("The original sequence was never edited"), Sequence->GetOutermost()->IsDirty());
            }
        }
        auto Evidence = MakeShared<FJsonObject>();
        Evidence->SetArrayField(TEXT("native_before_mtou"), NativeRows);
        Evidence->SetArrayField(TEXT("comparison"), EvidenceRows);
        WriteJsonFile(FPaths::Combine(EvidenceDir, TEXT("world-alignment.json")), Evidence);
        return true;
    }

    void Capture(USkeletalMeshComponent& Display, int32 Frame, const TCHAR* Label);

    FAutomationTestBase& Test;
    FString FixturePath, EvidenceDir;
    TSharedPtr<FJsonObject> Fixture, FirstMaya;
    TArray<FSample> Samples;
    TArray<FStep> Steps;
    TSet<FName> Landmarks;
    TArray<TSharedPtr<FJsonValue>> NativeRows, EvidenceRows;
    FName Root, ReferenceComponentName;
    FGuid ReferenceBinding;
    FMovieSceneSequenceID ReferenceSequenceId = MovieSceneSequenceID::Root;
    FFrameRate DisplayRate;
    FTransform InitialPlacement, MovedPlacement, PoseBeforeMove;
    TOptional<FTransform> FixedCameraView;
    MtoUGuiAcceptance::FMayaGuiDriver Driver;
    TWeakObjectPtr<UWorld> ReferenceWorld;
    TWeakObjectPtr<ULevelSequence> OriginalSequence, OriginalBindingSequence;
    TWeakObjectPtr<ULevelSequencePlayer> Player;
    TWeakObjectPtr<ALevelSequenceActor> PlayerActor;
    TWeakObjectPtr<AMtoULiveLinkActor> LiveActor;
    TWeakObjectPtr<USkeletalMesh> NativeMesh;
    TStrongObjectPtr<UMtoULiveLinkBinding> Binding;
    int32 Step = 0, CommandId = -1, PoseEvidenceId = -1;
    double StepStart = 0, WaitUntil = 0;
    uint64 AppliedBefore = 0;
    bool bAbort = false, bSnapshotRequested = false, bAwaitApply = false, bPoseEvidence = false;
};

void FWorldAlignmentCommand::Capture(USkeletalMeshComponent& Display, int32 Frame, const TCHAR* Label)
{
    if (!FApp::CanEverRender())
    {
        Test.AddError(TEXT("Requested pictures require an editor launched with -RenderOffscreen, with rendering enabled"));
        return;
    }
    FTransform View;
    float FOV = 0.0f;
    if (FixedCameraView.IsSet())
    {
        View = FixedCameraView.GetValue();
        FOV = Fixture->GetObjectField(TEXT("camera"))->GetNumberField(TEXT("fov"));
    }
    else if (UCameraComponent* Camera = Player->GetActiveCameraComponent())
    {
        View = Camera->GetComponentTransform();
        FOV = Camera->FieldOfView;
    }
    else
    {
        Test.AddError(TEXT("Requested pictures require the original sequence camera or a fixed fixture camera"));
        return;
    }
    FActorSpawnParameters Spawn;
    Spawn.ObjectFlags = RF_Transient;
    ASceneCapture2D* Camera = ReferenceWorld->SpawnActor<ASceneCapture2D>(ASceneCapture2D::StaticClass(), View, Spawn);
    if (!Test.TestNotNull(TEXT("Create the evidence-only camera"), Camera))
    {
        return;
    }
    constexpr int32 Width = 720, Height = 480;
    auto* Capture = Camera->GetCaptureComponent2D();
    Capture->FOVAngle = FOV;
    Capture->CaptureSource = SCS_FinalColorLDR;
    Capture->PrimitiveRenderMode = ESceneCapturePrimitiveRenderMode::PRM_UseShowOnlyList;
    Capture->bCaptureEveryFrame = false;
    Capture->bCaptureOnMovement = false;
    Capture->ShowFlags.SetLighting(false);
    Capture->ShowFlags.SetMaterials(false);
    Capture->ShowFlags.SetPostProcessing(false);
    Capture->TextureTarget = NewObject<UTextureRenderTarget2D>(Camera);
    Capture->TextureTarget->ClearColor = FLinearColor::Black;
    Capture->TextureTarget->InitCustomFormat(Width, Height, PF_B8G8R8A8, false);
    Capture->TextureTarget->UpdateResourceImmediate(true);
    Capture->ShowOnlyComponent(&Display);
    Capture->CaptureScene();
    TArray<FColor> Image;
    auto* Resource = Capture->TextureTarget->GameThread_GetRenderTargetResource();
    if (Test.TestTrue(TEXT("Captured pixels of the displayed mesh"),
        Resource->ReadPixels(Image) && Image.Num() == Width * Height
        && Image.ContainsByPredicate([](FColor Pixel) { return Pixel.R > 16 || Pixel.G > 16 || Pixel.B > 16; })))
    {
        for (FColor& Pixel : Image)
        {
            Pixel.A = 255;
        }
        const FString Path = FPaths::Combine(EvidenceDir, FString::Printf(TEXT("view-%d-%s.png"), Frame, Label));
        Test.TestTrue(TEXT("Wrote the camera comparison picture"),
            FImageUtils::SaveImageByExtension(*Path, FImageView(Image.GetData(), Width, Height)));
    }
    Camera->Destroy(false, false);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUWorldAlignmentFixtureTest, "MtoULiveLink.Editor.WorldAlignmentFixture",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUWorldAlignmentFixtureTest::RunTest(const FString& Parameters)
{
    FJsonObject Fixture;
    const auto Camera = MakeShared<FJsonObject>();
    Fixture.SetObjectField(TEXT("camera"), Camera);
    Camera->SetArrayField(TEXT("location_cm"), Numbers({-300, 300, 200}));
    Camera->SetArrayField(TEXT("pitch_yaw_roll"), Numbers({-10, -30, 0}));

    FTransform Transform;
    TestTrue(TEXT("Read a fixture camera"), ReadPlacement(*this, Fixture, TEXT("camera"), Transform));
    TestEqual(TEXT("Camera location is unchanged"), Transform.GetLocation(), FVector(-300, 300, 200));
    TestTrue(TEXT("Camera rotation is unchanged"), Transform.Rotator().Equals(FRotator(-10, -30, 0)));

    AddExpectedErrorPlain(TEXT("Fixture field 'camera.location_cm' must contain exactly three finite numbers"),
        EAutomationExpectedErrorFlags::Exact, 3);
    Camera->SetArrayField(TEXT("location_cm"), Numbers({-300, 300}));
    TestFalse(TEXT("Reject a camera with a missing location component"), ReadPlacement(*this, Fixture, TEXT("camera"), Transform));
    Camera->SetArrayField(TEXT("location_cm"), Numbers({-300, 300, std::numeric_limits<double>::infinity()}));
    TestFalse(TEXT("Reject a camera with an infinite location component"), ReadPlacement(*this, Fixture, TEXT("camera"), Transform));
    TArray<TSharedPtr<FJsonValue>> StringLocation = Numbers({-300, 300});
    StringLocation.Add(MakeShared<FJsonValueString>(TEXT("200")));
    Camera->SetArrayField(TEXT("location_cm"), MoveTemp(StringLocation));
    TestFalse(TEXT("Reject a numeric string in a camera location"), ReadPlacement(*this, Fixture, TEXT("camera"), Transform));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUWorldAlignmentTest, "MtoUOptIn.Editor.Linkage.WorldAlignment",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUWorldAlignmentTest::RunTest(const FString& Parameters)
{
    FString Fixture;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUWorldAlignmentFixture="), Fixture))
    {
        AddError(TEXT("Supply a local fixture using -MtoUWorldAlignmentFixture=<json>"));
        return false;
    }
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FWorldAlignmentCommand>(*this, Fixture));
    return true;
}
#endif
