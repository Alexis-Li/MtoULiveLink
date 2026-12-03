// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "Components/SkeletalMeshComponent.h"
#include "GameFramework/Actor.h"
#include "MtoUCachePlayback.h"
#include "MtoUCharacterSpace.h"

#include "MtoULiveLinkActor.generated.h"

class UMtoULiveLinkBinding;
class USkeletalMeshComponent;
class USkeletalMesh;
class UStaticMesh;
class FMtoUPreviewPreparation;
struct FMtoUCharacterComposition;

UENUM()
enum class EMtoUPreviewState : uint8
{
    /** There is no Binding or either required Preview input is absent. */
    None,
    /** Both Preview inputs are present, but the current revision is not refreshed. */
    Dirty,
    /** The current explicit Preview refresh is running and its stage is observable. */
    Building,
    /** The current revision has a complete Generated Preview without a quality warning. */
    Ready,
    /** The current revision has a complete usable Generated Preview with a quality warning. */
    Warning,
    /** An explicit Preview refresh failed for the current revision. */
    Error
};

UENUM()
enum class EMtoUPreviewBuildStage : uint8
{
    None,
    Preflight,
    GeometryConversion,
    WeightTransfer,
    SkeletalMeshBuild,
    Validation
};

UENUM()
enum class EMtoUModelDiagnosticLevel : uint8
{
    None,
    Full,
    Partial,
    BoneOnly,
    Error
};

UENUM()
enum class EMtoUDisplayTarget : uint8
{
    Hidden,
    Driver,
    GeneratedPreview,
    OriginalGarment
};

/**
 * What the link currently says about one Binding actor: the outcome of the
 * negotiation that last ran for it, or the end of its session. The detail
 * text that goes with it (the failure of an `Error`) is separate and
 * informational; nothing branches on it. Never serialized and never sent on
 * the wire. `Disconnected` does not say whether the actor ever streamed;
 * `EMtoULinkSessionState` does.
 */
UENUM()
enum class EMtoUConnectionState : uint8
{
    /** No session streams to this actor: it never connected or its session ended. */
    Disconnected,
    /** Inputs changed; the bounded automatic negotiation is in flight. */
    Reconnecting,
    /** A connection is negotiating this actor's Binding. */
    Validating,
    /** The actor streams as the primary character. */
    Connected,
    /** The actor streams as the second object of the set. */
    ConnectedAsSecondObject,
    /** Model preview streams, and only some Morph Targets match. */
    ConnectedPartialMorph,
    /** Model preview streams bones only; not valid for model acceptance. */
    ConnectedBoneOnly,
    /** Model preview was refused: no ready Generated Preview exists. */
    PreviewNotReady,
    /** Model preview was refused: no Morph Target is shared with Maya. */
    PreviewMorphMismatch,
    /** The actor was removed from the connected set while the connection went on. */
    RemovedFromSet,
    /** The negotiation failed; the detail text names why. */
    Error
};

/**
 * Local session lifecycle of one Binding actor, owned by the actor and the
 * source that streams to it. The connection state cannot express it: an actor
 * that never streamed and one whose session ended both report `Disconnected`.
 * Never serialized and never sent on the wire.
 */
UENUM()
enum class EMtoULinkSessionState : uint8
{
    /** No session has reached streaming on this actor yet. */
    Idle,
    /** A negotiated session is streaming to this actor. */
    Streaming,
    /** A session that was Streaming has ended. */
    Ended
};

/**
 * Display component of one enabled Additional Part. Each part evaluates the
 * one character Live Link subject itself, so the whole character poses from the
 * same session, while the Primary Driver stays the only source of garment
 * Preview data and accepted Preview Morphs.
 */
UCLASS(ClassGroup = MtoULiveLink)
class MTOULIVELINK_API UMtoUCharacterPartComponent : public USkeletalMeshComponent
{
    GENERATED_BODY()

public:
    /** Stable Binding identity of the Additional Part this component displays. */
    UPROPERTY(Transient, DuplicateTransient)
    FGuid PartId;

