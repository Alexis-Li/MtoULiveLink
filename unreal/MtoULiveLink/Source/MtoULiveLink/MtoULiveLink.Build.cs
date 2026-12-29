// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
using UnrealBuildTool;

public class MtoULiveLink : ModuleRules
{
    public MtoULiveLink(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PublicDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject", "Engine", "Json" });
        PrivateDependencyModuleNames.AddRange(new[]
        {
            "Json", "Projects", "Sockets"
        });
        if (Target.bBuildEditor)
        {
            PrivateDependencyModuleNames.Add("UnrealEd");
            // Editor Automation builds skin-weight and Morph fixtures and reads rendered pixels.
            PrivateDependencyModuleNames.AddRange(new[]
            {
                "AnimationCore", "ImageCore", "MeshDescription", "RenderCore", "Renderer", "RHI",
                "SkeletalMeshDescription", "UMG"
            });
        }
    }
}
