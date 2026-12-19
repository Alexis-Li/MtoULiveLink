// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUSequenceTargets.h"

#include "MtoULiveLinkActor.h"

#include "Bindings/MovieSceneCustomBinding.h"
#include "Bindings/MovieSceneSpawnableBinding.h"
#include "Components/ChildActorComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Evaluation/MovieSceneEvaluationState.h"
#include "Evaluation/MovieSceneEvaluationTemplateInstance.h"
#include "Evaluation/MovieSceneSequenceHierarchy.h"
#include "ISequencer.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "MovieSceneBindingReferences.h"
#include "MovieSceneCommonHelpers.h"
#include "MovieScenePossessable.h"
#include "MovieSceneSequence.h"
#include "MovieSceneSpawnable.h"
#include "MovieSceneSpawnableAnnotation.h"
#include "UniversalObjectLocatorResolveParams.h"

namespace MtoUSequence
{
void VisitInstances(ISequencer& Sequencer,
    TFunctionRef<void(UMovieSceneSequence&, FMovieSceneSequenceID)> Visit)
{
    if (UMovieSceneSequence* Root = Sequencer.GetRootMovieSceneSequence())
    {
        Visit(*Root, MovieSceneSequenceID::Root);
    }
    if (const auto* Hierarchy = Sequencer.GetEvaluationTemplate().GetHierarchy())
    {
        for (const auto& Sub : Hierarchy->AllSubSequenceData())
        {
            if (UMovieSceneSequence* Sequence = Sub.Value.GetLoadedSequence())
            {
                Visit(*Sequence, Sub.Key);
            }
        }
    }
}

TArray<FGuid> SequenceSignatures(ISequencer& Sequencer)
{
    TArray<FGuid> Signatures;
    VisitInstances(Sequencer, [&](UMovieSceneSequence& Sequence, FMovieSceneSequenceID)
    {
        Signatures.Add(Sequence.GetSignature());
    });
    return Signatures;
}

TArray<UObject*, TInlineAllocator<1>> BoundObjects(ISequencer& Sequencer,
    UMovieSceneSequence& Sequence, FMovieSceneSequenceID Id, const FGuid& Guid)
{
    TArray<UObject*, TInlineAllocator<1>> Objects;
    for (const auto& Weak : Sequencer.FindBoundObjects(Guid, Id))
    {
        if (UObject* Object = Weak.Get())
        {
            Objects.Add(Object);
        }
    }
    // A child instance that has not played yet has no Sequencer object cache.
    // Its ordinary level references are still resolvable in the playback world.
    auto* State = Sequencer.GetEvaluationState();
    if (Objects.IsEmpty() && State && !State->FindSequence(Id))
    {
        const auto* Refs = Sequence.GetBindingReferences();
        const auto* Possessed = Sequence.GetMovieScene()->FindPossessable(Guid);
        if (Possessed && !Possessed->GetParent().IsValid() && Refs && !Refs->GetCustomBinding(Guid, 0))
        {
            const UE::UniversalObjectLocator::FResolveParams Params(Sequencer.GetPlaybackContext());
            Sequence.LocateBoundObjects(Guid, Params, Sequencer.GetSharedPlaybackState(), Objects);
        }
    }
    return Objects;
}

namespace
{
UMovieSceneSequence* FindSequence(ISequencer& Sequencer, FMovieSceneSequenceID Id)
{
    if (Id == MovieSceneSequenceID::Root)
    {
        return Sequencer.GetRootMovieSceneSequence();
    }
    const auto* Hierarchy = Sequencer.GetEvaluationTemplate().GetHierarchy();
    const auto* Data = Hierarchy ? Hierarchy->FindSubData(Id) : nullptr;
    return Data ? Data->GetLoadedSequence() : nullptr;
}

bool IsCharacter(const AActor* Actor)
{
    return IsValid(Actor) && !Actor->IsActorBeingDestroyed() && !Actor->IsA<AMtoULiveLinkActor>()
        && !TInlineComponentArray<USkeletalMeshComponent*>(Actor, true).IsEmpty();
}

bool IsCharacterTemplate(const AActor* Root)
{
    // No child actors are instantiated in a spawn gap. Follow the same component
    // hierarchy as the live view filter, visiting each spawn template only once.
    TArray<const AActor*, TInlineAllocator<4>> Templates;
    Templates.Add(Root);
    for (int32 Index = 0; Index < Templates.Num(); ++Index)
    {
        const AActor* Actor = Templates[Index];
        if (!IsValid(Actor) || Actor->IsA<AMtoULiveLinkActor>())
        {
            continue;
        }
        if (IsCharacter(Actor))
        {
            return true;
        }
        for (const auto* Part : TInlineComponentArray<UChildActorComponent*>(Actor))
        {
            Templates.AddUnique(Part->GetSpawnableChildActorTemplate());
        }
        // Blueprint components are constructed on spawn. A derived Blueprint
        // can override the child class on an inherited component.
        auto* Actual = Cast<UBlueprintGeneratedClass>(Actor->GetClass());
        for (auto* Class = Actual; Class; Class = Cast<UBlueprintGeneratedClass>(Class->GetSuperClass()))
        {
            if (!Class->SimpleConstructionScript)
            {
                continue;
            }
            for (const USCS_Node* Node : Class->SimpleConstructionScript->GetAllNodes())
            {
                if (!Node || !Node->ComponentClass)
                {
                    continue;
                }
                if (Node->ComponentClass->IsChildOf<USkeletalMeshComponent>())
                {
                    return true;
                }
                if (Node->ComponentClass->IsChildOf<UChildActorComponent>())
                {
                    if (const auto* Part = Cast<UChildActorComponent>(Node->GetActualComponentTemplate(Actual)))
                    {
                        Templates.AddUnique(Part->GetSpawnableChildActorTemplate());
                    }
                }
            }
        }
    }
    return false;
}

bool IsInSequence(ISequencer& Sequencer, AMtoULiveLinkActor& Actor)
{
    if (FMovieSceneSpawnableAnnotation::Find(&Actor))
    {
        return true;
    }
    bool bFound = false;
    VisitInstances(Sequencer, [&](UMovieSceneSequence& Sequence, FMovieSceneSequenceID Id)
    {
        const UMovieScene* Movie = Sequence.GetMovieScene();
        if (!Movie || bFound)
        {
            return;
        }
        for (const auto& Binding : Movie->GetBindings())
        {
            const FGuid Guid = Binding.GetObjectGuid();
            const UClass* Class = MovieSceneHelpers::GetBoundObjectClass(&Sequence, Guid);
            if (Class && !Actor.IsA(Class) && !Class->IsChildOf<UActorComponent>())
            {
                continue;
            }
            for (UObject* Bound : BoundObjects(Sequencer, Sequence, Id, Guid))
            {
                const UActorComponent* Component = Cast<UActorComponent>(Bound);
                if (Bound == &Actor || (Component && Component->GetOwner() == &Actor))
                {
                    bFound = true;
                    return;
                }
            }
        }
    });
    return bFound;
}
}

FTarget FTarget::ForSequence(ISequencer& Sequencer, FMovieSceneSequenceID Id, FGuid BindingGuid)
{
    FTarget Target;
    Target.Editor = Sequencer.AsShared();
    Target.Sequence = FindSequence(Sequencer, Id);
    Target.Instance = Id;
    Target.Guid = BindingGuid;
    return Target;
}

FTarget FTarget::ForLevel(AActor& Actor)
{
    FTarget Target;
    Target.LevelActor = &Actor;
    return Target;
}

FString FTarget::Name() const
{
    if (!Guid.IsValid())
    {
        return LevelActor.IsValid() ? LevelActor->GetActorNameOrLabel() : FString();
    }
    UMovieScene* Movie = Sequence.IsValid() ? Sequence->GetMovieScene() : nullptr;
    return Movie && Movie->FindBinding(Guid) ? Movie->GetObjectDisplayName(Guid).ToString() : FString();
}

bool FTarget::SameChoice(const FTarget& Other) const
{
    return Instance == Other.Instance && Guid == Other.Guid && Sequence == Other.Sequence
        && LevelActor == Other.LevelActor && Editor.Pin() == Other.Editor.Pin();
}

bool FTarget::Resolve(ISequencer* Sequencer, UWorld& World, AActor*& OutActor) const
{
    OutActor = nullptr;
    if (!Guid.IsValid())
    {
        AActor* Actor = LevelActor.Get();
        if (!IsCharacter(Actor) || Actor->GetWorld() != &World || Actor->IsChildActor()
            || FMovieSceneSpawnableAnnotation::Find(Actor))
        {
            return false;
        }
        OutActor = Actor;
        return true;
    }
    if (!Sequencer || Editor.Pin().Get() != Sequencer || !Sequence.IsValid()
        || !Sequencer->GetPlaybackContext() || Sequencer->GetPlaybackContext()->GetWorld() != &World
        || FindSequence(*Sequencer, Instance) != Sequence.Get())
    {
        return false;
    }
    UMovieScene* Movie = Sequence->GetMovieScene();
    if (!Movie || !Movie->FindBinding(Guid))
    {
        return false;
    }
    const auto* Possessed = Movie->FindPossessable(Guid);
    auto* References = Sequence->GetBindingReferences();
    if ((Possessed && Possessed->GetParent().IsValid()) || (References && References->GetReferences(Guid).Num() > 1))
    {
        return false;
    }
    for (UObject* Object : BoundObjects(*Sequencer, *Sequence, Instance, Guid))
    {
        AActor* Bound = Cast<AActor>(Object);
        if (OutActor || !IsCharacter(Bound) || Bound->GetWorld() != &World)
        {
            return false;
        }
        OutActor = Bound;
    }
    if (OutActor)
    {
        return true;
    }
    // No instance this frame is valid only for a real character spawnable.
    if (const auto* Spawn = Movie->FindSpawnable(Guid))
    {
        return IsCharacterTemplate(Cast<AActor>(Spawn->GetObjectTemplate()));
    }
    UMovieSceneCustomBinding* Custom = References ? References->GetCustomBinding(Guid, 0) : nullptr;
    auto* Spawn = Custom ? Custom->AsSpawnable(Sequencer->GetSharedPlaybackState()) : nullptr;
    return Spawn && IsCharacterTemplate(Cast<AActor>(Spawn->GetObjectTemplate()));
}

bool FTargets::Available(AMtoULiveLinkActor& Binding, ISequencer* Sequencer, const FTarget& Candidate) const
{
    AActor* Actor = nullptr;
    UWorld* World = Binding.GetWorld();
    if (!World || World->bIsTearingDown || Binding.IsActorBeingDestroyed()
        || !Candidate.Resolve(Sequencer, *World, Actor))
    {
        return false;
    }
    for (const auto& Other : Choices)
    {
        if (Other.Key.IsValid() && Other.Key.Get() != &Binding)
        {
            AActor* Existing = nullptr;
            if (Candidate.SameChoice(Other.Value)
                || (Actor && Other.Value.Resolve(Sequencer, *World, Existing) && Actor == Existing))
            {
                return false;
            }
        }
    }
    return true;
}

TArray<FTarget> FTargets::Candidates(AMtoULiveLinkActor& Binding, ISequencer* Sequencer) const
{
    TArray<FTarget> Result;
    UWorld* World = Binding.GetWorld();
    if (!World || World->bIsTearingDown || Binding.IsActorBeingDestroyed())
    {
        return Result;
    }
    if (Sequencer)
    {
        VisitInstances(*Sequencer, [&](UMovieSceneSequence& Sequence, FMovieSceneSequenceID Id)
        {
            const UMovieScene* Movie = Sequence.GetMovieScene();
            if (!Movie)
            {
                return;
            }
            for (const auto& Row : Movie->GetBindings())
            {
                const FGuid Guid = Row.GetObjectGuid();
                const UClass* Class = MovieSceneHelpers::GetBoundObjectClass(&Sequence, Guid);
                if (Class && !Class->IsChildOf<AActor>())
                {
                    continue;
                }
                const FTarget Choice = FTarget::ForSequence(*Sequencer, Id, Guid);
                if (Available(Binding, Sequencer, Choice))
                {
                    Result.Add(Choice);
                }
            }
        });
    }
    for (TActorIterator<AActor> It(World); It; ++It)
    {
        const FTarget Choice = FTarget::ForLevel(**It);
        if (Available(Binding, Sequencer, Choice))
        {
            Result.Add(Choice);
        }
    }
    Result.Sort([](const FTarget& A, const FTarget& B)
    {
        if (A.Guid.IsValid() != B.Guid.IsValid())
        {
            return A.Guid.IsValid();
        }
        return A.Name() < B.Name();
    });
    return Result;
}

bool FTargets::Set(AMtoULiveLinkActor& Binding, ISequencer* Sequencer, const FTarget& Target, FString& Error)
{
    if (!Available(Binding, Sequencer, Target))
    {
        Error = TEXT("替换角色不可用或已被其他 Binding Actor 选中，请重新选择。");
        return false;
    }
    const FTarget* Current = Choices.Find(&Binding);
    if (!Current || !Current->SameChoice(Target))
    {
        Choices.Add(&Binding, Target);
        ++Revision;
    }
    return true;
}

void FTargets::Clear(AMtoULiveLinkActor& Binding)
{
    Revision += Choices.Remove(&Binding);
}

void FTargets::Prune(UWorld* World, ISequencer* Current)
{
    for (auto It = Choices.CreateIterator(); It; ++It)
    {
        if (!It.Key().IsValid() || It.Key()->GetWorld() != World
            || (It.Value().Guid.IsValid() && (!Current || It.Value().Editor.Pin().Get() != Current)))
        {
            It.RemoveCurrent();
            ++Revision;
        }
    }
}

FString FTargets::Name(const AMtoULiveLinkActor& Binding) const
{
    const FTarget* Found = Choices.Find(&Binding);
    if (!Found)
    {
        return {};
    }
    const FString Name = Found->Name();
    return Name.IsEmpty() ? TEXT("目标已失效，请重选") : Name;
}

bool FTargets::CheckBindings(ISequencer& Sequencer, const FBindings& Bindings,
    TArray<FGuid>& LastChecked, FString& Error)
{
    TArray<FGuid> Inputs = SequenceSignatures(Sequencer);
    if (Inputs != LastChecked)
    {
        for (const auto& Binding : Bindings)
        {
            if (Binding.IsValid() && IsInSequence(Sequencer, *Binding))
            {
                Error = TEXT("请将 Binding Actor 留在关卡中，不要加入序列。");
                return false;
            }
        }
        LastChecked = MoveTemp(Inputs);
    }
    return true;
}

bool FTargets::Resolve(ISequencer& Sequencer, UWorld& World, const FBindings& Bindings,
    TArray<TWeakObjectPtr<AActor>>& OutActors, FString& Error) const
{
    OutActors.Reset();
    for (const auto& Weak : Bindings)
    {
        AMtoULiveLinkActor* Binding = Weak.Get();
        if (!Binding || Binding->IsActorBeingDestroyed() || Binding->GetWorld() != &World)
        {
            Error = TEXT("连接中的 Binding Actor 已不在当前关卡。");
            return false;
        }
        if (const FTarget* Target = Choices.Find(Binding))
        {
            AActor* Actor = nullptr;
            if (!Target->Resolve(&Sequencer, World, Actor) || (Actor && OutActors.Contains(Actor)))
            {
                Error = TEXT("替换目标已失效或与另一角色重复，请重新选择。");
                return false;
            }
            if (Actor)
            {
                OutActors.Add(Actor);
            }
        }
    }
    if (Bindings.IsEmpty())
    {
        Error = TEXT("请先连接 Maya 角色。");
        return false;
    }
    return true;
}
}
