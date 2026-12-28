// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ShadowRenderFeature/CascadeDepth.h>
#include <ShadowRenderFeature/CSMSampling.h>
#include <ShadowRenderFeature/ShadowRenderFeature.h>

#include <algorithm>

namespace Maho::Shadow
{
struct FPrebuiltCSMTraits
{
    using FRequest = FCascades;
    using FSamplingPolicy = FCSMSampling;
    using Backend = TPrebuiltShadowBackend<FRequest, FSamplingPolicy>;
    static constexpr std::string_view Name = "Shadow.CSM.Prebuilt";
    static constexpr std::int32_t Order = 100;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = FSamplingPolicy::Requirements;
};

// Geometry selects live rendering. With no geometry the caller must
// supply one prebuilt atlas. Matrices and filtering are common to both.
struct FCSMRequest
{
    FCascades Cascades;
    const FCascadeGeometry* Geometry = nullptr;
    // Hand-built requests have no preselected graph or resolution.
    std::uint64_t PreparedGraph = 0;
    std::uint32_t PreparedTile = 0;
    float MaterialTime = 0;

    [[nodiscard]] bool Matches(const FRDGGraphView& Graph, std::uint32_t Tile) const noexcept
    {
        return (!PreparedGraph && !PreparedTile)
            || (PreparedGraph && PreparedGraph == Graph.GetGraphId() && PreparedTile == Tile);
    }
};

struct FCascadeSettings
{
    std::span<const float> Distances; // increasing camera-space far distances
    float CasterExtension = 0; // extend towards the light in world units
    float Strength = 1, DepthBias = .0002f, NormalOffset = .015f, OffsetPerLevel = .025f;
    float MinimumVisibility = 0;
};

namespace Detail
{
[[nodiscard]] const FCSMRequest* PrepareCascades(FRDGGraphView&, const FShadowView&,
    const ICascadeCasters&, const FCascadeSettings&, std::uint32_t Tile);
}

template<std::uint32_t MaxCascades, std::uint32_t TileResolution>
class TCascadedShadowBackend
{
    static_assert(MaxCascades >= 1 && MaxCascades <= 4);
    static_assert(TileResolution > 0 && TileResolution <= INT32_MAX / (MaxCascades == 1 ? 1 : 2));
    FCascadeDepthPasses Depth;
public:
    static constexpr std::uint32_t MaxAtlasDimension = TileResolution * (MaxCascades == 1 ? 1u : 2u);
    using FConfig = FMaterialSilhouettes;
    static FRenderRequirements Requirements(FRenderRequirements R, const FConfig& Config) noexcept
    {
        if (!Config.Programs.empty())
        {
            R.MinPushConstantBytes = std::max<std::uint32_t>(R.MinPushConstantBytes, FCascadeDepthPasses::SilhouettePushBytes);
            const auto Used = Config.Inputs();
            if (Used.Textures)
            {
                R.Bindless = true;
                R.MinBindlessTextures = std::max(R.MinBindlessTextures, 1u);
            }
            if (Used.Textures || Used.Values || Used.UVs > 1 || Used.Colors || Used.Data)
                R.MinStorageBufferRange = std::max<std::uint64_t>(R.MinStorageBufferRange, sizeof(std::uint32_t));
        }
        return R;
    }
    bool Initialize(const FRenderContext& Context, std::string& Error, const FConfig& Config = {})
    {
        return Depth.Initialize(Context, Error, Config);
    }
    [[nodiscard]] bool Record(const FRenderFrameContext& Context, const FCSMRequest& Request,
        const FRenderViewResources*, std::size_t, FCSMSampling& Out) const
    {
        if (Out.IsEnabled() || !Request.Matches(Context.Builder, TileResolution)) return false;
        auto Cascades = Request.Cascades;
        if (Cascades.WorldToClip.empty() || Cascades.WorldToClip.size() > MaxCascades) return false;
        if (Request.Geometry)
        {
            auto& Atlas = Cascades.Atlas;
            if (Atlas.Texture.IsValid() || Atlas.GraphTexture.IsValid()
                || !Depth.Record(Context, Cascades.WorldToClip, TileResolution,
                                 *Request.Geometry, Atlas.GraphTexture, Request.MaterialTime)) return false;
        }
        return BindSampling(Context, Cascades, Out,
            Request.Geometry ? ECascadePacking::Compact : ECascadePacking::Quadrants);
    }
};

template<std::uint32_t MaxCascades = 4, std::uint32_t TileResolution = 1024>
struct TCSMTraits
{
    using FRequest = FCSMRequest;
    using FSamplingPolicy = FCSMSampling;
    using Backend = TCascadedShadowBackend<MaxCascades, TileResolution>;

    // Driver only. Publish the returned request in this graph, then observe
    // the casters after submission. Null or exception requires aborting the graph.
    [[nodiscard]] static const FRequest* Prepare(FRDGGraphView& Graph, const FShadowView& View,
        const ICascadeCasters& Casters, const FCascadeSettings& Settings)
    {
        if (Settings.Distances.size() > MaxCascades) return nullptr;
        return Detail::PrepareCascades(Graph, View, Casters, Settings, TileResolution);
    }

    static constexpr std::string_view Name = "Shadow.CSM";
    static constexpr std::int32_t Order = 100;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        auto R = FSamplingPolicy::Requirements;
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinTextureDimension2D = std::max(R.MinTextureDimension2D, Backend::MaxAtlasDimension);
        R.MinPushConstantBytes = sizeof(FShaderFloat2); // mask threshold and opacity
        return R;
    }();
};
} // namespace Maho::Shadow
