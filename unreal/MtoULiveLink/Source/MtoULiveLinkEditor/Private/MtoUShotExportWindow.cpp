// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUShotExportWindow.h"

#include "MtoUDiagnostics.h"
#include "MtoUSequenceCameraSampler.h"
#include "MtoUSequenceEditor.h"
#include "MtoUShotSceneExport.h"

#include "DesktopPlatformModule.h"
#include "Editor.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/PlatformFileManager.h"
#include "IDesktopPlatform.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "SequencerToolMenuContext.h"
#include "Styling/AppStyle.h"
#include "ToolMenus.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Views/STreeView.h"

#define LOCTEXT_NAMESPACE "MtoUShotExport"

namespace
{
constexpr TCHAR PreferencesSection[] = TEXT("MtoU.ShotExport");
constexpr TCHAR DirectoryKey[] = TEXT("LastDirectory");
constexpr TCHAR NoSequenceCode[] = TEXT("SHOT_EXPORT_NO_SEQUENCE");
constexpr TCHAR PathCode[] = TEXT("SHOT_EXPORT_PATH_UNWRITABLE");

TWeakPtr<SWindow> ActiveWindow;
TWeakPtr<ISequencer> ActiveWindowSequencer;
TWeakObjectPtr<ULevelSequence> ActiveWindowSequence;

const FText ExportTitle = LOCTEXT("WindowTitle", "导出相机到 Maya");

TSharedRef<STextBlock> Label(const FText& Text)
{
    return SNew(STextBlock).Text(Text);
}

bool ParseDimension(const FText& Text, int32& OutDimension)
{
    const FString Value = Text.ToString().TrimStartAndEnd();
    if (Value.IsEmpty() || Value.Len() > 10)
    {
        return false;
    }
    for (const TCHAR Digit : Value)
    {
        if (Digit < TEXT('0') || Digit > TEXT('9'))
        {
            return false;
        }
    }
    const int64 Parsed = FCString::Atoi64(*Value);
    if (Parsed <= 0 || Parsed > MAX_int32)
    {
        return false;
    }
    OutDimension = static_cast<int32>(Parsed);
    return true;
}


struct FSceneNode
{
    FSceneNode(FString InLabel, FString InTooltip = {}, int32 InActorIndex = INDEX_NONE)
        : Label(MoveTemp(InLabel)), Tooltip(MoveTemp(InTooltip)), ActorIndex(InActorIndex)
    {
    }

    FString Label;
    FString Tooltip;
    int32 ActorIndex;
    ECheckBoxState CheckState = ECheckBoxState::Unchecked;
    TArray<TSharedPtr<FSceneNode>> Children;
};

using FSceneNodePtr = TSharedPtr<FSceneNode>;

class SMtoUShotExportWindow final : public SCompoundWidget
{
public:
    SLATE_BEGIN_ARGS(SMtoUShotExportWindow) {}
        SLATE_ARGUMENT(TSharedPtr<ISequencer>, Sequencer)
    SLATE_END_ARGS()

    void Construct(const FArguments& Args)
    {
        Sequencer = Args._Sequencer;
        auto* Sequence = Args._Sequencer
            ? Cast<ULevelSequence>(Args._Sequencer->GetRootMovieSceneSequence()) : nullptr;
        SourceSequence = Sequence;
        const FText SequenceName = Sequence ? FText::FromString(Sequence->GetName()) : FText::GetEmpty();
        FString SaveRoot;
        GConfig->GetString(PreferencesSection, DirectoryKey, SaveRoot, GEditorPerProjectIni);
        if (SaveRoot.IsEmpty())
        {
            SaveRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir());
            FPaths::NormalizeDirectoryName(SaveRoot);
        }

        FIntPoint Resolution(1920, 1080);
        FMtoUShotPackageError Error;
        if (Sequence)
        {
            FMtoUSequenceCameraSampler::GetDefaultResolution(*Args._Sequencer, Resolution, Error);
        }
        else
        {
            Error = {NoSequenceCode, {}};
        }
        if (!Error.Code.IsEmpty())
        {
            ShowError(Error);
        }

