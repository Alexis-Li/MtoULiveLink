// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUSequenceCameraSampler.h"

#include "Algo/Reverse.h"
#include "Algo/Sort.h"
#include "Bindings/MovieSceneSpawnableActorBinding.h"
#include "Camera/CameraComponent.h"
#include "Camera/CameraShakeSourceComponent.h"
#include "Camera/CameraTypes.h"
#include "CineCameraComponent.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "EntitySystem/BuiltInComponentTypes.h"
#include "EntitySystem/MovieSceneEntitySystemLinker.h"
#include "EntitySystem/MovieSceneEntitySystemTask.h"
#include "EntitySystem/MovieSceneInstanceRegistry.h"
#include "EntitySystem/MovieSceneSequenceInstance.h"
#include "EntitySystem/MovieSceneSpawnablesSystem.h"
#include "EntitySystem/TrackInstance/MovieSceneTrackInstanceSystem.h"
#include "Evaluation/CameraCutPlaybackCapability.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "Evaluation/MovieScenePlayback.h"
#include "Evaluation/MovieSceneSequenceHierarchy.h"
#include "Evaluation/PreAnimatedState/MovieScenePreAnimatedObjectGroupManager.h"
#include "Evaluation/PreAnimatedState/MovieScenePreAnimatedPropertyStorage.h"
#include "GameFramework/Actor.h"
#include "Interfaces/IPluginManager.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "LevelSequenceSpawnRegister.h"
#include "Misc/EngineVersion.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "MovieSceneBindingReferences.h"
#include "MovieSceneCommonHelpers.h"
#include "MovieSceneSpawnable.h"
#include "MovieSceneSpawnableAnnotation.h"
#include "MovieSceneTrack.h"
#include "MovieSceneTracksComponentTypes.h"
#include "MtoUShotEvaluationContext.h"
#include "PluginDescriptor.h"
#include "PreAnimatedState/MovieScenePreAnimatedComponentTransformStorage.h"
#include "SceneView.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Sections/MovieSceneCinematicShotSection.h"
#include "Sections/MovieSceneSubSection.h"
#include "Settings/LevelEditorViewportSettings.h"
#include "Systems/MovieSceneEventSystems.h"
#include "TrackInstances/MovieSceneCameraCutTrackInstance.h"
#include "Tracks/MovieSceneCameraShakeSourceShakeTrack.h"
#include "Tracks/MovieSceneCameraShakeTrack.h"
#include "UniversalObjectLocatorResolveParams.h"

UWorld* UMtoUShotEvaluationContext::GetWorld() const
{
    return PreviewWorld;
}

namespace
{
FString AxisConstraintName(uint8 Constraint)
{
    switch (static_cast<EAspectRatioAxisConstraint>(Constraint))
    {
    case EAspectRatioAxisConstraint::AspectRatio_MaintainYFOV:
        return TEXT("MaintainYFOV");
    case EAspectRatioAxisConstraint::AspectRatio_MajorAxisFOV:
        return TEXT("MaintainMajorAxisFOV");
    default:
        return TEXT("MaintainXFOV");
    }
}

FString FocusMethodName(ECameraFocusMethod Method)
{
    switch (Method)
    {
    case ECameraFocusMethod::Manual:
        return TEXT("Manual");
    case ECameraFocusMethod::Tracking:
        return TEXT("Tracking");
    case ECameraFocusMethod::Disable:
        return TEXT("Disable");
    default:
        return TEXT("DoNotOverride");
    }
}

}

/**
 * The pixel rectangle the film aperture occupies inside the output resolution.
 * A camera that constrains its aspect ratio renders its aperture inside the
 * gate and leaves the remaining pixels as bars, which is what the Maya
 * resolution gate has to reproduce.
 */
FIntRect FMtoUSequenceCameraSampler::ComputeApertureRect(const FIntRect& FullRect, const FMinimalViewInfo& ViewInfo)
{
    if (!ViewInfo.bConstrainAspectRatio || ViewInfo.AspectRatio <= 0.0f
        || FullRect.Width() <= 0 || FullRect.Height() <= 0)
    {
        return FullRect;
    }
    const double GateAspect = static_cast<double>(FullRect.Width()) / FullRect.Height();
    if (ViewInfo.AspectRatio >= GateAspect)
    {
        const int32 Height = FMath::Clamp(
            FMath::RoundToInt(FullRect.Width() / ViewInfo.AspectRatio), 1, FullRect.Height());
        const int32 Top = FullRect.Min.Y + (FullRect.Height() - Height) / 2;
        return FIntRect(FullRect.Min.X, Top, FullRect.Max.X, Top + Height);
    }
    const int32 Width = FMath::Clamp(
        FMath::RoundToInt(FullRect.Height() * ViewInfo.AspectRatio), 1, FullRect.Width());
    const int32 Left = FullRect.Min.X + (FullRect.Width() - Width) / 2;
    return FIntRect(Left, FullRect.Min.Y, Left + Width, FullRect.Max.Y);
}

