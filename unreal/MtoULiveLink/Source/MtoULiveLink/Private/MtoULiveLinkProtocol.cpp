// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoULiveLinkProtocol.h"

#include "Misc/EngineVersion.h"
#include "MtoUCharacterComposition.h"
#include "MtoUPoseMath.h"
#include "MtoUPoseWire.h"

#include "Containers/StringConv.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

namespace
{
// The release of this plugin; see FMtoUProtocol::SetPluginVersionName.
FString GPluginVersionName;

// Absolute determinant tolerances reject valid small-scale rigs (for example
// pupil joints at 1e-12). Use the engine's checked inverse, bypassing Inverse()'s
// nearly-zero-axis identity fallback, and reject non-finite results explicitly.
bool TryInverse(const FMatrix& Matrix, FMatrix& Inverse)
{
    return !Matrix.ContainsNaN() && VectorMatrixInverse(&Inverse, &Matrix)
        && !Inverse.ContainsNaN();
}

bool ParseObject(TConstArrayView<uint8> Payload, TSharedPtr<FJsonObject>& OutObject, FString& OutError,
    FJsonSerializer::EFlags Flags = FJsonSerializer::EFlags::None)
{
    if (Payload.IsEmpty())
    {
        OutError = TEXT("Empty JSON payload.");
        return false;
    }

    FUTF8ToTCHAR Converted(reinterpret_cast<const ANSICHAR*>(Payload.GetData()), Payload.Num());
    FTCHARToUTF8 RoundTrip(Converted.Get(), Converted.Length());
    if (RoundTrip.Length() != Payload.Num()
        || FMemory::Memcmp(RoundTrip.Get(), Payload.GetData(), Payload.Num()) != 0)
    {
        OutError = TEXT("Payload is not valid UTF-8.");
        return false;
    }
    const FString Text = FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
    const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Text);
    if (!FJsonSerializer::Deserialize(Reader, OutObject, Flags) || !OutObject.IsValid())
    {
        OutError = TEXT("Payload must be a JSON object.");
        return false;
    }
    return true;
}

bool GetTypedField(
    const TSharedPtr<FJsonObject>& Object,
    const TCHAR* Name,
    EJson Type,
    TSharedPtr<FJsonValue>& OutValue,
    FString& OutError)
{
    OutValue = Object->TryGetField(Name);
    if (!OutValue.IsValid() || OutValue->Type != Type)
    {
        OutError = FString::Printf(TEXT("Field '%s' has the wrong JSON type."), Name);
        return false;
    }
    return true;
}

bool GetStringField(
    const TSharedPtr<FJsonObject>& Object,
    const TCHAR* Name,
    FString& OutValue,
    FString& OutError)
{
    TSharedPtr<FJsonValue> Value;
    return GetTypedField(Object, Name, EJson::String, Value, OutError)
        && Value->TryGetString(OutValue);
}

bool MatchesMessageType(const FString& Type, const TCHAR* Name)
{
    return FStringView(Type).Equals(FStringView(Name), ESearchCase::CaseSensitive);
}

bool GetArrayField(
    const TSharedPtr<FJsonObject>& Object,
    const TCHAR* Name,
    const TArray<TSharedPtr<FJsonValue>>*& OutValue,
    FString& OutError)
{
    TSharedPtr<FJsonValue> Value;
    return GetTypedField(Object, Name, EJson::Array, Value, OutError)
        && Value->TryGetArray(OutValue);
}

bool GetExactInt(const TSharedPtr<FJsonValue>& Value, int32& OutValue)
{
    double Number = 0.0;
    if (!Value.IsValid() || Value->Type != EJson::Number || !Value->TryGetNumber(Number)
        || !FMath::IsFinite(Number) || Number < MIN_int32 || Number > MAX_int32)
    {
        return false;
    }
    OutValue = static_cast<int32>(Number);
    return static_cast<double>(OutValue) == Number;
}

bool GetExactInt64(const TSharedPtr<FJsonValue>& Value, int64& OutValue)
{
    double Number = 0.0;
    if (!Value.IsValid() || Value->Type != EJson::Number || !Value->TryGetNumber(Number)
        || !FMath::IsFinite(Number))
    {
        return false;
    }
    // Keep the comparison inside the exactly representable int64 window:
    // 2^63 is representable as a double but not as an int64, so casting a
    // value equal to MAX_int64 rounded-up would be undefined conversion.
    constexpr double MaxInt64Exclusive = 9223372036854775808.0;
    if (!(Number >= -MaxInt64Exclusive && Number < MaxInt64Exclusive))
    {
        return false;
    }
    OutValue = static_cast<int64>(Number);
    return static_cast<double>(OutValue) == Number;
}

bool GetNumber(const TSharedPtr<FJsonValue>& Value, double& OutValue)
{
    return Value.IsValid() && Value->Type == EJson::Number && Value->TryGetNumber(OutValue);
}

// v10 identity helpers. A linkage message that cannot name its identity is
// structurally invalid, because no later message could be matched to it.
bool GetIdentityInt(
    const TSharedPtr<FJsonObject>& Object,
    const TCHAR* Name,
    int32& OutValue,
    FString& OutError)
{
    TSharedPtr<FJsonValue> Value;
    if (!GetTypedField(Object, Name, EJson::Number, Value, OutError)
        || !GetExactInt(Value, OutValue))
    {
        OutError = FString::Printf(
            TEXT("Field '%s' must be an integer JSON number."), Name);
        return false;
    }
    return true;
}

// The binary linkage contract requires an integer token, as read by Maya's JSON decoder.
bool GetLinkageMetadataInt(const TSharedPtr<FJsonObject>& Object, const TCHAR* Name,
    int32& OutValue, FString& OutError)
{
    const TSharedPtr<FJsonValue> Value = Object->TryGetField(Name);
    FString Token;
    if (!GetExactInt(Value, OutValue) || !Value->TryGetString(Token)
        || Token.Contains(TEXT(".")) || Token.Contains(TEXT("e"), ESearchCase::IgnoreCase))
    {
        OutError = FString::Printf(TEXT("Field '%s' must be an integer JSON number."), Name);
        return false;
    }
    return true;
}

bool GetOptionalIdentityInt(
    const TSharedPtr<FJsonObject>& Object,
    const TCHAR* Name,
    int32& OutValue,
    FString& OutError)
{
    if (!Object->HasField(Name))
    {
        return true;
    }
    return GetIdentityInt(Object, Name, OutValue, OutError);
}

bool GetOptionalString(
    const TSharedPtr<FJsonObject>& Object,
    const TCHAR* Name,
    FString& OutValue,
    FString& OutError)
{
    return !Object->HasField(Name) || GetStringField(Object, Name, OutValue, OutError);
}

bool GetOptionalObject(
    const TSharedPtr<FJsonObject>& Object,
    const TCHAR* Name,
    TSharedPtr<FJsonObject>& OutValue,
    FString& OutError)
{
    OutValue.Reset();
    if (!Object->HasField(Name))
    {
        return true;
    }
    TSharedPtr<FJsonValue> Value;
    if (!GetTypedField(Object, Name, EJson::Object, Value, OutError))
    {
        return false;
    }
    OutValue = Value->AsObject();
    return OutValue.IsValid();
}

bool ValidateNameText(const FString& Name, const TCHAR* Kind, int32 Index, FString& OutError)
{
    if (Name.IsEmpty())
    {
        OutError = FString::Printf(TEXT("%s %d requires a non-empty string name."), Kind, Index);
        return false;
    }
    int32 NullIndex = INDEX_NONE;
    if (Name.FindChar(TEXT('\0'), NullIndex) && NullIndex < Name.Len())
    {
        OutError = FString::Printf(TEXT("%s %d name contains U+0000."), Kind, Index);
        return false;
    }
    if (Name.Len() >= NAME_SIZE)
    {
        OutError = FString::Printf(
            TEXT("%s %d name length %d exceeds the NAME_SIZE limit of %d characters."),
            Kind,
            Index,
            Name.Len(),
            NAME_SIZE - 1);
        return false;
    }
    return true;
}

TArray<uint8> EncodeObject(const TSharedRef<FJsonObject>& Object)
{
    FString Text;
    const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
        TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text);
    FJsonSerializer::Serialize(Object, Writer);

    FTCHARToUTF8 Converted(*Text);
    const uint64 PayloadLength = static_cast<uint64>(Converted.Length());
    TArray<uint8> Packet;
    Packet.SetNumUninitialized(8);
    for (int32 Index = 0; Index < 8; ++Index)
    {
        Packet[Index] = static_cast<uint8>(PayloadLength >> ((7 - Index) * 8));
    }
    Packet.Append(reinterpret_cast<const uint8*>(Converted.Get()), Converted.Length());
    return Packet;
}

}

bool ParseMtoULinkagePoseMetadata(TConstArrayView<uint8> Payload, double MayaFrame,
    FMtoULinkagePoseMetadata& OutMetadata, FString& OutError)
{
    OutMetadata = {};
    TSharedPtr<FJsonObject> Object;
    FMtoULinkagePoseMetadata Metadata;
    if (!ParseObject(Payload, Object, OutError, FJsonSerializer::EFlags::StoreNumbersAsStrings)
        || !GetLinkageMetadataInt(Object, TEXT("mode_revision"), Metadata.ModeRevision, OutError)
        || !GetStringField(Object, TEXT("eval_id"), Metadata.EvalId, OutError)
        || !GetLinkageMetadataInt(Object, TEXT("transport_serial"), Metadata.TransportSerial, OutError)
        || !GetLinkageMetadataInt(Object, TEXT("sample_serial"), Metadata.SampleSerial, OutError))
    {
        return false;
    }
    if (Metadata.ModeRevision < 1 || Metadata.EvalId.IsEmpty()
        || Metadata.TransportSerial < 0 || Metadata.SampleSerial < 0)
    {
        OutError = TEXT("Linkage metadata has an invalid mode revision, evaluation id or serial.");
        return false;
    }
    if (!GetOptionalObject(Object, TEXT("camera"), Metadata.Camera, OutError)
        || !GetOptionalObject(Object, TEXT("time"), Metadata.Time, OutError)
        || !Metadata.Camera.IsValid() || !Metadata.Time.IsValid())
    {
        OutError = TEXT("Linkage metadata requires camera and time objects.");
        return false;
    }
    if (!GetNumber(Metadata.Time->TryGetField(TEXT("ue_display_frame")), Metadata.UeDisplayFrame)
        || !FMath::IsFinite(Metadata.UeDisplayFrame))
    {
        OutError = TEXT("Linkage time.ue_display_frame must be a finite number.");
        return false;
    }
    double DeclaredFrame = 0.0;
    if (!GetNumber(Metadata.Time->TryGetField(TEXT("maya_frame")), DeclaredFrame)
        || !FMath::IsFinite(DeclaredFrame) || DeclaredFrame != MayaFrame)
    {
        OutError = TEXT("Linkage time.maya_frame must be finite and match the binary header.");
        return false;
    }
    OutMetadata = MoveTemp(Metadata);
    return true;
}

