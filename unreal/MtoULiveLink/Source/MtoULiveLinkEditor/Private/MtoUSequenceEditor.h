// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "MovieSceneSequenceID.h"

class AActor;
class AMtoULiveLinkActor;
class ISequencer;
class SWidget;
class UCameraComponent;

struct FMtoUSequenceEditorView
{
    bool bFollowing = false;
    bool bCameraLocked = false;
    TWeakObjectPtr<UCameraComponent> Camera;
    TArray<TWeakObjectPtr<AActor>> HiddenActors;
    int32 HiddenPrimitives = 0;
    uint64 FilteredViews = 0;
    uint64 CameraSamples = 0;
};

/** Game thread only. Selections belong to this editor, never to an asset. */
class FMtoUSequenceEditor
{
public:
    static void InstallHooks();
    static void UninstallHooks();
    static TSharedPtr<ISequencer> CurrentSequencer();

    static bool ReplaceSequenceActor(AMtoULiveLinkActor& Binding, FMovieSceneSequenceID SequenceId,
        FGuid Guid, FString& OutError);
    static bool ReplaceLevelActor(AMtoULiveLinkActor& Binding, AActor& Target, FString& OutError);
    static void ClearReplacement(AMtoULiveLinkActor& Binding);
    static FString ReplacementName(const AMtoULiveLinkActor& Binding);
    static TSharedRef<SWidget> ReplacementPicker(TWeakObjectPtr<AMtoULiveLinkActor> Binding);
    static FMtoUSequenceEditorView GetView();
};