/** Reads the evaluated state of one camera component as the renderer receives it. */
bool FMtoUSequenceCameraSampler::CaptureCamera(
    UCameraComponent& Camera,
    const FIntPoint& OutputResolution,
    FMtoUCameraSample& Out,
    FMinimalViewInfo& ViewInfo,
    FString& OutError)
{
    if (OutputResolution.X <= 0 || OutputResolution.Y <= 0)
    {
        OutError = TEXT("the resolved output resolution is not positive");
        return false;
    }

    Camera.GetCameraView(0.0f, ViewInfo);
    const UCineCameraComponent* Cine = Cast<UCineCameraComponent>(&Camera);

    Out = FMtoUCameraSample();
    Out.Name = Camera.GetName();
    Out.ComponentName = Camera.GetName();
    Out.Path = Camera.GetPathName();
    Out.bCineCamera = Cine != nullptr;
    if (const AActor* Owner = Camera.GetOwner())
    {
        Out.ActorName = Owner->GetActorNameOrLabel();
        Out.Name = Owner->GetActorNameOrLabel();
    }

    // The view transform is what renders, so it is what Maya has to reproduce.
    Out.LocationCm = ViewInfo.Location;
    Out.Rotation = ViewInfo.Rotation;
    Out.Right = ViewInfo.Rotation.RotateVector(FVector::RightVector);
    Out.Up = ViewInfo.Rotation.RotateVector(FVector::UpVector);
    Out.Forward = ViewInfo.Rotation.RotateVector(FVector::ForwardVector);
    Out.ComponentLocationCm = Camera.GetComponentLocation();
    Out.bViewTransformDiffers = !Out.ComponentLocationCm.Equals(Out.LocationCm, 0.1);
    Out.ProjectionMode = ViewInfo.ProjectionMode == ECameraProjectionMode::Orthographic
        ? FString(TEXT("orthographic"))
        : FString(TEXT("perspective"));

    Out.AspectAxisConstraint = AxisConstraintName(
        ViewInfo.AspectRatioAxisConstraint.Get(EAspectRatioAxisConstraint::AspectRatio_MaintainXFOV));
    Out.bConstrainAspectRatio = ViewInfo.bConstrainAspectRatio != 0;
    Out.RenderedAspectRatio = Out.bConstrainAspectRatio
        ? ViewInfo.AspectRatio
        : static_cast<double>(OutputResolution.X) / static_cast<double>(OutputResolution.Y);

    Out.NearClipCm = ViewInfo.GetFinalPerspectiveNearClipPlane();
    Out.NearClipSource = ViewInfo.PerspectiveNearClipPlane > 0.0f
        ? FString(TEXT("view_info"))
        : FString(TEXT("engine_default"));
    Out.OffCenterProjectionOffset = ViewInfo.OffCenterProjectionOffset;
    Out.Overscan = ViewInfo.GetOverscan();
    Out.OverscanResolutionFraction = ViewInfo.OverscanResolutionFraction;
    Out.PostProcessBlendWeight = Camera.PostProcessBlendWeight;

    if (Cine)
    {
        Out.FocalLengthMm = Cine->CurrentFocalLength;
        Out.FStop = Cine->CurrentAperture;
        Out.HorizontalFovDeg = Cine->GetHorizontalFieldOfView();
        Out.VerticalFovDeg = Cine->GetVerticalFieldOfView();

        Out.SensorWidthMm = Cine->Filmback.SensorWidth;
        Out.SensorHeightMm = Cine->Filmback.SensorHeight;
        Out.SensorAspectRatio = Cine->Filmback.SensorAspectRatio;
        Out.SensorHorizontalOffsetMm = Cine->Filmback.SensorHorizontalOffset;
        Out.SensorVerticalOffsetMm = Cine->Filmback.SensorVerticalOffset;

        Out.FocusMethod = FocusMethodName(Cine->FocusSettings.FocusMethod);
        Out.ManualFocusDistanceCm = Cine->FocusSettings.ManualFocusDistance;
        Out.bDepthOfField = Cine->FocusSettings.FocusMethod != ECameraFocusMethod::Disable;

        Out.SqueezeFactor = Cine->LensSettings.SqueezeFactor;
        Out.MinFocalMm = Cine->LensSettings.MinFocalLength;
        Out.MaxFocalMm = Cine->LensSettings.MaxFocalLength;
        Out.MinFStop = Cine->LensSettings.MinFStop;
        Out.MaxFStop = Cine->LensSettings.MaxFStop;
        Out.MinimumFocusDistanceCm = Cine->LensSettings.MinimumFocusDistance;

        Out.CropAspectRatio = Cine->CropSettings.AspectRatio;
        Out.bCropEnabled = Cine->CropSettings.AspectRatio > 0.0f;

        Out.CustomNearClipCm = Cine->CustomNearClippingPlane;
        Out.bOverrideCustomNearClip = Cine->bOverride_CustomNearClippingPlane;
    }
    else
    {
        Out.FocalLengthMm = 0.0;
        Out.HorizontalFovDeg = ViewInfo.FOV;
        Out.VerticalFovDeg = ViewInfo.FOV;
        Out.bDepthOfField = ViewInfo.PostProcessSettings.bOverride_DepthOfFieldFstop != 0;
    }

    const FPostProcessSettings& PostProcess = ViewInfo.PostProcessSettings;
    Out.FocusDistanceCm = PostProcess.bOverride_DepthOfFieldFocalDistance
        ? PostProcess.DepthOfFieldFocalDistance
        : (Cine ? Cine->CurrentFocusDistance : 0.0);
    // The camera's view information carries no far plane in this engine
    // generation, so the field is reported as unbounded and the receiving side
    // substitutes its documented default instead of guessing a number here.
    Out.bHasFarClip = false;
    Out.FarClipCm = 0.0;

    Out.bOverrideFocalDistance = PostProcess.bOverride_DepthOfFieldFocalDistance != 0;
    Out.DofFocalDistanceCm = PostProcess.DepthOfFieldFocalDistance;
    Out.bOverrideFStop = PostProcess.bOverride_DepthOfFieldFstop != 0;
    Out.DofFStop = PostProcess.DepthOfFieldFstop;
    Out.bOverrideSensorWidth = PostProcess.bOverride_DepthOfFieldSensorWidth != 0;
    Out.DofSensorWidthMm = PostProcess.DepthOfFieldSensorWidth;
    Out.bOverrideSqueezeFactor = PostProcess.bOverride_DepthOfFieldSqueezeFactor != 0;
    Out.DofSqueezeFactor = PostProcess.DepthOfFieldSqueezeFactor;
    Out.bOverrideMinFStop = PostProcess.bOverride_DepthOfFieldMinFstop != 0;
    Out.DofMinFStop = PostProcess.DepthOfFieldMinFstop;
    Out.bOverrideBladeCount = PostProcess.bOverride_DepthOfFieldBladeCount != 0;
    Out.DofBladeCount = PostProcess.DepthOfFieldBladeCount;
    Out.bOverrideDepthBlurRadius = PostProcess.bOverride_DepthOfFieldDepthBlurRadius != 0;
    Out.DofDepthBlurRadius = PostProcess.DepthOfFieldDepthBlurRadius;
    Out.bOverrideDepthBlurAmount = PostProcess.bOverride_DepthOfFieldDepthBlurAmount != 0;
    Out.DofDepthBlurAmount = PostProcess.DepthOfFieldDepthBlurAmount;
    return true;
}

namespace
{
using namespace UE::MovieScene;

bool Fail(FMtoUShotPackageError& Error, const TCHAR* Code, FString Detail)
{
    Error = {Code, MoveTemp(Detail)};
    return false;
}

struct FCameraAdditiveState
{
    FTransform Offset;
    float FovOffset = 0.0f;
    bool bUsesOffset = false;
    TArray<FPostProcessSettings> PostProcess;
    TArray<float> Weights;
};

/**
 * The engine may change particle component defaults on an actor template when
 * spawning it. Give it a transient copy, using the instance already in the
 * open editor when present so unsaved static camera edits are also included.
 */
class FShotSpawnRegister final : public FLevelSequenceSpawnRegister
{
public:
    explicit FShotSpawnRegister(ISequencer* InSequencer) : Sequencer(InSequencer) {}

    using FLevelSequenceSpawnRegister::SpawnObject;

    UObject* SpawnObject(const FGuid& BindingId, UMovieScene& Scene, FMovieSceneSequenceIDRef SequenceId,
        TSharedRef<const FSharedPlaybackState> PlaybackState, int32 BindingIndex) override
    {
        if (UObject* Existing = FindSpawnedObject(BindingId, SequenceId, BindingIndex).Get())
        {
            return Existing;
        }
        UMovieSceneSequence* Sequence = PlaybackState->GetSequence(SequenceId);
        FMovieSceneBindingReferences* Bindings = Sequence ? Sequence->GetBindingReferences() : nullptr;
        UMovieSceneCustomBinding* Custom = Bindings ? Bindings->GetCustomBinding(BindingId, BindingIndex) : nullptr;
        UMovieSceneSpawnableActorBinding* Binding = Custom
            ? ExactCast<UMovieSceneSpawnableActorBinding>(Custom->AsSpawnable(PlaybackState)) : nullptr;
        if (!Binding || !Binding->GetObjectTemplate() || Scene.FindSpawnable(BindingId))
        {
            return FMovieSceneSpawnRegister::SpawnObject(BindingId, Scene, SequenceId, PlaybackState, BindingIndex);
        }
        UMovieSceneSpawnableActorBinding* Copy = DuplicateObject(Binding, GetTransientPackage());
        Copy->SetObjectTemplate(CopyTemplate(*Binding->GetObjectTemplate(), BindingId, SequenceId, BindingIndex));
        UObject* Spawned = Copy->SpawnObject(BindingId, BindingIndex, Scene, SequenceId, PlaybackState);
        if (Spawned)
        {
            FMovieSceneSpawnableAnnotation::Add(Spawned, BindingId, SequenceId, Sequence);
            Register.Add(FMovieSceneSpawnRegisterKey(SequenceId, BindingId, BindingIndex),
                FSpawnedObject(BindingId, *Spawned, Binding->SpawnOwnership));
            if (FMovieSceneEvaluationState* State = PlaybackState->FindCapability<FMovieSceneEvaluationState>())
            {
                State->Invalidate(BindingId, SequenceId);
            }
        }
        return Spawned;
    }

private:
    void DestroySpawnedObject(UObject& Object, UMovieSceneSpawnableBindingBase* Binding) override
    {
        // An extension can return an existing object instead of creating one.
        // Never let the export session destroy anything in the source level.
        if (Object.GetWorld() == PreviewWorld)
        {
            FLevelSequenceSpawnRegister::DestroySpawnedObject(Object, Binding);
        }
    }