bool ParseMtoURawBind(const TSharedPtr<FJsonValue>& Value, int32 BoneIndex,
    FMtoURawBind& OutBind, FString& OutError)
{
    OutBind = {};
    if (!Value.IsValid() || Value->Type != EJson::Object)
    {
        OutError = FString::Printf(TEXT("Bone %d bind must be an object."), BoneIndex);
        return false;
    }
    const TSharedPtr<FJsonObject>& Bind = Value->AsObject();
    const bool bSaved = Bind->HasField(TEXT("world"));
    const bool bCaptured = Bind->HasField(TEXT("capture_world"));
    const bool bCapturedParent = Bind->HasField(TEXT("capture_parent_world"));
    if ((bSaved && (bCaptured || bCapturedParent)) || (!bSaved && !(bCaptured && bCapturedParent)))
    {
        OutError = FString::Printf(
            TEXT("Bone %d bind requires world or the pair capture_world and capture_parent_world."), BoneIndex);
        return false;
    }

    const auto ParseMatrix = [&](const TCHAR* Field, FMatrix& OutMatrix) -> bool
    {
        const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
        if (!GetArrayField(Bind, Field, Entries, OutError) || Entries->Num() != 16)
        {
            OutError = FString::Printf(TEXT("Bone %d bind.%s must contain 16 numbers."), BoneIndex, Field);
            return false;
        }
        for (int32 Index = 0; Index < 16; ++Index)
        {
            if (!GetNumber((*Entries)[Index], OutMatrix.M[Index / 4][Index % 4]))
            {
                OutError = FString::Printf(
                    TEXT("Bone %d bind.%s element %d must be a number."), BoneIndex, Field, Index);
                return false;
            }
        }
        if (!MtoUPoseMath::IsFiniteAffine(OutMatrix))
        {
            OutError = FString::Printf(TEXT("Bone %d bind.%s must be finite and affine."), BoneIndex, Field);
            return false;
        }
        return true;
    };

    FMtoURawBind Raw;
    if (bSaved)
    {
        if (!ParseMatrix(TEXT("world"), Raw.World))
        {
            return false;
        }
    }
    else
    {
        FMatrix Parent;
        if (!ParseMatrix(TEXT("capture_world"), Raw.World)
            || !ParseMatrix(TEXT("capture_parent_world"), Parent))
        {
            return false;
        }
        if (BoneIndex == 0 && !Parent.Equals(FMatrix::Identity, 0.0))
        {
            OutError = TEXT("Root bind.capture_parent_world must be identity.");
            return false;
        }
        Raw.CaptureParentWorld = Parent;
    }
    OutBind = MoveTemp(Raw);
    return true;
}

void FMtoUFrameDecoder::Append(const uint8* Data, int32 Num)
{
    if (Data && Num > 0)
    {
        Buffer.Append(Data, Num);
    }
}

EMtoUDecodeResult FMtoUFrameDecoder::Pop(TArray<uint8>& OutPayload, FString& OutError)
{
    OutPayload.Reset();
    OutError.Reset();
    if (Buffer.Num() < 8)
    {
        return EMtoUDecodeResult::NeedMore;
    }

    uint64 PayloadLength = 0;
    for (int32 Index = 0; Index < 8; ++Index)
    {
        PayloadLength = (PayloadLength << 8) | Buffer[Index];
    }
    // Enforce the frozen message ceiling (protocol corpus limits.max_message_bytes)
    // at the length header, before any payload accumulation or int32 cast.
    if (PayloadLength == 0 || PayloadLength > static_cast<uint64>(FMtoUProtocol::MaxMessageBytes))
    {
        OutError = TEXT("Packet length is zero or exceeds the maximum message length.");
        return EMtoUDecodeResult::Error;
    }
    if (static_cast<uint64>(Buffer.Num()) < PayloadLength + 8)
    {
        return EMtoUDecodeResult::NeedMore;
    }

    const int32 PayloadNum = static_cast<int32>(PayloadLength);
    OutPayload.Append(Buffer.GetData() + 8, PayloadNum);
    Buffer.RemoveAt(0, PayloadNum + 8, EAllowShrinking::No);
    return EMtoUDecodeResult::Message;
}

void FMtoUProtocol::SetPluginVersionName(const FString& InPluginVersionName)
{
    GPluginVersionName = InPluginVersionName;
}

const FString& FMtoUProtocol::PluginVersionName()
{
    return GPluginVersionName;
}

bool FMtoUProtocol::ParseInit(
    const TArray<uint8>& Payload,
    FMtoUInitMessage& OutMessage,
    FString& OutError,
    FString* OutErrorCode)
{
    OutMessage = FMtoUInitMessage();
    OutError.Reset();
    if (OutErrorCode)
    {
        *OutErrorCode = TEXT("INVALID_MESSAGE");
    }
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError))
    {
        return false;
    }

    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("init")))
    {
        OutError = TEXT("Message type must be 'init'.");
        return false;
    }

    TSharedPtr<FJsonValue> VersionValue;
    int32 MessageVersion = 0;
    if (!GetTypedField(Object, TEXT("version"), EJson::Number, VersionValue, OutError)
        || !GetExactInt(VersionValue, MessageVersion))
    {
        OutError = TEXT("Field 'version' must be an integer JSON number.");
        return false;
    }
    OutMessage.Version = MessageVersion;
    if (MessageVersion != FMtoUProtocol::Version)
    {
        OutError = FString::Printf(
            TEXT("Unsupported protocol version; expected %d."), FMtoUProtocol::Version);
        if (OutErrorCode)
        {
            *OutErrorCode = TEXT("PROTOCOL_VERSION_MISMATCH");
        }
        return false;
    }

    FString Workflow;
    if (!GetStringField(Object, TEXT("workflow"), Workflow, OutError))
    {
        OutError = TEXT("Field 'workflow' must be a string.");
        return false;
    }
    if (!FMtoUWorkflows::IsValid(Workflow))
    {
        OutError = TEXT("Field 'workflow' must be 'animation' or 'model'.");
        return false;
    }

    // The character snapshot revision is established here during connection
    // negotiation and echoed in the ready outcome.
    TSharedPtr<FJsonValue> RevisionValue;
    int32 NegotiatedRevision = 0;
    if (!GetTypedField(Object, TEXT("revision"), EJson::Number, RevisionValue, OutError)
        || !GetExactInt(RevisionValue, NegotiatedRevision))
    {
        OutError = TEXT("Field 'revision' must be an integer JSON number.");
        return false;
    }
    if (NegotiatedRevision < 1)
    {
        OutError = TEXT("Field 'revision' must be positive.");
        return false;
    }
    OutMessage.Revision = NegotiatedRevision;

    TSharedPtr<FJsonValue> BlendshapesValue;
    bool bBlendshapesEnabled = false;
    if (!GetTypedField(Object, TEXT("blendshapes_enabled"), EJson::Boolean, BlendshapesValue, OutError)
        || !BlendshapesValue->TryGetBool(bBlendshapesEnabled))
    {
        OutError = TEXT("Field 'blendshapes_enabled' must be a JSON boolean.");
        return false;
    }
    OutMessage.Workflow = Workflow;
    OutMessage.bBlendshapesEnabled = bBlendshapesEnabled;

    // v10 identity: the explicitly paired object, its set revision and the
    // common space both adapters agreed on. A message that cannot name them
    // is structurally invalid, because a v10 group or mode message that later
    // answers this negotiation could not be matched to it.
    if (!GetStringField(Object, TEXT("object_id"), OutMessage.ObjectId, OutError)
        || OutMessage.ObjectId.IsEmpty())
    {
        OutError = TEXT("Field 'object_id' must be a non-empty string.");
        return false;
    }
    const auto RequirePositiveRevision = [&](const TCHAR* Name, int32& OutValue) -> bool
    {
        TSharedPtr<FJsonValue> Value;
        int32 Parsed = 0;
        if (!GetTypedField(Object, Name, EJson::Number, Value, OutError)
            || !GetExactInt(Value, Parsed)
            || Parsed < 1)
        {
            OutError = FString::Printf(
                TEXT("Field '%s' must be a positive integer JSON number."), Name);
            return false;
        }
        OutValue = Parsed;
        return true;
    };
    if (!RequirePositiveRevision(TEXT("set_revision"), OutMessage.SetRevision)
        || !RequirePositiveRevision(TEXT("space_revision"), OutMessage.SpaceRevision))
    {
        return false;
    }

    // Object set: the ordered ids the connection negotiates, primary
    // first. Every init of the set names the same list and its own id in it.
    const TArray<TSharedPtr<FJsonValue>>* SetValues = nullptr;
    if (!GetArrayField(Object, TEXT("set_objects"), SetValues, OutError) || SetValues->IsEmpty())
    {
        OutError = TEXT("Field 'set_objects' must be a non-empty array of object ids.");
        return false;
    }
    for (int32 Index = 0; Index < SetValues->Num(); ++Index)
    {
        FString SetObject;
        if (!(*SetValues)[Index].IsValid() || (*SetValues)[Index]->Type != EJson::String
            || !(*SetValues)[Index]->TryGetString(SetObject) || SetObject.IsEmpty())
        {
            OutError = FString::Printf(
                TEXT("Field 'set_objects' entry %d must be a non-empty string."), Index);
            return false;
        }
        if (OutMessage.SetObjects.Contains(SetObject))
        {
            OutError = FString::Printf(
                TEXT("Field 'set_objects' names the duplicate object id '%s'."), *SetObject);
            return false;
        }
        OutMessage.SetObjects.Add(SetObject);
    }
    if (OutMessage.SetObjects.Num() > MaxSetObjects)
    {
        OutError = FString::Printf(
            TEXT("The object set holds %d objects; max_set_objects is %d."),
            OutMessage.SetObjects.Num(), MaxSetObjects);
        if (OutErrorCode)
        {
            *OutErrorCode = TEXT("OBJECT_SET_UNSUPPORTED");
        }
        return false;
    }
    if (OutMessage.SetObjects[0] != FMtoUObjectIds::Character)
    {
        OutError = FString::Printf(
            TEXT("Field 'set_objects' must start with the '%s' object."), FMtoUObjectIds::Character);
        return false;
    }
    for (const FString& SetObject : OutMessage.SetObjects)
    {
        if (SetObject != FMtoUObjectIds::Character && SetObject != FMtoUObjectIds::Secondary)
        {
            OutError = FString::Printf(
                TEXT("Field 'set_objects' names the unknown object id '%s'."), *SetObject);
            return false;
        }
    }
    if (!OutMessage.SetObjects.Contains(OutMessage.ObjectId))
    {
        OutError = FString::Printf(
            TEXT("Object '%s' is not part of 'set_objects'."), *OutMessage.ObjectId);
        return false;
    }
    if (Workflow != FMtoUWorkflows::Animation && OutMessage.SetObjects.Num() > 1)
    {
        OutError = TEXT("The Model workflow keeps the single-character object set.");
        if (OutErrorCode)
        {
            *OutErrorCode = TEXT("OBJECT_SET_UNSUPPORTED");
        }
        return false;
    }

    const TArray<TSharedPtr<FJsonValue>>* BoneValues = nullptr;
    const TArray<TSharedPtr<FJsonValue>>* CurveValues = nullptr;
    if (!GetArrayField(Object, TEXT("bones"), BoneValues, OutError)
        || !GetArrayField(Object, TEXT("curves"), CurveValues, OutError))
    {
        return false;
    }
    if (BoneValues->IsEmpty())
    {
        OutError = TEXT("Skeleton must contain exactly one root bone.");
        return false;
    }

    OutMessage.Bones.Reserve(BoneValues->Num());
    for (int32 Index = 0; Index < BoneValues->Num(); ++Index)
    {
        const TArray<TSharedPtr<FJsonValue>>* Record = nullptr;
        if (!(*BoneValues)[Index].IsValid() || (*BoneValues)[Index]->Type != EJson::Array
            || !(*BoneValues)[Index]->TryGetArray(Record) || Record->Num() != 3)
        {
            OutError = FString::Printf(
                TEXT("Bone %d must be [name, parent_index, bind]."), Index);
            return false;
        }

        FString NameText;
        int32 ParentIndex = INDEX_NONE;
        if (!(*Record)[0].IsValid() || (*Record)[0]->Type != EJson::String
            || !(*Record)[0]->TryGetString(NameText))
        {
            OutError = FString::Printf(TEXT("Bone %d name must have string JSON type."), Index);
            return false;
        }
        if (!ValidateNameText(NameText, TEXT("Bone"), Index, OutError))
        {
            return false;
        }
        if (!GetExactInt((*Record)[1], ParentIndex))
        {
            OutError = FString::Printf(TEXT("Bone %d requires an integer parent index."), Index);
            return false;
        }
        if ((Index == 0 && ParentIndex != INDEX_NONE)
            || (Index > 0 && (ParentIndex < 0 || ParentIndex >= Index)))
        {
            OutError = FString::Printf(TEXT("Bone %d has an invalid parent-before-child index."), Index);
            return false;
        }

        OutMessage.Bones.Add({FName(*NameText), ParentIndex});

        FMtoURawBind Bind;
        if (!ParseMtoURawBind((*Record)[2], Index, Bind, OutError))
        {
            return false;
        }
        OutMessage.SourceBind.Add(MoveTemp(Bind));
    }

    TSet<FName> CurveNames;
    OutMessage.Curves.Reserve(CurveValues->Num());
    for (int32 Index = 0; Index < CurveValues->Num(); ++Index)
    {
        FString NameText;
        if (!(*CurveValues)[Index].IsValid() || (*CurveValues)[Index]->Type != EJson::String
            || !(*CurveValues)[Index]->TryGetString(NameText))
        {
            OutError = FString::Printf(TEXT("Curve %d name must have string JSON type."), Index);
            return false;
        }
        if (!ValidateNameText(NameText, TEXT("Curve"), Index, OutError))
        {
            return false;
        }
        const FName Name(*NameText);
        if (CurveNames.Contains(Name))
        {
            OutError = FString::Printf(TEXT("Duplicate curve name: %s."), *NameText);
            return false;
        }
        CurveNames.Add(Name);
        OutMessage.Curves.Add(Name);
    }
    return true;
}

