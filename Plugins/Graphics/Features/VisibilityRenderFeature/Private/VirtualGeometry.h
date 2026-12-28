// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/View.h>
#include <GPUDriven/VirtualGeometry.h>

namespace Maho::GPUDriven
{
struct FVirtualPrograms;
struct FVirtualBuffers
{
    FRDGBufferHandle Instances, Nodes, Clusters, Ownership;
    std::uint32_t Participation;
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
