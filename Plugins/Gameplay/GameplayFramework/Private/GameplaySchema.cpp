// Copyright (c) 2026 Maho Engine contributors.
#include <GameplaySchema/GameplaySchema.h>

#include <Asset/AssetTypes.h>
#include <ECS/EntityGuid.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace Maho
{
namespace
{
using EKind = EGameplayScalar;
using FValue = FScriptValue;

// Stage one whole field before changing any row. The same conversions validate
// defaults, native accessors and dynamic patches. No script objects enter ECS.
struct FEncodedField
{
    std::byte Data[16];
    std::uint32_t Size{};
    std::uint32_t Alignment{};

    template <typename T>
    bool Store(const T& Value) noexcept
    {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= sizeof(Data));
        std::memcpy(Data, &Value, sizeof(T));
        Size = sizeof(T);
        Alignment = alignof(T);
        return true;
    }
};

template <typename T>
T Load(const void* Data) noexcept
{
    T Result;
    std::memcpy(&Result, Data, sizeof(T));
    return Result;
}

template <typename T>
bool Real(const FValue& Value, T& Out) noexcept
{
    if (!Value.IsNumber()) return false;
    const double Source = Value.AsDouble();
    if (!std::isfinite(Source) || std::abs(Source) > std::numeric_limits<T>::max()) return false;
    Out = static_cast<T>(Source);
    if (Value.IsInt())
    {
        // INT64_MAX rounds up to 2^63. Check before converting back to integer.
        return Out >= -0x1p63 && Out < 0x1p63 && static_cast<std::int64_t>(Out) == Value.AsInt();
    }
    return Out != 0 || Source == 0;
}

template <std::size_t N>
bool EncodeVector(const FValue& Value, FEncodedField& Out) noexcept
{
    const auto* Items = Value.TryGetArray();
    if (!Items || Items->size() != N) return false;
    std::array<float, N> Components;
    for (std::size_t I = 0; I < N; ++I)
        if (!Real((*Items)[I], Components[I])) return false;
    return Out.Store(Components);
}

bool ValidEntity(std::int64_t Packed) noexcept
{
    return Packed == 0 || FEntity::Unpack(static_cast<std::uint64_t>(Packed)).IsValid();
}

bool Encode(EKind Kind, const FValue& Value, FEncodedField& Out) noexcept
{
    switch (Kind)
    {
    case EKind::Bool:
        return Value.IsBool() && Out.Store(static_cast<std::uint8_t>(Value.AsBool()));
    case EKind::Int:
        return Value.IsInt() && Out.Store(Value.AsInt());
    case EKind::Entity:
        return Value.IsInt() && ValidEntity(Value.AsInt()) && Out.Store(Value.AsInt());
    case EKind::Int32:
        return Value.IsInt() && std::in_range<std::int32_t>(Value.AsInt())
            && Out.Store(static_cast<std::int32_t>(Value.AsInt()));
    case EKind::UInt32:
        return Value.IsInt() && std::in_range<std::uint32_t>(Value.AsInt())
            && Out.Store(static_cast<std::uint32_t>(Value.AsInt()));
    case EKind::Number:
    {
        double Number;
        return Real(Value, Number) && Out.Store(Number);
    }
    case EKind::Float:
    {
        float Number;
        return Real(Value, Number) && Out.Store(Number);
    }
    case EKind::Float2: return EncodeVector<2>(Value, Out);
    case EKind::Float3: return EncodeVector<3>(Value, Out);
    case EKind::Float4: return EncodeVector<4>(Value, Out);
    case EKind::UInt64:
    {
        const auto Hex = Value.AsString();
        if (Hex.size() != 16) return false;
        std::uint64_t Number;
        const auto* End = Hex.data() + Hex.size();
        const auto Parsed = std::from_chars(Hex.data(), End, Number, 16);
        return Parsed.ec == std::errc{} && Parsed.ptr == End && Out.Store(Number);
    }
    case EKind::EntityGuid:
    {
        FEntityGuid Id;
        return Value.AsString().size() == 32 && FEntityGuid::Parse(Value.AsString(), Id) && Out.Store(Id);
    }
    case EKind::AssetGuid:
    {
        FAssetGuid Id;
        return Value.AsString().size() == 32 && FAssetGuid::Parse(Value.AsString(), Id) && Out.Store(Id);
    }
    }
    return false;
}

template <std::size_t N>
FValue DecodeVector(const void* Data)
{
    FScriptArray Items;
    Items.reserve(N);
    for (const auto Value : Load<std::array<float, N>>(Data))
    {
        if (!std::isfinite(Value)) return {};
        Items.emplace_back(FValue::MakeDouble(Value));
    }
    return FValue::MakeArray(std::move(Items));
}

FValue Decode(EKind Kind, const void* Data)
{
    switch (Kind)
    {
    case EKind::Bool:
    {
        const auto Flag = Load<std::uint8_t>(Data);
        return Flag <= 1 ? FValue::MakeBool(Flag != 0) : FValue{};
    }
    case EKind::Int: return FValue::MakeInt(Load<std::int64_t>(Data));
    case EKind::Int32: return FValue::MakeInt(Load<std::int32_t>(Data));
    case EKind::UInt32: return FValue::MakeInt(Load<std::uint32_t>(Data));
    case EKind::Entity:
    {
        const auto Packed = Load<std::int64_t>(Data);
        return ValidEntity(Packed) ? FValue::MakeInt(Packed) : FValue{};
    }
    case EKind::Number:
    case EKind::Float:
    {
        const auto Number = Kind == EKind::Number ? Load<double>(Data) : Load<float>(Data);
        return std::isfinite(Number) ? FValue::MakeDouble(Number) : FValue{};
    }
    case EKind::Float2: return DecodeVector<2>(Data);
    case EKind::Float3: return DecodeVector<3>(Data);
    case EKind::Float4: return DecodeVector<4>(Data);
    case EKind::UInt64:
    {
        char Digits[16];
        const auto End = std::to_chars(Digits, Digits + 16, Load<std::uint64_t>(Data), 16).ptr;
        const auto Length = static_cast<std::size_t>(End - Digits);
        return FValue::MakeString(std::string(16 - Length, '0').append(Digits, Length));
    }
    case EKind::EntityGuid: return FValue::MakeString(Load<FEntityGuid>(Data).ToString());
    case EKind::AssetGuid: return FValue::MakeString(Load<FAssetGuid>(Data).ToString());
    }
    return {};
}

bool ValidName(std::string_view Name) noexcept
{
    return !Name.empty() && Name.find('\0') == std::string_view::npos;
}

std::uint32_t Align(std::uint32_t Size, std::uint32_t Alignment) noexcept
{
    return (Size + Alignment - 1) & ~(Alignment - 1);
}
} // namespace