bool FMtoUProtocol::ParseHello(
    const TArray<uint8>& Payload,
    FMtoUHelloMessage& OutMessage,
    FString& OutError,
    FString* OutErrorCode)
{
    OutMessage = FMtoUHelloMessage();
    OutError.Reset();
    if (OutErrorCode)
    {
        *OutErrorCode = TEXT("INVALID_MESSAGE");
    }
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError))
    {
        return false;
    }

    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("hello")))
    {
        OutError = TEXT("Message type must be 'hello'.");
        return false;
    }

    // The greeting is answered before anything else is discovered, so a peer
    // with a different protocol version never borrows a camera or mutes a
    // writer.
    if (!GetIdentityInt(Object, TEXT("version"), OutMessage.Version, OutError))
    {
        OutError = TEXT("Field 'version' must be an integer JSON number.");
        return false;
    }
    if (OutMessage.Version != FMtoUProtocol::Version)
    {
        // The release is read for the log only, and only when it is a string:
        // a greeting of another version is refused with the version code
        // whatever else it holds.
        const TSharedPtr<FJsonValue> PluginVersion = Object->TryGetField(TEXT("plugin_version"));
        if (PluginVersion.IsValid() && PluginVersion->Type == EJson::String)
        {
            PluginVersion->TryGetString(OutMessage.PluginVersion);
        }
        OutError = FString::Printf(
            TEXT("Unsupported protocol version; expected %d."), FMtoUProtocol::Version);
        if (OutErrorCode)
        {
            *OutErrorCode = TEXT("PROTOCOL_VERSION_MISMATCH");
        }
        return false;
    }

    FString PoseContract;
    if (!GetStringField(Object, TEXT("pose_contract"), PoseContract, OutError)
        || !PoseContract.Equals(TEXT("world_matrix_v1"), ESearchCase::CaseSensitive))
    {
        OutError = TEXT("Field 'pose_contract' must be 'world_matrix_v1'; update both hosts together.");
        GetOptionalString(Object, TEXT("plugin_version"), OutMessage.PluginVersion, OutError);
        return false;
    }

    FString SpaceContract;
    if (!GetStringField(Object, TEXT("space_contract"), SpaceContract, OutError)
        || !SpaceContract.Equals(TEXT("character_space_v1"), ESearchCase::CaseSensitive))
    {
        OutError = TEXT("Field 'space_contract' must be 'character_space_v1'; update both hosts together.");
        return false;
    }

    if (!GetStringField(Object, TEXT("maya_subject_id"), OutMessage.MayaSubjectId, OutError)
        || OutMessage.MayaSubjectId.IsEmpty()
        || !GetOptionalString(Object, TEXT("restart_token"), OutMessage.RestartToken, OutError)
        || (Object->HasField(TEXT("restart_token")) && OutMessage.RestartToken.IsEmpty()))
    {
        OutError = TEXT("Fields 'maya_subject_id' and optional 'restart_token' must be non-empty strings; update both hosts together.");
        return false;
    }
    if (!GetStringField(Object, TEXT("host"), OutMessage.Host, OutError)
        || !GetStringField(Object, TEXT("maya_version"), OutMessage.MayaVersion, OutError)
        || !GetOptionalString(Object, TEXT("plugin_version"), OutMessage.PluginVersion, OutError))
    {
        return false;
    }

    TSharedPtr<FJsonObject> Scene;
    if (!GetOptionalObject(Object, TEXT("scene"), Scene, OutError) || !Scene.IsValid())
    {
        OutError = TEXT("Field 'scene' must be an object.");
        return false;
    }
    if (!GetStringField(Scene, TEXT("linear_unit"), OutMessage.LinearUnit, OutError))
    {
        return false;
    }
    TSharedPtr<FJsonValue> ScaleValue;
    if (!GetTypedField(Scene, TEXT("unit_scale_cm"), EJson::Number, ScaleValue, OutError)
        || !ScaleValue->TryGetNumber(OutMessage.UnitScaleCm)
        || !FMath::IsFinite(OutMessage.UnitScaleCm)
        || OutMessage.UnitScaleCm <= 0.0)
    {
        OutError = TEXT("Field 'scene.unit_scale_cm' must be a positive finite number.");
        return false;
    }
    TSharedPtr<FJsonValue> FpsValue;
    if (!GetTypedField(Scene, TEXT("fps"), EJson::Number, FpsValue, OutError)
        || !FpsValue->TryGetNumber(OutMessage.Fps)
        || !FMath::IsFinite(OutMessage.Fps)
        || OutMessage.Fps <= 0.0)
    {
        OutError = TEXT("Field 'scene.fps' must be a positive finite number.");
        return false;
    }

    TSharedPtr<FJsonObject> Capabilities;
    if (!GetOptionalObject(Object, TEXT("capabilities"), Capabilities, OutError)
        || !Capabilities.IsValid())
    {
        OutError = TEXT("Field 'capabilities' must be an object.");
        return false;
    }
    for (const auto& Entry : Capabilities->Values)
    {
        if (!Entry.Value.IsValid() || Entry.Value->Type != EJson::Boolean)
        {
            OutError = FString::Printf(TEXT("Field 'capabilities.%s' must be a JSON boolean."), *Entry.Key);
            return false;
        }
    }
    const auto ReadCapability = [&](const TCHAR* Name, bool& bOutValue) -> bool
    {
        if (!Capabilities->HasField(Name))
        {
            return true;
        }
        TSharedPtr<FJsonValue> Value;
        if (!GetTypedField(Capabilities, Name, EJson::Boolean, Value, OutError)
            || !Value->TryGetBool(bOutValue))
        {
            OutError = FString::Printf(
                TEXT("Field 'capabilities.%s' must be a JSON boolean."), Name);
            return false;
        }
        return true;
    };
    if (!ReadCapability(TEXT("linkage"), OutMessage.bLinkage)
        || !ReadCapability(TEXT("cache"), OutMessage.bCache)
        || !ReadCapability(TEXT("model"), OutMessage.bModel)
        || !ReadCapability(TEXT("realtime_metrics"), OutMessage.bRealtimeMetrics)
        || !ReadCapability(TEXT("linkage_end_ack"), OutMessage.bLinkageEndAck))
    {
        return false;
    }
    OutMessage.bLinkageEndAck &= OutMessage.bLinkage;
    return true;
}

