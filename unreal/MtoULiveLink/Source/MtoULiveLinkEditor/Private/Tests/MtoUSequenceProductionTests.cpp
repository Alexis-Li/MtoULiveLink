// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS
#include "MtoUSequenceFollow.h"
#include "MtoUSequenceEditor.h"
#include "MtoUSequenceCameraSampler.h"
#include "MtoUPanelState.h"
#include "MtoURealtimeMetrics.h"
#include "MtoUEditorPoseTest.h"
#include "MtoUGuiAcceptance.h"
#include "MtoUCharacterSpaceMenu.h"
#include "MtoUPoseEvidence.h"
#include "MtoUCachePlayback.h"
#include "MtoULiveLinkActorDetails.h"
#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkBinding.h"
#include "MtoUCharacterComposition.h"
#include "MtoULiveLinkEditorTestFixtures.h"
#include "AssetCompilingManager.h"
#include "Camera/CameraComponent.h"
#include "Camera/CameraTypes.h"
#include "Animation/SkeletalMeshActor.h"
#include "Components/SkeletalMeshComponent.h"
#include "Misc/PackageName.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "DynamicMesh/DynamicBoneAttribute.h"
#include "Editor.h"
#include "Editor/EditorPerformanceSettings.h"
#include "FileHelpers.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "ILevelSequenceEditorToolkit.h"
#include "ISequencer.h"
#include "LevelEditorViewport.h"
#include "LevelSequence.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "MovieScene.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "MovieSceneTrack.h"
#include "TrackInstances/MovieSceneCameraCutTrackInstance.h"
#include "Tracks/MovieSceneCameraCutTrack.h"
#include "HAL/IConsoleManager.h"
#include "Engine/Engine.h"
#include "MovieSceneBinding.h"
#include "MovieScenePossessable.h"
#include "MovieSceneSpawnable.h"
#include "Evaluation/MovieSceneSequenceHierarchy.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "HAL/PlatformApplicationMisc.h"
#include "Engine/Level.h"
#include "ImageUtils.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SceneView.h"
#include "Settings/LevelEditorViewportSettings.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "SkeletalMeshAttributes.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#endif

/**
 * Drives the packaged Maya component and an open production sequence in a
 * disposable project. No asset owns the test actors or their replacements.
 * All pose and camera assertions observe the actual displayed sample.
 */
namespace
{
using MtoUGuiAcceptance::ReadJsonFile;
using MtoUGuiAcceptance::WriteJsonFile;

/** The second object's id in the object set. */
const TCHAR* const SecondaryObjectId = TEXT("secondary");

TArray<TSharedPtr<FJsonValue>> NumberArray(std::initializer_list<double> Values)
{
    TArray<TSharedPtr<FJsonValue>> Out;
    for (double Value : Values)
    {
        Out.Add(MakeShared<FJsonValueNumber>(Value));
    }
    return Out;
}

FVector ReadVector(const TSharedPtr<FJsonObject>& Object, const TCHAR* Field)
{
    const TArray<TSharedPtr<FJsonValue>>& A = Object->GetArrayField(Field);
    return FVector(A[0]->AsNumber(), A[1]->AsNumber(), A[2]->AsNumber());
}

/** The open Sequencer of one root sequence. */
TSharedPtr<ISequencer> OpenSequencerOf(ULevelSequence* Sequence)
{
    UAssetEditorSubsystem* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
    for (IAssetEditorInstance* Instance : Editors->FindEditorsForAsset(Sequence))
    {
        if (Instance && Instance->GetEditorName() == FName(TEXT("LevelSequenceEditor")))
        {
            return static_cast<ILevelSequenceEditorToolkit*>(Instance)->GetSequencer();
        }
    }
    return nullptr;
}

/**
 * The Binding a fixture object names: a transient copy of its `binding` asset,
 * or a transient Binding of its `skeletal_mesh` and optional `parts`.
 */
UMtoULiveLinkBinding* MakeFixtureBinding(const TSharedPtr<FJsonObject>& Spec, FString& OutError)
{
    FString Path;
    if (Spec->TryGetStringField(TEXT("binding"), Path))
    {
        UMtoULiveLinkBinding* Asset = LoadObject<UMtoULiveLinkBinding>(nullptr, *Path);
        if (!Asset)
        {
            OutError = TEXT("Binding did not load: ") + Path;
            return nullptr;
        }
        return DuplicateObject<UMtoULiveLinkBinding>(Asset, GetTransientPackage());
    }
    UMtoULiveLinkBinding* Binding = NewObject<UMtoULiveLinkBinding>(GetTransientPackage());
    Binding->SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, *Spec->GetStringField(TEXT("skeletal_mesh")));
    if (!Binding->SkeletalMesh)
    {
        OutError = TEXT("Skeletal Mesh did not load: ") + Spec->GetStringField(TEXT("skeletal_mesh"));
        return nullptr;
    }
    const TArray<TSharedPtr<FJsonValue>>* Parts = nullptr;
    if (Spec->TryGetArrayField(TEXT("parts"), Parts))
    {
        for (const TSharedPtr<FJsonValue>& Part : *Parts)
        {
            FMtoUCharacterPart& Entry = Binding->AdditionalParts.AddDefaulted_GetRef();
            Entry.SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, *Part->AsString());
            Entry.PartName = FPaths::GetBaseFilename(Part->AsString());
            Entry.bEnabled = true;
            if (!Entry.SkeletalMesh)
            {
                OutError = TEXT("Part did not load: ") + Part->AsString();
                return nullptr;
            }
        }
    }
    Binding->EnsureCharacterPartIds();
    return Binding;
}

class FProductionSequenceCommand : public IAutomationLatentCommand
{
public:
    FProductionSequenceCommand(FAutomationTestBase* InTest, FString InFixture)
        : Test(InTest), FixturePath(MoveTemp(InFixture)) {}

    ~FProductionSequenceCommand() override
    {
        FCoreDelegates::OnEndFrame.Remove(FrameHandle);
        FWorldDelegates::OnWorldCleanup.Remove(CleanupHandle);
        RestorePictureViews();
        Driver.Terminate();
    }

    bool Update() override
    {
        if (Steps.IsEmpty())
        {
            if (!Prepare())
            {
                return true;
            }
        }
        if (Step >= Steps.Num() || bAbort)
        {
            if (!bExitWhileFollowing)
            {
                Finish();
            }
            return true;
        }
        const double Now = FPlatformTime::Seconds();
        if (StepStarted == 0.0)
        {
            StepStarted = Now;
        }
        if (Now - StepStarted > Steps[Step].Timeout)
        {
            const FMtoUTimeControlView View = MtoUGetTimeControlView();
            const FString Message = FString::Printf(
                TEXT("Step '%s' timed out. UE following=%d pending=%d revision=%d error=%s %s. Maya %s"),
                *Steps[Step].Name, View.bFollowing, View.bTransitioning, View.ModeRevision,
                *View.ErrorCode, *View.Error, *MayaSummary());
            Test->AddError(Message);
            Log(TEXT("TIMEOUT ") + Message);
            Finish();
            return true;
        }
        // The driver rewrites its result file continuously; a read that lands
        // mid-write keeps the last complete result instead of losing it.
        MayaResult = Driver.Poll();
        if (MayaResult.IsValid())
        {
            const TArray<TSharedPtr<FJsonValue>>* MayaErrors = nullptr;
            if (MayaResult->TryGetArrayField(TEXT("errors"), MayaErrors) && MayaErrors->Num() > ReportedMayaErrors)
            {
                for (int32 Index = ReportedMayaErrors; Index < MayaErrors->Num(); ++Index)
                {
                    Test->AddError(TEXT("Maya: ") + (*MayaErrors)[Index]->AsString());
                }
                ReportedMayaErrors = MayaErrors->Num();
            }
            bool bMayaOk = true;
            FString Phase;
            MayaResult->TryGetStringField(TEXT("phase"), Phase);
            if (MayaResult->TryGetBoolField(TEXT("ok"), bMayaOk) && !bMayaOk && Phase != TEXT("running"))
            {
                // The driver failed before it could follow Unreal.
                Test->AddError(TEXT("The Maya driver stopped in phase ") + Phase);
                Log(TEXT("ABORT the Maya driver stopped in phase ") + Phase);
                Finish();
                return true;
            }
        }
        const FString Status = Actor.IsValid()
            ? UEnum::GetValueAsString(Actor->GetConnectionState()) : FString(TEXT("no actor"));
        if (Status != LastStatus)
        {
            Log(FString::Printf(TEXT("actor status '%s' -> '%s' during step '%s'"),
                *LastStatus, *Status, *Steps[Step].Name));
            LastStatus = Status;
        }
        if (HasSecondary())
        {
            const FString SecondaryStatus = SecondaryActor.IsValid()
                ? UEnum::GetValueAsString(SecondaryActor->GetConnectionState()) : FString(TEXT("no actor"));
            if (SecondaryStatus != LastSecondaryStatus)
            {
                Log(FString::Printf(TEXT("second actor status '%s' -> '%s' during step '%s'"),
                    *LastSecondaryStatus, *SecondaryStatus, *Steps[Step].Name));
                LastSecondaryStatus = SecondaryStatus;
            }
        }
        if (!MayaResult.IsValid() && bMayaStarted)
        {
            return false;
        }
        if (Steps[Step].Run())
        {
            Log(FString::Printf(TEXT("step %d '%s' done in %.2f s"), Step, *Steps[Step].Name, Now - StepStarted));
            ++Step;
            StepStarted = 0.0;
        }
        return false;
    }

    bool ExitingWhileFollowing() const { return bExitWhileFollowing; }

    /** OnPreExit runs after the editor has closed its worlds and removed
     * the Sequence hooks. Do not simulate that cleanup from the test. */
    void ReportEditorExit()
    {
        const bool bReleased = Released();
        Evidence->SetBoolField(TEXT("released_on_exit"), bReleased);
        Test->TestTrue(TEXT("editor shutdown releases the active preview"), bReleased);
        CheckPackages();
        SendMaya(TEXT("quit"));
        const double Deadline = FPlatformTime::Seconds() + 30.0;
        while (Driver.IsRunning() && FPlatformTime::Seconds() < Deadline)
        {
            FPlatformProcess::Sleep(0.05f);
        }
        Test->TestFalse(TEXT("the test Maya closed normally"), Driver.IsRunning());
        WriteEvidence();
    }

private:
    struct FStep
    {
        FString Name;
        double Timeout = 60.0;
        TFunction<bool()> Run;
    };

    void Add(const FString& Name, double Timeout, TFunction<bool()> Run)
    {
        Steps.Add({Name, Timeout, MoveTemp(Run)});
    }

    void Log(const FString& Line)
    {
        Test->AddInfo(Line);
        // Progress is visible while the run is still going.
        FFileHelper::SaveStringToFile(Line + LINE_TERMINATOR, *FPaths::Combine(EvidenceDir, TEXT("progress.log")),
            FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM, &IFileManager::Get(), FILEWRITE_Append);
        Evidence->SetStringField(FString::Printf(TEXT("log_%04d"), LogIndex++), Line);
    }

    FString MayaSummary() const
    {
        if (!MayaResult.IsValid())
        {
            return TEXT("no result yet");
        }
        FString Text;
        FJsonSerializer::Serialize(MayaResult.ToSharedRef(), TJsonWriterFactory<>::Create(&Text));
        return Text.Left(1500);
    }

    TSharedPtr<FJsonObject> MayaStatus() const
    {
        const TSharedPtr<FJsonObject>* Status = nullptr;
        return MayaResult.IsValid() && MayaResult->TryGetObjectField(TEXT("status"), Status)
            ? *Status : nullptr;
    }

    bool MayaAcked(int32 Id) const
    {
        int32 Ack = -1;
        return MayaResult.IsValid() && MayaResult->TryGetNumberField(TEXT("ack"), Ack) && Ack >= Id;
    }

    int32 SendMaya(const FString& Action, const FString& Target = FString(), const FString& Name = FString())
    {
        TSharedRef<FJsonObject> Fields = MakeShared<FJsonObject>();
        Fields->SetStringField(TEXT("target"), Target);
        Fields->SetStringField(TEXT("name"), Name);
        return Driver.Send(Action, Fields);
    }

    bool HasSecondary() const
    {
        return Fixture.IsValid() && Fixture->HasTypedField<EJson::Object>(TEXT("secondary"));
    }

    TSharedPtr<FJsonObject> SecondarySpec() const
    {
        return Fixture->GetObjectField(TEXT("secondary"));
    }

    /** The oracle joints of one object, as the Maya fixture lists them. */
    TArray<TSharedPtr<FJsonValue>> OracleJointsOf(bool bSecondary) const
    {
        const TSharedPtr<FJsonObject> Maya = Fixture->GetObjectField(TEXT("maya"));
        return bSecondary ? Maya->GetObjectField(TEXT("secondary"))->GetArrayField(TEXT("oracle_joints"))
                          : Maya->GetArrayField(TEXT("oracle_joints"));
    }

    /** Maya's object set says the second object is part of the connection. */
    bool MayaSetHasSecondary() const
    {
        const TSharedPtr<FJsonObject>* Objects = nullptr;
        bool bRequested = false;
        return MayaResult.IsValid() && MayaResult->TryGetObjectField(TEXT("objects"), Objects)
            && (*Objects)->TryGetBoolField(TEXT("requested"), bRequested) && bRequested;
    }

    /** Maya still has the main character and, when the fixture pairs one, the second object. */
    bool MayaPairingKept() const
    {
        const TSharedPtr<FJsonObject>* Objects = nullptr;
        FString Primary;
        const bool bPaired = Fixture->GetObjectField(TEXT("maya"))->HasTypedField<EJson::Object>(TEXT("secondary"));
        return MayaResult.IsValid() && MayaResult->TryGetObjectField(TEXT("objects"), Objects)
            && (*Objects)->TryGetStringField(TEXT("primary"), Primary) && !Primary.IsEmpty()
            && (!bPaired || MayaSetHasSecondary());
    }

    int32 NegotiatedObjects() const
    {
        const FMtoUPanelSessionView View = MtoUGetPanelSessionView();
        return View.bConnected ? View.Objects.Num() : 0;
    }

    /** Both actors are connected and both objects are negotiated. */
    bool SetConnected() const
    {
        bool bConnected = false;
        if (!MayaResult.IsValid() || !MayaResult->TryGetBoolField(TEXT("connected"), bConnected) || !bConnected
            || !Actor.IsValid() || !MtoUActorIsConnected(*Actor))
        {
            return false;
        }
        return !HasSecondary() || (SecondaryActor.IsValid()
            && MtoUActorIsConnected(*SecondaryActor)
            && MayaSetHasSecondary());
    }

    bool Prepare()
    {
        Fixture = ReadJsonFile(FixturePath);
        if (!Fixture.IsValid())
        {
            Test->AddError(TEXT("Invalid production sequence fixture"));
            return false;
        }
        EvidenceDir = Fixture->GetStringField(TEXT("evidence"));
        IFileManager::Get().MakeDirectory(*EvidenceDir, true);
        Evidence = MakeShared<FJsonObject>();
        CleanupHandle = FWorldDelegates::OnWorldCleanup.AddLambda(
            [this](UWorld* World, bool, bool)
            {
                Log(FString::Printf(TEXT("world cleanup: %s (type %d)"),
                    World ? *World->GetPathName() : TEXT("none"), World ? static_cast<int32>(World->WorldType) : -1));
            });

        bRealtimePerformance = FParse::Param(FCommandLine::Get(), TEXT("MtoURealtimePerformance"));
        bPoseEvidence = MtoUPoseEvidence::IsEnabled(*Fixture);
        bStandalonePoseCache = bPoseEvidence
            && Fixture->GetArrayField(TEXT("scenarios")).Num() == 1
            && Fixture->GetArrayField(TEXT("scenarios"))[0]->AsString() == TEXT("pose_reference_cache");
        const auto& Requested = Fixture->GetArrayField(TEXT("scenarios"));
        bRealtimeReference = bPoseEvidence && Requested.Num() == 1
            && Requested[0]->AsString() == TEXT("pose_reference_realtime");
        bSequenceReference = bPoseEvidence && Requested.Num() == 1
            && Requested[0]->AsString() == TEXT("pose_reference_sequence");
        bCompositionEvidence = Requested.ContainsByPredicate([](const TSharedPtr<FJsonValue>& Scenario)
        {
            const FString Name = Scenario->AsString();
            return Name == TEXT("composition_swaps") || Name == TEXT("composition_reconnect") || Name == TEXT("arms");
        });
        bSpaceSwitch = Requested.Num() == 1 && Requested[0]->AsString() == TEXT("character_space_switch");
        for (const auto& Frame : Fixture->GetArrayField(TEXT("oracle_frames")))
        {
            OracleFrames.Add(Frame->AsNumber());
        }
        if (OracleFrames.IsEmpty())
        {
            Test->AddError(TEXT("No production oracle frames were supplied."));
            return false;
        }
        Add(TEXT("load the production level and target"), 300.0, [this]() { bAbort = !BuildScene(); return true; });
        // The greeting pins the pairing generation. Pair every target before
        // Maya opens the connection.
        Add(TEXT("pair the targets before Maya connects"), 30.0, [this]() { bAbort = !PairTargets(); return true; });
        Add(TEXT("start Maya through the public entry"), 30.0, [this]() { bAbort = !StartMaya(); return true; });
        Add(TEXT("Maya connects and the character negotiates"), 600.0, [this]()
        {
            // A refused connection shows Maya's dialog; nothing later can run.
            const TArray<TSharedPtr<FJsonValue>>* Dialogs = nullptr;
            if (MayaResult.IsValid() && MayaResult->TryGetArrayField(TEXT("dialogs"), Dialogs))
            {
                for (const TSharedPtr<FJsonValue>& Dialog : *Dialogs)
                {
                    const TSharedPtr<FJsonObject>* Diagnostic = nullptr;
                    FString Code, Details;
                    if (Dialog->AsObject()->TryGetObjectField(TEXT("diagnostic"), Diagnostic))
                    {
                        (*Diagnostic)->TryGetStringField(TEXT("code"), Code);
                        (*Diagnostic)->TryGetStringField(TEXT("details"), Details);
                    }
                    if (!Code.IsEmpty() && Code != TEXT("BLENDSHAPE_MISMATCH"))
                    {
                        Test->AddError(FString::Printf(TEXT("Maya's connection was refused: %s %s"), *Code, *Details.Left(1500)));
                        bAbort = true;
                        return true;
                    }
                }
            }
            return SetConnected();
        });
        if (bRealtimePerformance)
        {
            return AddRealtimePerformance();
        }
        if (bStandalonePoseCache)
        {
            AddPoseReferenceCache();
            AddQuitMaya();
            return true;
        }
        const auto& Scenarios = Fixture->GetArrayField(TEXT("scenarios"));
        if (Scenarios.IsEmpty())
        {
            Test->AddError(TEXT("Supply at least one production scenario."));
            return false;
        }
        Add(TEXT("inspect the connected display"), 60.0, [this]()
        {
            SelectPoseEvidenceLod();
            return RenderDetails(TEXT("connected"));
        });
        if (bRealtimeReference)
        {
            for (int32 Index = 0; Index < OracleFrames.Num(); ++Index)
            {
                AddPoseReferenceRealtime(Index);
            }
            AddQuitMaya();
            return true;
        }
        Add(TEXT("open the unmodified production sequence"), 120.0, [this]() { return OpenSequence(); });
        if (Scenarios.Num() == 1 && Scenarios[0]->AsString() == TEXT("editor_exit"))
        {
            if (!bOrdinary || FApp::IsUnattended() || GIsAutomationTesting)
            {
                Test->AddError(TEXT("editor_exit runs alone in the dedicated ordinary editor."));
                return false;
            }
            AddButton(TEXT("stage"), {}, TEXT("editor_exit"));
            AddStart(true);
            AddSceneCheck(false);
            Add(TEXT("quit the editor directly while following"), 15.0, [this]()
            {
                if (!MayaFollowing(true) || !AtFrame(OracleFrames[0]))
                {
                    return Fail(TEXT("The editor must still be driving the cut and excluding the original at exit."));
                }
                Evidence->SetBoolField(TEXT("following_at_quit"), true);
                bExitWhileFollowing = true;
                return true;
            });
            return true;
        }
        for (const auto& Entry : Scenarios)
        {
            if (!AddScenario(Entry->AsString()))
            {
                return false;
            }
        }
        Add(TEXT("close the test sequence"), 60.0, [this]()
        {
            CloseSequence();
            CheckPackages();
            return true;
        });
        AddQuitMaya();
        return true;
    }

    void AddQuitMaya()
    {
        Add(TEXT("quit Maya"), 120.0, [this]()
        {
            if (QuitId < 0)
            {
                QuitId = SendMaya(TEXT("quit"));
            }
            return !Driver.IsRunning();
        });
    }

    static TSharedRef<FJsonObject> TimingRecord(const FMtoURealtimeTiming& Timing)
    {
        TSharedRef<FJsonObject> Record = MakeShared<FJsonObject>();
        Record->SetNumberField(TEXT("count"), Timing.Count);
        Record->SetNumberField(TEXT("total_ms"), Timing.TotalSeconds * 1000.0);
        Record->SetNumberField(TEXT("latest_ms"), Timing.LatestSeconds * 1000.0);
        Record->SetNumberField(TEXT("max_ms"), Timing.MaxSeconds * 1000.0);
        return Record;
    }

    bool AddRealtimePerformance()
    {
        double Seconds = 10.0;
        const TArray<TSharedPtr<FJsonValue>>* Frames = nullptr;
        const bool bHasFrames = Fixture->TryGetArrayField(TEXT("oracle_frames"), Frames) && Frames->Num() > 1;
        if (FParse::Value(FCommandLine::Get(), TEXT("MtoURealtimePerformanceSeconds="), Seconds)
            && (!FMath::IsFinite(Seconds) || Seconds < 2.0 || Seconds > 120.0))
        {
            Test->AddError(TEXT("-MtoURealtimePerformanceSeconds must be between 2 and 120 seconds."));
            return false;
        }
        if (!bHasFrames || (*Frames)[0]->AsNumber() >= Frames->Last()->AsNumber())
        {
            Test->AddError(TEXT("Real-time performance requires oracle_frames with an increasing first and last Maya frame."));
            return false;
        }
        const double First = (*Frames)[0]->AsNumber();
        const double Last = Frames->Last()->AsNumber();
        Performance = MakeShared<FJsonObject>();
        Performance->SetArrayField(TEXT("range"), NumberArray({First, Last}));
        Performance->SetNumberField(TEXT("requested_motion_seconds"), Seconds);
        constexpr double IdleSeconds = 2.0;

        Add(TEXT("warm up native Maya playback"), 120.0, [this, First, Last]()
        {
            const TOptional<FMtoURealtimeMetrics> Metrics = Actor.IsValid()
                ? MtoUGetRealtimeMetrics(*Actor) : TOptional<FMtoURealtimeMetrics>();
            if (!Metrics.IsSet() || Metrics->Apply.Count == 0)
            {
                return false;
            }
            if (!ProbeMayaPerformance(TEXT("start"), First, Last))
            {
                return false;
            }
            PerformanceNextSample = FPlatformTime::Seconds() + 2.0;
            return true;
        });
        Add(TEXT("sample the start of continuous motion"), 30.0, [this, Seconds]()
        {
            if (!RecordRealtimePerformance(TEXT("motion_start"), true))
            {
                return false;
            }
            PerformanceNextSample = FPlatformTime::Seconds() + Seconds;
            return true;
        });
        Add(TEXT("sample the end of continuous motion"), Seconds + 30.0, [this]()
        {
            return RecordRealtimePerformance(TEXT("motion_end"), true);
        });
        Add(TEXT("stop Maya playback and let the final pose settle"), 30.0, [this]()
        {
            if (!ProbeMayaPerformance(TEXT("stop")))
            {
                return false;
            }
            PerformanceNextSample = FPlatformTime::Seconds() + 2.0;
            return true;
        });
        Add(TEXT("sample the start of stationary preview"), 30.0, [this, IdleSeconds]()
        {
            if (!RecordRealtimePerformance(TEXT("idle_start"), false))
            {
                return false;
            }
            PerformanceNextSample = FPlatformTime::Seconds() + IdleSeconds;
            return true;
        });
        Add(TEXT("sample the end of stationary preview"), 30.0, [this]()
        {
            if (!RecordRealtimePerformance(TEXT("idle_end"), false))
            {
                return false;
            }
            if (!bAbort)
            {
                VerifyRealtimePerformance();
            }
            return true;
        });
        Add(TEXT("quit Maya"), 120.0, [this]()
        {
            if (QuitId < 0)
            {
                QuitId = SendMaya(TEXT("quit"));
            }
            return !Driver.IsRunning();
        });
        return true;
    }

    bool ProbeMayaPerformance(const TCHAR* Operation, double First = 0.0, double Last = 0.0)
    {
        if (OnceId < 0)
        {
            TSharedRef<FJsonObject> Fields = MakeShared<FJsonObject>();
            Fields->SetStringField(TEXT("operation"), Operation);
            Fields->SetArrayField(TEXT("range"), NumberArray({First, Last}));
            PerformanceCommandSent = FPlatformTime::Seconds();
            OnceId = Driver.Send(TEXT("realtime_performance"), Fields);
        }
        if (!MayaAcked(OnceId))
        {
            return false;
        }
        OnceId = -1;
        return true;
    }

