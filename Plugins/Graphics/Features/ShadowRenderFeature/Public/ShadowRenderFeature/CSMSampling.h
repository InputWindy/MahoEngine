// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RenderFramework/RenderRequirements.h>
#include <ShadowRenderFeature/Image.h>
#include <ShadowRenderFeature/Sampling.h>

#include <cstdint>
#include <span>

namespace Maho { class FRDGGraphView; struct FRenderFrameContext; }

namespace Maho::Shadow
{
// One to four column-major light clip matrices, finest first. The first
// covering projection wins. Tiles are row-major with positive viewport
// height and forward depth [0,1]. Positions use the view origin.
struct FCascades
{
    FImage Atlas{};
    std::span<const FShaderMatrix4> WorldToClip;
    float Strength = 1;
    float DepthBias = .0002f, NormalOffset = .015f, OffsetPerLevel = .025f;
    float MinimumVisibility = 0;
};

// Prebuilt atlases use four quadrants by default. The live producer
// allocates just one tile for a single cascade and one row for two.
enum class ECascadePacking { Quadrants, Compact };

inline constexpr std::uint32_t CascadeSamplingRows = 4 * 4 + 2;

// A bound packet contains only this graph's handles. Copy its parameters
// during pass declaration. Directional cascades have no local projections.
class FCSMSampling final
{
public:
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(CascadeData, CascadeSamplingRows)
        MAHO_SAMPLED_TEXTURE_2D(CascadeDepth, NearestClamp)
    MAHO_END_SHADER_PARAMETERS()

    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.MinTextureDimension2D = 2;
        R.MinUniformBufferRange = CascadeSamplingRows * sizeof(FShaderFloat4);
        return R;
    }();

    [[nodiscard]] static const char* Source();
    [[nodiscard]] const FParameters& GetParameters() const noexcept { return Inputs; }
    [[nodiscard]] bool IsEnabled() const noexcept { return GraphId != 0; }
    [[nodiscard]] bool IsValidFor(const FRDGGraphView&) const noexcept;
    [[nodiscard]] bool MatchesLocalLight(std::uint32_t, ELocal, const FShaderFloat3&, float) const noexcept
    {
        return false;
    }

private:
    friend bool BindSampling(const FRenderFrameContext&, const FCascades&, FCSMSampling&, ECascadePacking);
    FParameters Inputs{};
    std::uint64_t GraphId = 0;
};

// Driver thread, once per packet. Matrices are borrowed during this call.
// External images must survive GPU retirement. On failure or allocation
// exception the caller must abandon the graph. Out remains unchanged.
[[nodiscard]] bool BindSampling(const FRenderFrameContext&, const FCascades&, FCSMSampling& Out,
                                ECascadePacking Packing = ECascadePacking::Quadrants);
} // namespace Maho::Shadow
