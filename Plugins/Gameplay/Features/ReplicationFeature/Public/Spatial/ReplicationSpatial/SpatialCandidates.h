// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ECS/Entity.h>
#include <SpatialAccel/ISpatialAccel.h>

namespace Maho::Gameplay
{
// Driver-only scratch storage. Query an index whose user data is FEntity::Pack
// (as used by TSpatialSyncBridge). The caller owns index synchronization,
// the service lease, and any per-observer fine filter. Append permits unions
// of multiple regions and explicit always-considered entities.
class FSpatialCandidates final
{
public:
    [[nodiscard]] bool Append(const ISpatialIndex& Index, const FAabb3& Bounds,
        std::vector<FEntity>& Out, std::uint64_t Layers = KSpatialAllLayersMask)
    {
        if (!Bounds.IsValid()) return false;
        Hits.clear();
        Index.QueryAabb(Bounds, Hits, Layers);
        Out.reserve(Out.size() + Hits.size());
        for (const auto Id : Hits) Out.push_back(FEntity::Unpack(Id));
        return true;
    }
private:
    std::vector<std::uint64_t> Hits;
};
} // namespace Maho::Gameplay
