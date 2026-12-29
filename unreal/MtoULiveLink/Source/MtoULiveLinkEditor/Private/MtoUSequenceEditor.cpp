// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUSequenceEditor.h"

#include "MtoUDiagnostics.h"
#include "MtoULiveLinkActor.h"
#include "MtoUPanelState.h"
#include "MtoUSequenceCameras.h"
#include "MtoUSequenceFollow.h"
#include "MtoUSequencePreview.h"
#include "MtoUSequenceTargets.h"

#include "Editor.h"
#include "Engine/Level.h"
#include "Engine/LevelStreaming.h"
#include "Engine/World.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "Evaluation/MovieSceneSequenceHierarchy.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "ILevelSequenceEditorToolkit.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "Misc/CoreDelegates.h"
#include "Misc/PackageName.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "MtoUSequenceEditor"

TSharedPtr<ISequencer> FMtoUSequenceEditor::CurrentSequencer()
{
    auto* Editors = GEditor ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>() : nullptr;
    if (!Editors)
    {
        return nullptr;
    }
    TSharedPtr<ISequencer> Latest;
    double LatestActivation = 0.0;
    for (UObject* Asset : Editors->GetAllEditedAssets())
    {
        if (!IsValid(Asset) || !Asset->IsA<ULevelSequence>())
        {
            continue;
        }
        for (IAssetEditorInstance* Instance : Editors->FindEditorsForAsset(Asset))
        {
            if (!Instance || Instance->GetEditorName() != TEXT("LevelSequenceEditor")
                || (Latest && LatestActivation >= Instance->GetLastActivationTime()))
            {
                continue;
            }
            auto Candidate = static_cast<ILevelSequenceEditorToolkit*>(Instance)->GetSequencer();
            if (Candidate && Cast<ULevelSequence>(Candidate->GetRootMovieSceneSequence()))
            {
                Latest = MoveTemp(Candidate);
                LatestActivation = Instance->GetLastActivationTime();
            }
        }
    }
    return Latest;
}

namespace MtoUSequence
{
namespace
{
UWorld* EditorWorld()
{
    return GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
}

FBindings SessionBindings()
{
    FBindings Bindings;
    const FMtoUPanelSessionView Session = MtoUGetPanelSessionView();
    for (const auto& Object : Session.Objects)
    {
        Bindings.Add(Object.Actor);
    }
    return Bindings;
}

void DescribeLevel(UWorld& World, FMtoUSequenceScene& Scene)
{
    Scene.Level = World.GetMapName();
    for (const ULevelStreaming* Streaming : World.GetStreamingLevels())
    {
        if (const ULevel* Level = Streaming ? Streaming->GetLoadedLevel() : nullptr)
        {
            Scene.Sublevels.AddUnique(FPackageName::GetShortName(Level->GetPackage()));
        }
    }
    Scene.Sublevels.Sort();
}

struct FEditorSession
{
    FTargets Targets;
    FCameras Cameras;
    FPreview Preview{Targets, &MtoUStopSequenceFollow};
    TWeakObjectPtr<UWorld> World;
    TWeakPtr<ISequencer> Editor;
    TWeakObjectPtr<UMovieSceneSequence> Root;
    uint64 Selection = 1;
    uint64 TargetRevision = 0;
    FDelegateHandle Frame, Cleanup, Exit, Deleted;

