// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoUShotPackage.h"

#include "Containers/StringConv.h"
#include "Dom/JsonObject.h"
#include "HAL/PlatformFileManager.h"
#include "Hash/Blake3.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

THIRD_PARTY_INCLUDES_START
#include <openssl/sha.h>
THIRD_PARTY_INCLUDES_END

#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#else
#include "Misc/ScopeLock.h"
#include <cstdio>
#include <unistd.h>
#endif

namespace
{
constexpr TCHAR Schema[] = TEXT("mtou-shot-package/1");
constexpr TCHAR ManifestName[] = TEXT("shot_package.json");
constexpr TCHAR SceneName[] = TEXT("scene.fbx");
constexpr TCHAR SchemaUnsupported[] = TEXT("SHOT_PACKAGE_SCHEMA_UNSUPPORTED");
constexpr TCHAR MissingField[] = TEXT("SHOT_PACKAGE_MISSING_FIELD");
constexpr TCHAR InvalidField[] = TEXT("SHOT_PACKAGE_INVALID_FIELD");
constexpr TCHAR DuplicateShot[] = TEXT("SHOT_PACKAGE_DUPLICATE_SHOT");
constexpr TCHAR NonContiguousFrames[] = TEXT("SHOT_PACKAGE_NON_CONTIGUOUS_FRAMES");
constexpr TCHAR OrthographicCamera[] = TEXT("SHOT_PACKAGE_ORTHOGRAPHIC_CAMERA");
constexpr TCHAR PathUnwritable[] = TEXT("SHOT_EXPORT_PATH_UNWRITABLE");
constexpr TCHAR FbxFailed[] = TEXT("SHOT_EXPORT_FBX_FAILED");

template<typename Value>
struct TShotIdKeys : TDefaultMapHashableKeyFuncs<FString, Value, false>
{
    static bool Matches(const FString& A, const FString& B)
    {
        return A.Equals(B, ESearchCase::CaseSensitive);
    }
};

template<typename Value>
using TShotIdMap = TMap<FString, Value, FDefaultSetAllocator, TShotIdKeys<Value>>;

struct FShotJsonReadPolicy : FJsonSerializerPolicy_JsonObject
{
    static void AddValueToObject(StackState& State, const FString& Name, FValue& Value)
    {
        // v1 keys use lowercase ASCII. Discard any other spellings before the
        // engine's case-insensitive object map can merge them with a known key.
        for (const TCHAR Character : Name)
        {
            if (!(Character >= 'a' && Character <= 'z') && !(Character >= '0' && Character <= '9')
                && Character != '_')
            {
                return;
            }
        }
        FJsonSerializerPolicy_JsonObject::AddValueToObject(State, Name, Value);
    }
};

bool Fail(FMtoUShotPackageError& Error, const TCHAR* Code, FString Detail)
{
    if (Error.Code.IsEmpty())
    {
        Error = {Code, MoveTemp(Detail)};
    }
    return false;
}

bool IsText(const FString& Value)
{
    if (Value.IsEmpty())
    {
        return false;
    }
    for (int32 Index = 0; Index < Value.Len(); ++Index)
    {
        const uint32 CodePoint = Value[Index];
        if (CodePoint >= 0xd800 && CodePoint <= 0xdbff)
        {
            if (++Index == Value.Len() || Value[Index] < 0xdc00 || Value[Index] > 0xdfff)
            {
                return false;
            }
        }
        else if (CodePoint == 0 || (CodePoint >= 0xdc00 && CodePoint <= 0xdfff) || CodePoint > 0x10ffff)
        {
            return false;
        }
    }
    return true;
}

bool IsDigest(const FString& Value)
{
    if (Value.Len() != 64)
    {
        return false;
    }
    for (const TCHAR Character : Value)
    {
        if (!(Character >= '0' && Character <= '9') && !(Character >= 'a' && Character <= 'f'))
        {
            return false;
        }
    }
    return true;
}

bool IsAsciiDigit(TCHAR Character)
{
    return Character >= '0' && Character <= '9';
}

bool IsUtcTimestamp(const FString& Value)
{
    if (Value.Len() < 20 || Value[4] != '-' || Value[7] != '-' || Value[10] != 'T'
        || Value[13] != ':' || Value[16] != ':')
    {
        return false;
    }

    const auto ReadDigits = [&Value](int32 Start, int32 Count)
    {
        int32 Number = 0;
        for (int32 Index = Start; Index < Start + Count; ++Index)
        {
            if (!IsAsciiDigit(Value[Index]))
            {
                return -1;
            }
            Number = Number * 10 + (Value[Index] - '0');
        }
        return Number;
    };
    if (!FDateTime::Validate(ReadDigits(0, 4), ReadDigits(5, 2), ReadDigits(8, 2),
        ReadDigits(11, 2), ReadDigits(14, 2), ReadDigits(17, 2), 0))
    {
        return false;
    }

    int32 SuffixStart = 19;
    if (Value[SuffixStart] == '.')
    {
        const int32 FractionStart = ++SuffixStart;
        while (SuffixStart < Value.Len() && IsAsciiDigit(Value[SuffixStart]))
        {
            ++SuffixStart;
        }
        if (SuffixStart == FractionStart)
        {
            return false;
        }
    }

    const FStringView Suffix(*Value + SuffixStart, Value.Len() - SuffixStart);
    return Suffix.Equals(TEXT("Z"), ESearchCase::CaseSensitive)
        || Suffix.Equals(TEXT("+00:00"), ESearchCase::CaseSensitive);
}

/** One field definition drives both directions and checks required fields without JSON type coercion. */
class FShotObjectCodec
{
public:
    FShotObjectCodec(const TSharedRef<FJsonObject>& InObject, bool bInReading,
        const FString& InPath, FMtoUShotPackageError& InError)
        : Object(InObject), bReading(bInReading), Path(InPath), Error(InError)
    {
    }

