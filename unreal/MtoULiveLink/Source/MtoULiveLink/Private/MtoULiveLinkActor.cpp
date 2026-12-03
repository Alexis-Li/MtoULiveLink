// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoULiveLinkActor.h"

#include "MtoUCharacterComposition.h"
#include "MtoULiveLinkBinding.h"
#include "MtoULiveLinkSource.h"

#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "LiveLinkInstance.h"
#include "MtoUPreviewRemapAsset.h"
#include "Serialization/CustomVersion.h"
#include "UObject/UObjectThreadContext.h"
#if WITH_EDITOR
#include "UObject/ObjectSaveContext.h"
#endif

namespace
{
const FGuid CharacterPlacementVersion(0x9457E064, 0x61B44486, 0xAA6B44D2, 0xF15027DD);
const FCustomVersionRegistration RegisterCharacterPlacementVersion(
    CharacterPlacementVersion, 1, TEXT("MtoULiveLinkCharacterPlacement"));
}

AMtoULiveLinkActor::AMtoULiveLinkActor()
{
    PrimaryActorTick.bCanEverTick = true;
    PlacementRoot = CreateDefaultSubobject<USceneComponent>(TEXT("PlacementRoot"));
    SetRootComponent(PlacementRoot);
    CharacterDisplayRoot = CreateDefaultSubobject<USceneComponent>(TEXT("CharacterDisplayRoot"));
    CharacterDisplayRoot->SetupAttachment(PlacementRoot);

    SkeletalMeshComponent = CreateDefaultSubobject<USkeletalMeshComponent>(TEXT("SkeletalMeshComponent"));
    SkeletalMeshComponent->SetupAttachment(CharacterDisplayRoot);
    SkeletalMeshComponent->SetDisablePostProcessBlueprint(true);

    DriverMeshComponent = CreateDefaultSubobject<USkeletalMeshComponent>(TEXT("DriverMeshComponent"));
    DriverMeshComponent->SetupAttachment(SkeletalMeshComponent);
    DriverMeshComponent->SetDisablePostProcessBlueprint(true);
    DriverMeshComponent->SetCollisionEnabled(ECollisionEnabled::NoCollision);
    DriverMeshComponent->SetGenerateOverlapEvents(false);
}

void AMtoULiveLinkActor::Tick(float DeltaSeconds)
{
    Super::Tick(DeltaSeconds);
    if (DisplayTarget == EMtoUDisplayTarget::OriginalGarment)
    {
        RefreshComparisonPose();
    }
}

bool AMtoULiveLinkActor::ShouldTickIfViewportsOnly() const
{
    return DisplayTarget == EMtoUDisplayTarget::OriginalGarment;
}

FMtoUCachePlaybackView AMtoULiveLinkActor::GetCachePlaybackView() const
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin())
    {
        return Source->GetActorCachePlaybackView(*this);
    }
    return FMtoUCachePlaybackView();
}

bool AMtoULiveLinkActor::StartCachedPlayback()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin();
    return Source.IsValid() && Source->StartActorCachedPlayback(*this);
}

bool AMtoULiveLinkActor::StopCachedPlayback()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin();
    return Source.IsValid() && Source->StopActorCachedPlayback(*this);
}

bool AMtoULiveLinkActor::PauseCachedPlayback()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin();
    return Source.IsValid() && Source->PauseActorCachedPlayback(*this);
}

bool AMtoULiveLinkActor::ResumeCachedPlayback()
{
    const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin();
    return Source.IsValid() && Source->ResumeActorCachedPlayback(*this);
}

bool AMtoULiveLinkActor::SeekCachedPlayback(int32 SourceFrame)
{
    const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin();
    return Source.IsValid() && Source->SeekActorCachedPlayback(*this, SourceFrame);
}

bool AMtoULiveLinkActor::SetCachedLoopEnabled(bool bEnabled)
{
    const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin();
    return Source.IsValid() && Source->SetActorCachedLoop(*this, bEnabled);
}

void AMtoULiveLinkActor::OnConstruction(const FTransform& Transform)
{
    Super::OnConstruction(Transform);
    RefreshBinding();
}

void AMtoULiveLinkActor::PostRegisterAllComponents()
{
    Super::PostRegisterAllComponents();
    MigrateLegacyPlacement();
    SetDisplayCharacterSpace(DisplayCharacterSpace);
    RefreshBinding();
}

void AMtoULiveLinkActor::Serialize(FArchive& Ar)
{
    Super::Serialize(Ar);
    Ar.UsingCustomVersion(CharacterPlacementVersion);
}

void AMtoULiveLinkActor::PostLoad()
{
    Super::PostLoad();
    if (IsTemplate() && GetLinkerCustomVersion(CharacterPlacementVersion) < 1
        && (GetRootComponent() == SkeletalMeshComponent || GetRootComponent() == PlacementRoot))
    {
        // Blueprint defaults can load without going through PostLoadSubobjects.
        // Transfer the loaded fields without updating unregistered components.
        bMigrateLegacyPlacement = false;
        SetRootComponent(PlacementRoot);
        PlacementRoot->SetUsingAbsoluteLocation(SkeletalMeshComponent->IsUsingAbsoluteLocation());
        PlacementRoot->SetUsingAbsoluteRotation(SkeletalMeshComponent->IsUsingAbsoluteRotation());
        PlacementRoot->SetUsingAbsoluteScale(SkeletalMeshComponent->IsUsingAbsoluteScale());
        PlacementRoot->SetRelativeTransform_Direct(SkeletalMeshComponent->GetRelativeTransform());
        SkeletalMeshComponent->SetUsingAbsoluteLocation(false);
        SkeletalMeshComponent->SetUsingAbsoluteRotation(false);
        SkeletalMeshComponent->SetUsingAbsoluteScale(false);
        SkeletalMeshComponent->SetRelativeTransform_Direct(FTransform::Identity);
        SkeletalMeshComponent->SetupAttachment(CharacterDisplayRoot);
    }
    GeneratedPreviewMesh = nullptr;
    EnterUnrefreshedReadiness(TEXT("Level loaded. Run Refresh Preview."));
    // PostLoad may not initialize animation or register dynamic components:
    // assigning a mesh can execute its Post Process Blueprint immediately.
    // PostRegisterAllComponents restores the display once loading has finished.
    DisplayTarget = EMtoUDisplayTarget::Driver;
}

