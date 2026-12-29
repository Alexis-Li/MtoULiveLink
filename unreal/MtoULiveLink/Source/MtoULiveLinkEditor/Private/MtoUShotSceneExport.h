// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#pragma once

#include "CoreMinimal.h"

class AActor;
class UWorld;

struct FMtoUShotSceneActor
{
    TWeakObjectPtr<AActor> Actor;
    FString Label;
    FString LevelPath;
    FString FolderPath;
    int64 TriangleCount = 0;
};

namespace MtoUShotSceneExport
{
/** List geometry in the loaded levels of the editor world. Child Actor components belong to their owner. */
TArray<FMtoUShotSceneActor> Gather(const UWorld& World);

/** Export the chosen actors through Unreal's selected FBX exporter. */
bool Write(UWorld& World, TArrayView<const FMtoUShotSceneActor> Actors, const FString& Filename, FString& OutDetail);
}