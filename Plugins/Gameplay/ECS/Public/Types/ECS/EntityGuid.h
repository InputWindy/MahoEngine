// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace Maho
{

/// @brief 128-bit stable persistent entity identity (`{High, Low}`), usable with or without WorldPartition.
struct FEntityGuid
{
    std::uint64_t High = 0;
    std::uint64_t Low  = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
    [[nodiscard]] constexpr bool operator==(const FEntityGuid&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FEntityGuid&) const noexcept = default;
    [[nodiscard]] constexpr bool operator<(const FEntityGuid& Rhs) const noexcept
    {
        return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
    }

    [[nodiscard]] constexpr std::uint64_t Hash() const noexcept
    {
        std::uint64_t Mixed = High * 0x9E3779B97F4A7C15ull
            ^ (Low + 0x7F4A7C159E3779B9ull + (High << 6) + (High >> 2));
        Mixed ^= Mixed >> 30;
        Mixed *= 0xBF58476D1CE4E5B9ull;
        Mixed ^= Mixed >> 27;
        Mixed *= 0x94D049BB133111EBull;
        Mixed ^= Mixed >> 31;
        return Mixed;
    }

    [[nodiscard]] std::string ToString() const
    {
        static constexpr char KDigits[] = "0123456789abcdef";
        std::string Text;
        Text.reserve(32);
        for (const std::uint64_t Half : { High, Low })
        {
            for (int Shift = 60; Shift >= 0; Shift -= 4)
            {
                Text.push_back(KDigits[(Half >> Shift) & 0x0Full]);
            }
        }
        return Text;
    }

    [[nodiscard]] static bool Parse(std::string_view Text, FEntityGuid& Out) noexcept
    {
        std::uint64_t Halves[2] = { 0, 0 };
        std::size_t   Digits    = 0;
        for (const char C : Text)
        {
            if (C == '-')
            {
                continue;
            }
            std::uint64_t Nibble = 0;
            if (C >= '0' && C <= '9')      { Nibble = static_cast<std::uint64_t>(C - '0'); }
            else if (C >= 'a' && C <= 'f') { Nibble = static_cast<std::uint64_t>(C - 'a') + 10ull; }
            else if (C >= 'A' && C <= 'F') { Nibble = static_cast<std::uint64_t>(C - 'A') + 10ull; }
            else { return false; }

            if (Digits >= 32) { return false; }
            Halves[Digits / 16] = (Halves[Digits / 16] << 4) | Nibble;
            ++Digits;
        }
        if (Digits != 32) { return false; }
        Out.High = Halves[0];
        Out.Low  = Halves[1];
        return true;
    }

    [[nodiscard]] static FEntityGuid FromName(std::string_view Name, std::uint64_t Salt = 0) noexcept
    {
        const auto Mix = [](std::uint64_t V) noexcept -> std::uint64_t
        {
            V ^= V >> 30; V *= 0xBF58476D1CE4E5B9ull;
            V ^= V >> 27; V *= 0x94D049BB133111EBull;
            V ^= V >> 31; return V;
        };
        std::uint64_t HLow  = 14695981039346656037ull;
        std::uint64_t HHigh = 14695981039346656037ull ^ 0x9E3779B97F4A7C15ull;
        for (const char C : Name)
        {
            const std::uint64_t B = static_cast<std::uint64_t>(static_cast<unsigned char>(C));
            HLow  = (HLow ^ B) * 1099511628211ull;
            HHigh = (HHigh ^ B) * 1099511628211ull;
        }
        HLow  ^= Salt;
        HHigh += Salt * 0x9E3779B97F4A7C15ull;
        FEntityGuid Result{ Mix(HHigh), Mix(HLow) };
        if (!Result.IsValid()) { Result.Low = 1; }
        return Result;
    }
};

struct FEntityGuidHasher
{
    [[nodiscard]] std::size_t operator()(const FEntityGuid& Guid) const noexcept
    {
        const std::uint64_t H = Guid.Hash();
        return static_cast<std::size_t>(H ^ (H >> 32));
    }
};

static_assert(std::is_trivially_copyable_v<FEntityGuid> && sizeof(FEntityGuid) == 16,
    "FEntityGuid must stay a 16-byte POD");

} // namespace Maho
