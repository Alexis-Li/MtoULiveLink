// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#if WITH_DEV_AUTOMATION_TESTS
#include "MtoUGuiAcceptance.h"
#include "RenderDeferredCleanup.h"
#include "RenderingThread.h"
#include "Widgets/Input/SComboButton.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/SVirtualWindow.h"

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

    const FString& GetLastObservation() const { return LastObservation; }

    bool Select(AMtoULiveLinkActor& Actor, EMtoUCharacterSpace Mode)
    {
        return SelectEntry(Actor, ModeText(Actor.GetDisplayedCharacterSpace()), ModeText(Mode))
            && Actor.GetCharacterSpace() == Mode;
    }

    bool SelectEntry(AMtoULiveLinkActor& Actor, const FString& CurrentLabel, const FString& EntryLabel)
    {
        Draw(Actor);
        const FKeyEvent Enter(EKeys::Enter, FModifierKeysState(), 0u, false, 0u, 0u);
        if (!Combo)
        {
            const auto Control = FindTextParent(View.ToSharedRef(), CurrentLabel, TEXT("SComboButton"));
            if (!Control || !Control->IsEnabled())
            {
                LastObservation = TEXT("The editable label is not in the Details tree");
                return false;
            }
            Combo = StaticCastSharedPtr<SComboButton>(Control);
            const FReply Reply = Control->OnKeyDown(Control->GetCachedGeometry(), Enter);
            LastObservation = Reply.IsEventHandled() && Combo->IsOpen()
                ? TEXT("The menu opened") : TEXT("The menu button did not open");
            if (!Combo->IsOpen())
            {
                Combo.Reset();
            }
            return false;
        }
        const auto Entry = FindTextParent(Combo.ToSharedRef(), EntryLabel, TEXT("SMenuEntryButton"));
        if (!Entry || !Entry->IsEnabled())
        {
            LastObservation = Combo->IsOpen() ? TEXT("The requested option was not found in the open menu")
                : TEXT("The menu closed before its option was found");
            if (!Combo->IsOpen())
            {
                Combo.Reset();
            }
            return false;
        }
        const FGeometry Geometry = Entry->GetCachedGeometry();
        Entry->OnKeyDown(Geometry, Enter);
        Entry->OnKeyUp(Geometry, Enter);
        Close();
        LastObservation = TEXT("Activated the requested option in the Details menu");
        return true;
    }

    bool FindReadOnlyFollower(AMtoULiveLinkActor& Actor, bool& bReadOnly)
    {
        Draw(Actor);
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
    void Draw(AMtoULiveLinkActor& Actor)
    {
        const FVector2D Size(620, 1536);
        if (!Window)
        {
            Open(Actor, Size);
        }
        FWidgetRenderer* Renderer = new FWidgetRenderer(true, false);
        Renderer->DrawWindow(Target.Get(), Window->GetHittestGrid(), Window.ToSharedRef(), 1.0f, Size, 1.0f / 30.0f,
            /*bDeferRenderTargetUpdate=*/false);
        // Keep the window and target alive through the queued draw, then defer renderer cleanup.
        FlushRenderingCommands();
        BeginCleanup(Renderer);
    }

    void Open(AMtoULiveLinkActor& Actor, FVector2D Size)
    {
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
        Window = SNew(SVirtualWindow).Size(Size);
        Window->SetContent(View.ToSharedRef());
        FSlateApplication::Get().RegisterVirtualWindow(Window.ToSharedRef());
        Target.Reset(FWidgetRenderer::CreateTargetFor(Size, TF_Bilinear, true));
    }

    static TSharedPtr<SWidget> FindTextParent(const TSharedRef<SWidget>& Root, const FString& Label, FName Type)
    {
        using FVisit = TPair<TSharedRef<SWidget>, TSharedPtr<SWidget>>;
        TArray<FVisit> Pending{{Root, nullptr}};
        while (!Pending.IsEmpty())
        {
            const auto [Widget, Parent] = Pending.Pop();
            const TSharedPtr<SWidget> Candidate = Widget->GetType() == Type
                ? TSharedPtr<SWidget>(Widget) : Parent;
            if (Candidate && Widget->GetType() == TEXT("STextBlock")
                && StaticCastSharedRef<STextBlock>(Widget)->GetText().ToString() == Label)
            {
                return Candidate;
            }
            FChildren* Children = Widget->GetChildren();
            for (int32 Index = 0; Children && Index < Children->Num(); ++Index)
            {
                Pending.Add({Children->GetChildAt(Index), Candidate});
            }
        }
        return nullptr;
    }

    void Close()
    {
        if (Window)
        {
            if (Combo && Combo->IsOpen())
            {
                Combo->SetIsOpen(false, false);
            }
            FSlateApplication::Get().UnregisterVirtualWindow(Window.ToSharedRef());
            Window.Reset();
        }
        View.Reset();
        Combo.Reset();
        Target.Reset();
    }

    FString LastObservation;
    TSharedPtr<SVirtualWindow> Window;
    TSharedPtr<IDetailsView> View;
    TSharedPtr<SComboButton> Combo;
    TStrongObjectPtr<UTextureRenderTarget2D> Target;
};
}
#endif