void AMtoULiveLinkActor::PostLoadSubobjects(FObjectInstancingGraph* OuterInstanceGraph)
{
    bMigrateLegacyPlacement = GetLinkerCustomVersion(CharacterPlacementVersion) < 1
        && (GetRootComponent() == SkeletalMeshComponent || GetRootComponent() == PlacementRoot);
    if (bMigrateLegacyPlacement)
    {
        // AActor's default root fixup cannot preserve the old socket and
        // would try to attach PlacementRoot to its own display child on a
        // directly placed actor. Keep the mesh's loaded placement until all
        // components are registered and we can transfer it with its socket.
        // A Blueprint instance may still reference its template's root until
        // the parent fixup creates the component owned by this actor.
        SetRootComponent(PlacementRoot && PlacementRoot->GetOwner() == this ? PlacementRoot.Get() : nullptr);
    }
    Super::PostLoadSubobjects(OuterInstanceGraph);
    if (bMigrateLegacyPlacement)
    {
        // Instancing a Blueprint can restore its serialized native root
        // reference during the parent fixup.
        SetRootComponent(PlacementRoot);
    }
}

void AMtoULiveLinkActor::MigrateLegacyPlacement()
{
    if (!bMigrateLegacyPlacement)
    {
        return;
    }
    bMigrateLegacyPlacement = false;
    // Keep the original mesh component and its attached children for any
    // saved socket attachments and Sequencer component binding.
    USceneComponent* Parent = SkeletalMeshComponent->GetAttachParent();
    if (Parent && Parent->GetOwner() == this)
    {
        Parent = nullptr;
    }
    const FName Socket = SkeletalMeshComponent->GetAttachSocketName();
    const FTransform Placement = SkeletalMeshComponent->GetRelativeTransform();
    PlacementRoot->SetAbsolute(SkeletalMeshComponent->IsUsingAbsoluteLocation(),
        SkeletalMeshComponent->IsUsingAbsoluteRotation(), SkeletalMeshComponent->IsUsingAbsoluteScale());
    SkeletalMeshComponent->DetachFromComponent(FDetachmentTransformRules::KeepRelativeTransform);
    SetRootComponent(PlacementRoot);
    if (Parent)
    {
        PlacementRoot->AttachToComponent(Parent, FAttachmentTransformRules::KeepRelativeTransform, Socket);
    }
    PlacementRoot->SetRelativeTransform(Placement);

    SkeletalMeshComponent->SetAbsolute(false, false, false);
    SkeletalMeshComponent->AttachToComponent(
        CharacterDisplayRoot, FAttachmentTransformRules::SnapToTargetIncludingScale);
}

void AMtoULiveLinkActor::SetDisplayCharacterSpace(EMtoUCharacterSpace Mode)
{
    DisplayCharacterSpace = Mode;
    const bool bUseWorld = Mode == EMtoUCharacterSpace::LevelWorld;
    CharacterDisplayRoot->SetAbsolute(bUseWorld, bUseWorld, bUseWorld);
    CharacterDisplayRoot->SetRelativeTransform(FTransform::Identity);
}

EMtoUCharacterSpace AMtoULiveLinkActor::GetDisplayedCharacterSpace() const
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin())
    {
        return Source->GetDisplayedCharacterSpace(*this);
    }
    return CharacterSpace;
}

void AMtoULiveLinkActor::NotifyCharacterSpaceChanged()
{
    if (const TSharedPtr<FMtoULiveLinkSource> Source = MtoUGetActiveLinkageSource().Pin())
    {
        Source->NotifyCharacterSpaceChanged(*this);
    }
}

#if WITH_EDITOR
void AMtoULiveLinkActor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
    if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(AMtoULiveLinkActor, CharacterSpace))
    {
        NotifyCharacterSpaceChanged();
    }
    Super::PostEditChangeProperty(PropertyChangedEvent);
}

void AMtoULiveLinkActor::PostEditUndo()
{
    NotifyCharacterSpaceChanged();
    Super::PostEditUndo();
    SetDisplayCharacterSpace(DisplayCharacterSpace);
}

void AMtoULiveLinkActor::CollectSaveOverrides(FObjectCollectSaveOverridesContext SaveContext)
{
    Super::CollectSaveOverrides(SaveContext);
    // The display node always has an identity relative transform. Save its
    // idle attachment so a level saved during preview opens at its placement.
    if (CharacterDisplayRoot && DisplayCharacterSpace == EMtoUCharacterSpace::LevelWorld)
    {
        FObjectSaveOverride Override;
        for (const FName Flag : {USceneComponent::GetAbsoluteLocationPropertyName(),
                USceneComponent::GetAbsoluteRotationPropertyName(), USceneComponent::GetAbsoluteScalePropertyName()})
        {
            if (FProperty* Property = FindFProperty<FProperty>(USceneComponent::StaticClass(), Flag))
            {
                Override.PropOverrides.Add({FFieldPath(Property), true});
            }
        }
        SaveContext.AddSaveOverride(CharacterDisplayRoot, MoveTemp(Override));
    }
}
#endif

