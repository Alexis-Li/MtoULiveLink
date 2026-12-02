// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"

class ISequencer;
class SWindow;

namespace MtoUShotExportWindow
{
TSharedRef<SWindow> Open(const TSharedPtr<ISequencer>& Sequencer);
void OpenFromPanel();
void Close();
void RegisterSequencerToolbar();
}