    bool RecordRealtimePerformance(const TCHAR* Name, bool bPlaying)
    {
        if (FPlatformTime::Seconds() < PerformanceNextSample || !ProbeMayaPerformance(TEXT("snapshot")))
        {
            return false;
        }
        const TOptional<FMtoURealtimeMetrics> Metrics = Actor.IsValid()
            ? MtoUGetRealtimeMetrics(*Actor) : TOptional<FMtoURealtimeMetrics>();
        const TSharedPtr<FJsonObject>* Maya = nullptr;
        if (!Metrics.IsSet() || !SetConnected()
            || !MayaResult->TryGetObjectField(TEXT("realtime_performance"), Maya))
        {
            Test->AddError(TEXT("Real-time performance lost the running, ordinary Maya-driven session."));
            bAbort = true;
            return true;
        }
        Test->TestEqual(TEXT("native Maya playback is in the requested state"),
            (*Maya)->GetBoolField(TEXT("playing")), bPlaying);
        TSharedRef<FJsonObject> Record = MakeShared<FJsonObject>();
        Record->SetNumberField(TEXT("ue_seconds"), FPlatformTime::Seconds());
        Record->SetNumberField(TEXT("ue_probe_sent_seconds"), PerformanceCommandSent);
        Record->SetNumberField(TEXT("session_id"), int32(MtoUGetPanelSessionView().PrimarySessionId));
        Record->SetNumberField(TEXT("editor_frames"), Metrics->EditorFrames);
        Record->SetNumberField(TEXT("editor_fps"), Metrics->EditorFPS);
        Record->SetNumberField(TEXT("applied_hz"), Metrics->AppliedHz);
        Record->SetObjectField(TEXT("parse"), TimingRecord(Metrics->Parse));
        Record->SetObjectField(TEXT("retarget"), TimingRecord(Metrics->Retarget));
        Record->SetObjectField(TEXT("apply"), TimingRecord(Metrics->Apply));
        Record->SetObjectField(TEXT("maya"), *Maya);
        Performance->SetObjectField(Name, Record);
        return true;
    }

    void VerifyRealtimePerformance()
    {
        const TSharedPtr<FJsonObject> Start = Performance->GetObjectField(TEXT("motion_start"));
        const TSharedPtr<FJsonObject> End = Performance->GetObjectField(TEXT("motion_end"));
        const TSharedPtr<FJsonObject> IdleStart = Performance->GetObjectField(TEXT("idle_start"));
        const TSharedPtr<FJsonObject> IdleEnd = Performance->GetObjectField(TEXT("idle_end"));
        const auto Sent = [](const TSharedPtr<FJsonObject>& Sample)
        {
            return Sample->GetObjectField(TEXT("maya"))->GetObjectField(TEXT("metrics"))
                ->GetNumberField(TEXT("sent_frames"));
        };
        const double MayaSeconds = End->GetObjectField(TEXT("maya"))->GetNumberField(TEXT("seconds"))
            - Start->GetObjectField(TEXT("maya"))->GetNumberField(TEXT("seconds"));
        const double UnrealSeconds = End->GetNumberField(TEXT("ue_seconds")) - Start->GetNumberField(TEXT("ue_seconds"));
        const double Applications = End->GetObjectField(TEXT("apply"))->GetNumberField(TEXT("count"))
            - Start->GetObjectField(TEXT("apply"))->GetNumberField(TEXT("count"));
        if (MayaSeconds <= 0.0 || UnrealSeconds <= 0.0)
        {
            Test->AddError(TEXT("Both clocks must advance during the reference measurement."));
            return;
        }
        const double SendHz = (Sent(End) - Sent(Start)) / MayaSeconds;
        const double ApplyHz = Applications / UnrealSeconds;
        Performance->SetNumberField(TEXT("send_hz"), SendHz);
        Performance->SetNumberField(TEXT("apply_hz"), ApplyHz);
        Test->TestTrue(TEXT("the reference character sends at least 2.9 Hz"), SendHz >= 2.9);
        Test->TestTrue(TEXT("the reference character displays at least 2.9 Hz"), ApplyHz >= 2.9);
        Test->TestTrue(TEXT("the editor advances during the measurement"),
            End->GetNumberField(TEXT("editor_frames")) > Start->GetNumberField(TEXT("editor_frames")));
        for (const TCHAR* Stage : {TEXT("parse"), TEXT("retarget"), TEXT("apply")})
        {
            Test->TestTrue(FString::Printf(TEXT("continuous motion records %s samples"), Stage),
                End->GetObjectField(Stage)->GetNumberField(TEXT("count"))
                    > Start->GetObjectField(Stage)->GetNumberField(TEXT("count")));
            Test->TestEqual(FString::Printf(TEXT("stationary preview records no new %s samples"), Stage),
                IdleEnd->GetObjectField(Stage)->GetNumberField(TEXT("count")),
                IdleStart->GetObjectField(Stage)->GetNumberField(TEXT("count")));
        }
        Test->TestEqual(TEXT("stationary Maya sends no poses"), Sent(IdleEnd), Sent(IdleStart));
        Test->TestEqual(TEXT("stationary Unreal applies no new poses"), IdleEnd->GetNumberField(TEXT("applied_hz")), 0.0);
        Test->TestTrue(TEXT("stationary preview was measured for at least two seconds"),
            IdleEnd->GetNumberField(TEXT("ue_seconds")) - IdleStart->GetNumberField(TEXT("ue_seconds")) >= 2.0);
        for (const auto& Snapshot : {End, IdleStart, IdleEnd})
        {
            Test->TestEqual(TEXT("motion and quiet hold use the same live session"),
                Snapshot->GetNumberField(TEXT("session_id")), Start->GetNumberField(TEXT("session_id")));
        }
    }

    // ------------------------------------------------------------------ scene

    bool BuildScene()
    {
        const FString Level = bStandalonePoseCache ? TEXT("/Engine/Maps/Entry") : Fixture->GetStringField(TEXT("level"));
        UWorld* World = GEditor->GetEditorWorldContext().World();
        if (!World || World->GetOutermost()->GetName() != Level)
        {
            World = UEditorLoadingAndSavingUtils::LoadMap(Level);
        }
        if (!World)
        {
            Test->AddError(TEXT("Could not load ") + Level);
            return false;
        }
        WorldPtr = World;
        FString BindingError;
        Binding.Reset(MakeFixtureBinding(Fixture, BindingError));
        if (HasSecondary() && Binding.IsValid())
        {
            SecondaryBinding.Reset(MakeFixtureBinding(SecondarySpec(), BindingError));
        }
        if (!Binding.IsValid() || (HasSecondary() && !SecondaryBinding.IsValid()))
        {
            Test->AddError(TEXT("Fixture Binding did not load: ") + BindingError);
            return false;
        }
        for (ULevel* Loaded : World->GetLevels())
        {
            if (Loaded)
            {
                Watch(Loaded);
            }
        }
        if (!bRealtimePerformance && !bStandalonePoseCache && !bRealtimeReference)
        {
            if (!FApp::CanEverRender())
            {
                Test->AddError(TEXT("The cut and visibility checks require a rendering editor."));
                return false;
            }
            Root.Reset(LoadObject<ULevelSequence>(nullptr, *Fixture->GetStringField(TEXT("main_sequence"))));
            Shot.Reset(LoadObject<ULevelSequence>(nullptr, *Fixture->GetStringField(TEXT("shot_sequence"))));
            if (!Root.IsValid() || !Shot.IsValid())
            {
                Test->AddError(TEXT("The production sequence or character shot did not load."));
                return false;
            }
            Watch(Root.Get());
            Watch(Shot.Get());
        }
        return SpawnTarget() && (!HasSecondary() || SpawnTarget(true));
    }

    void Watch(UObject* Object)
    {
        UPackage* Package = Object->GetOutermost();
        if (!PackageState.Contains(Package->GetName()))
        {
            PackageState.Add(Package->GetName(), Package->IsDirty());
        }
    }

    void CheckPackages()
    {
        auto Record = MakeShared<FJsonObject>();
        for (const auto& Item : PackageState)
        {
            if (const UPackage* Package = FindPackage(nullptr, *Item.Key))
            {
                Record->SetBoolField(Item.Key, Package->IsDirty());
                Test->TestEqual(*FString::Printf(TEXT("%s keeps its original dirty flag"), *Item.Key),
                    Package->IsDirty(), Item.Value);
            }
        }
        Evidence->SetObjectField(TEXT("package_dirty"), Record);
    }

    bool SpawnTarget(bool bSecondary = false)
    {
        UWorld* World = WorldPtr.Get();
        const TSharedPtr<FJsonObject> Anchor = Fixture->GetObjectField(TEXT("anchor"));
        const FVector Location = ReadVector(Anchor, TEXT("location"));
        const FVector Euler = ReadVector(Anchor, TEXT("rotation"));
        AnchorTransform = FTransform(FRotator(Euler.Y, Euler.Z, Euler.X), Location);
        FActorSpawnParameters Params;
        Params.ObjectFlags = RF_Transient;
        Params.bTemporaryEditorActor = true;
        AMtoULiveLinkActor* Spawned = World->SpawnActor<AMtoULiveLinkActor>(
            Location, AnchorTransform.Rotator(), Params);
        if (!Test->TestNotNull(TEXT("the disposable target was placed"), Spawned))
        {
            return false;
        }
        Spawned->SetActorLabel(bSecondary ? TEXT("MtoU second") : TEXT("MtoU character"), false);
        if (bRealtimeReference || bSequenceReference || bStandalonePoseCache || bRealtimePerformance || bSpaceSwitch)
        {
            // Preserve the placement used for the reference measurements.
            FProperty* Space = FindFProperty<FProperty>(AMtoULiveLinkActor::StaticClass(), TEXT("CharacterSpace"));
            if (!Test->TestNotNull(TEXT("the Binding has a character-space property"), Space))
            {
                return false;
            }
            *Space->ContainerPtrToValuePtr<EMtoUCharacterSpace>(Spawned) = EMtoUCharacterSpace::BindingOrigin;
        }
        Spawned->SetBinding(bSecondary ? SecondaryBinding.Get() : Binding.Get());
        (bSecondary ? SecondaryActor : Actor) = Spawned;
        return true;
    }

    bool StartMaya()
    {
        const auto Maya = Fixture->GetObjectField(TEXT("maya"));
        Maya->SetBoolField(TEXT("pose_evidence"), bPoseEvidence);
        Maya->SetBoolField(TEXT("morph_evidence"), bCompositionEvidence);
        bMayaStarted = Driver.Start(*Test, Maya, EvidenceDir);
        return bMayaStarted;
    }

    /** Pairs each actor that is not already paired with its object. */
    bool PairTargets()
    {
        FString Error;
        if (MtoUGetPairedObject(*Actor) != Fixture->GetStringField(TEXT("object_id"))
            && !Test->TestTrue(TEXT("the Binding Actor pairs with the Maya object"),
                MtoUPairTarget(*Actor, Fixture->GetStringField(TEXT("object_id")), Error)))
        {
            Test->AddError(Error);
            return false;
        }
        if (HasSecondary() && MtoUGetPairedObject(*SecondaryActor) != SecondaryObjectId
            && !Test->TestTrue(TEXT("the second Binding Actor pairs with the second Maya object"),
                MtoUPairTarget(*SecondaryActor, SecondaryObjectId, Error)))
        {
            Test->AddError(Error);
            return false;
        }
        return true;
    }

    bool OpenSequence()
    {
        UAssetEditorSubsystem* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
        Editors->OpenEditorForAsset(Root.Get());
        const auto Sequencer = OpenSequencerOf(Root.Get());
        if (!Sequencer || Sequencer->GetRootMovieSceneSequence() != Root.Get())
        {
            return Fail(TEXT("The expected root is not open in Sequencer."));
        }
        SequencerWeak = Sequencer;
        Sequencer->Pause();
        Sequencer->ForceEvaluate();
        TArray<FMovieSceneSequenceID> Instances;
        if (Root.Get() == Shot.Get())
        {
            Instances.Add(MovieSceneSequenceID::Root);
        }
        if (const auto* Hierarchy = Sequencer->GetEvaluationTemplate().GetHierarchy())
        {
            for (const auto& Entry : Hierarchy->AllSubSequenceData())
            {
                if (UMovieSceneSequence* Sequence = Entry.Value.GetSequence())
                {
                    Watch(Sequence);
                    if (Sequence == Shot.Get())
                    {
                        Instances.Add(Entry.Key);
                    }
                }
            }
        }
        if (Instances.Num() != 1)
        {
            return Fail(TEXT("The named shot must identify exactly one root or nested instance."));
        }
        ShotId = Instances[0];
        if (!ChooseReplacement(false) || (HasSecondary() && !ChooseReplacement(true)))
        {
            return Fail(TEXT("The original character could not be selected for replacement."));
        }
        bInitiallyLocked = Sequencer->IsPerspectiveViewportCameraCutEnabled();
        if (!FrameHandle.IsValid())
        {
            FrameHandle = FCoreDelegates::OnEndFrame.AddRaw(this, &FProductionSequenceCommand::ObserveFrame);
        }
        return true;
    }

    bool ChooseReplacement(bool bSecondary)
    {
        const auto Spec = bSecondary ? SecondarySpec() : Fixture;
        const FString Name = Spec->GetStringField(TEXT("target_binding"));
        UMovieScene* Movie = Shot->GetMovieScene();
        FGuid Found, Requested;
        const bool bGuid = FGuid::Parse(Name, Requested);
        for (const FMovieSceneBinding& BindingRow : AsConst(*Movie).GetBindings())
        {
            const FGuid Id = BindingRow.GetObjectGuid();
            const auto* Poss = Movie->FindPossessable(Id);
            const auto* Spawn = Movie->FindSpawnable(Id);
            if (((Poss && !Poss->GetParent().IsValid()) || Spawn)
                && (bGuid ? Id == Requested : (Poss ? Poss->GetName() : Spawn->GetName()) == Name))
            {
                if (Found.IsValid())
                {
                    Test->AddError(TEXT("Ambiguous character binding ") + Name);
                    return false;
                }
                Found = Id;
            }
        }
        AMtoULiveLinkActor* Owner = bSecondary ? SecondaryActor.Get() : Actor.Get();
        FString Error;
        if (!Found.IsValid() || !Owner || !FMtoUSequenceEditor::ReplaceSequenceActor(*Owner, ShotId, Found, Error))
        {
            Test->AddError(FString::Printf(TEXT("Replacement '%s' failed. %s"), *Name, *Error));
            return false;
        }
        (bSecondary ? SecondaryGuid : TargetGuid) = Found;
        Log(FString::Printf(TEXT("Replacement: %s, instance %u, binding %s"),
            *Name, ShotId.GetInternalValue(), *Found.ToString()));
        return true;
    }

