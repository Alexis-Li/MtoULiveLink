// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoUShotPackage.h"

#include "Algo/Reverse.h"
#include "HAL/PlatformFileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "MtoUShotPackageCorpus.inl"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUShotPackageConformanceTest,
    "MtoULiveLinkEditor.ShotPackage.ConformanceCorpus",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotPackageConformanceTest::RunTest(const FString& Parameters)
{
    for (const FMtoUShotPackageCorpusCase& Case : GMtoUShotPackageCorpus)
    {
        const FString CaseId = UTF8_TO_TCHAR(Case.Id);
        const FString Json = UTF8_TO_TCHAR(Case.Json);
        const bool bAccepted = Case.ErrorCode == nullptr;
        FMtoUShotPackageData Data;
        FMtoUShotPackageError Error;
        if (!TestEqual(CaseId + TEXT(" acceptance"), FMtoUShotPackage::Parse(Json, Data, Error), bAccepted))
        {
            AddInfo(CaseId + TEXT(" parser reported ") + Error.Code + TEXT(" ") + Error.Detail);
            continue;
        }
        if (!bAccepted)
        {
            TestEqual(CaseId + TEXT(" category"), Error.Code, FString(UTF8_TO_TCHAR(Case.ErrorCode)));
            continue;
        }
        FString RoundTrip;
        FMtoUShotPackageData Reloaded;
        if (TestTrue(CaseId + TEXT(" serializes"), FMtoUShotPackage::Serialize(Data, RoundTrip, Error))
            && TestTrue(CaseId + TEXT(" serialized manifest parses"), FMtoUShotPackage::Parse(RoundTrip, Reloaded, Error)))
        {
            TestEqual(CaseId + TEXT(" matches the independent corpus fingerprint"),
                Reloaded.Source.ShotsDigest, Data.Source.ShotsDigest);
            TestEqual(CaseId + TEXT(" retains the display frames"), Reloaded.Frames.Num(), Data.Frames.Num());
        }
        else
        {
            AddInfo(Error.Code + TEXT(" ") + Error.Detail);
        }
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUShotPackageDigestTest,
    "MtoULiveLinkEditor.ShotPackage.ContentDigest",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotPackageDigestTest::RunTest(const FString& Parameters)
{
    FMtoUShotPackageData Data;
    FMtoUShotPackageError Error;
    if (!FMtoUShotPackage::Parse(UTF8_TO_TCHAR(GMtoUShotPackageCorpus[0].Json), Data, Error))
    {
        AddError(Error.Code + TEXT(" ") + Error.Detail);
        return false;
    }

    FString Serialized;
    FMtoUShotPackageData Updated;
    const auto SerializeAndParse = [&]()
    {
        if (!FMtoUShotPackage::Serialize(Data, Serialized, Error)
            || !FMtoUShotPackage::Parse(Serialized, Updated, Error))
        {
            AddError(Error.Code + TEXT(" ") + Error.Detail);
            return false;
        }
        return true;
    };
    Data.Source.ExportedAt = TEXT("2030-01-01T00:00:00Z");
    Data.Source.PluginVersion = TEXT("99.1.0");
    Algo::Reverse(Data.Shots);
    if (!SerializeAndParse())
    {
        return false;
    }
    TestEqual(TEXT("export metadata and list order preserve the source fingerprint"),
        Updated.Source.ShotsDigest, Data.Source.ShotsDigest);

    Data.Frames[0].Camera.FocalLengthMm += 2.0;
    if (!SerializeAndParse())
    {
        return false;
    }
    TestNotEqual(TEXT("camera changes update the source fingerprint"), Updated.Source.ShotsDigest, Data.Source.ShotsDigest);
    TestEqual(TEXT("the unaffected shot still has the same fingerprint"),
        Updated.Shots[0].ContentDigest, Data.Shots[0].ContentDigest);
    TestNotEqual(TEXT("the affected shot has a different fingerprint"),
        Updated.Shots[1].ContentDigest, Data.Shots[1].ContentDigest);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUShotPackageWriteTest,
    "MtoULiveLinkEditor.ShotPackage.Write",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUShotPackageWriteTest::RunTest(const FString& Parameters)
{
    FMtoUShotPackageData Data;
    FMtoUShotPackageError Error;
    if (!FMtoUShotPackage::Parse(UTF8_TO_TCHAR(GMtoUShotPackageCorpus[0].Json), Data, Error))
    {
        AddError(Error.Code + TEXT(" ") + Error.Detail);
        return false;
    }

    IPlatformFile& Files = FPlatformFileManager::Get().GetPlatformFile();
    const FString Directory = FPaths::ProjectSavedDir() / TEXT("Automation") / FGuid::NewGuid().ToString();
    if (!TestTrue(TEXT("create isolated output directory"), Files.CreateDirectoryTree(*Directory)))
    {
        return false;
    }
    ON_SCOPE_EXIT { Files.DeleteDirectoryRecursively(*Directory); };
    const FString Manifest = Directory / TEXT("shot_package.json");
    const FString Scene = Directory / TEXT("scene.fbx");
    const FString Notes = Directory / TEXT("notes.txt");
    auto Read = [](const FString& Path)
    {
        FString Contents;
        FFileHelper::LoadFileToString(Contents, *Path);
        return Contents;
    };
    const auto CompleteFbx = [](const FString& File, FString&)
    {
        return FFileHelper::SaveStringToFile(TEXT("staged scene"), *File);
    };
    const auto NoFbx = [this](const FString&, FString&)
    {
        AddError(TEXT("camera-only export must not run the FBX writer"));
        return false;
    };

    TestTrue(TEXT("create unrelated text file"), FFileHelper::SaveStringToFile(TEXT("artist notes"), *Notes));
    TestTrue(TEXT("create unrelated reserved-name file"), FFileHelper::SaveStringToFile(TEXT("artist FBX"), *Scene));
    TestFalse(TEXT("refuses to claim an unrelated scene.fbx"), FMtoUShotPackage::Write(Directory, Data, NoFbx, Error));
    TestEqual(TEXT("unrelated scene stays intact"), Read(Scene), FString(TEXT("artist FBX")));
    TestFalse(TEXT("conflict publishes no manifest"), Files.FileExists(*Manifest));
    Files.DeleteFile(*Scene);

    TestTrue(TEXT("create unrelated reserved-name manifest"), FFileHelper::SaveStringToFile(TEXT("artist JSON"), *Manifest));
    TestFalse(TEXT("refuses to claim an unrelated manifest"), FMtoUShotPackage::Write(Directory, Data, NoFbx, Error));
    TestEqual(TEXT("unrelated manifest stays intact"), Read(Manifest), FString(TEXT("artist JSON")));
    Files.DeleteFile(*Manifest);

    Data.Scene = {true, 1, 100};
    if (!TestTrue(TEXT("writes the manifest and its staged scene"),
        FMtoUShotPackage::Write(Directory, Data, CompleteFbx, Error)))
    {
        AddInfo(Error.Code + TEXT(" ") + Error.Detail);
        return false;
    }
    const FString Original = Read(Manifest);
    FMtoUShotPackageData Published;
    TestTrue(TEXT("the published manifest parses"), FMtoUShotPackage::Parse(Original, Published, Error));
    TestTrue(TEXT("the published manifest includes a scene"), Published.Scene.bIncluded);
    TestEqual(TEXT("scene becomes visible under its fixed filename"), Read(Scene), FString(TEXT("staged scene")));

    Data.Source.ExportedAt = TEXT("2030-01-01T00:00:00Z");
    const auto PartialFbx = [](const FString& File, FString& Detail)
    {
        FFileHelper::SaveStringToFile(TEXT("partial stage"), *File);
        Detail = TEXT("fixture export failed");
        return false;
    };
    TestFalse(TEXT("a failed staged FBX rejects publication"), FMtoUShotPackage::Write(Directory, Data, PartialFbx, Error));
    TestEqual(TEXT("the FBX error is preserved"), Error.Code, FString(TEXT("SHOT_EXPORT_FBX_FAILED")));
    TestEqual(TEXT("the previous manifest stays intact"), Read(Manifest), Original);
    TestEqual(TEXT("the previous scene stays intact"), Read(Scene), FString(TEXT("staged scene")));

#if PLATFORM_WINDOWS
    TUniquePtr<IFileHandle> OpenManifest;
    const auto LockedManifest = [&](const FString& File, FString& Detail)
    {
        OpenManifest.Reset(Files.OpenRead(*Manifest));
        return OpenManifest.IsValid() && FFileHelper::SaveStringToFile(TEXT("new scene"), *File);
    };
    TestFalse(TEXT("a manifest held open prevents final publication"),
        FMtoUShotPackage::Write(Directory, Data, LockedManifest, Error));
    OpenManifest.Reset();
    TestEqual(TEXT("the manifest commit failed"), Error.Code, FString(TEXT("SHOT_EXPORT_PATH_UNWRITABLE")));
    TestEqual(TEXT("the previous manifest remains after commit failure"), Read(Manifest), Original);
    TestEqual(TEXT("the previous scene is restored after commit failure"), Read(Scene), FString(TEXT("staged scene")));
#endif

    FMtoUShotPackageData OtherSequence = Data;
    OtherSequence.Source.SequencePath += TEXT("_Other");
    TestFalse(TEXT("refuses to replace a package for a different sequence"),
        FMtoUShotPackage::Write(Directory, OtherSequence, CompleteFbx, Error));

    Data.Scene = {};
    TestTrue(TEXT("camera-only re-export publishes a new manifest"), FMtoUShotPackage::Write(Directory, Data, NoFbx, Error));
    TestTrue(TEXT("the updated manifest parses"), FMtoUShotPackage::Parse(Read(Manifest), Published, Error));
    TestFalse(TEXT("the updated manifest omits the scene"), Published.Scene.bIncluded);
    TestFalse(TEXT("camera-only re-export removes its previous scene"), Files.FileExists(*Scene));
    TestEqual(TEXT("artist notes still intact"), Read(Notes), FString(TEXT("artist notes")));
    int32 RemainingFiles = 0;
    Files.IterateDirectory(*Directory, [&RemainingFiles](const TCHAR*, bool)
    {
        ++RemainingFiles;
        return true;
    });
    TestEqual(TEXT("only the manifest and notes remain"), RemainingFiles, 2);
    return true;
}

#endif