bool FMtoUProtocol::IsRestartStopCode(const FString& Code)
{
    static const TSet<FString> Codes = {
        TEXT("ANCHOR_MISMATCH"),
        TEXT("BIND_POSE_INVALID"),
        TEXT("CACHED_PLAYBACK_PERFORMANCE"),
        TEXT("CACHE_FRAME_CONTENTS_INVALID"),
        TEXT("CACHE_FRAME_INDEX_INVALID"),
        TEXT("CACHE_INVALID_STATE"),
        TEXT("CACHE_METADATA_INVALID"),
        TEXT("CACHE_NOT_CLEARED"),
        TEXT("CACHE_NOT_READY"),
        TEXT("CACHE_PAYLOAD_TOO_LARGE"),
        TEXT("CACHE_REVISION_MISMATCH"),
        TEXT("CACHE_SEEK_FAILED"),
        TEXT("CACHE_SEEK_INVALID"),
        TEXT("EVAL_STALE"),
        TEXT("INTERNAL_ERROR"),
        TEXT("INVALID_BINDING"),
        TEXT("INVALID_MESSAGE"),
        TEXT("LINKAGE_APPLY_FAILED"),
        TEXT("LINKAGE_NOT_ACTIVE"),
        TEXT("MODE_CONFLICT"),
        TEXT("MOVING_SOCKET"),
        TEXT("MULTIPLE_BINDING_ACTORS"),
        TEXT("NO_BINDING_ACTOR"),
        TEXT("OBJECT_SET_UNSUPPORTED"),
        TEXT("PAIRING_REQUIRED"),
        TEXT("PREVIEW_MORPH_MISMATCH"),
        TEXT("PREVIEW_NOT_READY"),
        TEXT("PROTOCOL_VERSION_MISMATCH"),
        TEXT("RECOVERY_REFUSED"),
        TEXT("RESOURCE_LIMIT"),
        TEXT("RESTART_CANCELLED"),
        TEXT("RESTART_TIMEOUT"),
        TEXT("SECOND_CLIENT_REJECTED"),
        TEXT("SET_REVISION_STALE"),
        TEXT("SHARED_WRITER"),
        TEXT("SKELETON_MISMATCH"),
        TEXT("SPACE_REVISION_STALE"),
        TEXT("SUBJECT_CHANGED"),
        TEXT("TARGET_ALREADY_PAIRED"),
        TEXT("TARGET_UNKNOWN"),
        TEXT("WRITER_NOT_ISOLATABLE")
    };
    return Codes.Contains(Code);
}

namespace
{
bool ParseRestart(const TArray<uint8>& Payload, const TCHAR* ExpectedType,
    FMtoURestartMessage& OutMessage, FString& OutError, FString* OutErrorCode)
{
    OutMessage = FMtoURestartMessage();
    OutError.Reset();
    if (OutErrorCode) { *OutErrorCode = TEXT("INVALID_MESSAGE"); }
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError)) { return false; }
    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, ExpectedType))
    {
        OutError = FString::Printf(TEXT("Message type must be '%s'."), ExpectedType);
        return false;
    }
    const auto PositiveIdentity = [&](const TCHAR* Name, int32& Value)
    {
        if (!GetIdentityInt(Object, Name, Value, OutError) || Value < 1)
        {
            OutError = FString::Printf(TEXT("Field '%s' must be a positive int32."), Name);
            return false;
        }
        return true;
    };
    if (!PositiveIdentity(TEXT("session_id"), OutMessage.SessionId)) { return false; }
    if ((Type == TEXT("restart_request") || Type == TEXT("restart_prepared"))
        && !PositiveIdentity(TEXT("source_revision"), OutMessage.SourceRevision)) { return false; }
    if (Type == TEXT("restart_request")
        && (!GetStringField(Object, TEXT("reason"), OutMessage.Reason, OutError)
            || OutMessage.Reason != TEXT("input_changed")))
    {
        OutError = TEXT("Restart reason must be 'input_changed'.");
        return false;
    }
    if (Type == TEXT("restart_cancel") || Type == TEXT("restart_state"))
    {
        if (!GetStringField(Object, TEXT("detail"), OutMessage.Detail, OutError)
            || !GetStringField(Object, TEXT("code"), OutMessage.Code, OutError)) { return false; }
        if (Type == TEXT("restart_state")
            && (!GetStringField(Object, TEXT("state"), OutMessage.State, OutError)
                || (OutMessage.State != TEXT("ending") && OutMessage.State != TEXT("permitted")
                    && OutMessage.State != TEXT("stopped"))))
        {
            OutError = TEXT("Restart state must be 'ending', 'permitted' or 'stopped'.");
            return false;
        }
        const bool bStopped = Type == TEXT("restart_cancel") || OutMessage.State == TEXT("stopped");
        if ((bStopped && !FMtoUProtocol::IsRestartStopCode(OutMessage.Code))
            || (!bStopped && !OutMessage.Code.IsEmpty()))
        {
            OutError = TEXT("Restart code must be a defined stable stop code, or empty for ending/permitted.");
            return false;
        }
    }
    if (Type == TEXT("restart_state"))
    {
        if (OutMessage.State == TEXT("permitted"))
        {
            if (!GetStringField(Object, TEXT("restart_token"), OutMessage.RestartToken, OutError)
                || OutMessage.RestartToken.IsEmpty())
            {
                OutError = TEXT("Field 'restart_token' must be a non-empty string.");
                return false;
            }
        }
        else if (Object->HasField(TEXT("restart_token")))
        {
            OutError = TEXT("restart_token is only defined for permitted state.");
            return false;
        }
    }
    return true;
}
}

bool FMtoUProtocol::ParseRestartRequest(const TArray<uint8>& Payload,
    FMtoURestartMessage& OutMessage, FString& OutError, FString* OutErrorCode)
{
    return ParseRestart(Payload, TEXT("restart_request"), OutMessage, OutError, OutErrorCode);
}

bool FMtoUProtocol::ParseRestartPrepared(const TArray<uint8>& Payload,
    FMtoURestartMessage& OutMessage, FString& OutError, FString* OutErrorCode)
{
    return ParseRestart(Payload, TEXT("restart_prepared"), OutMessage, OutError, OutErrorCode);
}

bool FMtoUProtocol::ParseRestartCancel(const TArray<uint8>& Payload,
    FMtoURestartMessage& OutMessage, FString& OutError, FString* OutErrorCode)
{
    return ParseRestart(Payload, TEXT("restart_cancel"), OutMessage, OutError, OutErrorCode);
}

bool FMtoUProtocol::ParseRestartState(const TArray<uint8>& Payload,
    FMtoURestartMessage& OutMessage, FString& OutError, FString* OutErrorCode)
{
    return ParseRestart(Payload, TEXT("restart_state"), OutMessage, OutError, OutErrorCode);
}

TArray<uint8> FMtoUProtocol::EncodeRestartState(int32 SessionId, const FString& State,
    const FString& Code, const FString& Detail, const FString& RestartToken)
{
    const bool bPermitted = State == TEXT("permitted");
    const bool bStopped = State == TEXT("stopped");
    if (SessionId < 1 || (!bPermitted && !bStopped && State != TEXT("ending"))
        || (bStopped ? !IsRestartStopCode(Code) : !Code.IsEmpty())
        || (bPermitted ? RestartToken.IsEmpty() : !RestartToken.IsEmpty()))
    {
        return {};
    }
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("restart_state"));
    Object->SetNumberField(TEXT("session_id"), SessionId);
    Object->SetStringField(TEXT("state"), State);
    Object->SetStringField(TEXT("code"), Code);
    Object->SetStringField(TEXT("detail"), Detail);
    if (bPermitted) { Object->SetStringField(TEXT("restart_token"), RestartToken); }
    return EncodeObject(Object);
}

bool FMtoUProtocol::ParseMode(
    const TArray<uint8>& Payload,
    FMtoUModeMessage& OutMessage,
    FString& OutError,
    FString* OutErrorCode)
{
    OutMessage = FMtoUModeMessage();
    OutError.Reset();
    if (OutErrorCode)
    {
        *OutErrorCode = TEXT("INVALID_MESSAGE");
    }
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError))
    {
        return false;
    }
    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("mode")))
    {
        OutError = TEXT("Message type must be 'mode'.");
        return false;
    }
    if (!GetIdentityInt(Object, TEXT("session_id"), OutMessage.SessionId, OutError)
        || !GetIdentityInt(Object, TEXT("mode_revision"), OutMessage.ModeRevision, OutError)
        || !GetStringField(Object, TEXT("mode"), OutMessage.Mode, OutError)
        || !GetStringField(Object, TEXT("control"), OutMessage.Control, OutError)
        || !GetStringField(Object, TEXT("transition"), OutMessage.Transition, OutError))
    {
        return false;
    }
    if (OutMessage.SessionId < 1 || OutMessage.ModeRevision < 1)
    {
        OutError = TEXT("Fields 'session_id' and 'mode_revision' must be positive integers.");
        return false;
    }
    if (OutMessage.Mode != TEXT("realtime") && OutMessage.Mode != TEXT("linkage"))
    {
        OutError = TEXT("Field 'mode' must be 'realtime' or 'linkage'.");
        return false;
    }
    if (OutMessage.Control != TEXT("maya") && OutMessage.Control != TEXT("unreal"))
    {
        OutError = TEXT("Field 'control' must be 'maya' or 'unreal'.");
        return false;
    }
    if (OutMessage.Transition != TEXT("ready") && OutMessage.Transition != TEXT("failed"))
    {
        OutError = TEXT("Field 'transition' must be 'ready' or 'failed'.");
        return false;
    }
    // A mode has exactly one controller: linkage is Unreal's and realtime is
    // Maya's. A statement that pairs them otherwise contradicts itself, and
    // a linkage statement is `ready`: Maya reports a failed transition as
    // realtime.
    const bool bLinkage = OutMessage.Mode == TEXT("linkage");
    if (OutMessage.Control != (bLinkage ? TEXT("unreal") : TEXT("maya")))
    {
        OutError = FString::Printf(
            TEXT("Field 'control' must be '%s' when mode is '%s'."),
            bLinkage ? TEXT("unreal") : TEXT("maya"), *OutMessage.Mode);
        return false;
    }
    if (bLinkage && OutMessage.Transition != TEXT("ready"))
    {
        OutError = TEXT("Field 'transition' must be 'ready' when mode is 'linkage'.");
        return false;
    }
    // detail is diagnostic text; an absent one names no failure, but a
    // transition that failed must name its reason.
    if (Object->HasField(TEXT("detail")))
    {
        if (!GetStringField(Object, TEXT("detail"), OutMessage.Detail, OutError))
        {
            return false;
        }
    }
    if (OutMessage.Transition == TEXT("failed") && OutMessage.Detail.IsEmpty())
    {
        OutError = TEXT("Field 'detail' must name the reason a transition failed.");
        return false;
    }
    return true;
}

bool FMtoUProtocol::ParseLeaveLinkage(
    const TArray<uint8>& Payload,
    FMtoULeaveLinkageMessage& OutMessage,
    FString& OutError,
    FString* OutErrorCode)
{
    OutMessage = FMtoULeaveLinkageMessage();
    OutError.Reset();
    if (OutErrorCode)
    {
        *OutErrorCode = TEXT("INVALID_MESSAGE");
    }
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError))
    {
        return false;
    }
    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("leave_linkage")))
    {
        OutError = TEXT("Message type must be 'leave_linkage'.");
        return false;
    }
    if (!GetIdentityInt(Object, TEXT("session_id"), OutMessage.SessionId, OutError)
        || !GetIdentityInt(Object, TEXT("mode_revision"), OutMessage.ModeRevision, OutError)
        || !GetStringField(Object, TEXT("target"), OutMessage.Target, OutError))
    {
        return false;
    }
    if (OutMessage.SessionId < 1 || OutMessage.ModeRevision < 1)
    {
        OutError = TEXT("Fields 'session_id' and 'mode_revision' must be positive integers.");
        return false;
    }
    if (OutMessage.Target != TEXT("realtime") && OutMessage.Target != TEXT("end"))
    {
        OutError = TEXT("Field 'target' must be 'realtime' or 'end'.");
        return false;
    }
    if (Object->HasField(TEXT("detail"))
        && !GetStringField(Object, TEXT("detail"), OutMessage.Detail, OutError))
    {
        return false;
    }
    return true;
}