    FMtoUSequenceScene Describe(const FMtoUCameraReference& Reference)
    {
        const auto Current = FMtoUSequenceEditor::CurrentSequencer();
        UWorld* Level = EditorWorld();
        UMovieSceneSequence* OpenRoot = Current ? Current->GetRootMovieSceneSequence() : nullptr;
        Targets.Prune(Level, Current.Get());
        if (World.Get() != Level || Editor.Pin() != Current || Root.Get() != OpenRoot)
        {
            World = Level;
            Editor = Current;
            Root = OpenRoot;
            Cameras.Reset();
            ++Selection;
        }
        if (Targets.GetRevision() != TargetRevision)
        {
            TargetRevision = Targets.GetRevision();
            ++Selection;
        }
        FMtoUSequenceScene Scene;
        Scene.SelectionId = Selection;
        if (Level && !Level->bIsTearingDown)
        {
            DescribeLevel(*Level, Scene);
        }
        if (IsValid(OpenRoot))
        {
            Scene.SequenceName = OpenRoot->GetName();
            Scene.SequencePath = OpenRoot->GetPathName();
            Scene.ShotsDigest = Cameras.Digest(*Current, Reference);
        }
        TArray<FString> Names;
        for (const auto& Actor : SessionBindings())
        {
            if (Actor.IsValid())
            {
                const FString Name = Targets.Name(*Actor);
                if (!Name.IsEmpty())
                {
                    Names.Add(Name);
                }
            }
        }
        Scene.Target = FString::Join(Names, TEXT("、"));
        return Scene;
    }

    void Tick()
    {
        if (Preview.Active())
        {
            Preview.Check(FMtoUSequenceEditor::CurrentSequencer().Get());
        }
    }

    void Install()
    {
        FMtoUSequenceHooks Hooks;
        Hooks.Scene = [this](const FMtoUCameraReference& Reference) { return Describe(Reference); };
        const auto Begin = [this](double SceneFps, FString& Error, FString& Code, bool bCheckOnly)
        {
            const auto Current = FMtoUSequenceEditor::CurrentSequencer();
            if (!Current || Current != Editor.Pin() || !World.IsValid() || EditorWorld() != World.Get()
                || Current->GetRootMovieSceneSequence() != Root.Get() || TargetRevision != Targets.GetRevision())
            {
                Error = TEXT("请在当前关卡中打开要跟随的序列，再开始跟随。");
                Code = TEXT("SEQUENCE_UNAVAILABLE");
                return false;
            }
            return Preview.Begin(*Current, *World, SessionBindings(), SceneFps, Error, Code, bCheckOnly);
        };
        Hooks.Preflight = [Begin](double Fps, FString& Error, FString& Code) { return Begin(Fps, Error, Code, true); };
        Hooks.Begin = [Begin](double Fps, FString& Error, FString& Code) { return Begin(Fps, Error, Code, false); };
        Hooks.FollowFrame = [this](double FrameNumber, double SceneFps, FString& Error, FString& Code)
        {
            return Preview.FollowFrame(FMtoUSequenceEditor::CurrentSequencer().Get(), FrameNumber, SceneFps, Error, Code);
        };
        Hooks.End = [this]() { Preview.End(); };
        Hooks.ExportCamera = [this](const FMtoUCameraReference& Reference, const FString& Path,
            FString& Manifest, FString& Error, FString& Code)
        {
            const auto Current = FMtoUSequenceEditor::CurrentSequencer();
            if (!Current || Current != Editor.Pin() || EditorWorld() != World.Get()
                || Current->GetRootMovieSceneSequence() != Root.Get())
            {
                Error = TEXT("相机来源已变化，请重新选择序列。");
                Code = TEXT("SEQUENCE_UNAVAILABLE");
                return false;
            }
            return Cameras.Export(*Current, Reference, Path, Manifest, Error, Code);
        };
        MtoUSetSequenceHooks(Hooks);
        Frame = FCoreDelegates::OnBeginFrame.AddRaw(this, &FEditorSession::Tick);
        Cleanup = FWorldDelegates::OnWorldCleanup.AddLambda([this](UWorld* Closing, bool, bool)
        {
            if (Closing == World.Get())
            {
                MtoUStopSequenceFollow(TEXT("关卡已关闭，已停止跟随。"), TEXT("SEQUENCE_UNAVAILABLE"));
                Cameras.Reset();
                Targets.Prune(nullptr, nullptr);
                World.Reset();
                ++Selection;
            }
        });
        Deleted = GEngine->OnLevelActorDeleted().AddLambda([this](AActor* Actor)
        {
            // Spawnable destruction is ordinary playback. Resolve that binding
            // after evaluation instead of stopping when its old instance leaves.
            if (Preview.Active() && Actor && Actor->GetWorld() == World.Get()
                && Actor->IsA<AMtoULiveLinkActor>())
            {
                Tick();
            }
        });
        Exit = FCoreDelegates::OnEnginePreExit.AddStatic(&FMtoUSequenceEditor::UninstallHooks);
    }

