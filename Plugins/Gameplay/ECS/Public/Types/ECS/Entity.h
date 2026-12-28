// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <cstddef>
#include <cstdint>

namespace Maho
{

/// Runtime identity within the loaded ECS implementation. Registries draw distinct
/// generations from a shared 32-bit sequence. The default implementation rejects
/// allocation when a new generation cannot be issued. Never persist handles across
/// module reloads. Use stable application GUIDs for saved world references.
struct FEntity
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    [[nodiscard]] constexpr bool operator==(const FEntity&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FEntity&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FEntity& Rhs) const noexcept
    {
        return (Index != Rhs.Index) ? (Index < Rhs.Index) : (Generation < Rhs.Generation);
    }

    [[nodiscard]] constexpr std::uint64_t Pack() const noexcept
    {
        return (static_cast<std::uint64_t>(Generation) << 32) | static_cast<std::uint64_t>(Index);
    }

    [[nodiscard]] static constexpr FEntity Unpack(std::uint64_t Packed) noexcept
    {
        return FEntity{
            static_cast<std::uint32_t>(Packed & 0xFFFFFFFFull),
            static_cast<std::uint32_t>(Packed >> 32)
        };
    }
};

inline constexpr FEntity KInvalidEntity{};

struct FEntityHasher
{
    [[nodiscard]] std::size_t operator()(FEntity E) const noexcept
    {
        std::uint64_t X = E.Pack();
        X ^= X >> 30; X *= 0xBF58476D1CE4E5B9ull;
        X ^= X >> 27; X *= 0x94D049BB133111EBull;
        X ^= X >> 31;
        return static_cast<std::size_t>(X);
    }
};

} // namespace Maho