bool FMtoUProtocol::ParseRemoveObject(
    const TArray<uint8>& Payload,
    FMtoURemoveObjectMessage& OutMessage,
    FString& OutError,
    FString* OutErrorCode)
{
    OutMessage = FMtoURemoveObjectMessage();
    OutError.Reset();
    if (OutErrorCode)
    {
        *OutErrorCode = TEXT("INVALID_MESSAGE");
    }
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError))
    {
        return false;
    }
    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("remove_object")))
    {
        OutError = TEXT("Message type must be 'remove_object'.");
        return false;
    }
    if (!GetIdentityInt(Object, TEXT("session_id"), OutMessage.SessionId, OutError)
        || !GetStringField(Object, TEXT("object_id"), OutMessage.ObjectId, OutError)
        || !GetIdentityInt(Object, TEXT("set_revision"), OutMessage.SetRevision, OutError))
    {
        return false;
    }
    if (OutMessage.SessionId < 1 || OutMessage.SetRevision < 1 || OutMessage.ObjectId.IsEmpty())
    {
        OutError = TEXT("Fields 'session_id' and 'set_revision' must be positive and 'object_id' non-empty.");
        return false;
    }
    if (Object->HasField(TEXT("detail"))
        && !GetStringField(Object, TEXT("detail"), OutMessage.Detail, OutError))
    {
        return false;
    }
    return true;
}

bool FMtoUProtocol::PeekType(
    const TArray<uint8>& Payload,
    FString& OutType,
    FString& OutError)
{
    OutType.Reset();
    OutError.Reset();
    if (Payload.IsEmpty())
    {
        OutError = TEXT("Empty JSON payload.");
        return false;
    }

    // Route before cache-frame admission with a streaming token scan. This
    // does not build a JSON DOM; the selected message parser performs the one
    // full deserialization only after its resource gate accepts the payload.
    const FAnsiStringView Text(
        reinterpret_cast<const ANSICHAR*>(Payload.GetData()), Payload.Num());
    const TSharedRef<TJsonReader<ANSICHAR>> Reader =
        TJsonReaderFactory<ANSICHAR>::CreateFromView(Text);
    EJsonNotation Notation = EJsonNotation::Null;
    if (!Reader->ReadNext(Notation) || Notation != EJsonNotation::ObjectStart)
    {
        OutError = TEXT("Payload must be a JSON object.");
        return false;
    }
    while (Reader->ReadNext(Notation))
    {
        if (Notation == EJsonNotation::Error)
        {
            OutError = Reader->GetErrorMessage();
            return false;
        }
        if (MatchesMessageType(Reader->GetIdentifier(), TEXT("type")))
        {
            if (Notation != EJsonNotation::String)
            {
                OutError = TEXT("Field 'type' has the wrong JSON type.");
                return false;
            }
            OutType = Reader->GetValueAsString();
            return true;
        }
        if (Notation == EJsonNotation::ObjectStart && !Reader->SkipObject())
        {
            OutError = Reader->GetErrorMessage();
            return false;
        }
        if (Notation == EJsonNotation::ArrayStart && !Reader->SkipArray())
        {
            OutError = Reader->GetErrorMessage();
            return false;
        }
        if (Notation == EJsonNotation::ObjectEnd)
        {
            break;
        }
    }
    OutError = TEXT("Field 'type' has the wrong JSON type.");
    return false;
}

bool FMtoUProtocol::IsDefinedMessageType(const FString& Type)
{
    // Every message Maya sends to Unreal. The table is the protocol's own
    // list, not a prefix: a retired type is absent from it and so is any type
    // the protocol never had.
    static const TCHAR* const Defined[] = {
        TEXT("hello"), TEXT("init"), TEXT("extension"), TEXT("error"),
        TEXT("restart_request"), TEXT("restart_prepared"), TEXT("restart_cancel"),
        TEXT("cache_enter"), TEXT("cache_begin"),
        TEXT("cache_end"), TEXT("cache_clear"),
        TEXT("mode"), TEXT("leave_linkage"), TEXT("remove_object")};
    for (const TCHAR* Name : Defined)
    {
        if (MatchesMessageType(Type, Name))
        {
            return true;
        }
    }
    return false;
}

bool FMtoUProtocol::ParseExtension(const TArray<uint8>& Payload, FString& OutCapability, FString& OutError,
    FMtoULinkageEndAck* OutEndAck)
{
    TSharedPtr<FJsonObject> Object;
    FString Type, Name;
    TSharedPtr<FJsonObject> Body;
    if (!ParseObject(Payload, Object, OutError)
        || !GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("extension"))
        || !GetStringField(Object, TEXT("capability"), OutCapability, OutError)
        || OutCapability.IsEmpty()
        || !GetStringField(Object, TEXT("name"), Name, OutError) || Name.IsEmpty()
        || !GetOptionalObject(Object, TEXT("payload"), Body, OutError) || !Body.IsValid())
    {
        OutError = TEXT("Extension requires non-empty capability and name strings and an object payload.");
        return false;
    }
    if (OutEndAck)
    {
        *OutEndAck = {};
    }
    if (OutCapability == TEXT("linkage_end_ack") && Name == TEXT("end_ack"))
    {
        FMtoULinkageEndAck End;
        if (!GetIdentityInt(Body, TEXT("session_id"), End.SessionId, OutError)
            || !GetIdentityInt(Body, TEXT("mode_revision"), End.ModeRevision, OutError)
            || End.SessionId < 1 || End.ModeRevision < 1)
        {
            OutError = TEXT("end_ack requires a positive session_id and mode_revision.");
            return false;
        }
        if (OutEndAck)
        {
            *OutEndAck = End;
        }
    }
    return true;
}

bool FMtoUProtocol::ParseCapabilityDiagnostic(const TArray<uint8>& Payload,
    FString& OutMessage, FString& OutDetails, FString& OutError)
{
    TSharedPtr<FJsonObject> Object;
    FString Type, Code, Kind;
    if (!ParseObject(Payload, Object, OutError)
        || !GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("error"))
        || !GetStringField(Object, TEXT("code"), Code, OutError) || Code != TEXT("CAPABILITY_NOT_NEGOTIATED")
        || !GetStringField(Object, TEXT("kind"), Kind, OutError) || Kind != TEXT("failure")
        || !GetStringField(Object, TEXT("message"), OutMessage, OutError)
        || !GetStringField(Object, TEXT("details"), OutDetails, OutError)
        || Object->HasField(TEXT("upload_id")) || Object->HasField(TEXT("play_id"))
        || Object->HasField(TEXT("eval_id")) || Object->HasField(TEXT("sample_serial"))
        || Object->HasField(TEXT("protocol_version")) || Object->HasField(TEXT("plugin_version")))
    {
        OutError = TEXT("Unexpected error message from Maya.");
        return false;
    }
    return true;
}

namespace
{
bool ValidateCacheBeginShape(const TArray<uint8>& Payload, FString& OutError)
{
    TSharedPtr<FJsonObject> Object;
    FString Type;
    if (!ParseObject(Payload, Object, OutError)
        || !GetStringField(Object, TEXT("type"), Type, OutError)
        || !MatchesMessageType(Type, TEXT("cache_begin")))
    {
        return false;
    }

    TSharedPtr<FJsonValue> Value;
    int32 UploadId;
    if (!GetTypedField(Object, TEXT("upload_id"), EJson::Number, Value, OutError)
        || !GetExactInt(Value, UploadId))
    {
        OutError = TEXT("Field 'upload_id' must be an integer JSON number.");
        return false;
    }

    // Read the full shape before refusing an unsupported capability. Once
    // cache is negotiated, ParseCacheBegin owns the recoverable metadata codes.
    static const TCHAR* const MetadataFields[] = {
        TEXT("revision"), TEXT("fps"), TEXT("start_frame"), TEXT("end_frame"),
        TEXT("frame_count"), TEXT("payload_size")};
    for (const TCHAR* Field : MetadataFields)
    {
        if (!GetTypedField(Object, Field, EJson::Number, Value, OutError))
        {
            return false;
        }
    }
    return !Object->HasField(TEXT("version"))
        || GetTypedField(Object, TEXT("version"), EJson::Number, Value, OutError);
}
}

bool FMtoUProtocol::ValidateOptionalControlShape(const TArray<uint8>& Payload,
    const FString& Type, FString& OutError)
{
    if (MatchesMessageType(Type, TEXT("cache_enter"))) { return ParseCacheEnter(Payload, OutError); }
    if (MatchesMessageType(Type, TEXT("cache_end"))) { return ParseCacheEnd(Payload, OutError); }
    if (MatchesMessageType(Type, TEXT("cache_clear")))
    {
        int32 ClearId;
        return ParseCacheClear(Payload, ClearId, OutError);
    }
    if (MatchesMessageType(Type, TEXT("cache_begin")))
    {
        return ValidateCacheBeginShape(Payload, OutError);
    }
    if (MatchesMessageType(Type, TEXT("mode")))
    {
        FMtoUModeMessage Mode;
        return ParseMode(Payload, Mode, OutError);
    }
    if (MatchesMessageType(Type, TEXT("leave_linkage")))
    {
        FMtoULeaveLinkageMessage Leave;
        return ParseLeaveLinkage(Payload, Leave, OutError);
    }
    return false;
}

FString FMtoUProtocol::UndefinedTypeError(const FString& Type)
{
    return FString::Printf(TEXT("Message type '%s' is not defined by the protocol."), *Type);
}

const TCHAR* FMtoUProtocol::ErrorKindName(ESendErrorKind Kind)
{
    return Kind == ESendErrorKind::Scheduling ? TEXT("scheduling") : TEXT("failure");
}

