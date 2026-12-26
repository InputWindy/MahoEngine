// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <cstddef>
#include <string_view>

namespace Maho
{

class IECSRegistry;

/// ECS storage provider for independent hosts and worlds. Hosts retain the service lease
/// until all their registries have been returned. Feature code uses Context.Registry.
/// Factory calls are thread-safe. Create returns null on failure or after stop.
/// An existing lease permits registry use and destruction during stop. The driver
/// returns each registry once, with all tasks joined and all references released.
class IECSRegistryFactory
{
public:
    virtual ~IECSRegistryFactory() = default;
    [[nodiscard]] virtual IECSRegistry* CreateRegistry(std::string_view Name = {}) noexcept = 0;
    virtual bool DestroyRegistry(IECSRegistry* Registry) noexcept = 0;
    [[nodiscard]] virtual std::size_t GetRegistryCount() const noexcept = 0;
};

} // namespace Maho
