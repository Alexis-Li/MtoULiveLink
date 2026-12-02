// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "IDetailCustomization.h"
#include "MtoUPanelState.h"

/** Details customization for the Binding actor. */
class FMtoULiveLinkActorDetails final : public IDetailCustomization
{
public:
    static TSharedRef<IDetailCustomization> MakeInstance();

    /** Cache summary shared with the standalone panel, also used to verify source-frame display. */
    static FText FormatCacheSummary(const FMtoUCachePlaybackView& View);

    /**
     * Cache state headline shared with the standalone panel, also used to verify that pause,
     * seek, loop, stop, and completion stay distinguishable.
     */
    static FText FormatCacheState(const FMtoUCachePlaybackView& View);

    /**
     * Linkage row text with every run longer than 52 characters between spaces
     * or '/' elided in the middle; the row's tooltip keeps the full text.
     */
    static FText CompactLinkageText(const FText& Text);

    /** The 镜头联动 group's one status line: who controls time and whether Maya keeps up. */
    static FText FormatLinkageStatus(
        const struct FMtoULinkageView& View, const struct FMtoUTimeControlView& Time);

    /** 进入联动 is available: the target is paired and Maya drives time, no transition waits. */
    static bool CanEnterLinkage(
        const struct FMtoULinkageView& View, const struct FMtoUTimeControlView& Time);

    /** The lag row; empty while Maya keeps up, so the row is hidden. */
    static FText FormatLinkageLag(const struct FMtoULinkageView& View);

    /** The restore row; empty unless a restore left something behind. */
    static FText FormatLinkageRecovery(const struct FMtoULinkageView& View);

    /** Every linkage read-back the group leaves out, for the clipboard report. */
    static FText FormatLinkageDiagnostics(const struct FMtoULinkageView& View);

    /**
     * Acceptance renders open every MtoU group, so the check sees rows that
     * start collapsed. Panels built while this is set start expanded.
     */
    static bool bExpandAllGroups;

    /** Parse the exact integer accepted by the source-frame seek field. */
    static bool ParseSeekSourceFrame(const FString& Input, int32& OutFrame);

    virtual void CustomizeDetails(IDetailLayoutBuilder& DetailBuilder) override;

    /** How urgent the combined Preview and connection state is. */
    enum class ESeverity : uint8
    {
        Neutral,
        Info,
        Success,
        Warning,
        Error
    };

    /** UI-only projection of the actor's independent Preview and connection state. */
    struct FStatusView
    {
        FText Preview;
        FText Connection;
        FText Summary;
        FText Cause;
        FText DiagnosticTooltip;
        FText Candidates;
        FText RawDiagnostics;
        FString DiagnosticCode;
        ESeverity PreviewSeverity = ESeverity::Neutral;
        ESeverity ConnectionSeverity = ESeverity::Neutral;
        /** Both axes in one line; the panel renders the two lines separately. */
        FText State;
        FText NextStep;
        FText Display;
        ESeverity Severity = ESeverity::Neutral;
    };

    /** The status row content for the actor's current public state. */
    static FStatusView MakeStatusView(TWeakObjectPtr<AMtoULiveLinkActor> Actor);

    /** Projection of a supplied readiness snapshot for focused Editor tests. */
    static FStatusView MakeStatusViewForReadiness(
        TWeakObjectPtr<AMtoULiveLinkActor> Actor, const FMtoUPreviewReadiness& Readiness);

    /**
     * The status row's shared cache. Every binding of the row reads one
     * presenter, so a Slate poll keeps the formatted status instead of rebuilding
     * it, and rebuilds it as soon as the actor state it was built from moves.
     * The actor is held weakly, so a destroyed actor can never serve a stale view.
     */
    class FStatusPresenter
    {
    public:
        explicit FStatusPresenter(TWeakObjectPtr<AMtoULiveLinkActor> InActor = nullptr);

        /** The status for the actor's current state, rebuilt only when that state changed. */
        const FStatusView& Get();

    private:
        /** The actor state the cached view was built from. */
        struct FKey
        {
            bool bHasActor = false;
            EMtoUPreviewState State = EMtoUPreviewState::None;
            EMtoUPreviewBuildStage Stage = EMtoUPreviewBuildStage::None;
            FString PreviewDiagnostics;
            FString PreviewSummary;
            EMtoUConnectionState Connection = EMtoUConnectionState::Disconnected;
            FString ConnectionDetail;
            FString ConnectionErrorCode;
            uint64 SessionDiagnosticRevision = 0;
            EMtoUSessionPhase SessionPhase = EMtoUSessionPhase::Idle;
            FString SessionDiagnosticCode;
            FString SessionEndCode;
            bool bInSession = false;
            EMtoULinkSessionState Session = EMtoULinkSessionState::Idle;
            FString ModelDiagnostics;
            FString CharacterDiagnostics;
            EMtoUDisplayTarget Display = EMtoUDisplayTarget::Hidden;
        };

        TWeakObjectPtr<AMtoULiveLinkActor> Actor;
        bool bHasView = false;
        FKey CachedKey;
        FStatusView View;
    };

    /** True while the "Delete Preview" action can remove a usable Generated Preview. */
    static bool CanDeletePreview(TWeakObjectPtr<AMtoULiveLinkActor> Actor);

    /** The same garment comparison action invoked by the Details button. */
    static FReply HandleGarmentComparisonClicked(TWeakObjectPtr<AMtoULiveLinkActor> Actor);

    /**
     * Exact body of the Details "Refresh Preview" button click: scoped slow
     * task plus the public RefreshActor path with per-stage progress.
     * Named so automation executes the same code the button invokes.
     */
    static FReply HandleRefreshPreviewClicked(TWeakObjectPtr<AMtoULiveLinkActor> Actor);
};
