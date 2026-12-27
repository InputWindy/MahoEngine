// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/Backend.h>
#include <HZBRenderFeature/History.h>

namespace Maho { class ISpatialAccelService; }

namespace Maho::GPUDriven
{
using FOcclusion = HZB::FHistory;

class FHierarchy;
// Build under an active SpatialAccel lease. Each result belongs to one
// immutable scene, independent of the service and all earlier snapshots.
// Pass the previous hierarchy to reuse its DFS topology when the candidate
// count matches. Candidate rows are the leaf identities. A material-only
// change shares the node storage. Omit Previous to explicitly
// repartition after large moves. A count change also requests a fresh build.
// Null signals invalid input or service rejection. Allocation and provider
// exceptions may propagate. Previously published hierarchies are unchanged.
[[nodiscard]] std::shared_ptr<const FHierarchy> BuildHierarchy(
    std::shared_ptr<const FScene> Scene, ISpatialAccelService& Service,
    const std::shared_ptr<const FHierarchy>& Previous = {});
} // namespace Maho::GPUDriven
