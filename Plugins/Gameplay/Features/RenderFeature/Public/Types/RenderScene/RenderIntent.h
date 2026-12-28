// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstdint>

namespace Maho::Gameplay
{
// Eligibility only. View layers, materials and the chosen pipeline still
// determine the work. A hidden main-view object can cast shadows or enter GI.
enum class ERenderParticipation : std::uint32_t
{
    MainView = 1u,
    Capture = 2u,
    CastShadow = 4u,
    ReceiveShadow = 8u,
    ContributeGI = 16u,
    VertexDisplacement = 32u
};

struct FRenderIntent
{
    static constexpr std::uint32_t AllFlags = 0x3fu;
    std::uint32_t Flags = AllFlags;

    [[nodiscard]] constexpr bool Allows(ERenderParticipation Participation) const noexcept
    {
        return (Flags & static_cast<std::uint32_t>(Participation)) != 0;
    }

    constexpr void Set(ERenderParticipation Participation, bool Enabled) noexcept
    {
        const auto Bit = static_cast<std::uint32_t>(Participation);
        Flags = Enabled ? Flags | Bit : Flags & ~Bit;
    }

    [[nodiscard]] constexpr bool IsValid() const noexcept { return (Flags & ~AllFlags) == 0; }
    constexpr bool operator==(const FRenderIntent&) const noexcept = default;
};

// Unspecified bits inherit the batch intent. Explicit false and inheritance
// must remain distinct when the batch changes without replacing the stream.
struct FRenderIntentOverrides
{
    std::uint32_t Mask = 0;
    std::uint32_t Flags = 0;

    constexpr void Set(ERenderParticipation Participation, bool Enabled) noexcept
    {
        const auto Bit = static_cast<std::uint32_t>(Participation);
        Mask |= Bit;
        Flags = Enabled ? Flags | Bit : Flags & ~Bit;
    }

    [[nodiscard]] constexpr FRenderIntent Resolve(FRenderIntent Parent) const noexcept
    {
        return {(Parent.Flags & ~Mask) | Flags};
    }

    [[nodiscard]] constexpr bool IsValid() const noexcept
    {
        return (Mask & ~FRenderIntent::AllFlags) == 0 && (Flags & ~Mask) == 0;
    }
    constexpr bool operator==(const FRenderIntentOverrides&) const noexcept = default;
};
} // namespace Maho::Gameplay
