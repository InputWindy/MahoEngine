// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <GIRenderFeature/IndirectParameters.h>
#include <GPUDriven/Detail/ViewResources.h>

namespace Maho::GPUDriven
{
// Bound card tables and SH belong to one graph only. The lighting consumer
// cannot substitute a different sky, atlas or camera list after preparation.
struct FResolvedViews;
struct FIndirectViews
{
    std::uint64_t GraphId{};
    std::vector<LightingShaders::FIndirect> Views;
};

bool PrepareIndirect(const FRenderFrameContext&, const FLighting&, LightingShaders::FIndirect&);

template<bool SurfaceCache>
struct TIndirectTraits
{
    using FInput = FRenderViews;
    struct FOutput : FIndirectViews {};
    using FConsumes = std::tuple<FResolvedViews>;
    using FProduces = std::tuple<FOutput>;
    static constexpr bool Cards = SurfaceCache;
    static constexpr std::string_view Name = Cards ? "GI.SurfaceCache" : "GI.SkySH";
    static constexpr int Order = 160;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements{};
    struct FBackend
    {
        bool Initialize(const FRenderContext&) { return true; }
        bool Record(const FRenderFrameContext& Ctx, const FInput& Images, FOutput& Out) const
        {
            Out.GraphId = Ctx.Builder.GetGraphId();
            Out.Views.resize(1 + Images.Captures.size());
            return Private::VisitColorViews(Ctx, [&](const FView& View, auto&, auto&, std::size_t Index)
            {
                if (!View.Lighting) return true;
                if constexpr (!Cards) if (View.Lighting->SurfaceCache) return false;
                return PrepareIndirect(Ctx, *View.Lighting, Out.Views[Index]);
            });
        }
    };
};

template<class TTraits>
using TGIRenderFeature = TGraphRenderFeature<TTraits>;
} // namespace Maho::GPUDriven
