// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <HZBRenderFeature/HZBRenderFeature.h>
#include <RenderFramework/RenderResources.h>

namespace Maho::Forward
{
// Optional. The project supplies a current-graph pyramid created with
// HZB::FHistory::Describe, or imports its own history image of that shape.
// History rotation and retirement are owned by the project.
struct FHZBTarget
{
    FRDGTextureHandle Current{};
};

struct FDepthExport
{
    bool Initialize(const FRenderContext&) noexcept { return true; }
    bool Record(const FRenderFrameContext& Context, const FRenderViews& Views, HZB::FRequests& Out) const
    {
        const auto* Target = Context.Blackboard->Find<FHZBTarget>();
        const auto Depth = Views.Main.SceneDepth;
        if (!Target || !Depth.ReverseZ || !Context.Builder.GetTextureDesc(Depth.Texture)
            || !Context.Builder.GetTextureDesc(Target->Current)) return false;
        Context.Blackboard->RequireResult<HZB::FPyramids>();
        Out.Views.push_back({Depth.Texture, Target->Current});
        return true;
    }
};

struct FDepthExportTraits
{
    using FInput = FRenderViews;
    using FOutput = HZB::FRequests;
    using FBackend = FDepthExport;
    using FConsumes = std::tuple<FSceneDepth>;
    using FProduces = std::tuple<FOutput>;
    using FCompletion = std::tuple<HZB::FPyramids>;
    static constexpr std::string_view Name = "Forward.ExportDepth";
    static constexpr std::int32_t Order = 210;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{.DepthAttachment = true, .ReverseZ = true};
};

struct FHierarchyTraits : HZB::FComputeTraits
{
    // Forward depth is produced by the fused opaque and lighting pass.
    static constexpr std::int32_t Order = 220;
};

using FExportDepth = TGraphRenderFeature<FDepthExportTraits>;
using FBuildHZB = HZB::THZBRenderFeature<FHierarchyTraits>;
} // namespace Maho::Forward
