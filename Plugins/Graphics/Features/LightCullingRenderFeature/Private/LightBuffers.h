// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once
#include <LightCullingRenderFeature/LightParameters.h>
#include <RenderFramework/DispatchLimits.h>
#include <utility>

namespace Maho::GPUDriven::LightingShaders
{
using FBuffer = FRDGBufferHandle;
using EBuffer = ERHIBufferUsage;

inline std::uint32_t CandidateFloor(const FMegaLights& Settings)
{
    return Settings.MinCandidates ? Settings.MinCandidates : Settings.Candidates;
}

template<class T>
FBuffer Upload(FRDGGraphView& Graph, const T& Span, EBuffer Usage, std::string_view Name)
{
    const auto Bytes = std::as_bytes(std::span(Span));
    return Graph.CreateTransientBuffer({Bytes.size(), Usage, ERHIMemoryUsage::CpuToGpu, Name}, Bytes);
}

inline FBuffer Storage(FRDGGraphView& Graph, std::uint64_t Words, std::string_view Name)
{
    return Graph.CreateTransientBuffer({Words*4, EBuffer::Storage | EBuffer::TransferSrc, ERHIMemoryUsage::GpuOnly, Name});
}

template<class S, class P>
bool Dispatch(const FRenderFrameContext& Ctx, std::string_view Name, const TCompiledShader<S>& Shader, P Args,
              FRHIExtent2D Extent)
{
    if (!FitsDispatch2D<S>(*Ctx.Caps, Extent)) return false;
    const auto Flags = Ctx.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    return Ctx.Builder.AddPass(Name, Ctx.Pipelines.GetOrCreateComputePipeline(Shader), std::move(Args),
                               Dispatch2D(Extent), Flags);
}

} // namespace Maho::GPUDriven::LightingShaders
