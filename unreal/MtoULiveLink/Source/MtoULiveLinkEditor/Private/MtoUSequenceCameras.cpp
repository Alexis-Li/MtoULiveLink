// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUSequenceCameras.h"

#include "MtoUSequenceCameraSampler.h"
#include "MtoUSequenceTargets.h"

#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Editor.h"
#include "Evaluation/MovieSceneEvaluationState.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "Misc/TransactionObjectEvent.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "MovieSceneBindingReferences.h"
#include "MovieSceneCommonHelpers.h"
#include "MovieScenePossessable.h"
#include "MovieSceneSpawnableAnnotation.h"
#include "MovieSceneTrack.h"
#include "Sections/MovieScene3DConstraintSection.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Tracks/MovieSceneCameraShakeSourceShakeTrack.h"
#include "Tracks/MovieSceneCameraShakeTrack.h"
#include "Tracks/MovieSceneSubTrack.h"
#include "Tracks/MovieSceneTimeWarpTrack.h"
#include "UniversalObjectLocatorResolveParams.h"

namespace MtoUSequence
{
namespace
{
TArray<UObject*, TInlineAllocator<1>> CameraObjects(ISequencer& Sequencer,
    UMovieSceneSequence& Sequence, FMovieSceneSequenceID Id, const FGuid& Guid)
{
    auto Objects = BoundObjects(Sequencer, Sequence, Id, Guid);
    // In a shot that hasn't played yet, a component locator is relative to its
    // owning actor. The world alone can only resolve the top-level binding.
    const auto* State = Sequencer.GetEvaluationState();
    if (Objects.IsEmpty() && State && !State->FindSequence(Id))
    {
        const auto* Possessed = Sequence.GetMovieScene()->FindPossessable(Guid);
        const auto* Refs = Sequence.GetBindingReferences();
        if (Possessed && Possessed->GetParent().IsValid() && Refs && !Refs->GetCustomBinding(Guid, 0))
        {
            for (UObject* Parent : BoundObjects(Sequencer, Sequence, Id, Possessed->GetParent()))
            {
                const UE::UniversalObjectLocator::FResolveParams Params(Parent);
                Sequence.LocateBoundObjects(Guid, Params, Sequencer.GetSharedPlaybackState(), Objects);
            }
        }
    }
    return Objects;
}
}

FCameras::FCameras()
{
    Changed = FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda([this](UObject* Object, FPropertyChangedEvent&)
    {
        Edited(Object);
    });
    Transacted = FCoreUObjectDelegates::OnObjectTransacted.AddLambda([this](UObject* Object,
        const FTransactionObjectEvent& Event)
    {
        if (Event.GetEventType() != ETransactionObjectEventType::Snapshot)
        {
            Edited(Object);
        }
    });
    if (GEditor)
    {
        Moved = GEditor->OnEndObjectMovement().AddLambda([this](UObject& Object) { Edited(&Object); });
    }
}

FCameras::~FCameras()
{
    FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(Changed);
    FCoreUObjectDelegates::OnObjectTransacted.Remove(Transacted);
    if (GEditor)
    {
        GEditor->OnEndObjectMovement().Remove(Moved);
    }
}

void FCameras::Reset()
{
    Editor.Reset();
    Root.Reset();
    Actors.Reset();
    CameraBindings.Reset();
    LastSignatures.Reset();
    Timing.Reset();
    CameraSignatures.Reset();
    CameraLocators.Reset();
    LastDigest.Reset();
    Output = FIntPoint::ZeroValue;
    bDirty = true;
}

void FCameras::Edited(UObject* Object)
{
    if (!IsInGameThread() || bSampling || bDirty || !Object || !Root.IsValid())
    {
        return;
    }
    const auto* Component = Cast<USceneComponent>(Object);
    auto* Actor = Component ? Component->GetOwner() : Cast<AActor>(Object);
    const auto Pinned = Editor.Pin();
    if (!Actor || !Pinned || Pinned->IsEvaluating() || Pinned->IsInSilentMode())
    {
        return;
    }
    if (Actors.Contains(Actor))
    {
        bDirty = true;
    }
    else if (const auto Spawn = FMovieSceneSpawnableAnnotation::Find(Actor))
    {
        bDirty = CameraBindings.Contains(Spawn->ObjectBindingID);
    }
    else if (Actor->GetTypedOuter<UMovieSceneSequence>() && Actor->FindComponentByClass<UCameraComponent>())
    {
        bDirty = true;
    }
}

void FCameras::Watch(ISequencer& Sequencer)
{
    UMovieSceneSequence* SequenceRoot = Sequencer.GetRootMovieSceneSequence();
    if (Editor.Pin().Get() != &Sequencer || Root.Get() != SequenceRoot)
    {
        Reset();
        Editor = Sequencer.AsShared();
        Root = SequenceRoot;
    }

    // Movie Scene bubbles an edited section's signature change up to its owning
    // sequence. A playhead move changes none of these authored signatures.
    TArray<FGuid> Signatures = SequenceSignatures(Sequencer);
    if (!bDirty && Signatures == LastSignatures)
    {
        return;
    }
    LastSignatures = MoveTemp(Signatures);
    TArray<FTiming> Rates;
    TArray<FGuid> CameraInputs;
    TArray<uint32> Locators;
    TSet<USceneComponent*> Mounts;
    CameraBindings.Reset();
    Actors.Reset();
    VisitInstances(Sequencer, [&](UMovieSceneSequence& Sequence, FMovieSceneSequenceID Id)
    {
        const UMovieScene* Movie = Sequence.GetMovieScene();
        if (!Movie)
        {
            return;
        }
        if (const UMovieSceneTrack* Cuts = Movie->GetCameraCutTrack())
        {
            CameraInputs.Add(Cuts->GetSignature());
            for (const UMovieSceneSection* Section : Cuts->GetAllSections())
            {
                if (const auto* Cut = Cast<UMovieSceneCameraCutSection>(Section))
                {
                    CameraBindings.Add(Cut->GetCameraBindingID().GetGuid());
                }
            }
        }
        for (const UMovieSceneTrack* Track : Movie->GetTracks())
        {
            if (Track && (Track->IsA<UMovieSceneSubTrack>() || Track->IsA<UMovieSceneTimeWarpTrack>()
                || Track->IsA<UMovieSceneCameraShakeTrack>() || Track->IsA<UMovieSceneCameraShakeSourceShakeTrack>()))
            {
                CameraInputs.Add(Track->GetSignature());
            }
        }
        for (const auto& Binding : Movie->GetBindings())
        {
            const FGuid Guid = Binding.GetObjectGuid();
            const UClass* Class = MovieSceneHelpers::GetBoundObjectClass(&Sequence, Guid);
            if (Class && (Class->IsChildOf<ACameraActor>() || Class->IsChildOf<UCameraComponent>()))
            {
                CameraBindings.Add(Guid);
                for (UObject* Bound : CameraObjects(Sequencer, Sequence, Id, Guid))
                {
                    USceneComponent* Mount = MovieSceneHelpers::CameraComponentFromRuntimeObject(Bound);
                    for (; Mount && !Mounts.Contains(Mount); Mount = Mount->GetAttachParent())
                    {
                        Mounts.Add(Mount);
                        if (AActor* Owner = Mount->GetOwner())
                        {
                            Actors.Add(Owner);
                        }
                    }
                }
            }
            for (const UMovieSceneTrack* Track : Binding.GetTracks())
            {
                if (!Track)
                {
                    continue;
                }
                if (Track->IsA<UMovieSceneCameraShakeTrack>() || Track->IsA<UMovieSceneCameraShakeSourceShakeTrack>())
                {
                    CameraBindings.Add(Guid);
                }
                if (CameraBindings.Contains(Guid))
                {
                    for (const auto* Section : Track->GetAllSections())
                    {
                        if (const auto* Constraint = Cast<UMovieScene3DConstraintSection>(Section))
                        {
                            CameraBindings.Add(Constraint->GetConstraintBindingID().GetGuid());
                        }
                    }
                }
            }
        }
    });
    VisitInstances(Sequencer, [&](UMovieSceneSequence& Sequence, FMovieSceneSequenceID Id)
    {
        UMovieScene* Movie = Sequence.GetMovieScene();
        if (!Movie)
        {
            return;
        }
        Rates.Add(FTiming{Id.GetInternalValue(), Movie->GetDisplayRate(),
            Movie->GetTickResolution(), Movie->GetPlaybackRange()});
        for (const auto& Binding : AsConst(*Movie).GetBindings())
        {
            const FGuid Guid = Binding.GetObjectGuid();
            const auto* Possessed = Movie->FindPossessable(Guid);
            const bool bCamera = CameraBindings.Contains(Guid)
                || (Possessed && CameraBindings.Contains(Possessed->GetParent()));
            if (!bCamera && (!Possessed || (Possessed->GetParent().IsValid() && Mounts.IsEmpty())))
            {
                continue;
            }
            const auto Objects = CameraObjects(Sequencer, Sequence, Id, Guid);
            // A rig can animate multiple arms. Follow the actual attachment chain.
            if (!bCamera && !Objects.ContainsByPredicate([&](UObject* Object)
                {
                    return Actors.Contains(Cast<AActor>(Object)) || Mounts.Contains(Cast<USceneComponent>(Object));
                }))
            {
                continue;
            }
            CameraInputs.Add(Guid);
            for (const auto* Track : Binding.GetTracks())
            {
                if (Track)
                {
                    CameraInputs.Add(Track->GetSignature());
                }
            }
            if (auto* References = Sequence.GetBindingReferences())
            {
                for (const auto& Reference : References->GetReferences(Guid))
                {
                    Locators.Add(GetTypeHash(Reference.Locator));
                }
            }
            for (UObject* Bound : Objects)
            {
                const auto* Component = Cast<USceneComponent>(Bound);
                if (auto* Actor = Component ? Component->GetOwner() : Cast<AActor>(Bound))
                {
                    Actors.Add(Actor);
                }
            }
        }
    });
    bDirty |= CameraInputs != CameraSignatures || Locators != CameraLocators || Rates != Timing;
    Timing = MoveTemp(Rates);
    CameraSignatures = MoveTemp(CameraInputs);
    CameraLocators = MoveTemp(Locators);
}

bool FCameras::Sample(ISequencer& Sequencer, FIntPoint Resolution, FString* Manifest, FMtoUShotPackageError& Error)
{
    // Coalesce edits and remember failures, too. A broken cut must not force
    // another full-range evaluation on every editor update.
    TGuardValue<bool> Guard(bSampling, true);
    Output = Resolution;
    LastDigest.Reset();
    bDirty = false;
    ++SampleCount;
    FMtoUShotPackageData Data;
    if (!FMtoUSequenceCameraSampler::SampleSequenceRange(Sequencer, Output, Data, Error))
    {
        return false;
    }
    if (Manifest)
    {
        return FMtoUShotPackage::Serialize(Data, *Manifest, Error, &LastDigest);
    }
    LastDigest = FMtoUShotPackage::ShotsDigest(Data);
    return !LastDigest.IsEmpty();
}

FString FCameras::Digest(ISequencer& Sequencer, const FMtoUCameraReference& Reference)
{
    const UMovieSceneSequence* Sequence = Sequencer.GetRootMovieSceneSequence();
    if (!Sequence || !Reference.SequencePath.Equals(Sequence->GetPathName(), ESearchCase::CaseSensitive) || Reference.Width <= 0 || Reference.Height <= 0)
    {
        return {};
    }
    const FIntPoint Resolution(Reference.Width, Reference.Height);
    if (!bSampling && !(GEditor && GEditor->IsTransactionActive()))
    {
        Watch(Sequencer);
        if (bDirty || Output != Resolution)
        {
            FMtoUShotPackageError Error;
            Sample(Sequencer, Resolution, nullptr, Error);
        }
    }
    return Root.Get() == Sequence && Output == Resolution ? LastDigest : FString();
}

bool FCameras::Export(ISequencer& Sequencer, const FMtoUCameraReference& Reference, const FString& SequencePath,
    FString& Manifest, FString& Error, FString& Code)
{
    Manifest.Reset();
    auto* Sequence = Cast<ULevelSequence>(Sequencer.GetRootMovieSceneSequence());
    if (!Sequence || !Sequence->GetPathName().Equals(SequencePath, ESearchCase::CaseSensitive)
        || (!Reference.SequencePath.IsEmpty() && !Reference.SequencePath.Equals(SequencePath, ESearchCase::CaseSensitive)))
    {
        Code = TEXT("SEQUENCE_UNAVAILABLE");
        Error = TEXT("当前打开的序列与待更新的相机来源不一致。");
        return false;
    }
    Watch(Sequencer);
    FMtoUShotPackageError Failure;
    FIntPoint Resolution(Reference.Width, Reference.Height);
    if ((!Reference.SequencePath.IsEmpty()
        || FMtoUSequenceCameraSampler::GetDefaultResolution(Sequencer, Resolution, Failure))
        && Sample(Sequencer, Resolution, &Manifest, Failure))
    {
        return true;
    }
    Manifest.Reset();
    Code = Failure.Code;
    Error = Failure.Detail.IsEmpty() ? TEXT("当前序列无法导出相机，请检查镜头切换轨道。") : Failure.Detail;
    return false;
}
}
