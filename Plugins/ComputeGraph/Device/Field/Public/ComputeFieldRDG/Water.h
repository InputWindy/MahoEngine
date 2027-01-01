// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeField/Water.h>
#include <ComputeGraph/Graph.h>
#include <ComputeRDG/Record.h>

namespace Maho::ComputeFieldRDG
{
struct FIntegrate
{
    static constexpr FShaderGroupSize GroupSize{8,8,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Prior)
        MAHO_READ_BUFFER(Events)
        MAHO_WRITE_BUFFER(Next)
        MAHO_SHADER_VALUE(std::uint32_t, Width)
        MAHO_SHADER_VALUE(std::uint32_t, Height)
        MAHO_SHADER_VALUE(std::uint32_t, Step)
        MAHO_SHADER_VALUE(std::uint32_t, EventCount)
    MAHO_END_SHADER_PARAMETERS()

    static const std::string_view Source;
};

// Synchronously borrowed during declaration. The plan contains no device
// handles. The caller supplies one graph and a pipeline prepared on its device.
struct FRecording
{
    FRDGGraphView& Graph;
    const TComputePipeline<FIntegrate>& Pipeline;
    const FRHICapabilities& Caps;
    ComputeRDG::FBufferStep State;
    FRHIExtent2D Size;
    std::uint32_t MaxSubsteps;
};

// Advance the same finite field as ComputeField::Advance. The entire log
// can be supplied. Only events in (From, To] are uploaded, in source order.
// Cell values and impulses must stay representable throughout the interval.
// The returned field is the graph-local candidate of the supplied state.
[[nodiscard]] Compute::TResourceRef<FRDGBufferHandle> AddWater(Compute::FGraph& Plan, std::string_view Name,
    Compute::TResourceRef<FRecording> Recording, Compute::TResourceRef<std::vector<ComputeField::FImpulse>> Log);
}