bool FMtoUProtocol::ParseCacheBegin(
    const TArray<uint8>& Payload,
    FMtoUCacheBeginMessage& OutMessage,
    FString& OutError,
    FString& OutErrorCode)
{
    auto Fail = [&](const TCHAR* Code, FString Error)
    {
        OutErrorCode = Code;
        OutError = MoveTemp(Error);
        return false;
    };

    OutMessage = FMtoUCacheBeginMessage();
    OutError.Reset();
    OutErrorCode = TEXT("INVALID_MESSAGE");
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError))
    {
        return false;
    }

    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("cache_begin")))
    {
        return Fail(TEXT("INVALID_MESSAGE"), TEXT("Message type must be 'cache_begin'."));
    }

    // A version that differs is refused with its own code before any upload
    // state exists, so a mixed pair never starts a cache transfer.
    double VersionValue = 0.0;
    if (Object->TryGetNumberField(TEXT("version"), VersionValue)
        && static_cast<int32>(VersionValue) != FMtoUProtocol::Version)
    {
        return Fail(TEXT("PROTOCOL_VERSION_MISMATCH"),
                    FString::Printf(TEXT("Unsupported protocol version; expected %d."),
                                    FMtoUProtocol::Version));
    }

    // Upload identity is message structure: a mistyped or missing field is
    // structural garbage, while a well-typed out-of-range value is a
    // recoverable metadata rejection.
    TSharedPtr<FJsonValue> UploadIdValue;
    if (!GetTypedField(Object, TEXT("upload_id"), EJson::Number, UploadIdValue, OutError)
        || !GetExactInt(UploadIdValue, OutMessage.UploadId))
    {
        return Fail(TEXT("INVALID_MESSAGE"),
                    TEXT("Field 'upload_id' must be an integer JSON number."));
    }
    if (OutMessage.UploadId < 1)
    {
        return Fail(TEXT("CACHE_METADATA_INVALID"),
                    TEXT("Field 'upload_id' must be a positive integer."));
    }

    const auto RequireExactInt32 = [&](const TCHAR* Name, int32& OutValue) -> bool
    {
        TSharedPtr<FJsonValue> Value;
        int32 Parsed = 0;
        if (!GetTypedField(Object, Name, EJson::Number, Value, OutError)
            || !GetExactInt(Value, Parsed))
        {
            OutError = FString::Printf(
                TEXT("Field '%s' must be an integer JSON number."), Name);
            return false;
        }
        OutValue = Parsed;
        return true;
    };
    const auto RequireInt64 = [&](const TCHAR* Name, int64& OutValue) -> bool
    {
        TSharedPtr<FJsonValue> Value;
        int64 Parsed = 0;
        if (!GetTypedField(Object, Name, EJson::Number, Value, OutError)
            || !GetExactInt64(Value, Parsed))
        {
            OutError = FString::Printf(
                TEXT("Field '%s' must be an integer JSON number."), Name);
            return false;
        }
        OutValue = Parsed;
        return true;
    };

    if (!RequireExactInt32(TEXT("revision"), OutMessage.Revision))
    {
        return Fail(TEXT("CACHE_METADATA_INVALID"), OutError);
    }
    TSharedPtr<FJsonValue> FpsValue;
    if (!GetTypedField(Object, TEXT("fps"), EJson::Number, FpsValue, OutError)
        || !FpsValue->TryGetNumber(OutMessage.Fps) || !FMath::IsFinite(OutMessage.Fps))
    {
        return Fail(
            TEXT("CACHE_METADATA_INVALID"),
            TEXT("Field 'fps' must be a finite JSON number."));
    }
    if (OutMessage.Fps < MinCacheFps || OutMessage.Fps > MaxCacheFps)
    {
        return Fail(
            TEXT("CACHE_METADATA_INVALID"),
            FString::Printf(
                TEXT("Field 'fps' must be between %g and %g."),
                MinCacheFps,
                MaxCacheFps));
    }
    if (!RequireExactInt32(TEXT("start_frame"), OutMessage.StartFrame))
    {
        return Fail(TEXT("CACHE_METADATA_INVALID"), OutError);
    }
    if (!RequireExactInt32(TEXT("end_frame"), OutMessage.EndFrame))
    {
        return Fail(TEXT("CACHE_METADATA_INVALID"), OutError);
    }
    if (!RequireExactInt32(TEXT("frame_count"), OutMessage.FrameCount))
    {
        return Fail(TEXT("CACHE_METADATA_INVALID"), OutError);
    }
    // Overflow-safe range validation before any allocation: compute the span
    // in int64 so extreme start/end frames can never wrap in int32.
    const int64 FrameSpan = static_cast<int64>(OutMessage.EndFrame)
        - static_cast<int64>(OutMessage.StartFrame) + 1;
    if (FrameSpan < 1
        || FrameSpan != static_cast<int64>(OutMessage.FrameCount))
    {
        return Fail(
            TEXT("CACHE_METADATA_INVALID"),
            TEXT("Field 'frame_count' must cover the inclusive capture range."));
    }
    if (OutMessage.FrameCount < 1 || OutMessage.FrameCount > MaxCacheFrameCount)
    {
        return Fail(
            TEXT("CACHE_PAYLOAD_TOO_LARGE"),
            FString::Printf(
                TEXT("Field 'frame_count' must be between 1 and %d."),
                MaxCacheFrameCount));
    }
    if (!RequireInt64(TEXT("payload_size"), OutMessage.PayloadSize))
    {
        return Fail(TEXT("CACHE_METADATA_INVALID"), OutError);
    }
    if (OutMessage.PayloadSize < 1 || OutMessage.PayloadSize > MaxCachePayloadBytes)
    {
        return Fail(
            TEXT("CACHE_PAYLOAD_TOO_LARGE"),
            FString::Printf(
                TEXT("Declared payload_size %lld exceeds the transient limit of %lld bytes."),
                OutMessage.PayloadSize,
                MaxCachePayloadBytes));
    }
    OutErrorCode = TEXT("");
    return true;
}

bool FMtoUProtocol::ParseCacheEnd(const TArray<uint8>& Payload, FString& OutError)
{
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError))
    {
        return false;
    }
    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("cache_end")))
    {
        OutError = TEXT("Message type must be 'cache_end'.");
        return false;
    }
    return true;
}

bool ParseCacheTypeOnly(const TArray<uint8>& Payload, const TCHAR* ExpectedType, FString& OutError)
{
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError))
    {
        return false;
    }
    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, ExpectedType))
    {
        OutError = FString::Printf(TEXT("Message type must be '%s'."), ExpectedType);
        return false;
    }
    return true;
}

bool FMtoUProtocol::ParseCacheEnter(const TArray<uint8>& Payload, FString& OutError)
{
    return ParseCacheTypeOnly(Payload, TEXT("cache_enter"), OutError);
}

bool FMtoUProtocol::ParseCacheClear(
    const TArray<uint8>& Payload, int32& OutClearId, FString& OutError)
{
    OutClearId = INDEX_NONE;
    OutError.Reset();
    TSharedPtr<FJsonObject> Object;
    if (!ParseObject(Payload, Object, OutError))
    {
        return false;
    }
    FString Type;
    if (!GetStringField(Object, TEXT("type"), Type, OutError) || !MatchesMessageType(Type, TEXT("cache_clear")))
    {
        OutError = TEXT("Message type must be 'cache_clear'.");
        return false;
    }
    TSharedPtr<FJsonValue> ClearIdValue;
    if (!GetTypedField(Object, TEXT("clear_id"), EJson::Number, ClearIdValue, OutError)
        || !GetExactInt(ClearIdValue, OutClearId) || OutClearId < 1)
    {
        OutError = TEXT("Field 'clear_id' must be a positive int32 JSON number.");
        return false;
    }
    return true;
}

TArray<uint8> FMtoUProtocol::EncodeReady(
    const TArray<FName>& MissingInUnreal,
    const TArray<FName>& MissingInMaya,
    const TArray<FString>& BoneNameRemaps,
    const FString& Workflow,
    int32 TargetMorphCount,
    int32 AcceptedMorphCount,
    int32 NegotiatedRevision,
    int32 SessionId,
    const FString& ObjectId,
    int32 SetRevision,
    int32 SpaceRevision,
    const FString& TargetInstanceId)
{
    auto EncodeNames = [](const TArray<FName>& Names)
    {
        TArray<TSharedPtr<FJsonValue>> Values;
        Values.Reserve(Names.Num());
        for (const FName& Name : Names)
        {
            Values.Add(MakeShared<FJsonValueString>(Name.ToString()));
        }
        return Values;
    };
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("ready"));
    Object->SetStringField(TEXT("target_instance_id"), TargetInstanceId);
    Object->SetNumberField(TEXT("revision"), NegotiatedRevision);
    // v10 echoes the negotiated identity so a peer can refuse a reply that
    // belongs to another session, object set or common space.
    if (SessionId != INDEX_NONE)
    {
        Object->SetNumberField(TEXT("session_id"), SessionId);
    }
    if (!ObjectId.IsEmpty())
    {
        Object->SetStringField(TEXT("object_id"), ObjectId);
    }
    if (SetRevision != INDEX_NONE)
    {
        Object->SetNumberField(TEXT("set_revision"), SetRevision);
    }
    if (SpaceRevision != INDEX_NONE)
    {
        Object->SetNumberField(TEXT("space_revision"), SpaceRevision);
    }
    Object->SetArrayField(TEXT("missing_in_unreal"), EncodeNames(MissingInUnreal));
    Object->SetArrayField(TEXT("missing_in_maya"), EncodeNames(MissingInMaya));
    TArray<TSharedPtr<FJsonValue>> RemapValues;
    RemapValues.Reserve(BoneNameRemaps.Num());
    for (const FString& Remap : BoneNameRemaps)
    {
        RemapValues.Add(MakeShared<FJsonValueString>(Remap));
    }
    Object->SetArrayField(TEXT("bone_name_remaps"), RemapValues);
    Object->SetStringField(TEXT("workflow"), Workflow);
    Object->SetNumberField(TEXT("target_morph_count"), TargetMorphCount);
    Object->SetNumberField(TEXT("accepted_morph_count"), AcceptedMorphCount);
    return EncodeObject(Object);
}

namespace
{
const TCHAR* CharacterSpaceName(EMtoUCharacterSpace Mode)
{
    switch (Mode)
    {
    case EMtoUCharacterSpace::LevelWorld:
        return TEXT("level_world");
    case EMtoUCharacterSpace::BindingOrigin:
        return TEXT("binding_origin");
    }
    checkNoEntry();
    return TEXT("");
}

TSharedRef<FJsonObject> MakeAnchorObject(const FTransform& Placement)
{
    const auto VectorValues = [](const FVector& Value) -> TArray<TSharedPtr<FJsonValue>>
    {
        return {MakeShared<FJsonValueNumber>(Value.X),
            MakeShared<FJsonValueNumber>(Value.Y), MakeShared<FJsonValueNumber>(Value.Z)};
    };
    const TSharedRef<FJsonObject> Anchor = MakeShared<FJsonObject>();
    Anchor->SetArrayField(TEXT("location_cm"), VectorValues(Placement.GetLocation()));
    const FRotator Rotation = Placement.Rotator();
    const TSharedRef<FJsonObject> Degrees = MakeShared<FJsonObject>();
    Degrees->SetNumberField(TEXT("roll"), Rotation.Roll);
    Degrees->SetNumberField(TEXT("pitch"), Rotation.Pitch);
    Degrees->SetNumberField(TEXT("yaw"), Rotation.Yaw);
    Anchor->SetObjectField(TEXT("rotation_deg"), Degrees);
    Anchor->SetArrayField(TEXT("scale"), VectorValues(Placement.GetScale3D()));
    return Anchor;
}
}