    void CloseSequence()
    {
        if (Root.IsValid() && SequencerWeak.IsValid())
        {
            GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Root.Get());
        }
        SequencerWeak.Reset();
    }

    void SelectPoseEvidenceLod()
    {
        int32 Lod = INDEX_NONE;
        if (Fixture->TryGetNumberField(TEXT("pose_force_lod"), Lod))
        {
            for (AMtoULiveLinkActor* Owner : {Actor.Get(), SecondaryActor.Get()})
            {
                if (Owner)
                {
                    for (auto* Display : TInlineComponentArray<USkeletalMeshComponent*>(Owner))
                    {
                        if (Display->GetNumLODs() > 0)
                        {
                            Display->SetForcedLOD(FMath::Clamp(Lod + 1, 1, Display->GetNumLODs()));
                            Display->UpdateLODStatus();
                        }
                    }
                }
            }
        }
    }

    /**
     * The bones one object's target requires, as negotiation resolves them;
     * a bone of the display's skeleton outside them is never streamed.
     */
    const TSet<FName>& RequiredOf(bool bSecondary)
    {
        const UMtoULiveLinkBinding* Target = bSecondary ? SecondaryBinding.Get() : Binding.Get();
        FString Key = Target && Target->SkeletalMesh ? Target->SkeletalMesh->GetPathName() : FString();
        for (const FMtoUCharacterPart& Part : Target ? Target->AdditionalParts : TArray<FMtoUCharacterPart>())
        {
            Key += TEXT("|") + (Part.bEnabled && Part.SkeletalMesh ? Part.SkeletalMesh->GetPathName() : FString());
        }
        FRequiredBones& Cache = RequiredCache[bSecondary ? 1 : 0];
        if (Cache.Key != Key)
        {
            Cache.Key = Key;
            Cache.Bones = TSet<FName>(RequiredBones(Target));
        }
        return Cache.Bones;
    }

    bool RenderDetails(const FString& State)
    {
        const TArray<TSharedPtr<FJsonValue>>* Widths = nullptr;
        if (Fixture->TryGetArrayField(TEXT("details_widths"), Widths) && Widths->Num() > 0)
        {
            const double Height = Fixture->HasField(TEXT("details_height"))
                ? Fixture->GetNumberField(TEXT("details_height")) : 1600.0;
            MtoUGuiAcceptance::RenderDetails(*Test, *Actor, *Widths, Height,
                EvidenceDir, State, [this](const FString& Line) { Log(Line); });
            if (HasSecondary() && SecondaryActor.IsValid())
            {
                // The second actor's own rows: pairing, set state and 只看主角色.
                MtoUGuiAcceptance::RenderDetails(*Test, *SecondaryActor, *Widths, Height,
                    EvidenceDir, State + TEXT("-secondary"), [this](const FString& Line) { Log(Line); });
            }
        }
        return true;
    }

    bool MayaControlEnabled(const FString& Action) const
    {
        const TSharedPtr<FJsonObject>* Panel = nullptr;
        const TSharedPtr<FJsonObject>* Controls = nullptr;
        bool bEnabled = false;
        return MayaResult.IsValid() && MayaResult->TryGetObjectField(TEXT("panel"), Panel)
            && (*Panel)->TryGetObjectField(TEXT("controls"), Controls)
            && (*Controls)->TryGetBoolField(Action, bEnabled) && bEnabled;
    }

    FString MayaPanelMode() const
    {
        const TSharedPtr<FJsonObject>* Panel = nullptr;
        FString Mode;
        if (MayaResult.IsValid() && MayaResult->TryGetObjectField(TEXT("panel"), Panel))
        {
            (*Panel)->TryGetStringField(TEXT("mode"), Mode);
        }
        return Mode;
    }

    int32 MayaDialogCount() const
    {
        const TArray<TSharedPtr<FJsonValue>>* Dialogs = nullptr;
        return MayaResult.IsValid() && MayaResult->TryGetArrayField(TEXT("dialogs"), Dialogs) ? Dialogs->Num() : 0;
    }

    /** Sends one Maya command once and finishes when Maya acknowledged it. */
    bool SendOnce(const FString& Action, const FString& Target = FString(), const FString& Name = FString())
    {
        if (OnceId < 0)
        {
            OnceId = SendMaya(Action, Target, Name);
            return false;
        }
        if (!MayaAcked(OnceId))
        {
            return false;
        }
        OnceId = -1;
        return true;
    }

    bool MayaConnected() const
    {
        bool bConnected = false;
        return MayaResult.IsValid() && MayaResult->TryGetBoolField(TEXT("connected"), bConnected) && bConnected;
    }

    /** Maya still holds a session object, connected or still being torn down. */
    bool MayaSessionOpen() const
    {
        bool bOpen = false;
        return MayaResult.IsValid() && MayaResult->TryGetBoolField(TEXT("session_open"), bOpen) && bOpen;
    }

    bool Fail(const FString& Why)
    {
        Test->AddError(Why);
        bAbort = true;
        return true;
    }

    FLevelEditorViewportClient* LockedViewport(UCameraComponent* Camera) const
    {
        if (Camera)
        {
            for (FLevelEditorViewportClient* View : GEditor->GetLevelViewportClients())
            {
                if (View && View->GetWorld() == WorldPtr.Get() && View->IsVisible() && View->IsPerspective()
                    && View->GetCinematicActorLock().GetLockedActor() == Camera->GetOwner())
                {
                    return View;
                }
            }
        }
        return nullptr;
    }

    bool HasOriginals(ISequencer& Sequencer, const FMtoUSequenceEditorView& View) const
    {
        if (LevelOriginal.IsValid())
        {
            return View.HiddenActors.Num() == 1 && View.HiddenActors.Contains(LevelOriginal.Get());
        }
        TSet<AActor*> Expected;
        for (const FGuid& Id : {TargetGuid, SecondaryGuid})
        {
            if (!Id.IsValid())
            {
                continue;
            }
            for (const auto& Object : Sequencer.FindBoundObjects(Id, ShotId))
            {
                if (AActor* Original = Cast<AActor>(Object.Get()))
                {
                    if (Original == Actor.Get() || Original == SecondaryActor.Get()
                        || !View.HiddenActors.Contains(Original))
                    {
                        return false;
                    }
                    Expected.Add(Original);
                }
            }
        }
        return !Expected.IsEmpty() && View.HiddenActors.Num() == Expected.Num();
    }

    /** Observe once per engine frame, after the world has finished displaying. */
    void ObserveFrame()
    {
        const auto View = FMtoUSequenceEditor::GetView();
        if (bAbort || !View.bFollowing)
        {
            return;
        }
        ObserveDisplay(View);
        if (bStallViewport && !bAbort)
        {
            bStallViewport = false;
            auto* Client = LockedViewport(View.Camera.Get());
            if (!Client)
            {
                Fail(TEXT("The native viewport must be visible before the editor stalls."));
                return;
            }
            // Age Slate's last tick past the native 250 ms visibility threshold
            // without hiding the viewport or touching the Sequencer lock.
            FPlatformProcess::Sleep(0.35f);
            const bool bStale = !GEditor->GetLevelViewportClients().ContainsByPredicate([this](auto* Other)
            {
                return Other && Other->GetWorld() == WorldPtr.Get() && Other->IsPerspective()
                    && Other->AllowsCinematicControl() && Other->IsVisible();
            });
            const bool bLocked = Client->GetEditorViewportWidget().IsValid()
                && Client->GetCinematicActorLock().GetLockedActor() == View.Camera->GetOwner();
            Evidence->SetBoolField(TEXT("stale_viewport_with_lock"), bStale && bLocked);
            if (!bStale || !bLocked)
            {
                Fail(TEXT("The stall must expire visibility with the same viewport and native lock in place."));
            }
        }
    }

    void ObserveDisplay(const FMtoUSequenceEditorView& View)
    {
        const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin();
        const auto* Display = Source ? Source->GetLastDisplayedSampleForTest(TEXT("character")) : nullptr;
        if (!Display || Display->EngineFrame != GFrameCounter || Display->Group.Rows.IsEmpty())
        {
            return;
        }
        const auto Seq = SequencerWeak.Pin();
        if (!Seq || (HasSecondary() && Display != Source->GetLastDisplayedSampleForTest(SecondaryObjectId)))
        {
            Fail(TEXT("A following frame did not display the complete object set with its sequence."));
            return;
        }
        UCameraComponent* Cut = Seq->GetLastEvaluatedCameraCut().Get();
        const double Frame = Seq->GetGlobalTime().ConvertTo(Seq->GetRootDisplayRate()).AsDecimal();
        const bool bSameTime = FMath::IsNearlyEqual(Display->Group.SampleTime, Frame, 0.0001);
        const bool bLocked = View.bCameraLocked && View.Camera.Get() == Cut && LockedViewport(Cut);
        bool bMayaForeground = false;
#if PLATFORM_WINDOWS
        ::DWORD Foreground = 0;
        uint32 MayaPid = 0;
        ::GetWindowThreadProcessId(::GetForegroundWindow(), &Foreground);
        bMayaForeground = MayaResult && MayaResult->TryGetNumberField(TEXT("pid"), MayaPid)
            && MayaPid != 0 && Foreground == MayaPid;
#endif
        const bool bBackground = !FApp::HasFocus() && !FPlatformApplicationMisc::IsThisApplicationForeground();
        const bool bOriginals = HasOriginals(*Seq, View);
        auto Row = MakeShared<FJsonObject>();
        Row->SetNumberField(TEXT("engine_frame"), GFrameCounter);
        Row->SetNumberField(TEXT("generation"), Display->Group.Generation);
        Row->SetNumberField(TEXT("session"), Display->Group.Session);
        Row->SetNumberField(TEXT("maya_frame"), Display->Group.SampleTime);
        Row->SetNumberField(TEXT("scene_fps"), Display->Group.SceneFps);
        Row->SetNumberField(TEXT("root_frame"), Frame);
        Row->SetNumberField(TEXT("objects"), Display->Group.Rows.Num());
        Row->SetStringField(TEXT("camera"), GetNameSafe(Cut ? Cut->GetOwner() : nullptr));
        Row->SetBoolField(TEXT("locked"), bLocked);
        Row->SetBoolField(TEXT("background"), bBackground);
        Row->SetBoolField(TEXT("maya_foreground"), bMayaForeground);
        Row->SetBoolField(TEXT("originals"), bOriginals);
        Row->SetBoolField(TEXT("playback"), bMeasuringPlay);
        Samples.Add(MakeShared<FJsonValueObject>(Row));
        if (!bSameTime || !bLocked || !bOriginals)
        {
            Fail(FString::Printf(TEXT("Frame %llu Maya %.5f UE %.5f lock=%d originals=%d"),
                GFrameCounter, Display->Group.SampleTime, Frame, bLocked, bOriginals));
        }
        if (bMeasuringPlay)
        {
            PlayFrames.Add(Frame);
            if (bBackground && bMayaForeground)
            {
                BackgroundFrames.Add(Frame);
            }
        }
    }

    bool AtFrame(double Frame) const
    {
        if (Samples.IsEmpty())
        {
            return false;
        }
        const auto Last = Samples.Last()->AsObject();
        const auto Seq = SequencerWeak.Pin();
        const auto View = FMtoUSequenceEditor::GetView();
        const auto Source = MtoUGetActiveSource().Pin();
        const auto* Display = Source ? Source->GetLastDisplayedSampleForTest(TEXT("character")) : nullptr;
        return Display && Seq && View.bFollowing && View.bCameraLocked && View.HiddenPrimitives > 0
            && Last->GetNumberField(TEXT("engine_frame")) == double(Display->EngineFrame)
            && FMath::IsNearlyEqual(Last->GetNumberField(TEXT("maya_frame")), Frame, 0.0001)
            && FMath::IsNearlyEqual(Seq->GetGlobalTime().ConvertTo(Seq->GetRootDisplayRate()).AsDecimal(), Frame, 0.0001)
            && LockedViewport(Seq->GetLastEvaluatedCameraCut().Get()) && HasOriginals(*Seq, View);
    }

    bool MayaFollowing(bool bWanted) const
    {
        const auto Status = MayaStatus();
        bool bActive = false, bPending = false;
        return Status && Status->TryGetBoolField(TEXT("enabled"), bActive) && bActive == bWanted
            && Status->TryGetBoolField(TEXT("pending"), bPending) && !bPending
            && MayaPanelMode() == (bWanted ? TEXT("sequence") : TEXT("realtime"));
    }

    bool Released() const
    {
        const auto View = FMtoUSequenceEditor::GetView();
        const auto State = MtoUGetTimeControlView();
        const auto Seq = SequencerWeak.Pin();
        return !State.bFollowing && !State.bTransitioning && !View.bFollowing && View.HiddenActors.IsEmpty()
            && !View.bCameraLocked && (!Seq || Seq->IsPerspectiveViewportCameraCutEnabled() == bInitiallyLocked);
    }

    void AddButton(const FString& Action, const FString& Target = {}, const FString& Name = {})
    {
        Add(Action + TEXT(" ") + Target + TEXT(" ") + Name, 120.0,
            [this, Action, Target, Name]() { return SendOnce(Action, Target, Name); });
    }

    void AddMayaTime(double Frame, bool bRecordDisplay = false)
    {
        Add(FString::Printf(TEXT("Maya drag to %.4f"), Frame), 90.0, [this, Frame, bRecordDisplay, Id = -1]() mutable
        {
            if (Id < 0)
            {
                if (bRecordDisplay)
                {
                    const auto Source = MtoUGetActiveSource().Pin();
                    const auto* Previous = Source ? Source->GetLastDisplayedSampleForTest(TEXT("character")) : nullptr;
                    GenerationBeforeDrag = Previous ? Previous->Group.Generation : 0;
                    EngineFrameBeforeDrag = GFrameCounter;
                }
                auto Fields = MakeShared<FJsonObject>();
                Fields->SetNumberField(TEXT("frame"), Frame);
                Fields->SetBoolField(TEXT("preserve_undo"), true);
                Id = Driver.Send(TEXT("time"), Fields);
                return false;
            }
            return MayaAcked(Id) && FMath::IsNearlyEqual(MayaResult->GetNumberField(TEXT("maya_time")), Frame, 0.0001);
        });
    }

    void AddSeek(double Frame)
    {
        AddMayaTime(Frame);
        Add(TEXT("observe the full pose and locked cut in one frame"), 60.0,
            [this, Frame]() { return AtFrame(Frame); });
    }

    void AddSceneCheck(bool bBefore)
    {
        AddButton(TEXT("scene_state"));
        Add(bBefore ? TEXT("record Maya interaction state") : TEXT("verify Maya interaction state"), 15.0,
            [this, bBefore]()
        {
            const TSharedPtr<FJsonObject> Current = MayaResult->GetObjectField(TEXT("scene_state"));
            if (bBefore)
            {
                BeforeInteraction = Current;
                Evidence->SetObjectField(TEXT("maya_before"), Current);
            }
            else
            {
                Evidence->SetObjectField(TEXT("maya_after"), Current);
                if (!BeforeInteraction || !FJsonValue::CompareEqual(
                    FJsonValueObject(BeforeInteraction), FJsonValueObject(Current)))
                {
                    return Fail(TEXT("Maya time, cameras, view, playback settings, resolution or undo history changed."));
                }
                CheckPackages();
            }
            return true;
        });
    }

    void AddStart(bool bFromMaya, bool bExitCache = false)
    {
        AddMayaTime(OracleFrames[0]);
        AddSceneCheck(true);
        Add(TEXT("Maya shows the expected current root and level"), 120.0, [this]()
        {
            const auto Status = MayaStatus();
            if (!Status || !Root.IsValid() || !WorldPtr.IsValid() || !MayaControlEnabled(TEXT("sequence_start")))
            {
                return false;
            }
            const FString Level = Status->GetStringField(TEXT("level"));
            return Status->GetStringField(TEXT("sequence_path")) == Root->GetPathName()
                && Level.Contains(WorldPtr->GetName()) && !Status->GetStringField(TEXT("target")).IsEmpty()
                && Status->GetArrayField(TEXT("sublevels")).Num() >= WorldPtr->GetLevels().Num() - 1;
        });
        if (bFromMaya)
        {
            AddButton(TEXT("sequence_start"));
        }
        else
        {
            Add(TEXT("start from the Unreal panel"), 30.0, [this, bExitCache]()
            {
                FString Error, Code;
                return MtoURequestSequenceFollow(true, Error, Code, bExitCache) || Fail(Code + TEXT(" ") + Error);
            });
        }
        Add(TEXT("Maya owns time and the displayed pose is following"), 120.0, [this, bExitCache, LastError = FString()]() mutable
        {
            const auto State = MtoUGetTimeControlView();
            if (!State.bFollowing && !State.ErrorCode.IsEmpty() && !State.bTransitioning
                && MayaFollowing(false) && LastError != State.ErrorCode)
            {
                LastError = State.ErrorCode;
                Log(State.ErrorCode + TEXT(" ") + State.Error);
            }
            if (!MayaFollowing(true) || !AtFrame(OracleFrames[0]))
            {
                return false;
            }
            Test->TestTrue(TEXT("Maya retains the clock and exposes stop"),
                State.Authority == EMtoUTimeAuthority::Maya && MayaControlEnabled(TEXT("sequence_stop")));
            Test->TestFalse(TEXT("cache cannot start while following"), MayaControlEnabled(TEXT("cached")));
            Test->TestEqual(TEXT("both sides show the same mode revision"),
                MayaStatus()->GetIntegerField(TEXT("mode_revision")), State.ModeRevision);
            if (bExitCache)
            {
                Test->TestEqual(TEXT("cache exit keeps the session"), int32(MtoUGetPanelSessionView().PrimarySessionId), EntrySession);
                Test->TestTrue(TEXT("first follow sample after cache exit uses the requested Maya time"),
                    Samples.IsValidIndex(BeforeSwitch) && FMath::IsNearlyEqual(
                        Samples[BeforeSwitch]->AsObject()->GetNumberField(TEXT("maya_frame")), OracleFrames[0], 0.0001));
                Test->TestTrue(TEXT("cache released before follow"), Actor->GetCachePlaybackView().State == EMtoUCacheState::Idle);
            }
            EntrySession = int32(MtoUGetPanelSessionView().PrimarySessionId);
            return true;
        });
    }

    void AddStop(bool bFromMaya)
    {
        AddSeek(OracleFrames[0]);
        if (bFromMaya)
        {
            AddButton(TEXT("sequence_stop"));
        }
        else
        {
            Add(TEXT("stop from the Unreal panel"), 30.0, [this]()
            {
                FString Error, Code;
                return MtoURequestSequenceFollow(false, Error, Code) || Fail(Code + TEXT(" ") + Error);
            });
        }
        AddReturnedToRealtime();
        AddSceneCheck(false);
    }

    void AddReturnedToRealtime()
    {
        Add(TEXT("return to ordinary live poses on the original connection"), 60.0, [this]()
        {
            if (!Released() || !MayaFollowing(false) || !MayaConnected())
            {
                return false;
            }
            Test->TestEqual(TEXT("no reconnect"), int32(MtoUGetPanelSessionView().PrimarySessionId), EntrySession);
            CheckPackages();
            return true;
        });
    }

    void AddCameraUpdate()
    {
        Add(TEXT("wait for the current camera source and explicit update control"), 90.0, [this]()
        {
            const auto Status = MayaStatus();
            const auto Panel = MtoUGetPanelSessionView();
            if (!Status || Status->GetStringField(TEXT("sequence_path")) != Root->GetPathName()
                || Status->GetBoolField(TEXT("camera_pending")) || !MayaControlEnabled(TEXT("camera_update"))
                || !Panel.bConnected || !MayaReadyOn(int32(Panel.PrimarySessionId)))
            {
                return false;
            }
            if (ImportCount == 0)
            {
                CameraSession = int32(Panel.PrimarySessionId);
            }
            return int32(Panel.PrimarySessionId) == CameraSession
                || Fail(TEXT("Reconnected between camera updates."));
        });
        Add(TEXT("request a camera update from the Maya panel"), 120.0, [this]()
        {
            if (OnceId < 0)
            {
                CameraDialogs = MayaDialogCount();
            }
            return SendOnce(TEXT("camera_update"));
        });
        Add(TEXT("apply changed camera settings only when Maya shows the differences"), 600.0, [this]()
        {
            const auto Status = MayaStatus();
            FString Preview;
            if (MayaDialogCount() > CameraDialogs)
            {
                return Fail(TEXT("Unexpected dialog while inspecting the camera settings."));
            }
            if (!Status || !Status->TryGetStringField(TEXT("camera_preview"), Preview))
            {
                return false;
            }
            if (OnceId >= 0)
            {
                return SendOnce(TEXT("camera_apply"));
            }
            if (Preview.IsEmpty())
            {
                // The driver's click acknowledgement can still carry the pre-click snapshot.
                // An automatic import must have received this edit before we skip Apply.
                FString Digest;
                return !Status->GetBoolField(TEXT("camera_pending"))
                    && Status->TryGetStringField(TEXT("shots_digest"), Digest)
                    && !Digest.IsEmpty() && Digest != LastDigest;
            }
            if (ImportCount > 0 || !MayaControlEnabled(TEXT("camera_apply")))
            {
                return Fail(TEXT("A matching update must write immediately, and a changed one must offer Apply."));
            }
            Log(Preview);
            return SendOnce(TEXT("camera_apply"));
        });
        Add(TEXT("Maya imported this sequence and both digests agree"), 600.0, [this]()
        {
            const auto Status = MayaStatus();
            if (MayaDialogCount() > CameraDialogs)
            {
                return Fail(TEXT("Maya reported a dialog during the camera update. Inspect the recorded diagnostic."));
            }
            const TSharedPtr<FJsonObject>* Summary = nullptr;
            FString Digest, Path;
            if (!Status || !MayaResult->TryGetObjectField(TEXT("camera"), Summary)
                || !(*Summary)->TryGetStringField(TEXT("shots_digest"), Digest)
                || !(*Summary)->TryGetStringField(TEXT("sequence_path"), Path)
                || Path != Root->GetPathName() || Digest.Len() != 64
                || Digest != Status->GetStringField(TEXT("shots_digest"))
                || Status->GetBoolField(TEXT("camera_pending")) || Status->GetBoolField(TEXT("camera_update_available")))
            {
                return false;
            }
            double MaxError = 0.0;
            if (!(*Summary)->TryGetNumberField(TEXT("max_error_px"), MaxError)
                || !FMath::IsFinite(MaxError) || MaxError > 2.0)
            {
                return Fail(TEXT("The imported sequence exceeds the 2-pixel shot-package limit."));
            }
            Test->TestTrue(TEXT("A real camera edit changed the imported digest"),
                LastDigest.IsEmpty() || LastDigest != Digest);
            if (LastDigest.IsEmpty())
            {
                OriginalDigest = Digest;
            }
            LastDigest = Digest;
            const auto Size = (*Summary)->GetObjectField(TEXT("output_resolution"));
            Resolution = FIntPoint(Size->GetIntegerField(TEXT("width")), Size->GetIntegerField(TEXT("height")));
            const auto Panel = MtoUGetPanelSessionView();
            if (!Panel.bConnected || int32(Panel.PrimarySessionId) != CameraSession || !MayaReadyOn(CameraSession))
            {
                return Fail(TEXT("The camera import did not keep its original connection on both hosts."));
            }
            Evidence->SetNumberField(FString::Printf(TEXT("import_session_%d"), ImportCount), CameraSession);
            Evidence->SetObjectField(FString::Printf(TEXT("import_%d"), ImportCount++), *Summary);
            return Resolution.X > 0 && Resolution.Y > 0;
        });
    }

    /** Only the disposable project copy is used. No transaction, save or change to the binding. */
    bool EditCamera(bool bRestore)
    {
        if (!bRestore)
        {
            UMovieScene* Movie = Shot->GetMovieScene();
            UMovieSceneTrack* Track = Movie->GetCameraCutTrack();
            if (!Track)
            {
                return Fail(TEXT("The character shot has no camera cuts."));
            }
            for (UMovieSceneSection* Raw : Track->GetAllSections())
            {
                const auto* Cut = Cast<UMovieSceneCameraCutSection>(Raw);
                const FMovieSceneBinding* Camera = Cut
                    ? Movie->FindBinding(Cut->GetCameraBindingID().GetGuid()) : nullptr;
                if (!Camera)
                {
                    continue;
                }
                for (UMovieSceneTrack* CameraTrack : Camera->GetTracks())
                {
                    for (UMovieSceneSection* Section : CameraTrack->GetAllSections())
                    {
                        if (auto* Transform = Cast<UMovieScene3DTransformSection>(Section))
                        {
                            auto* X = Transform->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
                            if (X && (X->GetData().GetValues().Num() || X->GetDefault().IsSet()))
                            {
                                EditSection = Transform;
                                break;
                            }
                        }
                    }
                    if (EditSection.IsValid())
                    {
                        break;
                    }
                }
                if (EditSection.IsValid())
                {
                    break;
                }
            }
        }
        if (!EditSection.IsValid())
        {
            return Fail(TEXT("The disposable camera transform could not be resolved."));
        }
        auto* X = EditSection->GetChannelProxy().GetChannel<FMovieSceneDoubleChannel>(0);
        auto Values = X->GetData().GetValues();
        if (bRestore)
        {
            if (Values.Num() != 0)
            {
                Values[0].Value = OriginalX;
            }
            else
            {
                X->SetDefault(OriginalX);
            }
        }
        else if (Values.Num() != 0)
        {
            OriginalX = Values[0].Value;
            Values[0].Value += 10.0;
        }
        else
        {
            OriginalX = X->GetDefault().GetValue();
            X->SetDefault(OriginalX + 10.0);
        }
        EditSection->MarkAsChanged();
        if (const auto Seq = SequencerWeak.Pin())
        {
            Seq->NotifyMovieSceneDataChanged(EMovieSceneDataChangeType::TrackValueChanged);
        }
        if (bRestore)
        {
            EditSection.Reset();
        }
        return true;
    }

    void AddEditAndRefresh(bool bRestore)
    {
        Add(bRestore ? TEXT("restore the test key") : TEXT("edit a camera key on the disposable shot"),
            30.0, [this, bRestore]() { return EditCamera(bRestore); });
        Add(TEXT("the same source reports an update without silently importing"), 300.0, [this]()
        {
            const auto Status = MayaStatus();
            return Status && Status->GetBoolField(TEXT("camera_update_available"))
                && MayaResult->GetObjectField(TEXT("camera"))->GetStringField(TEXT("shots_digest")) == LastDigest;
        });
        AddCameraUpdate();
    }

    void RestorePictureViews()
    {
        if (GEditor && !PictureViews.IsEmpty())
        {
            for (auto* View : GEditor->GetLevelViewportClients())
            {
                if (PictureViews.Contains(View) && View->IsInGameView())
                {
                    View->SetGameView(false);
                }
            }
        }
        PictureViews.Reset();
    }

    void SaveViewport(FLevelEditorViewportClient& Client, const FString& Name)
    {
        auto* VP = Client.Viewport;
        TArray<FColor> Pixels;
        const FIntPoint Size = VP ? VP->GetSizeXY() : FIntPoint::ZeroValue;
        if (Size.X <= 0 || Size.Y <= 0 || !VP->ReadPixels(Pixels) || Pixels.Num() != Size.X * Size.Y)
        {
            Fail(TEXT("Could not read the visible level viewport."));
            return;
        }
        for (FColor& Pixel : Pixels)
        {
            Pixel.A = 255;
        }
        const FString Path = FPaths::Combine(EvidenceDir, Name + TEXT(".png"));
        Test->TestTrue(TEXT("save the live level view"),
            FImageUtils::SaveImageByExtension(*Path, FImageView(Pixels.GetData(), Size.X, Size.Y)));
    }

    // Explicit visual comparison only. The observer borrows a native lock
    // outside follow and returns it before checking the plugin's own lock.
    void AddNativePictures(const TArray<TSharedPtr<FJsonValue>>& Frames, const FString& Prefix)
    {
        if (!FParse::Param(FCommandLine::Get(), TEXT("MtoUSequencePictures")))
        {
            return;
        }
        for (int32 Index = 0; Index < Frames.Num(); ++Index)
        {
            const double Frame = Frames[Index]->AsNumber();
            const FString Label = FString::Printf(TEXT("%s_%02d"), *Prefix, Index);
            Add(Label + TEXT(" original in the native camera cut"), 45.0,
                [this, Frame, Label, Ready = uint64(0)]() mutable
            {
                const auto Seq = SequencerWeak.Pin();
                if (!Seq || (!Ready && !Released()))
                {
                    return Fail(TEXT("Cannot inspect the native view before the preview is released."));
                }
                if (!Ready)
                {
                    Seq->SetPerspectiveViewportCameraCutEnabled(true);
                    if (auto* Linker = Seq->GetEvaluationTemplate().GetEntitySystemLinker())
                    {
                        UMovieSceneCameraCutTrackInstance::ToggleCameraCutLock(Linker, true, true);
                    }
                    Seq->SetGlobalTime(FFrameRate::TransformTime(FFrameTime::FromDecimal(Frame),
                        Seq->GetRootDisplayRate(), Seq->GetRootTickResolution()), false);
                    Seq->ForceEvaluate();
                    Ready = GFrameCounter + 5;
                    return false;
                }
                UCameraComponent* Cut = Seq->GetLastEvaluatedCameraCut().Get();
                auto* Viewport = LockedViewport(Cut);
                if (GFrameCounter < Ready || !Viewport)
                {
                    return false;
                }
                int32 Meshes = 0;
                for (const auto& Object : Seq->FindBoundObjects(TargetGuid, ShotId))
                {
                    if (AActor* Original = Cast<AActor>(Object.Get()))
                    {
                        for (auto* Mesh : TInlineComponentArray<USkeletalMeshComponent*>(Original))
                        {
                            Meshes += Mesh->IsRegistered() && Mesh->GetSkeletalMeshAsset() ? 1 : 0;
                        }
                    }
                }
                auto Record = MakeShared<FJsonObject>();
                Record->SetStringField(TEXT("cut"), Cut->GetOwner()->GetName());
                Record->SetNumberField(TEXT("frame"), Seq->GetGlobalTime().ConvertTo(Seq->GetRootDisplayRate()).AsDecimal());
                Record->SetNumberField(TEXT("original_meshes"), Meshes);
                Evidence->SetObjectField(Label, Record);
                Test->TestTrue(TEXT("native cut at the same display frame"),
                    FMath::IsNearlyEqual(Frame, Record->GetNumberField(TEXT("frame")), 0.0001));
                SaveViewport(*Viewport, Label);
                if (!bInitiallyLocked)
                {
                    Seq->SetPerspectiveViewportCameraCutEnabled(false);
                    if (auto* Linker = Seq->GetEvaluationTemplate().GetEntitySystemLinker())
                    {
                        UMovieSceneCameraCutTrackInstance::ToggleCameraCutLock(Linker, false, true);
                    }
                }
                return true;
            });
        }
    }

    bool RequestProjection(const FString& Name, int32& Id)
    {
        const auto Seq = SequencerWeak.Pin();
        UCameraComponent* Cut = Seq ? Seq->GetLastEvaluatedCameraCut().Get() : nullptr;
        FLevelEditorViewportClient* Viewport = LockedViewport(Cut);
        if (!Cut || !Viewport || !Viewport->Viewport || Resolution.X <= 0 || Resolution.Y <= 0)
        {
            return Fail(TEXT("The projection check requires an imported and locked camera."));
        }
        FMinimalViewInfo View;
        FMtoUCameraSample Sample;
        FString Error;
        if (!FMtoUSequenceCameraSampler::CaptureCamera(*Cut, Resolution, Sample, View, Error))
        {
            return Fail(Error);
        }
        const FIntRect Full(FIntPoint::ZeroValue, Resolution);
        const auto Gate = FMtoUSequenceCameraSampler::ComputeApertureRect(Full, View);
        FSceneViewProjectionData Projection;
        Projection.SetViewRectangle(Full);
        FMinimalViewInfo::CalculateProjectionMatrixGivenViewRectangle(View,
            GetDefault<ULevelEditorViewportSettings>()->AspectRatioAxisConstraint.GetValue(), Gate, Projection);
        // Take independent world points at two depths in the *current locked cut*.
        // The Maya side uses the keyed master camera's actual rendering frustum.
        ExpectedPixels.Reset();
        TArray<TSharedPtr<FJsonValue>> Points;
        const auto Project = [&](const FVector& Position)
        {
            const FVector4 Clip = Projection.ProjectionMatrix.TransformFVector4(FVector4(Position, 1.0));
            return FVector2D(Gate.Min.X + 0.5 * (1.0 + Clip.X / Clip.W) * Gate.Width(),
                Gate.Min.Y + 0.5 * (1.0 - Clip.Y / Clip.W) * Gate.Height());
        };
        for (FVector Position : {FVector(0, 0, 400), FVector(-80, 50, 510), FVector(80, 50, 510),
            FVector(-80, -50, 510), FVector(80, -50, 510)})
        {
            const FVector World = Sample.LocationCm + Sample.Right * Position.X
                + Sample.Up * Position.Y + Sample.Forward * Position.Z;
            ExpectedPixels.Add(Project(Position));
            Points.Add(MakeShared<FJsonValueArray>(NumberArray({World.X, World.Y, World.Z})));
        }
        // Compare in-frame character landmarks to independently sampled Maya
        // joints as well. The sequence can cut away from the entire character.
        TArray<TSharedPtr<FJsonValue>> Joints;
        USkeletalMeshComponent* Primary = Actor->GetSkeletalMeshComponent();
        for (const auto& Joint : OracleJointsOf(false))
        {
            const FName Bone(*Joint->AsString());
            if (Primary->GetBoneIndex(Bone) == INDEX_NONE || !RequiredOf(false).Contains(Bone))
            {
                continue;
            }
            const FVector Delta = Primary->GetSocketLocation(Bone) - Sample.LocationCm;
            const FVector Position(Delta | Sample.Right, Delta | Sample.Up, Delta | Sample.Forward);
            if (Position.Z > 0.0)
            {
                const FVector2D Pixel = Project(Position);
                if (Pixel.X >= Gate.Min.X && Pixel.X < Gate.Max.X && Pixel.Y >= Gate.Min.Y && Pixel.Y < Gate.Max.Y)
                {
                    Joints.Add(Joint);
                    ExpectedPixels.Add(Pixel);
                }
            }
        }
        if (FParse::Param(FCommandLine::Get(), TEXT("MtoUSequencePictures")))
        {
            SaveViewport(*Viewport, Name);
        }
        auto Fields = MakeShared<FJsonObject>();
        Fields->SetArrayField(TEXT("joints"), Joints);
        Fields->SetArrayField(TEXT("world_cm"), Points);
        Id = Driver.Send(TEXT("imported_view"), Fields);
        return false;
    }

    void AddProjection(double Frame, FString Label)
    {
        AddSeek(Frame);
        Add(Label + TEXT(" compare the native cut and master camera"), 120.0,
            [this, Frame, Label, Id = -1, WaitUntil = uint64(0)]() mutable
        {
            if (!AtFrame(Frame))
            {
                return false;
            }
            if (Id < 0)
            {
                if (!WaitUntil)
                {
                    WaitUntil = GFrameCounter + 3;
                }
                return GFrameCounter >= WaitUntil && RequestProjection(Label, Id);
            }
            if (!MayaAcked(Id))
            {
                return false;
            }
            const auto Imported = MayaResult->GetObjectField(TEXT("imported_view"));
            const auto& Points = Imported->GetArrayField(TEXT("projection"));
            const auto& Size = Imported->GetArrayField(TEXT("size"));
            if (Points.Num() != ExpectedPixels.Num() || Size.Num() != 2
                || Size[0]->AsNumber() != Resolution.X || Size[1]->AsNumber() != Resolution.Y
                || Imported->GetStringField(TEXT("digest")) != LastDigest
                || Imported->GetStringField(TEXT("sequence_path")) != Root->GetPathName()
                || !FMath::IsNearlyEqual(Imported->GetNumberField(TEXT("frame")), Frame, 0.0001))
            {
                return Fail(TEXT("The masters report different frames, sources or gates."));
            }
            const FString Ids = Imported->GetStringField(TEXT("camera_id")) + TEXT("/")
                + Imported->GetStringField(TEXT("shape_id"));
            Test->TestTrue(TEXT("a camera update keeps both the transform and shape"),
                MasterIdentity.IsEmpty() || MasterIdentity == Ids);
            MasterIdentity = Ids;
            double Max = 0.0, MaxNdc = 0.0;
            for (int32 Index = 0; Index < Points.Num(); ++Index)
            {
                const auto& Point = Points[Index]->AsArray();
                const FVector2D Pixel((Point[0]->AsNumber() + 1.0) * 0.5 * Resolution.X,
                    (1.0 - Point[1]->AsNumber()) * 0.5 * Resolution.Y);
                const FVector2D Delta = ExpectedPixels[Index] - Pixel;
                Max = FMath::Max(Max, Delta.Size());
                MaxNdc = FMath::Max(MaxNdc, FVector2D(2.0 * Delta.X / Resolution.X, 2.0 * Delta.Y / Resolution.Y).Size());
            }
            const auto View = FMtoUSequenceEditor::GetView();
            Imported->SetNumberField(TEXT("live_max_error_px"), Max);
            Imported->SetNumberField(TEXT("live_max_error_ndc"), MaxNdc);
            Test->TestTrue(TEXT("live projection within the production screen tolerance"),
                FMath::IsFinite(MaxNdc) && MaxNdc < Fixture->GetNumberField(TEXT("screen_tolerance_ndc")));
            Imported->SetNumberField(TEXT("hidden_primitives"), View.HiddenPrimitives);
            const AActor* Owner = View.Camera.IsValid() ? View.Camera->GetOwner() : nullptr;
            if (!Owner || !LockedViewport(View.Camera.Get()))
            {
                return Fail(TEXT("The editor released its native camera during the comparison."));
            }
            Imported->SetStringField(TEXT("cut"), Owner->GetName());
            if (Label.StartsWith(TEXT("framing_")))
            {
                ComparedCameras.Add(Owner->GetFName());
            }
            Evidence->SetObjectField(Label, Imported);
            Log(FString::Printf(TEXT("%s frame %.4f cut %s error %.5f px, excluded %d primitives"),
                *Label, Frame, *Imported->GetStringField(TEXT("cut")), Max, View.HiddenPrimitives));
            Test->TestTrue(TEXT("live framing agrees within two output pixels"), FMath::IsFinite(Max) && Max <= 2.0);
            return true;
        });
    }

    bool RequestPoseEvidence(const FString& Label, const TCHAR* Action = TEXT("pose_evidence"))
    {
        if (PoseEvidenceId < 0)
        {
            auto Fields = MakeShared<FJsonObject>();
            Fields->SetStringField(TEXT("name"), Label);
            PoseEvidenceId = Driver.Send(Action, Fields);
            return false;
        }
        if (!MayaAcked(PoseEvidenceId))
        {
            return false;
        }
        PoseEvidenceId = -1;
        return true;
    }

    void ExpectPoseEvidence(const FString& Label)
    {
        ExpectedPoseDisplays.AddUnique(TEXT("ue-") + Label + TEXT(".json"));
    }

    void WritePoseEvidence(const FString& Label, double Frame, const TSharedPtr<FJsonObject>& Realtime = nullptr,
        const TCHAR* Prefix = TEXT("ue-"), const TSharedPtr<FJsonObject>& SequenceMorphVerdict = nullptr,
        const TSharedPtr<FJsonObject>& SequenceSample = nullptr)
    {
        auto Row = MakeShared<FJsonObject>();
        Row->SetNumberField(TEXT("frame"), Frame);
        Row->SetStringField(TEXT("engine"), FEngineVersion::Current().ToString());
        const auto Mode = MtoUGetTimeControlView();
        Row->SetStringField(TEXT("mode"), Mode.bFollowing ? TEXT("sequence")
            : Mode.Authority == EMtoUTimeAuthority::Cache ? TEXT("cached") : TEXT("realtime"));
        Row->SetNumberField(TEXT("mode_revision"), Mode.ModeRevision);
        const FMtoUCachePlaybackView Cache = Actor->GetCachePlaybackView();
        Row->SetNumberField(TEXT("cache_source_frame"), Cache.CurrentSourceFrame);
        Row->SetNumberField(TEXT("cache_frame_count"), Cache.FrameCount);
        if (Realtime)
        {
            Row->SetObjectField(TEXT("realtime"), Realtime);
        }
        if (SequenceMorphVerdict)
        {
            Row->SetObjectField(TEXT("morph_check"), SequenceMorphVerdict);
        }
        if (SequenceSample)
        {
            Row->SetObjectField(TEXT("sequence_sample"), SequenceSample);
        }
        auto Objects = MakeShared<FJsonObject>();
        Objects->SetObjectField(TEXT("character"), MtoUPoseEvidence::Actor(*Actor));
        if (SecondaryActor.IsValid())
        {
            Objects->SetObjectField(TEXT("secondary"), MtoUPoseEvidence::Actor(*SecondaryActor));
        }
        Row->SetObjectField(TEXT("objects"), Objects);
        WriteJsonFile(FPaths::Combine(EvidenceDir, Prefix + Label + TEXT(".json")), Row);
    }

    bool ReadRealtimeStamp(FString& Stamp, double& SampleFrame) const
    {
        const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveSource().Pin();
        const FMtoUAppliedDisplayGroup* Main = Source
            ? Source->GetLastDisplayedSampleForTest(TEXT("character")) : nullptr;
        const FMtoUAppliedDisplayGroup* Second = Source && HasSecondary()
            ? Source->GetLastDisplayedSampleForTest(TEXT("secondary")) : nullptr;
        if (!Main || (HasSecondary() && Main != Second)
            || !MtoUEditorPoseTest::UsesMayaPose(*Actor->GetSkeletalMeshComponent())
            || (HasSecondary() && !MtoUEditorPoseTest::UsesMayaPose(*SecondaryActor->GetSkeletalMeshComponent())))
        {
            return false;
        }
        Stamp = FString::Printf(TEXT("%llu/%llu/%llu"), Main->Group.Session, Main->Group.Epoch,
            Main->Group.Generation);
        SampleFrame = Main->Group.SampleTime;
        return true;
    }

    void AddPoseReferenceRealtime(int32 Index)
    {
        const FString Label = FString::Printf(TEXT("realtime-%d"), Index);
        ExpectPoseEvidence(Label);
        const double Frame = Fixture->GetArrayField(TEXT("oracle_frames"))[Index]->AsNumber();
        double TestDelay = 0.0;
        if (Index == 1)
        {
            Fixture->TryGetNumberField(TEXT("pose_realtime_test_delay"), TestDelay);
        }
        Add(Label + TEXT(": record the requested pose after all displays apply it"), 120.0,
            [this, Label, Frame, TestDelay, CommandId = -1, SentBefore = 0, PriorStamp = FString(),
                bObservedPriorAfterAck = false]() mutable
        {
            const TSharedPtr<FJsonObject>* Delivery = nullptr;
            const TOptional<FMtoURealtimeMetrics> Metrics = MtoUGetRealtimeMetrics(*Actor);
            int32 Sent = 0;
            FString Stamp;
            double SampleFrame = 0.0;
            // This scenario drives exactly one stopped pose at a time. Equal
            // counts rule out an outstanding older packet or a coalesced one.
            // Apply counts only generations finalized by every animation component.
            if (!MayaResult || !MayaResult->TryGetObjectField(TEXT("pose_delivery"), Delivery)
                || !(*Delivery)->TryGetNumberField(TEXT("sent"), Sent) || Sent < 1 || !Metrics.IsSet()
                || Metrics->Parse.Count != static_cast<uint64>(Sent)
                || Metrics->Retarget.Count != static_cast<uint64>(Sent)
                || Metrics->Apply.Count != static_cast<uint64>(Sent) || !ReadRealtimeStamp(Stamp, SampleFrame))
            {
                return false;
            }
            if (CommandId < 0)
            {
                SentBefore = Sent;
                PriorStamp = Stamp;
                if (LastRealtimeEvidenceStamp != Stamp)
                {
                    LastRealtimeEvidenceLabel = TEXT("initial");
                }
                auto Fields = MakeShared<FJsonObject>();
                Fields->SetStringField(TEXT("name"), Label);
                Fields->SetNumberField(TEXT("frame"), Frame);
                Fields->SetNumberField(TEXT("send_delay"), TestDelay);
                CommandId = Driver.Send(TEXT("pose_realtime"), Fields);
                return false;
            }
            const TSharedPtr<FJsonObject>* Request = nullptr;
            if (!MayaAcked(CommandId) || !MayaResult->TryGetObjectField(TEXT("realtime_pose"), Request))
            {
                return false;
            }
            bool bReuse = false;
            bObservedPriorAfterAck |= Sent == SentBefore && Stamp == PriorStamp;
            if ((*Request)->GetStringField(TEXT("label")) != Label
                || !(*Request)->TryGetBoolField(TEXT("reuse"), bReuse)
                || (*Request)->GetNumberField(TEXT("frame")) != Frame
                || (*Request)->GetIntegerField(TEXT("sent_before")) != SentBefore
                || (*Request)->GetStringField(TEXT("sha256")) != (*Delivery)->GetStringField(TEXT("sha256"))
                || Sent != SentBefore + (bReuse ? 0 : 1) || (Stamp == PriorStamp) != bReuse
                || (!bReuse && !FMath::IsNearlyEqual(SampleFrame, Frame, 1.e-4))
                || !RequestPoseEvidence(Label))
            {
                return false;
            }
            const double DeliverySeconds = (*Delivery)->GetNumberField(TEXT("seconds"))
                - (*Request)->GetNumberField(TEXT("seconds"));
            if (TestDelay > 0.0)
            {
                Test->TestTrue(TEXT("the delayed pose reaches Unreal only after the injected send delay"),
                    !bReuse && bObservedPriorAfterAck && DeliverySeconds >= TestDelay);
            }
            auto Record = MakeShared<FJsonObject>();
            Record->SetStringField(TEXT("sha256"), (*Delivery)->GetStringField(TEXT("sha256")));
            Record->SetStringField(TEXT("generation"), Stamp);
            Record->SetNumberField(TEXT("applied_maya_frame"), SampleFrame);
            Record->SetStringField(TEXT("prior_generation"), PriorStamp);
            Record->SetNumberField(TEXT("sent_before"), SentBefore);
            Record->SetNumberField(TEXT("sent"), Sent);
            Record->SetNumberField(TEXT("parsed"), Metrics->Parse.Count);
            Record->SetNumberField(TEXT("retargeted"), Metrics->Retarget.Count);
            Record->SetNumberField(TEXT("applied_to_all_components"), Metrics->Apply.Count);
            Record->SetNumberField(TEXT("readback_seconds"), FPlatformTime::Seconds());
            Record->SetBoolField(TEXT("observed_prior_display_after_ack"), bObservedPriorAfterAck);
            if (bReuse)
            {
                Record->SetStringField(TEXT("reused_from"), LastRealtimeEvidenceLabel);
            }
            else
            {
                Record->SetNumberField(TEXT("request_to_send_seconds"), DeliverySeconds);
            }
            LastRealtimeEvidenceStamp = Stamp;
            LastRealtimeEvidenceLabel = Label;
            WritePoseEvidence(Label, Frame, Record);
            return true;
        });
    }

    void AddPoseReferenceCache()
    {
        Add(TEXT("wait for a complete initial real-time display"), 60.0, [this]()
        {
            const auto Metrics = MtoUGetRealtimeMetrics(*Actor);
            return Metrics.IsSet() && Metrics->Apply.Count > 0 && MayaControlEnabled(TEXT("cached"));
        });
        Add(TEXT("select the Cached Playback panel"), 60.0, [this, bSelected = false]() mutable
        {
            if (!bSelected)
            {
                bSelected = SendOnce(TEXT("mode"), TEXT("cached"));
            }
            return bSelected && MayaPanelMode() == TEXT("cached") && MayaControlEnabled(TEXT("capture"));
        });
        const auto& Range = Fixture->GetArrayField(TEXT("pose_cache_range"));
        const int32 First = static_cast<int32>(Range[0]->AsNumber());
        const int32 Last = static_cast<int32>(Range[1]->AsNumber());
        const double CaptureTimeout = FMath::Max(1200.0, 120.0 + 2.0 * (Last - First + 1));
        Add(TEXT("capture and upload the fixed cache range"), CaptureTimeout, [this]()
        {
            if (HasSecondary())
            {
                Test->AddError(TEXT("Cached Playback evidence requires one object."));
                return true;
            }
            if (SnapshotId < 0)
            {
                if (MayaPanelMode() != TEXT("cached") || !MayaControlEnabled(TEXT("capture")))
                {
                    return false;
                }
                auto Fields = MakeShared<FJsonObject>();
                Fields->SetArrayField(TEXT("range"), Fixture->GetArrayField(TEXT("pose_cache_range")));
                SnapshotId = Driver.Send(TEXT("capture"), Fields);
                return false;
            }
            return MayaAcked(SnapshotId) && Actor->GetCachePlaybackView().State == EMtoUCacheState::Ready;
        });
        Add(TEXT("record the complete uploaded cache"), 120.0, [this]()
        {
            if (!RequestPoseEvidence(TEXT("cache"), TEXT("cache_evidence")))
            {
                return false;
            }
            WritePoseEvidence(TEXT("cache"), Actor->GetCachePlaybackView().CurrentSourceFrame);
            SnapshotId = -1;
            return true;
        });
        TArray<int32> SampleFrames;
        for (const int32 Frame : {First, First + (Last - First) / 2, Last})
        {
            SampleFrames.AddUnique(Frame);
        }
        for (const int32 Frame : SampleFrames)
        {
            ExpectPoseEvidence(FString::Printf(TEXT("cache-source-%d"), Frame));
            Add(FString::Printf(TEXT("seek and inspect full display at source frame %d"), Frame),
                30.0, [this, Frame]()
            {
                if (PoseEvidenceSettle == 0.0)
                {
                    if (!Test->TestTrue(TEXT("the installed cache can seek to the selected source frame"),
                            Actor->SeekCachedPlayback(Frame)))
                    {
                        return true;
                    }
                    PoseEvidenceSettle = FPlatformTime::Seconds() + 1.0;
                    return false;
                }
                if (FPlatformTime::Seconds() < PoseEvidenceSettle
                    || Actor->GetCachePlaybackView().CurrentSourceFrame != Frame)
                {
                    return false;
                }
                WritePoseEvidence(FString::Printf(TEXT("cache-source-%d"), Frame), Frame);
                PoseEvidenceSettle = 0.0;
                return true;
            });
        }
    }

    struct FSequenceMorphCheck
    {
        double MaxError = 0.0;
        TArray<TSharedPtr<FJsonValue>> Errors;
        TArray<TSharedPtr<FJsonValue>> Displays;
        FString InjectedCurve;
    };

    FSequenceMorphCheck CheckDisplayMorphs(bool bInject, bool bFollow = true)
    {
        FSequenceMorphCheck Check;
        const auto Error = [&Check](const FString& Message)
        {
            Check.Errors.Add(MakeShared<FJsonValueString>(Message));
        };
        const TSharedPtr<FJsonObject>* Snapshot = nullptr;
        const TSharedPtr<FJsonObject>* Objects = nullptr;
        double SnapshotTime = 0.0;
        if (!MayaResult || !MayaResult->TryGetObjectField(TEXT("snapshot"), Snapshot)
            || !(*Snapshot)->TryGetObjectField(TEXT("objects"), Objects)
            || !(*Snapshot)->TryGetNumberField(TEXT("time"), SnapshotTime)
            || (bFollow && !AtFrame(SnapshotTime)))
        {
            Error(TEXT("The displayed set differs from the evaluated Maya snapshot time."));
            return Check;
        }
        for (const bool bSecondary : {false, true})
        {
            if (bSecondary && !HasSecondary())
            {
                continue;
            }
            const FString ObjectId = bSecondary ? SecondaryObjectId : FString(TEXT("character"));
            const TSharedPtr<FJsonObject>* Row = nullptr;
            const TSharedPtr<FJsonObject>* Agreement = nullptr;
            const TSharedPtr<FJsonObject>* Weights = nullptr;
            const TArray<TSharedPtr<FJsonValue>>* Manifest = nullptr;
            const TArray<TSharedPtr<FJsonValue>>* Accepted = nullptr;
            AMtoULiveLinkActor* Owner = bSecondary ? SecondaryActor.Get() : Actor.Get();
            if (!Owner || !Owner->GetBinding() || !(*Objects)->TryGetObjectField(ObjectId, Row)
                || !(*Row)->TryGetObjectField(TEXT("morph_agreement"), Agreement)
                || !(*Agreement)->TryGetArrayField(TEXT("manifest"), Manifest)
                || !(*Agreement)->TryGetArrayField(TEXT("accepted"), Accepted)
                || !(*Agreement)->TryGetObjectField(TEXT("weights"), Weights))
            {
                Error(ObjectId + TEXT(" lacks the negotiated Maya Morph snapshot or an Unreal target"));
                continue;
            }
            int32 Session = 0;
            if (!(*Agreement)->TryGetNumberField(TEXT("session"), Session) || Session != EntrySession)
            {
                Error(ObjectId + TEXT(" has a Morph snapshot from a different connection"));
            }
            TSet<FName> ManifestNames;
            TSet<FName> AcceptedNames;
            for (const auto& Name : *Manifest)
            {
                ManifestNames.Add(FName(*Name->AsString()));
            }
            for (const auto& Name : *Accepted)
            {
                AcceptedNames.Add(FName(*Name->AsString()));
            }
            if (ManifestNames.Num() != Manifest->Num() || ManifestNames.Contains(NAME_None)
                || AcceptedNames.Num() != Accepted->Num() || (*Weights)->Values.Num() != AcceptedNames.Num())
            {
                Error(ObjectId + TEXT(" has inconsistent negotiated Maya Morph names and values"));
            }
            TArray<USkeletalMeshComponent*> Displays{Owner->GetSkeletalMeshComponent()};
            for (const auto& Part : Owner->GetCharacterPartComponents())
            {
                Displays.Add(Part);
            }
            TMap<USkeletalMesh*, int32> ExpectedMeshes;
            ++ExpectedMeshes.FindOrAdd(Owner->GetBinding()->SkeletalMesh);
            for (const FMtoUCharacterPart& Part : Owner->GetBinding()->AdditionalParts)
            {
                if (Part.bEnabled && Part.SkeletalMesh)
                {
                    ++ExpectedMeshes.FindOrAdd(Part.SkeletalMesh);
                }
            }
            TSet<FName> ShownAgreement;
            for (USkeletalMeshComponent* Display : Displays)
            {
                USkeletalMesh* Mesh = Display ? Display->GetSkeletalMeshAsset() : nullptr;
                int32* Remaining = ExpectedMeshes.Find(Mesh);
                if (!Mesh || !Display->IsRegistered() || !Remaining || *Remaining <= 0)
                {
                    Error(ObjectId + TEXT(" has a missing or unexpected display component"));
                    continue;
                }
                --*Remaining;
                auto Record = MakeShared<FJsonObject>();
                auto Compared = MakeShared<FJsonObject>();
                Record->SetStringField(TEXT("object"), ObjectId);
                Record->SetStringField(TEXT("component"), Display->GetName());
                Record->SetStringField(TEXT("mesh"), Mesh->GetPathName());
                Record->SetNumberField(TEXT("lod"), Display->GetPredictedLODLevel());
                Record->SetObjectField(TEXT("weights"), Compared);
                Check.Displays.Add(MakeShared<FJsonValueObject>(Record));
                for (const UMorphTarget* Morph : Mesh->GetMorphTargets())
                {
                    const FName Name = Morph->GetFName();
                    const bool bSent = ManifestNames.Contains(Name);
                    double MayaWeight = 0.0;
                    if (bSent)
                    {
                        ShownAgreement.Add(Name);
                        if (!AcceptedNames.Contains(Name)
                            || !(*Weights)->TryGetNumberField(Morph->GetName(), MayaWeight) || !FMath::IsFinite(MayaWeight))
                        {
                            Error(ObjectId + TEXT(" lacks a negotiated Maya value for ") + Morph->GetName());
                            continue;
                        }
                    }
                    else if (!bCompositionEvidence)
                    {
                        continue;
                    }
                    // A mesh introduced by a swap can have its own undeclared
                    // targets. They must stay zero even if a hidden rig animates.
                    if (bInject && bSent && Check.InjectedCurve.IsEmpty() && MayaWeight == 0.0)
                    {
                        Display->HandleExistingParallelEvaluationTask(true, true);
                        int32 MeshIndex = INDEX_NONE;
                        Mesh->FindMorphTargetAndIndex(Name, MeshIndex);
                        if (!Display->ActiveMorphTargets.Contains(Morph)
                            && Display->MorphTargetWeights.IsValidIndex(MeshIndex)
                            && Display->MorphTargetWeights[MeshIndex] == 0.0f)
                        {
                            Display->ActiveMorphTargets.Add(Morph, MeshIndex);
                            Display->MorphTargetWeights[MeshIndex] = 1.0f;
                            Check.InjectedCurve = Morph->GetName();
                            NegativeMorphDisplay = Display;
                            NegativeMorphTarget = Morph;
                            NegativeMorphIndex = MeshIndex;
                        }
                    }
                    const int32* Index = Display->ActiveMorphTargets.Find(Morph);
                    if (Index && !Display->MorphTargetWeights.IsValidIndex(*Index))
                    {
                        Error(ObjectId + TEXT(" has no Unreal display weight for ") + Morph->GetName());
                        continue;
                    }
                    // Unreal represents an inactive installed Morph Target as zero.
                    const double UnrealWeight = Index ? Display->MorphTargetWeights[*Index] : 0.0;
                    Compared->SetArrayField(Morph->GetName(), NumberArray({MayaWeight, UnrealWeight}));
                    if (!FMath::IsFinite(UnrealWeight))
                    {
                        Error(ObjectId + TEXT(" has a nonfinite Unreal display weight for ") + Morph->GetName());
                        continue;
                    }
                    Check.MaxError = FMath::Max(Check.MaxError, FMath::Abs(MayaWeight - UnrealWeight));
                }
                Record->SetNumberField(TEXT("compared"), Compared->Values.Num());
            }
            for (const auto& Expected : ExpectedMeshes)
            {
                if (Expected.Value != 0)
                {
                    Error(ObjectId + TEXT(" is missing a configured Unreal display"));
                }
            }
            if (!ShownAgreement.Includes(AcceptedNames))
            {
                Error(ObjectId + TEXT(" is missing negotiated Morph Targets on its active displays"));
            }
        }
        if (bInject && Check.InjectedCurve.IsEmpty())
        {
            Error(TEXT("the negative control could not find an agreed final-frame zero Morph"));
        }
        return Check;
    }

    struct FObjectOracle
    {
        double MaxWorld = 0.0, MaxMorph = 0.0, MaxExpectedMorph = 0.0;
        double MaxRotation = 0.0, MinMayaChange = 0.0;
        int32 Compared = 0, ComparedMorphs = 0, ComparedRotations = 0, MissingAxes = 0;
    };

    FObjectOracle CompareObjectOracle(int32 FrameIndex, bool bSecondary, const TSharedPtr<FJsonObject>& Row,
        const TSharedRef<FJsonObject>& Record)
    {
        FObjectOracle Out;
        AMtoULiveLinkActor* Owner = bSecondary ? SecondaryActor.Get() : Actor.Get();
        USkeletalMeshComponent* Primary = Owner->GetSkeletalMeshComponent();
        const TSharedPtr<FJsonObject> Joints = Row->GetObjectField(TEXT("joints"));
        TMap<FName, FOracleRotation>& Rotations =
            (bSecondary ? SecondaryOracleRotations : OracleRotations).FindOrAdd(FrameIndex);
        Rotations.Reset();
        const TSet<FName>& Required = RequiredOf(bSecondary);
        for (const TPair<FString, TSharedPtr<FJsonValue>>& Joint : Joints->Values)
        {
            const FName Bone(*Joint.Key);
            if (Primary->GetBoneIndex(Bone) == INDEX_NONE || !Required.Contains(Bone))
            {
                continue;
            }
            const TSharedPtr<FJsonObject> Entry = Joint.Value->AsObject();
            const FVector MayaWorld = ReadVector(Entry, TEXT("world"));
            const FVector Expected(MayaWorld.X, MayaWorld.Z, MayaWorld.Y);
            const FVector Shown = Primary->GetSocketLocation(Bone);
            Out.MaxWorld = FMath::Max(Out.MaxWorld, FVector::Distance(Expected, Shown));
            FQuat MayaRotation;
            if (MtoUGuiAcceptance::MayaWorldRotation(Entry, FQuat::Identity, MayaRotation))
            {
                Rotations.Add(Bone, {MayaRotation, Primary->GetSocketQuaternion(Bone)});
            }
            else
            {
                ++Out.MissingAxes;
            }
            Record->SetArrayField(Joint.Key, NumberArray({Shown.X, Shown.Y, Shown.Z,
                Expected.X, Expected.Y, Expected.Z}));
            ++Out.Compared;
        }
        // Morph weights: every reported Maya weight against each display of
        // this object that owns the target, read where the displays'
        // verification reads them.
        const TSharedPtr<FJsonObject>* Morphs = nullptr;
        TSharedRef<FJsonObject> MorphRecord = MakeShared<FJsonObject>();
        // Keep the unfiltered rig values in the snapshot (and the arms input).
        // For a swap the active contract, including zeros, supplies expectations.
        const auto Source = bCompositionEvidence ? Row->GetObjectField(TEXT("morph_agreement")) : Row;
        if (Source->TryGetObjectField(bCompositionEvidence ? TEXT("weights") : TEXT("morphs"), Morphs))
        {
            for (const TPair<FString, TSharedPtr<FJsonValue>>& Morph : (*Morphs)->Values)
            {
                const double Expected = Morph.Value->AsNumber();
                TArray<TSharedPtr<FJsonValue>> Shown;
                for (const double Weight : MtoUGuiAcceptance::DisplayedMorphWeights(*Owner, FName(*Morph.Key)))
                {
                    Out.MaxMorph = FMath::Max(Out.MaxMorph, FMath::Abs(Weight - Expected));
                    Shown.Add(MakeShared<FJsonValueNumber>(Weight));
                }
                if (Shown.Num() > 0)
                {
                    ++Out.ComparedMorphs;
                    Out.MaxExpectedMorph = FMath::Max(Out.MaxExpectedMorph, FMath::Abs(Expected));
                    TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
                    Entry->SetNumberField(TEXT("maya"), Expected);
                    Entry->SetArrayField(TEXT("displays"), Shown);
                    MorphRecord->SetObjectField(Morph.Key, Entry);
                }
            }
        }
        const TArray<TSharedPtr<FJsonValue>>* Keyed = nullptr;
        if (!bSecondary && Fixture->GetObjectField(TEXT("maya"))->TryGetArrayField(TEXT("keyed_morphs"), Keyed))
        {
            for (const auto& Name : *Keyed)
            {
                Test->TestTrue(*FString::Printf(TEXT("the keyed Morph %s reached a display"), *Name->AsString()),
                    MorphRecord->HasField(Name->AsString()));
            }
        }
        Record->SetObjectField(TEXT("morphs"), MorphRecord);
        Record->SetNumberField(TEXT("max_morph"), Out.MaxMorph);
        // Bone rotations: each display's rotation change since the first
        // oracle frame must be Maya's change, which a pose sampled at another
        // frame would miss. That holds only if Maya's pose differs from every
        // earlier oracle frame's.
        const TMap<FName, FOracleRotation>* First = (bSecondary ? SecondaryOracleRotations : OracleRotations).Find(0);
        if (FrameIndex > 0 && First)
        {
            TSharedRef<FJsonObject> RotationRecord = MakeShared<FJsonObject>();
            for (const TPair<FName, FOracleRotation>& Pair : Rotations)
            {
                if (const FOracleRotation* Base = First->Find(Pair.Key))
                {
                    const FQuat MayaChange = Pair.Value.Maya * Base->Maya.Inverse();
                    const FQuat ShownChange = Pair.Value.Shown * Base->Shown.Inverse();
                    const double Error = FMath::RadiansToDegrees(MayaChange.AngularDistance(ShownChange));
                    Out.MaxRotation = FMath::Max(Out.MaxRotation, Error);
                    ++Out.ComparedRotations;
                    RotationRecord->SetNumberField(Pair.Key.ToString(), Error);
                }
            }
            Record->SetObjectField(TEXT("rotation_error_deg"), RotationRecord);
            Out.MinMayaChange = TNumericLimits<double>::Max();
            for (int32 Earlier = 0; Earlier < FrameIndex; ++Earlier)
            {
                double Change = 0.0;
                if (const TMap<FName, FOracleRotation>* Before =
                        (bSecondary ? SecondaryOracleRotations : OracleRotations).Find(Earlier))
                {
                    for (const TPair<FName, FOracleRotation>& Pair : Rotations)
                    {
                        if (const FOracleRotation* Then = Before->Find(Pair.Key))
                        {
                            Change = FMath::Max(Change, FMath::RadiansToDegrees(Pair.Value.Maya.AngularDistance(Then->Maya)));
                        }
                    }
                }
                Out.MinMayaChange = FMath::Min(Out.MinMayaChange, Change);
            }
        }
        Record->SetNumberField(TEXT("max_rotation_error_deg"), Out.MaxRotation);
        Record->SetNumberField(TEXT("min_maya_rotation_change_deg"), Out.MinMayaChange);
        Record->SetNumberField(TEXT("max_world_cm"), Out.MaxWorld);
        return Out;
    }

    /** The assertions of one object's oracle. */
    void CheckObjectOracle(int32 FrameIndex, double Frame, bool bSecondary, const FObjectOracle& Result)
    {
        const FString Who = bSecondary ? TEXT("second object") : TEXT("character");
        Log(FString::Printf(TEXT("oracle frame %.1f %s: %d bones, max world %.4f cm"),
            Frame, *Who, Result.Compared, Result.MaxWorld));
        Test->TestTrue(*FString::Printf(TEXT("oracle compares the %s's bones"), *Who), Result.Compared >= 3);
        if (Result.MissingAxes > 0)
        {
            Test->AddError(FString::Printf(TEXT("oracle frame %.1f: the Maya driver's snapshot has no world axes for %d bones of the %s; the fixture's maya.driver predates the bone-rotation oracle, so bone rotations are not compared"),
                Frame, Result.MissingAxes, *Who));
        }
        else if (FrameIndex > 0)
        {
            const double Tolerance = Fixture->HasField(TEXT("rotation_tolerance_deg"))
                ? Fixture->GetNumberField(TEXT("rotation_tolerance_deg")) : 0.5;
            Log(FString::Printf(TEXT("oracle frame %.1f, %s: %d bone rotations since the first sample, max error %.4f deg; Maya's pose differs from every earlier oracle frame's by at least %.2f deg"),
                Frame, *Who, Result.ComparedRotations, Result.MaxRotation,
                Result.MinMayaChange));
            Test->TestTrue(*FString::Printf(TEXT("oracle compares the %s's bone rotations"), *Who),
                Result.ComparedRotations >= 3);
            if (!Test->TestTrue(*FString::Printf(TEXT("the %s's oracle bone rotations differ from every earlier oracle frame's"), *Who),
                Result.MinMayaChange > 10.0 * Tolerance))
            {
                Log(FString::Printf(TEXT("oracle frame %.1f cannot be told from an earlier oracle frame for the %s: their Maya times lie a whole number of key periods (2 * maya.key_step) apart or symmetrically about a key, or the scene's own animation holds still there. Change maya.key_step or oracle_frames in the fixture."),
                    Frame, *Who));
            }
            Test->TestTrue(*FString::Printf(TEXT("the %s's displays show Maya's bone rotations of the oracle frame"), *Who),
                Result.MaxRotation < Tolerance);
        }
        const TSharedPtr<FJsonObject> Maya = Fixture->GetObjectField(TEXT("maya"));
        const TSharedPtr<FJsonObject> MayaObject = bSecondary ? Maya->GetObjectField(TEXT("secondary")) : Maya;
        const TArray<TSharedPtr<FJsonValue>>* KeyedMorphs = nullptr;
        const bool bKeyed = !bSecondary && MayaObject->TryGetArrayField(TEXT("keyed_morphs"), KeyedMorphs)
            && KeyedMorphs->Num() > 0;
        if (bKeyed || MayaObject->HasField(TEXT("morph_namespace")))
        {
            Log(FString::Printf(TEXT("oracle frame %.1f, %s: %d morphs, max Maya weight %.3f, max delta %.5f"),
                Frame, *Who, Result.ComparedMorphs, Result.MaxExpectedMorph, Result.MaxMorph));
            if (bKeyed)
            {
                Test->TestTrue(TEXT("every keyed Morph is shown by a display"), Result.ComparedMorphs >= KeyedMorphs->Num());
            }
            else
            {
                Test->TestTrue(*FString::Printf(TEXT("the %s's displays show some of Maya's animated Morphs"), *Who),
                    Result.ComparedMorphs >= 1);
            }
            Test->TestTrue(*FString::Printf(TEXT("the %s's oracle Morph weights are non-zero"), *Who),
                Result.MaxExpectedMorph > 0.05);
            Test->TestTrue(*FString::Printf(TEXT("the %s's displays show Maya's Morph weights"), *Who),
                Result.MaxMorph < Fixture->GetNumberField(TEXT("morph_tolerance")));
        }
        Test->TestTrue(*FString::Printf(TEXT("the displayed %s matches Maya in level world"), *Who),
            Result.MaxWorld < Fixture->GetNumberField(TEXT("world_tolerance_cm")));
    }

    /** The snapshot row of one object; a driver without object rows reports the character only. */
    TSharedPtr<FJsonObject> SnapshotRow(const TSharedPtr<FJsonObject>& Snapshot, bool bSecondary) const
    {
        const TSharedPtr<FJsonObject>* Objects = nullptr;
        if (Snapshot->TryGetObjectField(TEXT("objects"), Objects))
        {
            const TSharedPtr<FJsonObject>* Row = nullptr;
            if ((*Objects)->TryGetObjectField(bSecondary ? SecondaryObjectId : TEXT("character"), Row))
            {
                return *Row;
            }
        }
        return bSecondary ? nullptr : Snapshot;
    }

    struct FReferenceSample
    {
        int32 Sent = 0;
        uint64 Epoch = 0, Generation = 0, Applied = 0;
        FString Content;
        TSharedRef<FJsonObject> Record = MakeShared<FJsonObject>();

        bool Follows(const FReferenceSample& Previous, bool bReuse) const
        {
            const int32 Delta = bReuse ? 0 : 1;
            return Epoch == Previous.Epoch && Sent == Previous.Sent + Delta
                && Applied == Previous.Applied + Delta && Generation == Previous.Generation + Delta;
        }
    };

    TOptional<FReferenceSample> ReferenceSample(double Frame, bool bFollow) const
    {
        const auto Source = MtoUGetActiveSource().Pin();
        const auto* Display = Source ? Source->GetLastDisplayedSampleForTest(TEXT("character")) : nullptr;
        const auto Panel = MtoUGetPanelSessionView();
        const auto& Mode = Panel.TimeControl;
        const TSharedPtr<FJsonObject>* Delivery = nullptr;
        if (!Display || !Panel.bConnected || Panel.PrimarySessionId != uint64(EntrySession)
            || !SetConnected() || !MayaReadyOn(EntrySession) || !MayaFollowing(bFollow)
            || (bFollow ? !AtFrame(Frame) : !Released())
            || Mode.Authority != EMtoUTimeAuthority::Maya || Mode.bFollowing != bFollow
            || !MayaResult->TryGetObjectField(TEXT("pose_delivery"), Delivery)
            || (*Delivery)->GetIntegerField(TEXT("mode_revision")) != (bFollow ? Mode.ModeRevision : 0)
            || !FMath::IsNearlyEqual((*Delivery)->GetNumberField(TEXT("frame")), Frame, 0.0001)
            || !FMath::IsNearlyEqual(MayaResult->GetNumberField(TEXT("maya_time")), Frame, 0.0001)
            || !FMath::IsNearlyEqual(Display->Group.SampleTime, Frame, 0.0001)
            || Display->Group.Session != Panel.PrimarySessionId || Display->Group.Rows.Num() != (HasSecondary() ? 2 : 1)
            || Source->FindNegotiatedActorOnGameThread(TEXT("character")) != Actor.Get()
            || !ShowsComposition(*Actor, *Binding)
            || (HasSecondary() && (Source->GetLastDisplayedSampleForTest(SecondaryObjectId) != Display
                || Source->FindNegotiatedActorOnGameThread(SecondaryObjectId) != SecondaryActor.Get()
                || !ShowsComposition(*SecondaryActor, *SecondaryBinding))))
        {
            return {};
        }
        const auto Metrics = MtoUGetRealtimeMetrics(*Actor);
        if (!Metrics.IsSet())
        {
            return {};
        }
        FReferenceSample Sample;
        Sample.Sent = (*Delivery)->GetIntegerField(TEXT("sent"));
        Sample.Content = (*Delivery)->GetStringField(TEXT("sha256"));
        Sample.Applied = Metrics->Apply.Count;
        Sample.Epoch = Display->Group.Epoch;
        Sample.Generation = Display->Group.Generation;
        if (Sample.Sent <= 0 || Sample.Content.IsEmpty() || Sample.Applied == 0)
        {
            return {};
        }
        Sample.Record->SetObjectField(TEXT("delivery"), *Delivery);
        Sample.Record->SetNumberField(TEXT("session"), Display->Group.Session);
        Sample.Record->SetNumberField(TEXT("epoch"), Sample.Epoch);
        Sample.Record->SetNumberField(TEXT("generation"), Sample.Generation);
        Sample.Record->SetNumberField(TEXT("engine_frame"), Display->EngineFrame);
        Sample.Record->SetNumberField(TEXT("applied"), Sample.Applied);
        Sample.Record->SetNumberField(TEXT("objects"), Display->Group.Rows.Num());
        Sample.Record->SetNumberField(TEXT("maya_frame"), Display->Group.SampleTime);
        Sample.Record->SetNumberField(TEXT("components"), 1 + Actor->GetCharacterPartComponents().Num()
            + (HasSecondary() ? 1 + SecondaryActor->GetCharacterPartComponents().Num() : 0));
        if (bFollow)
        {
            Sample.Record->SetNumberField(TEXT("root_frame"), Samples.Last()->AsObject()->GetNumberField(TEXT("root_frame")));
        }
        return Sample;
    }

    void AddOracle(int32 Index, bool bArms = false, bool bFull = false)
    {
        const FString Label = bArms ? TEXT("arms") : FString::Printf(TEXT("sequence-%d"), Index);
        const double Frame = OracleFrames[Index];
        // AddStart already sought and verified the first reference stop.
        // Evaluating it twice changes stateful rig joints before the recording.
        if (!bFull || Index != 0)
        {
            AddSeek(Frame);
        }
        AddButton(TEXT("snapshot"));
        if (bFull)
        {
            ExpectPoseEvidence(Label);
            Add(Label + TEXT(" verify every negotiated Morph and save both displays"), 120.0, [this, Label, Index, Frame]()
            {
                if (!RequestPoseEvidence(Label))
                {
                    return false;
                }
                const auto Sample = ReferenceSample(Frame, true);
                const bool bRepeat = Index > 0 && Frame == OracleFrames[Index - 1];
                if (!Sample.IsSet() || (Index > 0 && !Sample->Follows(LastReference, bRepeat)))
                {
                    return Fail(Label + TEXT(": the completed Maya send and the displayed group did not advance together."));
                }
                if (Index == 0)
                {
                    ReferenceHashes.Reset();
                }
                if (const FString* Prior = ReferenceHashes.Find(Frame); Prior && *Prior != Sample->Content)
                {
                    return Fail(Label + TEXT(": returning to the same frame changed the pose payload."));
                }
                ReferenceHashes.Add(Frame, Sample->Content);
                Sample->Record->SetBoolField(TEXT("reused"), bRepeat);
                LastReference = *Sample;
                const bool bInject = Index == OracleFrames.Num() - 1
                    && FParse::Param(FCommandLine::Get(), TEXT("MtoUPoseNegativeMorph"));
                const FSequenceMorphCheck Check = CheckDisplayMorphs(bInject);
                const double Tolerance = Fixture->GetNumberField(TEXT("morph_tolerance"));
                const bool bOK = Check.Errors.IsEmpty() && Check.MaxError < Tolerance;
                const auto Verdict = MakeShared<FJsonObject>();
                Verdict->SetBoolField(TEXT("passed"), bOK);
                Verdict->SetNumberField(TEXT("max_error"), Check.MaxError);
                Verdict->SetNumberField(TEXT("tolerance"), Tolerance);
                Verdict->SetArrayField(TEXT("errors"), Check.Errors);
                Verdict->SetArrayField(TEXT("displays"), Check.Displays);
                Verdict->SetStringField(TEXT("negative_control_curve"), Check.InjectedCurve);
                Test->TestTrue(*FString::Printf(TEXT("%s actual Morph delta %.7f (limit %.6f), %d coverage errors"),
                    *Label, Check.MaxError, Tolerance, Check.Errors.Num()), bOK);
                WritePoseEvidence(Label, Frame, nullptr, bOK ? TEXT("ue-") : TEXT("failed-ue-"), Verdict, Sample->Record);
                if (USkeletalMeshComponent* Display = NegativeMorphDisplay.Get())
                {
                    Display->ActiveMorphTargets.Remove(NegativeMorphTarget);
                    Display->MorphTargetWeights[NegativeMorphIndex] = 0.0f;
                    NegativeMorphDisplay.Reset();
                }
                return true;
            });
            return;
        }
        Add(Label + TEXT(" inspect actual bones and Morphs"), 45.0, [this, Index, Frame, bArms]()
        {
            if (!AtFrame(Frame))
            {
                return Fail(TEXT("The stopped Maya pose no longer matches the Unreal frame."));
            }
            const FString File = bArms ? TEXT("oracle-arms.json") : FString::Printf(TEXT("oracle-%d.json"), Index);
            return InspectOracle(Index, Frame, File, bArms, MakeShared<FJsonObject>());
        });
    }

    /** Keep the reference exports and their exit check untouched. This second
     * follow uses a key the driver created in the unsaved test scene. */
    void AddSameFrameEdit(const FString& Curve)
    {
        const double Frame = OracleFrames.Last();
        const auto Proof = MakeShared<FJsonObject>();
        AddMayaTime(Frame);
        AddButton(TEXT("sequence_start"));
        Add(TEXT("return to the same complete pose before editing"), 60.0, [this, Frame, Curve, Proof]()
        {
            const auto Sample = ReferenceSample(Frame, true);
            if (!Sample.IsSet())
            {
                return false;
            }
            const auto Weights = MtoUGuiAcceptance::DisplayedMorphWeights(*Actor, FName(*Curve));
            if (Weights.IsEmpty() || Sample->Content != LastReference.Content)
            {
                return Fail(TEXT("The edit needs the original pose and a visible keyed Morph."));
            }
            LastReference = *Sample;
            Proof->SetObjectField(TEXT("before"), Sample->Record);
            Proof->SetNumberField(TEXT("weight_before"), Weights[0]);
            return true;
        });
        AddButton(TEXT("end_pose_edit"));
        AddButton(TEXT("snapshot"));
        Add(TEXT("one edit updates the complete displayed group without moving time"), 60.0,
            [this, Frame, Curve, Proof]()
        {
            const auto Sample = ReferenceSample(Frame, true);
            if (!Sample.IsSet() || Sample->Sent <= LastReference.Sent || Sample->Applied <= LastReference.Applied)
            {
                return false;
            }
            const auto Edit = MayaResult->GetObjectField(TEXT("end_pose_edit"));
            const double Before = Edit->GetNumberField(TEXT("before"));
            const double Value = Edit->GetNumberField(TEXT("value"));
            const double Tolerance = Fixture->GetNumberField(TEXT("morph_tolerance"));
            const auto Check = CheckDisplayMorphs(false);
            const auto Weights = MtoUGuiAcceptance::DisplayedMorphWeights(*Actor, FName(*Curve));
            if (!Sample->Follows(LastReference, false) || Sample->Content == LastReference.Content
                || Edit->GetStringField(TEXT("curve")) != Curve || Edit->GetNumberField(TEXT("time")) != Frame
                || FMath::Abs(Before - Proof->GetNumberField(TEXT("weight_before"))) >= Tolerance
                || FMath::Abs(Value - Before) <= Tolerance || Weights.IsEmpty()
                || Weights.ContainsByPredicate([Value, Tolerance](double Weight)
                    { return !FMath::IsFinite(Weight) || FMath::Abs(Weight - Value) >= Tolerance; })
                || !Check.Errors.IsEmpty() || Check.MaxError >= Tolerance)
            {
                return Fail(TEXT("The same-frame edit did not produce one matching Maya and Unreal pose."));
            }
            LastReference = *Sample;
            Proof->SetObjectField(TEXT("edit"), Edit);
            Proof->SetObjectField(TEXT("edited"), Sample->Record);
            Proof->SetArrayField(TEXT("displays"), Check.Displays);
            Proof->SetNumberField(TEXT("weight_after"), Weights[0]);
            Proof->SetNumberField(TEXT("max_morph_error"), Check.MaxError);
            return true;
        });
        // The key itself changes undo history. Stopping must leave that exact
        // history, the playhead, and the artist's edited pose in place.
        AddButton(TEXT("scene_state"));
        Add(TEXT("record Maya immediately before ending the edited preview"), 15.0, [this, Proof]()
        {
            Proof->SetObjectField(TEXT("maya_before_stop"), MayaResult->GetObjectField(TEXT("scene_state")));
            return true;
        });
        AddButton(TEXT("sequence_stop"));
        AddReturnedToRealtime();
        AddButton(TEXT("scene_state"));
        Add(TEXT("ordinary realtime retains the edit after releasing the sequence"), 60.0, [this, Frame, Curve, Proof]()
        {
            const auto Sample = ReferenceSample(Frame, false);
            if (!Sample.IsSet() || Sample->Applied <= LastReference.Applied)
            {
                return false;
            }
            const auto Current = MayaResult->GetObjectField(TEXT("scene_state"));
            const auto Weights = MtoUGuiAcceptance::DisplayedMorphWeights(*Actor, FName(*Curve));
            if (!Sample->Follows(LastReference, false) || Sample->Content != LastReference.Content
                || Weights.IsEmpty() || Weights[0] != Proof->GetNumberField(TEXT("weight_after"))
                || !FJsonValue::CompareEqual(FJsonValueObject(Proof->GetObjectField(TEXT("maya_before_stop"))),
                    FJsonValueObject(Current)))
            {
                return Fail(TEXT("Ending follow changed the edited pose or Maya interaction state."));
            }
            Proof->SetObjectField(TEXT("realtime"), Sample->Record);
            Proof->SetObjectField(TEXT("maya_after_stop"), Current);
            WriteJsonFile(FPaths::Combine(EvidenceDir, TEXT("same-frame-edit.json")), Proof);
            return true;
        });
    }

    bool InspectOracle(int32 Index, double Frame, const FString& File, bool bArms,
        const TSharedRef<FJsonObject>& Record, bool bFollow = true)
    {
        const auto Snapshot = MayaResult->GetObjectField(TEXT("snapshot"));
        if (!FMath::IsNearlyEqual(Snapshot->GetNumberField(TEXT("time")), Frame, 0.0001))
        {
            return Fail(TEXT("The Maya snapshot is for a different frame."));
        }
        if (bCompositionEvidence)
        {
            // For realtime the caller has already matched the displayed
            // generation and both objects to Frame on this connection.
            const auto Check = CheckDisplayMorphs(false, bFollow);
            Record->SetArrayField(TEXT("display_morphs"), Check.Displays);
            Record->SetArrayField(TEXT("morph_errors"), Check.Errors);
            Record->SetNumberField(TEXT("max_display_error"), Check.MaxError);
            Test->TestTrue(TEXT("the current displays show all agreed Morphs and no residual weights"),
                Check.Errors.IsEmpty() && Check.MaxError < Fixture->GetNumberField(TEXT("morph_tolerance")));
        }
        for (bool bSecondary : {false, true})
        {
            if (bSecondary && !HasSecondary())
            {
                continue;
            }
            const auto Row = SnapshotRow(Snapshot, bSecondary);
            if (!Row)
            {
                return Fail(TEXT("An active character is missing from the Maya snapshot."));
            }
            auto Object = MakeShared<FJsonObject>();
            const auto Check = CompareObjectOracle(Index, bSecondary, Row, Object);
            CheckObjectOracle(Index, Frame, bSecondary, Check);
            Record->SetObjectField(bSecondary ? SecondaryObjectId : TEXT("character"), Object);
            if (bSecondary && (bArms || (ArmsMesh.IsValid() && SecondaryBinding->SkeletalMesh == ArmsMesh.Get())))
            {
                CheckArmsDisplay(Frame, Object);
                Test->TestTrue(TEXT("the arm display shows animated Morphs"), Check.ComparedMorphs > 0);
            }
        }
        Record->SetObjectField(TEXT("maya_snapshot"), Snapshot);
        WriteJsonFile(FPaths::Combine(EvidenceDir, File), Record);
        return true;
    }

    bool MayaReadyOn(int32 Session) const
    {
        const TArray<TSharedPtr<FJsonValue>>* Connections = nullptr;
        if (!MayaResult->TryGetArrayField(TEXT("connections"), Connections) || Connections->IsEmpty())
        {
            return false;
        }
        const auto Current = Connections->Last()->AsObject();
        int32 Id = 0;
        return Session > 0 && Current->TryGetNumberField(TEXT("session_id"), Id) && Id == Session
            && Current->GetBoolField(TEXT("ready")) && !Current->GetBoolField(TEXT("reconnecting"));
    }

    static bool ShowsComposition(const AMtoULiveLinkActor& Owner, const UMtoULiveLinkBinding& Target)
    {
        const auto Displays = [](const USkeletalMeshComponent* Component, const USkeletalMesh* Mesh)
        {
            return Component && Mesh && Component->GetSkeletalMeshAsset() == Mesh && Component->IsRegistered()
                && Component->IsVisible() && MtoUEditorPoseTest::UsesMayaPose(*Component);
        };
        if (Owner.GetBinding() != &Target || !Displays(Owner.GetSkeletalMeshComponent(), Target.SkeletalMesh))
        {
            return false;
        }
        TArray<USkeletalMesh*> Parts;
        for (const auto& Part : Target.AdditionalParts)
        {
            if (Part.bEnabled && Part.SkeletalMesh)
            {
                Parts.Add(Part.SkeletalMesh);
            }
        }
        for (const auto& Component : Owner.GetCharacterPartComponents())
        {
            USkeletalMesh* Mesh = Component ? Component->GetSkeletalMeshAsset() : nullptr;
            if (!Displays(Component.Get(), Mesh) || !Parts.RemoveSingle(Mesh))
            {
                return false;
            }
        }
        return Parts.IsEmpty();
    }

    /** Ordinary realtime deduplicates poses. Leave the starting pose, then return
     * to it, requiring a new complete display for each of the two drags. */
    void AddRealtimeOracles(const FString& Stage, bool bHoldRoot = false)
    {
        for (int32 Index : {1, 0})
        {
            const double Frame = OracleFrames[Index];
            AddMayaTime(Frame, true);
            AddButton(TEXT("snapshot"));
            Add(Stage + FString::Printf(TEXT(": ordinary realtime at %.4f"), Frame), 60.0,
                [this, Stage, Index, Frame, bHoldRoot]()
            {
                const auto Seq = SequencerWeak.Pin();
                if (bHoldRoot && (!Seq || Seq->GetGlobalTime().Time != PausedRoot
                    || Seq->GetPlaybackStatus() == EMovieScenePlayerStatus::Playing))
                {
                    return Fail(Stage + TEXT(": Maya moved the paused Unreal playhead."));
                }
                const auto Source = MtoUGetActiveSource().Pin();
                const auto* Display = Source ? Source->GetLastDisplayedSampleForTest(TEXT("character")) : nullptr;
                const auto View = MtoUGetPanelSessionView();
                if (!SetConnected() || !View.bConnected || View.PrimarySessionId != uint64(EntrySession)
                    || !MayaReadyOn(EntrySession) || !MayaFollowing(false) || !Released()
                    || View.TimeControl.Authority != EMtoUTimeAuthority::Maya)
                {
                    return Fail(Stage + TEXT(": the expected ordinary realtime session did not persist."));
                }
                if (!Display || Display->Group.Session != View.PrimarySessionId
                    || Display->Group.Generation <= GenerationBeforeDrag || Display->EngineFrame < EngineFrameBeforeDrag
                    || !FMath::IsNearlyEqual(Display->Group.SampleTime, Frame, 0.0001))
                {
                    return false;
                }
                if (Display->Group.Rows.Num() != (HasSecondary() ? 2 : 1)
                    || Source->FindNegotiatedActorOnGameThread(TEXT("character")) != Actor.Get()
                    || !ShowsComposition(*Actor, *Binding)
                    || (HasSecondary() && (Display != Source->GetLastDisplayedSampleForTest(SecondaryObjectId)
                        || Source->FindNegotiatedActorOnGameThread(SecondaryObjectId) != SecondaryActor.Get()
                        || !ShowsComposition(*SecondaryActor, *SecondaryBinding))))
                {
                    return Fail(Stage + TEXT(": the new group did not reach the configured displays together."));
                }
                auto Record = MakeShared<FJsonObject>();
                Record->SetStringField(TEXT("stage"), Stage);
                Record->SetNumberField(TEXT("session"), Display->Group.Session);
                Record->SetNumberField(TEXT("epoch"), Display->Group.Epoch);
                Record->SetNumberField(TEXT("prior_generation"), GenerationBeforeDrag);
                Record->SetNumberField(TEXT("generation"), Display->Group.Generation);
                Record->SetNumberField(TEXT("engine_frame"), Display->EngineFrame);
                Record->SetNumberField(TEXT("objects"), Display->Group.Rows.Num());
                Record->SetNumberField(TEXT("maya_frame"), Display->Group.SampleTime);
                if (bHoldRoot)
                {
                    Record->SetNumberField(TEXT("root_frame"), Seq->GetGlobalTime().ConvertTo(Seq->GetRootDisplayRate()).AsDecimal());
                }
                const FString File = FString::Printf(TEXT("oracle-realtime-%02d.json"), RealtimeOracleIndex++);
                Log(FString::Printf(TEXT("%s: session %d generation %llu -> %llu, %s"),
                    *Stage, EntrySession, GenerationBeforeDrag, Display->Group.Generation, *File));
                return InspectOracle(1 - Index, Frame, File, false, Record, false);
            });
        }
    }

    /** Refusals of an invalid set, each leaving the connected set as it was. */
    void AddSetRefusals()
    {
        Add(TEXT("[set] dialog stage"), 30.0, [this]() { return SendOnce(TEXT("stage"), FString(), TEXT("set_refusals")); });
        Add(TEXT("[set] one target cannot serve both objects"), 30.0, [this]()
        {
            FString Error;
            const bool bPaired = MtoUPairTarget(*Actor, SecondaryObjectId, Error);
            Log(TEXT("[set] pairing the main actor as the second object: ") + (bPaired ? FString(TEXT("accepted")) : Error));
            Test->TestFalse(TEXT("the main target cannot also be paired as the second object"), bPaired);
            Test->TestEqual(TEXT("the main target keeps its pairing"), MtoUGetPairedObject(*Actor),
                Fixture->GetStringField(TEXT("object_id")));
            Test->TestEqual(TEXT("the second target keeps its pairing"), MtoUGetPairedObject(*SecondaryActor),
                FString(SecondaryObjectId));
            return true;
        });
        Add(TEXT("[set] Maya refuses its main root as the second object"), 60.0, [this]()
        {
            if (RefusalPhase == 0)
            {
                DialogsBefore = MayaDialogCount();
                RefusalPhase = 1;
            }
            if (!SendOnce(TEXT("secondary_is_primary")))
            {
                return false;
            }
            RefusalPhase = 0;
            Test->TestTrue(TEXT("Maya explains why its main root cannot be the second object"),
                MayaDialogCount() > DialogsBefore);
            Test->TestTrue(TEXT("Maya keeps the second object it had"), MayaSetHasSecondary());
            Test->TestTrue(TEXT("the connection keeps both objects"), SetConnected() && NegotiatedObjects() == 2);
            return true;
        });
        Add(TEXT("[set] wrong skeleton: dialog stage"), 30.0, [this]() { return SendOnce(TEXT("stage"), FString(), TEXT("wrong_skeleton")); });
        Add(TEXT("[set] wrong skeleton: disconnect"), 120.0, [this]()
        {
            if (RefusalPhase == 0)
            {
                if (SendOnce(TEXT("disconnect")))
                {
                    RefusalPhase = 1;
                }
                return false;
            }
            if (MayaConnected())
            {
                return false;
            }
            RefusalPhase = 0;
            return true;
        });
        Add(TEXT("[set] a second target of another skeleton is refused"), 600.0, [this]()
        {
            if (RefusalPhase == 0)
            {
                // The second actor now shows the main character's mesh, whose
                // skeleton the second Maya object does not have.
                WrongBinding.Reset(DuplicateObject<UMtoULiveLinkBinding>(Binding.Get(), GetTransientPackage()));
                SecondaryActor->SetBinding(WrongBinding.Get());
                DialogsBefore = MayaDialogCount();
                RefusalPhase = 1;
                return false;
            }
            if (RefusalPhase == 1)
            {
                if (SendOnce(TEXT("connect")))
                {
                    RefusalPhase = 2;
                    RefusalStarted = FPlatformTime::Seconds();
                }
                return false;
            }
            // Maya answers the refused object with a dialog; Unreal never
            // reports the second target connected.
            if (MayaDialogCount() <= DialogsBefore)
            {
                return false;
            }
            const TArray<TSharedPtr<FJsonValue>>& Dialogs = MayaResult->GetArrayField(TEXT("dialogs"));
            FString Text;
            FJsonSerializer::Serialize(Dialogs.Last()->AsObject().ToSharedRef(), TJsonWriterFactory<>::Create(&Text));
            Log(TEXT("[set] wrong skeleton refusal dialog: ") + Text.Left(600));
            Test->TestTrue(TEXT("the wrong skeleton is refused by name"), Text.Contains(TEXT("SKELETON_MISMATCH")));
            Test->TestFalse(TEXT("the second target of the wrong skeleton never connects"),
                MtoUActorIsConnected(*SecondaryActor) && NegotiatedObjects() == 2);
            RefusalPhase = 0;
            return true;
        });
        AddButton(TEXT("stage"), {}, TEXT("manual_connect"));
        Add(TEXT("[set] the right skeleton connects again"), 600.0, [this]()
        {
            if (bStepReconnecting)
            {
                if (!ReconnectSet(TEXT("[set] the right skeleton")))
                {
                    return false;
                }
                bStepReconnecting = false;
                return true;
            }
            if (RefusalPhase == 0)
            {
                // A refused object may leave Maya connected with the main
                // character only; that session is ended before the right
                // Binding is set.
                if (MayaConnected() || OnceId >= 0)
                {
                    if (OnceId >= 0 || !bDisconnectSent)
                    {
                        bDisconnectSent |= SendOnce(TEXT("disconnect"));
                    }
                    return false;
                }
                bDisconnectSent = false;
                SecondaryActor->SetBinding(SecondaryBinding.Get());
                RefusalPhase = 1;
                return false;
            }
            // With the right Binding, the session still negotiating after the
            // refusal completes by itself; one that ended instead needs a new
            // 连接. ReconnectSet handles both.
            RefusalPhase = 0;
            bStepReconnecting = true;
            return false;
        });
    }

    int32 MayaAttempts() const
    {
        const TArray<TSharedPtr<FJsonValue>>* Attempts = nullptr;
        return MayaResult && MayaResult->TryGetArrayField(TEXT("connection_attempts"), Attempts) ? Attempts->Num() : 0;
    }

    void AddCompositionSwap(const TSharedPtr<FJsonObject>& Swap, bool bDuringFollow)
    {
        const FString Name = Swap->GetStringField(TEXT("name"));
        const bool bSecondary = Swap->GetStringField(TEXT("object")) == SecondaryObjectId;
        for (const bool bApply : {true, false})
        {
            const FString Label = FString::Printf(TEXT("[swap] %s %s"), *Name,
                bApply ? TEXT("applied") : TEXT("restored"));
            Add(Label + TEXT(": end the old set"), 40.0, [this, Swap, bSecondary, bApply]()
            {
                return ChangeComposition(Swap, bSecondary, bApply);
            });
            Add(Label + TEXT(": both objects automatically negotiate realtime"), 40.0,
                [this, Label, bCheckRestore = bApply && bDuringFollow]()
            {
                const auto View = MtoUGetPanelSessionView();
                if (!SetConnected() || !View.bConnected || int32(View.PrimarySessionId) == SwapSession
                    || !MayaReadyOn(int32(View.PrimarySessionId)) || !Released() || !MayaFollowing(false))
                {
                    return false;
                }
                EntrySession = int32(View.PrimarySessionId);
                Test->TestEqual(*(Label + TEXT(": the new set has both objects")), NegotiatedObjects(), 2);
                Test->TestEqual(*(Label + TEXT(": exactly one automatic Maya attempt")), MayaAttempts(), SwapAttempts + 1);
                if (bCheckRestore)
                {
                    Test->TestTrue(*(Label + TEXT(": Maya restored its time")),
                        FMath::IsNearlyEqual(MayaResult->GetNumberField(TEXT("maya_time")), MayaTimeBefore, 1e-4));
                    Test->TestEqual(*(Label + TEXT(": Maya restored its panel camera")),
                        MayaResult->GetStringField(TEXT("panel_camera")), MayaCameraBefore);
                    CheckPackages();
                }
                Log(FString::Printf(TEXT("%s: old set %d ended, both objects ready on %d; attempts %d -> %d"),
                    *Label, SwapSession, int32(View.PrimarySessionId), SwapAttempts, MayaAttempts()));
                return true;
            });
            AddRealtimeOracles(Label);
        }
    }

    /** Applies one swap (or puts the original back) and waits for the set to end. */
    bool ChangeComposition(const TSharedPtr<FJsonObject>& Swap, bool bSecondary, bool bApply)
    {
        AMtoULiveLinkActor* Owner = bSecondary ? SecondaryActor.Get() : Actor.Get();
        UMtoULiveLinkBinding* Target = bSecondary ? SecondaryBinding.Get() : Binding.Get();
        if (RefusalPhase == 0)
        {
            SwapSession = int32(MtoUGetPanelSessionView().PrimarySessionId);
            if (!SetConnected() || !MayaReadyOn(SwapSession))
            {
                return false;
            }
            SwapAttempts = MayaAttempts();
            if (bApply)
            {
                SavedMesh = Target->SkeletalMesh;
                SavedParts = Target->AdditionalParts;
            }
            FString Path;
            const TArray<TSharedPtr<FJsonValue>>* Parts = nullptr;
            if (Swap->TryGetStringField(TEXT("skeletal_mesh"), Path))
            {
                Target->SkeletalMesh = bApply ? LoadObject<USkeletalMesh>(nullptr, *Path) : SavedMesh.Get();
                Owner->NotifyBindingInputsChanged();
            }
            if (Swap->TryGetArrayField(TEXT("parts"), Parts))
            {
                if (bApply)
                {
                    Target->AdditionalParts.Reset();
                    for (const TSharedPtr<FJsonValue>& Part : *Parts)
                    {
                        FMtoUCharacterPart& Entry = Target->AdditionalParts.AddDefaulted_GetRef();
                        Entry.SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, *Part->AsString());
                        Entry.PartName = FPaths::GetBaseFilename(Part->AsString());
                        Entry.bEnabled = true;
                    }
                    Target->EnsureCharacterPartIds();
                }
                else
                {
                    Target->AdditionalParts = SavedParts;
                }
                Owner->NotifyCharacterPartsChanged();
            }
            RefusalPhase = 1;
            return false;
        }
        if (MtoUActorIsConnected(*Actor) || MtoUActorIsConnected(*SecondaryActor)
            || MtoUEditorPoseTest::UsesMayaPose(*Actor->GetSkeletalMeshComponent())
            || MtoUEditorPoseTest::UsesMayaPose(*SecondaryActor->GetSkeletalMeshComponent()))
        {
            return false;
        }
        RefusalPhase = 0;
        return true;
    }

    /**
     * Synthetic full-body/arms replacement of the second object. The arms
     * target is cut from the object's own full body: the triangles only the
     * fixture's `arms.chains` skin, on the same skeleton, with one Morph Target
     * for each Maya Morph of that object at the first oracle frame. Replacing
     * the full body with it (bArms) or putting the full body back ends the
     * whole set; Maya connects again and the set negotiates the new target's
     * required bones.
     */
    void AddArmsReplacement(bool bArms)
    {
        const FString What = bArms ? TEXT("[arms] full body replaced by arms") : TEXT("[arms] arms replaced by the full body");
        if (bArms)
        {
            AddMayaTime(OracleFrames[0]);
            AddButton(TEXT("snapshot"));
            Add(TEXT("[arms] build the synthetic arms target"), 300.0, [this]() { return BuildArmsTarget(); });
        }
        Add(What + TEXT(": retire the old set and automatically negotiate the replacement"), 120.0,
            [this, bArms, What]()
        {
            const auto View = MtoUGetPanelSessionView();
            if (RefusalPhase == 0)
            {
                if (!ArmsMesh.IsValid())
                {
                    Test->AddError(TEXT("[arms] no arms target was built"));
                    bAbort = true;
                    return true;
                }
                if (!SetConnected() || !MayaReadyOn(int32(View.PrimarySessionId)) || NegotiatedObjects() != 2)
                {
                    return false;
                }
                SwapSession = int32(View.PrimarySessionId);
                SwapAttempts = MayaAttempts();
                SecondaryBinding->SkeletalMesh = bArms ? ArmsMesh.Get() : FullBodyMesh.Get();
                SecondaryActor->NotifyBindingInputsChanged();
                RefusalPhase = 1;
                return false;
            }
            if (!SetConnected() || !View.bConnected || int32(View.PrimarySessionId) == SwapSession
                || !MayaReadyOn(int32(View.PrimarySessionId)) || !Released() || !MayaFollowing(false))
            {
                return false;
            }
            EntrySession = int32(View.PrimarySessionId);
            bool bSawOldSession = false;
            bool bSawOldStop = false;
            for (const TSharedPtr<FJsonValue>& Entry : MayaResult->GetArrayField(TEXT("connections")))
            {
                const TSharedPtr<FJsonObject>& Observation = Entry->AsObject();
                int32 SessionId = 0;
                if (Observation->TryGetNumberField(TEXT("session_id"), SessionId) && SessionId == SwapSession)
                {
                    bSawOldSession = true;
                }
                bool bOpen = true;
                if (bSawOldSession && Observation->TryGetBoolField(TEXT("open"), bOpen) && !bOpen)
                {
                    bSawOldStop = true;
                    break;
                }
            }
            Test->TestTrue(*(What + TEXT(": Maya closed the old connection before the replacement was ready")),
                bSawOldStop);
            Test->TestEqual(*(What + TEXT(": exactly one automatic Maya connection attempt")),
                MayaAttempts(), SwapAttempts + 1);
            Test->TestEqual(*(What + TEXT(": both objects negotiated on the same new connection")),
                NegotiatedObjects(), 2);
            Test->TestTrue(*(What + TEXT(": the existing bindings and object pairings are preserved")),
                Actor->GetBinding() == Binding.Get() && SecondaryActor->GetBinding() == SecondaryBinding.Get()
                && MtoUGetPairedObject(*Actor) == Fixture->GetStringField(TEXT("object_id"))
                && MtoUGetPairedObject(*SecondaryActor) == SecondaryObjectId && MayaPairingKept());
            Test->TestTrue(*(What + TEXT(": the intended target and its complete bone requirements are installed")),
                SecondaryBinding->SkeletalMesh == (bArms ? ArmsMesh.Get() : FullBodyMesh.Get())
                && RequiredBones(SecondaryBinding.Get()) == (bArms ? ArmsRequired : FullRequired));
            Log(FString::Printf(TEXT("%s: session %d -> %d, automatic attempts %d -> %d"),
                *What, SwapSession, int32(View.PrimarySessionId), SwapAttempts, MayaAttempts()));
            RefusalPhase = 0;
            return true;
        });
        AddRealtimeOracles(What);
    }

    void CheckArmsDisplay(double Frame, const TSharedRef<FJsonObject>& Record)
    {
        const auto Source = MtoUGetActiveSource().Pin();
        const auto* Applied = Source ? Source->GetLastDisplayedSampleForTest(SecondaryObjectId) : nullptr;
        USkeletalMeshComponent* Display = SecondaryActor->GetSkeletalMeshComponent();
        const FSkeletalMeshRenderData* Render = Display ? Display->GetSkeletalMeshRenderData() : nullptr;
        if (!Test->TestTrue(TEXT("[arms] the current two-object group reached the second object's arm mesh"),
            Applied && Applied->Group.Session == uint64(EntrySession) && Applied->Group.Rows.Num() == 2
            && Applied == Source->GetLastDisplayedSampleForTest(TEXT("character"))
            && FMath::IsNearlyEqual(Applied->Group.SampleTime, Frame, 0.0001)
            && Source->FindNegotiatedActorOnGameThread(SecondaryObjectId) == SecondaryActor.Get()
            && Display && Display->GetSkeletalMeshAsset() == ArmsMesh.Get()
            && Display->IsRegistered() && Display->IsVisible() && MtoUEditorPoseTest::UsesMayaPose(*Display)
            && Render && Render->LODRenderData.IsValidIndex(Display->GetPredictedLODLevel())))
        {
            return;
        }
        const FReferenceSkeleton& Skeleton = ArmsMesh->GetRefSkeleton();
        const int32 Lod = Display->GetPredictedLODLevel();
        TSet<FName> Used;
        for (const FBoneIndexType Bone : Render->LODRenderData[Lod].ActiveBoneIndices)
        {
            for (int32 Index = Bone; Index != INDEX_NONE; Index = Skeleton.GetParentIndex(Index))
            {
                Used.Add(Skeleton.GetBoneName(Index));
            }
        }
        Test->TestTrue(TEXT("[arms] the visible LOD uses the arm bones and their ancestors"),
            Used.Num() == ArmsRequired.Num() && Used.Includes(TSet<FName>(ArmsRequired)));
        Record->SetNumberField(TEXT("active_bones"), Used.Num());
        Record->SetNumberField(TEXT("lod"), Lod);
        Record->SetNumberField(TEXT("generation"), Applied->Group.Generation);

        // The mesh retains the full skeleton. UE can evaluate extra bones for
        // sockets etc., but their locals must not take the full body's motion.
        const auto Locals = Display->GetBoneSpaceTransformsView();
        auto Unstreamed = MakeShared<FJsonObject>();
        for (const auto& Value : Fixture->GetObjectField(TEXT("arms"))->GetArrayField(TEXT("unstreamed")))
        {
            const FName Name(*Value->AsString());
            const int32 Index = Display->GetBoneIndex(Name);
            const bool bAtRest = !Used.Contains(Name) && FullRequired.Contains(Name) && Locals.IsValidIndex(Index)
                && Locals[Index].Equals(Skeleton.GetRefBonePose()[Index], UE_KINDA_SMALL_NUMBER);
            Test->TestTrue(*FString::Printf(TEXT("[arms] %s stays at its reference local pose"), *Name.ToString()), bAtRest);
            Unstreamed->SetBoolField(Name.ToString(), bAtRest);
        }
        Record->SetObjectField(TEXT("unstreamed"), Unstreamed);
    }

    static TArray<FName> RequiredBones(const UMtoULiveLinkBinding* Target)
    {
        const FMtoUCharacterComposition Composition = FMtoUCharacterComposition::Resolve(Target);
        TArray<FName> Out;
        if (Composition.IsUsable())
        {
            for (int32 Index = 0; Index < Composition.RequiredSkeleton.GetNum(); ++Index)
            {
                Out.Add(Composition.RequiredSkeleton.GetBoneName(Index));
            }
        }
        return Out;
    }

    bool BuildArmsMorphs(const TArray<FName>& MorphNames)
    {
        // Build the target lookup and GPU buffers together. Registering extra
        // targets on the compiled mesh leaves the renderer with the old count.
        FMeshDescription* Description = ArmsMesh->GetMeshDescription(0);
        if (!Test->TestNotNull(TEXT("[arms] the temporary mesh has LOD0 source geometry"), Description))
        {
            return false;
        }
        FSkeletalMeshAttributes Attributes(*Description);
        for (const FName Name : MorphNames)
        {
            if (!Test->TestTrue(*FString::Printf(TEXT("[arms] add Morph '%s' to LOD0"), *Name.ToString()),
                Attributes.RegisterMorphTargetAttribute(Name, false)))
            {
                return false;
            }
            auto Deltas = Attributes.GetVertexMorphPositionDelta(Name);
            for (const FVertexID Vertex : Description->Vertices().GetElementIDs())
            {
                Deltas[Vertex] = FVector3f(0.0f, 0.0f, 0.5f);
            }
        }
        if (!Test->TestTrue(TEXT("[arms] commit the synthetic Morphs"), ArmsMesh->CommitMeshDescription(0)))
        {
            return false;
        }
        ArmsMesh->Build();
        FAssetCompilingManager::Get().FinishCompilationForObjects({ArmsMesh.Get()});
        for (const FName Name : MorphNames)
        {
            const UMorphTarget* Morph = ArmsMesh->FindMorphTarget(Name);
            if (!Test->TestTrue(*FString::Printf(TEXT("[arms] compiled Morph '%s' has LOD0 deltas"), *Name.ToString()),
                Morph && Morph->HasDataForLOD(0)))
            {
                return false;
            }
        }
        const FSkeletalMeshRenderData* Render = ArmsMesh->GetResourceForRendering();
        const int32 RenderMorphs = Render && Render->LODRenderData.IsValidIndex(0)
            ? int32(Render->LODRenderData[0].MorphTargetVertexInfoBuffers.GetNumMorphs()) : INDEX_NONE;
        return Test->TestEqual(TEXT("[arms] LOD0 GPU Morph count matches the compiled mesh"),
            RenderMorphs, ArmsMesh->GetMorphTargets().Num());
    }

    bool BuildArmsTarget()
    {
        const TSharedPtr<FJsonObject> Arms = Fixture->GetObjectField(TEXT("arms"));
        USkeletalMesh* Body = SecondaryBinding->SkeletalMesh;
        FullBodyMesh.Reset(Body);
        TSet<FName> Chains;
        for (const TSharedPtr<FJsonValue>& Chain : Arms->GetArrayField(TEXT("chains")))
        {
            Chains.Add(FName(*Chain->AsString()));
        }
        // The Morphs Maya animates on this object at the first oracle frame.
        TArray<FName> MorphNames;
        const auto Snapshot = MayaResult->GetObjectField(TEXT("snapshot"));
        const auto Row = SnapshotRow(Snapshot, true);
        const TSharedPtr<FJsonObject>* Morphs = nullptr;
        if (Row && FMath::IsNearlyEqual(Snapshot->GetNumberField(TEXT("time")), OracleFrames[0], 0.0001)
            && Row->TryGetObjectField(TEXT("morphs"), Morphs))
        {
            for (const auto& Morph : (*Morphs)->Values)
            {
                MorphNames.Add(FName(*Morph.Key));
            }
        }
        if (!Test->TestTrue(TEXT("[arms] the first oracle frame names the second object's Maya Morphs"), MorphNames.Num() > 0))
        {
            bAbort = true;
            return true;
        }

        // Keep the triangles every corner of which only the arm chains skin.
        const FReferenceSkeleton& Skeleton = Body->GetRefSkeleton();
        TSet<FName> ArmBones;
        for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index)
        {
            for (int32 Bone = Index; Bone != INDEX_NONE; Bone = Skeleton.GetParentIndex(Bone))
            {
                if (Chains.Contains(Skeleton.GetBoneName(Bone)))
                {
                    ArmBones.Add(Skeleton.GetBoneName(Index));
                    break;
                }
            }
        }
        UDynamicMesh* Source = NewObject<UDynamicMesh>(GetTransientPackage());
        FGeometryScriptCopyMeshFromAssetOptions ReadOptions;
        ReadOptions.bApplyBuildSettings = false;
        ReadOptions.bRequestTangents = true;
        FGeometryScriptMeshReadLOD ReadLOD;
        ReadLOD.LODType = EGeometryScriptLODType::SourceModel;
        EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
        UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(Body, Source, ReadOptions, ReadLOD, Outcome);
        if (!Test->TestTrue(TEXT("[arms] the full body's geometry is read"), Outcome == EGeometryScriptOutcomePins::Success))
        {
            bAbort = true;
            return true;
        }
        UE::Geometry::FDynamicMesh3 Mesh(Source->GetMeshRef());
        const UE::Geometry::FDynamicMeshVertexSkinWeightsAttribute* Weights = Mesh.HasAttributes()
            ? Mesh.Attributes()->GetSkinWeightsAttribute(FSkeletalMeshAttributes::DefaultSkinWeightProfileName) : nullptr;
        const UE::Geometry::FDynamicMeshBoneNameAttribute* Names = Mesh.HasAttributes() ? Mesh.Attributes()->GetBoneNames() : nullptr;
        if (!Test->TestTrue(TEXT("[arms] the full body's skin weights are read"), Weights && Names))
        {
            bAbort = true;
            return true;
        }
        TArray<int32> Others;
        for (const int32 Triangle : Mesh.TriangleIndicesItr())
        {
            const UE::Geometry::FIndex3i Corners = Mesh.GetTriangle(Triangle);
            bool bArms = true;
            for (int32 Corner = 0; Corner < 3 && bArms; ++Corner)
            {
                UE::AnimationCore::FBoneWeights Value;
                Weights->GetValue(Corners[Corner], Value);
                for (int32 Influence = 0; Influence < Value.Num() && bArms; ++Influence)
                {
                    bArms = ArmBones.Contains(Names->GetValue(Value[Influence].GetBoneIndex()));
                }
            }
            if (!bArms)
            {
                Others.Add(Triangle);
            }
        }
        const int32 BodyTriangles = Mesh.TriangleCount();
        for (const int32 Triangle : Others)
        {
            Mesh.RemoveTriangle(Triangle, true, false);
        }
        Mesh.CompactInPlace();
        if (Mesh.Attributes()->HasMaterialID())
        {
            for (const int32 Triangle : Mesh.TriangleIndicesItr())
            {
                Mesh.Attributes()->GetMaterialID()->SetValue(Triangle, 0);
            }
        }
        if (!Test->TestTrue(TEXT("[arms] the arm chains alone skin part of the full body"), Mesh.TriangleCount() > 0))
        {
            bAbort = true;
            return true;
        }
        // A /Temp package: the writer refuses the engine's transient package. Nothing saves it.
        UPackage* ArmsPackage = CreatePackage(TEXT("/Temp/MtoUSequenceArmsTarget"));
        ArmsMesh.Reset(MtoUEditorTest::WriteTransientDriver(*ArmsPackage, *Body, Mesh, {FName(TEXT("Arms"))}));
        if (!Test->TestNotNull(TEXT("[arms] the arms target is written"), ArmsMesh.Get())
            || !BuildArmsMorphs(MorphNames))
        {
            bAbort = true;
            return true;
        }

        // The required bones negotiation resolves for each target.
        FullRequired = RequiredBones(SecondaryBinding.Get());
        UMtoULiveLinkBinding* ArmsBinding = DuplicateObject<UMtoULiveLinkBinding>(SecondaryBinding.Get(), GetTransientPackage());
        ArmsBinding->SkeletalMesh = ArmsMesh.Get();
        ArmsRequired = RequiredBones(ArmsBinding);
        TSet<FString> Unstreamed;
        for (const TSharedPtr<FJsonValue>& Bone : Arms->GetArrayField(TEXT("unstreamed")))
        {
            Unstreamed.Add(Bone->AsString());
        }
        int32 Foreign = 0, Missing = 0, Kept = 0;
        for (const FName Bone : ArmsRequired)
        {
            Foreign += FullRequired.Contains(Bone) ? 0 : 1;
            Kept += Unstreamed.Contains(Bone.ToString()) ? 1 : 0;
        }
        for (const FName Chain : Chains)
        {
            Missing += ArmsRequired.Contains(Chain) ? 0 : 1;
        }
        Log(FString::Printf(TEXT("[arms] arms target: %d of %d triangles, %d Morph Targets (%s); required bones: arms %d, full body %d"),
            Mesh.TriangleCount(), BodyTriangles, MorphNames.Num(),
            *FString::JoinBy(MorphNames, TEXT(", "), [](FName Name) { return Name.ToString(); }),
            ArmsRequired.Num(), FullRequired.Num()));
        Log(TEXT("[arms] arms required bones: ") + FString::JoinBy(ArmsRequired, TEXT(" "), [](FName Name) { return Name.ToString(); }));
        Test->TestTrue(TEXT("[arms] the arms target requires fewer bones than the full body"),
            ArmsRequired.Num() > 0 && ArmsRequired.Num() < FullRequired.Num());
        Test->TestEqual(TEXT("[arms] every arms bone is a full-body bone"), Foreign, 0);
        Test->TestEqual(TEXT("[arms] the arms target requires its arm chains"), Missing, 0);
        Test->TestEqual(TEXT("[arms] the arms target requires none of the fixture's unstreamed bones"), Kept, 0);
        return true;
    }

    /** Pair any replacement targets before Maya reconnects the set. */
    bool ReconnectSet(const FString& What)
    {
        if (ReconnectWaitStarted <= 0.0)
        {
            ReconnectWaitStarted = FPlatformTime::Seconds();
        }
        if (FPlatformTime::Seconds() - ReconnectWaitStarted > 60.0 && !bReconnectWaitLogged)
        {
            bool bMayaConnected = false;
            int32 Ack = -1;
            if (MayaResult.IsValid())
            {
                MayaResult->TryGetBoolField(TEXT("connected"), bMayaConnected);
                MayaResult->TryGetNumberField(TEXT("ack"), Ack);
            }
            Log(FString::Printf(TEXT("%s: still waiting for the set: phase %d, once %d, Maya ack %d, session open %d, ")
                TEXT("connected %d, second %d, UE '%s' / '%s'"),
                *What, RefusalPhase, OnceId, Ack, MayaSessionOpen() ? 1 : 0, bMayaConnected ? 1 : 0,
                MayaSetHasSecondary() ? 1 : 0,
                Actor.IsValid() ? *UEnum::GetValueAsString(Actor->GetConnectionState()) : TEXT("no actor"),
                SecondaryActor.IsValid()
                    ? *UEnum::GetValueAsString(SecondaryActor->GetConnectionState()) : TEXT("no actor")));
            bReconnectWaitLogged = true;
        }
        // A set that finished negotiating while we restored the correct
        // Binding needs no additional click.
        if (RefusalPhase == 0 && !(OnceId < 0 && SetConnected()))
        {
            // The previous session must be gone before 连接 is clicked; once
            // the click is sent, a session that opens before its ack is read
            // is the new one, so only the ack is waited for.
            if (OnceId < 0)
            {
                if (MayaSessionOpen())
                {
                    return false;
                }
                if (!PairTargets())
                {
                    bAbort = true;
                    return false;
                }
            }
            if (SendOnce(TEXT("connect")))
            {
                RefusalPhase = 1;
                RefusalStarted = FPlatformTime::Seconds();
            }
            return false;
        }
        if (!SetConnected())
        {
            // An idle Maya after the 连接 click: the click landed while an
            // ending session was still torn down, so it is clicked again.
            if (!MayaSessionOpen() && FPlatformTime::Seconds() - RefusalStarted > 10.0)
            {
                Log(What + TEXT(": Maya stayed idle after 连接; connecting again"));
                RefusalPhase = 0;
            }
            return false;
        }
        bReconnectWaitLogged = false;
        ReconnectWaitStarted = 0.0;
        Log(FString::Printf(TEXT("%s: the set connected again with %d objects (UE '%s' / '%s')"), *What,
            NegotiatedObjects(), *UEnum::GetValueAsString(Actor->GetConnectionState()),
            SecondaryActor.IsValid()
                ? *UEnum::GetValueAsString(SecondaryActor->GetConnectionState()) : TEXT("no second object")));
        Test->TestEqual(*(What + TEXT(": every object negotiates")), NegotiatedObjects(), HasSecondary() ? 2 : 1);
        RefusalPhase = 0;
        return true;
    }

    static FString DescribeCensus(const TSharedPtr<FJsonObject>& Census)
    {
        FString Text;
        FJsonSerializer::Serialize(Census.ToSharedRef(), TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text));
        return Text;
    }

    /** The census must equal the baseline in every resource it counts. */
    bool CompareCensus(const FString& What, const TSharedPtr<FJsonObject>& Expected = nullptr)
    {
        const TSharedPtr<FJsonObject> Baseline = Expected.IsValid() ? Expected : LifecycleBaseline;
        const TSharedPtr<FJsonObject> Census = LifecycleLastCensus;
        const FString Tag = TEXT("[lifecycle] ") + What + TEXT(": ");
        for (const TCHAR* Field : {TEXT("callbacks"), TEXT("script_jobs"), TEXT("sockets")})
        {
            Test->TestEqual(*(Tag + Field + TEXT(" return to the baseline")),
                static_cast<int32>(Census->GetNumberField(Field)), static_cast<int32>(Baseline->GetNumberField(Field)));
        }
        for (const TCHAR* Field : {TEXT("threads"), TEXT("nodes"), TEXT("windows")})
        {
            FString Now, Before;
            for (const TSharedPtr<FJsonValue>& Value : Census->GetArrayField(Field))
            {
                Now += Value->AsString() + TEXT(",");
            }
            for (const TSharedPtr<FJsonValue>& Value : Baseline->GetArrayField(Field))
            {
                Before += Value->AsString() + TEXT(",");
            }
            Test->TestEqual(*(Tag + Field + TEXT(" return to the baseline")), Now, Before);
        }
        Log(Tag + DescribeCensus(Census));
        return true;
    }

    void AddPlayback()
    {
        const double Seconds = Fixture->GetNumberField(TEXT("play_seconds"));
        AddButton(TEXT("play"));
        Add(TEXT("independent native Maya playback moves the locked viewport"), Seconds + 90.0,
            [this, Seconds, Started = 0.0]() mutable
        {
            if (!Started)
            {
                if (!MayaResult->GetBoolField(TEXT("playing")))
                {
                    return false;
                }
                bMeasuringPlay = true;
                PlayFrames.Reset();
                BackgroundFrames.Reset();
                Started = FPlatformTime::Seconds();
            }
            if (FPlatformTime::Seconds() - Started < Seconds)
            {
                return false;
            }
            bMeasuringPlay = false;
            Evidence->SetNumberField(TEXT("distinct_play_frames"), PlayFrames.Num());
            Evidence->SetNumberField(TEXT("distinct_background_frames"), BackgroundFrames.Num());
            Test->TestTrue(TEXT("more than one actual playback frame is visible"), PlayFrames.Num() > 1);
            if (bOrdinary)
            {
                Test->TestFalse(TEXT("no automation or unattended bypass"), FApp::IsUnattended() || GIsAutomationTesting);
                const bool bThrottle = GetDefault<UEditorPerformanceSettings>()->bThrottleCPUWhenNotForeground;
                Evidence->SetBoolField(TEXT("background_throttling"), bThrottle);
                Test->TestTrue(TEXT("editor background throttling is enabled"), bThrottle);
                Test->TestTrue(TEXT("Maya is in front for multiple visible samples while UE lacks focus"),
                    BackgroundFrames.Num() > 1);
            }
            return true;
        });
        AddButton(TEXT("stop"));
        Add(TEXT("a stopped playhead reaches the actual Maya frame"), 60.0, [this]()
        {
            return !MayaResult->GetBoolField(TEXT("playing")) && AtFrame(MayaResult->GetNumberField(TEXT("maya_time")));
        });
    }

    void AddCache()
    {
        AddMayaTime(OracleFrames[0]);
        Add(TEXT("record the session before caching"), 30.0, [this]()
        {
            EntrySession = int32(MtoUGetPanelSessionView().PrimarySessionId);
            return SetConnected() && MayaReadyOn(EntrySession);
        });
        AddButton(TEXT("mode"), TEXT("cached"));
        Add(TEXT("enter Cached Playback from the Maya panel"), 60.0, [this, Id = -1]() mutable
        {
            if (Id < 0)
            {
                if (MayaPanelMode() != TEXT("cached") || !MayaControlEnabled(TEXT("capture")))
                {
                    return false;
                }
                const auto Spec = Fixture->GetObjectField(TEXT("time_control"));
                auto Fields = MakeShared<FJsonObject>();
                Fields->SetArrayField(TEXT("range"), Spec->GetArrayField(TEXT("cache_range")));
                Id = Driver.Send(TEXT("capture"), Fields);
                return false;
            }
            return MayaAcked(Id);
        });
        Add(TEXT("both hosts offer explicit exit after upload acknowledgement"), 600.0, [this]()
        {
            if (Actor->GetCachePlaybackView().State != EMtoUCacheState::Ready
                || !MtoUGetTimeControlView().bCanSwitchFromCache || !MayaControlEnabled(TEXT("sequence_start")))
            {
                return false;
            }
            FString Code, Error;
            Test->TestFalse(TEXT("Unreal cannot start without explicit cache exit"), MtoURequestSequenceFollow(true, Error, Code));
            Test->TestTrue(TEXT("a cache refusal identifies the owner"),
                Code == TEXT("CACHE_NOT_CLEARED") || Code == TEXT("MODE_CONFLICT"));
            Test->TestTrue(TEXT("the cache stays playable"), Actor->GetCachePlaybackView().CanPlay());
            BeforeSwitch = Samples.Num();
            return Released();
        });
    }

    void AddManualCacheExit()
    {
        AddButton(TEXT("mode"), TEXT("realtime"));
        Add(TEXT("clear confirmation returns the clock"), 90.0, [this]()
        {
            if (const auto Seq = SequencerWeak.Pin())
            {
                PausedRoot = Seq->GetGlobalTime().Time;
            }
            return Actor->GetCachePlaybackView().State == EMtoUCacheState::Idle && MayaFollowing(false)
                && MayaControlEnabled(TEXT("sequence_start"));
        });
        AddRealtimeOracles(TEXT("cache cleared"), true);
    }

    void AddInterrupt(bool bPlay)
    {
        AddStart(true);
        Add(TEXT("operate the Unreal playhead"), 30.0, [this, bPlay]()
        {
            const auto Seq = SequencerWeak.Pin();
            if (!Seq)
            {
                return Fail(TEXT("No open sequence to operate."));
            }
            if (bPlay)
            {
                Seq->OnPlay(false);
            }
            else
            {
                Seq->OnBeginScrubbing();
                Seq->SetGlobalTime(FFrameRate::TransformTime(FFrameTime::FromDecimal(OracleFrames.Last()),
                    Seq->GetRootDisplayRate(), Seq->GetRootTickResolution()));
                Seq->OnEndScrubbing();
            }
            return true;
        });
        AddReturnedToRealtime();
        Add(TEXT("Maya and Unreal identify who interrupted the preview"), 60.0, [this]()
        {
            const auto Seq = SequencerWeak.Pin();
            if (!Seq)
            {
                return Fail(TEXT("The interrupted sequence is no longer open."));
            }
            Seq->Pause();
            PausedRoot = Seq->GetGlobalTime().Time;
            Test->TestEqual(TEXT("Maya shows the interruption"), MayaStatus()->GetStringField(TEXT("code")),
                FString(TEXT("SEQUENCE_USER_CONTROL")));
            Test->TestEqual(TEXT("Unreal shows the interruption"), MtoUGetTimeControlView().ErrorCode,
                FString(TEXT("SEQUENCE_USER_CONTROL")));
            return true;
        });
        AddSceneCheck(false);
        AddRealtimeOracles(bPlay ? TEXT("Unreal playback") : TEXT("Unreal scrub"), true);
    }

    void AddCensus(bool bConnected)
    {
        AddButton(TEXT("resources"));
        Add(TEXT("count Maya resources at the same point in the cycle"), 30.0, [this, bConnected]()
        {
            LifecycleLastCensus = MayaResult->GetObjectField(TEXT("resources"));
            auto& Baseline = bConnected ? LifecycleBaseline : LifecycleDisconnected;
            if (!Baseline)
            {
                Baseline = LifecycleLastCensus;
            }
            LifecycleSamples.Add(MakeShared<FJsonValueObject>(LifecycleLastCensus));
            return CompareCensus(bConnected ? TEXT("connected") : TEXT("disconnected"), Baseline);
        });
    }

    void AddDisconnected()
    {
        Add(TEXT("no streaming or replacement after disconnect"), 90.0, [this]()
        {
            if (MayaSessionOpen() || MtoUGetPanelSessionView().bConnected || !Released())
            {
                return false;
            }
            CheckPackages();
            return true;
        });
    }

    void AddReconnect(bool bRecreate = false)
    {
        if (bRecreate)
        {
            Add(TEXT("replace only the destroyed disposable target"), 60.0, [this]()
            {
                if ((!Actor.IsValid() && (!SpawnTarget() || !ChooseReplacement(false)))
                    || (HasSecondary() && !SecondaryActor.IsValid() && (!SpawnTarget(true) || !ChooseReplacement(true))))
                {
                    return Fail(TEXT("Cannot recreate a removed test Binding."));
                }
                return true;
            });
        }
        AddButton(TEXT("stage"), {}, TEXT("manual_connect"));
        Add(TEXT("user starts a new session"), 180.0, [this]() { return ReconnectSet(TEXT("explicit reconnect")); });
    }

    void AddRemoval(bool bFromMaya)
    {
        AddStart(true);
        if (bFromMaya)
        {
            AddButton(TEXT("remove_secondary"));
        }
        else
        {
            Add(TEXT("Unreal removes the secondary object"), 60.0, [this]()
            {
                FString Error;
                return MtoURequestRemoveSecondaryObject(Error) || Fail(Error);
            });
        }
        AddReturnedToRealtime();
        AddSceneCheck(false);
        AddMayaTime(OracleFrames.Last());
        Add(TEXT("the remaining primary shows the new sample on its own"), 60.0, [this]()
        {
            const auto Source = MtoUGetActiveSource().Pin();
            const auto* Display = Source ? Source->GetLastDisplayedSampleForTest(TEXT("character")) : nullptr;
            const TSharedPtr<FJsonObject>* Objects = nullptr;
            FString Preset;
            bool bParticipating = true;
            return Display && MayaResult.IsValid() && MayaResult->TryGetObjectField(TEXT("objects"), Objects)
                && (*Objects)->TryGetStringField(TEXT("secondary"), Preset) && !Preset.IsEmpty()
                && (*Objects)->TryGetBoolField(TEXT("participating"), bParticipating) && !bParticipating
                && !MayaSetHasSecondary() && NegotiatedObjects() == 1
                && Display->Group.Rows.Num() == 1
                && FMath::IsNearlyEqual(Display->Group.SampleTime, OracleFrames.Last(), 0.0001)
                && !MtoUActorIsConnected(*SecondaryActor);
        });
        AddButton(TEXT("disconnect"));
        AddDisconnected();
        AddButton(TEXT("join_secondary"));
        AddReconnect();
    }

    void AddClose(bool bSwitch)
    {
        AddStart(false);
        Add(TEXT("close or switch the current Sequencer"), 60.0, [this, bSwitch]()
        {
            if (!bSwitch)
            {
                CloseSequence();
                return true;
            }
            if (!Other.IsValid())
            {
                Other.Reset(LoadObject<ULevelSequence>(nullptr, *Fixture->GetStringField(TEXT("switch_sequence"))));
                if (!Other.IsValid() || Other.Get() == Root.Get())
                {
                    return Fail(TEXT("Supply a different sequence from the same act."));
                }
                Watch(Other.Get());
                if (!GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(Other.Get()))
                {
                    return Fail(TEXT("The other sequence did not open."));
                }
            }
            const auto Open = OpenSequencerOf(Other.Get());
            const auto Status = MayaStatus();
            return Open && Open->GetRootMovieSceneSequence() == Other.Get()
                && Open == FMtoUSequenceEditor::CurrentSequencer() && Status
                && Status->GetStringField(TEXT("sequence_path")) == Other->GetPathName();
        });
        AddReturnedToRealtime();
        AddSceneCheck(false);
        Add(TEXT("open the original root again without reconnecting"), 90.0, [this]()
        {
            if (Other.IsValid())
            {
                GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Other.Get());
                Other.Reset();
            }
            return OpenSequence();
        });
        AddStart(true);
        AddStop(false);
    }

    void AddExit(bool bWorld, bool bSecondary)
    {
        AddStart(true);
        Add(TEXT("remove the selected subject during preview"), 90.0, [this, bWorld, bSecondary]()
        {
            CheckPackages();
            if (bWorld)
            {
                return UEditorLoadingAndSavingUtils::LoadMap(TEXT("/Engine/Maps/Entry")) != nullptr
                    || Fail(TEXT("The disposable world could not be closed."));
            }
            auto* Target = bSecondary ? SecondaryActor.Get() : Actor.Get();
            return (Target && WorldPtr->DestroyActor(Target)) || Fail(TEXT("The test target could not be destroyed."));
        });
        AddDisconnected();
        AddSceneCheck(false);
        if (!bWorld)
        {
            AddReconnect(true);
        }
    }

    void AddLifecycle()
    {
        const int32 Cycles = Fixture->GetObjectField(TEXT("lifecycle"))->GetIntegerField(TEXT("cycles"));
        AddCensus(true);
        for (int32 Cycle = 0; Cycle < Cycles; ++Cycle)
        {
            AddStart(Cycle % 2 == 0);
            AddButton(TEXT("disconnect"));
            AddDisconnected();
            AddSceneCheck(false);
            AddCensus(false);
            AddReconnect();
            AddButton(TEXT("stage"), {}, TEXT("lifecycle"));
            AddCensus(true);
        }
        AddStart(true);
        AddButton(TEXT("close_panel"));
        AddDisconnected();
        AddSceneCheck(false);
        AddButton(TEXT("stage"), {}, TEXT("manual_connect"));
        AddButton(TEXT("open_panel"));
        Add(TEXT("the reopened panel connects"), 120.0, [this]() { return SetConnected(); });
        AddCensus(true);
        AddButton(TEXT("stage"), {}, TEXT("lifecycle"));
        AddStart(false);
        AddButton(TEXT("new_scene"));
        AddDisconnected();
        AddButton(TEXT("stage"), {}, TEXT("manual_connect"));
        AddButton(TEXT("reopen_scene"));
        Add(TEXT("the same scene can connect again"), 300.0, [this]() { return SetConnected(); });
        AddCensus(true);
    }

    void AddSpaceSwitch()
    {
        AddStart(false);
        Add(TEXT("read the secondary character space and both Details panels"), 60.0, [this]()
        {
            bool bReadOnly = false;
            if (!SpaceMenu.FindReadOnlyFollower(*SecondaryActor, bReadOnly))
            {
                return false;
            }
            Test->TestTrue(TEXT("only the primary has an editable character space"), bReadOnly);
            Test->TestTrue(TEXT("both targets start at Binding Origin"),
                Actor->GetDisplayedCharacterSpace() == EMtoUCharacterSpace::BindingOrigin
                && SecondaryActor->GetDisplayedCharacterSpace() == EMtoUCharacterSpace::BindingOrigin);
            SwapAttempts = MayaAttempts();
            return RenderDetails(TEXT("sequence-character-space-before"));
        });
        Add(TEXT("select Level World on the primary during follow"), 60.0, [this]()
        {
            return SpaceMenu.Select(*Actor, EMtoUCharacterSpace::LevelWorld);
        });
        Add(TEXT("the next session displays both characters in Level World"), 120.0, [this]()
        {
            const auto Panel = MtoUGetPanelSessionView();
            const auto Source = MtoUGetActiveSource().Pin();
            const auto* Display = Source ? Source->GetLastDisplayedSampleForTest(TEXT("character")) : nullptr;
            if (!SetConnected() || !Panel.bConnected || !Panel.PrimarySessionId
                || int32(Panel.PrimarySessionId) == EntrySession || !Released() || !MayaFollowing(false)
                || !Display || Display->Group.Session != uint64(Panel.PrimarySessionId)
                || Display != Source->GetLastDisplayedSampleForTest(SecondaryObjectId))
            {
                return false;
            }
            Test->TestEqual(TEXT("one automatic reconnection after selecting the new space"),
                MayaAttempts(), SwapAttempts + 1);
            Test->TestTrue(TEXT("the secondary inherits Level World after reconnection"),
                Actor->GetDisplayedCharacterSpace() == EMtoUCharacterSpace::LevelWorld
                && SecondaryActor->GetDisplayedCharacterSpace() == EMtoUCharacterSpace::LevelWorld);
            auto Record = MakeShared<FJsonObject>();
            Record->SetNumberField(TEXT("old_session_id"), EntrySession);
            Record->SetNumberField(TEXT("new_session_id"), int32(Panel.PrimarySessionId));
            Record->SetStringField(TEXT("mode"), MayaPanelMode());
            Evidence->SetObjectField(TEXT("character_space_switch"), Record);
            EntrySession = int32(Panel.PrimarySessionId);
            CheckPackages();
            return RenderDetails(TEXT("sequence-character-space-after"));
        });
        AddSceneCheck(false);
        AddRealtimeOracles(TEXT("Level World selected"));
    }

    void AddLevelReplacement()
    {
        Add(TEXT("place an unbound level character"), 15.0, [this]()
        {
            FActorSpawnParameters Params;
            Params.ObjectFlags = RF_Transient;
            Params.bTemporaryEditorActor = true;
            LevelOriginal = WorldPtr->SpawnActor<ASkeletalMeshActor>(
                AnchorTransform.GetLocation(), AnchorTransform.Rotator(), Params);
            if (!LevelOriginal.IsValid())
            {
                return Fail(TEXT("Could not place the original character."));
            }
            LevelOriginal->SetActorLabel(TEXT("MtoU level character"), false);
            LevelOriginal->GetSkeletalMeshComponent()->SetSkeletalMeshAsset(Binding->SkeletalMesh);
            OriginalPlacement = LevelOriginal->GetActorTransform();
            RootSignature = Root->GetSignature();
            ShotSignature = Shot->GetSignature();
            return true;
        });
        Add(TEXT("pick the level character in Binding Details"), 30.0, [this]()
        {
            const FString Label = LevelOriginal->GetActorLabel();
            const FString Entry = Label + TEXT(" · ") + FPackageName::GetShortName(LevelOriginal->GetLevel()->GetPackage());
            const FString Current = TEXT("替换角色：") + FMtoUSequenceEditor::ReplacementName(*Actor);
            if (!SpaceMenu.SelectEntry(*Actor, Current, Entry))
            {
                return false;
            }
            return FMtoUSequenceEditor::ReplacementName(*Actor) == Label || Fail(TEXT("Wrong replacement selected."));
        });
        AddStart(true);
        AddStop(false);
        Add(TEXT("verify the original character and sequence after stopping"), 15.0, [this]()
        {
            if (!LevelOriginal.IsValid() || !Released() || LevelOriginal->IsHidden()
                || LevelOriginal->IsTemporarilyHiddenInEditor()
                || !LevelOriginal->GetActorTransform().Equals(OriginalPlacement)
                || LevelOriginal->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() != Binding->SkeletalMesh
                || !LevelOriginal->GetSkeletalMeshComponent()->IsVisible()
                || Root->GetSignature() != RootSignature || Shot->GetSignature() != ShotSignature)
            {
                return Fail(TEXT("Level character, placement or sequence changed during follow."));
            }
            Evidence->SetStringField(TEXT("restored_level_character"), LevelOriginal->GetActorLabel());
            return ChooseReplacement(false) && WorldPtr->DestroyActor(LevelOriginal.Get());
        });
    }

    bool AddScenario(const FString& Name)
    {
        if ((Name == TEXT("conflict") || Name == TEXT("time_control") || Name == TEXT("composition_swaps")
             || Name == TEXT("composition_reconnect") || Name == TEXT("arms") || bSpaceSwitch)
            && (OracleFrames.Num() < 2 || FMath::IsNearlyEqual(OracleFrames[0], OracleFrames[1], 0.0001)))
        {
            Test->AddError(Name + TEXT(" requires two distinct animated poses at the first two oracle_frames."));
            return false;
        }
        AddButton(TEXT("stage"), {}, Name);
        if (Name == TEXT("sequence") || Name == TEXT("pose_reference_sequence"))
        {
            const bool bFull = Name == TEXT("pose_reference_sequence");
            if (bFull && !bPoseEvidence)
            {
                Test->AddError(TEXT("The complete sequence pose reference requires pose_evidence."));
                return false;
            }
            AddStart(true);
            for (int32 Index = 0; Index < OracleFrames.Num(); ++Index)
            {
                AddOracle(Index, false, bFull);
            }
            AddStop(false);
            const TArray<TSharedPtr<FJsonValue>>* Keyed = nullptr;
            if (bSequenceReference && HasSecondary()
                && Fixture->GetObjectField(TEXT("maya"))->TryGetArrayField(TEXT("keyed_morphs"), Keyed)
                && !Keyed->IsEmpty())
            {
                AddSameFrameEdit((*Keyed)[0]->AsString());
            }
        }
        else if (Name == TEXT("camera") || Name == TEXT("camera_edit"))
        {
            const auto& Frames = Fixture->GetArrayField(TEXT("camera_frames"));
            if (Frames.IsEmpty())
            {
                Test->AddError(TEXT("Specify the production frames to compare."));
                return false;
            }
            AddCameraUpdate();
            if (FParse::Param(FCommandLine::Get(), TEXT("MtoUSequencePictures")))
            {
                Add(TEXT("hide editor icons for all three visual comparisons"), 10.0, [this]()
                {
                    for (auto* View : GEditor->GetLevelViewportClients())
                    {
                        if (View && View->GetWorld() == WorldPtr.Get() && View->IsVisible()
                            && View->IsPerspective() && !View->IsInGameView())
                        {
                            PictureViews.Add(View);
                            View->SetGameView(true);
                        }
                    }
                    return true;
                });
            }
            AddNativePictures(Frames, TEXT("native"));
            AddStart(true);
            Add(TEXT("record comparison count"), 10.0, [this]()
            {
                ComparedCameras.Reset();
                CameraSamples = FMtoUSequenceEditor::GetView().CameraSamples;
                return true;
            });
            for (int32 Index = 0; Index < Frames.Num(); ++Index)
            {
                const double Frame = Frames[Index]->AsNumber();
                AddProjection(Frame, FString::Printf(TEXT("framing_%02d"), Index));
                if (Index == 0)
                {
                    Add(TEXT("a stalled viewport keeps the original connection and cut"), 10.0,
                        [this, Frame, bArmed = false]() mutable
                    {
                        const auto Mode = MtoUGetTimeControlView();
                        if (!Mode.bFollowing || !FMtoUSequenceEditor::GetView().bFollowing
                            || int32(MtoUGetPanelSessionView().PrimarySessionId) != EntrySession)
                        {
                            return Fail(TEXT("Lost Sequence follow during a viewport stall: ") + Mode.ErrorCode);
                        }
                        if (!AtFrame(Frame) || !MayaFollowing(true))
                        {
                            return false;
                        }
                        if (!bArmed)
                        {
                            bArmed = bStallViewport = true;
                            return false;
                        }
                        return !bStallViewport;
                    });
                }
            }
            Add(TEXT("ordinary scrubbing cannot cause an update notice or rescan"), 30.0, [this]()
            {
                double RequiredCameras = 1.0;
                Fixture->TryGetNumberField(TEXT("minimum_cameras"), RequiredCameras);
                Test->TestTrue(TEXT("the expected number of different cut cameras were compared"),
                    ComparedCameras.Num() >= RequiredCameras);
                Test->TestEqual(TEXT("no range resampling on time changes"),
                    FMtoUSequenceEditor::GetView().CameraSamples, CameraSamples);
                Test->TestFalse(TEXT("no spurious update notice"), MayaStatus()->GetBoolField(TEXT("camera_update_available")));
                return true;
            });
            AddStop(true);
            AddNativePictures(Frames, TEXT("restored"));
            if (Name == TEXT("camera_edit"))
            {
                AddEditAndRefresh(false);
                AddStart(false);
                AddProjection(Frames[0]->AsNumber(), TEXT("after_edit"));
                AddStop(true);
                AddEditAndRefresh(true);
                Add(TEXT("restored key gives the original camera digest"), 10.0, [this]()
                {
                    Test->TestEqual(TEXT("restored camera contents"), LastDigest, OriginalDigest);
                    return true;
                });
                AddStart(true);
                AddProjection(Frames[0]->AsNumber(), TEXT("after_restore"));
                AddStop(false);
            }
        }
        else if (Name == TEXT("playback"))
        {
            AddStart(true);
            AddPlayback();
            AddStop(true);
        }
        else if (Name == TEXT("conflict"))
        {
            AddInterrupt(false);
            AddInterrupt(true);
            AddStart(false);
            AddStop(true);
        }
        else if (Name == TEXT("level_replacement") && !HasSecondary())
        {
            AddLevelReplacement();
        }
        else if (Name == TEXT("time_control") && !HasSecondary())
        {
            AddCache();
            AddManualCacheExit();
            for (bool bFromMaya : {true, false})
            {
                AddCache();
                AddStart(bFromMaya, true);
                AddSeek(OracleFrames.Last());
                AddStop(!bFromMaya);
            }
        }
        else if (Name == TEXT("disconnect"))
        {
            AddStart(false);
            AddButton(TEXT("disconnect"));
            AddDisconnected();
            AddSceneCheck(false);
            AddReconnect();
        }
        else if (Name == TEXT("close_sequencer") || Name == TEXT("switch_sequence"))
        {
            AddClose(Name == TEXT("switch_sequence"));
        }
        else if (Name == TEXT("lifecycle"))
        {
            AddLifecycle();
        }
        else if (Name == TEXT("lifecycle_check"))
        {
            AddCensus(true);
            AddStart(false);
            AddButton(TEXT("disconnect"));
            AddDisconnected();
            AddSceneCheck(false);
            AddCensus(false);
            AddReconnect();
            AddCensus(true);
        }
        else if (bSpaceSwitch && HasSecondary())
        {
            AddSpaceSwitch();
        }
        else if (Name == TEXT("set_refusals") && HasSecondary())
        {
            AddSetRefusals();
        }
        else if ((Name == TEXT("composition_swaps") || Name == TEXT("composition_reconnect")) && HasSecondary())
        {
            const TArray<TSharedPtr<FJsonValue>>* Swaps = nullptr;
            if (!Fixture->TryGetArrayField(TEXT("composition_swaps"), Swaps) || Swaps->IsEmpty())
            {
                Test->AddError(Name + TEXT(" needs a nonempty composition_swaps array."));
                return false;
            }
            const bool bDuringFollow = Name == TEXT("composition_reconnect");
            for (int32 Index = 0; Index < (bDuringFollow ? 1 : Swaps->Num()); ++Index)
            {
                const auto& Value = (*Swaps)[Index];
                const auto Swap = Value->Type == EJson::Object ? Value->AsObject() : nullptr;
                FString ObjectId;
                if (!Swap || !Swap->TryGetStringField(TEXT("object"), ObjectId)
                    || (ObjectId != TEXT("character") && ObjectId != SecondaryObjectId)
                    || (!Swap->HasTypedField<EJson::String>(TEXT("skeletal_mesh"))
                        && !Swap->HasTypedField<EJson::Array>(TEXT("parts"))))
                {
                    Test->AddError(FString::Printf(TEXT("composition_swaps[%d] needs a valid object and skeletal_mesh or parts."), Index));
                    return false;
                }
            }
            if (!bDuringFollow)
            {
                AddMayaTime(OracleFrames[0]);
                for (const auto& Swap : *Swaps)
                {
                    AddCompositionSwap(Swap->AsObject(), false);
                }
                return true;
            }
            AddStart(true);
            AddButton(TEXT("secondary_page"), TEXT("camera"));
            Add(TEXT("check that switching pages preserved the pair"), 30.0, [this]()
            {
                MayaTimeBefore = MayaResult->GetNumberField(TEXT("maya_time"));
                MayaCameraBefore = MayaResult->GetStringField(TEXT("panel_camera"));
                return MayaPairingKept() || Fail(TEXT("Lost the object pairing on the camera page."));
            });
            AddCompositionSwap((*Swaps)[0]->AsObject(), true);
            AddButton(TEXT("secondary_page"), TEXT("connection"));
            Add(TEXT("the secondary is visible after renegotiation"), 30.0, [this]()
            {
                return MayaResult->GetObjectField(TEXT("secondary_page"))->GetBoolField(TEXT("secondary_visible"));
            });
            AddSceneCheck(false);
        }
        else if (Name == TEXT("arms") && HasSecondary())
        {
            const TSharedPtr<FJsonObject>* Arms = nullptr;
            const TArray<TSharedPtr<FJsonValue>>* Bones = nullptr;
            if (!Fixture->TryGetObjectField(TEXT("arms"), Arms)
                || !(*Arms)->TryGetArrayField(TEXT("chains"), Bones) || Bones->IsEmpty()
                || !(*Arms)->TryGetArrayField(TEXT("unstreamed"), Bones) || Bones->IsEmpty())
            {
                Test->AddError(TEXT("The arms scenario requires nonempty arms.chains and arms.unstreamed."));
                return false;
            }
            AddArmsReplacement(true);
            AddStart(false);
            AddOracle(0, true);
            AddStop(true);
            AddArmsReplacement(false);
        }
        else if ((Name == TEXT("remove_secondary") || Name == TEXT("ue_remove_secondary")) && HasSecondary())
        {
            AddRemoval(Name == TEXT("remove_secondary"));
        }
        else if (Name == TEXT("destroy_target") || Name == TEXT("close_world")
            || (HasSecondary() && Name == TEXT("destroy_secondary")))
        {
            AddExit(Name == TEXT("close_world"), Name == TEXT("destroy_secondary"));
        }
        else
        {
            Test->AddError(TEXT("Unknown or inapplicable production scenario ") + Name);
            return false;
        }
        return true;
    }

    void Finish()
    {
        FCoreDelegates::OnEndFrame.Remove(FrameHandle);
        RestorePictureViews();
        if (EditSection.IsValid())
        {
            EditCamera(true);
        }
        if (MtoUGetTimeControlView().bFollowing)
        {
            FString Error, Code;
            MtoURequestSequenceFollow(false, Error, Code);
        }
        if (LevelOriginal.IsValid())
        {
            LevelOriginal->Destroy();
        }
        CloseSequence();
        CheckPackages();
        WriteEvidence();
    }

    void WriteEvidence()
    {
        Evidence->SetArrayField(TEXT("sequence_samples"), Samples);
        Evidence->SetArrayField(TEXT("lifecycle"), LifecycleSamples);
        Evidence->SetBoolField(TEXT("unattended"), FApp::IsUnattended());
        Evidence->SetBoolField(TEXT("automation"), GIsAutomationTesting);
        Evidence->SetStringField(TEXT("engine"), FEngineVersion::Current().ToString());
        if (MayaResult.IsValid())
        {
            MayaResult = Driver.Poll();
            // Only the connect-time Morph mismatch of the fixture, the exits
            // that end the streaming session and the set refusals the test
            // provokes may show a dialog.
            MtoUGuiAcceptance::CheckMayaDialogs(*Test, MayaResult,
                {{TEXT("startup"), TEXT("BLENDSHAPE_MISMATCH")},
                 {TEXT("manual_connect"), TEXT("BLENDSHAPE_MISMATCH")},
                 {TEXT("destroy_target"), TEXT("STREAM_INTERRUPTED")},
                 {TEXT("destroy_secondary"), TEXT("STREAM_INTERRUPTED")},
                 {TEXT("close_world"), TEXT("STREAM_INTERRUPTED")},
                 {TEXT("editor_exit"), TEXT("STREAM_INTERRUPTED")},
                 {TEXT("set_refusals"), TEXT("SECONDARY_ROOT_OVERLAP")},
                 {TEXT("wrong_skeleton"), TEXT("SKELETON_MISMATCH")}},
                [this](const FString& Line) { Log(Line); });
            Evidence->SetObjectField(TEXT("maya_final"), MayaResult);
        }
        if (Performance.IsValid())
        {
            WriteJsonFile(FPaths::Combine(EvidenceDir, TEXT("realtime-performance.json")), Performance.ToSharedRef());
        }
        if (bPoseEvidence)
        {
            TArray<TSharedPtr<FJsonValue>> PoseSamples;
            for (const FString& Name : ExpectedPoseDisplays)
            {
                PoseSamples.Add(MakeShared<FJsonValueString>(Name));
            }
            Evidence->SetArrayField(TEXT("pose_display_samples"), PoseSamples);
        }
        Evidence->SetBoolField(TEXT("passed"), !bAbort && !Test->HasAnyErrors() && Step == Steps.Num());
        WriteJsonFile(FPaths::Combine(EvidenceDir, TEXT("ue-run.json")), Evidence.ToSharedRef());
    }

    FAutomationTestBase* Test;
    FString FixturePath, EvidenceDir;
    TSharedPtr<FJsonObject> Fixture, MayaResult, Evidence;
    TSharedPtr<FJsonObject> Performance;
    bool bRealtimePerformance = false;
    bool bPoseEvidence = false;
    TArray<FString> ExpectedPoseDisplays;
    FString LastRealtimeEvidenceStamp, LastRealtimeEvidenceLabel;
    bool bStandalonePoseCache = false;
    double PerformanceNextSample = 0.0;
    double PerformanceCommandSent = 0.0;
    TArray<FStep> Steps;
    int32 Step = 0;
    double StepStarted = 0.0;
    int32 LogIndex = 0, ReportedMayaErrors = 0;
    MtoUGuiAcceptance::FMayaGuiDriver Driver;
    TWeakObjectPtr<UWorld> WorldPtr;
    TStrongObjectPtr<UMtoULiveLinkBinding> Binding;
    TWeakObjectPtr<AMtoULiveLinkActor> Actor;
    TWeakPtr<ISequencer> SequencerWeak;
    FGuid TargetGuid;
    FTransform AnchorTransform;
    TArray<double> OracleFrames;
    struct FOracleRotation
    {
        FQuat Maya;
        FQuat Shown;
    };
    TMap<int32, TMap<FName, FOracleRotation>> OracleRotations;
    TWeakObjectPtr<USkeletalMeshComponent> NegativeMorphDisplay;
    const UMorphTarget* NegativeMorphTarget = nullptr;
    int32 NegativeMorphIndex = INDEX_NONE;
    TStrongObjectPtr<UMtoULiveLinkBinding> SecondaryBinding, WrongBinding;
    TWeakObjectPtr<AMtoULiveLinkActor> SecondaryActor;
    FGuid SecondaryGuid;
    TMap<int32, TMap<FName, FOracleRotation>> SecondaryOracleRotations;
    bool bMayaStarted = false;
    // The composition a swap replaced, put back afterwards.
    TObjectPtr<USkeletalMesh> SavedMesh;
    int32 SwapSession = 0, SwapAttempts = 0;
    TStrongObjectPtr<USkeletalMesh> ArmsMesh, FullBodyMesh;
    TArray<FName> ArmsRequired, FullRequired;
    struct FRequiredBones
    {
        FString Key;
        TSet<FName> Bones;
    };
    FRequiredBones RequiredCache[2];
    TArray<FMtoUCharacterPart> SavedParts;
    bool bAbort = false;
    bool bExitWhileFollowing = false;
    bool bOrdinary = FParse::Param(FCommandLine::Get(), TEXT("MtoUSequenceOrdinary"));
    bool bRealtimeReference = false;
    bool bSequenceReference = false;
    bool bCompositionEvidence = false;
    FReferenceSample LastReference;
    TMap<double, FString> ReferenceHashes;
    bool bSpaceSwitch = false;
    TWeakObjectPtr<ASkeletalMeshActor> LevelOriginal;
    FTransform OriginalPlacement;
    FGuid RootSignature, ShotSignature;
    MtoUGuiAcceptance::FCharacterSpaceMenu SpaceMenu;
    bool bInitiallyLocked = false;
    TArray<FLevelEditorViewportClient*> PictureViews;
    bool bMeasuringPlay = false;
    bool bStallViewport = false;
    bool bDisconnectSent = false;
    FString LastSecondaryStatus;
    int32 OnceId = -1, RefusalPhase = 0, DialogsBefore = 0;
    int32 SnapshotId = -1, QuitId = -1, EntrySession = 0;
    int32 BeforeSwitch = 0;
    int32 RealtimeOracleIndex = 0;
    uint64 GenerationBeforeDrag = 0, EngineFrameBeforeDrag = 0;
    FFrameTime PausedRoot;
    double RefusalStarted = 0.0;
    FString MayaCameraBefore;
    TStrongObjectPtr<ULevelSequence> Root, Shot, Other;
    FMovieSceneSequenceID ShotId = MovieSceneSequenceID::Root;
    TMap<FString, bool> PackageState;
    TArray<TSharedPtr<FJsonValue>> Samples;
    TSharedPtr<FJsonObject> BeforeInteraction;
    TSet<double> PlayFrames, BackgroundFrames;
    FDelegateHandle FrameHandle;
    FIntPoint Resolution = FIntPoint::ZeroValue;
    FString LastDigest, OriginalDigest, MasterIdentity;
    TSet<FName> ComparedCameras;
    uint64 CameraSamples = 0;
    int32 ImportCount = 0, CameraDialogs = 0, CameraSession = 0;
    TWeakObjectPtr<UMovieScene3DTransformSection> EditSection;
    double OriginalX = 0.0;
    TArray<FVector2D> ExpectedPixels;
    int32 PoseEvidenceId = -1;
    double PoseEvidenceSettle = 0.0;
    double MayaTimeBefore = 0.0;
    TSharedPtr<FJsonObject> LifecycleBaseline, LifecycleLastCensus, LifecycleDisconnected;
    bool bReconnectWaitLogged = false;
    // A step that has handed its reconnection to ReconnectSet.
    bool bStepReconnecting = false;
    double ReconnectWaitStarted = 0.0;
    TArray<TSharedPtr<FJsonValue>> LifecycleSamples;
    FString LastStatus;
    FDelegateHandle CleanupHandle;
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUProductionSequenceTest,
    "MtoUOptIn.Editor.Sequence.ProductionSequence",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUProductionSequenceTest::RunTest(const FString& Parameters)
{
    FString Fixture;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUSequenceProductionFixture="), Fixture))
    {
        AddError(TEXT("Supply -MtoUSequenceProductionFixture=<fixture.json>."));
        return false;
    }
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FProductionSequenceCommand>(this, Fixture));
    return true;
}