        ChildSlot
        [
            SNew(SBorder).BorderImage(FAppStyle::GetBrush("Brushes.Panel")).Padding(16.0f)
            [
                SNew(SVerticalBox)
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 14)
                [
                    Label(Sequence
                        ? FText::Format(LOCTEXT("SequenceName", "序列：{0}"), SequenceName)
                        : LOCTEXT("NoSequenceName", "未打开 Level Sequence"))
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 10)
                [
                    SNew(SHorizontalBox)
                    + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 8, 0)
                    [Label(LOCTEXT("SaveRoot", "保存根目录"))]
                    + SHorizontalBox::Slot().FillWidth(1)
                    [
                        SAssignNew(DirectoryInput, SEditableTextBox)
                        .Tag("MtoUShotDirectory")
                        .Text(FText::FromString(SaveRoot))
                        .OnTextChanged_Lambda([this](const FText&) { ClearChoice(); })
                        .ToolTipText(LOCTEXT("SaveRootTooltip", "相机包会存入此目录下与序列同名的文件夹。"))
                    ]
                    + SHorizontalBox::Slot().AutoWidth().Padding(8, 0, 0, 0)
                    [
                        SNew(SButton).Text(LOCTEXT("Browse", "浏览…"))
                        .OnClicked(this, &SMtoUShotExportWindow::BrowseDirectory)
                    ]
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 12)
                [
                    SNew(SHorizontalBox)
                    + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 8, 0)
                    [Label(LOCTEXT("Resolution", "输出分辨率"))]
                    + SHorizontalBox::Slot().AutoWidth()
                    [
                        SNew(SBox).WidthOverride(90)
                        [
                            SAssignNew(WidthInput, SEditableTextBox).Tag("MtoUShotWidth")
                            .Text(FText::FromString(FString::FromInt(Resolution.X))).SelectAllTextWhenFocused(true)
                            .OnTextChanged_Lambda([this](const FText&) { ClearChoice(); })
                            .ToolTipText(LOCTEXT("Width", "宽度（像素）"))
                        ]
                    ]
                    + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(8, 0)
                    [Label(LOCTEXT("Times", "×"))]
                    + SHorizontalBox::Slot().AutoWidth()
                    [
                        SNew(SBox).WidthOverride(90)
                        [
                            SAssignNew(HeightInput, SEditableTextBox).Tag("MtoUShotHeight")
                            .Text(FText::FromString(FString::FromInt(Resolution.Y))).SelectAllTextWhenFocused(true)
                            .OnTextChanged_Lambda([this](const FText&) { ClearChoice(); })
                            .ToolTipText(LOCTEXT("Height", "高度（像素）"))
                        ]
                    ]
                    + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(8, 0, 0, 0)
                    [Label(LOCTEXT("Pixels", "像素"))]
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 8)
                [
                    SNew(SCheckBox).Tag("MtoUShotIncludeScene")
                    .OnCheckStateChanged(this, &SMtoUShotExportWindow::IncludeSceneChanged)
                    [Label(LOCTEXT("IncludeScene", "同时导出场景"))]
                ]
                + SVerticalBox::Slot().FillHeight(1)
                [
                    SNew(SVerticalBox).Visibility_Lambda([this]()
                    {
                        return bIncludeScene ? EVisibility::Visible : EVisibility::Collapsed;
                    })
                    + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 6)
                    [
                        SNew(SHorizontalBox)
                        + SHorizontalBox::Slot().FillWidth(1)
                        [
                            SNew(SSearchBox).Tag("MtoUShotSceneSearch")
                            .HintText(LOCTEXT("Search", "搜索子关卡、文件夹或对象"))
                            .OnTextChanged(this, &SMtoUShotExportWindow::SearchChanged)
                        ]
                        + SHorizontalBox::Slot().AutoWidth().Padding(8, 0, 0, 0)
                        [
                            SNew(SButton).Tag("MtoUShotSelectAll").Text(LOCTEXT("SelectAll", "全选"))
                            .ToolTipText(LOCTEXT("SelectAllTooltip", "勾选当前列表显示的对象。"))
                            .OnClicked(this, &SMtoUShotExportWindow::SetVisibleChecks, true)
                        ]
                        + SHorizontalBox::Slot().AutoWidth().Padding(6, 0, 0, 0)
                        [
                            SNew(SButton).Tag("MtoUShotClearAll").Text(LOCTEXT("ClearAll", "全不选"))
                            .ToolTipText(LOCTEXT("ClearAllTooltip", "取消勾选当前列表显示的对象。"))
                            .OnClicked(this, &SMtoUShotExportWindow::SetVisibleChecks, false)
                        ]
                    ]
                    + SVerticalBox::Slot().FillHeight(1)
                    [
                        SAssignNew(SceneTree, STreeView<FSceneNodePtr>)
                        .TreeItemsSource(&SceneRoots).SelectionMode(ESelectionMode::None)
                        .OnGetChildren(this, &SMtoUShotExportWindow::GetSceneChildren)
                        .OnGenerateRow(this, &SMtoUShotExportWindow::GenerateRow)
                    ]
                    + SVerticalBox::Slot().AutoHeight().Padding(0, 4, 0, 0)
                    [
                        SNew(STextBlock).Text_Lambda([this]()
                        {
                            return SceneActors.IsEmpty() ? LOCTEXT("NoSceneActors", "已加载关卡中没有可导出的场景几何。")
                                : LOCTEXT("NoSearchResults", "没有找到匹配的场景对象。");
                        })
                        .Visibility_Lambda([this]() { return SceneRoots.IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed; })
                    ]
                    + SVerticalBox::Slot().AutoHeight().Padding(0, 6, 0, 8)
                    [
                        SNew(STextBlock).Tag("MtoUShotSceneTotals").Text_Lambda([this]()
                        {
                            return FText::Format(LOCTEXT("SceneTotals", "已选 {0} 个对象 · {1} 个三角面"),
                                FText::AsNumber(CheckedActors.Num()), FText::AsNumber(CheckedTriangles));
                        })
                    ]
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 10, 0, 10)
                [
                    SNew(STextBlock).Tag("MtoUShotResult").Text_Lambda([this]() { return Result; })
                    .WrapTextAt_Lambda([this]()
                    {
                        return FMath::Max(460.0f, static_cast<float>(GetCachedGeometry().GetLocalSize().X) - 32.0f);
                    })
                    .WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
                    .ToolTipText_Lambda([this]() { return Result; })
                    .ColorAndOpacity_Lambda([this]()
                    {
                        return bResultError ? FSlateColor(FLinearColor(1.0f, 0.62f, 0.39f)) : FSlateColor::UseForeground();
                    })
                ]
                + SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Right)
                [
                    SNew(SHorizontalBox)
                    + SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 8, 0)
                    [
                        SNew(SHorizontalBox)
                        .Visibility_Lambda([this]() { return Pending ? EVisibility::Visible : EVisibility::Collapsed; })
                        + SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 8, 0)
                        [
                            SNew(SButton).Tag("MtoUShotSaveAs").Text(LOCTEXT("SaveAs", "另存新包"))
                            .OnClicked(this, &SMtoUShotExportWindow::Publish, EPublish::SaveAs)
                        ]
                        + SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 8, 0)
                        [
                            SNew(SButton).Tag("MtoUShotReplace").Text(LOCTEXT("Replace", "替换并移除旧场景"))
                            .OnClicked(this, &SMtoUShotExportWindow::Publish, EPublish::Replace)
                        ]
                        + SHorizontalBox::Slot().AutoWidth()
                        [
                            SNew(SButton).Tag("MtoUShotCancel").Text(LOCTEXT("Cancel", "取消"))
                            .OnClicked_Lambda([this]() { ClearChoice(); return FReply::Handled(); })
                        ]
                    ]
                    + SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 8, 0)
                    [
                        SNew(SButton).Tag("MtoUShotPublish").Text(LOCTEXT("Export", "导出"))
                        .Visibility_Lambda([this]() { return Pending ? EVisibility::Collapsed : EVisibility::Visible; })
                        .IsEnabled_Lambda([this]() { return Sequencer.IsValid() && !bExporting; })
                        .OnClicked(this, &SMtoUShotExportWindow::Publish, EPublish::Start)
                    ]
                    + SHorizontalBox::Slot().AutoWidth()
                    [SNew(SButton).Text(LOCTEXT("Close", "关闭")).OnClicked(this, &SMtoUShotExportWindow::CloseWindow)]
                ]
            ]
        ];
    }