    bool String(const TCHAR* Name, FString& Value, bool bDigest = false)
    {
        if (bReading)
        {
            const FJsonValue* Input = Get(Name, EJson::String);
            if (!Input)
            {
                return false;
            }
            Value = Input->AsString();
        }
        if (!(bDigest ? IsDigest(Value) : IsText(Value)))
        {
            return Reject(Name, bDigest ? TEXT("must be a lowercase SHA-256 hex string")
                : TEXT("must be a non-empty string with valid Unicode and no NUL characters"));
        }
        if (!bReading)
        {
            Object->SetStringField(Name, Value);
        }
        return true;
    }

    bool Bool(const TCHAR* Name, bool& Value)
    {
        if (bReading)
        {
            const FJsonValue* Input = Get(Name, EJson::Boolean);
            if (!Input)
            {
                return false;
            }
            Value = Input->AsBool();
        }
        else
        {
            Object->SetBoolField(Name, Value);
        }
        return true;
    }

    bool Number(const TCHAR* Name, double& Value, bool bPositive = false)
    {
        if (bReading)
        {
            const FJsonValue* Input = Get(Name, EJson::Number);
            if (!Input)
            {
                return false;
            }
            Value = Input->AsNumber();
        }
        if (!FMath::IsFinite(Value) || (bPositive && Value <= 0.0))
        {
            return Reject(Name, bPositive ? TEXT("must be finite and positive") : TEXT("must be finite"));
        }
        if (!bReading)
        {
            Object->SetNumberField(Name, Value);
        }
        return true;
    }

    template<typename IntegerType>
    bool Integer(const TCHAR* Name, IntegerType& Value,
        int64 Min = MIN_int32, int64 Max = MAX_int32)
    {
        double Raw = static_cast<double>(Value);
        if (!Number(Name, Raw))
        {
            return false;
        }
        if (Raw < static_cast<double>(Min) || Raw > static_cast<double>(Max)
            || FMath::TruncToDouble(Raw) != Raw)
        {
            return Reject(Name, FString::Printf(TEXT("must be an integer in [%lld, %lld]"), Min, Max));
        }
        Value = static_cast<IntegerType>(Raw);
        return true;
    }

    bool OptionalPositive(const TCHAR* Name, TOptional<double>& Value)
    {
        if (bReading)
        {
            const FJsonValue* Input = Get(Name);
            if (!Input)
            {
                return false;
            }
            if (Input->IsNull())
            {
                Value.Reset();
                return true;
            }
        }
        else if (!Value.IsSet())
        {
            Object->SetField(Name, MakeShared<FJsonValueNull>());
            return true;
        }
        double NumberValue = Value.Get(0.0);
        if (!Number(Name, NumberValue, true))
        {
            return false;
        }
        Value = NumberValue;
        return true;
    }

    template<typename Visit>
    bool Child(const TCHAR* Name, Visit&& VisitObject)
    {
        TSharedPtr<FJsonObject> ChildObject;
        if (bReading)
        {
            const FJsonValue* Input = Get(Name, EJson::Object);
            if (!Input)
            {
                return false;
            }
            ChildObject = Input->AsObject();
        }
        else
        {
            ChildObject = MakeShared<FJsonObject>();
            Object->SetObjectField(Name, ChildObject);
        }
        FShotObjectCodec ChildCodec(ChildObject.ToSharedRef(), bReading, Label(Name), Error);
        return VisitObject(ChildCodec);
    }

    template<typename ItemType, typename Visit>
    bool Objects(const TCHAR* Name, TArray<ItemType>& Items, Visit&& VisitObject)
    {
        if (bReading)
        {
            const FJsonValue* Input = Get(Name, EJson::Array);
            if (!Input)
            {
                return false;
            }
            const auto& Values = Input->AsArray();
            Items.Reset(Values.Num());
            for (int32 Index = 0; Index < Values.Num(); ++Index)
            {
                const FString ItemPath = FString::Printf(TEXT("%s[%d]"), *Label(Name), Index);
                if (Values[Index]->Type != EJson::Object)
                {
                    return Fail(Error, InvalidField, ItemPath + TEXT(" must be an object"));
                }
                FShotObjectCodec Item(Values[Index]->AsObject().ToSharedRef(), true, ItemPath, Error);
                if (!VisitObject(Item, Items.AddDefaulted_GetRef()))
                {
                    return false;
                }
            }
            return true;
        }
        TArray<TSharedPtr<FJsonValue>> Values;
        Values.Reserve(Items.Num());
        for (int32 Index = 0; Index < Items.Num(); ++Index)
        {
            const TSharedRef<FJsonObject> ChildObject = MakeShared<FJsonObject>();
            FShotObjectCodec Item(ChildObject, false,
                FString::Printf(TEXT("%s[%d]"), *Label(Name), Index), Error);
            if (!VisitObject(Item, Items[Index]))
            {
                return false;
            }
            Values.Add(MakeShared<FJsonValueObject>(ChildObject));
        }
        Object->SetArrayField(Name, Values);
        return true;
    }

    bool Strings(const TCHAR* Name, TArray<FString>& Items)
    {
        if (bReading)
        {
            const FJsonValue* Input = Get(Name, EJson::Array);
            if (!Input)
            {
                return false;
            }
            for (const auto& Value : Input->AsArray())
            {
                if (Value->Type != EJson::String || !IsText(Value->AsString()))
                {
                    return Reject(Name, TEXT("must contain non-empty strings"));
                }
                Items.Add(Value->AsString());
            }
            return true;
        }
        TArray<TSharedPtr<FJsonValue>> Values;
        for (const FString& Item : Items)
        {
            if (!IsText(Item))
            {
                return Reject(Name, TEXT("must contain non-empty strings"));
            }
            Values.Add(MakeShared<FJsonValueString>(Item));
        }
        Object->SetArrayField(Name, Values);
        return true;
    }