    UObject* SpawnObject(FMovieSceneSpawnable& Source, FMovieSceneSequenceIDRef SequenceId,
        TSharedRef<const FSharedPlaybackState> PlaybackState) override
    {
        FMovieSceneSpawnable Copy = Source;
        if (UObject* Template = Source.GetObjectTemplate())
        {
            Copy.SetObjectTemplate(CopyTemplate(*Template, Source.GetGuid(), SequenceId, 0));
        }
        return FLevelSequenceSpawnRegister::SpawnObject(Copy, SequenceId, PlaybackState);
    }

    UObject* CopyTemplate(UObject& AuthoredTemplate, const FGuid& BindingId,
        FMovieSceneSequenceIDRef SequenceId, int32 BindingIndex) const
    {
        UObject* Live = Sequencer
            ? Sequencer->GetSpawnRegister().FindSpawnedObject(BindingId, SequenceId, BindingIndex).Get() : nullptr;
        UObject* Template = Live ? Live : &AuthoredTemplate;
        const FName Name = MakeUniqueObjectName(GetTransientPackage(), Template->GetClass(), Template->GetFName());
        return DuplicateObject(Template, GetTransientPackage(), Name);
    }

    ISequencer* Sequencer;

public:
    UWorld* PreviewWorld = nullptr;
};

using FSourcePropertyKeys = TSet<TTuple<FObjectKey, FName>>;

class FScopedSourcePropertyMasks
{
public:
    ~FScopedSourcePropertyMasks()
    {
        for (const TUniqueFunction<void()>& ClearMask : ClearMasks)
        {
            ClearMask();
        }
    }

    template <typename StorageType>
    void Add(TSharedPtr<StorageType> Storage, const FSourcePropertyKeys& ActiveProperties)
    {
        if (!Storage)
        {
            return;
        }
        struct FMask final : StorageType::IRestoreMask
        {
            explicit FMask(const FSourcePropertyKeys& InProperties) : Properties(InProperties) {}
            bool CanRestore(const typename StorageType::KeyType& Key) const override { return Properties.Contains(Key); }
            const FSourcePropertyKeys& Properties;
        };
        auto Mask = MakeUnique<FMask>(ActiveProperties);
        Storage->SetRestoreMask(Mask.Get());
        ClearMasks.Emplace([Storage, Mask = MoveTemp(Mask)] { Storage->SetRestoreMask(nullptr); });
    }

private:
    TArray<TUniqueFunction<void()>, TInlineAllocator<16>> ClearMasks;
};

/**
 * Evaluate through Movie Scene's normal systems with a separate playback state.
 * Possessables resolve in the source level, while spawned objects and camera
 * preview go to a world with no editor viewport. The editor's own spawn register
 * can save changed spawnable templates when a shot ends, so it is never used here.
 */
class FShotEvaluationPlayer final : public IMovieScenePlayer, public FCameraCutPlaybackCapability
{
public:
    FShotEvaluationPlayer(ULevelSequence& Sequence, UObject& InSourceContext, ISequencer* InSequencer)
        : SourceContext(InSourceContext), SourceSequencer(InSequencer), SpawnRegister(InSequencer)
    {
        const UWorld::InitializationValues Init = UWorld::InitializationValues()
            .AllowAudioPlayback(false).CreatePhysicsScene(false).CreateNavigation(false)
            .CreateAISystem(false).RequiresHitProxies(false).SetTransactional(false);
        const FName WorldName = MakeUniqueObjectName(GetTransientPackage(), UWorld::StaticClass(), TEXT("MtoUShotPreview"));
        const EWorldType::Type SourceType = SourceContext.GetWorld()->WorldType;
        const EWorldType::Type PreviewType = SourceType == EWorldType::Editor ? EWorldType::Editor : EWorldType::EditorPreview;
        PreviewWorld = UWorld::CreateWorld(PreviewType, false, WorldName,
            GetTransientPackage(), true, ERHIFeatureLevel::Num, &Init);
        GEngine->CreateNewWorldContext(PreviewType).SetCurrentWorld(PreviewWorld);
        SpawnRegister.PreviewWorld = PreviewWorld;
        PlaybackContext.Reset(NewObject<UMtoUShotEvaluationContext>(
            SourceContext.GetWorld()->PersistentLevel, NAME_None, RF_Transient));
        PlaybackContext->PreviewWorld = PreviewWorld;
        Template.Initialize(Sequence, *this, nullptr);
        Template.EnableGlobalPreAnimatedStateCapture();
    }

    ~FShotEvaluationPlayer()
    {
        RestorePreAnimatedState();
        SpawnRegister.CleanUp(GetSharedPlaybackState());
        Template.TearDown();
        if (bResetSourceAnimation)
        {
            SourceSequencer->EnterSilentMode();
            SourceSequencer->ForceEvaluate();
            SourceSequencer->ExitSilentMode();
        }
        for (const auto& Pair : OriginalAdditiveStates)
        {
            if (UCameraComponent* Camera = Pair.Key.Get())
            {
                const FCameraAdditiveState& Saved = Pair.Value;
                Camera->ClearAdditiveOffset();
                if (Saved.bUsesOffset)
                {
                    Camera->AddAdditiveOffset(Saved.Offset, Saved.FovOffset);
                }
                Camera->ClearExtraPostProcessBlends();
                for (int32 Index = 0; Index < Saved.Weights.Num(); ++Index)
                {
                    Camera->AddExtraPostProcessBlend(Saved.PostProcess[Index], Saved.Weights[Index]);
                }
            }
        }
        PreviewWorld->DestroyWorld(false);
        GEngine->DestroyWorldContext(PreviewWorld);
    }

    void Evaluate(FFrameTime Tick, FFrameRate TickResolution)
    {
        if (!bEvaluated)
        {
            ResetSourceAnimation();
            bEvaluated = true;
        }
        ActiveCamera.Reset();
        FMovieSceneContext Context(
            FMovieSceneEvaluationRange(Tick, TickResolution), EMovieScenePlayerStatus::Scrubbing);
        Context.SetIsSilent(true);
        Template.EvaluateSynchronousBlocking(Context);
    }

