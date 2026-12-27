// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ShadowRenderFeature/ShadowView.h>
#include <VirtualShadowMap/Types.h>

namespace Maho::Shadow
{
class IVirtualCasters : public IShadowCasters
{
public:
    // Import on the declaration driver. Empty selection yields empty geometry.
    // On failure leave Out untouched and abandon this graph. Handles are local.
    [[nodiscard]] virtual bool Import(FRDGGraphView& Graph, VirtualShadow::FPageGeometry& Out) const = 0;
    // Unique within a provider's lifetime for immutable geometry, materials,
    // textures and origin. Zero opts out of cached depth reuse.
    [[nodiscard]] virtual std::uint64_t CacheRevision() const noexcept { return 0; }
};
} // namespace Maho::Shadow
