// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"
#include "MtoUCharacterSpace.generated.h"

UENUM()
enum class EMtoUCharacterSpace : uint8
{
    LevelWorld,
    BindingOrigin
};