    FMovieSceneRootEvaluationTemplateInstance& GetEvaluationTemplate() override { return Template; }
    EMovieScenePlayerStatus::Type GetPlaybackStatus() const override { return EMovieScenePlayerStatus::Scrubbing; }
    void SetPlaybackStatus(EMovieScenePlayerStatus::Type) override {}
    UObject* GetPlaybackContext() const override { return PlaybackContext.Get(); }
    FMovieSceneSpawnRegister& GetSpawnRegister() override { return SpawnRegister; }
    IMovieScenePlaybackClient* GetPlaybackClient() override
    {
        return SourceSequencer ? SourceSequencer->GetPlaybackClient() : nullptr;
    }
    bool ShouldUpdateCameraCut() override { return false; }

    UMovieSceneEntitySystemLinker* ConstructEntitySystemLinker() override
    {
        UMovieSceneEntitySystemLinker* Linker = UMovieSceneEntitySystemLinker::CreateLinker(
            PreviewWorld, EEntitySystemLinkerRole::Standalone);
        // Event tracks can run Blueprint callbacks in the source level.
        FSystemFilter& Filter = Linker->GetSystemFilter();
        Filter.DisallowSystem(UMovieScenePreSpawnEventSystem::StaticClass());
        Filter.DisallowSystem(UMovieScenePostSpawnEventSystem::StaticClass());
        Filter.DisallowSystem(UMovieScenePostEvalEventSystem::StaticClass());
        return Linker;
    }

    void InitializeRootInstance(TSharedRef<FSharedPlaybackState> PlaybackState) override
    {
        IMovieScenePlayer::InitializeRootInstance(PlaybackState);
        PlaybackState->AddCapabilityRaw<FCameraCutPlaybackCapability>(this);
    }

    void ResolveBoundObjects(
        UE::UniversalObjectLocator::FResolveParams& Params, const FGuid& BindingId,
        FMovieSceneSequenceID SequenceId, UMovieSceneSequence& Sequence,
        TArray<UObject*, TInlineAllocator<1>>& OutObjects) const override
    {
        // Keep parent binding contexts for component bindings, including those
        // attached to an actor that was spawned into the preview world.
        TGuardValue<UObject*> Context(Params.Context, Params.Context == PlaybackContext.Get()
            ? &SourceContext : Params.Context);
        IMovieScenePlayer::ResolveBoundObjects(Params, BindingId, SequenceId, Sequence, OutObjects);
        for (UObject* Object : OutObjects)
        {
            UCameraComponent* Camera = MovieSceneHelpers::CameraComponentFromRuntimeObject(Object);
            if (Camera && Camera->GetWorld() != PreviewWorld)
            {
                ResetCameraAdditiveState(*Camera);
            }
        }
    }

    void OnCameraCutUpdated(const FOnCameraCutUpdatedParams& Params) override
    {
        ActiveCamera = Params.ViewTargetCamera;
    }

    UCameraComponent* GetActiveCamera() const { return ActiveCamera.Get(); }

private:
    void ResetCameraAdditiveState(UCameraComponent& Camera) const
    {
        if (OriginalAdditiveStates.Contains(&Camera))
        {
            return;
        }
        // The engine shake system clears the additive camera state on restore.
        FCameraAdditiveState& Saved = OriginalAdditiveStates.Add(&Camera);
        Camera.GetAdditiveOffset(Saved.Offset, Saved.FovOffset);
        Saved.bUsesOffset = !Saved.Offset.Equals(FTransform::Identity) || Saved.FovOffset != 0.0f;
        Camera.GetExtraPostProcessBlends(Saved.PostProcess, Saved.Weights);
        Camera.ClearAdditiveOffset();
        Camera.ClearExtraPostProcessBlends();
    }

    void ResetSourceAnimation()
    {
        if (!SourceSequencer)
        {
            return;
        }
        UMovieSceneEntitySystemLinker* Linker = SourceSequencer->PreAnimatedState.GetLinker();
        const TSharedPtr<FPreAnimatedObjectGroupManager> Groups = Linker
            ? Linker->PreAnimatedState.FindGroupManager<FPreAnimatedObjectGroupManager>() : nullptr;
        if (!Groups)
        {
            return;
        }

        // Finished Keep State sections leave their cached baselines behind.
        // Only restore properties that the editor's current evaluation drives.
        TSet<UObject*> ActiveObjects;
        FSourcePropertyKeys ActiveProperties;
        const FBuiltInComponentTypes* Components = FBuiltInComponentTypes::Get();
        const FMovieSceneTracksComponentTypes* Tracks = FMovieSceneTracksComponentTypes::Get();
        FEntityTaskBuilder().Read(Components->BoundObject)
            .ReadOptional(Components->PropertyBinding)
            .ReadOptional(Tracks->AttachParent)
            .FilterNone({Components->Tags.NeedsUnlink, Components->Tags.Finished, Components->Tags.Ignored})
            .Iterate_PerEntity(&Linker->EntityManager, [&](UObject* Object,
                const FMovieScenePropertyBinding* Binding, const TWeakObjectPtr<USceneComponent>* AttachParent)
            {
                if (IsValid(Object) && Object->GetWorld() == SourceContext.GetWorld())
                {
                    ActiveObjects.Add(Object);
                    if (Binding)
                    {
                        ActiveProperties.Add(MakeTuple(FObjectKey(Object), Binding->PropertyPath));
                    }
                    if (USceneComponent* Component = MovieSceneHelpers::SceneComponentFromRuntimeObject(Object))
                    {
                        ActiveObjects.Add(Component);
                        if (AttachParent && AttachParent->IsValid())
                        {
                            ActiveProperties.Add(MakeTuple(FObjectKey(Component), FName(TEXT("Transform"))));
                        }
                    }
                }
            });

        FScopedSourcePropertyMasks PropertyMasks;
        // Resolve the native property storage IDs using the exporter's linker,
        // so only existing storages are touched in the open Sequencer.
        FPreAnimatedStateExtension& PreviewState = Template.GetEntitySystemLinker()->PreAnimatedState;
        const auto MaskProperty = [&](const auto& Property)
        {
            using FStorage = TPreAnimatedPropertyStorage<decltype(Property.PropertyTraits)>;
            const FPropertyDefinition& Definition = Components->PropertyRegistry.GetDefinition(Property.CompositeID);
            const auto StorageId = Definition.Handler->GetPreAnimatedStateStorage(Definition, &PreviewState)->GetStorageType();
            PropertyMasks.Add(Linker->PreAnimatedState.FindStorage(TPreAnimatedStorageID<FStorage>{StorageId}), ActiveProperties);
        };
        MaskProperty(Tracks->Bool);
        MaskProperty(Tracks->Byte);
        MaskProperty(Tracks->Enum);
        MaskProperty(Tracks->Integer);
        MaskProperty(Tracks->Float);
        MaskProperty(Tracks->Double);
        MaskProperty(Tracks->Color);
        MaskProperty(Tracks->FloatVector);
        MaskProperty(Tracks->DoubleVector);
        MaskProperty(Tracks->Transform);
        MaskProperty(Tracks->EulerTransform);
        MaskProperty(Tracks->Rotator);
        MaskProperty(Tracks->String);
        MaskProperty(Tracks->Text);
        MaskProperty(Tracks->Object);
        PropertyMasks.Add(Linker->PreAnimatedState.FindStorage(FPreAnimatedComponentTransformStorage::StorageID), ActiveProperties);

        const FMovieSceneAnimTypeID SpawnToken = UMovieSceneSpawnablesSystem::GetAnimTypeID();
        for (UObject* Object : ActiveObjects)
        {
            if (!Groups->FindGroupForKey(Object) || Object->IsA<UCameraShakeSourceComponent>())
            {
                continue;
            }
            if (UCameraComponent* Camera = Cast<UCameraComponent>(Object))
            {
                ResetCameraAdditiveState(*Camera);
            }
            // The per-object restore keeps the editor's cached values. Leave
            // the spawn token alone so the open Sequencer keeps its live actor.
            if (FMovieSceneSpawnableAnnotation::Find(Object))
            {
                SourceSequencer->PreAnimatedState.RestorePreAnimatedState(*Object,
                    [SpawnToken](FMovieSceneAnimTypeID Type) { return Type != SpawnToken; });
            }
            else
            {
                SourceSequencer->PreAnimatedState.RestorePreAnimatedState(*Object);
            }
            bResetSourceAnimation = true;
        }
    }