    bool FixedSceneName(bool bIncluded)
    {
        constexpr TCHAR Name[] = TEXT("fbx_file");
        if (!bReading)
        {
            if (bIncluded)
            {
                Object->SetStringField(Name, SceneName);
            }
            else
            {
                Object->SetField(Name, MakeShared<FJsonValueNull>());
            }
            return true;
        }
        const FJsonValue* Input = Get(Name);
        if (!Input)
        {
            return false;
        }
        if (bIncluded ? Input->Type != EJson::String || !Input->AsString().Equals(SceneName, ESearchCase::CaseSensitive)
            : !Input->IsNull())
        {
            return Reject(Name, TEXT("must be 'scene.fbx' when included and null otherwise"));
        }
        return true;
    }

    bool Reject(const TCHAR* Name, const FString& Detail, const TCHAR* Code = InvalidField)
    {
        return Fail(Error, Code, Label(Name) + TEXT(" ") + Detail);
    }

private:
    FString Label(const TCHAR* Name) const
    {
        return Path.IsEmpty() ? FString(Name) : Path + TEXT(".") + Name;
    }

    const FJsonValue* Get(const TCHAR* Name, EJson Type = EJson::None)
    {
        const TSharedPtr<FJsonValue> Input = Object->TryGetField(Name);
        if (!Input)
        {
            Reject(Name, TEXT("is required"), MissingField);
            return nullptr;
        }
        if (Type != EJson::None && Input->Type != Type)
        {
            Reject(Name, TEXT("has an invalid type"));
            return nullptr;
        }
        return Input.Get();
    }