    /** Resolved Skeletal Mesh of that part, independent of the current display selection. */
    UPROPERTY(Transient, DuplicateTransient)
    TObjectPtr<USkeletalMesh> PartMesh;

    /** True when this component already displays exactly the given part identity. */
    bool MatchesPart(const FGuid& InPartId, const USkeletalMesh* InMesh) const
    {
        return PartId == InPartId && PartMesh.Get() == InMesh;
    }
};

/**
 * One coherent snapshot of the Binding actor's Preview readiness. It describes
 * only whether the current Preview revision has a complete Generated Preview
 * Skeletal Mesh; connection status, display selection, and Model diagnostics
 * remain separate concerns that consume readiness without modifying it.
 */
struct MTOULIVELINK_API FMtoUPreviewReadiness
{
    EMtoUPreviewState State = EMtoUPreviewState::None;
    EMtoUPreviewBuildStage Stage = EMtoUPreviewBuildStage::None;
    USkeletalMesh* GeneratedPreview = nullptr;
    FString Summary;
    FString Diagnostics;

    /** True only for a complete current-revision Generated Preview (Ready or Warning). */
    bool IsUsable() const
    {
        return GeneratedPreview != nullptr
            && (State == EMtoUPreviewState::Ready || State == EMtoUPreviewState::Warning);
    }
};

UCLASS()
class MTOULIVELINK_API AMtoULiveLinkActor : public AActor
{
    GENERATED_BODY()

public:
    AMtoULiveLinkActor();

    virtual void Tick(float DeltaSeconds) override;
    virtual bool ShouldTickIfViewportsOnly() const override;
    virtual void OnConstruction(const FTransform& Transform) override;
    virtual void PostRegisterAllComponents() override;
    virtual void PostLoad() override;
    virtual void PostLoadSubobjects(FObjectInstancingGraph* OuterInstanceGraph) override;
    virtual void PostDuplicate(bool bDuplicateForPIE) override;
#if WITH_EDITOR
    virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
    virtual void PostEditUndo() override;
    virtual void CollectSaveOverrides(FObjectCollectSaveOverridesContext SaveContext) override;
#endif
    virtual void Serialize(FArchive& Ar) override;
    virtual void Destroyed() override;
    virtual void BeginDestroy() override;

    void SetBinding(UMtoULiveLinkBinding* InBinding);
    /** The detail is the failure of an `Error`; the other states carry none. */
    void SetConnectionState(EMtoUConnectionState InState, const FString& InDetail = FString(),
        const FString& InErrorCode = FString());
    USkeletalMeshComponent* GetSkeletalMeshComponent() const { return SkeletalMeshComponent; }
    USceneComponent* GetCharacterDisplayRoot() const { return CharacterDisplayRoot; }
    UMtoULiveLinkBinding* GetBinding() const { return Binding; }
    EMtoUConnectionState GetConnectionState() const { return ConnectionState; }
    const FString& GetConnectionDetail() const { return ConnectionDetail; }
    const FString& GetConnectionErrorCode() const { return ConnectionErrorCode; }
    EMtoUCharacterSpace GetCharacterSpace() const { return CharacterSpace; }
    /** The current set's mode when this actor is paired as its second object. */
    EMtoUCharacterSpace GetDisplayedCharacterSpace() const;

    /** Whether this actor is idle, streaming, or past a session that ended. */
    EMtoULinkSessionState GetLinkSessionState() const { return LinkSessionState; }

    /** A negotiated session started streaming to this actor. */
    void NoteSessionStreaming();
    /**
     * A streaming session ended, whether the peer closed the socket or this
     * editor requested the end. An actor that never streamed stays Idle.
     */
    void NoteSessionEnded();

    /**
     * The Live Link subject every display of this actor evaluates: the
     * primary character's subject unless a session negotiated the actor as the
     * second object of its set.
     */
    FName GetLiveLinkSubject() const { return LiveLinkSubjectName; }