    UObject& SourceContext;
    ISequencer* SourceSequencer;
    UWorld* PreviewWorld = nullptr;
    TStrongObjectPtr<UMtoUShotEvaluationContext> PlaybackContext;
    FShotSpawnRegister SpawnRegister;
    FMovieSceneRootEvaluationTemplateInstance Template;
    TWeakObjectPtr<UCameraComponent> ActiveCamera;
    mutable TMap<TWeakObjectPtr<UCameraComponent>, FCameraAdditiveState> OriginalAdditiveStates;
    bool bEvaluated = false;
    bool bResetSourceAnimation = false;
};

struct FCutInput
{
    const UMovieSceneCameraCutSection* Section;
    const FSequenceInstance* Instance;
};

bool IsPreRoll(const FCutInput& Cut)
{
    const FMovieSceneContext& Context = Cut.Instance->GetContext();
    if (Context.IsPreRoll())
    {
        return true;
    }
    if (Cut.Section->GetPreRollFrames() <= 0 || !Cut.Section->HasStartFrame()
        || Context.GetDirection() == EPlayDirection::Backwards)
    {
        return false;
    }
    const FFrameNumber Start = Cut.Section->GetTrueRange().GetLowerBoundValue();
    return TRange<FFrameNumber>(Start - Cut.Section->GetPreRollFrames(), Start)
        .Contains(Context.GetTime().FloorToFrame());
}

bool IsInEase(const FCutInput& Cut, bool bEaseIn)
{
    const FMovieSceneContext& Context = Cut.Instance->GetContext();
    const bool bBackwards = Context.GetDirection() == EPlayDirection::Backwards;
    const bool bUseLocalEaseIn = bEaseIn != bBackwards;
    const TRange<FFrameNumber> Range = Cut.Section->GetTrueRange();
    if (bUseLocalEaseIn)
    {
        return Range.HasLowerBound() && Cut.Section->Easing.GetEaseInDuration() > 0
            && Context.GetTime() < Range.GetLowerBoundValue() + Cut.Section->Easing.GetEaseInDuration();
    }
    return Range.HasUpperBound() && Cut.Section->Easing.GetEaseOutDuration() > 0
        && Context.GetTime() > Range.GetUpperBoundValue() - Cut.Section->Easing.GetEaseOutDuration();
}

TOptional<FCutInput> FindEvaluatedCut(FShotEvaluationPlayer& Player, bool& bBlend)
{
    UCameraComponent* Camera = Player.GetActiveCamera();
    if (!Camera)
    {
        return {};
    }
    UMovieSceneEntitySystemLinker* Linker = Player.GetEvaluationTemplate().GetEntitySystemLinker();
    const UMovieSceneTrackInstanceInstantiator* Tracks = Linker->FindSystem<UMovieSceneTrackInstanceInstantiator>();
    if (!Tracks)
    {
        return {};
    }
    const FInstanceRegistry* Instances = Linker->GetInstanceRegistry();
    for (const FMovieSceneTrackInstanceEntry& Entry : Tracks->GetTrackInstances())
    {
        const UMovieSceneCameraCutTrackInstance* Track = Cast<UMovieSceneCameraCutTrackInstance>(Entry.TrackInstance);
        if (!Track)
        {
            continue;
        }
        TArray<FCutInput, TInlineAllocator<8>> Cuts;
        for (const FMovieSceneTrackInstanceInput& Input : Track->GetInputs())
        {
            Cuts.Add({CastChecked<UMovieSceneCameraCutSection>(Input.Section),
                &Instances->GetInstance(Input.InstanceHandle)});
        }
        // The native cut track orders inputs by bias and then time first active.
        // The preview world's clock stands still during sampling, so it breaks
        // no ties. Use the same input order and sort as the native track.
        Algo::Sort(Cuts, [](const FCutInput& A, const FCutInput& B)
        {
            return A.Instance->GetContext().GetHierarchicalBias()
                > B.Instance->GetContext().GetHierarchicalBias();
        });
        Cuts.RemoveAll(&IsPreRoll);
        if (Cuts.IsEmpty())
        {
            return {};
        }
        const FCutInput& Priority = Cuts[0];
        const bool bEaseIn = IsInEase(Priority, true);
        const bool bEaseOut = IsInEase(Priority, false);
        bBlend = bEaseIn || bEaseOut
            || Priority.Section->Easing.GetEaseInDuration() > 0
            || Priority.Section->Easing.GetEaseOutDuration() > 0;
        const FCutInput& Selected = Cuts.Num() > 1 && !bEaseIn && bEaseOut ? Cuts[1] : Priority;
        const TArrayView<TWeakObjectPtr<>> Objects = Selected.Section->GetCameraBindingID()
            .ResolveBoundObjects(Selected.Instance->GetSequenceID(), Selected.Instance->GetSharedPlaybackState());
        if (!Objects.IsEmpty() && MovieSceneHelpers::CameraComponentFromRuntimeObject(Objects[0].Get()) == Camera)
        {
            return Selected;
        }
    }
    return {};
}

FString GetShotName(const FCutInput& Cut, const FMovieSceneSequenceHierarchy* Hierarchy,
    const FString& CameraName, FString& OutShotId)
{
    TArray<FString> Path;
    FString DisplayName;
    FMovieSceneSequenceID InstanceId = Cut.Instance->GetSequenceID();
    while (InstanceId != MovieSceneSequenceID::Root)
    {
        const FMovieSceneSubSequenceData* SubData = Hierarchy ? Hierarchy->FindSubData(InstanceId) : nullptr;
        const FMovieSceneSequenceHierarchyNode* Node = Hierarchy ? Hierarchy->FindNode(InstanceId) : nullptr;
        if (!SubData || !Node)
        {
            return {};
        }
        Path.Add(SubData->SectionPath.ToString());
        const UMovieSceneSequence* Parent = Node->ParentID == MovieSceneSequenceID::Root
            ? Cut.Instance->GetSharedPlaybackState()->GetRootSequence() : Hierarchy->FindSubSequence(Node->ParentID);
        if (DisplayName.IsEmpty() && Parent)
        {
            const UMovieSceneCinematicShotSection* Shot = FindObject<UMovieSceneCinematicShotSection>(
                Parent->GetMovieScene(), *Path.Last());
            if (Shot)
            {
                DisplayName = Shot->GetShotDisplayName();
            }
        }
        InstanceId = Node->ParentID;
    }
    Algo::Reverse(Path);
    const FString InstancePath = Path.IsEmpty() ? FString(TEXT("root")) : FString::Join(Path, TEXT("/"));
    OutShotId = FString::Printf(TEXT("%s/%s:%s"), *InstancePath, *Cut.Section->GetName(),
        *Cut.Section->GetCameraBindingID().GetGuid().ToString());
    return DisplayName.IsEmpty() ? CameraName : DisplayName;
}

bool HasCameraCuts(const UMovieSceneSequence& Sequence)
{
    const UMovieSceneTrack* CutTrack = Sequence.GetMovieScene()->GetCameraCutTrack();
    return CutTrack && !CutTrack->GetAllSections().IsEmpty();
}

bool HasShakeTracks(const UMovieScene& Scene)
{
    const auto IsShakeTrack = [](const UMovieSceneTrack* Track)
    {
        return Track && (Track->IsA<UMovieSceneCameraShakeTrack>() || Track->IsA<UMovieSceneCameraShakeSourceShakeTrack>());
    };
    if (Scene.GetTracks().ContainsByPredicate(IsShakeTrack))
    {
        return true;
    }
    return Scene.GetBindings().ContainsByPredicate([&](const FMovieSceneBinding& Binding)
    {
        return Binding.GetTracks().ContainsByPredicate(IsShakeTrack);
    });
}

bool HasEvaluatedShakeTracks(FShotEvaluationPlayer& Player, TMap<const UMovieSceneSequence*, bool>& SequenceCache)
{
    const UMovieSceneEntitySystemLinker* Linker = Player.GetEvaluationTemplate().GetEntitySystemLinker();
    for (const FSequenceInstance& Instance : Linker->GetInstanceRegistry()->GetSparseInstances())
    {
        const FMovieSceneContext& Context = Instance.GetContext();
        if (Instance.HasFinished() || Context.IsPreRoll() || Context.IsPostRoll())
        {
            continue;
        }
        const UMovieSceneSequence* Sequence = Instance.GetSharedPlaybackState()->GetSequence(Instance.GetSequenceID());
        if (Sequence)
        {
            const bool* Cached = SequenceCache.Find(Sequence);
            const bool bHasShake = Cached ? *Cached : SequenceCache.Add(Sequence, HasShakeTracks(*Sequence->GetMovieScene()));
            if (bHasShake)
            {
                return true;
            }
        }
    }
    return false;
}

bool InitializeSource(ULevelSequence& Sequence, FShotEvaluationPlayer& Player,
    FMtoUShotPackageSource& Source, FMtoUShotPackageError& Error)
{
    bool bHasCuts = HasCameraCuts(Sequence);
    const FMovieSceneSequenceHierarchy* Hierarchy = Player.GetEvaluationTemplate().GetHierarchy();
    if (Hierarchy && !bHasCuts)
    {
        for (const auto& Pair : Hierarchy->AllSubSequenceData())
        {
            if (const UMovieSceneSequence* SubSequence = Pair.Value.GetSequence())
            {
                bHasCuts = HasCameraCuts(*SubSequence);
                if (bHasCuts)
                {
                    break;
                }
            }
        }
    }
    if (!bHasCuts)
    {
        return Fail(Error, TEXT("SHOT_EXPORT_NO_CAMERA_CUT"), Sequence.GetName());
    }

    const UMovieScene& Scene = *Sequence.GetMovieScene();
    Source.DisplayRate = Scene.GetDisplayRate();
    Source.TickResolution = Scene.GetTickResolution();
    const TRange<FFrameNumber> Range = Scene.GetPlaybackRange();
    if (!Range.HasLowerBound() || !Range.HasUpperBound()
        || Source.DisplayRate.Numerator <= 0 || Source.DisplayRate.Denominator <= 0
        || Source.TickResolution.Numerator <= 0 || Source.TickResolution.Denominator <= 0)
    {
        return Fail(Error, TEXT("SHOT_EXPORT_UNCOVERED_FRAMES"), Sequence.GetName());
    }
    const auto FirstDisplayFrameAtTick = [&Source](FFrameNumber Tick)
    {
        return FFrameRate::TransformTime(Tick, Source.TickResolution, Source.DisplayRate).CeilToFrame().Value;
    };
    Source.PlaybackRange.StartFrame = FirstDisplayFrameAtTick(DiscreteInclusiveLower(Range));
    const int32 ExclusiveEnd = FirstDisplayFrameAtTick(DiscreteExclusiveUpper(Range));
    if (Source.PlaybackRange.StartFrame >= ExclusiveEnd)
    {
        return Fail(Error, TEXT("SHOT_EXPORT_UNCOVERED_FRAMES"), Sequence.GetName());
    }
    Source.PlaybackRange.EndFrame = ExclusiveEnd - 1;
    Source.SequenceName = Sequence.GetName();
    Source.SequencePath = Sequence.GetPathName();
    Source.ExportedAt = FDateTime::UtcNow().ToIso8601();
    Source.UEHostVersion = FEngineVersion::Current().ToString(EVersionComponent::Patch);
    if (const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("MtoULiveLink")))
    {
        Source.PluginVersion = Plugin->GetDescriptor().VersionName;
    }
    return true;
}

