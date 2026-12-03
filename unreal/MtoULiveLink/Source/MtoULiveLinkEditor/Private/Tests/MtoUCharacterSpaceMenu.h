// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#if WITH_DEV_AUTOMATION_TESTS
#include "MtoUGuiAcceptance.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/SWindow.h"

namespace MtoUGuiAcceptance
{
/** Drives the same Slate menu entry a user can select in the Binding Details. */
class FCharacterSpaceMenu
{
public:
    ~FCharacterSpaceMenu()
    {
        Close();
    }

    static FString ModeText(EMtoUCharacterSpace Mode)
    {
        return Mode == EMtoUCharacterSpace::LevelWorld ? TEXT("关卡坐标") : TEXT("以 Binding 为原点");
    }

    bool Select(AMtoULiveLinkActor& Actor, EMtoUCharacterSpace Mode)
    {
        Open(Actor);
        if (!Combo)
        {
            Combo = FindTextParent(View.ToSharedRef(), ModeText(Actor.GetDisplayedCharacterSpace()), TEXT("SComboButton"));
            if (!Combo || !Combo->IsEnabled())
            {
                return false;
            }
            StaticCastSharedPtr<SComboButton>(Combo)->SetIsOpen(true, false);
            return false;
        }
        const auto Popup = StaticCastSharedPtr<SComboButton>(Combo)->GetMenuWindow();
        const auto Entry = Popup ? FindTextParent(Popup.ToSharedRef(), ModeText(Mode), TEXT("SMenuEntryButton")) : nullptr;
        if (!Entry || !Entry->IsEnabled())
        {
            return false;
        }
        const FKeyEvent Enter(EKeys::Enter, FModifierKeysState(), 0u, false, 0u, 0u);
        const FGeometry& Geometry = Entry->GetCachedGeometry();
        Entry->OnKeyDown(Geometry, Enter);
        Entry->OnKeyUp(Geometry, Enter);
        Close();
        return Actor.GetCharacterSpace() == Mode;
    }

    bool FindReadOnlyFollower(AMtoULiveLinkActor& Actor, bool& bReadOnly)
    {
        Open(Actor);
        const FString Label = ModeText(Actor.GetDisplayedCharacterSpace()) + TEXT("（由主角色设置）");
        const auto Follower = FindTextParent(View.ToSharedRef(), Label, TEXT("SComboButton"));
        if (!Follower)
        {
            return false;
        }
        bReadOnly = !Follower->IsEnabled();
        Close();
        return true;
    }

private:
    void Open(AMtoULiveLinkActor& Actor)
    {
        if (Window.IsValid())
        {
            return;
        }
        FPropertyEditorModule& PropertyEditor =
            FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
        FDetailsViewArgs Args;
        Args.bHideSelectionTip = true;
        Args.bLockable = false;
        Args.bUpdatesFromSelection = false;
        View = PropertyEditor.CreateDetailView(Args);
        FMtoULiveLinkActorDetails::bExpandAllGroups = true;
        View->SetObject(&Actor);
        FMtoULiveLinkActorDetails::bExpandAllGroups = false;
        Window = SNew(SWindow)
            .Title(FText::FromString(TEXT("MtoU Character Space Acceptance")))
            .ClientSize(FVector2D(620, 1500))
            .FocusWhenFirstShown(false)
            [View.ToSharedRef()];
        FSlateApplication::Get().AddWindow(Window.ToSharedRef());
    }

    static TSharedPtr<SWidget> FindTextParent(const TSharedRef<SWidget>& Root, const FString& Label, FName Type)
    {
        TArray<TSharedRef<SWidget>> Pending{Root};
        while (!Pending.IsEmpty())
        {
            const auto Widget = Pending.Pop();
            if (Widget->GetType() == TEXT("STextBlock")
                && StaticCastSharedRef<STextBlock>(Widget)->GetText().ToString() == Label)
            {
                for (auto Parent = Widget->GetParentWidget(); Parent; Parent = Parent->GetParentWidget())
                {
                    if (Parent->GetType() == Type)
                    {
                        return Parent;
                    }
                }
            }
            FChildren* Children = Widget->GetChildren();
            for (int32 Index = 0; Children && Index < Children->Num(); ++Index)
            {
                Pending.Add(Children->GetChildAt(Index));
            }
        }
        return nullptr;
    }

    void Close()
    {
        if (Window)
        {
            Window->RequestDestroyWindow();
            Window.Reset();
        }
        View.Reset();
        Combo.Reset();
    }

    TSharedPtr<SWindow> Window;
    TSharedPtr<IDetailsView> View;
    TSharedPtr<SWidget> Combo;
};
}
#endif
