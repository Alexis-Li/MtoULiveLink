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
#include "FbxImporter.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/FileManager.h"
#include "ILevelSequenceEditorToolkit.h"
#include "ISequencer.h"
#include "ISequencerModule.h"
#include "ImageUtils.h"
#include "LevelSequence.h"
#include "LevelSequenceSpawnRegister.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/Parse.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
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

TSharedPtr<SWindow> FindExportWindow(const TSharedRef<SWindow>& Root, const SWindow* Excluded)
{
    if (&Root.Get() != Excluded && FindExportWidget<SButton>(Root->GetContent(), "MtoUShotPublish"))
    {
        return Root;
    }
    for (const TSharedRef<SWindow>& Child : Root->GetChildWindows())
    {
        if (TSharedPtr<SWindow> Window = FindExportWindow(Child, Excluded))
        {
            return Window;
        }
    }
    return nullptr;
}

TSharedPtr<SWindow> FindExportWindow(const SWindow* Excluded = nullptr)
{
    for (const TSharedRef<SWindow>& Root : FSlateApplication::Get().GetInteractiveTopLevelWindows())
    {
        if (TSharedPtr<SWindow> Window = FindExportWindow(Root, Excluded))
        {
            return Window;
        }
    }
    return nullptr;
}

bool ExerciseWindow(FAutomationTestBase& Test, bool bDesktop)
{
    UWorld* World = FAutomationEditorCommonUtils::CreateNewMap();
    if (!Test.TestNotNull(TEXT("Editor world"), World))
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
    UStaticMesh* Sphere = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));
    if (!Test.TestNotNull(TEXT("Engine cube"), Cube) || !Test.TestNotNull(TEXT("Engine sphere"), Sphere))
    {
        return false;
    }
    const int32 FixtureTriangles = Cube->GetNumTriangles(0);
    const int32 ReplacementTriangles = Sphere->GetNumTriangles(0);
    Test.TestTrue(TEXT("Fixture has renderable triangles"), FixtureTriangles > 0);
    Test.TestTrue(TEXT("Replacement mesh has a different triangle count"),
        ReplacementTriangles > 0 && ReplacementTriangles != FixtureTriangles);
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
    TSharedPtr<ISequencer> Sequencer;
    ON_SCOPE_EXIT
    {
        MtoUShotExportWindow::Close();
        if (bDesktop)
        {
            Editors->CloseAllEditorsForAsset(Sequence.Get());
        }
        else if (Sequencer)
        {
            Sequencer->Close();
        }
        Sequence->ClearFlags(RF_Public | RF_Standalone);
        AssetPackage->SetDirtyFlag(false);
    };

    if (bDesktop)
    {
        if (!Test.TestTrue(TEXT("Open Level Sequence through its real editor"), Editors->OpenEditorForAsset(Sequence.Get())))
        {
            return false;
        }
        IAssetEditorInstance* Editor = Editors->FindEditorForAsset(Sequence.Get(), false);
        if (!Test.TestNotNull(TEXT("Level Sequence toolkit"), Editor)
            || !Test.TestTrue(TEXT("Correct editor type"), Editor->GetEditorName() == TEXT("LevelSequenceEditor")))
        {
            return false;
        }
        Sequencer = static_cast<ILevelSequenceEditorToolkit*>(Editor)->GetSequencer();
    }
    else
    {
        FSequencerInitParams Init;
        Init.RootSequence = Sequence.Get();
        Init.PlaybackContext.BindLambda([World]() -> UObject* { return World; });
        Init.ViewParams.UniqueName = TEXT("MtoUShotExportWindowTests");
        Init.SpawnRegister = MakeShared<FLevelSequenceSpawnRegister>();
        Sequencer = FModuleManager::LoadModuleChecked<ISequencerModule>("Sequencer").CreateSequencer(Init);
    }
    if (!Test.TestTrue(TEXT("Open Sequencer"), Sequencer.IsValid()))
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
    if (!Test.TestNotNull(TEXT("Export action in the product Sequencer toolbar"), Command))
    {
        return false;
    }

    TSharedPtr<SWindow> Window;
    if (bDesktop)
    {
        if (!Test.TestTrue(TEXT("Execute the toolbar command"), Command->TryExecuteToolUIAction(ToolBar->Context)))
        {
            return false;
        }
        Window = FindExportWindow();
        if (!Test.TestTrue(TEXT("Toolbar opens the export window"), Window.IsValid()))
        {
            return false;
        }
    }
    const TSharedRef<SWidget> Widget = Window ? Window->GetContent() : MtoUShotExportWindow::CreateContent(Sequencer);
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
    if (!Test.TestTrue(TEXT("All export controls are present"),
        Directory && Width && Height && IncludeScene && Search && SelectAll && ClearAll && Totals && Result && Export))
    {
        return false;
    }
    Test.TestEqual(TEXT("Default width"), Width->GetText().ToString(), FString(TEXT("1920")));
    Test.TestEqual(TEXT("Height rounds to nearest even from the first camera"), Height->GetText().ToString(), FString(TEXT("1402")));

    const FString SaveRoot = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectIntermediateDir(),
        TEXT("MtoUShotExportUI-") + Unique));
    const FString PackageDirectory = FPaths::Combine(SaveRoot, SequenceName);
    const FString Manifest = FPaths::Combine(PackageDirectory, TEXT("shot_package.json"));
    const FString FBX = FPaths::Combine(PackageDirectory, TEXT("scene.fbx"));
    const FString Blocker = FPaths::Combine(SaveRoot, TEXT("occupied"));
    const FString CopyRoot = SaveRoot / TEXT("Camera_001");
    const FString CopyDirectory = CopyRoot / SequenceName;
    const FString CopyManifest = CopyDirectory / TEXT("shot_package.json");
    IFileManager& Files = IFileManager::Get();
    ON_SCOPE_EXIT
    {
        Files.Delete(*Manifest);
        Files.Delete(*FBX);
        Files.Delete(*Blocker);
        Files.Delete(*CopyManifest);
        Files.DeleteDirectory(*CopyDirectory);
        Files.DeleteDirectory(*CopyRoot);
        Files.DeleteDirectory(*PackageDirectory);
        Files.DeleteDirectory(*SaveRoot);
    };

    Directory->SetText(FText::FromString(SaveRoot));
    Width->SetText(FText::FromString(TEXT("1920px")));
    Export->SimulateClick();
    Test.TestTrue(TEXT("Invalid dimension has a Chinese action diagnostic"),
        Result->GetText().ToString().Contains(TEXT("输出分辨率无效")));
    Test.TestFalse(TEXT("Invalid dimension does not write a manifest"), Files.FileExists(*Manifest));
    Width->SetText(FText::FromString(TEXT("1920")));

    IncludeScene->ToggleCheckedState();
    Export->SimulateClick();
    Test.TestTrue(TEXT("Enabled scene with no checks reports a specific error"),
        Result->GetText().ToString().Contains(TEXT("请勾选要导出的场景对象")));
    Test.TestFalse(TEXT("Empty scene selection does not publish"), Files.FileExists(*Manifest));

    const auto ShowsTotals = [&Totals](int32 ObjectCount, int32 Triangles)
    {
        const FString Expected = FString::Printf(TEXT("已选 %d 个对象 · %d 个三角面"),
            ObjectCount, Triangles);
        return Totals->GetText().ToString().Contains(Expected);
    };
    Search->SetText(FText::FromString(TEXT("Environment/Walls")));
    SelectAll->SimulateClick();
    Test.TestTrue(TEXT("Folder filtering selects only the matching mesh"),
        ShowsTotals(1, FixtureTriangles));
    Search->SetText(FText::GetEmpty());
    SelectAll->SimulateClick();
    Test.TestTrue(TEXT("All loaded scene mesh objects selected"),
        ShowsTotals(2, 2 * FixtureTriangles));
    Search->SetText(FText::FromString(TEXT("Lamp")));
    ClearAll->SimulateClick();
    Test.TestTrue(TEXT("Clearing the visible match leaves the other checked object"),
        ShowsTotals(1, FixtureTriangles));

    Wall->GetStaticMeshComponent()->SetStaticMesh(Sphere);
    Export->SimulateClick();
    Test.TestTrue(TEXT("Export reports that the scene changed and the list was refreshed"),
        Result->GetText().ToString().Contains(TEXT("已刷新场景列表和三角面数")));
    Test.TestFalse(TEXT("Changed scene does not publish a manifest"), Files.FileExists(*Manifest));
    Test.TestFalse(TEXT("Changed scene does not publish an FBX"), Files.FileExists(*FBX));
    Test.TestTrue(TEXT("The same actor remains checked with its updated triangle count"),
        ShowsTotals(1, ReplacementTriangles));
    Test.TestEqual(TEXT("The active scene filter remains in place"), Search->GetText().ToString(), FString(TEXT("Lamp")));
    ClearAll->SimulateClick();
    Test.TestTrue(TEXT("The refreshed list still filters out the checked wall"), ShowsTotals(1, ReplacementTriangles));

    Export->SimulateClick();
    const FString Summary = Result->GetText().ToString();
    const bool bSucceeded = Test.TestTrue(FString::Printf(TEXT("Export success describes shots, frames, rate and directory (%s)"), *Summary),
        Summary.Contains(TEXT("已导出 1 个镜头")) && Summary.Contains(TEXT("2–4"))
        && Summary.Contains(TEXT("24000/1001")) && Summary.Contains(PackageDirectory));
    FMtoUShotPackageData Data;
    FMtoUShotPackageError Error;
    FString Json;
    if (Test.TestTrue(TEXT("Read back the actual camera package"),
        FFileHelper::LoadFileToString(Json, *Manifest) && FMtoUShotPackage::Parse(Json, Data, Error)))
    {
        Test.TestEqual(TEXT("Exported correct sequence"), Data.Source.SequencePath, Sequence->GetPathName());
        Test.TestEqual(TEXT("Resolution used in the saved camera package"), Data.Source.OutputResolution, FIntPoint(1920, 1402));
        Test.TestEqual(TEXT("Checked object count in manifest"), Data.Scene.ObjectCount, static_cast<int64>(1));
        Test.TestEqual(TEXT("Updated checked triangle count in manifest"), Data.Scene.TriangleCount,
            static_cast<int64>(ReplacementTriangles));
    }
    Test.TestTrue(TEXT("Scene FBX appears next to the actual manifest"), Files.FileSize(*FBX) > 0);
    fbxsdk::FbxManager* Manager = fbxsdk::FbxManager::Create();
    ON_SCOPE_EXIT { Manager->Destroy(); };
    Manager->SetIOSettings(fbxsdk::FbxIOSettings::Create(Manager, IOSROOT));
    auto* Reader = fbxsdk::FbxImporter::Create(Manager, "");
    auto* FbxScene = fbxsdk::FbxScene::Create(Manager, "WindowReadback");
    if (Test.TestTrue(TEXT("Read back the updated scene FBX"),
        Reader->Initialize(TCHAR_TO_UTF8(*FBX), -1, Manager->GetIOSettings()) && Reader->Import(FbxScene))
        && Test.TestEqual(TEXT("Only the checked actor's mesh was exported"), FbxScene->GetSrcObjectCount<fbxsdk::FbxMesh>(), 1))
    {
        const fbxsdk::FbxMesh* FbxMesh = FbxScene->GetSrcObject<fbxsdk::FbxMesh>(0);
        Test.TestEqual(TEXT("Exported FBX polygon count matches the refreshed manifest"),
            static_cast<int64>(FbxMesh->GetPolygonCount()), Data.Scene.TriangleCount);
    }
    Reader->Destroy(); // Release the FBX before exercising camera-only replacement.
    Test.TestEqual(TEXT("Original Sequencer time"), Sequencer->GetGlobalTime().Time, OriginalTime);
    Test.TestEqual(TEXT("Original playback state"), Sequencer->GetPlaybackStatus(), OriginalStatus);
    Test.TestTrue(TEXT("Previous actor remains selected"), Prop->IsSelectedInEditor());
    Test.TestFalse(TEXT("Sequence package stays clean"), AssetPackage->IsDirty());

    FString Screenshot;
    if (bDesktop && bSucceeded && FParse::Value(FCommandLine::Get(), TEXT("MtoUShotExportScreenshot="), Screenshot))
    {
        Search->SetText(FText::GetEmpty());
        Window->SlatePrepass();
        TArray<FColor> Pixels;
        FIntVector Size;
        if (Test.TestTrue(TEXT("Capture the visible export window"), FSlateApplication::Get().TakeScreenshot(Window.ToSharedRef(), Pixels, Size)))
        {
            TArray64<uint8> Png;
            FImageUtils::PNGCompressImageArray(Size.X, Size.Y, Pixels, Png);
            Test.TestTrue(TEXT("Write the export window screenshot"), FFileHelper::SaveArrayToFile(Png, *Screenshot));
        }
    }


    Test.TestTrue(TEXT("Create a real occupied output path"), FFileHelper::SaveStringToFile(TEXT("occupied"), *Blocker));
    Directory->SetText(FText::FromString(Blocker));
    Export->SimulateClick();
    Test.TestTrue(TEXT("Write failure explains the output directory"),
        Result->GetText().ToString().Contains(TEXT("无法写入相机包目录")));
    FString Remembered;
    GConfig->GetString(Section, Key, Remembered, GEditorPerProjectIni);
    Test.TestEqual(TEXT("Failed export retains the previous usable directory"), Remembered, SaveRoot);

    const auto ReadBytes = [](const FString& Path)
    {
        TArray<uint8> Bytes;
        FFileHelper::LoadFileToArray(Bytes, *Path);
        return Bytes;
    };
    const TArray<uint8> OldJson = ReadBytes(Manifest);
    const TArray<uint8> OldFBX = ReadBytes(FBX);
    const auto OriginalIntact = [&]()
    {
        return !OldJson.IsEmpty() && !OldFBX.IsEmpty()
            && ReadBytes(Manifest) == OldJson && ReadBytes(FBX) == OldFBX;
    };
    const auto ExerciseChoice = [&](const TSharedRef<SWidget>& Content, bool bSaveAs)
    {
        const auto Publish = FindExportWidget<SButton>(Content, "MtoUShotPublish");
        const auto Cancel = FindExportWidget<SButton>(Content, "MtoUShotCancel");
        const auto SaveAs = FindExportWidget<SButton>(Content, "MtoUShotSaveAs");
        const auto Replace = FindExportWidget<SButton>(Content, "MtoUShotReplace");
        const auto Status = FindExportWidget<STextBlock>(Content, "MtoUShotResult");
        if (!Test.TestTrue(TEXT("Camera-only export offers all three choices"),
            Publish && Cancel && SaveAs && Replace && Status))
        {
            return;
        }
        Publish->SimulateClick();
        Test.TestTrue(TEXT("Show old and new destinations before writing"),
            Status->GetText().ToString().Contains(PackageDirectory)
            && Status->GetText().ToString().Contains(bSaveAs ? CopyDirectory : SaveRoot / TEXT("Camera_002"))
            && OriginalIntact());
        Cancel->SimulateClick();
        Test.TestTrue(TEXT("Cancel keeps the entire package and writes no copy"),
            OriginalIntact() && !Files.DirectoryExists(*(bSaveAs ? CopyRoot : SaveRoot / TEXT("Camera_002"))));
        if (bSaveAs)
        {
            Publish->SimulateClick();
            const float PriorFov = Camera->GetCameraComponent()->FieldOfView;
            Camera->GetCameraComponent()->SetFieldOfView(PriorFov + 5.0f);
            Replace->SimulateClick();
            Test.TestTrue(TEXT("A camera change invalidates replacement consent"),
                OriginalIntact() && Status->GetText().ToString().Contains(TEXT("已变化")));
            Camera->GetCameraComponent()->SetFieldOfView(PriorFov);
        }
#if PLATFORM_WINDOWS
        else
        {
            TUniquePtr<FArchive> LockedScene(Files.CreateFileReader(*FBX));
            Test.TestTrue(TEXT("Lock the original scene for replacement"), LockedScene.IsValid());
            Publish->SimulateClick();
            Replace->SimulateClick();
            Test.TestTrue(TEXT("A blocked replacement reports the write failure and preserves both files"),
                Status->GetText().ToString().Contains(TEXT("无法写入相机包目录")) && OriginalIntact());
        }
#endif
        Publish->SimulateClick();
        (bSaveAs ? SaveAs : Replace)->SimulateClick();
        const FString Published = bSaveAs ? CopyManifest : Manifest;
        FString Body;
        FMtoUShotPackageData Parsed;
        Test.TestTrue(TEXT("Read camera-only publication from the chosen location"),
            FFileHelper::LoadFileToString(Body, *Published) && FMtoUShotPackage::Parse(Body, Parsed, Error)
            && !Parsed.Scene.bIncluded && Status->GetText().ToString().Contains(TEXT("已导出")));
        Test.TestTrue(TEXT("Only replacement removes the old scene"),
            bSaveAs ? OriginalIntact() && !Files.FileExists(*(CopyDirectory / TEXT("scene.fbx")))
                    : !Files.FileExists(*FBX));
        Publish->SimulateClick();
        Test.TestTrue(TEXT("Next export is usable without a stale choice"),
            Status->GetText().ToString().Contains(TEXT("已导出")));
    };
    Directory->SetText(FText::FromString(SaveRoot));
    IncludeScene->ToggleCheckedState();
    ExerciseChoice(Widget, true);

    const TSharedRef<SWidget> Panel = FMtoUPanel::CreateWidget();
    const auto PanelButton = FindExportWidget<SButton>(Panel, "MtoUOpenShotExport");
    if (!Test.TestTrue(TEXT("Product panel has its camera export button"), PanelButton.IsValid()))
    {
        return false;
    }

    TSharedPtr<SWidget> Reopened;
    if (bDesktop)
    {
        MtoUShotExportWindow::Close();
        PanelButton->SimulateClick();
        if (const TSharedPtr<SWindow> ReopenedWindow = FindExportWindow(Window.Get()))
        {
            Reopened = ReopenedWindow->GetContent();
        }
    }
    else
    {
        Reopened = MtoUShotExportWindow::CreateContent(Sequencer);
    }
    const TSharedPtr<SEditableTextBox> ReopenedDirectory = Reopened
        ? FindExportWidget<SEditableTextBox>(Reopened.ToSharedRef(), "MtoUShotDirectory") : nullptr;
    if (Test.TestTrue(TEXT("The exporter reopens"), ReopenedDirectory.IsValid()))
    {
        Test.TestEqual(TEXT("Directory is remembered on reopen"), ReopenedDirectory->GetText().ToString(), CopyRoot);
        ReopenedDirectory->SetText(FText::FromString(SaveRoot));
        ExerciseChoice(Reopened.ToSharedRef(), false);
    }
    return true;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUShotExportWindowTest,
    "MtoULiveLinkEditor.ShotExport.Window",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FMtoUShotExportWindowTest::RunTest(const FString& Parameters)
{
    return ExerciseWindow(*this, false);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUShotExportWindowEntriesTest,
    "MtoUOptIn.Editor.ShotExport.WindowEntries",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FMtoUShotExportWindowEntriesTest::RunTest(const FString& Parameters)
{
    return TestTrue(TEXT("A rendering editor is required; remove -NullRHI"), FApp::CanEverRender())
        && ExerciseWindow(*this, true);
}

#endif