void AMtoULiveLinkActor::PostDuplicate(bool bDuplicateForPIE)
{
    Super::PostDuplicate(bDuplicateForPIE);
    GeneratedPreviewMesh = nullptr;
    EnterUnrefreshedReadiness(TEXT("Actor duplicated or reloaded. Run Refresh Preview."));
    ShowDriverMesh();
    RefreshBinding();
}

void AMtoULiveLinkActor::Destroyed()
{
    MtoURequestStreamingSessionEnd(*this, EMtoUSessionEndReason::SubjectChanged);
    ReleaseGeneratedPreview();
    Super::Destroyed();
}

void AMtoULiveLinkActor::BeginDestroy()
{
    UnbindInputNotifications();
    ReleaseGeneratedPreview();
    Super::BeginDestroy();
}

void AMtoULiveLinkActor::SetBinding(UMtoULiveLinkBinding* InBinding)
{
    if (Binding == InBinding)
    {
        RefreshBinding();
        return;
    }

    MtoURequestStreamingSessionEnd(*this, EMtoUSessionEndReason::SubjectChanged);
    ReleaseGeneratedPreview();
    Binding = InBinding;
    EnterUnrefreshedReadiness(TEXT("Run Refresh Preview to prepare the current Binding inputs."));
    RebindInputNotifications();
    if (Binding)
    {
        ShowDriverMesh();
    }
    else
    {
        HideDisplay();
    }
    RefreshBinding();
}

void AMtoULiveLinkActor::SetConnectionState(
    EMtoUConnectionState InState, const FString& InDetail, const FString& InErrorCode)
{
    ConnectionState = InState;
    ConnectionDetail = InDetail;
    ConnectionErrorCode = InErrorCode;
}

void AMtoULiveLinkActor::NoteSessionStreaming()
{
    LinkSessionState = EMtoULinkSessionState::Streaming;
}

void AMtoULiveLinkActor::NoteSessionEnded()
{
    // A session that never reached streaming leaves the actor idle: it was
    // never connected, so it cannot be reported as interrupted.
    if (LinkSessionState == EMtoULinkSessionState::Streaming)
    {
        LinkSessionState = EMtoULinkSessionState::Ended;
    }
}

FMtoUPreviewReadiness AMtoULiveLinkActor::GetPreviewReadiness() const
{
    FMtoUPreviewReadiness Readiness;
    Readiness.State = PreviewState;
    Readiness.Stage = PreviewBuildStage;
    Readiness.GeneratedPreview = GeneratedPreviewMesh;
    Readiness.Summary = PreviewSummary;
    Readiness.Diagnostics = PreviewDiagnostics;
    return Readiness;
}

bool AMtoULiveLinkActor::BeginPreviewBuild()
{
    if (PreviewState == EMtoUPreviewState::Building)
    {
        ensureAlwaysMsgf(false, TEXT(
            "MtoU Preview readiness: ignored a refresh start while the current refresh is still Building."));
        return false;
    }

    // An explicit refresh ends any active session owning the Binding Actor
    // before replacing its display (Issue #39). The idempotent boundary is
    // also the synchronous publish gate: old queued frames and cached
    // commands fail closed from here, without waiting for the worker to
    // close the socket. A rejected reentrant start above never terminates.
    MtoURequestStreamingSessionEnd(*this, EMtoUSessionEndReason::Refresh);
    ReleaseGeneratedPreview();
    HideDisplay();
    PreviewState = EMtoUPreviewState::Building;
    PreviewBuildStage = EMtoUPreviewBuildStage::Preflight;
    PreviewDiagnostics = TEXT("Preparing Generated Preview.");
    PreviewSummary = PreviewDiagnostics;
    ModelDiagnostics.Reset();
    ModelDiagnosticLevel = EMtoUModelDiagnosticLevel::None;
    return true;
}

void AMtoULiveLinkActor::SetPreviewBuildStage(EMtoUPreviewBuildStage Stage)
{
    // The enum order matches the preparation pipeline, so stage observation is
    // monotonic and accepted only while the current refresh is Building.
    if (PreviewState != EMtoUPreviewState::Building
        || Stage < PreviewBuildStage)
    {
        ensureAlwaysMsgf(false, TEXT(
            "MtoU Preview readiness: ignored build stage %d observed outside monotonic progression (state %d, stage %d)."),
            static_cast<int32>(Stage), static_cast<int32>(PreviewState), static_cast<int32>(PreviewBuildStage));
        return;
    }
    PreviewBuildStage = Stage;
}

bool AMtoULiveLinkActor::CompletePreviewBuild(
    USkeletalMesh* Mesh, bool bHasWarning, const FString& Diagnostics,
    const FString& Summary, const TArray<int32>& InDriverGarmentMaterialSlots)
{
    if (PreviewState != EMtoUPreviewState::Building)
    {
        ensureAlwaysMsgf(false, TEXT(
            "MtoU Preview readiness: ignored a commit outside Building (state %d); the current readiness is unchanged."),
            static_cast<int32>(PreviewState));
        return false;
    }

    if (!Mesh
        || Mesh->GetOuter() != this
        || !Mesh->HasAnyFlags(RF_Transient)
        || Mesh->HasAnyFlags(RF_Public | RF_Standalone))
    {
        // A Generated Preview with invalid ownership or persistence flags is a
        // Validation-stage failure; it can never become ready.
        FailPreviewBuild(
            EMtoUPreviewBuildStage::Validation,
            TEXT("Preview preparation returned a mesh that is not actor-owned transient data."));
        return false;
    }

    GeneratedPreviewMesh = Mesh;
    DriverGarmentMaterialSlots = InDriverGarmentMaterialSlots;
    PreviewState = bHasWarning ? EMtoUPreviewState::Warning : EMtoUPreviewState::Ready;
    PreviewBuildStage = EMtoUPreviewBuildStage::Validation;
    PreviewDiagnostics = Diagnostics;
    PreviewSummary = Summary.IsEmpty() ? Diagnostics : Summary;
    ModelDiagnostics.Reset();
    ModelDiagnosticLevel = EMtoUModelDiagnosticLevel::None;
    return true;
}