FFrameTime ToSequenceTick(int32 DisplayFrame, const FMtoUShotPackageSource& Source)
{
    return FFrameRate::TransformTime(FFrameNumber(DisplayFrame), Source.DisplayRate, Source.TickResolution);
}

bool IsPositiveFinite(double Value)
{
    return FMath::IsFinite(Value) && Value > 0.0;
}

FMtoUShotCamera ToShotCamera(const FMtoUCameraSample& Sample, const FMinimalViewInfo& View,
    EAspectRatioAxisConstraint Axis)
{
    FMtoUShotCamera Camera;
    Camera.LocationCm = Sample.LocationCm;
    Camera.Right = Sample.Right;
    Camera.Up = Sample.Up;
    Camera.Forward = Sample.Forward;
    Camera.RenderedAspectRatio = Sample.RenderedAspectRatio;
    Camera.bConstrainAspectRatio = Sample.bConstrainAspectRatio;
    Camera.AspectAxisConstraint = AxisConstraintName(Axis);
    Camera.NearClipCm = Sample.NearClipCm;
    if (Sample.bCineCamera)
    {
        Camera.FocalLengthMm = Sample.FocalLengthMm;
        Camera.SensorWidthMm = Sample.SensorWidthMm;
        Camera.SensorHeightMm = Sample.SensorHeightMm;
        Camera.SensorHorizontalOffsetMm = Sample.SensorHorizontalOffsetMm;
        Camera.SensorVerticalOffsetMm = Sample.SensorVerticalOffsetMm;
        Camera.SqueezeFactor = Sample.SqueezeFactor;
        Camera.FStop = Sample.FStop;
        Camera.FocusMethod = Sample.FocusMethod;
        Camera.FocusDistanceCm = Sample.FocusDistanceCm;
        Camera.bDepthOfField = Sample.bDepthOfField;
        if (Sample.bCropEnabled)
        {
            const double DesqueezedWidth = Camera.SensorWidthMm * Camera.SqueezeFactor;
            if (Sample.CropAspectRatio * Camera.SensorHeightMm < DesqueezedWidth)
            {
                Camera.SensorWidthMm = Camera.SensorHeightMm * Sample.CropAspectRatio / Camera.SqueezeFactor;
            }
            else
            {
                Camera.SensorHeightMm = DesqueezedWidth / Sample.CropAspectRatio;
            }
        }
    }
    else
    {
        constexpr double StandardSensorWidth = 36.0;
        Camera.SensorWidthMm = StandardSensorWidth;
        Camera.SensorHeightMm = StandardSensorWidth / View.AspectRatio;
        Camera.FocalLengthMm = (StandardSensorWidth / 2.0)
            / FMath::Tan(FMath::DegreesToRadians(View.FOV / 2.0));
        Camera.FStop = 2.8;
        Camera.FocusMethod = TEXT("Disable");
    }
    if (Sample.bHasFarClip)
    {
        Camera.FarClipCm = Sample.FarClipCm;
    }
    Camera.SensorAspectRatio = Camera.SensorWidthMm / Camera.SensorHeightMm;
    return Camera;
}

