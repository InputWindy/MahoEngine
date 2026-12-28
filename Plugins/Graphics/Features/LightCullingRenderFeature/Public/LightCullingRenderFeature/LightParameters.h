// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/View.h>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Maho::GPUDriven::LightingShaders
{
inline constexpr std::uint32_t GridRows = 5, ReservoirRows = 7;
inline constexpr std::uint32_t GridWords = 16 * 9 * 24 * (32 + 2);

MAHO_BEGIN_SHADER_PARAMETERS(FUnused)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FLocalInputs)
    MAHO_READ_BUFFER(LightTable)
    MAHO_READ_BUFFER(LightLists)
MAHO_END_SHADER_PARAMETERS()

// The scene light index sees both local and directional emitters in one
// traversal. It forwards the latter to lighting without scanning twice.
struct FDirectionalLight
{
    FShaderFloat3 Direction{}, Radiance{};
};

// Preserve the exact source values behind nonzero table references. The
// consumer can match these without rescanning every emitter or inverting
// a packed reciprocal radius. No sampling policy participates in extraction.
struct FProjectedEmitter
{
    std::uint32_t Projection{};
    ELocalLight Type{};
    FShaderFloat3 Position{};
    float Radius{};
};

struct FLightList
{
    FLightingOutput Buffers{};
    FRDGBufferHandle Table{};
    std::uint32_t Count{};
    float Near{}, SliceScale{};
    std::optional<FDirectionalLight> Sun;
    std::vector<FProjectedEmitter> Projected;
};

// Only MegaLights reads the same surfaces as deferred lighting. Keep
// sampled inputs so the resolve cannot accidentally shade a different set.
MAHO_BEGIN_SHADER_PARAMETERS(FSurfaceTextures)
    MAHO_SAMPLED_TEXTURE_2D(BaseMetal, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(NormalRoughness, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(ReverseDepth, NearestClamp)
    MAHO_SAMPLED_UINT_TEXTURE_2D(SurfaceData, NearestClamp)
MAHO_END_SHADER_PARAMETERS()

template<std::size_t N>
using TModelInputs = TSampledTextures<"ModelAttribute", N, ERHISamplerType::NearestClamp>;

struct FSurfaceInputs
{
    FShaderMatrix4 Inverse{};
    FShaderFloat4 Eye{};
    FSurfaceTextures Textures{};
    decltype(FGBuffer::Attributes) Attributes{};

    template<std::size_t N>
    [[nodiscard]] TModelInputs<N> ModelInputs() const
    {
        TModelInputs<N> Out{};
        if constexpr (N > 0)
            for (std::size_t I=0; I<N; ++I) Out[I] = Attributes[I];
        return Out;
    }
    [[nodiscard]] bool Matches(const FRenderViewResources&) const noexcept;
};

struct FSurfaceLayout
{
    FMaterialHash128 Signature{};
    std::uint32_t AttributeCount{};
    [[nodiscard]] bool Initialize(MaterialLighting::FModels);
    [[nodiscard]] bool Bind(const FRenderFrameContext&, const FView&, const FRenderViewResources&, FSurfaceInputs&) const;
};

struct FMegaLightList : FLightList
{
    FSurfaceInputs Sampled{};
};

class FLightPasses final
{
public:
    // Only stable row numbers are retained. Every read resolves against
    // the current packet, including edits that share a page with a light.
    struct FSceneLights
    {
        Gameplay::FRenderSceneSnapshot Snapshot;
        std::vector<std::size_t> Rows;
        std::size_t Visited = 0;
        [[nodiscard]] bool Update(const Gameplay::FRenderSceneSnapshot& Scene);
        [[nodiscard]] bool CaptureCandidateFloor(std::span<const FView> Views, std::uint64_t& Floor);
    };
    [[nodiscard]] bool Initialize(const FRenderContext&, bool Clustered, bool Mega);
    [[nodiscard]] bool Prepare(const FRenderFrameContext&, const FView&, std::size_t ViewIndex, FLightList&);
    FSceneLights SceneLights;
private:
    struct FPrograms;
    std::shared_ptr<const FPrograms> Programs;
};

// Different translation unit. A clustered-only consumer needs no reservoir
// program, GBuffer decoder, or project shading model specialization.
class FMegaPasses final
{
public:
    [[nodiscard]] bool Initialize(const FRenderContext&, MaterialLighting::FModels);
    [[nodiscard]] bool Record(const FRenderFrameContext&, const FView&, std::size_t ViewIndex,
        std::uint64_t& CaptureFloor, FMegaLightList&) const;
private:
    struct FPrograms;
    std::shared_ptr<const FPrograms> Programs;
};
} // namespace Maho::GPUDriven::LightingShaders