bool AMtoULiveLinkActor::FailPreviewBuild(
    EMtoUPreviewBuildStage Stage, const FString& Diagnostics)
{
    if (PreviewState != EMtoUPreviewState::Building)
    {
        ensureAlwaysMsgf(false, TEXT(
            "MtoU Preview readiness: ignored a failure outside Building (state %d); the current readiness is unchanged."),
            static_cast<int32>(PreviewState));
        return false;
    }

    ReleaseGeneratedPreview();
    // A failed refresh keeps Error readiness with no usable Generated Preview,
    // but restores the bound Driver for inspection (Issue #35). Model preview
    // stays blocked because readiness is not usable; display and usability
    // are separate concerns. Without a bound Driver there is nothing to show.
    if (Binding && Binding->SkeletalMesh)
    {
        ShowDriverMesh();
    }
    else
    {
        HideDisplay();
    }
    PreviewState = EMtoUPreviewState::Error;
    PreviewBuildStage = Stage;
    PreviewDiagnostics = Diagnostics;
    PreviewSummary = Diagnostics;
    ModelDiagnostics.Reset();
    ModelDiagnosticLevel = EMtoUModelDiagnosticLevel::None;
    return true;
}

void AMtoULiveLinkActor::InvalidateGeneratedPreview(const FString& Diagnostics)
{
    ReleaseGeneratedPreview();
    EnterUnrefreshedReadiness(Diagnostics);
}

void AMtoULiveLinkActor::EnterUnrefreshedReadiness(const FString& Message)
{
    const bool bConfigured = Binding
        && Binding->SkeletalMesh
        && Binding->PreviewStaticMesh;
    PreviewState = bConfigured
        ? EMtoUPreviewState::Dirty
        : EMtoUPreviewState::None;
    PreviewBuildStage = EMtoUPreviewBuildStage::None;
    PreviewDiagnostics = bConfigured ? Message : FString();
    PreviewSummary = PreviewDiagnostics;
    ModelDiagnostics.Reset();
    ModelDiagnosticLevel = EMtoUModelDiagnosticLevel::None;
}

void AMtoULiveLinkActor::NotifyGeneratedPreviewDeleted()
{
    MtoURequestStreamingSessionEnd(*this);
    InvalidateGeneratedPreview(TEXT("Generated Preview deleted. Run Refresh Preview to rebuild it."));
    PreviewSummary.Reset();
    ShowDriverMesh();
}

void AMtoULiveLinkActor::NotifyTransientPreviewReleased()
{
    MtoURequestStreamingSessionEnd(*this);
    ReleaseGeneratedPreview();
    EnterUnrefreshedReadiness(TEXT("The transient Generated Preview was released. Run Refresh Preview."));
}

void AMtoULiveLinkActor::ReleaseGeneratedPreview()
{
    if (GeneratedPreviewMesh
        && SkeletalMeshComponent
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == GeneratedPreviewMesh)
    {
        SkeletalMeshComponent->SetSkeletalMeshAsset(nullptr);
    }
    GeneratedPreviewMesh = nullptr;
    DriverGarmentMaterialSlots.Reset();
    if (DisplayTarget == EMtoUDisplayTarget::GeneratedPreview
        || DisplayTarget == EMtoUDisplayTarget::OriginalGarment)
    {
        HideDisplay();
    }
}

void AMtoULiveLinkActor::ShowDriverMesh()
{
    DisplayTarget = EMtoUDisplayTarget::Driver;
    ReapplyDisplayTarget();
}

void AMtoULiveLinkActor::ShowGeneratedPreview(bool bBoneOnlyDiagnostic)
{
    if (!GeneratedPreviewMesh)
    {
        return;
    }
    DisplayTarget = EMtoUDisplayTarget::GeneratedPreview;
    ReapplyDisplayTarget();
    SkeletalMeshComponent->ClearMorphTargets();
    if (bBoneOnlyDiagnostic)
    {
        SetConnectionState(EMtoUConnectionState::ConnectedBoneOnly);
    }
}

bool AMtoULiveLinkActor::CanCompareGarments() const
{
    return GetPreviewReadiness().IsUsable()
        && (DisplayTarget == EMtoUDisplayTarget::GeneratedPreview
            || DisplayTarget == EMtoUDisplayTarget::OriginalGarment)
        && Binding && Binding->SkeletalMesh
        && SkeletalMeshComponent && DriverMeshComponent
        && SkeletalMeshComponent->GetSkeletalMeshAsset() == GeneratedPreviewMesh
        && DriverMeshComponent->GetSkeletalMeshAsset() == Binding->SkeletalMesh
        && !DriverGarmentMaterialSlots.IsEmpty();
}

bool AMtoULiveLinkActor::ShowOriginalGarment()
{
    if (!CanCompareGarments())
    {
        return false;
    }
    DisplayTarget = EMtoUDisplayTarget::OriginalGarment;
    ApplyGarmentVisibility();
    RefreshComparisonPose();
    return true;
}

