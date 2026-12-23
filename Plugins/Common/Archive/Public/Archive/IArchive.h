// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Versioned serialization of reflected C++ types to MARC v1 or UTF-8 JSON.
///
/// Each schema keeps a stable type name across versions. A MARC type name or an
/// explicit JSON "$type" must match, including on nested objects. JSON metadata
/// is optional and reserves the '$' prefix. Integer fields require integer literals.
/// Fields are matched by name in any order. Unknown and transient fields are
/// skipped. Absent fields keep their current value in the destination.
#pragma once

#include <Runtime/Async/TypeToken.h>
#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief Which physical encoding `IArchiveService` should emit / accept.
enum class EArchiveFormatType : std::uint8_t
{
    /// @brief Compact self-describing binary: magic `"MARC"` + format version + type name + schema
    ///        version + one `{name, type, byte-size, value}` record per field. Unknown / retired fields
    ///        are skipped by advancing the cursor, so a load never has to parse what it does not know.
    Binary = 0,

    /// @brief UTF-8 JSON with `"$type"` / `"$version"` and 2-space indentation.
    Json = 1,
};

/// @brief The outcome of one serialize / deserialize call (never a throw, never a partial silent write).
struct FArchiveResult
{
    bool          bSucceeded    = false; ///< `true` only when the whole operation completed
    std::uint32_t SourceVersion = 0;     ///< the schema version READ from the payload (0 when unknown)
    std::uint32_t FieldsRead    = 0;     ///< TOP-LEVEL fields matched by name (written on serialize, applied on deserialize)
    std::uint32_t FieldsSkipped = 0;     ///< top-level fields in the payload that the type no longer has / marked `bTransient`
    std::string   ErrorMessage;          ///< reason on failure, unless allocation also failed
};

/// @brief Synchronous, reentrant calls on independent buffers and instances from any thread.
///
/// The caller keeps the Archive lease and the relevant type registrations (including the
/// array callback provider) alive through the whole call. Existing leases remain usable
/// while stopping. The caller owns the objects and buffers, which must not overlap.
/// Raw pointers must refer to live objects of the registered type. Decode updates fields
/// in place, so on failure previously applied fields may remain changed. Decode into a
/// temporary when an all-or-nothing update is required. Exceptions become failed results.
class IArchiveService
{
protected:
    virtual ~IArchiveService() = default;

public:
    /// @brief Serializes `Instance` as the reflected type `TypeId`.
    /// @param OutBytes Replaced by the payload on success, cleared on failure.
    /// @return `SourceVersion` is the descriptor's schema version; `FieldsRead` counts the fields written.
    virtual FArchiveResult SerializeRaw(const void* Instance, const void* TypeId,
        EArchiveFormatType Format, std::vector<std::byte>& OutBytes) const noexcept = 0;

    /// @brief Deserializes `Bytes` into `OutInstance` (which keeps its current values for absent fields).
    /// @return `SourceVersion` comes from the payload, `FieldsSkipped` counts what the type no longer has.
    virtual FArchiveResult DeserializeRaw(void* OutInstance, const void* TypeId,
        EArchiveFormatType Format, std::span<const std::byte> Bytes) const noexcept = 0;

    /// @brief Typed sugar: `Serialize(Value, EArchiveFormatType::Binary, Bytes)`.
    template <typename T>
    FArchiveResult Serialize(const T& Value, EArchiveFormatType Format,
        std::vector<std::byte>& OutBytes) const noexcept
    {
        return SerializeRaw(std::addressof(Value), TypeToken<T>(), Format, OutBytes);
    }

    /// @brief Typed sugar: `Deserialize(Value, EArchiveFormatType::Json, Bytes)`.
    template <typename T>
    FArchiveResult Deserialize(T& OutValue, EArchiveFormatType Format,
        std::span<const std::byte> Bytes) const noexcept
    {
        return DeserializeRaw(std::addressof(OutValue), TypeToken<T>(), Format, Bytes);
    }

    /// @brief Serializes to a UTF-8 JSON string.
    template <typename T>
    FArchiveResult SerializeJson(const T& Value, std::string& OutJson) const noexcept
    {
        std::vector<std::byte> Bytes;
        FArchiveResult Result = Serialize(Value, EArchiveFormatType::Json, Bytes);
        OutJson.clear();
        if (Result.bSucceeded && !Bytes.empty())
        {
            try
            {
                OutJson.assign(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
            }
            catch (...)
            {
                return {};
            }
        }
        return Result;
    }

    /// @brief Deserializes a UTF-8 JSON string.
    template <typename T>
    FArchiveResult DeserializeJson(T& OutValue, std::string_view JsonText) const noexcept
    {
        return Deserialize(OutValue, EArchiveFormatType::Json, std::as_bytes(std::span(JsonText)));
    }
};

[[nodiscard]] inline TServiceLease<IArchiveService> GetArchiveService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IArchiveService>();
}

} // namespace Maho
