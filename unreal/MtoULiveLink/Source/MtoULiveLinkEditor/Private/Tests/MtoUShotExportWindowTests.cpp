// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoUDiagnostics.h"
#include "MtoUPanel.h"
#include "MtoUShotExportWindow.h"
#include "MtoUShotPackage.h"

#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/FileManager.h"
#include "ILevelSequenceEditorToolkit.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "MovieScene.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "SequencerToolMenuContext.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Tests/AutomationEditorCommon.h"
#include "ToolMenus.h"
#include "Tracks/MovieSceneCameraCutTrack.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"

namespace
{
template <typename WidgetType>
TSharedPtr<WidgetType> FindExportWidget(const TSharedRef<SWidget>& Root, const FName Tag)
{
    if (Root->GetTag() == Tag)
    {
        return StaticCastSharedRef<WidgetType>(Root);
    }
    FChildren* Children = Root->GetChildren();
    for (int32 Index = 0; Children && Index < Children->Num(); ++Index)
    {
        if (TSharedPtr<WidgetType> Widget = FindExportWidget<WidgetType>(Children->GetChildAt(Index), Tag))
        {
            return Widget;
        }
    }
    return nullptr;
}

TSharedPtr<SWindow> FindExportWindow(const TSharedRef<SWindow>& Root)
{
    if (FindExportWidget<SButton>(Root->GetContent(), "MtoUShotPublish"))
    {
        return Root;
    }
    for (const TSharedRef<SWindow>& Child : Root->GetChildWindows())
    {
        if (TSharedPtr<SWindow> Window = FindExportWindow(Child))
        {
            return Window;
        }
    }
    return nullptr;
}

TSharedPtr<SWindow> FindExportWindow()
{
    for (const TSharedRef<SWindow>& Root : FSlateApplication::Get().GetInteractiveTopLevelWindows())
    {
        if (TSharedPtr<SWindow> Window = FindExportWindow(Root))
        {
            return Window;
        }
    }
    return nullptr;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUShotExportWindowTest,
    "MtoULiveLinkEditor.ShotExport.Window",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FMtoUShotExportWindowTest::RunTest(const FString& Parameters)
{
    UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
    if (!TestNotNull(TEXT("Editor world"), World))
    {
        return false;
    }

    const FString Unique = FGuid::NewGuid().ToString(EGuidFormats::Digits);
    const FString SequenceName = FString(TEXT("ShotExportWindow_")) + Unique;
    UPackage* AssetPackage = CreatePackage(*(FString(TEXT("/Game/")) + SequenceName));
    TStrongObjectPtr<ULevelSequence> Sequence(NewObject<ULevelSequence>(AssetPackage, *SequenceName, RF_Public | RF_Standalone));
    Sequence->Initialize();
    UMovieScene* MovieScene = Sequence->GetMovieScene();
    MovieScene->SetTickResolutionDirectly(FFrameRate(24000, 1));
    MovieScene->SetDisplayRate(FFrameRate(24000, 1001));
    MovieScene->SetPlaybackRange(2002, 3003);

    ACameraActor* Camera = World->SpawnActor<ACameraActor>();
    Camera->GetCameraComponent()->AspectRatio = 1.37f;
    Camera->GetCameraComponent()->bConstrainAspectRatio = true;
    const FGuid CameraBinding = MovieScene->AddPossessable(TEXT("Shot Camera"), Camera->GetClass());
    Sequence->BindPossessableObject(CameraBinding, *Camera, World);
    auto* Track = CastChecked<UMovieSceneCameraCutTrack>(MovieScene->AddCameraCutTrack(UMovieSceneCameraCutTrack::StaticClass()));
    auto* Cut = CastChecked<UMovieSceneCameraCutSection>(Track->CreateNewSection());
    Cut->SetRange(MovieScene->GetPlaybackRange());
    Cut->SetCameraGuid(CameraBinding);
    Track->AddSection(*Cut);
    AssetPackage->SetDirtyFlag(false);

    UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
    if (!TestNotNull(TEXT("Engine cube"), Cube))
    {
        return false;
    }
    auto* Wall = World->SpawnActor<AStaticMeshActor>();
    Wall->SetActorLabel(TEXT("NorthWall"));
    Wall->SetFolderPath(TEXT("Environment/Walls"));
    Wall->GetStaticMeshComponent()->SetStaticMesh(Cube);
    auto* Prop = World->SpawnActor<AStaticMeshActor>();
    Prop->SetActorLabel(TEXT("Lamp"));
    Prop->SetFolderPath(TEXT("Environment/Props"));
    Prop->GetStaticMeshComponent()->SetStaticMesh(Cube);
    GEditor->SelectActor(Prop, true, false);

    // Restore the actual project setting after exercising write and reopen through the UI.
    constexpr TCHAR Section[] = TEXT("MtoU.ShotExport");
    constexpr TCHAR Key[] = TEXT("LastDirectory");
    FString PreviousRoot;
    const bool bHadRoot = GConfig->GetString(Section, Key, PreviousRoot, GEditorPerProjectIni);
    ON_SCOPE_EXIT
    {
        if (bHadRoot)
        {
            GConfig->SetString(Section, Key, *PreviousRoot, GEditorPerProjectIni);
        }
        else
        {
            GConfig->RemoveKey(Section, Key, GEditorPerProjectIni);
        }
        GConfig->Flush(false, GEditorPerProjectIni);
        MtoUClearEditorActionDiagnostic();
    };

    UAssetEditorSubsystem* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
    ON_SCOPE_EXIT
    {
        MtoUShotExportWindow::Close();
        Editors->CloseAllEditorsForAsset(Sequence.Get());
        Sequence->ClearFlags(RF_Public | RF_Standalone);
        AssetPackage->SetDirtyFlag(false);
    };

    if (!TestTrue(TEXT("Open Level Sequence through its real editor"), Editors->OpenEditorForAsset(Sequence.Get())))
    {
        return false;
    }
    IAssetEditorInstance* Editor = Editors->FindEditorForAsset(Sequence.Get(), false);
    if (!TestNotNull(TEXT("Level Sequence toolkit"), Editor)
        || !TestTrue(TEXT("Correct editor type"), Editor->GetEditorName() == TEXT("LevelSequenceEditor")))
    {
        return false;
    }
    const TSharedPtr<ISequencer> Sequencer = static_cast<ILevelSequenceEditorToolkit*>(Editor)->GetSequencer();
    if (!TestTrue(TEXT("Open Sequencer"), Sequencer.IsValid()))
    {
        return false;
    }
    Sequencer->SetGlobalTime(FFrameTime(FFrameNumber(2710)));
    const FFrameTime OriginalTime = Sequencer->GetGlobalTime().Time;
    const EMovieScenePlayerStatus::Type OriginalStatus = Sequencer->GetPlaybackStatus();

    USequencerToolMenuContext* Context = NewObject<USequencerToolMenuContext>();
    Context->WeakSequencer = Sequencer;
    UToolMenu* ToolBar = UToolMenus::Get()->GenerateMenu("Sequencer.MainToolBar", FToolMenuContext(Context));
    FToolMenuSection* ExportSection = ToolBar ? ToolBar->FindSection("MtoUShotExport") : nullptr;
    FToolMenuEntry* Command = ExportSection ? ExportSection->FindEntry("MtoUExportShotPackage") : nullptr;
    if (!TestNotNull(TEXT("Export action in the product Sequencer toolbar"), Command)
        || !TestTrue(TEXT("Execute the toolbar command"), Command->TryExecuteToolUIAction(ToolBar->Context)))
    {
        return false;
    }
    TSharedPtr<SWindow> Window = FindExportWindow();
    if (!TestTrue(TEXT("Toolbar opens the export window"), Window.IsValid()))
    {
        return false;
    }

    const TSharedRef<SWidget> Widget = Window->GetContent();
    const auto Directory = FindExportWidget<SEditableTextBox>(Widget, "MtoUShotDirectory");
    const auto Width = FindExportWidget<SEditableTextBox>(Widget, "MtoUShotWidth");
    const auto Height = FindExportWidget<SEditableTextBox>(Widget, "MtoUShotHeight");
    const auto IncludeScene = FindExportWidget<SCheckBox>(Widget, "MtoUShotIncludeScene");
    const auto Search = FindExportWidget<SSearchBox>(Widget, "MtoUShotSceneSearch");
    const auto SelectAll = FindExportWidget<SButton>(Widget, "MtoUShotSelectAll");
    const auto ClearAll = FindExportWidget<SButton>(Widget, "MtoUShotClearAll");
    const auto Totals = FindExportWidget<STextBlock>(Widget, "MtoUShotSceneTotals");
    const auto Result = FindExportWidget<STextBlock>(Widget, "MtoUShotResult");
    const auto Export = FindExportWidget<SButton>(Widget, "MtoUShotPublish");
    if (!TestTrue(TEXT("All export controls are present"),
        Directory && Width && Height && IncludeScene && Search && SelectAll && ClearAll && Totals && Result && Export))
    {
        return false;
    }
    TestEqual(TEXT("Default width"), Width->GetText().ToString(), FString(TEXT("1920")));
    TestEqual(TEXT("Height rounds to nearest even from the first camera"), Height->GetText().ToString(), FString(TEXT("1402")));

    const FString SaveRoot = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectIntermediateDir(),
        TEXT("MtoUShotExportUI-") + Unique));
    const FString PackageDirectory = FPaths::Combine(SaveRoot, SequenceName);
    const FString Manifest = FPaths::Combine(PackageDirectory, TEXT("shot_package.json"));
    const FString FBX = FPaths::Combine(PackageDirectory, TEXT("scene.fbx"));
    const FString Blocker = FPaths::Combine(SaveRoot, TEXT("occupied"));
    IFileManager& Files = IFileManager::Get();
    ON_SCOPE_EXIT
    {
        Files.Delete(*Manifest);
        Files.Delete(*FBX);
        Files.Delete(*Blocker);
        Files.DeleteDirectory(*PackageDirectory);
        Files.DeleteDirectory(*SaveRoot);
    };

