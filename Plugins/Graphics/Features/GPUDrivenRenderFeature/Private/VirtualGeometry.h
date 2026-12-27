// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/GPUDrivenRenderFeature.h>
#include <GPUDriven/VirtualGeometry.h>

namespace Maho::GPUDriven
{
struct FVirtualPrograms;
struct FVirtualBuffers
{
    FRDGBufferHandle Instances, Nodes, Clusters, Ownership;
};

class FVirtualGeometryPasses
{
public:
    [[nodiscard]] bool Initialize(const FRenderContext& Context);
    [[nodiscard]] bool Record(const FRenderFrameContext& Context, const FView& View,
                              FVirtualBuffers Buffers, FVirtualGeometryOutput& Output) const;
private:
    std::shared_ptr<const FVirtualPrograms> Programs;
};
} // namespace Maho::GPUDriven
