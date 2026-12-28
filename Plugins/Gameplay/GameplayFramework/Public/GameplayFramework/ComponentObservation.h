// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ECS/IECS.h>
#include <vector>

namespace Maho
{
// Driver-only after synchronizing Ts. A negative answer allows reuse of an
// ECS-derived projection, not skipping time, external inputs or backend work.
// Only relevant removals invalidate a projection unless the event ring wrapped.
struct FComponentObservation
{
    std::uint64_t Version = 0;
    std::uint64_t Visibility = 0;
    std::uint64_t Lifecycle = 0;

    template <CComponent... Ts>
    [[nodiscard]] bool Changed(const IECSRegistry& Registry) const
    {
        if (!Version || Visibility != Registry.GetVisibilityVersion()) { return true; }
        if (Lifecycle != Registry.GetLifecycleEventSequence())
        {
            std::vector<FEcsLifecycleEvent> Events;
            const auto Removed = [&]<typename T>()
            {
                auto Cursor = Lifecycle;
                bool Overflow = false;
                return Registry.ReadComponentRemovals<T>(Cursor, Events, &Overflow) || Overflow;
            };
            if ((Removed.template operator()<Ts>() || ...)) { return true; }
        }
        return Registry.GetComponentWriteVersion() != Version
            && ((Registry.Query().WithChangedSinceVersion<Ts>(Version).ChunkCount() != 0) || ...);
    }

    void Commit(const IECSRegistry& Registry) noexcept
    {
        Version = Registry.GetComponentWriteVersion();
        Visibility = Registry.GetVisibilityVersion();
        Lifecycle = Registry.GetLifecycleEventSequence();
    }
};
} // namespace Maho