    ~FEditorSession()
    {
        FCoreDelegates::OnBeginFrame.Remove(Frame);
        FCoreDelegates::OnEnginePreExit.Remove(Exit);
        FWorldDelegates::OnWorldCleanup.Remove(Cleanup);
        if (GEngine)
        {
            GEngine->OnLevelActorDeleted().Remove(Deleted);
        }
        MtoUSetSequenceHooks({});
        Preview.End();
    }
};

TUniquePtr<FEditorSession> Session;

bool SelectTarget(AMtoULiveLinkActor& Binding, const FTarget& Choice, FString& Error)
{
    const auto Current = FMtoUSequenceEditor::CurrentSequencer();
    if (!Session || !Binding.GetWorld() || Binding.GetWorld() != EditorWorld())
    {
        Error = TEXT("请在当前关卡选择 Binding Actor。");
        return false;
    }
    Session->Targets.Prune(EditorWorld(), Current.Get());
    const uint64 Before = Session->Targets.GetRevision();
    if (!Session->Targets.Set(Binding, Current.Get(), Choice, Error))
    {
        return false;
    }
    if (Before != Session->Targets.GetRevision())
    {
        Session->Tick();
    }
    return true;
}

FString ChoiceLabel(const FTarget& Choice)
{
    if (const auto* Actor = Choice.LevelActor.Get())
    {
        return Choice.Name() + TEXT(" · ") + FPackageName::GetShortName(Actor->GetLevel()->GetPackage());
    }
    FString Label = Choice.Name() + TEXT(" · ") + GetNameSafe(Choice.Sequence.Get());
    if (const auto Current = Choice.Editor.Pin())
    {
        const auto* Hierarchy = Current->GetEvaluationTemplate().GetHierarchy();
        const auto* Sub = Hierarchy ? Hierarchy->FindSubData(Choice.Instance) : nullptr;
        if (Sub && Sub->PlayRange.Value.HasLowerBound())
        {
            const auto Start = Sub->RootToSequenceTransform.Inverse().TryTransformTime(
                Sub->PlayRange.Value.GetLowerBoundValue(), Sub->StartTimeBreadcrumbs);
            if (Start)
            {
                const auto Frame = FFrameRate::TransformTime(*Start, Current->GetRootTickResolution(),
                    Current->GetRootDisplayRate()).RoundToFrame();
                Label += FString::Printf(TEXT(" · 第 %d 帧起"), Frame.Value);
            }
        }
    }
    return Label;
}

TSharedRef<SWidget> MakeTargetMenu(TWeakObjectPtr<AMtoULiveLinkActor> Binding)
{
    FMenuBuilder Menu(true, nullptr);
    Menu.AddMenuEntry(LOCTEXT("Keep", "不替换角色"), LOCTEXT("KeepTip", "跟随期间仍显示原角色。"),
        FSlateIcon(), FUIAction(FExecuteAction::CreateLambda([Binding]()
        {
            if (Binding.IsValid())
            {
                FMtoUSequenceEditor::ClearReplacement(*Binding);
                MtoUDismissEditorActionDiagnostic();
            }
        })));
    if (!Binding.IsValid() || !Session)
    {
        return Menu.MakeWidget();
    }
    const auto Current = FMtoUSequenceEditor::CurrentSequencer();
    Session->Targets.Prune(EditorWorld(), Current.Get());
    const auto Options = Session->Targets.Candidates(*Binding, Current.Get());
    for (bool bSequence : {true, false})
    {
        Menu.BeginSection(bSequence ? TEXT("Sequence") : TEXT("Level"),
            bSequence ? LOCTEXT("InSequence", "当前序列中的角色") : LOCTEXT("InLevel", "关卡中的角色"));
        TSet<FString> Labels;
        for (const FTarget& Choice : Options)
        {
            if (Choice.Guid.IsValid() != bSequence)
            {
                continue;
            }
            FString Label = ChoiceLabel(Choice);
            if (Labels.Contains(Label))
            {
                const FString Base = Label;
                for (int32 Index = 2; Labels.Contains(Label); ++Index)
                {
                    Label = FString::Printf(TEXT("%s（%d）"), *Base, Index);
                }
            }
            Labels.Add(Label);
            Menu.AddMenuEntry(FText::FromString(Label), FText::FromString(Label), FSlateIcon(),
                FUIAction(FExecuteAction::CreateLambda([Binding, Choice]()
                {
                    if (Binding.IsValid())
                    {
                        FString Error;
                        const bool bSelected = SelectTarget(*Binding, Choice, Error);
                        MtoUReportEditorActionResult(bSelected, TEXT("SEQUENCE_TARGET_INVALID"), Error);
                    }
                })));
        }
        Menu.EndSection();
    }
    return Menu.MakeWidget();
}
}
}

