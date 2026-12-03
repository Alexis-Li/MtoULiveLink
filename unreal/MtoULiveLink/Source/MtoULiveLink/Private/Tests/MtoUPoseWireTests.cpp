// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#if WITH_DEV_AUTOMATION_TESTS

#include "MtoULiveLinkProtocol.h"
#include "MtoUPoseMath.h"
#include "MtoUPoseWire.h"

#include "Containers/StringConv.h"
#include "Dom/JsonObject.h"
#include "Misc/AutomationTest.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
#include "MtoUConformanceCorpus.inl"

FMtoUPoseRowIdentity ReadPoseRowIdentity(const FJsonObject& Row)
{
    return {static_cast<uint32>(Row.GetNumberField(TEXT("slot"))),
        static_cast<uint32>(Row.GetNumberField(TEXT("snapshot_revision"))),
        static_cast<uint32>(Row.GetNumberField(TEXT("bone_count"))),
        static_cast<uint32>(Row.GetNumberField(TEXT("curve_count")))};
}

void TestDecodedPose(FAutomationTestBase& Test, const FString& Id, const FMtoUPosePacket& Packet,
    const FMtoUDecodedPose& Pose, const FJsonObject& Expected)
{
    Test.TestEqual(Id + TEXT(" kind"), int32(Packet.Kind), int32(Expected.GetNumberField(TEXT("kind"))));
    Test.TestEqual(Id + TEXT(" session"), Packet.SessionId, int32(Expected.GetNumberField(TEXT("session_id"))));
    Test.TestEqual(Id + TEXT(" set"), Packet.SetRevision, int32(Expected.GetNumberField(TEXT("set_revision"))));
    Test.TestEqual(Id + TEXT(" space"), Packet.SpaceRevision, int32(Expected.GetNumberField(TEXT("space_revision"))));
    Test.TestTrue(Id + TEXT(" Maya frame is exact"), Packet.MayaFrame == Expected.GetNumberField(TEXT("maya_frame")));
    Test.TestTrue(Id + TEXT(" scene rate is exact"), Packet.SceneFps == Expected.GetNumberField(TEXT("scene_fps")));
    const TArray<TSharedPtr<FJsonValue>>& Rows = Expected.GetArrayField(TEXT("objects"));
    if (!Test.TestEqual(Id + TEXT(" decoded row count"), Pose.Rows.Num(), Rows.Num()))
    {
        return;
    }
    for (int32 Slot = 0; Slot < Rows.Num(); ++Slot)
    {
        const TSharedPtr<FJsonObject>& ExpectedRow = Rows[Slot]->AsObject();
        const FMtoUDecodedPoseRow& Row = Pose.Rows[Slot];
        Test.TestTrue(Id + TEXT(" row identity"), Packet.Rows[Slot].Identity == ReadPoseRowIdentity(*ExpectedRow));
        const TArray<TSharedPtr<FJsonValue>>& Matrices = ExpectedRow->GetArrayField(TEXT("matrices"));
        const TArray<TSharedPtr<FJsonValue>>& Curves = ExpectedRow->GetArrayField(TEXT("curves"));
        if (Test.TestEqual(Id + TEXT(" matrix count"), Row.Worlds.Num(), Matrices.Num()))
        {
            for (int32 Bone = 0; Bone < Matrices.Num(); ++Bone)
            {
                const TArray<TSharedPtr<FJsonValue>>& Matrix = Matrices[Bone]->AsArray();
                for (int32 Element = 0; Element < 16; ++Element)
                {
                    Test.TestTrue(Id + FString::Printf(TEXT(" slot %d matrix %d element %d"), Slot, Bone, Element),
                        Row.Worlds[Bone].M[Element / 4][Element % 4] == Matrix[Element]->AsNumber());
                }
            }
        }
        if (Test.TestEqual(Id + TEXT(" curve count"), Row.Curves.Num(), Curves.Num()))
        {
            for (int32 Curve = 0; Curve < Curves.Num(); ++Curve)
            {
                Test.TestTrue(Id + TEXT(" curve is exact"), Row.Curves[Curve] == float(Curves[Curve]->AsNumber()));
            }
        }
    }
    if (Packet.Kind == EMtoUPoseKind::Cache)
    {
        const TSharedPtr<FJsonObject>& Metadata = Expected.GetObjectField(TEXT("metadata"));
        Test.TestEqual(Id + TEXT(" upload"), Packet.UploadId, int32(Metadata->GetNumberField(TEXT("upload_id"))));
        Test.TestEqual(Id + TEXT(" index"), Packet.CacheIndex, uint32(Metadata->GetNumberField(TEXT("index"))));
    }
    else if (Packet.Kind == EMtoUPoseKind::Linkage)
    {
        const TSharedPtr<FJsonObject>& Metadata = Expected.GetObjectField(TEXT("metadata"));
        const TSharedPtr<FJsonObject>& Time = Metadata->GetObjectField(TEXT("time"));
        const FMtoULinkagePoseMetadata& Linkage = Packet.Linkage;
        Test.TestEqual(Id + TEXT(" mode"), Linkage.ModeRevision, int32(Metadata->GetNumberField(TEXT("mode_revision"))));
        Test.TestEqual(Id + TEXT(" eval"), Linkage.EvalId, Metadata->GetStringField(TEXT("eval_id")));
        Test.TestEqual(Id + TEXT(" transport serial"), Linkage.TransportSerial,
            int32(Metadata->GetNumberField(TEXT("transport_serial"))));
        Test.TestEqual(Id + TEXT(" sample serial"), Linkage.SampleSerial,
            int32(Metadata->GetNumberField(TEXT("sample_serial"))));
        Test.TestTrue(Id + TEXT(" display frame is exact"),
            Linkage.UeDisplayFrame == Time->GetNumberField(TEXT("ue_display_frame")));
        Test.TestTrue(Id + TEXT(" camera retained"), Linkage.Camera.IsValid());
        Test.TestTrue(Id + TEXT(" time retained"), Linkage.Time.IsValid()
            && Linkage.Time->GetNumberField(TEXT("maya_frame")) == Packet.MayaFrame);
    }
}

