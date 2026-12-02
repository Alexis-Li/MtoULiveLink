// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
using UnrealBuildTool;

public class MtoULiveLinkEditor : ModuleRules
{
    public MtoULiveLinkEditor(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PublicDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject", "Json", "MtoULiveLink" });
        PrivateDependencyModuleNames.AddRange(new[]
        {
            "ApplicationCore", "AssetRegistry", "CinematicCamera", "DesktopPlatform", "DynamicMesh", "EditorFramework", "Engine", "GeometryCore", "GeometryFramework",
            "GeometryScriptingCore", "ImageCore", "InputCore", "Json", "Landscape", "LevelSequence", "LevelSequenceEditor", "LiveLinkAnimationCore", "LiveLinkInterface", "MainFrame", "MeshDescription",
            "MovieScene", "MovieSceneTracks", "Projects", "PropertyEditor", "RenderCore", "Sequencer", "SkeletalMeshDescription", "Slate", "SlateCore", "Sockets",
            "StaticMeshDescription", "ToolMenus", "TypedElementFramework", "TypedElementRuntime", "UMG", "UniversalObjectLocator", "UnrealEd", "WorkspaceMenuStructure"
        });
        // Editor automation drives an isolated Runtime source for integration tests.
        // Editor production code uses the Runtime public headers.
        PrivateIncludePaths.Add(ModuleDirectory + "/../MtoULiveLink/Private");
        AddEngineThirdPartyPrivateStaticDependencies(Target, "OpenSSL", "FBX");
    }
}