private:
    UWorld* EditorWorld() const
    {
        const TSharedPtr<ISequencer> Current = Sequencer.Pin();
        UObject* Context = Current.IsValid() ? Current->GetPlaybackContext() : nullptr;
        UWorld* World = Context ? Context->GetWorld() : nullptr;
        return World && World->WorldType == EWorldType::Editor ? World : nullptr;
    }

    void IncludeSceneChanged(ECheckBoxState State)
    {
        ClearChoice();
        bIncludeScene = State == ECheckBoxState::Checked;
        if (bIncludeScene && !bLoadedActors)
        {
            bLoadedActors = true;
            if (const UWorld* World = EditorWorld())
            {
                SceneActors = MtoUShotSceneExport::Gather(*World);
                PersistentLevelPath = World->PersistentLevel->GetOutermost()->GetName();
            }
            RebuildSceneTree();
        }
    }

    void SearchChanged(const FText& Text)
    {
        SceneFilter = Text.ToString().TrimStartAndEnd();
        RebuildSceneTree();
    }

    void RebuildSceneTree()
    {
        SceneTree->ClearExpandedItems();
        SceneRoots.Reset();
        TMap<FString, FSceneNodePtr> Levels;
        TMap<TPair<FString, FString>, FSceneNodePtr> Folders;
        for (int32 Index = 0; Index < SceneActors.Num(); ++Index)
        {
            const FMtoUShotSceneActor& Actor = SceneActors[Index];
            const FString LevelName = Actor.LevelPath == PersistentLevelPath
                ? FText::Format(LOCTEXT("PersistentLevel", "{0}（持久关卡）"),
                    FText::FromString(FPackageName::GetShortName(Actor.LevelPath))).ToString()
                : FPackageName::GetShortName(Actor.LevelPath);
            const FString FolderName = Actor.FolderPath.IsEmpty() ? LOCTEXT("NoFolder", "未分文件夹").ToString() : Actor.FolderPath;
            if (!SceneFilter.IsEmpty() && !Actor.Label.Contains(SceneFilter) && !FolderName.Contains(SceneFilter)
                && !LevelName.Contains(SceneFilter) && !Actor.LevelPath.Contains(SceneFilter))
            {
                continue;
            }

            FSceneNodePtr& Level = Levels.FindOrAdd(Actor.LevelPath);
            if (!Level)
            {
                Level = MakeShared<FSceneNode>(LevelName, Actor.LevelPath);
                SceneRoots.Add(Level);
            }
            FSceneNodePtr& Folder = Folders.FindOrAdd({Actor.LevelPath, Actor.FolderPath});
            if (!Folder)
            {
                Folder = MakeShared<FSceneNode>(FolderName);
                Level->Children.Add(Folder);
            }
            Folder->Children.Add(MakeShared<FSceneNode>(Actor.Label, FString(), Index));
        }
        RefreshChecks();
        SceneTree->RequestTreeRefresh();
        for (const FSceneNodePtr& Level : SceneRoots)
        {
            SceneTree->SetItemExpansion(Level, true);
            for (const FSceneNodePtr& Folder : Level->Children)
            {
                SceneTree->SetItemExpansion(Folder, true);
            }
        }
    }

    void GetSceneChildren(FSceneNodePtr Node, TArray<FSceneNodePtr>& Out) const
    {
        Out = Node->Children;
    }

    TSharedRef<ITableRow> GenerateRow(FSceneNodePtr Node, const TSharedRef<STableViewBase>& Owner)
    {
        return SNew(STableRow<FSceneNodePtr>, Owner)
            [
                SNew(SCheckBox).IsChecked_Lambda([Node]() { return Node->CheckState; })
                .OnCheckStateChanged_Lambda([this, Node](ECheckBoxState State)
                {
                    SetCheckState(Node, State == ECheckBoxState::Checked);
                    RefreshChecks();
                })
                .ToolTipText(FText::FromString(Node->Tooltip))
                [Label(FText::FromString(Node->Label))]
            ];
    }

    void SetCheckState(const FSceneNodePtr& Node, bool bChecked)
    {
        if (Node->ActorIndex != INDEX_NONE)
        {
            if (bChecked)
            {
                CheckedActors.Add(Node->ActorIndex);
            }
            else
            {
                CheckedActors.Remove(Node->ActorIndex);
            }
            return;
        }
        for (const FSceneNodePtr& Child : Node->Children)
        {
            SetCheckState(Child, bChecked);
        }
    }

    void RefreshNode(const FSceneNodePtr& Node) const
    {
        if (Node->ActorIndex != INDEX_NONE)
        {
            Node->CheckState = CheckedActors.Contains(Node->ActorIndex) ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
            return;
        }
        for (const FSceneNodePtr& Child : Node->Children)
        {
            RefreshNode(Child);
        }
        const ECheckBoxState First = Node->Children[0]->CheckState;
        Node->CheckState = Node->Children.ContainsByPredicate([First](const FSceneNodePtr& Child)
        {
            return Child->CheckState != First;
        }) ? ECheckBoxState::Undetermined : First;
    }

    void RefreshChecks()
    {
        CheckedTriangles = 0;
        for (const int32 Index : CheckedActors)
        {
            CheckedTriangles += SceneActors[Index].TriangleCount;
        }
        for (const FSceneNodePtr& Level : SceneRoots)
        {
            RefreshNode(Level);
        }
    }

    FReply SetVisibleChecks(bool bChecked)
    {
        for (const FSceneNodePtr& Level : SceneRoots)
        {
            SetCheckState(Level, bChecked);
        }
        RefreshChecks();
        return FReply::Handled();
    }

    FReply BrowseDirectory()
    {
        IDesktopPlatform* Desktop = FDesktopPlatformModule::Get();
        const void* WindowHandle = FSlateApplication::Get().FindBestParentWindowHandleForDialogs(AsShared());
        FString Chosen;
        if (Desktop && Desktop->OpenDirectoryDialog(WindowHandle, LOCTEXT("DirectoryDialog", "选择相机包保存根目录").ToString(),
            DirectoryInput->GetText().ToString(), Chosen))
        {
            FPaths::NormalizeDirectoryName(Chosen);
            DirectoryInput->SetText(FText::FromString(Chosen));
        }
        return FReply::Handled();
    }

    void ShowError(const FMtoUShotPackageError& Error)
    {
        const FMtoUDiagnosticRecord Record{0, Error.Code, Error.Detail, {}, EMtoUDiagnosticSeverity::Error, {}};
        Result = MtoUFormatDiagnostic(Record).FormatForDisplay();
        bResultError = true;
        MtoUReportEditorActionResult(false, Error.Code, Error.Detail);
    }

    enum class EPublish { Start, SaveAs, Replace };

    struct FChoice
    {
        FMtoUShotDestination Target;
        FString SourceDigest;
        FString NewRoot;
    };

    void ClearChoice()
    {
        if (Pending)
        {
            Pending.Reset();
            Result = LOCTEXT("Cancelled", "已取消导出，原包未改动。");
            bResultError = false;
        }
    }

    static bool IsFree(const FString& Path)
    {
        IPlatformFile& Files = FPlatformFileManager::Get().GetPlatformFile();
        return !Files.DirectoryExists(*Path) && !Files.FileExists(*Path)
            && Files.IsSymlink(*Path) != ESymlinkResult::Symlink;
    }

    FReply Publish(EPublish Action)
    {
        if (bExporting)
        {
            return FReply::Handled();
        }
        if ((Action != EPublish::Start) != Pending.IsSet())
        {
            return FReply::Handled();
        }
        TGuardValue<bool> Guard(bExporting, true);
        const TOptional<FChoice> Choice = MoveTemp(Pending);
        Pending.Reset();
        const TSharedPtr<ISequencer> Current = Sequencer.Pin();
        if (!Current || !SourceSequence.IsValid() || Current->GetRootMovieSceneSequence() != SourceSequence.Get())
        {
            ShowError({NoSequenceCode, {}});
            return FReply::Handled();
        }

        FString SaveRoot = DirectoryInput->GetText().ToString().TrimStartAndEnd();
        FText PathError;
        if (SaveRoot.IsEmpty() || FPaths::IsRelative(SaveRoot) || !FPaths::ValidatePath(SaveRoot, &PathError))
        {
            ShowError({PathCode, PathError.ToString()});
            return FReply::Handled();
        }
        FPaths::NormalizeDirectoryName(SaveRoot);

        FIntPoint Resolution = FIntPoint::ZeroValue;
        if (!ParseDimension(WidthInput->GetText(), Resolution.X) || !ParseDimension(HeightInput->GetText(), Resolution.Y))
        {
            ShowError({TEXT("SHOT_EXPORT_INVALID_RESOLUTION"), WidthInput->GetText().ToString() + TEXT(" x ") + HeightInput->GetText().ToString()});
            return FReply::Handled();
        }

        UWorld* World = EditorWorld();
        if (bIncludeScene && (!World || CheckedActors.IsEmpty()))
        {
            ShowError({TEXT("SHOT_EXPORT_SCENE_EMPTY"), {}});
            return FReply::Handled();
        }

        FMtoUShotPackageData Package;
        FMtoUShotPackageError Error;
        const FString SequencePath = SourceSequence->GetPathName();
        const FString Folder = FPaths::MakeValidFileName(SourceSequence->GetName(), TEXT('_'));
        FString Directory = SaveRoot / Folder;
        FMtoUShotDestination Target;
        if (Choice)
        {
            Target = Choice->Target;
        }
        else if (!FMtoUShotPackage::Inspect(Directory, SequencePath, Target, Error))
        {
            ShowError(Error);
            return FReply::Handled();
        }
        if (!FMtoUSequenceCameraSampler::SampleSequenceRange(*Current, Resolution, Package, Error))
        {
            ShowError(Error);
            return FReply::Handled();
        }

        TArray<FMtoUShotSceneActor> Selected;
        if (bIncludeScene)
        {
            // The window is modeless. Re-read the checked objects after sampling returns the world to its prior state.
            TMap<TWeakObjectPtr<AActor>, int64> Chosen;
            for (const int32 Index : CheckedActors)
            {
                const FMtoUShotSceneActor& Actor = SceneActors[Index];
                Chosen.Add(Actor.Actor, Actor.TriangleCount);
            }
            TArray<FMtoUShotSceneActor> CurrentActors = MtoUShotSceneExport::Gather(*World);
            TSet<int32> CurrentChecks;
            bool bChanged = false;
            for (int32 Index = 0; Index < CurrentActors.Num(); ++Index)
            {
                const FMtoUShotSceneActor& Actor = CurrentActors[Index];
                if (const int64* TriangleCount = Chosen.Find(Actor.Actor))
                {
                    CurrentChecks.Add(Index);
                    bChanged |= *TriangleCount != Actor.TriangleCount;
                }
            }
            if (bChanged || CurrentChecks.Num() != Chosen.Num())
            {
                SceneActors = MoveTemp(CurrentActors);
                CheckedActors = MoveTemp(CurrentChecks);
                PersistentLevelPath = World->PersistentLevel->GetOutermost()->GetName();
                RebuildSceneTree();
                ShowError({TEXT("SHOT_EXPORT_SCENE_CHANGED"), {}});
                return FReply::Handled();
            }
            for (const int32 Index : CurrentChecks)
            {
                Selected.Add(MoveTemp(CurrentActors[Index]));
            }
            Package.Scene.bIncluded = true;
            Package.Scene.ObjectCount = Selected.Num();
            Package.Scene.TriangleCount = CheckedTriangles;
        }

        if (!SourceSequence.IsValid() || Current->GetRootMovieSceneSequence() != SourceSequence.Get()
            || SourceSequence->GetPathName() != SequencePath || Package.Source.SequencePath != SequencePath)
        {
            ShowError({NoSequenceCode, {}});
            return FReply::Handled();
        }
        if (!bIncludeScene && !Target.SceneHash.IsEmpty())
        {
            const FString Digest = FMtoUShotPackage::ShotsDigest(Package);
            if (!Choice)
            {
                int32 Index = 1;
                FString NewRoot;
                do
                {
                    NewRoot = SaveRoot / FString::Printf(TEXT("Camera_%03d"), Index++);
                }
                while (!IsFree(NewRoot));
                Pending = FChoice{Target, Digest, NewRoot};
                Result = FText::Format(LOCTEXT("ConfirmSceneRemoval",
                    "仅导出相机会移除原包中的场景模型：{0}\n另存新包可保留原包，新位置：{1}"),
                    FText::FromString(Directory), FText::FromString(NewRoot / Folder));
                bResultError = true;
                return FReply::Handled();
            }
            if (Choice->SourceDigest != Digest || Target.SequencePath != SequencePath
                || Target.Directory != FPaths::ConvertRelativePathToFull(Directory))
            {
                ShowError({PathCode, TEXT("sequence or destination changed before export")});
                Result = LOCTEXT("Changed", "序列或保存位置已变化，未导出。请核对后重新导出。");
                return FReply::Handled();
            }
            if (Action == EPublish::SaveAs)
            {
                SaveRoot = Choice->NewRoot;
                Directory = SaveRoot / Folder;
                if (!IsFree(SaveRoot) || !FMtoUShotPackage::Inspect(Directory, SequencePath, Target, Error)
                    || !Target.SceneHash.IsEmpty() || !Target.ManifestHash.IsEmpty())
                {
                    ShowError({PathCode, TEXT("the new package directory is occupied")});
                    return FReply::Handled();
                }
            }
        }
        if (!FMtoUShotPackage::Write(Directory, Package, [&](const FString& ScenePath, FString& Detail)
        {
            return MtoUShotSceneExport::Write(*World, Selected, ScenePath, Detail);
        }, Error, &Target, Action == EPublish::Replace))
        {
            ShowError(Error);
            return FReply::Handled();
        }

        DirectoryInput->SetText(FText::FromString(SaveRoot));
        GConfig->SetString(PreferencesSection, DirectoryKey, *SaveRoot, GEditorPerProjectIni);
        GConfig->Flush(false, GEditorPerProjectIni);
        MtoUReportEditorActionResult(true, {}, {});
        Result = MtoUDiagnostics::ShotExportSummary(Package, Directory);
        bResultError = false;
        return FReply::Handled();
    }

    FReply CloseWindow()
    {
        if (const TSharedPtr<SWindow> Window = FSlateApplication::Get().FindWidgetWindow(AsShared()))
        {
            Window->RequestDestroyWindow();
        }
        return FReply::Handled();
    }

    TWeakPtr<ISequencer> Sequencer;
    TWeakObjectPtr<ULevelSequence> SourceSequence;
    TSharedPtr<SEditableTextBox> DirectoryInput;
    TSharedPtr<SEditableTextBox> WidthInput;
    TSharedPtr<SEditableTextBox> HeightInput;
    TSharedPtr<STreeView<FSceneNodePtr>> SceneTree;
    TArray<FMtoUShotSceneActor> SceneActors;
    TArray<FSceneNodePtr> SceneRoots;
    TSet<int32> CheckedActors;
    int64 CheckedTriangles = 0;
    FString PersistentLevelPath;
    FString SceneFilter;
    TOptional<FChoice> Pending;
    FText Result;
    bool bIncludeScene = false;
    bool bLoadedActors = false;
    bool bResultError = false;
    bool bExporting = false;
};
}