bool AMtoULiveLinkActor::RestoreGeneratedGarment()
{
    if (!CanCompareGarments())
    {
        return false;
    }
    RefreshComparisonPose();
    DisplayTarget = EMtoUDisplayTarget::GeneratedPreview;
    ApplyGarmentVisibility();
    return true;
}

void AMtoULiveLinkActor::SetModelDiagnostics(
    const FString& Diagnostics,
    EMtoUModelDiagnosticLevel Level)
{
    // Connection-time Model evidence is a separate concern: it is recorded
    // here and never modifies Ready or Warning readiness.
    ModelDiagnostics = Diagnostics;
    ModelDiagnosticLevel = Level;
}

void AMtoULiveLinkActor::NotifyBindingInputsChanged()
{
    // Primary Driver and Preview inputs are the Preview revision, but they also
    // change which parts resolve, so the composition is republished here too.
    MtoURequestStreamingSessionEnd(*this);
    SyncCharacterComposition();
    RebindInputNotifications();
    InvalidateGeneratedPreview(TEXT("Binding inputs changed. Run Refresh Preview."));
    ReapplyDisplayTarget();
}

void AMtoULiveLinkActor::NotifyCharacterPartsChanged()
{
    // One composition boundary: it resolves the new parts, ends an outdated
    // session, and resynchronizes the components, their sources, and their
    // display.
    SyncCharacterComposition();
}

void AMtoULiveLinkActor::NotifyBindingStateChanged()
{
    // The actor's observed Primary Driver, Preview Static Mesh, and Garment
    // Slot Override are what it last applied; a different input means the
    // Preview revision changed.
    const bool bPreviewInputsChanged = !Binding
        || Binding->SkeletalMesh != ObservedDriverMesh.Get()
        || Binding->PreviewStaticMesh != ObservedPreviewMesh.Get()
        || Binding->DriverGarmentSlotOverride != ObservedGarmentSlotOverride;
    if (bPreviewInputsChanged)
    {
        NotifyBindingInputsChanged();
        return;
    }
    NotifyCharacterPartsChanged();
}

void AMtoULiveLinkActor::NotifySourceAssetChanged(const UObject* Asset, const FString& Reason)
{
    if (!Binding || !Asset
        || (Asset != Binding->SkeletalMesh && Asset != Binding->PreviewStaticMesh))
    {
        return;
    }
    // One terminal boundary for every relevant Preview revision change
    // (ADR-0002): the active session ends before the revision is dirtied,
    // and only an explicit Refresh plus a fresh connection can stream again.
    MtoURequestStreamingSessionEnd(*this);
    InvalidateGeneratedPreview(FString::Printf(
        TEXT("%s changed (%s). Run Refresh Preview."), *Asset->GetName(), *Reason));
    // A rebuilt Primary Driver can also change whether an Additional Part is
    // still compatible, so the composition diagnostics are re-resolved here.
    SyncCharacterComposition();
}

void AMtoULiveLinkActor::RefreshBinding()
{
    if (FUObjectThreadContext::Get().IsRoutingPostLoad) { return; }
    SyncCharacterComposition();
    RebindInputNotifications();
    ReapplyDisplayTarget();
}

void AMtoULiveLinkActor::ReapplyDisplayTarget()
{
    if (FUObjectThreadContext::Get().IsRoutingPostLoad) { return; }
    if (!SkeletalMeshComponent || !DriverMeshComponent)
    {
        return;
    }

    DriverMeshComponent->SetLeaderPoseComponent(nullptr);
    DriverMeshComponent->SetForcedLOD(0);
    DriverMeshComponent->ShowAllMaterialSections(0);
    DriverMeshComponent->SetSkeletalMeshAsset(nullptr);
    DriverMeshComponent->ClearMorphTargets();
    InheritPrimaryDisplaySettings(*DriverMeshComponent);

    switch (DisplayTarget)
    {
    case EMtoUDisplayTarget::Driver:
        SkeletalMeshComponent->SetSkeletalMeshAsset(Binding ? Binding->SkeletalMesh : nullptr);
        break;
    case EMtoUDisplayTarget::GeneratedPreview:
    case EMtoUDisplayTarget::OriginalGarment:
        SkeletalMeshComponent->SetSkeletalMeshAsset(GeneratedPreviewMesh);
        if (Binding && Binding->SkeletalMesh && !DriverGarmentMaterialSlots.IsEmpty())
        {
            DriverMeshComponent->SetSkeletalMeshAsset(Binding->SkeletalMesh);
            DriverMeshComponent->SetForcedLOD(1);
            DriverMeshComponent->SetLeaderPoseComponent(SkeletalMeshComponent);
        }
        break;
    case EMtoUDisplayTarget::Hidden:
    default:
        SkeletalMeshComponent->SetSkeletalMeshAsset(nullptr);
        break;
    }
    ConfigureLiveLinkInstance(*SkeletalMeshComponent);
    ApplyGarmentVisibility();
    ApplyCharacterPartDisplay();
}

void AMtoULiveLinkActor::ApplyGarmentVisibility()
{
    // Hide only the generated material sections, not its component: the
    // original Driver and enabled parts stay attached and visible.
    SkeletalMeshComponent->ShowAllMaterialSections(0);
    DriverMeshComponent->ShowAllMaterialSections(0);
    if (DisplayTarget == EMtoUDisplayTarget::OriginalGarment && GeneratedPreviewMesh)
    {
        for (int32 Slot = 0; Slot < GeneratedPreviewMesh->GetMaterials().Num(); ++Slot)
        {
            SkeletalMeshComponent->ShowMaterialSection(Slot, INDEX_NONE, false, 0);
        }
    }
    else if (DisplayTarget == EMtoUDisplayTarget::GeneratedPreview)
    {
        for (const int32 Slot : DriverGarmentMaterialSlots)
        {
            DriverMeshComponent->ShowMaterialSection(Slot, INDEX_NONE, false, 0);
        }
    }
}