TArray<uint8> FMtoUProtocol::EncodeHelloAck(
    int32 SessionId,
    bool bLinkage,
    bool bCache,
    bool bModel,
    const TArray<FMtoUHelloTarget>& Targets,
    const FMtoUCharacterSpace& CharacterSpace,
    const FString& SourceInstanceId,
    bool bRealtimeMetrics, bool bLinkageEndAck)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("hello_ack"));
    Object->SetStringField(TEXT("pose_contract"), TEXT("world_matrix_v1"));
    Object->SetStringField(TEXT("source_instance_id"), SourceInstanceId);
    Object->SetNumberField(TEXT("version"), FMtoUProtocol::Version);
    Object->SetNumberField(TEXT("session_id"), SessionId);

    Object->SetStringField(TEXT("ue_host_version"), FEngineVersion::Current().ToString());
    if (!PluginVersionName().IsEmpty())
    {
        Object->SetStringField(TEXT("ue_plugin_version"), PluginVersionName());
    }

    const TSharedRef<FJsonObject> Capabilities = MakeShared<FJsonObject>();
    Capabilities->SetBoolField(TEXT("linkage"), bLinkage);
    Capabilities->SetBoolField(TEXT("cache"), bCache);
    Capabilities->SetBoolField(TEXT("model"), bModel);
    if (bRealtimeMetrics)
    {
        Capabilities->SetBoolField(TEXT("realtime_metrics"), true);
    }
    if (bLinkage && bLinkageEndAck)
    {
        Capabilities->SetBoolField(TEXT("linkage_end_ack"), true);
    }
    Object->SetObjectField(TEXT("capabilities"), Capabilities);

    // The targets are the explicitly paired targets, primary first; the list
    // stays empty until the user pairs one, so nothing names a takeover early.
    TArray<TSharedPtr<FJsonValue>> TargetValues;
    for (const FMtoUHelloTarget& Target : Targets)
    {
        const TSharedRef<FJsonObject> Row = MakeShared<FJsonObject>();
        Row->SetStringField(TEXT("object_id"), Target.ObjectId);
        Row->SetStringField(TEXT("kind"), Target.Kind);
        Row->SetStringField(TEXT("binding_path"), Target.BindingPath);
        Row->SetStringField(TEXT("generation"), Target.Generation);
        TargetValues.Add(MakeShared<FJsonValueObject>(Row));
    }
    Object->SetArrayField(TEXT("targets"), TargetValues);

    const TSharedRef<FJsonObject> Space = MakeShared<FJsonObject>();
    Space->SetStringField(TEXT("mode"), CharacterSpaceName(CharacterSpace.Mode));
    Space->SetNumberField(TEXT("space_revision"), CharacterSpace.Revision);
    Space->SetObjectField(TEXT("anchor"), MakeAnchorObject(CharacterSpace.Anchor));
    Object->SetObjectField(TEXT("space"), Space);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeRealtimeMetrics(
    int32 SessionId, int32 SetRevision, int32 EditorFPS, TOptional<double> ApplyMs)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("realtime_metrics"));
    Object->SetNumberField(TEXT("session_id"), SessionId);
    Object->SetNumberField(TEXT("set_revision"), SetRevision);
    Object->SetNumberField(TEXT("editor_fps"), EditorFPS);
    if (ApplyMs.IsSet())
    {
        Object->SetNumberField(TEXT("apply_ms"), ApplyMs.GetValue());
    }
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeObjectRemoved(
    int32 SessionId,
    const FString& ObjectId,
    int32 SetRevision,
    bool bRestored,
    const FString& Detail)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("object_removed"));
    Object->SetNumberField(TEXT("session_id"), SessionId);
    Object->SetStringField(TEXT("object_id"), ObjectId);
    Object->SetNumberField(TEXT("set_revision"), SetRevision);
    Object->SetBoolField(TEXT("restored"), bRestored);
    Object->SetStringField(TEXT("detail"), Detail);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeModeState(
    int32 SessionId,
    int32 ModeRevision,
    const FString& Mode,
    const FString& Control,
    const FString& Detail,
    const FMtoUCharacterSpace& CharacterSpace, const FString& LeaveTarget)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("mode_state"));
    Object->SetNumberField(TEXT("session_id"), SessionId);
    Object->SetNumberField(TEXT("mode_revision"), ModeRevision);
    Object->SetStringField(TEXT("mode"), Mode);
    Object->SetStringField(TEXT("control"), Control);
    Object->SetStringField(TEXT("detail"), Detail);
    if (Mode == TEXT("linkage"))
    {
        Object->SetStringField(TEXT("space_mode"), CharacterSpaceName(CharacterSpace.Mode));
        Object->SetNumberField(TEXT("space_revision"), CharacterSpace.Revision);
        Object->SetObjectField(TEXT("anchor"), MakeAnchorObject(CharacterSpace.Anchor));
    }
    if (!LeaveTarget.IsEmpty())
    {
        Object->SetStringField(TEXT("leave_target"), LeaveTarget);
    }
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCameraTime(
    int32 SessionId,
    int32 SetRevision,
    int32 ModeRevision,
    int32 SpaceRevision,
    const FMtoUCameraTimeTarget& Target)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("camera_time"));
    Object->SetNumberField(TEXT("session_id"), SessionId);
    Object->SetNumberField(TEXT("set_revision"), SetRevision);
    Object->SetNumberField(TEXT("mode_revision"), ModeRevision);
    Object->SetNumberField(TEXT("space_revision"), SpaceRevision);
    Object->SetStringField(TEXT("eval_id"), Target.EvalId);
    Object->SetNumberField(TEXT("eval_serial"), Target.EvalSerial);
    Object->SetNumberField(TEXT("transport_serial"), Target.TransportSerial);
    Object->SetNumberField(TEXT("frame_serial"), Target.FrameSerial);

    const TSharedRef<FJsonObject> Time = MakeShared<FJsonObject>();
    Time->SetNumberField(TEXT("display_frame"), Target.DisplayFrame);
    Time->SetNumberField(TEXT("source_frame"), Target.DisplayFrame);
    Time->SetNumberField(TEXT("seconds"), Target.Seconds);
    Time->SetNumberField(TEXT("tick"), Target.DisplayFrame);
    {
        const TSharedRef<FJsonObject> DisplayRate = MakeShared<FJsonObject>();
        DisplayRate->SetNumberField(TEXT("numerator"), Target.DisplayRateNumerator);
        DisplayRate->SetNumberField(TEXT("denominator"), Target.DisplayRateDenominator);
        Time->SetObjectField(TEXT("display_rate"), DisplayRate);
        const TSharedRef<FJsonObject> TickResolution = MakeShared<FJsonObject>();
        TickResolution->SetNumberField(TEXT("numerator"), Target.TickNumerator);
        TickResolution->SetNumberField(TEXT("denominator"), Target.TickDenominator);
        Time->SetObjectField(TEXT("tick_resolution"), TickResolution);
        const TSharedRef<FJsonObject> PlaybackRange = MakeShared<FJsonObject>();
        PlaybackRange->SetNumberField(TEXT("start"), Target.PlaybackRangeStart);
        PlaybackRange->SetNumberField(TEXT("end"), Target.PlaybackRangeEnd);
        Time->SetObjectField(TEXT("playback_range"), PlaybackRange);
    }
    Object->SetObjectField(TEXT("time"), Time);
    Object->SetObjectField(TEXT("camera"), Target.Camera.IsValid()
        ? Target.Camera.ToSharedRef()
        : MakeShared<FJsonObject>());
    Object->SetObjectField(TEXT("gate"), Target.Gate.IsValid()
        ? Target.Gate.ToSharedRef()
        : MakeShared<FJsonObject>());
    if (!Target.CutStage.IsEmpty() || !Target.CutName.IsEmpty())
    {
        const TSharedRef<FJsonObject> Cut = MakeShared<FJsonObject>();
        Cut->SetStringField(TEXT("stage"), Target.CutStage);
        Cut->SetStringField(TEXT("name"), Target.CutName);
        Object->SetObjectField(TEXT("cut"), Cut);
    }
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeApplied(
    int32 SessionId,
    int32 ModeRevision,
    const FString& EvalId,
    int32 SampleSerial,
    bool bApplied,
    double AppliedDisplayFrame,
    double LagSeconds,
    const TArray<FMtoUAppliedComponent>& Components,
    const FString& Reason)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("applied"));
    Object->SetNumberField(TEXT("session_id"), SessionId);
    Object->SetNumberField(TEXT("mode_revision"), ModeRevision);
    Object->SetStringField(TEXT("eval_id"), EvalId);
    Object->SetNumberField(TEXT("sample_serial"), SampleSerial);
    Object->SetBoolField(TEXT("applied"), bApplied);
    Object->SetNumberField(TEXT("applied_display_frame"), AppliedDisplayFrame);
    Object->SetNumberField(TEXT("lag_seconds"), LagSeconds);
    TArray<TSharedPtr<FJsonValue>> ComponentValues;
    ComponentValues.Reserve(Components.Num());
    for (const FMtoUAppliedComponent& Component : Components)
    {
        const TSharedRef<FJsonObject> Row = MakeShared<FJsonObject>();
        Row->SetStringField(TEXT("object_id"), Component.ObjectId);
        Row->SetNumberField(TEXT("bones"), Component.BoneCount);
        Row->SetNumberField(TEXT("morphs"), Component.MorphCount);
        Row->SetNumberField(TEXT("parts"), Component.PartCount);
        ComponentValues.Add(MakeShared<FJsonValueObject>(Row));
    }
    Object->SetArrayField(TEXT("components"), ComponentValues);
    // A failed application must name its reason; an applied one reports none.
    Object->SetStringField(TEXT("reason"), Reason);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCacheReady(int32 UploadId, int32 NegotiatedRevision, int32 FrameCount)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_ready"));
    Object->SetNumberField(TEXT("upload_id"), UploadId);
    Object->SetNumberField(TEXT("revision"), NegotiatedRevision);
    Object->SetNumberField(TEXT("frame_count"), FrameCount);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCachePlaying(int32 UploadId, int32 PlayId, bool bLoopEnabled)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_playing"));
    Object->SetNumberField(TEXT("upload_id"), UploadId);
    Object->SetNumberField(TEXT("play_id"), PlayId);
    Object->SetBoolField(TEXT("loop"), bLoopEnabled);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCacheProgress(int32 PlayId, int32 AppliedFrames)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_progress"));
    Object->SetNumberField(TEXT("play_id"), PlayId);
    Object->SetNumberField(TEXT("applied"), AppliedFrames);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCachePaused(
    int32 PlayId, int32 AppliedFrames, TOptional<int32> SourceFrame)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_paused"));
    Object->SetNumberField(TEXT("play_id"), PlayId);
    Object->SetNumberField(TEXT("applied_frames"), AppliedFrames);
    if (SourceFrame.IsSet())
    {
        Object->SetNumberField(TEXT("source_frame"), SourceFrame.GetValue());
    }
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCacheResumed(
    int32 PlayId, int32 AppliedFrames, TOptional<int32> SourceFrame)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_resumed"));
    Object->SetNumberField(TEXT("play_id"), PlayId);
    Object->SetNumberField(TEXT("applied_frames"), AppliedFrames);
    if (SourceFrame.IsSet())
    {
        Object->SetNumberField(TEXT("source_frame"), SourceFrame.GetValue());
    }
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCacheSeeked(
    int32 PlayId, int32 SourceFrame, int32 AppliedFrames)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_seeked"));
    Object->SetNumberField(TEXT("play_id"), PlayId);
    Object->SetNumberField(TEXT("source_frame"), SourceFrame);
    Object->SetNumberField(TEXT("applied_frames"), AppliedFrames);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCacheLooped(int32 PlayId, int32 Round, int32 SourceFrame)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_looped"));
    Object->SetNumberField(TEXT("play_id"), PlayId);
    Object->SetNumberField(TEXT("round"), Round);
    Object->SetNumberField(TEXT("source_frame"), SourceFrame);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCacheLoopChanged(int32 PlayId, bool bLoopEnabled)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_loop_changed"));
    Object->SetNumberField(TEXT("play_id"), PlayId);
    Object->SetBoolField(TEXT("loop"), bLoopEnabled);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCacheComplete(
    int32 PlayId,
    int32 AppliedFrameCount,
    double ElapsedSeconds,
    bool bWholeCacheScope,
    int32 StartFrame,
    int32 EndFrame)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_complete"));
    Object->SetNumberField(TEXT("play_id"), PlayId);
    Object->SetNumberField(TEXT("applied_frame_count"), AppliedFrameCount);
    Object->SetNumberField(TEXT("elapsed_seconds"), ElapsedSeconds);
    Object->SetStringField(
        TEXT("scope"), bWholeCacheScope ? TEXT("cache") : TEXT("segment"));
    Object->SetNumberField(TEXT("start_frame"), StartFrame);
    Object->SetNumberField(TEXT("end_frame"), EndFrame);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCacheStopped(int32 PlayId)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_stopped"));
    Object->SetNumberField(TEXT("play_id"), PlayId);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeCacheCleared(int32 UploadId, int32 PlayId, int32 ClearId)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("cache_cleared"));
    Object->SetNumberField(TEXT("upload_id"), UploadId);
    Object->SetNumberField(TEXT("play_id"), PlayId);
    Object->SetNumberField(TEXT("clear_id"), ClearId);
    return EncodeObject(Object);
}