TSharedRef<SWidget> MtoUShotExportWindow::CreateContent(const TSharedPtr<ISequencer>& Sequencer)
{
    return SNew(SMtoUShotExportWindow).Sequencer(Sequencer);
}

TSharedRef<SWindow> MtoUShotExportWindow::Open(const TSharedPtr<ISequencer>& Sequencer)
{
    ULevelSequence* Source = Sequencer ? Cast<ULevelSequence>(Sequencer->GetRootMovieSceneSequence()) : nullptr;
    if (const TSharedPtr<SWindow> Existing = ActiveWindow.Pin())
    {
        if (ActiveWindowSequencer.Pin() == Sequencer && ActiveWindowSequence.Get() == Source)
        {
            Existing->BringToFront();
            return Existing.ToSharedRef();
        }
        Existing->RequestDestroyWindow();
    }

    const TSharedRef<SWindow> Window = SNew(SWindow)
        .Title(ExportTitle).ClientSize(FVector2D(680, 480)).MinWidth(520).MinHeight(355)
        .SupportsMaximize(false).SupportsMinimize(false)
        [CreateContent(Sequencer)];
    ActiveWindow = Window;
    ActiveWindowSequencer = Sequencer;
    ActiveWindowSequence = Source;
    Window->SetOnWindowClosed(FOnWindowClosed::CreateLambda([](const TSharedRef<SWindow>& Closed)
    {
        if (ActiveWindow.Pin() == Closed)
        {
            ActiveWindow.Reset();
            ActiveWindowSequencer.Reset();
            ActiveWindowSequence.Reset();
        }
    }));

    FSlateApplication& Slate = FSlateApplication::Get();
    const TSharedPtr<SWindow> Parent = Slate.FindBestParentWindowForDialogs(
        Sequencer ? TSharedPtr<SWidget>(Sequencer->GetSequencerWidget()) : TSharedPtr<SWidget>());
    if (Parent)
    {
        Slate.AddWindowAsNativeChild(Window, Parent.ToSharedRef());
    }
    else
    {
        Slate.AddWindow(Window);
    }
    return Window;
}

