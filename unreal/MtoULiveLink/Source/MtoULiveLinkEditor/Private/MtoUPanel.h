// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "Input/Reply.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "MtoUSetupCheck.h"
#endif

class SDockTab;
class SWidget;
class FSpawnTabArgs;

class FMtoUPanel
{
public:
    static const FName TabId;
    static void Register();
    static void Unregister();
    static void OpenPanel();
    static TSharedRef<SWidget> CreateWidget();
    static FReply EndPreview();

#if WITH_DEV_AUTOMATION_TESTS
    struct FTestState
    {
        FMtoUSetupCheckInput Inputs;
        FMtoUCachePlaybackView Cache;
        FMtoULinkageView Linkage;
        TOptional<FMtoURealtimeMetrics> Metrics;
    };
    static TSharedRef<SWidget> CreateWidgetForTesting(const TSharedRef<FTestState>& State);
    static void RefreshWidgetForTesting(SWidget& Widget);
#endif
};