void AMtoULiveLinkActor::RefreshComparisonPose()
{
    if (!SkeletalMeshComponent || !GeneratedPreviewMesh)
    {
        return;
    }
    // A mesh with every render section hidden can be skipped by the editor's
    // normal animation evaluation. Keep the pose driver current while the
    // original garment is shown; the Driver follower shares these bones.
    SkeletalMeshComponent->TickAnimation(0.0f, false);
    SkeletalMeshComponent->RefreshBoneTransforms();
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : CharacterPartComponents)
    {
        if (Part && Part->GetSkeletalMeshAsset())
        {
            Part->TickAnimation(0.0f, false);
            Part->RefreshBoneTransforms();
        }
    }
}

void AMtoULiveLinkActor::ConfigureLiveLinkInstance(USkeletalMeshComponent& Component)
{
    Component.SetDisablePostProcessBlueprint(true);
    Component.SetUpdateAnimationInEditor(true);
    Component.SetAnimationMode(EAnimationMode::AnimationBlueprint);
    Component.SetAnimInstanceClass(ULiveLinkInstance::StaticClass());
    ApplyLiveLinkSubject(&Component);
}

void AMtoULiveLinkActor::ApplyLiveLinkSubject(USkeletalMeshComponent* Component) const
{
    if (!Component)
    {
        return;
    }
    if (ULiveLinkInstance* Instance = Cast<ULiveLinkInstance>(Component->GetAnimInstance()))
    {
        // Every part evaluates this actor's one object subject, so the whole
        // composed character poses from the same session and the second object
        // of a set never reads the primary's values. An actor outside the
        // negotiated set evaluates nothing, so it never shows another
        // actor's object.
        Instance->SetRetargetAsset(UMtoUPreviewRemapAsset::StaticClass());
        Instance->SetSubject(FLiveLinkSubjectName(LiveLinkSubjectName));
        Instance->EnableLiveLinkEvaluation(bInLiveLinkSet);
    }
}

void AMtoULiveLinkActor::SetLiveLinkSubject(FName Subject)
{
    if (Subject.IsNone())
    {
        return;
    }
    LiveLinkSubjectName = Subject;
    bInLiveLinkSet = true;
    ApplyLiveLinkSubject(SkeletalMeshComponent);
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : CharacterPartComponents)
    {
        ApplyLiveLinkSubject(Part.Get());
    }
}

int32 AMtoULiveLinkActor::RestoreLiveLinkEvaluation()
{
    if (!bInLiveLinkSet)
    {
        return 0;
    }
    int32 Restored = 0;
    const auto Restore = [this, &Restored](USkeletalMeshComponent* Component)
    {
        if (!Component || !Component->GetSkeletalMeshAsset())
        {
            return;
        }
        ULiveLinkInstance* Instance = Cast<ULiveLinkInstance>(Component->GetAnimInstance());
        if (!Instance)
        {
            ConfigureLiveLinkInstance(*Component);
            ++Restored;
        }
        else if (!Instance->GetEnableLiveLinkEvaluation())
        {
            ApplyLiveLinkSubject(Component);
            ++Restored;
        }
    };
    Restore(SkeletalMeshComponent);
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : CharacterPartComponents)
    {
        Restore(Part.Get());
    }
    return Restored;
}

void AMtoULiveLinkActor::ReleaseLiveLinkSubject()
{
    bInLiveLinkSet = false;
    SetDisplayCharacterSpace(EMtoUCharacterSpace::BindingOrigin);
    ApplyLiveLinkSubject(SkeletalMeshComponent);
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Part : CharacterPartComponents)
    {
        ApplyLiveLinkSubject(Part.Get());
    }
}

void AMtoULiveLinkActor::InheritPrimaryDisplaySettings(USkeletalMeshComponent& Component)
{
    // A secondary display component shows the same character, so it follows
    // the primary's lighting and shadow settings instead of owning its own.
    Component.SetLightingChannels(
        SkeletalMeshComponent->LightingChannels.bChannel0,
        SkeletalMeshComponent->LightingChannels.bChannel1,
        SkeletalMeshComponent->LightingChannels.bChannel2);
    Component.SetCastInsetShadow(SkeletalMeshComponent->bCastInsetShadow);
}