bool BuildShotFrame(UCameraComponent& Camera, const FIntPoint& Resolution, FMinimalViewInfo& View,
    const FMtoUCameraSample& Sample, FMtoUShotFrame& Frame, TArray<FString>& Approximations)
{
    if (!IsPositiveFinite(View.AspectRatio) || !IsPositiveFinite(View.FOV) || View.FOV >= 180.0)
    {
        return false;
    }

    const EAspectRatioAxisConstraint EditorAxis =
        GetDefault<ULevelEditorViewportSettings>()->AspectRatioAxisConstraint.GetValue();
    Frame.Camera = ToShotCamera(Sample, View, View.AspectRatioAxisConstraint.Get(EditorAxis));
    if (!IsPositiveFinite(Frame.Camera.FocalLengthMm) || !IsPositiveFinite(Frame.Camera.NearClipCm)
        || !IsPositiveFinite(Frame.Camera.SensorWidthMm) || !IsPositiveFinite(Frame.Camera.SensorHeightMm)
        || !IsPositiveFinite(Frame.Camera.SqueezeFactor) || !IsPositiveFinite(Frame.Camera.FStop))
    {
        return false;
    }

    const FIntRect FullRect(FIntPoint::ZeroValue, Resolution);
    const FIntRect Aperture = FMtoUSequenceCameraSampler::ComputeApertureRect(FullRect, View);
    Frame.Gate.OutputResolution = Resolution;
    Frame.Gate.ApertureResolution = Aperture.Size();
    FSceneViewProjectionData Projection;
    Projection.SetViewRectangle(FullRect);
    FMinimalViewInfo::CalculateProjectionMatrixGivenViewRectangle(View, EditorAxis, Aperture, Projection);
    const FMatrix& Matrix = Projection.ProjectionMatrix;
    if (!IsPositiveFinite(Matrix.M[0][0]) || !IsPositiveFinite(Matrix.M[1][1]))
    {
        return false;
    }

    // Construct world points at a fixed forward depth from the actual UE
    // projection. The output NDC includes the centered constrained rectangle.
    static const struct { const TCHAR* Id; double X; double Y; } Targets[] = {
        {TEXT("center"), 0.0, 0.0},
        {TEXT("upper_left"), -0.6, 0.6},
        {TEXT("upper_right"), 0.6, 0.6},
        {TEXT("lower_left"), -0.6, -0.6},
        {TEXT("lower_right"), 0.6, -0.6},
    };
    const double Depth = FMath::Max(500.0, 10.0 * Frame.Camera.NearClipCm);
    for (const auto& Target : Targets)
    {
        const double X = (Target.X - Matrix.M[2][0]) * Depth / Matrix.M[0][0];
        const double Y = (Target.Y - Matrix.M[2][1]) * Depth / Matrix.M[1][1];
        const FVector4 Clip = Matrix.TransformFVector4(FVector4(X, Y, Depth, 1.0));
        const double PixelX = Aperture.Min.X + 0.5 * (1.0 + Clip.X / Clip.W) * Aperture.Width();
        const double PixelY = Aperture.Min.Y + 0.5 * (1.0 - Clip.Y / Clip.W) * Aperture.Height();
        Frame.Checkpoints.Add({
            Target.Id, Sample.LocationCm + Sample.Forward * Depth + Sample.Right * X + Sample.Up * Y,
            FVector2D(2.0 * PixelX / Resolution.X - 1.0, 1.0 - 2.0 * PixelY / Resolution.Y),
        });
    }

    FTransform AdditiveTransform;
    float AdditiveFov;
    Camera.GetAdditiveOffset(AdditiveTransform, AdditiveFov);
    if (!AdditiveTransform.Equals(FTransform::Identity) || AdditiveFov != 0.0f)
    {
        Approximations.AddUnique(TEXT("camera_shake"));
    }
    if (View.GetOverscan() != 0.0f || Camera.AsymmetricOverscan != FVector4f::Zero())
    {
        Approximations.AddUnique(TEXT("overscan"));
    }
    if (!View.OffCenterProjectionOffset.IsNearlyZero())
    {
        Approximations.AddUnique(TEXT("off_center_projection"));
    }
    if (Aperture != FullRect)
    {
        Approximations.AddUnique(TEXT("constrained_letterbox"));
    }
    return true;
}