TArray<uint8> FMtoUProtocol::EncodeError(
    const FString& Code,
    const FString& Message,
    const FString& Details,
    int32 UploadId,
    int32 PlayId,
    ESendErrorKind Kind,
    const FString& EvalId,
    int32 SampleSerial)
{
    const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
    Object->SetStringField(TEXT("type"), TEXT("error"));
    Object->SetStringField(TEXT("code"), Code);
    Object->SetStringField(TEXT("message"), Message);
    Object->SetStringField(TEXT("details"), Details.IsEmpty() ? Message : Details);
    Object->SetStringField(TEXT("kind"), ErrorKindName(Kind));
    // A refused protocol version names this side's release, so Maya can show
    // both. The plugin version is left out when the descriptor was not read,
    // never replaced by a constant.
    if (Code == TEXT("PROTOCOL_VERSION_MISMATCH"))
    {
        Object->SetNumberField(TEXT("protocol_version"), Version);
        if (!GPluginVersionName.IsEmpty())
        {
            Object->SetStringField(TEXT("plugin_version"), GPluginVersionName);
        }
    }
    // An error that refuses a parsed group repeats the group's identity; Maya
    // frees the issued slot only when both name the sample it issued.
    if (!EvalId.IsEmpty() && SampleSerial != INDEX_NONE)
    {
        Object->SetStringField(TEXT("eval_id"), EvalId);
        Object->SetNumberField(TEXT("sample_serial"), SampleSerial);
    }
    // Cache-operation errors echo the owning identity so Maya can discard
    // late errors from older uploads or play attempts.
    if (UploadId > 0)
    {
        Object->SetNumberField(TEXT("upload_id"), UploadId);
    }
    if (PlayId > 0)
    {
        Object->SetNumberField(TEXT("play_id"), PlayId);
    }
    return EncodeObject(Object);
}

namespace
{
constexpr double StructuralRootTranslationToleranceCm = 0.01;
constexpr double StructuralRootRotationToleranceDeg = 0.01;
constexpr double StructuralRootRelativeScaleTolerance = 1.0e-4;
constexpr double StructuralRootShearTolerance = 1.0e-4;

bool DescribeBindCorrection(const FMatrix& Correction, FTransform& OutTransform)
{
    FMatrix CheckedInverse;
    if (!TryInverse(Correction, CheckedInverse) || Correction.Determinant() <= 0.0)
    {
        return false;
    }
    FMatrix Rotation = Correction;
    const FVector Scale = Rotation.ExtractScaling(0.0);
    if (Scale.ContainsNaN() || Scale.GetMin() <= UE_DOUBLE_SMALL_NUMBER)
    {
        return false;
    }
    const FVector X = Rotation.GetScaledAxis(EAxis::X);
    const FVector Y = Rotation.GetScaledAxis(EAxis::Y);
    const FVector Z = Rotation.GetScaledAxis(EAxis::Z);
    if (FMath::Abs(X | Y) > StructuralRootShearTolerance
        || FMath::Abs(X | Z) > StructuralRootShearTolerance
        || FMath::Abs(Y | Z) > StructuralRootShearTolerance)
    {
        return false;
    }
    OutTransform = FTransform(FQuat(Rotation).GetNormalized(), Correction.GetOrigin(), Scale);
    return OutTransform.IsValid();
}

bool BindCorrectionsAgree(const FTransform& A, const FTransform& B)
{
    if (FVector::Distance(A.GetLocation(), B.GetLocation()) > StructuralRootTranslationToleranceCm
        || FMath::RadiansToDegrees(A.GetRotation().AngularDistance(B.GetRotation()))
            > StructuralRootRotationToleranceDeg)
    {
        return false;
    }
    const FVector ScaleA = A.GetScale3D();
    const FVector ScaleB = B.GetScale3D();
    for (int32 Axis = 0; Axis < 3; ++Axis)
    {
        if (FMath::Abs(ScaleA[Axis] - ScaleB[Axis])
            > StructuralRootRelativeScaleTolerance * FMath::Max(ScaleA[Axis], ScaleB[Axis]))
        {
            return false;
        }
    }
    return true;
}
}

namespace
{
TOptional<FMatrix> FindStructuralRootCorrectionFromComponents(
    TConstArrayView<FMatrix> SourceBindComponentPose,
    TConstArrayView<FMatrix> SourceBindInverses,
    const FTransform& TargetRefRoot,
    TConstArrayView<FMtoUWeightedBoneReference> WeightedReferences,
    TFunctionRef<bool(FMtoUStructuralRootImportEvidence&)> ReadImportEvidence)
{
    if (WeightedReferences.Num() < 2)
    {
        return {};
    }
    const FMtoUWeightedBoneReference* First = &WeightedReferences[0];
    bool bDistinctBones = false;
    for (const FMtoUWeightedBoneReference& Reference : WeightedReferences)
    {
        if (Reference.BoneIndex <= 0 || !SourceBindComponentPose.IsValidIndex(Reference.BoneIndex))
        {
            return {};
        }
        bDistinctBones |= Reference.BoneIndex != First->BoneIndex;
        if (Reference.BoneIndex < First->BoneIndex)
        {
            First = &Reference;
        }
    }
    if (!bDistinctBones)
    {
        return {};
    }

    FTransform CommonTransform;
    const FMatrix CommonCorrection = First->ComponentPose * SourceBindInverses[First->BoneIndex];
    if (!DescribeBindCorrection(CommonCorrection, CommonTransform))
    {
        return {};
    }
    FTransform RootTransform;
    if (!DescribeBindCorrection(TargetRefRoot.ToMatrixWithScale() * SourceBindInverses[0], RootTransform)
        || BindCorrectionsAgree(RootTransform, CommonTransform))
    {
        return {};
    }

    // A shared bone may have several reference poses, one from each mesh
    // that weights it. Every one must corroborate the same correction.
    for (const FMtoUWeightedBoneReference& Reference : WeightedReferences)
    {
        FTransform Transform;
        if (!DescribeBindCorrection(Reference.ComponentPose * SourceBindInverses[Reference.BoneIndex], Transform)
            || !BindCorrectionsAgree(Transform, CommonTransform))
        {
            return {};
        }
    }

    // The weighted bones support a candidate pose. Only the original import
    // can show whether the unweighted root was actually saved in that pose.
    FMtoUStructuralRootImportEvidence Import;
    FTransform ProposedRoot;
    FTransform DefaultRoot;
    FTransform AnimationStart;
    if (!DescribeBindCorrection(CommonCorrection * SourceBindComponentPose[0], ProposedRoot)
        || !ReadImportEvidence(Import) || Import.SavedBindPoses.IsEmpty()
        || !DescribeBindCorrection(Import.DefaultPose, DefaultRoot)
        || !DescribeBindCorrection(Import.AnimationStart, AnimationStart)
        || !BindCorrectionsAgree(DefaultRoot, AnimationStart)
        || !BindCorrectionsAgree(DefaultRoot, TargetRefRoot)
        || !BindCorrectionsAgree(AnimationStart, TargetRefRoot))
    {
        return {};
    }
    FTransform FirstSavedRoot;
    if (!DescribeBindCorrection(Import.SavedBindPoses[0], FirstSavedRoot))
    {
        return {};
    }
    for (const FMatrix& SavedBind : Import.SavedBindPoses)
    {
        FTransform SavedRoot;
        if (!DescribeBindCorrection(SavedBind, SavedRoot)
            || !BindCorrectionsAgree(SavedRoot, FirstSavedRoot)
            || !BindCorrectionsAgree(SavedRoot, ProposedRoot)
            || BindCorrectionsAgree(SavedRoot, DefaultRoot)
            || BindCorrectionsAgree(SavedRoot, AnimationStart))
        {
            return {};
        }
    }
    return CommonCorrection;
}
}

TOptional<FMatrix> MtoUFindPoseStructuralRootCorrection(
    const FMtoUSourcePoseBinding& Source, const FTransform& TargetRefRoot,
    TConstArrayView<FMtoUWeightedBoneReference> WeightedReferences,
    TFunctionRef<bool(FMtoUStructuralRootImportEvidence&)> ReadImportEvidence)
{
    return FindStructuralRootCorrectionFromComponents(Source.GetBindComponents(),
        Source.GetBindComponentInverses(), TargetRefRoot, WeightedReferences, ReadImportEvidence);
}