    /**
     * The displays evaluate their subject only while a session negotiated this
     * actor as one object of its set; any other placed actor shows no stream.
     */
    bool IsInLiveLinkSet() const { return bInLiveLinkSet; }

    /** Current negotiated session's transient cache; never serialized on the actor. */
    FMtoUCachePlaybackView GetCachePlaybackView() const;
    bool StartCachedPlayback();
    bool StopCachedPlayback();
    /** Holds the current pose; an arbitrary wait never fails playback. */
    bool PauseCachedPlayback();
    /** Continues from the held position and rebuilds the timing baseline. */
    bool ResumeCachedPlayback();
    /** Displays one sampled Maya source frame and holds it paused. */
    bool SeekCachedPlayback(int32 SourceFrame);
    /** Loops the cache or completes the current round, without re-upload. */
    bool SetCachedLoopEnabled(bool bEnabled);

    /**
     * Enabled Additional Part components in canonical part order. They are a
     * display concern of the same character; the Primary Driver remains
     * GetSkeletalMeshComponent().
     */
    const TArray<TObjectPtr<UMtoUCharacterPartComponent>>& GetCharacterPartComponents() const
    {
        return CharacterPartComponents;
    }

    /** The original Driver display that follows the generated garment in Model preview. */
    USkeletalMeshComponent* GetModelFollowerComponent() const { return DriverMeshComponent; }

    /** Part-level composition problems of the current Binding; empty when every enabled part is compatible. */
    const FString& GetCharacterPartDiagnostics() const { return CharacterPartDiagnostics; }

    /** Human-readable character composition for the Details panel. */
    const FString& GetCharacterPartSummary() const { return CharacterPartSummary; }

    /** The single coherent read of Preview readiness for the current revision. */
    FMtoUPreviewReadiness GetPreviewReadiness() const;

    EMtoUDisplayTarget GetDisplayTarget() const { return DisplayTarget; }
    const FString& GetModelDiagnostics() const { return ModelDiagnostics; }
    EMtoUModelDiagnosticLevel GetModelDiagnosticLevel() const { return ModelDiagnosticLevel; }

    /** Display selection is a separate concern that consumes readiness. */
    void ShowDriverMesh();
    void ShowGeneratedPreview(bool bBoneOnlyDiagnostic);
    /** Compare the two garments without changing the Model session or Preview readiness. */
    bool CanCompareGarments() const;
    bool ShowOriginalGarment();
    bool RestoreGeneratedGarment();

    /**
     * Connection-time Model diagnostics are separate evidence; they never
     * modify Preview readiness.
     */
    void SetModelDiagnostics(
        const FString& Diagnostics,
        EMtoUModelDiagnosticLevel Level);

    /** Semantic lifecycle notifications that route through the actor's readiness transitions. */
    void NotifyBindingInputsChanged();
    void NotifySourceAssetChanged(const UObject* Asset, const FString& Reason);
    void NotifyGeneratedPreviewDeleted();
    void NotifyTransientPreviewReleased();
    /**
     * The Binding's Additional Parts list changed. It is a character
     * composition change, not a Preview revision change, so a generated
     * garment Preview survives while the display components resynchronize.
     */
    void NotifyCharacterPartsChanged();
    /**
     * The Binding changed without naming a property, which is how a transaction
     * restore (undo or redo) reaches its actors. The actor compares the current
     * Binding inputs against what it has already applied, so a Primary Driver or
     * Preview Static Mesh restore invalidates the Preview revision while a parts
     * restore stays confined to the character composition.
     */
    void NotifyBindingStateChanged();

private:
    friend class FMtoULiveLinkSource;
    friend class FMtoUPreviewPreparation;
#if WITH_DEV_AUTOMATION_TESTS
    friend class FMtoUPreviewReadinessTestAccess;
#endif

