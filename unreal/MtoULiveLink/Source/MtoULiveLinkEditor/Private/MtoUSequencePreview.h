// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "MtoUSequenceEditor.h"
#include "MtoUSequenceTargets.h"

class UWorld;

namespace MtoUSequence
{
/** One in-editor preview. The owner terminates the session when a frame cannot be shown. */
class FPreview
{
public:
    using FStop = TFunction<void(const FString&, const FString&)>;
    explicit FPreview(const FTargets& InTargets, FStop InStop);
    ~FPreview();
    FPreview(const FPreview&) = delete;
    FPreview& operator=(const FPreview&) = delete;

    bool Begin(ISequencer& Sequencer, UWorld& World, FBindings Bindings, double SceneFps,
        FString& Error, FString& Code, bool bCheckOnly = false);
    bool FollowFrame(ISequencer* Current, double Frame, double SceneFps, FString& Error, FString& Code);
    void Check(ISequencer* Current);
    void End();
    bool Active() const { return State.IsValid(); }
    FMtoUSequenceEditorView GetView() const;

private:
    struct FState;
    TUniquePtr<FState> State;
    const FTargets& Targets;
    FStop Stop;
    bool bEvaluating = false;

    bool Validate(ISequencer* Current, double SceneFps, FString& Error, FString& Code);
    bool RefreshActors(ISequencer& Sequencer, FString& Error, FString& Code);
    void UserControl();
};
}