#if WITH_AUTOMATION_WORKER
namespace
{
/** The normal test runner bypasses editor background throttling. This separate,
 * explicitly selected process runs the very same steps on ordinary editor frames. */
void RunOrdinaryProductionSequence()
{
    FString Fixture;
    int32 Port = 0;
    if (!FParse::Param(FCommandLine::Get(), TEXT("MtoUSequenceOrdinary"))
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUSequenceProductionFixture="), Fixture)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoULiveLinkPort="), Port)
        || Port <= 0 || Port > 65535 || Port == 54321
        || FApp::IsUnattended() || GIsAutomationTesting || !FApp::CanEverRender())
    {
        UE_LOG(LogTemp, Error, TEXT("This check requires a dedicated ordinary editor, test port and production fixture."));
        return;
    }
    static FDelegateHandle Handle;
    if (Handle.IsValid())
    {
        return;
    }
    Handle = FCoreDelegates::OnEndFrame.AddLambda(
        [Run = MakeShared<FProductionSequenceCommand>(&FMtoUProductionSequenceTestAutomationTestInstance, Fixture),
            Start = GFrameCounter + 45]()
        {
            if (GFrameCounter >= Start && Run->Update())
            {
                const bool bTestExit = Run->ExitingWhileFollowing();
                if (bTestExit)
                {
                    FCoreDelegates::OnPreExit.AddLambda([Pending = TSharedPtr<FProductionSequenceCommand>(Run)]() mutable
                    {
                        Pending->ReportEditorExit();
                        Pending.Reset();
                    });
                }
                FCoreDelegates::OnEndFrame.Remove(Handle);
                Handle.Reset();
                if (bTestExit)
                {
                    GEngine->Exec(nullptr, TEXT("QUIT_EDITOR"));
                    return;
                }
                FAutomationTestExecutionInfo Result;
                FMtoUProductionSequenceTestAutomationTestInstance.GetExecutionInfo(Result);
                for (const FAutomationExecutionEntry& Entry : Result.GetEntries())
                {
                    if (Entry.Event.Type == EAutomationEventType::Error)
                    {
                        UE_LOG(LogTemp, Error, TEXT("Sequence check: %s"), *Entry.Event.Message);
                    }
                }
                UE_LOG(LogTemp, Display, TEXT("Ordinary Sequence check completed with %d errors."), Result.GetErrorTotal());
                GEngine->Exec(nullptr, TEXT("QUIT_EDITOR"));
            }
        });
}

FAutoConsoleCommand OrdinarySequenceTest(
    TEXT("MtoU.RunOrdinarySequence"),
    TEXT("Run the opted-in production check in a dedicated editor process and exit."),
    FConsoleCommandDelegate::CreateStatic(&RunOrdinaryProductionSequence));
}
#endif

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPoseEvidenceConfigurationTest, "MtoULiveLink.Editor.PoseEvidenceConfiguration",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPoseEvidenceConfigurationTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    FJsonObject Fixture;
    TestFalse(TEXT("an absent field leaves pose evidence disabled"), MtoUPoseEvidence::IsEnabled(Fixture));
    Fixture.SetBoolField(TEXT("pose_evidence"), false);
    TestFalse(TEXT("false leaves pose evidence disabled"), MtoUPoseEvidence::IsEnabled(Fixture));
    Fixture.SetStringField(TEXT("pose_evidence"), TEXT("true"));
    TestFalse(TEXT("a string leaves pose evidence disabled"), MtoUPoseEvidence::IsEnabled(Fixture));
    Fixture.SetBoolField(TEXT("pose_evidence"), true);
    TestTrue(TEXT("true enables pose evidence"), MtoUPoseEvidence::IsEnabled(Fixture));
    return true;
}
#endif
