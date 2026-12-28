// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <VirtualShadowMap/Types.h>
#include <RenderFramework/IRenderFeature.h>
#include <ShadowRenderFeature/SilhouetteInputs.h>

#include <cstdint>
#include <string>

namespace Maho::VirtualShadow
{
struct FPageGeometry;

namespace Detail
{
// One rendering scope for the physical pool. Jobs are indexed by physical
// page. The GPU writes the draw metadata and commands in matching order.
class FPageRaster
{
    FShaderProgram Clear, Solid, Textured, AnimatedSolid, AnimatedTextured;
    Shadow::FSilhouetteLayout Columns;

public:
    [[nodiscard]] bool Initialize(const FRenderContext& Ctx, const FMaterialSilhouettes&, std::string& Error);
    [[nodiscard]] bool Record(const FRenderFrameContext& Ctx, const FPageGeometry& Geometry,
        FRDGTextureHandle Atlas, bool Load, std::uint32_t PoolPagesXY, FRDGBufferHandle Jobs,
        FRDGBufferHandle Draws, FRDGBufferHandle Commands, FRDGBufferHandle Counters,
        std::uint32_t MaxCommands, float MaterialTime) const;
};
} // namespace Detail
} // namespace Maho::VirtualShadow
