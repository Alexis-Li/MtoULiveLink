// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoULiveLinkActor.h"
#include "MtoULiveLinkFactories.h"
#include "MtoULiveLinkPreview.h"
#include "MtoULiveLinkActorDetails.h"
#include "MtoULinkageEditor.h"
#include "MtoUBackgroundUpdates.h"
#include "MtoUPanel.h"
#include "MtoUShotExportWindow.h"
#include "MtoUStructuralRootImport.h"

#include "Editor.h"
#include "IDetailCustomization.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "Subsystems/ImportSubsystem.h"
#include "Subsystems/PlacementSubsystem.h"
#include "ToolMenus.h"
#include "UObject/UObjectIterator.h"

#define LOCTEXT_NAMESPACE "MtoULiveLinkEditor"

class FMtoULiveLinkEditorModule final : public IModuleInterface
{
public:
    virtual void StartupModule() override
    {
        ActorFactory = Cast<UMtoULiveLinkActorFactory>(
            GEditor->FindActorFactoryByClass(UMtoULiveLinkActorFactory::StaticClass()));
        if (!ActorFactory.IsValid())
        {
            ActorFactory = NewObject<UMtoULiveLinkActorFactory>();
            GEditor->ActorFactories.Add(ActorFactory.Get());
            bRegisteredWithEditor = true;
        }

        UPlacementSubsystem* PlacementSubsystem =
            GEditor->GetEditorSubsystem<UPlacementSubsystem>();
        if (PlacementSubsystem && !PlacementSubsystem->GetAssetFactoryFromFactoryClass(
                UMtoULiveLinkActorFactory::StaticClass()))
        {
            PlacementSubsystem->RegisterAssetFactory(ActorFactory.Get());
            bRegisteredWithPlacementSubsystem = true;
        }

        FPropertyEditorModule& PropertyEditor =
            FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
        PropertyEditor.RegisterCustomClassLayout(
            AMtoULiveLinkActor::StaticClass()->GetFName(),
            FOnGetDetailCustomizationInstance::CreateStatic(
                &FMtoULiveLinkActorDetails::MakeInstance));
        TSharedRef<FPropertySection> MtoUSection = PropertyEditor.FindOrCreateSection(
            AMtoULiveLinkActor::StaticClass()->GetFName(), "MtoU",
            LOCTEXT("MtoUSection", "MtoU"), 1000);
        MtoUSection->AddCategory("MtoU Runtime");
        MtoUSection->AddCategory("MtoU Character");
        MtoUSection->AddCategory("MtoU Preview Controls");
        MtoUSection->AddCategory("MtoU Linkage");
        MtoUSection->AddCategory("MtoU Advanced");

        // The editor half of the v10 linkage boundary, once per editor session.
        FMtoULinkageEditor::InstallHooks();
        MtoUStructuralRootImport::InstallReader();
        FMtoUBackgroundUpdates::Get().Start();
        FMtoUPanel::Register();
        ToolbarCallback = UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(
            this, &FMtoULiveLinkEditorModule::RegisterToolbar));

        AssetReimportHandle = GEditor->GetEditorSubsystem<UImportSubsystem>()
            ->OnAssetReimport.AddRaw(this, &FMtoULiveLinkEditorModule::HandleAssetReimport);
    }

    virtual void ShutdownModule() override
    {
        MtoUStructuralRootImport::UninstallReader();
        MtoUShotExportWindow::Close();
        UToolMenus::UnRegisterStartupCallback(ToolbarCallback);
        UToolMenus::UnregisterOwner(this);
        FMtoUPanel::Unregister();
        FMtoUBackgroundUpdates::Get().Stop();
        if (GEditor)
        {
            if (ActorFactory.IsValid() && bRegisteredWithPlacementSubsystem)
            {
                if (UPlacementSubsystem* PlacementSubsystem =
                        GEditor->GetEditorSubsystem<UPlacementSubsystem>())
                {
                    PlacementSubsystem->UnregisterAssetFactory(ActorFactory.Get());
                }
            }
            if (ActorFactory.IsValid() && bRegisteredWithEditor)
            {
                GEditor->ActorFactories.Remove(ActorFactory.Get());
            }
            GEditor->GetEditorSubsystem<UImportSubsystem>()
                ->OnAssetReimport.Remove(AssetReimportHandle);
        }
        ActorFactory.Reset();
        bRegisteredWithEditor = false;
        bRegisteredWithPlacementSubsystem = false;
        if (FModuleManager::Get().IsModuleLoaded("PropertyEditor"))
        {
            FPropertyEditorModule& PropertyEditor =
                FModuleManager::GetModuleChecked<FPropertyEditorModule>("PropertyEditor");
            PropertyEditor.UnregisterCustomClassLayout(
                AMtoULiveLinkActor::StaticClass()->GetFName());
            PropertyEditor.RemoveSection(
                AMtoULiveLinkActor::StaticClass()->GetFName(), "MtoU");
        }
        // Detach the linkage hooks; an active takeover restores its writers first.
        FMtoULinkageEditor::UninstallHooks();
        for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
        {
            if (!It->HasAnyFlags(RF_ClassDefaultObject))
            {
                It->NotifyTransientPreviewReleased();
            }
        }
    }

private:
    void RegisterToolbar()
    {
        FToolMenuOwnerScoped Owner(this);
        MtoUShotExportWindow::RegisterSequencerToolbar();
    }

    void HandleAssetReimport(UObject* Asset)
    {
        for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
        {
            if (!It->HasAnyFlags(RF_ClassDefaultObject))
            {
                It->NotifySourceAssetChanged(Asset, TEXT("Reimport"));
            }
        }
    }

    FDelegateHandle AssetReimportHandle;
    FDelegateHandle ToolbarCallback;
    TWeakObjectPtr<UMtoULiveLinkActorFactory> ActorFactory;
    bool bRegisteredWithEditor = false;
    bool bRegisteredWithPlacementSubsystem = false;
};

IMPLEMENT_MODULE(FMtoULiveLinkEditorModule, MtoULiveLinkEditor)

#undef LOCTEXT_NAMESPACE