void AMtoULiveLinkActor::SyncCharacterComposition()
{
    if (FUObjectThreadContext::Get().IsRoutingPostLoad) { return; }
    // Identify a real enabled-input change before the potentially expensive
    // skin-weight/dependency resolution. Labels and list order do not fence.
    TArray<FMtoUAppliedPart> Inputs;
    if (Binding)
    {
        for (const FMtoUCharacterPart& Part : Binding->AdditionalParts)
        {
            if (Part.bEnabled) { Inputs.Add({Part.PartId, Part.SkeletalMesh}); }
        }
    }
    Inputs.Sort([](const FMtoUAppliedPart& A, const FMtoUAppliedPart& B) { return A.PartId < B.PartId; });
    bool bInputChanged = Inputs.Num() != ObservedPartInputs.Num();
    for (int32 Index = 0; !bInputChanged && Index < Inputs.Num(); ++Index)
    {
        bInputChanged = Inputs[Index].PartId != ObservedPartInputs[Index].PartId
            || Inputs[Index].Mesh != ObservedPartInputs[Index].Mesh;
    }
    if (bInputChanged) { MtoURequestStreamingSessionEnd(*this); }
    ObservedPartInputs = MoveTemp(Inputs);
    const FMtoUCharacterComposition Composition = FMtoUCharacterComposition::Resolve(Binding);
    CharacterPartDiagnostics = Composition.Diagnostics;
    CharacterPartSummary = Composition.Summary;

    if (AppliedPartsMatch(Composition) && CharacterPartsMatch(Composition))
    {
        // Renaming a part or reordering the list changes neither a session nor
        // a display component; only the enabled composition is observable.
        return;
    }
    // Adding, removing, enabling, disabling, or replacing a part invalidates
    // the negotiated composition: the running session must end before its
    // frames and cached commands can reach the new component set. Removing the
    // Primary Driver removes the whole character, parts included. The applied
    // record decides even when an undo or redo already restored matching
    // components.
    if (!bInputChanged) { MtoURequestStreamingSessionEnd(*this); }
    AppliedParts.Reset(Composition.GetEnabledIdentity().Num());
    for (const FMtoUCharacterPartIdentity& Part : Composition.GetEnabledIdentity())
    {
        AppliedParts.Add({Part.PartId, Part.Mesh});
    }
    ReconcileCharacterPartComponents(Composition);
    // The component set changed, so its source observations and its display
    // follow here instead of in every caller.
    RebindInputNotifications();
    ApplyCharacterPartDisplay();
}

bool AMtoULiveLinkActor::CharacterPartsMatch(const FMtoUCharacterComposition& Composition) const
{
    const TArray<FMtoUCharacterPartIdentity>& Targets = Composition.GetEnabledIdentity();
    if (CharacterPartComponents.Num() != Targets.Num())
    {
        return false;
    }
    for (int32 Index = 0; Index < Targets.Num(); ++Index)
    {
        const UMtoUCharacterPartComponent* Component = CharacterPartComponents[Index];
        if (!Component || !Component->MatchesPart(Targets[Index].PartId, Targets[Index].Mesh))
        {
            return false;
        }
    }
    return true;
}

bool AMtoULiveLinkActor::AppliedPartsMatch(const FMtoUCharacterComposition& Composition) const
{
    const TArray<FMtoUCharacterPartIdentity>& Targets = Composition.GetEnabledIdentity();
    if (AppliedParts.Num() != Targets.Num())
    {
        return false;
    }
    for (int32 Index = 0; Index < Targets.Num(); ++Index)
    {
        if (AppliedParts[Index].PartId != Targets[Index].PartId
            || AppliedParts[Index].Mesh.Get() != Targets[Index].Mesh)
        {
            return false;
        }
    }
    return true;
}

void AMtoULiveLinkActor::ReconcileCharacterPartComponents(
    const FMtoUCharacterComposition& Composition)
{
    // Adopt every part component the actor still owns. A component the current
    // composition does not claim is a leftover, for example one the engine
    // duplicated together with the actor; it is destroyed instead of reused.
    TArray<UMtoUCharacterPartComponent*> Previous;
    GetComponents(Previous);
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Component : CharacterPartComponents)
    {
        if (Component && !Previous.Contains(Component))
        {
            Previous.Add(Component);
        }
    }

    const TArray<FMtoUCharacterPartIdentity>& Targets = Composition.GetEnabledIdentity();
    CharacterPartComponents.Reset(Targets.Num());
    for (const FMtoUCharacterPartIdentity& Target : Targets)
    {
        UMtoUCharacterPartComponent* Component = nullptr;
        for (int32 Index = Previous.Num() - 1; Index >= 0; --Index)
        {
            UMtoUCharacterPartComponent* Candidate = Previous[Index];
            if (Candidate && Candidate->MatchesPart(Target.PartId, Target.Mesh))
            {
                Component = Candidate;
                Previous.RemoveAt(Index, EAllowShrinking::No);
                break;
            }
        }
        if (!Component)
        {
            Component = NewObject<UMtoUCharacterPartComponent>(this);
            Component->PartId = Target.PartId;
            Component->PartMesh = Target.Mesh;
            Component->SetupAttachment(SkeletalMeshComponent);
            Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
            Component->SetGenerateOverlapEvents(false);
            Component->SetDisablePostProcessBlueprint(true);
            Component->RegisterComponent();
        }
        CharacterPartComponents.Add(Component);
    }

    for (UMtoUCharacterPartComponent* Stale : Previous)
    {
        if (Stale)
        {
            DestroyCharacterPartComponent(*Stale);
        }
    }
}

void AMtoULiveLinkActor::DestroyCharacterPartComponent(UMtoUCharacterPartComponent& Component)
{
    // Drop the display and the animation state before unregistering, so a
    // disabled or replaced part can never leave a visible or morph-carrying
    // component behind.
    Component.ClearMorphTargets();
    Component.SetSkeletalMeshAsset(nullptr);
    Component.SetAnimInstanceClass(nullptr);
    Component.PartMesh = nullptr;
    Component.DestroyComponent();
}

void AMtoULiveLinkActor::ApplyCharacterPartDisplay()
{
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Component : CharacterPartComponents)
    {
        if (!Component)
        {
            continue;
        }
        // Parts follow the character display selection: the Driver and the
        // Generated Preview both show the whole composed character, while the
        // hidden state leaves no visible attachment behind.
        InheritPrimaryDisplaySettings(*Component);
        // Disable Post Process evaluation before assigning the mesh. UE may
        // still initialize its instance; this runs only after PostLoad.
        Component->SetDisablePostProcessBlueprint(true);
        Component->SetSkeletalMeshAsset(
            DisplayTarget == EMtoUDisplayTarget::Hidden ? nullptr : Component->PartMesh);
        ConfigureLiveLinkInstance(*Component);
    }
}