void MtoUShotExportWindow::OpenFromPanel()
{
    Open(FMtoUSequenceEditor::CurrentSequencer());
}

void MtoUShotExportWindow::Close()
{
    if (const TSharedPtr<SWindow> Window = ActiveWindow.Pin())
    {
        Window->RequestDestroyWindow();
    }
    ActiveWindow.Reset();
    ActiveWindowSequencer.Reset();
    ActiveWindowSequence.Reset();
}

void MtoUShotExportWindow::RegisterSequencerToolbar()
{
    UToolMenu* Menu = UToolMenus::Get()->ExtendMenu("Sequencer.MainToolBar");
    Menu->AddDynamicSection("MtoUShotExport", FNewToolMenuDelegate::CreateLambda([](UToolMenu* Toolbar)
    {
        const USequencerToolMenuContext* Context = Toolbar->FindContext<USequencerToolMenuContext>();
        const TSharedPtr<ISequencer> Sequencer = Context ? Context->WeakSequencer.Pin() : nullptr;
        if (!Sequencer || !Cast<ULevelSequence>(Sequencer->GetRootMovieSceneSequence()))
        {
            return;
        }
        FToolMenuSection& Section = Toolbar->FindOrAddSection("MtoUShotExport");
        Section.AddEntry(FToolMenuEntry::InitToolBarButton("MtoUExportShotPackage",
            FToolUIAction(FToolMenuExecuteAction::CreateLambda([](const FToolMenuContext& ActionContext)
            {
                if (const USequencerToolMenuContext* ActionSequencer = ActionContext.FindContext<USequencerToolMenuContext>())
                {
                    Open(ActionSequencer->WeakSequencer.Pin());
                }
            })),
            ExportTitle, LOCTEXT("ToolbarTooltip", "逐帧导出当前 Level Sequence 的镜头，可选附带场景。"),
            FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Toolbar.Export")));
    }));
}

#undef LOCTEXT_NAMESPACE
