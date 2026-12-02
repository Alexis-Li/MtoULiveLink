// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "MtoULiveLinkActorDetails.h"
#include "MtoUPanelState.h"

struct FMtoUSetupCheckInput;
struct FMtoUShotPackageData;

struct FMtoUFormattedDiagnostic
{
    FString Code;
    FText Title;
    FText Explanation;
    FText NextStep;
    FString RawDetails;
    EMtoUDiagnosticSeverity Severity = EMtoUDiagnosticSeverity::None;

    FText FormatCodeAndTitle() const;
    FText FormatForDisplay() const;
};

FMtoUFormattedDiagnostic MtoUFormatDiagnostic(const FMtoUDiagnosticRecord& Record);
TArray<FString> MtoUKnownDiagnosticCodes();

struct FMtoUEditorActionDiagnostic
{
    FMtoUDiagnosticRecord ActiveRecord;
    FMtoUDiagnosticRecord LastRefusalRecord;
    uint64 Revision = 0;
};

void MtoURecordEditorActionDiagnostic(
    const FString& Code, const FString& RawDetails, EMtoUDiagnosticSeverity Severity = EMtoUDiagnosticSeverity::Error);
void MtoUDismissEditorActionDiagnostic();
void MtoUClearEditorActionDiagnostic();
const FMtoUEditorActionDiagnostic& MtoUGetLastEditorActionDiagnostic();
void MtoUReportEditorActionResult(bool bSucceeded, const FString& Code, const FString& RawDetails);

namespace MtoUDiagnostics
{
FText ShotExportSummary(const FMtoUShotPackageData& Package, const FString& Directory);
FText SessionConnection(const FMtoUPanelSessionView& Session);
FText TimeAuthority(const FMtoUTimeControlView& Time);
FText SessionObjects(const FMtoUPanelSessionView& Session);
FText ObjectRole(const FString& Id);
FText DisplayText(EMtoUDisplayTarget Target);
FText PreviewStageText(EMtoUPreviewBuildStage Stage);
FText RealtimePerformance(const TOptional<FMtoURealtimeMetrics>& Metrics);
FText CacheStateText(const FMtoUCachePlaybackView& View);
FText CacheSummaryText(const FMtoUCachePlaybackView& View);
bool ParseSeekSourceFrame(const FString& Input, int32& OutFrame);
FText LinkageStatusText(const FMtoULinkageView& View, const FMtoUTimeControlView& Time);
FText LinkageLagText(const FMtoULinkageView& View);
FText LinkageRestoreText(const FMtoULinkageView& View);
FText LinkageErrorText(const FMtoULinkageView& View);
/** Technical read-back for the clipboard report. */
FText LinkageDiagnosticsText(const FMtoULinkageView& View);
FText Current(const FMtoUPanelSessionView& Session, const FMtoUCachePlaybackView& Cache,
    const FMtoULinkageView& Linkage);
FMtoULiveLinkActorDetails::FStatusView BuildStatusView(
    const AMtoULiveLinkActor& Target, const FMtoUPreviewReadiness& Readiness,
    const FMtoUPanelSessionView& Session);
}

FString MtoUBuildFullDiagnosticsReport(const FMtoUSetupCheckInput& Input,
    const FMtoUCachePlaybackView& Cache, const FMtoULinkageView& Linkage,
    const TOptional<FMtoURealtimeMetrics>& Metrics);
FString MtoUBuildFullDiagnosticsReport(UWorld* World);