    /** Readiness transitions owned exclusively by the Binding actor. */
    bool BeginPreviewBuild();
    void SetPreviewBuildStage(EMtoUPreviewBuildStage Stage);
    bool CompletePreviewBuild(USkeletalMesh* Mesh, bool bHasWarning,
        const FString& Diagnostics, const FString& Summary = FString(),
        const TArray<int32>& DriverGarmentMaterialSlots = {});
    bool FailPreviewBuild(EMtoUPreviewBuildStage Stage, const FString& Diagnostics);
    void InvalidateGeneratedPreview(const FString& Diagnostics);
    void EnterUnrefreshedReadiness(const FString& Message);
    void ReleaseGeneratedPreview();

    void RefreshBinding();
    void ReapplyDisplayTarget();
    void ApplyGarmentVisibility();
    void RefreshComparisonPose();
    void ApplyModelMorphCurves(
        const TArray<FName>& CurveNames, const TArray<float>& CurveValues);
    void RebindInputNotifications();
    void UnbindInputNotifications();
    void HandleDriverMeshChanged();
    void HandlePreviewMeshChanged();
    void HandlePreviewMeshBuilt(UStaticMesh* Mesh);
    void HideDisplay();

    /**
     * The actor's single composition boundary: resolve the Binding's character
     * composition, publish its diagnostics, and reconcile the display
     * components an enabled Part change requires. Only a change of the enabled
     * composition ends the streaming session; renaming a part or reordering
     * the list changes nothing observable.
     */
    void SyncCharacterComposition();
    bool CharacterPartsMatch(const FMtoUCharacterComposition& Composition) const;
    bool AppliedPartsMatch(const FMtoUCharacterComposition& Composition) const;
    void ApplyCharacterPartDisplay();
    void ReconcileCharacterPartComponents(const FMtoUCharacterComposition& Composition);
    void DestroyCharacterPartComponent(UMtoUCharacterPartComponent& Component);
    void ConfigureLiveLinkInstance(USkeletalMeshComponent& Component);
    /** Point every display at one object's subject and evaluate it; the source negotiates it. */
    void SetLiveLinkSubject(FName Subject);
    /** The actor left the set: its displays stop evaluating any subject. */
    void ReleaseLiveLinkSubject();
    /**
     * While the actor is in the set, every display evaluates its subject
     * again if something replaced its anim instance or stopped its Live Link
     * evaluation (a Sequencer restoring the state a muted track saved before
     * the takeover does both). Returns the displays it reconfigured.
     */
    int32 RestoreLiveLinkEvaluation();
    void ApplyLiveLinkSubject(USkeletalMeshComponent* Component) const;
    void InheritPrimaryDisplaySettings(USkeletalMeshComponent& Component);
    void HandleCharacterPartMeshChanged();
    void MigrateLegacyPlacement();
    void SetDisplayCharacterSpace(EMtoUCharacterSpace Mode);
    void NotifyCharacterSpaceChanged();

    UPROPERTY()
    TObjectPtr<USceneComponent> PlacementRoot;

    UPROPERTY()
    TObjectPtr<USceneComponent> CharacterDisplayRoot;

    UPROPERTY(EditInstanceOnly, Category = "MtoU_LiveLink")
    EMtoUCharacterSpace CharacterSpace = EMtoUCharacterSpace::LevelWorld;

    EMtoUCharacterSpace DisplayCharacterSpace = EMtoUCharacterSpace::BindingOrigin;
    bool bMigrateLegacyPlacement = false;

    UPROPERTY(VisibleAnywhere, Category = "MtoU_LiveLink")
    TObjectPtr<USkeletalMeshComponent> SkeletalMeshComponent;

    /** Original Driver display following the generated garment in Model preview. */
    UPROPERTY()
    TObjectPtr<USkeletalMeshComponent> DriverMeshComponent;

    UPROPERTY(VisibleAnywhere, Category = "MtoU_LiveLink")
    TObjectPtr<UMtoULiveLinkBinding> Binding;

    UPROPERTY(Transient, DuplicateTransient, VisibleAnywhere, Category = "MtoU_LiveLink")
    TObjectPtr<USkeletalMesh> GeneratedPreviewMesh;

