// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace Maho::ComputeDunes
{
// One metre between samples. Row-major, height in metres, wetness in [0,1].
inline constexpr std::uint32_t Side = 17;
inline constexpr std::uint32_t MaxPrints = 8;
struct FRecipe
{
    std::uint32_t Crest{Side / 2};
    std::uint32_t WetPercent{};
};

struct FCell
{
    float Height{}, Wetness{};
    bool operator==(const FCell&) const = default;
};

struct FField
{
    std::uint64_t Step{};
    std::array<FCell, Side * Side> Cells{};
    bool operator==(const FField&) const = default;
};

struct FPrint
{
    std::uint32_t X{}, Y{};
    float Depth{}; // metres, (0, 0.5]
    bool operator==(const FPrint&) const = default;
};

struct FForcing
{
    float Wind{}, Rain{}; // signed X wind [-1,1], moisture increment [0,1]
    std::vector<FPrint> Prints;
    bool operator==(const FForcing&) const = default;
};

// The server retains forcing only for the lifetime of a visible grain.
// No particle storage or rendering service is required to produce this window.
inline constexpr std::uint32_t DustLifetime = 4;
struct FReplayWindow
{
    FField Base;
    std::vector<FForcing> Inputs;
};

// Shared scenario input for the headless query and the first rendered footprint.
[[nodiscard]] inline FForcing FirstStep()
{
    return {.8f, 0.f, {{Side / 2, Side / 2, .3f}}};
}

[[nodiscard]] bool Valid(FRecipe Recipe) noexcept;
[[nodiscard]] bool Valid(const FField& Field) noexcept;
[[nodiscard]] bool Valid(const FForcing& Input) noexcept;
// Throws std::invalid_argument for a crest or moisture outside the recipe.
[[nodiscard]] FField Generate(FRecipe Recipe = {});
// Does not overwrite the previous step. Invalid input leaves After untouched.
[[nodiscard]] bool Advance(const FField& Before, const FForcing& Input, FField& After);
[[nodiscard]] bool SampleAt(const FField& Field, float X, float Y, FCell& Result) noexcept;
}
