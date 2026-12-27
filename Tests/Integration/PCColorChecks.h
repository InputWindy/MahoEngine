// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <OutputRenderFeature/OutputRenderFeature.h>
#include <PostProcessRenderFeature/PostProcessRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <stdexcept>
#include <string_view>

namespace Maho::PCColorChecks
{
// In the two offscreen samples the authored scene has transparent coverage.
// No bloom or intermediate effects are enabled for the baseline measurements.
inline bool CheckGraph(const FRenderBlackboard& Board, const FRDGGraphInspectSnapshot& Graph,
    std::string_view Producer, std::string_view Target, bool Depth)
{
    const auto* Views = Board.Find<FRenderViews>();
    if (!Views || !Views->Captures.empty() || Graph.Passes.size() != 3) return false;
    const auto& V = Views->Main;
    if (V.bDepthOnly || V.GBuffer.BaseColorMetallic.IsValid()
        || V.SceneDepth.Texture.IsValid() != Depth || (Depth && !V.SceneDepth.ReverseZ)
        || !V.SceneColor.Texture.IsValid() || !V.DisplayColor.Texture.IsValid() || !V.OutputColor.Texture.IsValid()
        || V.SceneColor.Texture == V.DisplayColor.Texture || V.DisplayColor.Texture == V.OutputColor.Texture
        || V.SceneColor.Texture == V.OutputColor.Texture || V.OutputColor.Encoding != EOutputEncoding::Linear
        || V.SceneColor.Alpha != ERenderAlpha::Premultiplied || V.DisplayColor.Alpha != V.SceneColor.Alpha
        || V.OutputColor.Alpha != V.DisplayColor.Alpha || V.OutputColor.Texture != Board.FindTexture(Target)) return false;
    const auto& Draw = Graph.Passes.front();
    const auto& Map = Graph.Passes[1];
    const auto& Encode = Graph.Passes.back();
    return Draw.bAlive && Draw.Name == Producer && Map.bAlive && Map.Name == "PostProcess.ToneMapping"
        && Encode.bAlive && Encode.Name == "Output.Encode" && Draw.ExecOrder < Map.ExecOrder
        && Map.ExecOrder < Encode.ExecOrder
        && std::ranges::count_if(Graph.Resources, [](const auto& R) {
            return R.bIsTexture && !R.bExternal && R.Format == ERHIFormat::R16G16B16A16_SFloat;
        }) == 2;
}

// Check every pass ID before aggregating. Keep scene-only GPU measurements
// available beside the three-pass sum so the two workloads remain distinct.
inline double TotalGpuUs(std::span<const FRDGPassGpuTiming> Times, std::uint64_t Graph, std::string_view Producer)
{
    const std::array<std::string_view, 3> Names{Producer, "PostProcess.ToneMapping", "Output.Encode"};
    if (Times.size() != Names.size()) throw std::runtime_error("Missing PC render pass timings");
    double Ms = 0;
    for (std::size_t I = 0; I < Names.size(); ++I)
    {
        const auto& T = Times[I];
        if (T.GraphId != Graph || T.PassName != Names[I] || !std::isfinite(T.DurationMs) || T.DurationMs < 0)
            throw std::runtime_error("Invalid PC render pass timing");
        Ms += T.DurationMs;
    }
    return 1000 * Ms;
}
} // namespace Maho::PCColorChecks