void FMtoUSequenceEditor::InstallHooks()
{
    MtoUSequence::Session = MakeUnique<MtoUSequence::FEditorSession>();
    MtoUSequence::Session->Install();
}

void FMtoUSequenceEditor::UninstallHooks()
{
    MtoUSequence::Session.Reset();
}

bool FMtoUSequenceEditor::ReplaceSequenceActor(AMtoULiveLinkActor& Binding, FMovieSceneSequenceID SequenceId,
    FGuid Guid, FString& OutError)
{
    const auto Current = CurrentSequencer();
    if (!Current || !Guid.IsValid())
    {
        OutError = TEXT("请先打开序列并选择要替换的角色。");
        return false;
    }
    return MtoUSequence::SelectTarget(Binding, MtoUSequence::FTarget::ForSequence(*Current, SequenceId, Guid), OutError);
}

void FMtoUSequenceEditor::ClearReplacement(AMtoULiveLinkActor& Binding)
{
    if (MtoUSequence::Session)
    {
        MtoUSequence::Session->Targets.Clear(Binding);
        MtoUSequence::Session->Tick();
    }
}

FString FMtoUSequenceEditor::ReplacementName(const AMtoULiveLinkActor& Binding)
{
    return MtoUSequence::Session ? MtoUSequence::Session->Targets.Name(Binding) : FString();
}

TSharedRef<SWidget> FMtoUSequenceEditor::ReplacementPicker(TWeakObjectPtr<AMtoULiveLinkActor> Binding)
{
    return SNew(SComboButton)
        .Tag("MtoUReplacementPicker")
        .IsEnabled_Lambda([Binding]()
        {
            UWorld* World = Binding.IsValid() ? Binding->GetWorld() : nullptr;
            return World && World == MtoUSequence::EditorWorld() && !World->bIsTearingDown;
        })
        .ToolTipText(LOCTEXT("ReplacementTip", "只在序列跟随时隐藏所选原角色。更换角色会停止跟随，选择不会保存到关卡或序列。"))
        .OnGetMenuContent_Lambda([Binding]() { return MtoUSequence::MakeTargetMenu(Binding); })
        .ButtonContent()
        [
            SNew(STextBlock)
            .AutoWrapText(true)
            .WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
            .Text_Lambda([Binding]()
            {
                const FString Name = Binding.IsValid() ? ReplacementName(*Binding) : FString();
                return Name.IsEmpty() ? LOCTEXT("Select", "替换角色（可选）")
                    : FText::Format(LOCTEXT("Selected", "替换角色：{0}"), FText::FromString(Name));
            })
        ];
}

FMtoUSequenceEditorView FMtoUSequenceEditor::GetView()
{
    FMtoUSequenceEditorView View;
    if (MtoUSequence::Session)
    {
        View = MtoUSequence::Session->Preview.GetView();
        View.CameraSamples = MtoUSequence::Session->Cameras.Samples();
    }
    return View;
}

#undef LOCTEXT_NAMESPACE