bool SampleRange(ULevelSequence& Sequence, UObject& PlaybackContext, ISequencer* Sequencer,
    const FIntPoint& Resolution, FMtoUShotPackageData& OutPackage, FMtoUShotPackageError& Error)
{
    Error = {};
    OutPackage = {};
    if (Resolution.X <= 0 || Resolution.Y <= 0)
    {
        return Fail(Error, TEXT("SHOT_EXPORT_INVALID_RESOLUTION"), Resolution.ToString());
    }
    FShotEvaluationPlayer Player(Sequence, PlaybackContext, Sequencer);
    FMtoUShotPackageData Package;
    if (!InitializeSource(Sequence, Player, Package.Source, Error))
    {
        return false;
    }
    Package.Source.OutputResolution = Resolution;
    Package.Approximations = {TEXT("post_process_and_lens_distortion"), TEXT("depth_of_field_look"),
        TEXT("far_clip_default")};
    TMap<FString, int32> ShotIndices;
    TMap<const UMovieSceneSequence*, bool> ShakeTracksBySequence;
    for (int32 DisplayFrame = Package.Source.PlaybackRange.StartFrame;
         DisplayFrame <= Package.Source.PlaybackRange.EndFrame; ++DisplayFrame)
    {
        Player.Evaluate(ToSequenceTick(DisplayFrame, Package.Source), Package.Source.TickResolution);
        bool bBlend = false;
        const TOptional<FCutInput> Cut = FindEvaluatedCut(Player, bBlend);
        if (!Cut)
        {
            return Fail(Error, TEXT("SHOT_EXPORT_UNCOVERED_FRAMES"), FString::FromInt(DisplayFrame));
        }
        UCameraComponent& Camera = *Player.GetActiveCamera();
        FMtoUCameraSample Sample;
        FMinimalViewInfo View;
        FString CaptureError;
        if (!FMtoUSequenceCameraSampler::CaptureCamera(Camera, Resolution, Sample, View, CaptureError))
        {
            return Fail(Error, TEXT("SHOT_EXPORT_INVALID_CAMERA"), MoveTemp(CaptureError));
        }
        if (View.ProjectionMode == ECameraProjectionMode::Orthographic)
        {
            return Fail(Error, TEXT("SHOT_EXPORT_ORTHOGRAPHIC_CAMERA"),
                FString::Printf(TEXT("%d: %s"), DisplayFrame, *Camera.GetName()));
        }

        if (bBlend)
        {
            Package.Approximations.AddUnique(TEXT("camera_cut_blend"));
        }
        FMtoUShotFrame& Frame = Package.Frames.AddDefaulted_GetRef();
        Frame.DisplayFrame = DisplayFrame;
        if (!BuildShotFrame(Camera, Resolution, View, Sample, Frame, Package.Approximations))
        {
            return Fail(Error, TEXT("SHOT_EXPORT_INVALID_CAMERA"),
                FString::Printf(TEXT("%d: %s"), DisplayFrame, *Camera.GetName()));
        }
        if (!Package.Approximations.Contains(TEXT("camera_shake")) && HasEvaluatedShakeTracks(Player, ShakeTracksBySequence))
        {
            Package.Approximations.Add(TEXT("camera_shake"));
        }
        const FString Name = GetShotName(*Cut, Player.GetEvaluationTemplate().GetHierarchy(),
            Sample.Name, Frame.ShotId);
        if (Frame.ShotId.IsEmpty())
        {
            return Fail(Error, TEXT("SHOT_EXPORT_EVALUATION_UNAVAILABLE"), FString::FromInt(DisplayFrame));
        }
        int32* ShotIndex = ShotIndices.Find(Frame.ShotId);
        if (!ShotIndex)
        {
            ShotIndex = &ShotIndices.Add(Frame.ShotId, Package.Shots.Num());
            FMtoUShotDefinition& Shot = Package.Shots.AddDefaulted_GetRef();
            Shot.ShotId = Frame.ShotId;
            Shot.DisplayName = Name;
            Shot.CameraName = Sample.Name;
            Shot.Bounds.StartFrame = DisplayFrame;
        }
        FMtoUShotDefinition& Shot = Package.Shots[*ShotIndex];
        Shot.Bounds.EndFrame = DisplayFrame;
        if (Shot.Ranges.IsEmpty() || Shot.Ranges.Last().EndFrame + 1 != DisplayFrame)
        {
            Shot.Ranges.Add({DisplayFrame, DisplayFrame});
        }
        else
        {
            Shot.Ranges.Last().EndFrame = DisplayFrame;
        }
    }
    OutPackage = MoveTemp(Package);
    return true;
}

bool ResolveSequencerSource(ISequencer& Sequencer, ULevelSequence*& Sequence, UObject*& Context,
    FMtoUShotPackageError& Error)
{
    Sequence = Cast<ULevelSequence>(Sequencer.GetRootMovieSceneSequence());
    if (!Sequence || !Sequence->GetMovieScene())
    {
        return Fail(Error, TEXT("SHOT_EXPORT_NO_SEQUENCE"), {});
    }
    Context = Sequencer.GetPlaybackContext();
    if (!Context || !Context->GetWorld() || Context->GetWorld()->bIsTearingDown)
    {
        return Fail(Error, TEXT("SHOT_EXPORT_EVALUATION_UNAVAILABLE"), Sequence->GetName());
    }
    return true;
}
}

bool FMtoUSequenceCameraSampler::GetDefaultResolution(
    ISequencer& Sequencer, FIntPoint& OutResolution, FMtoUShotPackageError& Error)
{
    double Aspect = 0.0;
    if (!GetDefaultAspectRatio(Sequencer, Aspect, Error))
    {
        return false;
    }
    OutResolution = FIntPoint(1920, 2 * static_cast<int32>(FMath::Clamp(FMath::RoundToDouble(960.0 / Aspect),
        1.0, static_cast<double>(MAX_int32 / 2))));
    return true;
}

bool FMtoUSequenceCameraSampler::GetDefaultAspectRatio(
    ISequencer& Sequencer, double& OutAspectRatio, FMtoUShotPackageError& Error)
{
    OutAspectRatio = 0.0;
    Error = {};
    ULevelSequence* Sequence;
    UObject* Context;
    if (!ResolveSequencerSource(Sequencer, Sequence, Context, Error))
    {
        return false;
    }
    FShotEvaluationPlayer Player(*Sequence, *Context, &Sequencer);
    FMtoUShotPackageSource Source;
    if (!InitializeSource(*Sequence, Player, Source, Error))
    {
        return false;
    }
    for (int32 Frame = Source.PlaybackRange.StartFrame; Frame <= Source.PlaybackRange.EndFrame; ++Frame)
    {
        Player.Evaluate(ToSequenceTick(Frame, Source), Source.TickResolution);
        bool bBlend = false;
        if (FindEvaluatedCut(Player, bBlend))
        {
            UCameraComponent& Camera = *Player.GetActiveCamera();
            FMinimalViewInfo View;
            Camera.GetCameraView(0.0f, View);
            if (View.ProjectionMode == ECameraProjectionMode::Perspective)
            {
                if (IsPositiveFinite(View.AspectRatio))
                {
                    OutAspectRatio = View.AspectRatio;
                    Error = {};
                    return true;
                }
                Fail(Error, TEXT("SHOT_EXPORT_INVALID_CAMERA"), FString::FromInt(Frame));
            }
            else
            {
                Fail(Error, TEXT("SHOT_EXPORT_ORTHOGRAPHIC_CAMERA"), FString::FromInt(Frame));
            }
        }
    }
    return Error.Code.IsEmpty()
        ? Fail(Error, TEXT("SHOT_EXPORT_UNCOVERED_FRAMES"), Sequence->GetName()) : false;
}

bool FMtoUSequenceCameraSampler::SampleSequenceRange(
    ISequencer& Sequencer, const FIntPoint& Resolution, FMtoUShotPackageData& OutPackage,
    FMtoUShotPackageError& Error)
{
    OutPackage = {};
    ULevelSequence* Sequence;
    UObject* Context;
    return ResolveSequencerSource(Sequencer, Sequence, Context, Error)
        && SampleRange(*Sequence, *Context, &Sequencer, Resolution, OutPackage, Error);
}

bool FMtoUSequenceCameraSampler::SampleSequenceRange(
    ULevelSequence& Sequence, UWorld& World, const FIntPoint& Resolution,
    FMtoUShotPackageData& OutPackage, FMtoUShotPackageError& Error)
{
    OutPackage = {};
    if (!Sequence.GetMovieScene())
    {
        return Fail(Error, TEXT("SHOT_EXPORT_NO_SEQUENCE"), {});
    }
    if (World.bIsTearingDown)
    {
        return Fail(Error, TEXT("SHOT_EXPORT_EVALUATION_UNAVAILABLE"), Sequence.GetName());
    }
    return SampleRange(Sequence, World, nullptr, Resolution, OutPackage, Error);
}
