// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Parallel Animation evaluation mechanism contract (`Animation` logical module — interface reservation).
///        Supports 2D sprite/skeletal rigs, 2.5D directional rigs, and 3D skeletal state machines.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/SpaceTraits.h>
#include <WorldTypes/WorldTypes.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace Maho
{

struct FAnimInstanceHandle
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
    [[nodiscard]] constexpr bool operator==(const FAnimInstanceHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAnimInstanceHandle&) const noexcept = default;
};

inline constexpr FAnimInstanceHandle KInvalidAnimInstance{};

struct FAnimWorldDesc
{
    ESpaceDimType    Dimension    = ESpaceDimType::Space3D;
    std::uint32_t    MaxInstances = 1024;
    std::string_view Name;
};

class IAnimationWorld
{
public:
    virtual ~IAnimationWorld() = default;

    [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;
    [[nodiscard]] virtual ESpaceDimType    GetDimension() const noexcept = 0;

    virtual void Evaluate(const FSimulationClock& Clock) = 0;
    [[nodiscard]] virtual std::size_t GetInstanceCount() const noexcept = 0;
};

class IAnimationService
{
public:
    virtual ~IAnimationService() = default;

    [[nodiscard]] virtual IAnimationWorld* CreateWorld(const FAnimWorldDesc& Desc) = 0;
    virtual bool DestroyWorld(IAnimationWorld* World) = 0;
    [[nodiscard]] virtual std::size_t GetWorldCount() const noexcept = 0;
};

[[nodiscard]] inline TServiceLease<IAnimationService> GetAnimationService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IAnimationService>();
}

} // namespace Maho
