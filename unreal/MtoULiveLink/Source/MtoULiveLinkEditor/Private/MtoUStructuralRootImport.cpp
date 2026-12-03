// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUStructuralRootImport.h"

#include "Async/Async.h"
#include "Editor/EditorPerProjectUserSettings.h"
#include "Engine/SkeletalMesh.h"
#include "Factories/FbxSkeletalMeshImportData.h"
#include "FbxImporter.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "MtoUCharacterComposition.h"
#include "Rendering/SkeletalMeshLODImporterData.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#endif

namespace
{
constexpr int32 SourceReadChunkBytes = 1024 * 1024;

struct FStructuralRootSource
{
    TArray<FString, TInlineAllocator<3>> Paths;
    FMD5Hash FileHash;
    FName RootName;
    bool bConvertScene = false;
    bool bConvertSceneUnit = false;
};

using FImportEvidence = TOptional<FMtoUStructuralRootImportEvidence>;
TFuture<FImportEvidence> PendingRead;

TOptional<FStructuralRootSource> GetSource(TConstArrayView<const USkeletalMesh*> Meshes)
{
    FStructuralRootSource Source;
    for (const USkeletalMesh* Mesh : Meshes)
    {
        const auto* Import = Cast<UFbxSkeletalMeshImportData>(Mesh->GetAssetImportData());
        if (!Import || Import->bImportAsScene || Import->bUseT0AsRefPose || Import->bForceFrontXAxis
            || Import->LastImportContentType != FBXICT_All || Import->GetSourceData().SourceFiles.Num() != 1
            || !Import->ImportTranslation.IsZero() || !Import->ImportRotation.IsZero()
            || Import->ImportUniformScale != 1.0f)
        {
            return {};
        }
        const auto& File = Import->GetSourceData().SourceFiles[0];
        const FName Root = Mesh->GetRefSkeleton().GetBoneName(0);
        if (!File.FileHash.IsValid() || !FPaths::GetExtension(File.RelativeFilename).Equals(TEXT("fbx"), ESearchCase::IgnoreCase))
        {
            return {};
        }
        if (Source.FileHash.IsValid())
        {
            if (Source.FileHash != File.FileHash || Source.RootName != Root
                || Source.bConvertScene != Import->bConvertScene || Source.bConvertSceneUnit != Import->bConvertSceneUnit)
            {
                return {};
            }
            continue;
        }
        Source.FileHash = File.FileHash;
        Source.RootName = Root;
        Source.bConvertScene = Import->bConvertScene;
        Source.bConvertSceneUnit = Import->bConvertSceneUnit;
        // The asset import resolver looks relative to the package, the editor's
        // source folder, then the process base. Defer all disk access.
        if (FPaths::IsRelative(File.RelativeFilename))
        {
            FString PackageFile;
            if (FPackageName::TryConvertLongPackageNameToFilename(Mesh->GetOutermost()->GetName(), PackageFile))
            {
                Source.Paths.AddUnique(FPaths::ConvertRelativePathToFull(FPaths::GetPath(PackageFile), File.RelativeFilename));
            }
            const FString& SourceFolder = GetDefault<UEditorPerProjectUserSettings>()->DataSourceFolder.Path;
            if (!SourceFolder.IsEmpty())
            {
                Source.Paths.AddUnique(FPaths::ConvertRelativePathToFull(SourceFolder, File.RelativeFilename));
            }
        }
        Source.Paths.AddUnique(FPaths::ConvertRelativePathToFull(File.RelativeFilename));
    }
    return Source.FileHash.IsValid() ? TOptional<FStructuralRootSource>(MoveTemp(Source)) : TOptional<FStructuralRootSource>();
}

TArray<uint8> ReadVerifiedFile(const FStructuralRootSource& Source, double Deadline)
{
    for (const FString& Path : Source.Paths)
    {
        if (FPlatformTime::Seconds() >= Deadline)
        {
            break;
        }
        TUniquePtr<FArchive> File(IFileManager::Get().CreateFileReader(*Path, FILEREAD_Silent));
        const int64 Size = File ? File->TotalSize() : 0;
        if (Size <= 0 || Size > MAX_int32)
        {
            continue;
        }
        TArray<uint8> Bytes;
        FMD5 Digest;
        while (Bytes.Num() < Size && FPlatformTime::Seconds() < Deadline)
        {
            const int32 Count = static_cast<int32>(FMath::Min<int64>(SourceReadChunkBytes, Size - Bytes.Num()));
            const int32 Offset = Bytes.AddUninitialized(Count);
            uint8* Chunk = Bytes.GetData() + Offset;
            File->Serialize(Chunk, Count);
            if (File->IsError())
            {
                break;
            }
            Digest.Update(Chunk, Count);
        }
        if (File->IsError() || Bytes.Num() != Size || FPlatformTime::Seconds() >= Deadline)
        {
            continue;
        }
        FMD5Hash Hash;
        Hash.Set(Digest);
        if (Hash == Source.FileHash)
        {
            return Bytes;
        }
    }
    return {};
}

// Give the SDK the verified bytes without reopening the path or writing a file.
class FVerifiedFbxStream final : public fbxsdk::FbxStream
{
public:
    FVerifiedFbxStream(TConstArrayView<uint8> InBytes, int InReaderId)
        : Bytes(InBytes), ReaderId(InReaderId)
    {
    }