    TSharedRef<FJsonObject> Object;
    bool bReading;
    FString Path;
    FMtoUShotPackageError& Error;
};

bool CodeRange(FShotObjectCodec& Object, FMtoUShotFrameRange& Range)
{
    return Object.Integer(TEXT("start_frame"), Range.StartFrame)
        && Object.Integer(TEXT("end_frame"), Range.EndFrame)
        && (Range.StartFrame <= Range.EndFrame
            || Object.Reject(TEXT("end_frame"), TEXT("must be at or after start_frame")));
}

bool CodeRate(FShotObjectCodec& Object, const TCHAR* Name, FFrameRate& Rate)
{
    return Object.Child(Name, [&](FShotObjectCodec& RateObject)
    {
        return RateObject.Integer(TEXT("numerator"), Rate.Numerator, 1)
            && RateObject.Integer(TEXT("denominator"), Rate.Denominator, 1);
    });
}

bool CodeExtent(FShotObjectCodec& Object, const TCHAR* Name, FIntPoint& Extent,
    const TCHAR* Width = TEXT("x"), const TCHAR* Height = TEXT("y"))
{
    return Object.Child(Name, [&](FShotObjectCodec& ExtentObject)
    {
        return ExtentObject.Integer(Width, Extent.X, 1) && ExtentObject.Integer(Height, Extent.Y, 1);
    });
}

bool CodeSource(FShotObjectCodec& Object, FMtoUShotPackageSource& Source)
{
    return Object.String(TEXT("sequence_name"), Source.SequenceName)
        && Object.String(TEXT("sequence_path"), Source.SequencePath)
        && Object.String(TEXT("exported_at"), Source.ExportedAt)
        && (IsUtcTimestamp(Source.ExportedAt)
            || Object.Reject(TEXT("exported_at"), TEXT("must be a valid UTC ISO 8601 timestamp")))
        && Object.String(TEXT("ue_host_version"), Source.UEHostVersion)
        && Object.String(TEXT("plugin_version"), Source.PluginVersion)
        && CodeRate(Object, TEXT("display_rate"), Source.DisplayRate)
        && CodeRate(Object, TEXT("tick_resolution"), Source.TickResolution)
        && Object.Child(TEXT("playback_range"), [&](FShotObjectCodec& Range)
        {
            return CodeRange(Range, Source.PlaybackRange);
        })
        && CodeExtent(Object, TEXT("output_resolution"), Source.OutputResolution, TEXT("width"), TEXT("height"))
        && Object.String(TEXT("shots_digest"), Source.ShotsDigest, true);
}

bool CodeShot(FShotObjectCodec& Object, FMtoUShotDefinition& Shot)
{
    return Object.String(TEXT("shot_id"), Shot.ShotId)
        && Object.String(TEXT("display_name"), Shot.DisplayName)
        && Object.String(TEXT("camera_name"), Shot.CameraName)
        && CodeRange(Object, Shot.Bounds)
        && Object.Objects(TEXT("ranges"), Shot.Ranges, CodeRange)
        && (!Shot.Ranges.IsEmpty() && Shot.Ranges[0].StartFrame == Shot.Bounds.StartFrame
            && Shot.Ranges.Last().EndFrame == Shot.Bounds.EndFrame
            || Object.Reject(TEXT("ranges"), TEXT("must match the shot's start and end frames")))
        && Object.String(TEXT("content_digest"), Shot.ContentDigest, true);
}

bool CodeVector(FShotObjectCodec& Object, const TCHAR* Name, FVector& Vector)
{
    return Object.Child(Name, [&](FShotObjectCodec& Axes)
    {
        return Axes.Number(TEXT("x"), Vector.X) && Axes.Number(TEXT("y"), Vector.Y)
            && Axes.Number(TEXT("z"), Vector.Z);
    });
}

bool CodeCamera(FShotObjectCodec& Object, FMtoUShotCamera& Camera)
{
    return Object.String(TEXT("projection_mode"), Camera.ProjectionMode)
        && (Camera.ProjectionMode.Equals(TEXT("perspective"), ESearchCase::CaseSensitive)
            || Object.Reject(TEXT("projection_mode"), TEXT("must be perspective"), OrthographicCamera))
        && CodeVector(Object, TEXT("location"), Camera.LocationCm)
        && CodeVector(Object, TEXT("right"), Camera.Right)
        && CodeVector(Object, TEXT("up"), Camera.Up)
        && CodeVector(Object, TEXT("forward"), Camera.Forward)
        && Object.Number(TEXT("focal_length_mm"), Camera.FocalLengthMm, true)
        && Object.Number(TEXT("sensor_width_mm"), Camera.SensorWidthMm, true)
        && Object.Number(TEXT("sensor_height_mm"), Camera.SensorHeightMm, true)
        && Object.Number(TEXT("sensor_aspect_ratio"), Camera.SensorAspectRatio, true)
        && Object.Number(TEXT("rendered_aspect_ratio"), Camera.RenderedAspectRatio, true)
        && Object.Number(TEXT("squeeze_factor"), Camera.SqueezeFactor, true)
        && Object.Number(TEXT("f_stop"), Camera.FStop, true)
        && Object.Number(TEXT("near_clip_cm"), Camera.NearClipCm, true)
        && Object.Number(TEXT("sensor_horizontal_offset_mm"), Camera.SensorHorizontalOffsetMm)
        && Object.Number(TEXT("sensor_vertical_offset_mm"), Camera.SensorVerticalOffsetMm)
        && Object.String(TEXT("aspect_axis_constraint"), Camera.AspectAxisConstraint)
        && (Camera.AspectAxisConstraint.Equals(TEXT("MaintainXFOV"), ESearchCase::CaseSensitive)
            || Camera.AspectAxisConstraint.Equals(TEXT("MaintainYFOV"), ESearchCase::CaseSensitive)
            || Camera.AspectAxisConstraint.Equals(TEXT("MaintainMajorAxisFOV"), ESearchCase::CaseSensitive)
            || Object.Reject(TEXT("aspect_axis_constraint"), TEXT("must name a supported axis constraint")))
        && Object.Bool(TEXT("constrain_aspect_ratio"), Camera.bConstrainAspectRatio)
        && Object.Bool(TEXT("depth_of_field"), Camera.bDepthOfField)
        && Object.String(TEXT("focus_method"), Camera.FocusMethod)
        && Object.Number(TEXT("focus_distance_cm"), Camera.FocusDistanceCm)
        && (Camera.FocusDistanceCm >= 0.0 || Object.Reject(TEXT("focus_distance_cm"), TEXT("must be nonnegative")))
        && Object.OptionalPositive(TEXT("far_clip_cm"), Camera.FarClipCm)
        && (!Camera.FarClipCm.IsSet() || Camera.FarClipCm.GetValue() > Camera.NearClipCm
            || Object.Reject(TEXT("far_clip_cm"), TEXT("must exceed near_clip_cm")));
}

bool CodeCheckpoint(FShotObjectCodec& Object, FMtoUShotCheckpoint& Checkpoint)
{
    return Object.String(TEXT("id"), Checkpoint.Id)
        && CodeVector(Object, TEXT("world_cm"), Checkpoint.WorldCm)
        && Object.Child(TEXT("ndc"), [&](FShotObjectCodec& Ndc)
        {
            return Ndc.Number(TEXT("x"), Checkpoint.Ndc.X)
                && Ndc.Number(TEXT("y"), Checkpoint.Ndc.Y)
                && (FMath::Abs(Checkpoint.Ndc.X) <= 1.0 && FMath::Abs(Checkpoint.Ndc.Y) <= 1.0
                    || Ndc.Reject(TEXT("x/y"), TEXT("must lie inside [-1, 1]")));
        });
}

bool CodeFrame(FShotObjectCodec& Object, FMtoUShotFrame& Frame)
{
    return Object.Integer(TEXT("display_frame"), Frame.DisplayFrame)
        && Object.String(TEXT("shot_id"), Frame.ShotId)
        && Object.Child(TEXT("camera"), [&](FShotObjectCodec& Camera) { return CodeCamera(Camera, Frame.Camera); })
        && Object.Child(TEXT("gate"), [&](FShotObjectCodec& Gate)
        {
            return CodeExtent(Gate, TEXT("output_resolution"), Frame.Gate.OutputResolution)
                && CodeExtent(Gate, TEXT("aperture_resolution"), Frame.Gate.ApertureResolution)
                && Gate.Number(TEXT("pixel_aspect_ratio"), Frame.Gate.PixelAspectRatio, true);
        })
        && Object.Objects(TEXT("checkpoints"), Frame.Checkpoints, CodeCheckpoint);
}

bool CodeScene(FShotObjectCodec& Object, FMtoUShotPackageScene& Scene)
{
    constexpr int64 JsonMaxExactInteger = (1LL << 53) - 1;
    if (!Object.Bool(TEXT("included"), Scene.bIncluded))
    {
        return false;
    }
    const int64 Min = Scene.bIncluded ? 1 : 0;
    const int64 Max = Scene.bIncluded ? JsonMaxExactInteger : 0;
    return Object.Integer(TEXT("object_count"), Scene.ObjectCount, Min, Max)
        && Object.Integer(TEXT("triangle_count"), Scene.TriangleCount, Min, Max)
        && Object.FixedSceneName(Scene.bIncluded);
}

bool CodePackage(FShotObjectCodec& Object, FMtoUShotPackageData& Data)
{
    return Object.Child(TEXT("source"), [&](FShotObjectCodec& Source) { return CodeSource(Source, Data.Source); })
        && Object.Objects(TEXT("shots"), Data.Shots, CodeShot)
        && Object.Objects(TEXT("frames"), Data.Frames, CodeFrame)
        && Object.Strings(TEXT("approximations"), Data.Approximations)
        && Object.Child(TEXT("scene"), [&](FShotObjectCodec& Scene) { return CodeScene(Scene, Data.Scene); });
}

bool ValidateCoverage(const FMtoUShotPackageData& Data, FMtoUShotPackageError& Error)
{
    TShotIdMap<TArray<FMtoUShotFrameRange>> RangesByShot;
    for (const FMtoUShotDefinition& Shot : Data.Shots)
    {
        if (RangesByShot.Contains(Shot.ShotId))
        {
            return Fail(Error, DuplicateShot, TEXT("duplicate shot_id: ") + Shot.ShotId);
        }
        RangesByShot.Add(Shot.ShotId);
    }
    const int64 Start = Data.Source.PlaybackRange.StartFrame;
    const int64 End = Data.Source.PlaybackRange.EndFrame;
    if (Data.Frames.IsEmpty() || End - Start + 1 != Data.Frames.Num())
    {
        return Fail(Error, NonContiguousFrames, TEXT("frames must cover the full playback range"));
    }
    for (int32 Index = 0; Index < Data.Frames.Num(); ++Index)
    {
        const FMtoUShotFrame& Frame = Data.Frames[Index];
        TArray<FMtoUShotFrameRange>* Ranges = RangesByShot.Find(Frame.ShotId);
        if (Frame.DisplayFrame != Start + Index || !Ranges)
        {
            return Fail(Error, NonContiguousFrames, TEXT("frames must be consecutive and reference declared shots"));
        }
        if (!Ranges->IsEmpty() && static_cast<int64>(Ranges->Last().EndFrame) + 1 == Frame.DisplayFrame)
        {
            Ranges->Last().EndFrame = Frame.DisplayFrame;
        }
        else
        {
            Ranges->Add({Frame.DisplayFrame, Frame.DisplayFrame});
        }

        const FIntPoint Output = Data.Source.OutputResolution;
        const FIntPoint Aperture = Frame.Gate.ApertureResolution;
        if (Frame.Gate.OutputResolution != Output || Aperture.X > Output.X || Aperture.Y > Output.Y
            || Frame.Gate.PixelAspectRatio != Data.Frames[0].Gate.PixelAspectRatio)
        {
            return Fail(Error, InvalidField, TEXT("frame gate must agree with the global output and pixel aspect"));
        }
        TShotIdMap<bool> CheckpointIds;
        for (const FMtoUShotCheckpoint& Checkpoint : Frame.Checkpoints)
        {
            CheckpointIds.Add(Checkpoint.Id, true);
        }
        if (Frame.Checkpoints.Num() != 5 || CheckpointIds.Num() != 5)
        {
            return Fail(Error, InvalidField, TEXT("each frame must contain five distinct checkpoints"));
        }
    }
    for (const FMtoUShotDefinition& Shot : Data.Shots)
    {
        if (RangesByShot.FindChecked(Shot.ShotId) != Shot.Ranges)
        {
            return Fail(Error, InvalidField, TEXT("shot ranges do not match the contiguous frame runs of ") + Shot.ShotId);
        }
    }
    return true;
}

/** The v1 fingerprint layout uses little-endian integers and IEEE-754 doubles. */
class FShotDigestInput
{
public:
    void Integer(int32 Value)
    {
        LittleEndian(static_cast<uint32>(Value));
    }