std::unique_ptr<FGameplaySchema> FGameplaySchema::Dynamic(
    std::string Name, std::uint32_t Version, std::vector<FGameplayField> Fields)
{
    if (Fields.size() > KChunkBytes / 2) return nullptr;
    auto Result = std::unique_ptr<FGameplaySchema>(new FGameplaySchema(std::move(Name), Version));
    Result->Desc = {Result.get(), 0, 1, Result->Name()};
    Result->Definitions = std::move(Fields);
    if (!Result->ValidateFields()) return nullptr;
    return Result;
}

bool FGameplaySchema::ValidateFields()
{
    if (!ValidName(SchemaName) || SchemaVersion == 0) return false;
    std::unordered_set<std::string_view> Names;
    for (auto& Field : Definitions)
    {
        if (!ValidName(Field.Name) || !Names.insert(Field.Name).second
            || Field.Kind < EKind::Bool || Field.Kind > EKind::AssetGuid) return false;
        if (!Field.Choices.empty())
        {
            if (Field.Kind != EKind::Int32) return false;
            std::sort(Field.Choices.begin(),Field.Choices.end());
            if (std::adjacent_find(Field.Choices.begin(),Field.Choices.end()) != Field.Choices.end()) return false;
            if (!Field.Default.IsNull() && (!Field.Default.IsInt() ||
                !std::binary_search(Field.Choices.begin(),Field.Choices.end(),Field.Default.AsInt()))) return false;
        }
        if (!IsDynamic() && Field.Default.IsNull()) continue;
        FEncodedField Encoded;
        if (!Encode(Field.Kind, Field.Default, Encoded)) return false;
        Field.Default = Decode(Field.Kind, Encoded.Data);
        if (IsDynamic())
        {
            const auto Offset = Align(Desc.Size, Encoded.Alignment);
            Desc.Alignment = std::max(Desc.Alignment, Encoded.Alignment);
            Desc.Size = Offset + Encoded.Size;
            if (Desc.Size > KChunkBytes / 2) return false;
            Offsets.push_back(Offset);
            Defaults.resize(Desc.Size);
            std::memcpy(Defaults.data() + Offset, Encoded.Data, Encoded.Size);
        }
    }
    if (IsDynamic())
    {
        Desc.Size = Align(Desc.Size, Desc.Alignment);
        Defaults.resize(Desc.Size);
    }
    return true;
}

bool FGameplaySchema::Initialize(void* Destination) const noexcept
{
    if (!Destination && Desc.Size) return false;
    if (IsDynamic())
    {
        if (Desc.Size) std::memcpy(Destination, Defaults.data(), Desc.Size);
        return true;
    }
    if (!CreateNative) return false;
    try
    {
        CreateNative(Destination);
        return true;
    }
    catch (...) { return false; }
}

FScriptValue FGameplaySchema::Read(const void* Data, std::size_t FieldIndex) const noexcept
{
    if (!Data || FieldIndex >= Definitions.size()) return {};
    const auto Kind = Definitions[FieldIndex].Kind;
    try
    {
        if (IsDynamic()) return Decode(Kind, static_cast<const std::byte*>(Data) + Offsets[FieldIndex]);
        FEncodedField Encoded;
        if (!Encode(Kind, Accessors[FieldIndex].Read(Data), Encoded)) return {};
        return Decode(Kind, Encoded.Data);
    }
    catch (...) { return {}; }
}

bool FGameplaySchema::Write(void* Data, std::size_t FieldIndex, const FScriptValue& Value) const noexcept
{
    if (!Data || FieldIndex >= Definitions.size() || !Definitions[FieldIndex].Writable) return false;
    const auto& Choices = Definitions[FieldIndex].Choices;
    if (!Choices.empty() && (!Value.IsInt() ||
        !std::binary_search(Choices.begin(),Choices.end(),Value.AsInt()))) return false;
    const auto Kind = Definitions[FieldIndex].Kind;
    FEncodedField Encoded;
    if (!Encode(Kind, Value, Encoded)) return false;
    if (IsDynamic())
    {
        std::memcpy(static_cast<std::byte*>(Data) + Offsets[FieldIndex], Encoded.Data, Encoded.Size);
        return true;
    }
    try { return Accessors[FieldIndex].Write(Data, Decode(Kind, Encoded.Data)); }
    catch (...) { return false; }
}

} // namespace Maho