void AMtoULiveLinkActor::ApplyModelMorphCurves(
    const TArray<FName>& CurveNames,
    const TArray<float>& CurveValues)
{
    USkeletalMesh* DriverMesh = DriverMeshComponent
        ? DriverMeshComponent->GetSkeletalMeshAsset()
        : nullptr;
    if ((DisplayTarget != EMtoUDisplayTarget::GeneratedPreview
            && DisplayTarget != EMtoUDisplayTarget::OriginalGarment) || !DriverMesh)
    {
        return;
    }
    const int32 CurveCount = FMath::Min(CurveNames.Num(), CurveValues.Num());
    for (int32 Index = 0; Index < CurveCount; ++Index)
    {
        if (DriverMesh->FindMorphTarget(CurveNames[Index]))
        {
            DriverMeshComponent->SetMorphTarget(CurveNames[Index], CurveValues[Index]);
        }
    }
}

void AMtoULiveLinkActor::HideDisplay()
{
    DisplayTarget = EMtoUDisplayTarget::Hidden;
    ReapplyDisplayTarget();
}

void AMtoULiveLinkActor::RebindInputNotifications()
{
    UnbindInputNotifications();
    if (!Binding)
    {
        return;
    }
    // The actor now observes, and has applied, these Preview inputs.
    ObservedGarmentSlotOverride = Binding->DriverGarmentSlotOverride;
    if (Binding->SkeletalMesh)
    {
        ObservedDriverMesh = Binding->SkeletalMesh;
        DriverMeshChangedHandle = Binding->SkeletalMesh->GetOnMeshChanged().AddUObject(
            this, &AMtoULiveLinkActor::HandleDriverMeshChanged);
    }
    if (Binding->PreviewStaticMesh)
    {
        ObservedPreviewMesh = Binding->PreviewStaticMesh;
        PreviewMeshChangedHandle = Binding->PreviewStaticMesh->GetOnMeshChanged().AddUObject(
            this, &AMtoULiveLinkActor::HandlePreviewMeshChanged);
        PreviewMeshBuiltHandle = Binding->PreviewStaticMesh->OnPostMeshBuild().AddUObject(
            this, &AMtoULiveLinkActor::HandlePreviewMeshBuilt);
    }
    for (const TObjectPtr<UMtoUCharacterPartComponent>& Component : CharacterPartComponents)
    {
        if (!Component || !Component->PartMesh)
        {
            continue;
        }
        FMtoUObservedPartMesh& Observed = ObservedPartMeshes.AddDefaulted_GetRef();
        Observed.Mesh = Component->PartMesh;
        Observed.ChangedHandle = Component->PartMesh->GetOnMeshChanged().AddUObject(
            this, &AMtoULiveLinkActor::HandleCharacterPartMeshChanged);
    }
}

void AMtoULiveLinkActor::UnbindInputNotifications()
{
    if (ObservedDriverMesh.IsValid())
    {
        ObservedDriverMesh->GetOnMeshChanged().Remove(DriverMeshChangedHandle);
    }
    if (ObservedPreviewMesh.IsValid())
    {
        ObservedPreviewMesh->GetOnMeshChanged().Remove(PreviewMeshChangedHandle);
        ObservedPreviewMesh->OnPostMeshBuild().Remove(PreviewMeshBuiltHandle);
    }
    for (const FMtoUObservedPartMesh& Observed : ObservedPartMeshes)
    {
        if (Observed.Mesh.IsValid())
        {
            Observed.Mesh->GetOnMeshChanged().Remove(Observed.ChangedHandle);
        }
    }
    ObservedPartMeshes.Reset();
    ObservedDriverMesh.Reset();
    ObservedPreviewMesh.Reset();
    ObservedGarmentSlotOverride.Reset();
    DriverMeshChangedHandle.Reset();
    PreviewMeshChangedHandle.Reset();
    PreviewMeshBuiltHandle.Reset();
}

void AMtoULiveLinkActor::HandleCharacterPartMeshChanged()
{
    // Refresh runs synchronously on the Game Thread, so the only source
    // rebuild events that can arrive while Building are produced by this
    // build's own read of the source meshes; they must not self-invalidate.
    if (PreviewState == EMtoUPreviewState::Building)
    {
        return;
    }
    // A rebuilt part can change its Skeleton, bones, Morph library, or
    // reference pose, so the negotiated composition is stale: end the session
    // and let the components and sources resynchronize. The garment Preview
    // revision depends on the Primary Driver and the imported Preview, never
    // on a part, so readiness survives.
    MtoURequestStreamingSessionEnd(*this);
    SyncCharacterComposition();
}

void AMtoULiveLinkActor::HandleDriverMeshChanged()
{
    // Refresh runs synchronously on the Game Thread, so the only source
    // rebuild events that can arrive while Building are produced by this
    // build's own read of the source meshes; they must not self-invalidate.
    if (PreviewState == EMtoUPreviewState::Building)
    {
        return;
    }
    NotifySourceAssetChanged(ObservedDriverMesh.Get(), TEXT("source rebuild"));
}

void AMtoULiveLinkActor::HandlePreviewMeshChanged()
{
    if (PreviewState == EMtoUPreviewState::Building)
    {
        return;
    }
    NotifySourceAssetChanged(ObservedPreviewMesh.Get(), TEXT("PostEdit change"));
}

void AMtoULiveLinkActor::HandlePreviewMeshBuilt(UStaticMesh* Mesh)
{
    if (PreviewState == EMtoUPreviewState::Building)
    {
        return;
    }
    NotifySourceAssetChanged(Mesh, TEXT("source rebuild"));
}
