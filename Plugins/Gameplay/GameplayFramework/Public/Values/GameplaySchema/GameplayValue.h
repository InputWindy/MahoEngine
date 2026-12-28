// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Language-agnostic script value model and opaque VM-scoped handle types.
///
/// Designed to represent values uniformly across Lua, Python, JavaScript, C#, and any custom
/// scripting backend without leaking backend-specific concepts (e.g., 1-based indexing or VM stacks).
/// All arrays exposed through `FScriptValue` are strictly 0-based.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace Maho
{

/// @brief Discriminant for `FScriptValue`.
enum class EScriptValueType : std::uint8_t
{
    Null = 0,
    Bool,
    Int64,
    Double,
    String,
    Bytes,
    Array,
    Map,
    ObjectRef,
    FunctionRef,
};

/// @brief Opaque, generation-tagged handle to a script-managed object (instance, table, dict/class, proxy).
///
/// Belongs exclusively to the `IScriptVM` identified by `VmId`. Passing a handle to another VM or
/// using it after release / VM teardown safely yields `EScriptErrorCode::InvalidHandle`.
struct FScriptObjectRef
{
    std::uint64_t VmId       = 0;
    std::uint64_t Id         = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return VmId != 0 && Id != 0; }
    [[nodiscard]] constexpr bool operator==(const FScriptObjectRef&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FScriptObjectRef&) const noexcept = default;
};

/// @brief Opaque, generation-tagged handle to a callable script function, closure, or delegate.
struct FScriptFunctionRef
{
    std::uint64_t VmId       = 0;
    std::uint64_t Id         = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return VmId != 0 && Id != 0; }
    [[nodiscard]] constexpr bool operator==(const FScriptFunctionRef&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FScriptFunctionRef&) const noexcept = default;
};

struct FScriptValue;
struct FScriptMapEntry;

using FScriptBytes = std::vector<std::byte>;
using FScriptArray = std::vector<FScriptValue>;
/// @brief Insertion-order-preserving string-keyed map (maps cleanly to JS Object / Python dict / Lua table / C# Dictionary).
using FScriptMap   = std::vector<FScriptMapEntry>;

/// @brief Language-agnostic dynamically typed value exchanged across the C++ <-> Script boundary.
struct FScriptValue
{
    using FStorage = std::variant<
        std::monostate,
        bool,
        std::int64_t,
        double,
        std::string,
        FScriptBytes,
        std::shared_ptr<FScriptArray>,
        std::shared_ptr<FScriptMap>,
        FScriptObjectRef,
        FScriptFunctionRef>;

    FStorage Storage{};

    FScriptValue() = default;

    [[nodiscard]] static FScriptValue MakeNull() noexcept { return FScriptValue{}; }

    [[nodiscard]] static FScriptValue MakeBool(bool Value) noexcept
    {
        FScriptValue Out;
        Out.Storage = Value;
        return Out;
    }

    [[nodiscard]] static FScriptValue MakeInt(std::int64_t Value) noexcept
    {
        FScriptValue Out;
        Out.Storage = Value;
        return Out;
    }

    [[nodiscard]] static FScriptValue MakeDouble(double Value) noexcept
    {
        FScriptValue Out;
        Out.Storage = Value;
        return Out;
    }

    [[nodiscard]] static FScriptValue MakeString(std::string Value)
    {
        FScriptValue Out;
        Out.Storage = std::move(Value);
        return Out;
    }

    [[nodiscard]] static FScriptValue MakeString(std::string_view Value)
    {
        return MakeString(std::string(Value));
    }

    [[nodiscard]] static FScriptValue MakeString(const char* Value)
    {
        return MakeString(Value ? std::string(Value) : std::string{});
    }

    [[nodiscard]] static FScriptValue MakeBytes(FScriptBytes Value)
    {
        FScriptValue Out;
        Out.Storage = std::move(Value);
        return Out;
    }

    [[nodiscard]] static FScriptValue MakeArray(FScriptArray Value = {})
    {
        FScriptValue Out;
        Out.Storage = std::make_shared<FScriptArray>(std::move(Value));
        return Out;
    }

    [[nodiscard]] static FScriptValue MakeMap(FScriptMap Value);

    [[nodiscard]] static FScriptValue MakeObjectRef(FScriptObjectRef Ref) noexcept
    {
        FScriptValue Out;
        Out.Storage = Ref;
        return Out;
    }

    [[nodiscard]] static FScriptValue MakeFunctionRef(FScriptFunctionRef Ref) noexcept
    {
        FScriptValue Out;
        Out.Storage = Ref;
        return Out;
    }

    [[nodiscard]] EScriptValueType GetType() const noexcept
    {
        return static_cast<EScriptValueType>(Storage.index());
    }