    Directory->SetText(FText::FromString(SaveRoot));
    Width->SetText(FText::FromString(TEXT("1920px")));
    Export->SimulateClick();
    TestTrue(TEXT("Invalid dimension has a Chinese action diagnostic"),
        Result->GetText().ToString().Contains(TEXT("输出分辨率无效")));
    TestFalse(TEXT("Invalid dimension does not write a manifest"), Files.FileExists(*Manifest));
    Width->SetText(FText::FromString(TEXT("1920")));

    IncludeScene->ToggleCheckedState();
    Export->SimulateClick();
    TestTrue(TEXT("Enabled scene with no checks reports a specific error"),
        Result->GetText().ToString().Contains(TEXT("请勾选要导出的场景对象")));
    TestFalse(TEXT("Empty scene selection does not publish"), Files.FileExists(*Manifest));

    Search->SetText(FText::FromString(TEXT("Environment/Walls")));
    SelectAll->SimulateClick();
    TestTrue(TEXT("Folder filtering selects only the matching mesh"),
        Totals->GetText().ToString().Contains(TEXT("已选 1 个对象 · 12 个三角面")));
    Search->SetText(FText::GetEmpty());
    SelectAll->SimulateClick();
    TestTrue(TEXT("All loaded scene mesh objects selected"),
        Totals->GetText().ToString().Contains(TEXT("已选 2 个对象 · 24 个三角面")));
    Search->SetText(FText::FromString(TEXT("Lamp")));
    ClearAll->SimulateClick();
    TestTrue(TEXT("Clearing the visible match leaves the other checked object"),
        Totals->GetText().ToString().Contains(TEXT("已选 1 个对象 · 12 个三角面")));

