// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/FileHelper.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkBinding.h"
#include "MtoUCharacterComposition.h"
#include "MtoUEditorPoseTest.h"
#include "MtoUPoseEvidence.h"
#include "MtoULiveLinkPreview.h"
#include "MtoULiveLinkSource.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "ReferenceSkeleton.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Editor.h"
#include "DrawDebugHelpers.h"
#include "LevelEditorViewport.h"
#include "UnrealClient.h"
#include "UObject/StrongObjectPtr.h"

namespace
{
TSharedPtr<FJsonObject> ReadCharacterJson(const FString& Path)
{
    FString Text;
    TSharedPtr<FJsonObject> Value;
    if (FFileHelper::LoadFileToString(Text, *Path))
    {
        FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Value);
    }
    return Value;
}
void WriteCharacterJson(const FString& Path, const TSharedRef<FJsonObject>& Value)
{
    FString Text;
    FJsonSerializer::Serialize(Value, TJsonWriterFactory<>::Create(&Text));
    FFileHelper::SaveStringToFile(Text, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}
bool ReadMayaMatrix(const TSharedPtr<FJsonValue>& Value, FMatrix& Out)
{
    const TArray<TSharedPtr<FJsonValue>>* Cells = nullptr;
    if (!Value || !Value->TryGetArray(Cells) || Cells->Num() != 16)
    {
        return false;
    }
    for (int32 Index = 0; Index < Cells->Num(); ++Index)
    {
        double& Cell = Out.M[Index / 4][Index % 4];
        if (!(*Cells)[Index]->TryGetNumber(Cell) || !FMath::IsFinite(Cell))
        {
            return false;
        }
    }
    return Out.M[0][3] == 0 && Out.M[1][3] == 0 && Out.M[2][3] == 0 && Out.M[3][3] == 1;
}

// Rebuild the historical bind-relative oracle from the independently sampled
// Maya matrices. Remove local shear in Maya axes before changing basis.
FMatrix MayaLocalWithoutShear(const FMatrix& Local)
{
    const FVector X = Local.GetScaledAxis(EAxis::X);
    const FVector Y = Local.GetScaledAxis(EAxis::Y);
    const FVector Z = Local.GetScaledAxis(EAxis::Z);
    const FVector UnitX = X.GetSafeNormal(0.0);
    const FVector YOrtho = Y - (Y | UnitX) * UnitX;
    const FVector UnitY = YOrtho.GetSafeNormal(0.0);
    const FVector ZOrtho = Z - (Z | UnitX) * UnitX - (Z | UnitY) * UnitY;
    return MtoUPoseTestPackets::MayaAxes(FMatrix(X, YOrtho, ZOrtho, Local.GetOrigin()));
}

bool Relative(const FMatrix& World, const FMatrix& Parent, FMatrix& Local)
{
    FMatrix Inverse;
    if (!VectorMatrixInverse(&Inverse, &Parent))
    {
        return false;
    }
    Local = World * Inverse;
    return true;
}

// The composition supplies the reference pose, never an evaluated pose.
// Reconstruct each animated local from the raw Maya snapshot once, including
// branches contributed only by an additional part.
bool CharacterLocals(const FReferenceSkeleton& Required, const TArray<int32>& RequiredToMaya,
    const TArray<FMatrix>& BindComponents, const TArray<FMatrix>& CurrentComponents,
    TMap<FName, FTransform>& Locals, FAutomationTestBase& Test)
{
    TArray<FMatrix> References, Targets;
    for (int32 Index = 0; Index < Required.GetNum(); ++Index)
    {
        const int32 Parent = Required.GetParentIndex(Index);
        const FName Name = Required.GetBoneName(Index);
        const int32 Maya = RequiredToMaya[Index];
        FMatrix Ref = Required.GetRefBonePose()[Index].ToMatrixWithScale();
        if (Parent != INDEX_NONE) { Ref = Ref * References[Parent]; }
        FMatrix BindInverse;
        if (!VectorMatrixInverse(&BindInverse, &BindComponents[Maya]))
        {
            Test.AddError(TEXT("Fixture bind inverse failed for ") + Name.ToString());
            return false;
        }
        const FMatrix Target = Ref * BindInverse * CurrentComponents[Maya];
        FMatrix Local = Target;
        if (Parent != INDEX_NONE && !Relative(Target, Targets[Parent], Local))
        {
            Test.AddError(TEXT("Fixture target parent inverse failed for ") + Name.ToString());
            return false;
        }
        References.Add(Ref);
        Targets.Add(Target);
        Locals.Add(Name, FTransform(Local));
    }
    return true;
}

TArray<FTransform> ExpectedMeshPose(const FReferenceSkeleton& Mesh, const TMap<FName, FTransform>& Locals)
{
    TArray<FTransform> Expected;
    for (int32 Index = 0; Index < Mesh.GetNum(); ++Index)
    {
        const int32 Parent = Mesh.GetParentIndex(Index);
        const FTransform* Animated = Locals.Find(Mesh.GetBoneName(Index));
        const FTransform& Local = Animated ? *Animated : Mesh.GetRefBonePose()[Index];
        Expected.Add(Parent == INDEX_NONE ? Local : Local * Expected[Parent]);
    }
    return Expected;
}

struct FCharacterPoseError
{
    double Position = 0.0, Axis = 0.0;
    FString PositionWorst, AxisWorst;

    void Compare(const FString& Label, const FTransform& Expected, const FTransform& Actual)
    {
        const double Distance = FVector::Distance(Expected.GetLocation(), Actual.GetLocation());
        if (Distance > Position)
        {
            Position = Distance;
            PositionWorst = Label;
        }
        const FMatrix ExpectedMatrix = Expected.ToMatrixWithScale();
        const FMatrix ActualMatrix = Actual.ToMatrixWithScale();
        for (EAxis::Type Direction : {EAxis::X, EAxis::Y, EAxis::Z})
        {
            const double Difference = FVector::Distance(
                ExpectedMatrix.GetScaledAxis(Direction).GetSafeNormal(0.0),
                ActualMatrix.GetScaledAxis(Direction).GetSafeNormal(0.0));
            if (Difference > Axis)
            {
                Axis = Difference;
                AxisWorst = Label;
            }
        }
    }

    bool PositionsMatch() const { return Position < 0.1; }
    bool AxesMatch() const { return Axis < 1.e-3; }
};

// Explicit opt-in, asset-independent acceptance harness. The supplied project
// owns the assets; only a transient actor/binding and a disposable Maya process
// are changed. A latent command lets editor animation and rendering really tick.
class FCharacterAcceptanceCommand : public IAutomationLatentCommand
{
public:
    FCharacterAcceptanceCommand(FAutomationTestBase* InTest, FString InFixture,
        FString InMayapy, FString InPeer, FString InEvidence)
        : Test(InTest), FixturePath(MoveTemp(InFixture)), Mayapy(MoveTemp(InMayapy)),
          Peer(MoveTemp(InPeer)), Evidence(MoveTemp(InEvidence)) {}
    ~FCharacterAcceptanceCommand()
    {
        if (Process.IsValid())
        {
            if (FPlatformProcess::IsProcRunning(Process)) { FPlatformProcess::TerminateProc(Process, true); }
            FPlatformProcess::CloseProc(Process);
        }
        if (Source)
        {
            Source->StopListener();
            MtoUSetActiveSource(PreviousSource);
        }
        if (Actor.IsValid()) { Actor->Destroy(); }
    }
    bool Update() override
    {
        if (Stage == -1) { return !Start(); }
        if (FPlatformTime::Seconds() > Deadline)
        {
            Test->AddError(FString::Printf(TEXT("Character acceptance timed out at stage %d: %s"), Stage,
                Actor.IsValid() ? *UEnum::GetValueAsString(Actor->GetConnectionState()) : TEXT("no actor")));
            return true;
        }
        // Hold this pose through the viewport draw, including the first frame after Refresh.
        if (!PendingScreenshot.IsEmpty())
        {
            if (FScreenshotRequest::IsScreenshotRequested()) { return false; }
            if (!Test->TestTrue(TEXT("viewport capture was written"), FPaths::FileExists(PendingScreenshot)))
            {
                Test->AddError(PendingScreenshot);
                return true;
            }
            PendingScreenshot.Reset();
        }
        // This latent test is in the actual editor world, which drives the
        // pose owner once per editor frame.
        Source->Update();
        if (Actor.IsValid() && Fixture->HasField(TEXT("debug_bones")))
        {
            auto* Component = Actor->GetSkeletalMeshComponent();
            for (const auto& Name : Fixture->GetArrayField(TEXT("debug_bones")))
            {
                const FName Bone(*Name->AsString());
                const FVector Point = Component->GetSocketLocation(Bone);
                const FName Parent = Component->GetParentBone(Bone);
                DrawDebugSphere(Actor->GetWorld(), Point, 0.6, 8, FColor::Cyan, false, 0.0, 1);
                DrawDebugCoordinateSystem(Actor->GetWorld(), Point, Component->GetSocketRotation(Bone), 4.0, false, 0.0, 1, 1.5);
                if (!Parent.IsNone()) { DrawDebugLine(Actor->GetWorld(), Point,
                    Component->GetSocketLocation(Parent), FColor::Cyan, false, 0.0, 1, 1.5); }
            }
        }
        auto Result = ReadCharacterJson(ResultPath);
        if (!Result) { return false; }
        bool bOk = false;
        if (Result->TryGetBoolField(TEXT("ok"), bOk) && !bOk && Result->HasField(TEXT("error")))
        {
            Test->AddError(Result->GetStringField(TEXT("error"))); return true;
        }
        if (Stage == 0)
        {
            if (Result->GetStringField(TEXT("phase")) != TEXT("loaded")) { return false; }
            Send(TEXT("connect"), 0, TEXT("animation")); Stage = 1;
        }
        else if (Stage == 1 || Stage == 4)
        {
            if (!Acknowledged(Result)) { return false; }
            Test->TestTrue(TEXT("Maya publishes a nonempty scene snapshot"),
                Result->GetArrayField(TEXT("bones")).Num() > 0);
            const TSharedPtr<FJsonObject>* Warning = nullptr;
            const TArray<TSharedPtr<FJsonValue>>* Remaps = nullptr;
            if (Result->TryGetObjectField(TEXT("warning"), Warning))
            {
                Test->AddInfo(TEXT("Negotiated warning: ") + JsonText(*Warning));
                (*Warning)->TryGetArrayField(TEXT("bone_name_remaps"), Remaps);
            }
            if (Fixture->HasField(TEXT("expected_remaps")))
            {
                TArray<FString> Actual, Expected;
                if (Remaps)
                {
                    for (const auto& V : *Remaps) { Actual.Add(V->AsString()); }
                }
                for (const auto& V : Fixture->GetArrayField(TEXT("expected_remaps"))) { Expected.Add(V->AsString()); }
                Actual.Sort(); Expected.Sort();
                Test->TestTrue(TEXT("actual handshake has exactly the expected remaps"), Actual == Expected);
            }
            Send(TEXT("pose"), 0); Pose = 0; Settled = 0; Stage = 2;
        }
        else if (Stage == 2)
        {
            if (!Acknowledged(Result)) { return false; }
            if (!Settled) { Settled = FPlatformTime::Seconds(); return false; }
            if (FPlatformTime::Seconds() - Settled < 2.0) { return false; }
            if (!CheckPose(Result)) { return true; }
            const FString Label = FString::Printf(TEXT("%s-pose-%d"), *Workflow, Pose);
            CaptureViewport(Label);
            Test->AddInfo(TEXT("Accepted ") + Label);
            Stage = 10;
        }
        else if (Stage == 10)
        {
            if (++Pose < Fixture->GetArrayField(TEXT("poses")).Num())
            {
                Send(TEXT("pose"), Pose); Settled = 0; Stage = 2;
            }
            else
            {
                Stage = bPreviewStages ? 3 : 9; Settled = FPlatformTime::Seconds();
            }
        }
        else if (Stage == 9)
        {
            // A Binding without a Preview Static Mesh cannot build a Generated
            // Preview, so this character verifies the Animation session across
            // an explicit Maya disconnect and reconnect instead of a Model run.
            if (FPlatformTime::Seconds() - Settled < 1.0) { return false; }
            Test->AddInfo(TEXT("Binding has no Preview Static Mesh: verifying the Animation reconnect instead of the Model workflow."));
            Workflow = TEXT("reconnected-animation");
            Send(TEXT("reconnect"), 0, TEXT("animation")); Stage = 6;
        }
        else if (Stage == 3)
        {
            if (FPlatformTime::Seconds() - Settled < 1.0) { return false; }
            const auto Before = Actor->GetPreviewReadiness();
            const auto Ready = FMtoUPreviewPreparation::RefreshActor(*Actor);
            Test->AddInfo(TEXT("Refresh: ") + Ready.Diagnostics);
            if (!Test->TestTrue(TEXT("actual Preview geometry passes Refresh"), Ready.IsUsable() && Ready.GeneratedPreview))
            {
                Test->AddError(Ready.Diagnostics); return true;
            }
            if (Before.GeneratedPreview)
            {
                Test->TestTrue(TEXT("Refresh replaces generated description"), Before.GeneratedPreview != Ready.GeneratedPreview);
            }
            Test->TestTrue(TEXT("the replacement immediately owns the display"),
                Actor->GetDisplayTarget() == EMtoUDisplayTarget::GeneratedPreview
                && Actor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset() == Ready.GeneratedPreview);
            // Check before a later editor tick or another connection can clear a stale weight.
            TArray<USkeletalMeshComponent*> Components;
            Actor->GetComponents(Components);
            for (const USkeletalMeshComponent* Display : Components)
            {
                if (!Display->IsRegistered() || !Display->GetSkeletalMeshAsset()) { continue; }
                for (const UMorphTarget* Morph : Display->GetSkeletalMeshAsset()->GetMorphTargets())
                {
                    if (!FMath::IsNearlyZero(MtoUEditorPoseTest::DisplayedMorph(*Display, *Morph)))
                    {
                        Test->AddError(FString::Printf(TEXT("Refresh retained %s on %s"),
                            *Morph->GetName(), *Display->GetName()));
                        return true;
                    }
                }
            }
            const FString Label = Workflow + TEXT("-refreshed");
            WriteCharacterJson(FPaths::Combine(Evidence, Label + TEXT(".json")), MtoUPoseEvidence::Actor(*Actor));
            CaptureViewport(Label);
            Send(TEXT("disconnected")); Stage = 5; Settled = FPlatformTime::Seconds();
        }
        else if (Stage == 5)
        {
            if (!Acknowledged(Result) || FPlatformTime::Seconds() - Settled < 2.0) { return false; }
            Test->TestTrue(TEXT("refresh leaves the actor disconnected before explicit reconnect"),
                Actor->GetConnectionState() == EMtoUConnectionState::Disconnected);
            Test->TestNull(TEXT("refresh clears the last complete display group"),
                Source->GetLastDisplayedSampleForTest(TEXT("character")));
            Test->TestFalse(TEXT("refresh returns the generated mesh's animation writer"),
                MtoUEditorPoseTest::UsesMayaPose(*Actor->GetSkeletalMeshComponent()));
            Test->TestTrue(TEXT("refresh leaves the listener accepting connections"),
                Source->GetPanelSessionView().ListenerState == EMtoUListenerState::Listening);
            if (Workflow == TEXT("animation"))
            {
                Workflow = TEXT("model"); Send(TEXT("connect"), 0, Workflow); Stage = 4;
            }
            else
            {
                // A third handshake after Model Refresh must restore a fresh
                // Animation description and pose, not the ended Model frame.
                Workflow = TEXT("reconnected-animation"); Send(TEXT("connect"), 0, TEXT("animation")); Stage = 6;
            }
        }
        else if (Stage == 6)
        {
            if (!Acknowledged(Result)) { return false; }
            Send(TEXT("pose"), 0); Pose = 0; Settled = 0; Stage = 7;
        }
        else if (Stage == 7)
        {
            if (!Acknowledged(Result)) { return false; }
            if (!Settled) { Settled = FPlatformTime::Seconds(); return false; }
            if (FPlatformTime::Seconds() - Settled < 2.0) { return false; }
            if (!CheckPose(Result)) { return true; }
            CaptureViewport(Workflow + TEXT("-pose-0"));
            Stage = 11;
        }
        else if (Stage == 11)
        {
            Send(TEXT("stop")); Stage = 8;
            StopDeadline = FPlatformTime::Seconds() + 30.0;
        }
        else if (Stage == 8 && Acknowledged(Result))
        {
            const bool bPeerRunning = FPlatformProcess::IsProcRunning(Process);
            const FMtoUPanelSessionView Session = Source->GetPanelSessionView();
            const USkeletalMeshComponent* Primary = Actor->GetSkeletalMeshComponent();
            const bool bMayaWriter = MtoUEditorPoseTest::UsesMayaPose(*Primary);
            const FMtoUAppliedDisplayGroup* Last = Source->GetLastDisplayedSampleForTest(TEXT("character"));
            int32 MayaPartWriters = 0;
            for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : Actor->GetCharacterPartComponents())
            {
                MayaPartWriters += Part && MtoUEditorPoseTest::UsesMayaPose(*Part) ? 1 : 0;
            }
            if (bPeerRunning || Session.bConnected || bMayaWriter || Last || MayaPartWriters > 0)
            {
                if (FPlatformTime::Seconds() < StopDeadline)
                {
                    return false;
                }
                Test->AddError(FString::Printf(
                    TEXT("Disconnect did not return display ownership (peer running %d, connection %d, actor %s, primary writer %s, part writers %d, last applied group %d)"),
                    bPeerRunning, Session.bConnected, *UEnum::GetValueAsString(Actor->GetConnectionState()),
                    Primary->GetAnimInstance() ? *Primary->GetAnimInstance()->GetClass()->GetName() : TEXT("none"),
                    MayaPartWriters, Last != nullptr));
            }
            int32 ExitCode = -1;
            FPlatformProcess::GetProcReturnCode(Process, &ExitCode);
            Test->TestEqual(TEXT("Maya peer completes lifecycle cleanup"), ExitCode, 0);
            WriteCharacterJson(FPaths::Combine(Evidence, TEXT("final-peer.json")), Result.ToSharedRef());
            Test->AddInfo(TEXT("Character pose and lifecycle comparisons finished."));
            return true;
        }
        return false;
    }
private:
    FString PendingScreenshot;
    void CaptureViewport(const FString& Label)
    {
        if (FApp::CanEverRender())
        {
            PendingScreenshot = FPaths::Combine(Evidence, Label + TEXT(".png"));
            FScreenshotRequest::RequestScreenshot(PendingScreenshot, false, false);
            GEditor->RedrawLevelEditingViewports(true);
        }
    }
    FString JsonText(TSharedPtr<FJsonObject> Object)
    {
        FString Text; FJsonSerializer::Serialize(Object.ToSharedRef(), TJsonWriterFactory<>::Create(&Text)); return Text;
    }
    bool Start()
    {
        Fixture = ReadCharacterJson(FixturePath);
        if (!Fixture) { Test->AddError(TEXT("Invalid character fixture")); return false; }
        auto* Original = LoadObject<UMtoULiveLinkBinding>(nullptr, *Fixture->GetStringField(TEXT("binding")));
        if (!Original || !Original->SkeletalMesh)
        { Test->AddError(TEXT("Fixture requires an existing Binding with a Primary Driver")); return false; }
        // The Model phases need a Preview Static Mesh on the Binding; without
        // one the run stays on the Animation phases and reconnects instead.
        bPreviewStages = Original->PreviewStaticMesh != nullptr;
        Binding.Reset(DuplicateObject<UMtoULiveLinkBinding>(Original, GetTransientPackage()));
        // Optional fixture overrides stay on this transient duplicate. They let
        // a production project's existing meshes be accepted in a new outfit
        // combination without editing or saving the owner's Binding asset.
        if (Fixture->HasField(TEXT("primary_mesh")))
        {
            const FString Path = Fixture->GetStringField(TEXT("primary_mesh"));
            Binding->SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, *Path);
            if (!Binding->SkeletalMesh)
            { Test->AddError(TEXT("Could not load fixture Primary Driver: ") + Path); return false; }
            Binding->PreviewStaticMesh = nullptr;
            Binding->DriverGarmentSlotOverride.Reset();
        }
        if (Fixture->HasField(TEXT("preview_mesh")))
        {
            const FString Path = Fixture->GetStringField(TEXT("preview_mesh"));
            Binding->PreviewStaticMesh = Path.IsEmpty() ? nullptr : LoadObject<UStaticMesh>(nullptr, *Path);
            if (!Path.IsEmpty() && !Binding->PreviewStaticMesh)
            { Test->AddError(TEXT("Could not load fixture Preview Static Mesh: ") + Path); return false; }
        }
        if (Fixture->HasField(TEXT("driver_garment_slots")))
        {
            const TArray<TSharedPtr<FJsonValue>>* Slots = nullptr;
            if (!Fixture->TryGetArrayField(TEXT("driver_garment_slots"), Slots))
            { Test->AddError(TEXT("Fixture driver_garment_slots must be an array")); return false; }
            for (const TSharedPtr<FJsonValue>& Value : *Slots)
            {
                if (!Value.IsValid() || Value->Type != EJson::String || Value->AsString().IsEmpty())
                { Test->AddError(TEXT("Fixture driver_garment_slots must contain nonempty names")); return false; }
                Binding->DriverGarmentSlotOverride.AddUnique(FName(*Value->AsString()));
            }
        }
        if (Fixture->HasField(TEXT("parts")))
        {
            Binding->AdditionalParts.Reset();
            for (const TSharedPtr<FJsonValue>& Value : Fixture->GetArrayField(TEXT("parts")))
            {
                const TSharedPtr<FJsonObject> PartValue = Value->AsObject();
                if (!PartValue) { Test->AddError(TEXT("Fixture part must be an object")); return false; }
                FMtoUCharacterPart& Part = Binding->AdditionalParts.AddDefaulted_GetRef();
                Part.PartName = PartValue->GetStringField(TEXT("name"));
                const FString Path = PartValue->GetStringField(TEXT("mesh"));
                Part.SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, *Path);
                Part.bEnabled = !PartValue->HasField(TEXT("enabled")) || PartValue->GetBoolField(TEXT("enabled"));
                if (!Part.SkeletalMesh)
                { Test->AddError(TEXT("Could not load fixture Additional Part: ") + Path); return false; }
            }
            Binding->EnsureCharacterPartIds();
        }
        bPreviewStages = Binding->PreviewStaticMesh != nullptr;
        UWorld* World = GEditor->GetEditorWorldContext().World();
        if (!World->GetOutermost()->GetName().StartsWith(TEXT("/Engine/")))
        { Test->AddError(TEXT("Run character acceptance in a disposable editor launched on /Engine/Maps/Entry.")); return false; }
        // Never replace a user's map. The explicitly launched engine startup
        // map is exchanged for an unsaved /Temp world so geometry generation
        // does not attempt to write beneath a protected /Engine package.
        World = GEditor->NewMap();
        FActorSpawnParameters Params; Params.ObjectFlags |= RF_Transient;
        Actor = World->SpawnActor<AMtoULiveLinkActor>(FVector::ZeroVector, FRotator::ZeroRotator, Params);
        Actor->SetActorLabel(TEXT("MtoU Character Acceptance (unsaved)"));
        Actor->SetBinding(Binding.Get());
        FProperty* Space = FindFProperty<FProperty>(AMtoULiveLinkActor::StaticClass(), TEXT("CharacterSpace"));
        if (!Test->TestNotNull(TEXT("Binding coordinate setting"), Space))
        {
            return false;
        }
        const EMtoUCharacterSpace BindingOrigin = EMtoUCharacterSpace::BindingOrigin;
        Space->SetValue_InContainer(Actor.Get(), &BindingOrigin);
        FPropertyChangedEvent SpaceEdit(Space);
        Actor->PostEditChangeProperty(SpaceEdit);

        for (auto* View : GEditor->GetLevelViewportClients())
        {
            if (!View || !View->IsPerspective()) { continue; }
            const auto Bounds = Binding->SkeletalMesh->GetBounds();
            const FVector Center = Bounds.Origin;
            const FVector Eye = Center + FVector(0.8, 3.5, 0.4) * Bounds.SphereRadius;
            View->SetViewLocation(Eye); View->SetViewRotation((Center - Eye).Rotation());
            View->SetRealtime(true); View->ChangeBufferVisualizationMode(FName(TEXT("BaseColor")));
            View->FocusViewportOnBox(Bounds.GetBox().ExpandBy(Bounds.SphereRadius * 0.15), true); View->Invalidate();
        }
        Source = MakeShared<FMtoULiveLinkSource>(0);
        PreviousSource = MtoUSetActiveSource(Source);
        const double ListenDeadline = FPlatformTime::Seconds() + 2.0;
        while (Source->GetPanelSessionView().ListenerState == EMtoUListenerState::Starting
            && FPlatformTime::Seconds() < ListenDeadline)
        {
            FPlatformProcess::Sleep(0.002f);
        }
        const int32 Port = Source->GetPanelSessionView().Port;
        if (!Test->TestTrue(TEXT("isolated listener opened"), Port > 0))
        {
            return false;
        }
        IFileManager::Get().MakeDirectory(*Evidence, true);
        ResultPath = FPaths::Combine(Evidence, TEXT("character-peer.json"));
        CommandPath = FPaths::Combine(Evidence, TEXT("character-command.json"));
        Fixture->SetNumberField(TEXT("port"), Port); Fixture->SetStringField(TEXT("command"), CommandPath);
        const FString RuntimeFixture = FPaths::Combine(Evidence, TEXT("character-fixture.json"));
        WriteCharacterJson(RuntimeFixture, Fixture.ToSharedRef());
        FFileHelper::SaveStringToFile(TEXT("{}"), *CommandPath);
        FFileHelper::SaveStringToFile(TEXT("{\"phase\":\"starting\"}"), *ResultPath);
        const FString Args = FString::Printf(TEXT("\"%s\" --fixture \"%s\" --result \"%s\""), *Peer, *RuntimeFixture, *ResultPath);
        Process = FPlatformProcess::CreateProc(*Mayapy, *Args, false, true, true, nullptr, 0, nullptr, nullptr);
        if (!Process.IsValid()) { Test->AddError(TEXT("Could not start Maya")); return false; }
        Deadline = FPlatformTime::Seconds() + 900; Stage = 0; return true;
    }
    bool Acknowledged(TSharedPtr<FJsonObject> Result)
    { return Result->HasField(TEXT("id")) && Result->GetIntegerField(TEXT("id")) == CommandId; }
    void Send(const FString& Action, int32 InPose = 0, const FString& InWorkflow = FString())
    {
        auto Command = MakeShared<FJsonObject>(); Command->SetNumberField(TEXT("id"), ++CommandId);
        Command->SetStringField(TEXT("action"), Action); Command->SetNumberField(TEXT("pose"), InPose);
        Command->SetStringField(TEXT("workflow"), InWorkflow); WriteCharacterJson(CommandPath, Command);
    }
    bool CheckPose(TSharedPtr<FJsonObject> Result)
    {
        const FMtoUAppliedDisplayGroup* Applied = Source->GetLastDisplayedSampleForTest(TEXT("character"));
        if (!Test->TestNotNull(TEXT("the character has a complete displayed pose"), Applied))
        {
            return false;
        }
        const FMtoUCharacterComposition Composition = FMtoUCharacterComposition::Resolve(Binding.Get());
        if (!Test->TestTrue(TEXT("character composition resolves for pose comparison"), Composition.IsUsable()))
        {
            Test->AddError(Composition.Diagnostics);
            return false;
        }
        const FReferenceSkeleton& Required = Composition.RequiredSkeleton;
        const TArray<TSharedPtr<FJsonValue>>& MayaBones = Result->GetArrayField(TEXT("bones"));
        const TArray<TSharedPtr<FJsonValue>>& MayaBind = Result->GetArrayField(TEXT("bind"));
        const TArray<TSharedPtr<FJsonValue>>& MayaCurrent = Result->GetArrayField(TEXT("world_matrices"));
        TArray<FString> MayaNames;
        TArray<int32> MayaParents;
        for (const TSharedPtr<FJsonValue>& Value : MayaBones)
        {
            const auto& Entry = Value->AsArray();
            MayaNames.Add(Entry.Num() > 0 ? Entry[0]->AsString() : FString());
            MayaParents.Add(Entry.Num() > 1 ? static_cast<int32>(Entry[1]->AsNumber()) : INDEX_NONE);
        }
        if (!Test->TestEqual(TEXT("Maya snapshot carries every raw bind input"), MayaBind.Num(), MayaNames.Num())
            || !Test->TestEqual(TEXT("Maya snapshot carries every current world matrix"), MayaCurrent.Num(), MayaNames.Num()))
        {
            return false;
        }
        TMap<FString, TSet<FString>> RenamedFrom;
        const TSharedPtr<FJsonObject>* Warning = nullptr;
        const TArray<TSharedPtr<FJsonValue>>* Remaps = nullptr;
        if (Result->TryGetObjectField(TEXT("warning"), Warning)
            && (*Warning)->TryGetArrayField(TEXT("bone_name_remaps"), Remaps))
        {
            for (const TSharedPtr<FJsonValue>& Value : *Remaps)
            {
                FString MayaPath, UnrealName;
                if (Value->AsString().Split(TEXT(" -> "), &MayaPath, &UnrealName))
                {
                    int32 Sep = INDEX_NONE;
                    if (MayaPath.FindLastChar(TEXT('/'), Sep))
                    {
                        RenamedFrom.FindOrAdd(UnrealName).Add(MayaPath.Mid(Sep + 1));
                    }
                }
            }
        }
        TArray<int32> RequiredToMaya;
        RequiredToMaya.Init(INDEX_NONE, Required.GetNum());
        TSet<int32> ClaimedMaya;
        bool bResolved = true;
        for (int32 I = 0; I < Required.GetNum() && bResolved; ++I)
        {
            const int32 RequiredParent = Required.GetParentIndex(I);
            const int32 MayaParent = RequiredParent == INDEX_NONE ? INDEX_NONE : RequiredToMaya[RequiredParent];
            const FString RequiredName = Required.GetBoneName(I).ToString();
            TArray<int32> Candidates;
            for (int32 Maya = 0; Maya < MayaNames.Num(); ++Maya)
            {
                if (MayaParents[Maya] != MayaParent || ClaimedMaya.Contains(Maya)) { continue; }
                const TSet<FString>* Sources = RenamedFrom.Find(RequiredName);
                if (MayaNames[Maya] == RequiredName || (Sources && Sources->Contains(MayaNames[Maya])))
                {
                    Candidates.Add(Maya);
                }
            }
            bResolved = Test->TestTrue(FString::Printf(TEXT("required bone %s resolves to one Maya source"),
                *RequiredName), Candidates.Num() == 1);
            if (bResolved)
            {
                RequiredToMaya[I] = Candidates[0];
                ClaimedMaya.Add(Candidates[0]);
            }
        }
        if (!bResolved) { return false; }
        TArray<FMatrix> ResolvedBind, RawCurrent, BindComponents, CurrentComponents;
        for (int32 Bone = 0; Bone < MayaNames.Num(); ++Bone)
        {
            const int32 Parent = MayaParents[Bone];
            if (Bone == 0 ? Parent != INDEX_NONE : Parent < 0 || Parent >= Bone)
            {
                Test->AddError(TEXT("Maya snapshot hierarchy is not parent-first"));
                return false;
            }
            const FMatrix ParentBind = Parent == INDEX_NONE ? FMatrix::Identity : ResolvedBind[Parent];
            const FMatrix ParentCurrent = Parent == INDEX_NONE ? FMatrix::Identity : RawCurrent[Parent];
            FMatrix BindWorld, CurrentWorld, BindLocal, CurrentLocal;
            const TArray<TSharedPtr<FJsonValue>>* Bind = nullptr;
            if (!MayaBind[Bone]->TryGetArray(Bind) || Bind->Num() != 2
                || !ReadMayaMatrix((*Bind)[0], BindWorld))
            {
                Test->AddError(FString::Printf(TEXT("Invalid raw bind matrix for %s"), *MayaNames[Bone]));
                return false;
            }
            if (!ReadMayaMatrix(MayaCurrent[Bone], CurrentWorld)
                || !Relative(CurrentWorld, ParentCurrent, CurrentLocal))
            {
                Test->AddError(FString::Printf(TEXT("Invalid current matrix for %s"), *MayaNames[Bone]));
                return false;
            }
            if ((*Bind)[1]->IsNull())
            {
                if (!Relative(BindWorld, ParentBind, BindLocal))
                {
                    Test->AddError(FString::Printf(TEXT("Invalid saved bind parent for %s"), *MayaNames[Bone]));
                    return false;
                }
            }
            else
            {
                FMatrix CapturedParent;
                if (!ReadMayaMatrix((*Bind)[1], CapturedParent)
                    || !Relative(BindWorld, CapturedParent, BindLocal))
                {
                    Test->AddError(FString::Printf(TEXT("Invalid captured bind parent for %s"), *MayaNames[Bone]));
                    return false;
                }
                BindWorld = BindLocal * ParentBind;
            }
            ResolvedBind.Add(BindWorld);
            RawCurrent.Add(CurrentWorld);
            BindComponents.Add(MayaLocalWithoutShear(BindLocal)
                * (Parent < 0 ? FMatrix::Identity : BindComponents[Parent]));
            CurrentComponents.Add(MayaLocalWithoutShear(CurrentLocal)
                * (Parent < 0 ? FMatrix::Identity : CurrentComponents[Parent]));
        }

        TMap<FName, FTransform> Locals;
        if (!CharacterLocals(Required, RequiredToMaya, BindComponents, CurrentComponents, Locals, *Test))
        {
            return false;
        }
        TArray<USkeletalMeshComponent*> Displays{Actor->GetSkeletalMeshComponent()};
        for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : Actor->GetCharacterPartComponents())
        {
            if (Part)
            {
                Displays.Add(Part);
            }
        }

        FCharacterPoseError Error;
        TSet<FName> ComparedNames;
        int32 ComparedRows = 0;
        for (USkeletalMeshComponent* Display : Displays)
        {
            const USkeletalMesh* Mesh = Display ? Display->GetSkeletalMeshAsset() : nullptr;
            if (!Test->TestTrue(TEXT("actual mesh uses the session pose writer"),
                Mesh && Display->IsRegistered() && MtoUEditorPoseTest::UsesMayaPose(*Display)))
            {
                return false;
            }
            const FReferenceSkeleton& MeshSkeleton = Mesh->GetRefSkeleton();
            TArray<FBoneIndexType> MeshBones, FillBones;
            Display->ComputeRequiredBones(MeshBones, FillBones, Display->GetPredictedLODLevel(), false);
            const TArray<FTransform>& Displayed = Display->GetComponentSpaceTransforms();
            if (!Test->TestTrue(TEXT("the current LOD has a complete displayed pose"),
                !MeshBones.IsEmpty() && Displayed.Num() == MeshSkeleton.GetNum()))
            {
                return false;
            }
            const TArray<FTransform> Expected = ExpectedMeshPose(MeshSkeleton, Locals);
            int32 MappedBones = 0;
            for (const FBoneIndexType Index : MeshBones)
            {
                const FName Name = MeshSkeleton.GetBoneName(Index);
                // Also verify reference-only bones, without counting them as Maya rows.
                Error.Compare(Mesh->GetName() + TEXT("/") + Name.ToString(), Expected[Index], Displayed[Index]);
                if (Locals.Contains(Name))
                {
                    ++MappedBones;
                    ComparedNames.Add(Name);
                }
            }
            if (!Test->TestTrue(TEXT("every displayed mesh has source-driven bones at this LOD"), MappedBones > 0))
            {
                return false;
            }
            ComparedRows += MappedBones;
        }
        Test->AddInfo(FString::Printf(TEXT("%s pose %d: %d bones on %d mesh rows; max position %.9g cm (%s), axis %.9g (%s)"),
            *Workflow, Pose, ComparedNames.Num(), ComparedRows, Error.Position, *Error.PositionWorst, Error.Axis, *Error.AxisWorst));
        const bool bPositions = Test->TestTrue(TEXT("actual component positions match the Maya bind-relative oracle"),
            Error.PositionsMatch());
        const bool bAxes = Test->TestTrue(TEXT("actual component axes match the Maya bind-relative oracle"),
            Error.AxesMatch());
        const bool bTarget = Test->TestTrue(TEXT("workflow selects the intended display"), Actor->GetDisplayTarget() ==
            (Workflow == TEXT("model") ? EMtoUDisplayTarget::GeneratedPreview : EMtoUDisplayTarget::Driver));
        // The Model follower has its own morph weights even when it follows
        // the generated mesh for bones.
        if (Workflow == TEXT("model"))
        {
            USkeletalMeshComponent* Follower = Actor->GetModelFollowerComponent();
            if (!Test->TestTrue(TEXT("the original driver follows the generated mesh for bones"),
                Follower && Follower->IsRegistered() && Follower->GetSkeletalMeshAsset() == Binding->SkeletalMesh.Get()
                && Follower->LeaderPoseComponent.Get() == Actor->GetSkeletalMeshComponent()))
            {
                return false;
            }
            Displays.Add(Follower);
        }
        const TArray<TSharedPtr<FJsonValue>>* CurveNames = nullptr;
        const TArray<TSharedPtr<FJsonValue>>* CurveValues = nullptr;
        if (!Test->TestTrue(TEXT("Maya returned the sampled Morph names and values"),
                Result->TryGetArrayField(TEXT("curve_names"), CurveNames)
                && Result->TryGetArrayField(TEXT("curves"), CurveValues))
            || !Test->TestEqual(TEXT("Maya returned values for every sampled Morph name"),
                CurveValues->Num(), CurveNames->Num()))
        {
            return false;
        }
        TMap<FName, double> ExpectedMorphs;
        for (int32 Index = 0; Index < CurveNames->Num(); ++Index)
        {
            ExpectedMorphs.Add(FName(*(*CurveNames)[Index]->AsString()), (*CurveValues)[Index]->AsNumber());
        }
        int32 MorphCount = 0, NonzeroMorphCount = 0;
        double MorphError = 0.0;
        for (const USkeletalMeshComponent* Display : Displays)
        {
            for (const UMorphTarget* Morph : Display->GetSkeletalMeshAsset()->GetMorphTargets())
            {
                if (const double* Value = ExpectedMorphs.Find(Morph->GetFName()))
                {
                    const float Actual = MtoUEditorPoseTest::DisplayedMorph(*Display, *Morph);
                    MorphError = FMath::Max(MorphError, FMath::Abs(*Value - Actual));
                    if (!FMath::IsNearlyZero(Actual)) { ++NonzeroMorphCount; }
                    ++MorphCount;
                }
            }
        }
        Test->AddInfo(FString::Printf(TEXT("%d actual Morph weights compared, %d nonzero, maximum error %.9g"),
            MorphCount, NonzeroMorphCount, MorphError));
        const bool bMorphs = Test->TestTrue(TEXT("actual Morph weights match the Maya snapshot"),
            MorphError <= 0.0001);
        Result->SetNumberField(TEXT("negotiated_bones"), Required.GetNum());
        Result->SetNumberField(TEXT("compared_bones"), ComparedNames.Num());
        Result->SetNumberField(TEXT("compared_mesh_bone_rows"), ComparedRows);
        Result->SetStringField(TEXT("max_position_bone"), Error.PositionWorst);
        Result->SetNumberField(TEXT("max_position_cm"), Error.Position);
        Result->SetStringField(TEXT("max_axis_bone"), Error.AxisWorst);
        Result->SetNumberField(TEXT("max_axis_error"), Error.Axis);
        Result->SetObjectField(TEXT("unreal_display"), MtoUPoseEvidence::Actor(*Actor));
        const FString Record = FPaths::Combine(Evidence, FString::Printf(TEXT("%s-pose-%d.json"), *Workflow, Pose));
        WriteCharacterJson(Record, Result.ToSharedRef());
        return bPositions && bAxes && bTarget && bMorphs;
    }
    FAutomationTestBase* Test;
    FString FixturePath, Mayapy, Peer, Evidence, ResultPath, CommandPath, Workflow = TEXT("animation");
    TSharedPtr<FJsonObject> Fixture;
    TStrongObjectPtr<UMtoULiveLinkBinding> Binding;
    TWeakObjectPtr<AMtoULiveLinkActor> Actor;
    TSharedPtr<FMtoULiveLinkSource> Source;
    TSharedPtr<FMtoULiveLinkSource> PreviousSource;
    FProcHandle Process;
    int32 Stage = -1, CommandId = 0, Pose = 0;
    double Deadline = 0, Settled = 0, StopDeadline = 0;
    bool bPreviewStages = true;
};
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterOracleTest,
    "MtoULiveLink.Editor.Preview.CharacterPoseOracle",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoUCharacterOracleTest::RunTest(const FString& Parameters)
{
    const FName Root(TEXT("root")), Shared(TEXT("shared")), Tip(TEXT("tip")), Extra(TEXT("extra"));
    const auto Offset = [](double X) { return FTransform(FVector(X, 0, 0)); };
    FReferenceSkeleton Required, Part;
    {
        FReferenceSkeletonModifier Modifier(Required, nullptr);
        Modifier.Add(FMeshBoneInfo(Root, Root.ToString(), INDEX_NONE), Offset(1));
        Modifier.Add(FMeshBoneInfo(Shared, Shared.ToString(), 0), Offset(2));
        Modifier.Add(FMeshBoneInfo(Tip, Tip.ToString(), 1), Offset(3));
    }
    {
        FReferenceSkeletonModifier Modifier(Part, nullptr);
        Modifier.Add(FMeshBoneInfo(Root, Root.ToString(), INDEX_NONE), Offset(1));
        Modifier.Add(FMeshBoneInfo(Extra, Extra.ToString(), 0), Offset(7));
        Modifier.Add(FMeshBoneInfo(Shared, Shared.ToString(), 0), Offset(2.15));
        Modifier.Add(FMeshBoneInfo(Tip, Tip.ToString(), 2), Offset(3));
    }
    const auto Matrix = [Offset](double X) { return Offset(X).ToMatrixWithScale(); };
    TMap<FName, FTransform> Locals;
    if (!CharacterLocals(Required, {0, 1, 2}, {Matrix(0), Matrix(3), Matrix(5)},
        {Matrix(4), Matrix(9), Matrix(13)}, Locals, *this)) { return false; }
    const TArray<FTransform> Expected = ExpectedMeshPose(Part, Locals);
    TestTrue(TEXT("unmapped child retains its reference local under the animated root"), Expected[1].Equals(Offset(12)));
    TestTrue(TEXT("shared bone uses the composition reference"), Expected[2].Equals(Offset(9)));
    TestTrue(TEXT("part-specific child receives independent motion"), Expected[3].Equals(Offset(14)));

    FCharacterPoseError Error;
    Error.Compare(TEXT("shared"), Expected[2], Offset(9.15));
    TestFalse(TEXT("using the part reference on a shared bone fails position"), Error.PositionsMatch());
    TestTrue(TEXT("translation alone leaves axes intact"), Error.AxesMatch());
    FTransform Rotated = Offset(14);
    Rotated.SetRotation(FQuat(FVector::UpVector, 0.002));
    Error.Compare(TEXT("tip"), Expected[3], Rotated);
    TestFalse(TEXT("a rotated branch fails the axis check"), Error.AxesMatch());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUCharacterAcceptanceTest,
    "MtoUOptIn.Editor.Preview.CharacterAcceptance",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMtoUCharacterAcceptanceTest::RunTest(const FString& Parameters)
{
    FString Fixture, Mayapy, Peer, Evidence;
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUCharacterFixture="), Fixture))
    { AddError(TEXT("Character acceptance requires -MtoUCharacterFixture=, -MtoUMayapy=, -MtoUCharacterPeer= and -MtoUEvidence=.")); return false; }
    if (!FParse::Value(FCommandLine::Get(), TEXT("MtoUMayapy="), Mayapy)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUCharacterPeer="), Peer)
        || !FParse::Value(FCommandLine::Get(), TEXT("MtoUEvidence="), Evidence))
    { AddError(TEXT("Missing character acceptance host arguments")); return false; }
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCharacterAcceptanceCommand>(this, Fixture, Mayapy, Peer, Evidence));
    return true;
}
#endif