    EState GetState() override { return State; }
    bool Open(void*) override { State = eOpen; Position = 0; return true; }
    bool Close() override { State = eClosed; Position = 0; return true; }
    bool Flush() override { return true; }
    int Write(const void*, int) override { return 0; }
    int GetReaderID() const override { return ReaderId; }
    int GetWriterID() const override { return -1; }
    long GetPosition() const override { return Position; }
    void SetPosition(long NewPosition) override { Seek(NewPosition, fbxsdk::FbxFile::eBegin); }
    int GetError() const override { return Error; }
    void ClearError() override { Error = 0; }

    int Read(void* Target, int Size) const override
    {
        const int32 Count = FMath::Clamp(Size, 0, Bytes.Num() - Position);
        if (Count > 0)
        {
            FMemory::Memcpy(Target, Bytes.GetData() + Position, Count);
            Position += Count;
        }
        return Count;
    }

    void Seek(const fbxsdk::FbxInt64& Offset, const fbxsdk::FbxFile::ESeekPos& Mode) override
    {
        const int64 Base = Mode == fbxsdk::FbxFile::eEnd ? Bytes.Num()
            : (Mode == fbxsdk::FbxFile::eCurrent ? Position : 0);
        if (Offset < -Base || Offset > Bytes.Num() - Base)
        {
            Error = 1;
            return;
        }
        Position = static_cast<int32>(Base + Offset);
    }

private:
    TConstArrayView<uint8> Bytes;
    int ReaderId;
    mutable int32 Position = 0;
    int Error = 0;
    EState State = eClosed;
};

FName ImportedBoneName(const fbxsdk::FbxNode& Node)
{
    FString Name = UTF8_TO_TCHAR(Node.GetName());
    int32 NamespaceEnd = INDEX_NONE;
    if (Name.FindLastChar(TEXT(':'), NamespaceEnd))
    {
        Name.RightChopInline(NamespaceEnd + 1, EAllowShrinking::No);
    }
    for (TCHAR Character : {TEXT('.'), TEXT(','), TEXT('/'), TEXT('`'), TEXT('%')})
    {
        Name.ReplaceCharInline(Character, TEXT('_'));
    }
    return FName(*FSkeletalMeshImportData::FixupBoneName(MoveTemp(Name)));
}

fbxsdk::FbxNode* FindSourceRoot(fbxsdk::FbxScene& Scene, FName RootName)
{
    fbxsdk::FbxNode* Root = nullptr;
    for (int32 NodeIndex = 0; NodeIndex < Scene.GetNodeCount(); ++NodeIndex)
    {
        fbxsdk::FbxNode* Node = Scene.GetNode(NodeIndex);
        if (ImportedBoneName(*Node) == RootName)
        {
            if (Root || !Node->GetSkeleton() || Node->GetParent() != Scene.GetRootNode())
            {
                return nullptr;
            }
            Root = Node;
        }
    }
    return Root;
}

bool ConvertMatrix(const fbxsdk::FbxAMatrix& Source, FMatrix& OutMatrix)
{
    for (int32 Row = 0; Row < 4; ++Row)
    {
        const fbxsdk::FbxVector4 Values = Source.GetRow(Row);
        for (int32 Column = 0; Column < 4; ++Column)
        {
            if (!FMath::IsFinite(Values[Column]))
            {
                return false;
            }
        }
    }
    OutMatrix = UnFbx::FFbxDataConverter::ConvertMatrix(Source);
    return true;
}

FImportEvidence ReadSource(FStructuralRootSource Source, double Deadline)
{
    using namespace fbxsdk;
    const TArray<uint8> Bytes = ReadVerifiedFile(Source, Deadline);
    if (Bytes.IsEmpty() || FPlatformTime::Seconds() >= Deadline)
    {
        return {};
    }
    FbxManager* Manager = FbxManager::Create();
    if (!Manager)
    {
        return {};
    }
    FVerifiedFbxStream Stream(Bytes, Manager->GetIOPluginRegistry()->GetNativeReaderFormat());
    ON_SCOPE_EXIT { Manager->Destroy(); };
    FbxIOSettings* Settings = FbxIOSettings::Create(Manager, IOSROOT);
    Manager->SetIOSettings(Settings);
    Settings->SetBoolProp(IMP_FBX_MATERIAL, false);
    Settings->SetBoolProp(IMP_FBX_TEXTURE, false);
    Settings->SetBoolProp(IMP_FBX_EXTRACT_EMBEDDED_DATA, false);
    FbxImporter* Reader = FbxImporter::Create(Manager, "");
    FbxScene* Scene = FbxScene::Create(Manager, "");
    if (!Reader->Initialize(&Stream, nullptr, -1, Settings))
    {
        return {};
    }
    Reader->SetProgressCallback([](void* End, float, const char*)
    {
        return FPlatformTime::Seconds() < *static_cast<double*>(End);
    }, &Deadline);
    if (!Reader->Import(Scene) || FPlatformTime::Seconds() >= Deadline || Scene->GetSrcObjectCount<FbxAnimStack>() != 1)
    {
        return {};
    }
    if (Source.bConvertScene)
    {
        const FbxAxisSystem ImportAxes(FbxAxisSystem::eZAxis,
            static_cast<FbxAxisSystem::EFrontVector>(-FbxAxisSystem::eParityOdd), FbxAxisSystem::eRightHanded);
        if (ImportAxes != Scene->GetGlobalSettings().GetAxisSystem())
        {
            FbxRootNodeUtility::RemoveAllFbxRoots(Scene);
            ImportAxes.ConvertScene(Scene);
        }
    }
    if (Source.bConvertSceneUnit && Scene->GetGlobalSettings().GetSystemUnit() != FbxSystemUnit::cm)
    {
        FbxSystemUnit::cm.ConvertScene(Scene);
    }
    FbxNode* Root = FindSourceRoot(*Scene, Source.RootName);
    if (!Root || FPlatformTime::Seconds() >= Deadline)
    {
        return {};
    }
    FbxAnimStack* Stack = Scene->GetSrcObject<FbxAnimStack>(0);
    FbxAnimLayer* BaseLayer = Stack->GetMember<FbxAnimLayer>(0);
    const auto HasRootCurves = [Root](FbxAnimLayer* Layer)
    {
        return Root->LclTranslation.GetCurveNode(Layer) || Root->LclRotation.GetCurveNode(Layer)
            || Root->LclScaling.GetCurveNode(Layer);
    };
    if (!BaseLayer || !HasRootCurves(BaseLayer))
    {
        return {};
    }
    for (int32 LayerIndex = 1; LayerIndex < Stack->GetMemberCount<FbxAnimLayer>(); ++LayerIndex)
    {
        FbxAnimLayer* Layer = Stack->GetMember<FbxAnimLayer>(LayerIndex);
        if (Layer->Solo.Get() || HasRootCurves(Layer))
        {
            return {};
        }
    }

    FMtoUStructuralRootImportEvidence Evidence;
    for (int32 PoseIndex = 0; PoseIndex < Scene->GetPoseCount(); ++PoseIndex)
    {
        const FbxPose* Pose = Scene->GetPose(PoseIndex);
        const int32 RootIndex = Pose->Find(Root);
        if (!Pose->IsBindPose() || RootIndex < 0)
        {
            continue;
        }
        if (Pose->IsLocalMatrix(RootIndex))
        {
            return {};
        }
        FbxAMatrix SavedBind;
        for (int32 Row = 0; Row < 4; ++Row)
        {
            SavedBind.SetRow(Row, Pose->GetMatrix(RootIndex).GetRow(Row));
        }
        if (!ConvertMatrix(SavedBind, Evidence.SavedBindPoses.AddDefaulted_GetRef()))
        {
            return {};
        }
    }
    Scene->SetCurrentAnimationStack(Stack);
    Scene->GetAnimationEvaluator()->Reset();
    if (Evidence.SavedBindPoses.IsEmpty()
        || !ConvertMatrix(Root->EvaluateGlobalTransform(), Evidence.DefaultPose)
        || !ConvertMatrix(Root->EvaluateGlobalTransform(Stack->GetLocalTimeSpan().GetStart()), Evidence.AnimationStart))
    {
        return {};
    }
    return Evidence;
}

bool ReadEvidence(TConstArrayView<const USkeletalMesh*> Meshes, double Deadline,
    FMtoUStructuralRootImportEvidence& OutEvidence)
{
    if (FPlatformTime::Seconds() >= Deadline || (PendingRead.IsValid() && !PendingRead.IsReady()))
    {
        return false;
    }
    TOptional<FStructuralRootSource> Source = GetSource(Meshes);
    if (!Source)
    {
        return false;
    }
    PendingRead = Async(EAsyncExecution::ThreadPool, [Source = MoveTemp(*Source), Deadline]() mutable
    {
        return ReadSource(MoveTemp(Source), Deadline);
    });
    const double Remaining = Deadline - FPlatformTime::Seconds();
    if (Remaining <= 0.0 || !PendingRead.WaitFor(FTimespan::FromSeconds(Remaining))
        || FPlatformTime::Seconds() >= Deadline)
    {
        return false;
    }
    FImportEvidence Evidence = PendingRead.Consume();
    if (!Evidence)
    {
        return false;
    }
    OutEvidence = MoveTemp(*Evidence);
    return true;
}
}