    UPROPERTY(Transient, DuplicateTransient)
    TArray<int32> DriverGarmentMaterialSlots;

    UPROPERTY(Transient, DuplicateTransient)
    EMtoUPreviewState PreviewState = EMtoUPreviewState::None;

    UPROPERTY(Transient, DuplicateTransient)
    EMtoUPreviewBuildStage PreviewBuildStage = EMtoUPreviewBuildStage::None;

    UPROPERTY(Transient, DuplicateTransient)
    EMtoUDisplayTarget DisplayTarget = EMtoUDisplayTarget::Hidden;

    UPROPERTY(Transient, DuplicateTransient)
    FString PreviewDiagnostics;

    FString PreviewSummary;

    UPROPERTY(Transient, DuplicateTransient)
    FString ModelDiagnostics;

    UPROPERTY(Transient, DuplicateTransient)
    EMtoUModelDiagnosticLevel ModelDiagnosticLevel = EMtoUModelDiagnosticLevel::None;

    UPROPERTY(VisibleAnywhere, Transient, Category = "MtoU_LiveLink")
    EMtoUConnectionState ConnectionState = EMtoUConnectionState::Disconnected;

    UPROPERTY(VisibleAnywhere, Transient, Category = "MtoU_LiveLink")
    FString ConnectionDetail;

    FString ConnectionErrorCode;

    /**
     * Session bookkeeping kept off the wire and off the saved actor, so a
     * reloaded or PIE-duplicated actor starts Idle instead of inheriting the
     * previous session's ending.
     */
    UPROPERTY(Transient, DuplicateTransient)
    EMtoULinkSessionState LinkSessionState = EMtoULinkSessionState::Idle;

    /**
     * Display components of the enabled Additional Parts, in canonical part
     * order. They are transient runtime state rebuilt from the Binding, never
     * saved with the actor.
     */
    UPROPERTY(Transient)
    TArray<TObjectPtr<UMtoUCharacterPartComponent>> CharacterPartComponents;

    /** One enabled part of the composition this actor last applied. */
    struct FMtoUAppliedPart
    {
        FGuid PartId;
        TWeakObjectPtr<USkeletalMesh> Mesh;
    };

    /**
     * The enabled composition this actor last applied, in canonical part
     * order. It is deliberately not a property: an editor undo or redo
     * restores the actor's properties, its part components included, together
     * with the Binding, so only a record outside the transaction buffer still
     * tells the restored composition apart from the one a session negotiated.
     */
    TArray<FMtoUAppliedPart> AppliedParts;
    // Raw enabled inputs, kept outside transactions so Undo/Redo fences the
    // old stream before resolving new required skeletal dependencies.
    TArray<FMtoUAppliedPart> ObservedPartInputs;

    FString CharacterPartDiagnostics;
    FString CharacterPartSummary;

    /**
     * One observed Additional Part source: the mesh whose rebuild makes the
     * negotiated composition stale, and the handle that observes it.
     */
    struct FMtoUObservedPartMesh
    {
        TWeakObjectPtr<USkeletalMesh> Mesh;
        FDelegateHandle ChangedHandle;
    };

    TArray<FMtoUObservedPartMesh> ObservedPartMeshes;

    /** The subject the negotiated session publishes this actor's object as; never saved. */
    FName LiveLinkSubjectName = FName(TEXT("MtoU_Character"));
    /** A session negotiated this actor as an object of its set; never saved. */
    bool bInLiveLinkSet = false;

    TWeakObjectPtr<USkeletalMesh> ObservedDriverMesh;
    TWeakObjectPtr<UStaticMesh> ObservedPreviewMesh;
    /** Garment Slot Override this actor last applied; part of the Preview inputs. */
    TArray<FName> ObservedGarmentSlotOverride;
    FDelegateHandle DriverMeshChangedHandle;
    FDelegateHandle PreviewMeshChangedHandle;
    FDelegateHandle PreviewMeshBuiltHandle;
};