    void Bool(bool Value)
    {
        Bytes.Add(Value ? 1 : 0);
    }

    void Number(double Value)
    {
        // Treat positive and negative zero as the same value.
        if (Value == 0.0)
        {
            LittleEndian(uint64(0));
            return;
        }
        uint64 Bits;
        static_assert(sizeof(Bits) == sizeof(Value));
        FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
        LittleEndian(Bits);
    }

    void Vector(const FVector& Value)
    {
        Number(Value.X);
        Number(Value.Y);
        Number(Value.Z);
    }

    void String(const FString& Value)
    {
        const FTCHARToUTF8 Utf8(*Value, Value.Len());
        Integer(Utf8.Length());
        Bytes.Append(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
    }

    void Hash(uint8 (&Out)[SHA256_DIGEST_LENGTH]) const
    {
        SHA256(Bytes.GetData(), Bytes.Num(), Out);
    }

    void RawHash(const uint8 (&Hash)[SHA256_DIGEST_LENGTH])
    {
        Bytes.Append(Hash, UE_ARRAY_COUNT(Hash));
    }

private:
    template<typename UInt>
    void LittleEndian(UInt Value)
    {
        for (size_t Index = 0; Index < sizeof(UInt); ++Index)
        {
            Bytes.Add(static_cast<uint8>(Value));
            Value >>= 8;
        }
    }

    TArray<uint8> Bytes;
};

void HashFrame(FShotDigestInput& Input, const FMtoUShotFrame& Frame)
{
    const FMtoUShotCamera& Camera = Frame.Camera;
    Input.Integer(Frame.DisplayFrame);
    Input.Vector(Camera.LocationCm);
    Input.Vector(Camera.Right);
    Input.Vector(Camera.Up);
    Input.Vector(Camera.Forward);
    for (const double Value : {Camera.FocalLengthMm, Camera.SensorWidthMm, Camera.SensorHeightMm,
        Camera.SensorAspectRatio, Camera.RenderedAspectRatio, Camera.SqueezeFactor, Camera.FStop,
        Camera.NearClipCm, Camera.SensorHorizontalOffsetMm, Camera.SensorVerticalOffsetMm})
    {
        Input.Number(Value);
    }
    Input.String(Camera.AspectAxisConstraint);
    Input.Bool(Camera.bConstrainAspectRatio);
    Input.String(Camera.FocusMethod);
    Input.Number(Camera.FocusDistanceCm);
    Input.Bool(Camera.bDepthOfField);
    Input.Bool(Camera.FarClipCm.IsSet());
    if (Camera.FarClipCm.IsSet())
    {
        Input.Number(Camera.FarClipCm.GetValue());
    }
    Input.Integer(Frame.Gate.ApertureResolution.X);
    Input.Integer(Frame.Gate.ApertureResolution.Y);
    Input.Number(Frame.Gate.PixelAspectRatio);
}

FString ComputeDigests(const FMtoUShotPackageData& Data, TShotIdMap<FString>& OutShotDigests)
{
    TShotIdMap<FShotDigestInput> ByShot;
    for (const FMtoUShotDefinition& Shot : Data.Shots)
    {
        FShotDigestInput& Input = ByShot.Add(Shot.ShotId);
        Input.Integer(Data.Source.DisplayRate.Numerator);
        Input.Integer(Data.Source.DisplayRate.Denominator);
        Input.Integer(Data.Source.OutputResolution.X);
        Input.Integer(Data.Source.OutputResolution.Y);
        Input.Integer(Shot.Ranges.Num());
        for (const FMtoUShotFrameRange& Range : Shot.Ranges)
        {
            Input.Integer(Range.StartFrame);
            Input.Integer(Range.EndFrame);
        }
    }
    for (const FMtoUShotFrame& Frame : Data.Frames)
    {
        HashFrame(ByShot.FindChecked(Frame.ShotId), Frame);
    }
    TArray<FString> ShotIds;
    ByShot.GenerateKeyArray(ShotIds);
    ShotIds.Sort([](const FString& A, const FString& B)
    {
        const FTCHARToUTF8 AUtf8(*A);
        const FTCHARToUTF8 BUtf8(*B);
        const int32 Compare = FMemory::Memcmp(AUtf8.Get(), BUtf8.Get(), FMath::Min(AUtf8.Length(), BUtf8.Length()));
        return Compare == 0 ? AUtf8.Length() < BUtf8.Length() : Compare < 0;
    });
    FShotDigestInput Root;
    for (const FString& ShotId : ShotIds)
    {
        uint8 Digest[SHA256_DIGEST_LENGTH];
        ByShot.FindChecked(ShotId).Hash(Digest);
        OutShotDigests.Add(ShotId, BytesToHex(Digest, UE_ARRAY_COUNT(Digest)).ToLower());
        Root.String(ShotId);
        Root.RawHash(Digest);
    }
    uint8 Digest[SHA256_DIGEST_LENGTH];
    Root.Hash(Digest);
    return BytesToHex(Digest, UE_ARRAY_COUNT(Digest)).ToLower();
}

bool IsLink(IPlatformFile& Files, const FString& Path)
{
    return Files.IsSymlink(*Path) == ESymlinkResult::Symlink;
}

bool AtomicPublish(const FString& To, const FString& From, bool bReplace)
{
#if PLATFORM_WINDOWS
    const DWORD Flags = MOVEFILE_WRITE_THROUGH | (bReplace ? MOVEFILE_REPLACE_EXISTING : 0);
    return ::MoveFileExW(*From, *To, Flags) != 0;
#else
    return bReplace ? std::rename(TCHAR_TO_UTF8(*From), TCHAR_TO_UTF8(*To)) == 0
        : ::link(TCHAR_TO_UTF8(*From), TCHAR_TO_UTF8(*To)) == 0;
#endif
}

#if PLATFORM_WINDOWS
bool PublishNewScene(const FString& To, const FString& From, HANDLE& PublishedFile)
{
    // Retain the file handle through manifest publication so rollback can
    // remove this exact file, and no other writer can delete or rename it first.
    const HANDLE File = ::CreateFileW(*From, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (File == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    FString Target = To;
    FPaths::MakePlatformFilename(Target);
    const DWORD PathBytes = Target.Len() * sizeof(TCHAR);
    TArray<uint8> Buffer;
    Buffer.SetNumZeroed(sizeof(FILE_RENAME_INFO) + PathBytes);
    FILE_RENAME_INFO& Rename = *reinterpret_cast<FILE_RENAME_INFO*>(Buffer.GetData());
    Rename.FileNameLength = PathBytes;
    FMemory::Memcpy(Rename.FileName, *Target, PathBytes);
    if (!::SetFileInformationByHandle(File, FileRenameInfo, &Rename, Buffer.Num()))
    {
        ::CloseHandle(File);
        return false;
    }
    PublishedFile = File;
    return true;
}
#endif
}

bool FMtoUShotPackage::Parse(const FString& Json, FMtoUShotPackageData& OutData, FMtoUShotPackageError& OutError)
{
    OutError = {};
    TSharedPtr<FJsonObject> Root;
    if (!TJsonSerializer<FShotJsonReadPolicy>::Deserialize(TJsonReaderFactory<>::Create(Json), Root)
        || !Root.IsValid())
    {
        return Fail(OutError, InvalidField, TEXT("shot_package.json must be a JSON object"));
    }
    const TSharedPtr<FJsonValue> SchemaField = Root->TryGetField(TEXT("schema"));
    if (!SchemaField || SchemaField->Type != EJson::String
        || !SchemaField->AsString().Equals(Schema, ESearchCase::CaseSensitive))
    {
        return Fail(OutError, SchemaUnsupported, TEXT("schema must be mtou-shot-package/1"));
    }
    FMtoUShotPackageData Parsed;
    FShotObjectCodec Codec(Root.ToSharedRef(), true, FString(), OutError);
    if (!CodePackage(Codec, Parsed) || !ValidateCoverage(Parsed, OutError))
    {
        return false;
    }
    TShotIdMap<FString> ShotDigests;
    const FString RootDigest = ComputeDigests(Parsed, ShotDigests);
    for (const FMtoUShotDefinition& Shot : Parsed.Shots)
    {
        if (Shot.ContentDigest != ShotDigests.FindChecked(Shot.ShotId))
        {
            return Fail(OutError, InvalidField, TEXT("content_digest does not match shot_id: ") + Shot.ShotId);
        }
    }
    if (Parsed.Source.ShotsDigest != RootDigest)
    {
        return Fail(OutError, InvalidField, TEXT("shots_digest does not match the shots"));
    }
    OutData = MoveTemp(Parsed);
    return true;
}

FString FMtoUShotPackage::ShotsDigest(const FMtoUShotPackageData& Data)
{
    FMtoUShotPackageError Error;
    TShotIdMap<FString> ShotDigests;
    return ValidateCoverage(Data, Error) ? ComputeDigests(Data, ShotDigests) : FString();
}

bool FMtoUShotPackage::Serialize(const FMtoUShotPackageData& Data, FString& OutJson, FMtoUShotPackageError& OutError,
    FString* OutShotsDigest)
{
    OutError = {};
    if (!ValidateCoverage(Data, OutError))
    {
        return false;
    }
    FMtoUShotPackageData ToWrite = Data;
    TShotIdMap<FString> ShotDigests;
    ToWrite.Source.ShotsDigest = ComputeDigests(Data, ShotDigests);
    for (FMtoUShotDefinition& Shot : ToWrite.Shots)
    {
        Shot.ContentDigest = ShotDigests.FindChecked(Shot.ShotId);
    }
    const TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
    Root->SetStringField(TEXT("schema"), Schema);
    FShotObjectCodec Codec(Root, false, FString(), OutError);
    if (!CodePackage(Codec, ToWrite))
    {
        return false;
    }
    OutJson.Reset();
    const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
        TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&OutJson);
    if (!FJsonSerializer::Serialize(Root, Writer))
    {
        return Fail(OutError, InvalidField, TEXT("could not serialize shot_package.json"));
    }
    if (OutShotsDigest)
    {
        *OutShotsDigest = ToWrite.Source.ShotsDigest;
    }
    return true;
}

bool FMtoUShotPackage::Inspect(const FString& Directory, const FString& SequencePath,
    FMtoUShotDestination& OutDestination, FMtoUShotPackageError& OutError)
{
    OutError = {};
    IPlatformFile& Files = FPlatformFileManager::Get().GetPlatformFile();
    FString FullDirectory = FPaths::ConvertRelativePathToFull(Directory);
    FPaths::NormalizeDirectoryName(FullDirectory);
    if (Directory.IsEmpty() || IsLink(Files, FullDirectory) || Files.FileExists(*FullDirectory))
    {
        return Fail(OutError, PathUnwritable, TEXT("invalid package directory"));
    }
    OutDestination = {};
    OutDestination.Directory = FullDirectory;
    OutDestination.SequencePath = SequencePath;
    const FString Manifest = FullDirectory / ManifestName;
    const FString Fbx = FullDirectory / SceneName;
    if (IsLink(Files, Manifest) || IsLink(Files, Fbx)
        || Files.DirectoryExists(*Manifest) || Files.DirectoryExists(*Fbx))
    {
        return Fail(OutError, PathUnwritable, TEXT("a package filename is occupied by a directory or link"));
    }

    bool bOwnedScene = false;
    const bool bHasManifest = Files.FileExists(*Manifest);
    if (bHasManifest)
    {
        FString PreviousJson;
        FMtoUShotPackageData Previous;
        FMtoUShotPackageError PreviousError;
        if (!FFileHelper::LoadFileToString(PreviousJson, *Manifest)
            || !Parse(PreviousJson, Previous, PreviousError)
            || !Previous.Source.SequencePath.Equals(SequencePath, ESearchCase::CaseSensitive))
        {
            return Fail(OutError, PathUnwritable, TEXT("an existing manifest belongs to another package or is invalid"));
        }
        bOwnedScene = Previous.Scene.bIncluded;
        OutDestination.ManifestHash = LexToString(FBlake3::HashBuffer(*PreviousJson, PreviousJson.Len() * sizeof(TCHAR)));
    }

    const bool bHasScene = Files.FileExists(*Fbx);
    if ((bHasScene && !bOwnedScene) || (bHasManifest && Files.IsReadOnly(*Manifest))
        || (bHasScene && Files.IsReadOnly(*Fbx)))
    {
        return Fail(OutError, PathUnwritable, TEXT("a package filename is occupied by an unrelated or read-only file"));
    }

    if (bHasScene)
    {
        TUniquePtr<IFileHandle> File(Files.OpenRead(*Fbx));
        int64 Remaining = File ? File->Size() : 0;
        if (Remaining <= 0)
        {
            return Fail(OutError, PathUnwritable, TEXT("could not read the existing scene.fbx"));
        }
        FBlake3 Hasher;
        TArray<uint8> Buffer;
        Buffer.SetNumUninitialized(1024 * 1024);
        while (Remaining > 0)
        {
            const int64 Count = FMath::Min<int64>(Remaining, Buffer.Num());
            if (!File->Read(Buffer.GetData(), Count))
            {
                return Fail(OutError, PathUnwritable, TEXT("could not verify the existing scene.fbx"));
            }
            Hasher.Update(Buffer.GetData(), Count);
            Remaining -= Count;
        }
        OutDestination.SceneHash = LexToString(Hasher.Finalize());
    }
    return true;
}

bool FMtoUShotPackage::Write(const FString& Directory, const FMtoUShotPackageData& Data,
    TFunctionRef<bool(const FString&, FString&)> ExportScene, FMtoUShotPackageError& OutError,
    const FMtoUShotDestination* Expected, bool bRemovePreviousScene)
{
    FString Json;
    if (!Serialize(Data, Json, OutError))
    {
        return false;
    }

    IPlatformFile& Files = FPlatformFileManager::Get().GetPlatformFile();
    FString FullDirectory = FPaths::ConvertRelativePathToFull(Directory);
    FPaths::NormalizeDirectoryName(FullDirectory);
    if (Directory.IsEmpty() || IsLink(Files, FullDirectory) || !Files.CreateDirectoryTree(*FullDirectory))
    {
        return Fail(OutError, PathUnwritable, TEXT("could not use the selected package directory"));
    }

#if PLATFORM_WINDOWS
    // Exclusive creation serializes writers in this directory across editors
    // without claiming a pre-existing file. The OS removes our lock on close.
    const FString LockPath = FullDirectory / TEXT(".mtou-shot-package.lock");
    const HANDLE PublishLock = ::CreateFileW(*LockPath, DELETE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (PublishLock == INVALID_HANDLE_VALUE)
    {
        return Fail(OutError, PathUnwritable, TEXT("could not acquire the package directory lock"));
    }
    ON_SCOPE_EXIT { ::CloseHandle(PublishLock); };
#else
    static FCriticalSection Publishing;
    FScopeLock PublishLock(&Publishing);
#endif

    const FString Manifest = FullDirectory / ManifestName;
    const FString Fbx = FullDirectory / SceneName;
    const bool bConfirmedRemoval = Expected && bRemovePreviousScene;
    FMtoUShotDestination Original;
    if (!Expected)
    {
        if (!Inspect(FullDirectory, Data.Source.SequencePath, Original, OutError))
        {
            return false;
        }
        Expected = &Original;
    }
    const bool bHasScene = !Expected->SceneHash.IsEmpty();
    const bool bHasManifest = !Expected->ManifestHash.IsEmpty();
    if (bHasScene && !Data.Scene.bIncluded && !bConfirmedRemoval)
    {
        return Fail(OutError, PathUnwritable, TEXT("removing scene.fbx requires explicit replacement of the inspected package"));
    }

    const FString Temporary = FullDirectory / (TEXT(".mtou-") + FGuid::NewGuid().ToString(EGuidFormats::Digits));
    const FString StagedJson = Temporary + TEXT(".json");
    const FString StagedFbx = Temporary + TEXT(".fbx");
    const FString PreviousFbx = Temporary + TEXT(".previous.fbx");
    bool bKeepBackup = false;
    ON_SCOPE_EXIT
    {
        Files.DeleteFile(*StagedJson);
        Files.DeleteFile(*StagedFbx);
        if (!bKeepBackup)
        {
            Files.DeleteFile(*PreviousFbx);
        }
    };
    if (!FFileHelper::SaveStringToFile(Json, *StagedJson, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
    {
        return Fail(OutError, PathUnwritable, TEXT("could not stage shot_package.json"));
    }
    if (Data.Scene.bIncluded)
    {
        FString Detail;
        if (!ExportScene(StagedFbx, Detail) || IsLink(Files, StagedFbx) || Files.FileSize(*StagedFbx) <= 0)
        {
            return Fail(OutError, FbxFailed, Detail.IsEmpty() ? TEXT("could not stage scene.fbx") : MoveTemp(Detail));
        }
    }

    if (bHasScene && (IsLink(Files, Fbx) || !Files.CopyFile(*PreviousFbx, *Fbx)))
    {
        return Fail(OutError, PathUnwritable, TEXT("could not preserve the previous scene.fbx"));
    }
    // Recheck after the potentially long export and backup, immediately before publication.
    FMtoUShotDestination Current;
    if (!Inspect(FullDirectory, Data.Source.SequencePath, Current, OutError) || Current != *Expected)
    {
        return Fail(OutError, PathUnwritable, TEXT("the destination changed during export"));
    }
#if PLATFORM_WINDOWS
    HANDLE PublishedScene = INVALID_HANDLE_VALUE;
    ON_SCOPE_EXIT
    {
        if (PublishedScene != INVALID_HANDLE_VALUE)
        {
            ::CloseHandle(PublishedScene);
        }
    };
    const auto PublishScene = [&]()
    {
        return bHasScene ? AtomicPublish(Fbx, StagedFbx, true) : PublishNewScene(Fbx, StagedFbx, PublishedScene);
    };
    const auto RollbackNewScene = [&]()
    {
        FILE_DISPOSITION_INFO RemoveOnClose = {true};
        return ::SetFileInformationByHandle(PublishedScene, FileDispositionInfo,
            &RemoveOnClose, sizeof(RemoveOnClose)) != 0;
    };
#else
    const auto PublishScene = [&]() { return AtomicPublish(Fbx, StagedFbx, bHasScene); };
    const auto RollbackNewScene = [&]() { return Files.DeleteFile(*Fbx); };
#endif
    if (Data.Scene.bIncluded ? !PublishScene() : bHasScene && !Files.DeleteFile(*Fbx))
    {
        return Fail(OutError, PathUnwritable, TEXT("could not update scene.fbx"));
    }
    if (!AtomicPublish(Manifest, StagedJson, bHasManifest))
    {
        const bool bRestored = bHasScene ? AtomicPublish(Fbx, PreviousFbx, true)
            : !Data.Scene.bIncluded || RollbackNewScene();
        bKeepBackup = bHasScene && !bRestored;
        if (bKeepBackup)
        {
            return Fail(OutError, PathUnwritable,
                TEXT("could not publish the manifest or restore scene.fbx; previous scene retained at ") + PreviousFbx);
        }
        return Fail(OutError, PathUnwritable, bRestored ? TEXT("could not publish shot_package.json")
            : TEXT("could not publish shot_package.json or remove the newly published scene.fbx"));
    }
    return true;
}
