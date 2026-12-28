// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <HZBRenderFeature/History.h>
#include <tuple>
#include <vector>

namespace Maho::HZB
{

struct FDepth
{
    FRDGTextureHandle Depth, Pyramid;
    FHistory* History{}; // Optional for a graph-local pyramid.
};
struct FRequests
{
    static constexpr bool bDeclarationOnly = true;
    std::vector<FDepth> Views;
};
struct FPyramids { std::vector<FRDGTextureHandle> Views; };

// A tracked pyramid becomes eligible for reuse only after all mips were
// recorded and the RDG ticket was accepted.
class FCompute
{
public:
    [[nodiscard]] bool Initialize(const FRenderContext& Context);
    [[nodiscard]] bool Record(const FRenderFrameContext& Context,
        FRDGTextureHandle Depth, FRDGTextureHandle Pyramid) const;

    [[nodiscard]] bool Record(const FRenderFrameContext& Context, const FRequests& In, FPyramids& Out) const
    {
        Out.Views.reserve(In.Views.size());
        for (const auto& Request : In.Views)
        {
            if (Request.Pyramid.IsValid() != Request.Depth.IsValid()) return false;
            if (Request.History && !Request.Pyramid.IsValid()) return false;
            if (Request.Pyramid.IsValid())
            {
                for (const auto Prior : Out.Views)
                    if (Prior == Request.Pyramid) return false;
                if (!Record(Context, Request.Depth, Request.Pyramid)) return false;
                if (Request.History
                    && !Request.History->MarkRecorded(Context.Builder, Request.Depth, Request.Pyramid)) return false;
            }
            Out.Views.push_back(Request.Pyramid);
        }
        return true;
    }
private:
    struct FDepthMin;
    struct FReduce;
    TCompiledShader<FDepthMin> Base;
    TCompiledShader<FReduce> Reduce;
};

struct FComputeTraits
{
    using FInput = FRequests;
    using FOutput = FPyramids;
    using FBackend = FCompute;
    using FConsumes = std::tuple<FInput>;
    using FProduces = std::tuple<FOutput>;
    static constexpr std::string_view Name = "HZB.Compute";
    static constexpr int Order = 3;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.DepthFormat = ERHIFormat::D32_SFloat;
        R.ReverseZ = true;
        R.SampleCount = ERHISampleCount::Count1;
        R.MinComputeWorkGroupSize = {8, 8, 1};
        R.MinComputeWorkGroupInvocations = 64;
        R.MinComputeWorkGroupCount = {1, 1, 1};
        return R;
    }();
};

template<class TTraits>
using THZBRenderFeature = TGraphRenderFeature<TTraits>;
} // namespace Maho::HZB
