// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>
#include <GameplaySchema/GameplaySchema.h>

#include <bit>
#include <charconv>
#include <concepts>
#include <limits>

namespace Maho::GameplayFields
{
using FValue = FScriptValue;
using EKind = EGameplayScalar;

/// Declare native scalar fields once, either by member pointer or accessor.
/// Published is read-only. Input requires a writable reference to the intent.
/// Use TGameplayField directly for domain-specific validation and conversions.
// The schema normalizes inputs before invoking Write. Domain constraints below
// are additional checks, e.g. pan must fit [-1,1] even though it fits a float.
template <typename V>
constexpr EKind Kind()
{
    if constexpr (std::same_as<V, bool>) return EKind::Bool;
    else if constexpr (std::same_as<V, float>) return EKind::Float;
    else if constexpr (std::same_as<V, double>) return EKind::Number;
    else if constexpr (std::same_as<V, FAssetGuid>) return EKind::AssetGuid;
    else if constexpr (std::same_as<V, FEntity>) return EKind::Entity;
    else if constexpr (std::same_as<V, std::uint64_t>) return EKind::UInt64;
    else if constexpr (std::same_as<V, std::int64_t>) return EKind::Int;
    else if constexpr (std::same_as<V, std::int32_t>) return EKind::Int32;
    else
    {
        static_assert(std::same_as<V, std::uint32_t> || std::is_enum_v<V>);
        return EKind::UInt32;
    }
}

template <typename V>
FValue ToScalar(V Value)
{
    if constexpr (std::same_as<V, bool>) return FValue::MakeBool(Value);
    else if constexpr (std::floating_point<V>) return FValue::MakeDouble(Value);
    else if constexpr (std::same_as<V, FAssetGuid>) return FValue::MakeString(Value.ToString());
    else if constexpr (std::same_as<V, FEntity>) return FValue::MakeInt(std::bit_cast<std::int64_t>(Value.Pack()));
    else if constexpr (std::same_as<V, std::uint64_t>)
    {
        char Digits[16];
        const auto End = std::to_chars(Digits, Digits + 16, Value, 16).ptr;
        return FValue::MakeString(std::string(static_cast<std::size_t>(Digits + 16 - End), '0').append(Digits, End));
    }
    else return FValue::MakeInt(static_cast<std::int64_t>(Value));
}

template <typename T, typename Access>
TGameplayField<T> Published(const char* Name, Access Get)
{
    using V = std::remove_cvref_t<std::invoke_result_t<Access, const T&>>;
    return {{Name, Kind<V>(), {}, false}, [Get](const T& C) { return ToScalar(std::invoke(Get, C)); }, {}};
}

template <typename T, typename Access>
TGameplayField<T> Input(const char* Name, Access Field,
    double Min = std::numeric_limits<double>::lowest(), double Max = std::numeric_limits<double>::max())
{
    auto Result = Published<T>(Name, Field);
    Result.Field.Writable = true;
    Result.Write = [=](T& C, const FValue& Value)
    {
        auto& Out = std::invoke(Field, C);
        using V = std::remove_cvref_t<decltype(Out)>;
        static_assert(!std::is_enum_v<V> && !std::same_as<V, FEntity>,
            "Use an explicit validated setter for enum and entity requests");
        if constexpr (std::same_as<V, FAssetGuid>) return FAssetGuid::Parse(Value.AsString(), Out);
        else if constexpr (std::same_as<V, std::uint64_t>)
        {
            const auto Text = Value.AsString();
            const auto End = Text.data() + Text.size();
            const auto Parsed = std::from_chars(Text.data(), End, Out, 16);
            return Parsed.ec == std::errc{} && Parsed.ptr == End;
        }
        else
        {
            if constexpr (std::same_as<V, bool>) Out = Value.AsBool();
            else if constexpr (std::floating_point<V>)
            {
                const double Number = Value.AsDouble();
                if (Number < Min || Number > Max) return false;
                Out = static_cast<V>(Number);
            }
            else
            {
                if (Value.AsDouble() < Min || Value.AsDouble() > Max) return false;
                Out = static_cast<V>(Value.AsInt());
            }
            return true;
        }
    };
    return Result;
}
} // namespace Maho::GameplayFields
