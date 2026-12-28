// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GameplaySchema/GameplaySchema.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::Gameplay
{
enum class EReplicationAudience { Relevant, Owner, NonOwnerRelevant };

// Inclusive finite range, 1..16 bits per real component. Endpoints round to
// field precision. Out-of-range values fail. Each lane rounds to the nearest
// code (ties up), stored in one byte through 8 bits and two bytes thereafter.
struct FReplicationQuantization
{
    double Min = 0, Max = 0;
    unsigned Bits = 0;
};

struct FReplicationField
{
    std::string Name;
    std::optional<FReplicationQuantization> Quantization{};
};

struct FReplicationDomain
{
    std::uint32_t Id = 0; // zero and UINT32_MAX are reserved
    std::string Name; // unique on this component
    const FGameplaySchema* Component = nullptr; // borrowed through the last use of every schema copy
    std::vector<FReplicationField> Fields; // projection order, including flattened paths such as "Items.1"
    EReplicationAudience Audience = EReplicationAudience::Relevant;
    std::uint32_t Priority = 0;
    double Frequency = 0; // Hz, zero allows every sample
};

struct FReplicationCommand
{
    std::uint32_t Id = 0;
    std::string Name;
    std::uint32_t Version = 1;
    std::vector<FGameplayField> Fields; // all required, sorted by name on registration
};

// Serial gameplay driver, no reentry. Descriptors and indices remain stable
// after Seal. Keep the schema and its component bindings alive and stationary.
// Version identifies the wire contract for FReplicationScope::Schema. It is a
// compatibility check, never proof of the sender's identity or authority.
class FReplicationSchema final
{
public:
    FReplicationSchema() = default;
    FReplicationSchema(const FReplicationSchema&) = default;
    // A live model can expose this object by reference even after Seal.
    // Never replace its published bindings or move them out from under it.
    FReplicationSchema& operator=(const FReplicationSchema&) = delete;

    [[nodiscard]] bool AddDomain(FReplicationDomain Domain) noexcept;
    [[nodiscard]] bool AddCommand(FReplicationCommand Command) noexcept;
    [[nodiscard]] bool Seal() noexcept;
    [[nodiscard]] bool IsSealed() const noexcept { return Contract != 0; }
    [[nodiscard]] std::uint32_t Version() const noexcept { return Contract; }
    [[nodiscard]] std::span<const FReplicationDomain> Domains() const noexcept { return Projections; }
    [[nodiscard]] std::span<const FReplicationCommand> Commands() const noexcept { return Actions; }
    [[nodiscard]] const FReplicationDomain* Domain(std::uint32_t Id) const noexcept;
    [[nodiscard]] const FReplicationCommand* Command(std::uint32_t Id) const noexcept;
    [[nodiscard]] std::span<const std::size_t> Indices(std::uint32_t DomainId) const noexcept;

    // Codecs require Seal. Supply an initialized row of Component->Descriptor().Size
    // bytes. Only declared fields are patched. Decode into a staged row before
    // committing to a world. All four operations leave their outputs intact on failure.
    [[nodiscard]] bool Encode(std::uint32_t DomainId, const void* Row, std::vector<std::byte>& Out) const noexcept;
    [[nodiscard]] bool Decode(std::uint32_t DomainId, std::span<const std::byte> Bytes,
        void* InitializedRow) const noexcept;
    [[nodiscard]] bool EncodeCommand(std::uint32_t Id, const FGameplayValue& Map,
        std::vector<std::byte>& Out) const noexcept;
    [[nodiscard]] bool DecodeCommand(std::uint32_t Id, std::span<const std::byte> Bytes,
        FGameplayValue& OutMap) const noexcept;
    [[nodiscard]] std::string_view Error() const noexcept { return LastError; }

private:
    struct FLayout
    {
        std::vector<std::size_t> Fields;
        std::size_t Size = 0;
        std::uint64_t Tag = 0;
    };
    struct FParameters
    {
        std::shared_ptr<const FGameplaySchema> Schema;
        std::size_t Size = 0;
        std::uint64_t Tag = 0;
    };
    [[nodiscard]] bool Fail(std::string_view Message) const noexcept { LastError = Message; return false; }

    std::vector<FReplicationDomain> Projections;
    std::vector<FReplicationCommand> Actions;
    std::vector<FLayout> Layouts;
    std::vector<FParameters> Parameters;
    std::uint32_t Contract = 0;
    mutable std::string_view LastError;
};
} // namespace Maho::Gameplay
