// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "MovieSceneSequenceID.h"

class AMtoULiveLinkActor;
class ISequencer;
class UMovieSceneSequence;

namespace MtoUSequence
{
using FBindings = TArray<TWeakObjectPtr<AMtoULiveLinkActor>>;

void VisitInstances(ISequencer& Sequencer,
    TFunctionRef<void(UMovieSceneSequence&, FMovieSceneSequenceID)> Visit);
TArray<FGuid> SequenceSignatures(ISequencer& Sequencer);
TArray<UObject*, TInlineAllocator<1>> BoundObjects(ISequencer& Sequencer,
    UMovieSceneSequence& Sequence, FMovieSceneSequenceID Id, const FGuid& Guid);

/** A place in the current root hierarchy, or a particular actor placed in the level. */
struct FTarget
{
    TWeakPtr<ISequencer> Editor;
    TWeakObjectPtr<UMovieSceneSequence> Sequence;
    FMovieSceneSequenceID Instance;
    FGuid Guid;
    TWeakObjectPtr<AActor> LevelActor;

    static FTarget ForSequence(ISequencer& Sequencer, FMovieSceneSequenceID Instance, FGuid Guid);
    static FTarget ForLevel(AActor& Actor);
    FString Name() const;
    bool SameChoice(const FTarget& Other) const;
    /** A valid spawnable may have no actor on this frame. */
    bool Resolve(ISequencer* Sequencer, UWorld& World, AActor*& OutActor) const;
};

class FTargets
{
public:
    TArray<FTarget> Candidates(AMtoULiveLinkActor& Binding, ISequencer* Sequencer) const;
    bool Set(AMtoULiveLinkActor& Binding, ISequencer* Sequencer, const FTarget& Target, FString& Error);
    void Clear(AMtoULiveLinkActor& Binding);
    void Prune(UWorld* World, ISequencer* Current);
    FString Name(const AMtoULiveLinkActor& Binding) const;
    uint64 GetRevision() const { return Revision; }

    static bool CheckBindings(ISequencer& Sequencer, const FBindings& Bindings,
        TArray<FGuid>& LastChecked, FString& Error);
    bool Resolve(ISequencer& Sequencer, UWorld& World, const FBindings& Bindings,
        TArray<TWeakObjectPtr<AActor>>& OutActors, FString& Error) const;

private:
    bool Available(AMtoULiveLinkActor& Binding, ISequencer* Sequencer, const FTarget& Candidate) const;

    TMap<TWeakObjectPtr<const AMtoULiveLinkActor>, FTarget> Choices;
    uint64 Revision = 0;
};
}
