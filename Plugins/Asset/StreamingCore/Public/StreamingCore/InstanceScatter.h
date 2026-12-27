// Adapted from Maho2 StreamingCore (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <StreamingCore/InstanceTable.h>
#include <RDG/IRDG.h>

namespace Maho::Streaming
{
// Persistent SoA tables. On first publication or after growth use Full,
// on subsequent updates use Dirty. Host calls ClearDirty only after success.
// All destinations must be distinct, sized for the CPU table's capacity.
// Caller supplies the live set to consumers. Removal also clears the old row.
struct FInstanceBuffers
{
    FRDGBufferHandle Bounds, Meta, Custom;
};

enum class EUpload { Dirty, Full };

struct FInstanceScatter
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Rows)
        MAHO_WRITE_BUFFER(Bounds)
        MAHO_WRITE_BUFFER(Meta)
        MAHO_WRITE_BUFFER(Custom)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= Params.Count) return;
    uint src = i * 44u;
    uint slot = Rows[src];
    for (uint w = 0u; w < 8u; ++w) Bounds[slot*8u + w] = Rows[src+4u+w];
    for (uint w = 0u; w < 16u; ++w) {
        Meta[slot*16u + w] = Rows[src+12u+w];
        Custom[slot*16u + w] = Rows[src+28u+w];
    }
}
)glsl";
};

// Serialize on the graph driver. The CPU snapshot is copied into graph-owned
// upload memory on return. Only a table can produce rows, so conflicting
// duplicate writes cannot race in a dispatch.
template<class G>
[[nodiscard]] bool RecordInstanceScatter(G& Graph, const TComputePipeline<FInstanceScatter>& Pipeline,
    const FRHICapabilities& Caps, const FUnifiedInstanceTable& Table, FInstanceBuffers Out, EUpload Mode)
{
    const auto N = static_cast<std::uint64_t>(Table.GetCapacity());
    if (!N || !Pipeline.IsValid() || Out.Bounds == Out.Meta || Out.Meta == Out.Custom
        || Out.Custom == Out.Bounds || Graph.GetBufferSize(Out.Bounds) < N * sizeof(FUnifiedInstanceBoundsGpu)
        || Graph.GetBufferSize(Out.Meta) < N * sizeof(FUnifiedInstanceMetaGpu)
        || Graph.GetBufferSize(Out.Custom) < N * sizeof(FUnifiedInstanceCustomDataGpu)) return false;
    const auto Pending = Mode == EUpload::Full ? Table.GetLiveCount() : Table.GetDirtyCount();
    if ((Mode != EUpload::Full && Mode != EUpload::Dirty)
        || Graph.GetBufferSize(Out.Bounds) > Caps.MaxStorageBufferRange
        || Graph.GetBufferSize(Out.Meta) > Caps.MaxStorageBufferRange
        || Graph.GetBufferSize(Out.Custom) > Caps.MaxStorageBufferRange
        || std::uint64_t{Pending} * sizeof(FUnifiedInstanceScatterRowGpu) > Caps.MaxStorageBufferRange
        || (Pending + 63u) / 64u > Caps.MaxComputeWorkGroupCount[0]) return false;
    std::vector<FUnifiedInstanceScatterRowGpu> Rows;
    if (!Table.BuildScatterRows(Rows, Mode == EUpload::Full)) return true;
    const auto Bytes = std::as_bytes(std::span(Rows));
    const auto Input = Graph.CreateTransientBuffer({Bytes.size(), ERHIBufferUsage::Storage,
        ERHIMemoryUsage::CpuToGpu, "Streaming.InstanceDeltas"}, Bytes);
    const auto Count = static_cast<std::uint32_t>(Rows.size());
    return Input.IsValid() && Graph.AddPass("Streaming.InstanceScatter", Pipeline,
        FInstanceScatter::FParameters{Input, Out.Bounds, Out.Meta, Out.Custom, Count},
        Dispatch2D({Count,1}), ERDGPassFlags::NeverCull);
}
} // namespace Maho::Streaming