bool CheckSourceHierarchy(const FMtoUPosePacket& Packet, const FMtoUDecodedPose& Pose, FMtoUPoseRejection& OutRejection)
{
    // The shared wire vectors only use single roots and a single two-bone
    // hierarchy for the exact-zero versus 1e-12 parent comparison.
    for (int32 Slot = 0; Slot < Pose.Rows.Num(); ++Slot)
    {
        const FMtoUDecodedPoseRow& Row = Pose.Rows[Slot];
        TArray<int32> Parents;
        Parents.Init(0, Row.Worlds.Num());
        Parents[0] = INDEX_NONE;
        TArray<FTransform> Locals;
        FMtoUPoseMathFailure Failure;
        if (!MtoUPoseMath::BuildMayaLocalPose(Row.Worlds, Parents, Locals, Failure))
        {
            OutRejection = MtoUPoseWire::RejectPoseMath(Packet, Packet.Rows[Slot].Identity.Slot, Failure);
            return false;
        }
    }
    return true;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoUPoseWireCorpusTest, "MtoULiveLink.Protocol.PoseWireCorpus",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoUPoseWireCorpusTest::RunTest(const FString& Parameters)
{
    const FUTF8ToTCHAR Text(reinterpret_cast<const ANSICHAR*>(GMtoUConformanceCorpus),
        UE_ARRAY_COUNT(GMtoUConformanceCorpus));
    TSharedPtr<FJsonObject> Corpus;
    if (!TestTrue(TEXT("Shared corpus is valid JSON"),
        FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(
            FString::ConstructFromPtrSize(Text.Get(), Text.Length())), Corpus) && Corpus.IsValid()))
    {
        return false;
    }

    const TArray<TSharedPtr<FJsonValue>>* Cases = nullptr;
    if (!TestTrue(TEXT("Shared corpus includes binary pose cases"),
        Corpus->TryGetArrayField(TEXT("pose_wire_cases"), Cases) && !Cases->IsEmpty()))
    {
        return false;
    }

    for (const TSharedPtr<FJsonValue>& Case : *Cases)
    {
        const TSharedPtr<FJsonObject>& Record = Case->AsObject();
        const FString Id = Record->GetStringField(TEXT("id"));
        const FString Hex = Record->GetStringField(TEXT("wire_hex"));
        TArray<uint8> Wire;
        Wire.SetNumUninitialized(Hex.Len() / 2);
        if (!TestEqual(Id + TEXT(" complete hex"), HexToBytes(Hex, Wire.GetData()), Wire.Num()))
        {
            continue;
        }

        const TSharedPtr<FJsonObject>& State = Record->GetObjectField(TEXT("state"));
        FMtoUPoseIntake Intake;
        Intake.SessionId = int32(State->GetNumberField(TEXT("session_id")));
        Intake.SetRevision = int32(State->GetNumberField(TEXT("set_revision")));
        Intake.SpaceRevision = int32(State->GetNumberField(TEXT("space_revision")));
        double RejectedUploadId = 0.0;
        State->TryGetNumberField(TEXT("rejected_cache_upload_id"), RejectedUploadId);
        Intake.RejectedCacheUploadId = int32(RejectedUploadId);
        TArray<FMtoUPoseRowIdentity, TInlineAllocator<2>> Identities;
        for (const TSharedPtr<FJsonValue>& Object : State->GetArrayField(TEXT("objects")))
        {
            Identities.Add(ReadPoseRowIdentity(*Object->AsObject()));
        }
        Intake.Objects = Identities;

        FString EvalId;
        const TSharedPtr<FJsonObject>* Linkage = nullptr;
        if (State->TryGetObjectField(TEXT("linkage"), Linkage))
        {
            Intake.bLinkageNegotiated = true;
            Intake.bLinkageActive = (*Linkage)->GetBoolField(TEXT("active"));
            Intake.bModeTransitioning = (*Linkage)->GetBoolField(TEXT("transitioning"));
            Intake.ModeRevision = int32((*Linkage)->GetNumberField(TEXT("mode_revision")));
            EvalId = (*Linkage)->GetStringField(TEXT("eval_id"));
            Intake.IssuedEvalId = &EvalId;
        }
        FMtoUPoseCacheIntake Cache;
        const TSharedPtr<FJsonObject>* CacheState = nullptr;
        if (State->TryGetObjectField(TEXT("cache"), CacheState))
        {
            Intake.bCacheNegotiated = true;
            Cache.UploadId = int32((*CacheState)->GetNumberField(TEXT("upload_id")));
            Cache.NextIndex = uint32((*CacheState)->GetNumberField(TEXT("next_index")));
            Cache.FrameCount = uint32((*CacheState)->GetNumberField(TEXT("frame_count")));
            Cache.StartFrame = int32((*CacheState)->GetNumberField(TEXT("start_frame")));
            Cache.SceneFps = (*CacheState)->GetNumberField(TEXT("scene_fps"));
            Cache.PayloadSize = int64((*CacheState)->GetNumberField(TEXT("payload_size")));
            Cache.ReceivedPayloadBytes = int64((*CacheState)->GetNumberField(TEXT("received_payload_bytes")));
            Intake.Cache = &Cache;
        }

        const TSharedPtr<FJsonObject>& Expected = Record->GetObjectField(TEXT("expected"));
        bool bEof = false;
        Record->TryGetBoolField(TEXT("eof"), bEof);
        bool bAccepted = false;
        int32 MessageCount = 0;
        FMtoUPoseRejection Rejection;
        FMtoUFrameDecoder Decoder;
        const auto Drain = [&]()
        {
            for (;;)
            {
                TArray<uint8> Payload;
                FString Error;
                const EMtoUDecodeResult Result = Decoder.Pop(Payload, Error);
                if (Result == EMtoUDecodeResult::NeedMore)
                {
                    return true;
                }
                FMtoUPosePacket Packet;
                if (Result == EMtoUDecodeResult::Error || !MtoUPoseWire::Inspect(Payload, Packet, Error))
                {
                    Rejection.Code = TEXT("INVALID_MESSAGE");
                    Rejection.Detail = MoveTemp(Error);
                    Rejection.bClose = true;
                    Rejection.bDiscardUpload = Intake.Cache != nullptr;
                    return false;
                }

                ++MessageCount;
                FMtoUDecodedPose Pose;
                bAccepted = MtoUPoseWire::ValidateIdentity(Packet, Intake, Rejection)
                    && MtoUPoseWire::Decode(Payload, Packet, Pose, Rejection)
                    && CheckSourceHierarchy(Packet, Pose, Rejection);
                const TSharedPtr<FJsonObject>* Decoded = nullptr;
                if (bAccepted && Expected->TryGetObjectField(TEXT("decoded"), Decoded))
                {
                    TestDecodedPose(*this, Id, Packet, Pose, **Decoded);
                    if (Packet.Kind == EMtoUPoseKind::Cache && Packet.CacheIndex == 0)
                    {
                        FMtoUPoseIntake AfterRefusedBegin = Intake;
                        AfterRefusedBegin.Cache = nullptr;
                        AfterRefusedBegin.RejectedCacheUploadId = Packet.UploadId;
                        FMtoUPoseRejection AfterRefusal;
                        TestFalse(Id + TEXT(" late frame from a refused begin is not admitted"),
                            MtoUPoseWire::ValidateIdentity(Packet, AfterRefusedBegin, AfterRefusal));
                        TestTrue(Id + TEXT(" late frame from a refused begin is silent"),
                            !AfterRefusal.Code && !AfterRefusal.bClose && !AfterRefusal.bDiscardUpload);
                    }
                }
                if (!bAccepted)
                {
                    TestTrue(Id + TEXT(" rejected pose exposes no application"),
                        !Rejection.Code || !Rejection.Detail.IsEmpty());
                    return false;
                }
            }
        };

        const TArray<TSharedPtr<FJsonValue>>* Chunks = nullptr;
        int32 Offset = 0;
        bool bContinue = true;
        if (Record->TryGetArrayField(TEXT("chunk_sizes"), Chunks))
        {
            for (const TSharedPtr<FJsonValue>& Chunk : *Chunks)
            {
                const int32 Size = int32(Chunk->AsNumber());
                Decoder.Append(Wire.GetData() + Offset, Size);
                Offset += Size;
                if (!(bContinue = Drain()))
                {
                    break;
                }
            }
        }
        if (bContinue && Offset < Wire.Num())
        {
            Decoder.Append(Wire.GetData() + Offset, Wire.Num() - Offset);
            bContinue = Drain();
        }
        if (bContinue && bEof && Decoder.HasBufferedBytes())
        {
            Rejection.Code = TEXT("INVALID_MESSAGE");
            Rejection.bClose = true;
            Rejection.bDiscardUpload = Intake.Cache != nullptr;
        }

        TestEqual(Id + TEXT(" accepted"), bAccepted, Expected->GetBoolField(TEXT("accepted")));
        TestEqual(Id + TEXT(" close"), Rejection.bClose, Expected->GetBoolField(TEXT("close")));
        const FString ExpectedUpload = Expected->GetStringField(TEXT("upload"));
        const TCHAR* Upload = Intake.Cache ? (Rejection.bDiscardUpload ? TEXT("discarded") : TEXT("receiving"))
            : TEXT("none");
        TestEqual(Id + TEXT(" upload outcome"), FString(Upload), ExpectedUpload);
        FString ExpectedCode;
        Expected->TryGetStringField(TEXT("error_code"), ExpectedCode);
        TestEqual(Id + TEXT(" code"), FString(Rejection.Code ? Rejection.Code : TEXT("")), ExpectedCode);
        FString ExpectedKind;
        if (Expected->TryGetStringField(TEXT("kind"), ExpectedKind))
        {
            TestEqual(Id + TEXT(" error kind"), Rejection.bScheduling, ExpectedKind == TEXT("scheduling"));
        }
        double ReplyCount = 0;
        if (Expected->TryGetNumberField(TEXT("replies"), ReplyCount))
        {
            TestEqual(Id + TEXT(" reply count"), Rejection.Code ? 1 : 0, int32(ReplyCount));
        }
        FString ExpectedEval;
        Expected->TryGetStringField(TEXT("eval_id"), ExpectedEval);
        TestEqual(Id + TEXT(" reply eval id"), Rejection.EvalId, ExpectedEval);
        double ExpectedSample = INDEX_NONE;
        Expected->TryGetNumberField(TEXT("sample_serial"), ExpectedSample);
        TestEqual(Id + TEXT(" reply sample id"), Rejection.SampleSerial, int32(ExpectedSample));
        double ExpectedUploadId = 0.0;
        Expected->TryGetNumberField(TEXT("upload_id"), ExpectedUploadId);
        TestEqual(Id + TEXT(" reply upload id"), Rejection.UploadId, int32(ExpectedUploadId));
        double ExpectedPacketCount = 0;
        if (Expected->TryGetNumberField(TEXT("message_count"), ExpectedPacketCount))
        {
            TestEqual(Id + TEXT(" framing count"), MessageCount, int32(ExpectedPacketCount));
        }
        const TSharedPtr<FJsonObject>* ValueAt = nullptr;
        if (Expected->TryGetObjectField(TEXT("value_at"), ValueAt))
        {
            const int32 Slot = int32((*ValueAt)->GetNumberField(TEXT("slot")));
            double Index = 0;
            const TCHAR* Kind = (*ValueAt)->TryGetNumberField(TEXT("matrix"), Index) ? TEXT("matrix") : TEXT("curve");
            (*ValueAt)->TryGetNumberField(Kind, Index);
            TestTrue(Id + TEXT(" rejection locates corrupt value"), Rejection.Detail.Contains(FString::Printf(
                TEXT("slot %d %s %d"), Slot, Kind, int32(Index))));
        }
    }

    AddInfo(FString::Printf(TEXT("Validated %d shared binary pose cases."), Cases->Num()));
    return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMtoULinkagePoseIdentityTest, "MtoULiveLink.Protocol.LinkagePoseIdentity",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMtoULinkagePoseIdentityTest::RunTest(const FString& Parameters)
{
    const auto InspectWire = [this](const TCHAR* Mode, const TCHAR* Transport, const TCHAR* Sample,
        FMtoUPosePacket& Packet)
    {
        // Keep the raw JSON spelling and send it through the actual binary framing and metadata reader.
        const FString Metadata = FString::Printf(TEXT(R"JSON({"mode_revision":%s,"transport_serial":%s,"sample_serial":%s,"eval_id":"evalA","camera":{"fov":45.5},"time":{"maya_frame":1.0,"ue_display_frame":2e0}})JSON"),
            Mode, Transport, Sample);
        const FTCHARToUTF8 Json(*Metadata);
        const uint8 Header[] = {
            'M', '2', 'U', 'P', 1, 3, 1, 0,
            1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, uint8(Json.Length()), 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0xF0, 0x3F, 0, 0, 0, 0, 0, 0, 0x3E, 0x40,
        };
        const uint8 RowHeader[] = {0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
        uint8 Matrix[128] = {};
        for (int32 Axis = 0; Axis < 4; ++Axis)
        {
            Matrix[Axis * 40 + 6] = 0xF0;
            Matrix[Axis * 40 + 7] = 0x3F;
        }
        const int32 Size = sizeof(Header) + Json.Length() + sizeof(RowHeader) + sizeof(Matrix);
        const uint8 Prefix[] = {0, 0, 0, 0, 0, 0, uint8(Size >> 8), uint8(Size)};
        FMtoUFrameDecoder Decoder;
        Decoder.Append(Prefix, sizeof(Prefix));
        Decoder.Append(Header, sizeof(Header));
        Decoder.Append(reinterpret_cast<const uint8*>(Json.Get()), Json.Length());
        Decoder.Append(RowHeader, sizeof(RowHeader));
        Decoder.Append(Matrix, sizeof(Matrix));
        TArray<uint8> Payload;
        FString Error;
        return TestTrue(TEXT("Extract complete binary linkage payload"),
            Decoder.Pop(Payload, Error) == EMtoUDecodeResult::Message)
            && MtoUPoseWire::Inspect(Payload, Packet, Error);
    };

    const TCHAR* Fields[] = {TEXT("mode_revision"), TEXT("transport_serial"), TEXT("sample_serial")};
    const struct
    {
        const TCHAR* Token;
        bool bModeAccepted;
        bool bSerialAccepted;
    } Cases[] = {
        {TEXT("1"), true, true},
        {TEXT("0"), false, true},
        {TEXT("-0"), false, true},
        {TEXT("2147483647"), true, true},
        {TEXT("1.0"), false, false},
        {TEXT("1e0"), false, false},
        {TEXT("1E+0"), false, false},
        {TEXT("-1"), false, false},
        {TEXT("2147483648"), false, false},
        {TEXT("true"), false, false},
        {TEXT("\"1\""), false, false},
    };
    for (int32 Field = 0; Field < UE_ARRAY_COUNT(Fields); ++Field)
    {
        for (const auto& Case : Cases)
        {
            const TCHAR* Values[] = {TEXT("1"), TEXT("1"), TEXT("1")};
            Values[Field] = Case.Token;
            FMtoUPosePacket Packet;
            TestEqual(FString::Printf(TEXT("%s accepts raw token %s"), Fields[Field], Case.Token),
                InspectWire(Values[0], Values[1], Values[2], Packet),
                Field == 0 ? Case.bModeAccepted : Case.bSerialAccepted);
        }
    }

    FMtoUPosePacket Packet;
    if (TestTrue(TEXT("Inspect the packet whose evaluation differs only by case"),
        InspectWire(TEXT("1"), TEXT("1"), TEXT("7"), Packet)))
    {
        const FMtoUPoseRowIdentity Rows[] = {{0, 1, 1, 0}};
        const FString EvalId = TEXT("EvalA");
        FMtoUPoseIntake Intake;
        Intake.SessionId = Intake.SetRevision = Intake.SpaceRevision = Intake.ModeRevision = 1;
        Intake.Objects = Rows;
        Intake.bLinkageNegotiated = Intake.bLinkageActive = true;
        Intake.IssuedEvalId = &EvalId;
        FMtoUPoseRejection Rejection;
        TestFalse(TEXT("A case-only difference refuses the group"),
            MtoUPoseWire::ValidateIdentity(Packet, Intake, Rejection));
        TestEqual(TEXT("Reply is EVAL_STALE"), FString(Rejection.Code ? Rejection.Code : TEXT("")), TEXT("EVAL_STALE"));
        TestTrue(TEXT("Refusal is scheduling and keeps the session open"), Rejection.bScheduling && !Rejection.bClose);
        TestTrue(TEXT("Reply preserves the exact received identity"),
            Rejection.EvalId.Equals(TEXT("evalA"), ESearchCase::CaseSensitive) && Rejection.SampleSerial == 7);

        const FString MatchingEvalId = TEXT("evalA");
        Intake.IssuedEvalId = &MatchingEvalId;
        TestTrue(TEXT("The identical evaluation id is accepted"),
            MtoUPoseWire::ValidateIdentity(Packet, Intake, Rejection));
    }
    return !HasAnyErrors();
}

#endif
