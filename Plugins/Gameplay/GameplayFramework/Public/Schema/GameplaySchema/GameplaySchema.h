// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ECS/IECS.h>
#include <GameplaySchema/GameplayValue.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

/// Int and Entity use signed 64-bit script integers. Entity stores FEntity::Pack()
/// with all bits preserved (zero is null). The world checks ownership and liveness.
/// Int32 and UInt32 require in-range integers. Number and Float accept finite
/// floating-point values and exactly representable integers. Float2/3/4 are arrays
/// with the corresponding number of Float elements. UInt64 uses 16 hex digits and
/// GUIDs use 32, high half first. Hex is case insensitive and reads as lowercase.
enum class EGameplayScalar
{
    Bool, Int, Number, Entity, Int32, UInt32, Float, UInt64,
    Float2, Float3, Float4, EntityGuid, AssetGuid
};

struct FGameplayField
{
    std::string Name;
    EGameplayScalar Kind{};
    FScriptValue Default{};
    bool Writable = true;
    std::vector<std::int32_t> Choices{};
};

/// Accessors run synchronously on a temporary copy. Never retain references, touch
/// the registry, or perform external work. Check any narrower destination's range
/// before conversion. Each setter must change only its named field. Aliased
/// writable projections violate field-level authority. A missing Write or
/// Writable == false makes a field read-only.
template <CComponent T>
struct TGameplayField
{
    FGameplayField Field;
    std::function<FScriptValue(const T&)> Read;
    std::function<bool(T&, const FScriptValue&)> Write{};
};

/// Owned by the gameplay driver. Keep dynamic schemas alive until the registry
/// is destroyed (Clear retains type registrations). The runtime type ID is local
/// to this instance. Use Name and Version when identifying a definition in data.
/// Factories return null for invalid definitions. Allocation failures may throw.
class FGameplaySchema final
{
public:
    FGameplaySchema(const FGameplaySchema&) = delete;
    FGameplaySchema& operator=(const FGameplaySchema&) = delete;

    /// Field names must be nonempty and unique. Order defines layout. All defaults
    /// are required. An empty declaration defines a tag with no storage.
    [[nodiscard]] static std::unique_ptr<FGameplaySchema> Dynamic(
        std::string Name, std::uint32_t Version, std::vector<FGameplayField> Fields);

    /// Exposes an existing component under a script name. Its native descriptor
    /// retains the ECS type identity and spelling. Opting into creation constructs
    /// T{} per row. Native field defaults are optional metadata.
    template <CComponent T>
    [[nodiscard]] static std::unique_ptr<FGameplaySchema> Native(
        std::string Name, std::vector<TGameplayField<T>> Fields, bool bAllowCreate = false, std::uint32_t Version = 1);

    [[nodiscard]] const FComponentTypeDesc& Descriptor() const noexcept { return Desc; }
    [[nodiscard]] std::string_view Name() const noexcept { return SchemaName; }
    [[nodiscard]] std::uint32_t Version() const noexcept { return SchemaVersion; }
    [[nodiscard]] std::span<const FGameplayField> Fields() const noexcept { return Definitions; }
    [[nodiscard]] bool IsDynamic() const noexcept { return Desc.TypeId == this; }

    /// Buffers must cover Descriptor().Size bytes (nullptr is valid for tags).
    /// Read and Write require initialized rows or copies of them. Read returns
    /// null on failure. Rejected writes and throwing callbacks leave data unchanged.
    [[nodiscard]] bool Initialize(void* Destination) const noexcept;
    [[nodiscard]] FScriptValue Read(const void* Data, std::size_t FieldIndex) const noexcept;
    [[nodiscard]] bool Write(void* Data, std::size_t FieldIndex, const FScriptValue& Value) const noexcept;

private:
    FGameplaySchema(std::string Name, std::uint32_t Version)
        : SchemaName(std::move(Name)), SchemaVersion(Version) {}
    bool ValidateFields();

    struct FNativeAccess
    {
        std::function<FScriptValue(const void*)> Read;
        std::function<bool(void*, const FScriptValue&)> Write;
    };

    std::string SchemaName;
    std::uint32_t SchemaVersion;
    FComponentTypeDesc Desc{};
    std::vector<FGameplayField> Definitions;
    std::vector<std::uint32_t> Offsets;
    std::vector<std::byte> Defaults;
    std::vector<FNativeAccess> Accessors;
    void (*CreateNative)(void*) = nullptr;
};

template <CComponent T>
std::unique_ptr<FGameplaySchema> FGameplaySchema::Native(
    std::string Name, std::vector<TGameplayField<T>> Fields, bool bAllowCreate, std::uint32_t Version)
{
    if constexpr (sizeof(T) > KChunkBytes / 2 || alignof(T) > KChunkAlignment) return nullptr;
    if constexpr (std::is_empty_v<T>)
    {
        if (!Fields.empty()) return nullptr;
    }

    auto Result = std::unique_ptr<FGameplaySchema>(new FGameplaySchema(std::move(Name), Version));
    Result->Desc = MakeComponentDesc<T>();
    if (bAllowCreate)
    {
        if constexpr (std::is_default_constructible_v<T>)
        {
            Result->CreateNative = [](void* Destination)
            {
                if constexpr (!std::is_empty_v<T>)
                {
                    T Value{};
                    std::memcpy(Destination, &Value, sizeof(T));
                }
            };
        }
        else return nullptr;
    }
    Result->Definitions.reserve(Fields.size());
    Result->Accessors.reserve(Fields.size());
    for (auto& Binding : Fields)
    {
        if (!Binding.Read) return nullptr;
        auto& Access = Result->Accessors.emplace_back();
        Access.Read = [Get = std::move(Binding.Read)](const void* Data)
        {
            alignas(T) std::byte Copy[sizeof(T)];
            return Get(*static_cast<const T*>(std::memcpy(Copy, Data, sizeof(T))));
        };
        Binding.Field.Writable = Binding.Field.Writable && Binding.Write;
        if (Binding.Field.Writable)
        {
            Access.Write = [Set = std::move(Binding.Write)](void* Data, const FScriptValue& Value)
            {
                alignas(T) std::byte Copy[sizeof(T)];
                auto* Component = static_cast<T*>(std::memcpy(Copy, Data, sizeof(T)));
                if (!Set(*Component, Value)) return false;
                std::memcpy(Data, Component, sizeof(T));
                return true;
            };
        }
        Result->Definitions.emplace_back(std::move(Binding.Field));
    }
    if (!Result->ValidateFields()) return nullptr;
    return Result;
}

} // namespace Maho
