// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "MtoUCachePlayback.h"
#include "MtoUSequenceFollow.h"
#include "MtoULiveLinkActor.h"
#include "MtoURealtimeMetrics.h"

enum class EMtoUListenerState : uint8
{
    Unavailable,
    Starting,
    Listening,
    Failed,
    Stopped,
};

enum class EMtoUSessionPhase : uint8
{
    Idle,
    Validating,
    Reconnecting,
    Connected,
    Ended,
    Error,
};

enum class EMtoUDiagnosticSeverity : uint8
{
    None,
    Info,
    Warning,
    Error,
};

struct MTOULIVELINK_API FMtoUDiagnosticRecord
{
    uint64 SessionId = 0;
    FString Code;
    FString RawMessage;
    FString RawDetails;
    EMtoUDiagnosticSeverity Severity = EMtoUDiagnosticSeverity::None;
    FString Source;

    bool IsEmpty() const { return Code.IsEmpty() && RawMessage.IsEmpty() && RawDetails.IsEmpty(); }
};

// Shared across panel snapshots so large negotiated name lists are not copied every tick.
struct MTOULIVELINK_API FMtoUExpressionCoverage
{
    int32 MayaCount = 0;
    int32 AcceptedCount = 0;
    TArray<FName> MayaOnly;
    TArray<FName> UnrealOnly;
};

struct MTOULIVELINK_API FMtoUSessionObjectSummary
{
    FString ObjectId;
    FString Workflow;
    TWeakObjectPtr<AMtoULiveLinkActor> Actor;
    FString ActorLabel;
    FString ActorPath;
    FString BindingName;
    EMtoUConnectionState ConnectionState = EMtoUConnectionState::Disconnected;
    EMtoUDisplayTarget DisplayTarget = EMtoUDisplayTarget::Hidden;
    TSharedPtr<const FMtoUExpressionCoverage> Expressions;
};

struct MTOULIVELINK_API FMtoUPanelSessionView
{
    bool bSourceActive = false;
    EMtoUListenerState ListenerState = EMtoUListenerState::Unavailable;
    uint16 Port = 0;
    FString ListenerErrorCode;
    FString ListenerRawError;
    EMtoUSessionPhase Phase = EMtoUSessionPhase::Idle;
    uint64 PrimarySessionId = 0;
    bool bConnected = false;
    bool bEverConnected = false;
    FMtoUTimeControlView TimeControl;
    TArray<FMtoUSessionObjectSummary> Objects;
    FMtoUDiagnosticRecord LastDiagnostic;
    FMtoUDiagnosticRecord LastConnectionRefusal;
    FMtoUDiagnosticRecord LastEndReason;
    FString UnrealPluginVersion;
    int32 ProtocolVersion = 0;
    FString MayaPluginVersion;
    uint64 DiagnosticRevision = 0;
};

/** Panel queries and commands. Game thread only. No actor selection is required. */
MTOULIVELINK_API FMtoUPanelSessionView MtoUGetPanelSessionView();
MTOULIVELINK_API TOptional<FMtoURealtimeMetrics> MtoUGetSessionRealtimeMetrics();
MTOULIVELINK_API FMtoUCachePlaybackView MtoUGetSessionCachePlaybackView();
MTOULIVELINK_API bool MtoUStartSessionCachedPlayback();
MTOULIVELINK_API bool MtoUPauseSessionCachedPlayback();
MTOULIVELINK_API bool MtoUResumeSessionCachedPlayback();
MTOULIVELINK_API bool MtoUStopSessionCachedPlayback();
MTOULIVELINK_API bool MtoUSeekSessionCachedPlayback(int32 SourceFrame);
MTOULIVELINK_API bool MtoUSetSessionCachedLoopEnabled(bool bEnabled);
MTOULIVELINK_API bool MtoURequestEndPreview(FString& OutError, FString& OutErrorCode);
