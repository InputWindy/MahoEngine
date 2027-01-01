// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeField/Water.h>
#include <ComputeSnow/Snow.h>
#include <ComputeGraph/Expression.h>
#include <ComputeGraph/Timeline.h>
#include <array>
#include <memory>
#include <vector>

namespace Maho::ComputeWeather
{
// Shallow water below a floating mat of snow and flexible vegetation.
// A newly compressed layer injects a pulse into the water below it.
struct FState
{
    ComputeSnow::FField Snow;
    ComputeField::FField Water;
    bool operator==(const FState&) const = default;
};

struct FForcing
{
    ComputeSnow::FTracks Tracks;
    std::vector<ComputeField::FImpulse> Rain;
};

struct FCell
{
    float Velocity{}, Packing{}, Depth{}, Wave{};
    bool operator==(const FCell&) const = default;
};
struct FStem
{
    float Lean{}, Lift{};
    bool operator==(const FStem&) const = default;
};
struct FView
{
    float Shift{}, Scale{1};
};
struct FProjection
{
    float Root{}, Tip{}, Z{};
    bool operator==(const FProjection&) const = default;
};

using FColor = std::array<float,3>;
using FTimeline = Compute::TTimeline<FState>;
using FSample = Compute::TSample<FState>;

[[nodiscard]] FSample Create(std::uint32_t Width, std::uint32_t Height, float LooseDepth);
[[nodiscard]] bool Advance(const FState& Previous, const FForcing& Inputs, FState& Next);
// Normalized coordinates on coincident patches. Read-only sampling also
// accepts independently resolved snow and water snapshots at the same time.
[[nodiscard]] bool SampleAt(const FState& State,float U,float V,FCell& Out) noexcept;

// Step the world once. Consumer runs bind a confirmed snapshot to Previous.
// Display has no authority to change the simulation clock or event cursors.
struct FPlan
{
    Compute::FGraph Graph;
    std::shared_ptr<const Compute::Expr::FProgram> Deformation, Appearance;
    Compute::TResourceRef<FState> Previous;
    Compute::TResourceRef<FForcing> Forcing;
    Compute::TResourceRef<FState> Next;
    Compute::TResourceRef<ComputeSnow::FProbe> Point;
    Compute::TResourceRef<FCell> Probe;
    Compute::TResourceRef<float> Wind, Tint;
    Compute::TResourceRef<FStem> Stem;
    Compute::TResourceRef<FColor> Color;
    Compute::TResourceRef<FView> Camera;
    Compute::TResourceRef<FProjection> Projection;
    FPlan();
};
} // namespace Maho::ComputeWeather