void MtoUStructuralRootImport::InstallReader()
{
    MtoUSetStructuralRootEvidenceReader(&ReadEvidence);
}

void MtoUStructuralRootImport::UninstallReader()
{
    MtoUSetStructuralRootEvidenceReader(nullptr);
    if (PendingRead.IsValid())
    {
        PendingRead.Consume();
    }
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUStructuralRootSourceFileTest,
    "MtoULiveLink.Editor.StructuralRootSourceFile",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUStructuralRootSourceFileTest::RunTest(const FString& Parameters)
{
    (void)Parameters;
    using namespace fbxsdk;
    const FString Path = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("RootEvidence"), TEXT(".fbx"));
    ON_SCOPE_EXIT { IFileManager::Get().Delete(*Path); };
    {
        FbxManager* Manager = FbxManager::Create();
        ON_SCOPE_EXIT { Manager->Destroy(); };
        FbxIOSettings* Settings = FbxIOSettings::Create(Manager, IOSROOT);
        Manager->SetIOSettings(Settings);
        FbxScene* Scene = FbxScene::Create(Manager, "Test scene");
        FbxNode* Root = FbxNode::Create(Scene, "Fixture:ExportRoot");
        FbxSkeleton* Skeleton = FbxSkeleton::Create(Scene, "Test skeleton");
        Skeleton->SetSkeletonType(FbxSkeleton::eRoot);
        Root->SetNodeAttribute(Skeleton);
        Scene->GetRootNode()->AddChild(Root);
        Root->LclTranslation.Set(FbxDouble3(18.0, -6.0, 21.0));
        FbxPose* Pose = FbxPose::Create(Scene, "Original bind");
        Pose->SetIsBindPose(true);
        const FbxMatrix BindPose;
        Pose->Add(Root, BindPose);
        Scene->AddPose(Pose);
        FbxAnimStack* Stack = FbxAnimStack::Create(Scene, "Original motion");
        FbxAnimLayer* Layer = FbxAnimLayer::Create(Scene, "Base");
        Stack->AddMember(Layer);
        FbxAnimCurve* Curve = Root->LclTranslation.GetCurve(Layer, FBXSDK_CURVENODE_COMPONENT_X, true);
        FbxTime Zero;
        Zero.SetSecondDouble(0.0);
        Curve->KeyModifyBegin();
        Curve->KeySetValue(Curve->KeyAdd(Zero), 18.0f);
        Curve->KeyModifyEnd();
        FbxExporter* Writer = FbxExporter::Create(Manager, "");
        if (!TestTrue(TEXT("a source with a saved bind and an animated root is written"),
                Writer->Initialize(TCHAR_TO_UTF8(*Path), -1, Settings) && Writer->Export(Scene)))
        {
            return false;
        }
    }
    // Pad the valid FBX after its footer so this check exercises a large input
    // without generating a large scene or keeping a fixture under version control.
    {
        TUniquePtr<FArchive> File(IFileManager::Get().CreateFileWriter(*Path, FILEWRITE_Append));
        if (!TestNotNull(TEXT("the synthetic FBX can be extended"), File.Get()))
        {
            return false;
        }
        TArray<uint8> Padding;
        Padding.SetNumZeroed(SourceReadChunkBytes);
        for (int32 Index = 0; Index < 17; ++Index)
        {
            File->Serialize(Padding.GetData(), Padding.Num());
        }
        if (!TestTrue(TEXT("the extended synthetic FBX is saved"), File->Close()))
        {
            return false;
        }
    }
    FStructuralRootSource Source;
    Source.Paths.Add(Path);
    Source.RootName = TEXT("ExportRoot");
    Source.FileHash = FMD5Hash::HashFile(*Path);
    const double Deadline = FPlatformTime::Seconds() + 3.0;
    const FImportEvidence Evidence = ReadSource(Source, Deadline);
    if (!TestTrue(TEXT("the verified source over 16 MiB supplies evidence"), Evidence.IsSet()))
    {
        return false;
    }
    TestTrue(TEXT("the original global bind is read independently of the evaluated motion"),
        Evidence->SavedBindPoses.Num() == 1 && Evidence->SavedBindPoses[0].Equals(FMatrix::Identity, 1.0e-5)
        && Evidence->DefaultPose.GetOrigin().Equals(FVector(18.0, 6.0, 21.0), 1.0e-5)
        && Evidence->DefaultPose.Equals(Evidence->AnimationStart, 1.0e-5));

    {
        TUniquePtr<FArchive> File(IFileManager::Get().CreateFileWriter(*Path, FILEWRITE_Append));
        if (!TestNotNull(TEXT("the source can be changed after recording its digest"), File.Get()))
        {
            return false;
        }
        uint8 Byte = 1;
        File->Serialize(&Byte, 1);
    }
    TestFalse(TEXT("a source changed after import provides no evidence"),
        ReadSource(Source, FPlatformTime::Seconds() + 3.0).IsSet());
    return true;
}
#endif