    Export->SimulateClick();
    const FString Summary = Result->GetText().ToString();
    TestTrue(FString::Printf(TEXT("Export success describes shots, frames, rate and directory (%s)"), *Summary),
        Summary.Contains(TEXT("已导出 1 个镜头")) && Summary.Contains(TEXT("2–4"))
        && Summary.Contains(TEXT("24000/1001")) && Summary.Contains(PackageDirectory));
    FMtoUShotPackageData Data;
    FMtoUShotPackageError Error;
    FString Json;
    if (TestTrue(TEXT("Read back the actual camera package"),
        FFileHelper::LoadFileToString(Json, *Manifest) && FMtoUShotPackage::Parse(Json, Data, Error)))
    {
        TestEqual(TEXT("Exported correct sequence"), Data.Source.SequencePath, Sequence->GetPathName());
        TestEqual(TEXT("Resolution used in the saved camera package"), Data.Source.OutputResolution, FIntPoint(1920, 1402));
        TestEqual(TEXT("Checked object count in manifest"), Data.Scene.ObjectCount, static_cast<int64>(1));
        TestEqual(TEXT("Checked triangle count in manifest"), Data.Scene.TriangleCount, static_cast<int64>(12));
    }
    TestTrue(TEXT("Scene FBX appears next to the actual manifest"), Files.FileSize(*FBX) > 0);
    TestEqual(TEXT("Original Sequencer time"), Sequencer->GetGlobalTime().Time, OriginalTime);
    TestEqual(TEXT("Original playback state"), Sequencer->GetPlaybackStatus(), OriginalStatus);
    TestTrue(TEXT("Previous actor remains selected"), Prop->IsSelectedInEditor());
    TestFalse(TEXT("Sequence package stays clean"), AssetPackage->IsDirty());

    TestTrue(TEXT("Create a real occupied output path"), FFileHelper::SaveStringToFile(TEXT("occupied"), *Blocker));
    Directory->SetText(FText::FromString(Blocker));
    Export->SimulateClick();
    TestTrue(TEXT("Write failure explains the output directory"),
        Result->GetText().ToString().Contains(TEXT("无法写入相机包目录")));
    FString Remembered;
    GConfig->GetString(Section, Key, Remembered, GEditorPerProjectIni);
    TestEqual(TEXT("Failed export retains the previous usable directory"), Remembered, SaveRoot);

    MtoUShotExportWindow::Close();
    Window.Reset();
    const TSharedRef<SWidget> Panel = FMtoUPanel::CreateWidget();
    const auto PanelButton = FindExportWidget<SButton>(Panel, "MtoUOpenShotExport");
    if (!TestTrue(TEXT("Product panel has its camera export button"), PanelButton.IsValid()))
    {
        return false;
    }
    PanelButton->SimulateClick();
    const TSharedPtr<SWindow> Reopened = FindExportWindow();
    const TSharedPtr<SEditableTextBox> ReopenedDirectory = Reopened
        ? FindExportWidget<SEditableTextBox>(Reopened->GetContent(), "MtoUShotDirectory") : nullptr;
    if (TestTrue(TEXT("Product panel opens the same exporter"), ReopenedDirectory.IsValid()))
    {
        TestEqual(TEXT("Directory is remembered when reopened from the panel"), ReopenedDirectory->GetText().ToString(), SaveRoot);
    }
    return true;
}

#endif