    [[nodiscard]] bool IsNull() const noexcept { return GetType() == EScriptValueType::Null; }
    [[nodiscard]] bool IsBool() const noexcept { return GetType() == EScriptValueType::Bool; }
    [[nodiscard]] bool IsInt() const noexcept { return GetType() == EScriptValueType::Int64; }
    [[nodiscard]] bool IsDouble() const noexcept { return GetType() == EScriptValueType::Double; }
    [[nodiscard]] bool IsNumber() const noexcept { return IsInt() || IsDouble(); }
    [[nodiscard]] bool IsString() const noexcept { return GetType() == EScriptValueType::String; }
    [[nodiscard]] bool IsBytes() const noexcept { return GetType() == EScriptValueType::Bytes; }
    [[nodiscard]] bool IsArray() const noexcept { return GetType() == EScriptValueType::Array; }
    [[nodiscard]] bool IsMap() const noexcept { return GetType() == EScriptValueType::Map; }
    [[nodiscard]] bool IsObjectRef() const noexcept { return GetType() == EScriptValueType::ObjectRef; }
    [[nodiscard]] bool IsFunctionRef() const noexcept { return GetType() == EScriptValueType::FunctionRef; }

    [[nodiscard]] bool AsBool(bool DefaultValue = false) const noexcept
    {
        if (const auto* P = std::get_if<bool>(&Storage))
        {
            return *P;
        }
        return DefaultValue;
    }

    [[nodiscard]] std::int64_t AsInt(std::int64_t DefaultValue = 0) const noexcept
    {
        if (const auto* P = std::get_if<std::int64_t>(&Storage))
        {
            return *P;
        }
        if (const auto* D = std::get_if<double>(&Storage))
        {
            return static_cast<std::int64_t>(*D);
        }
        return DefaultValue;
    }

    [[nodiscard]] double AsDouble(double DefaultValue = 0.0) const noexcept
    {
        if (const auto* D = std::get_if<double>(&Storage))
        {
            return *D;
        }
        if (const auto* I = std::get_if<std::int64_t>(&Storage))
        {
            return static_cast<double>(*I);
        }
        return DefaultValue;
    }

    [[nodiscard]] std::string_view AsString(std::string_view DefaultValue = {}) const noexcept
    {
        if (const auto* S = std::get_if<std::string>(&Storage))
        {
            return *S;
        }
        return DefaultValue;
    }

    [[nodiscard]] const FScriptBytes* TryGetBytes() const noexcept
    {
        return std::get_if<FScriptBytes>(&Storage);
    }

    [[nodiscard]] const FScriptArray* TryGetArray() const noexcept
    {
        if (const auto* P = std::get_if<std::shared_ptr<FScriptArray>>(&Storage); P && *P)
        {
            return P->get();
        }
        return nullptr;
    }

    [[nodiscard]] FScriptArray* TryGetMutableArray() noexcept
    {
        if (auto* P = std::get_if<std::shared_ptr<FScriptArray>>(&Storage); P && *P)
        {
            return P->get();
        }
        return nullptr;
    }

    [[nodiscard]] const FScriptMap* TryGetMap() const noexcept
    {
        if (const auto* P = std::get_if<std::shared_ptr<FScriptMap>>(&Storage); P && *P)
        {
            return P->get();
        }
        return nullptr;
    }

    [[nodiscard]] FScriptMap* TryGetMutableMap() noexcept
    {
        if (auto* P = std::get_if<std::shared_ptr<FScriptMap>>(&Storage); P && *P)
        {
            return P->get();
        }
        return nullptr;
    }

    [[nodiscard]] const FScriptValue* FindMapValue(std::string_view Key) const noexcept;

    [[nodiscard]] FScriptObjectRef AsObjectRef() const noexcept
    {
        if (const auto* R = std::get_if<FScriptObjectRef>(&Storage))
        {
            return *R;
        }
        return {};
    }

    [[nodiscard]] FScriptFunctionRef AsFunctionRef() const noexcept
    {
        if (const auto* R = std::get_if<FScriptFunctionRef>(&Storage))
        {
            return *R;
        }
        return {};
    }
};

struct FScriptMapEntry
{
    std::string  Key;
    FScriptValue Value;
};

// Construct the vector (including the empty default) only after its element
// type is complete. libc++ instantiates the destructor at this definition.
inline FScriptValue FScriptValue::MakeMap(FScriptMap Value = {})
{
    FScriptValue Out;
    Out.Storage = std::make_shared<FScriptMap>(std::move(Value));
    return Out;
}

inline const FScriptValue* FScriptValue::FindMapValue(std::string_view Key) const noexcept
{
    if (const FScriptMap* Map = TryGetMap())
    {
        for (const FScriptMapEntry& Entry : *Map)
        {
            if (Entry.Key == Key)
            {
                return &Entry.Value;
            }
        }
    }
    return nullptr;
}

// Gameplay data contracts accept ordinary values only. VM references are never replicated.
using FGameplayValue = FScriptValue;
} // namespace Maho
