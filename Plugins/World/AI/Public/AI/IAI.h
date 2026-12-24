// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Parallel AI Decision / Behavior / Perception mechanism contract (`AI` logical module — interface reservation).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/SpaceTraits.h>
#include <WorldTypes/WorldTypes.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace Maho
{

struct FAIAgentHandle
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    [[nodiscard]] constexpr bool operator==(const FAIAgentHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAIAgentHandle&) const noexcept = default;
};

inline constexpr FAIAgentHandle KInvalidAIAgent{};

struct FAIWorldDesc
{
    ESpaceDimType    Dimension    = ESpaceDimType::Space3D;
    std::uint32_t    MaxAgents    = 1024;
    double           ThinkBudgetMs = 2.0;
    std::string_view Name;
};

class IAIWorld
{
public:
    virtual ~IAIWorld() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    virtual void Tick(const FSimulationClock& Clock) = 0;
    [[nodiscard]] virtual std::size_t GetActiveAgentCount() const noexcept = 0;
};

class IAIService
{
public:
    virtual ~IAIService() = default;

    [[nodiscard]] virtual IAIWorld* CreateWorld(const FAIWorldDesc& Desc) = 0;
    virtual bool DestroyWorld(IAIWorld* World) = 0;
    [[nodiscard]] virtual std::size_t GetWorldCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IAIService> GetAIService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IAIService>();
}

} // namespace Maho
