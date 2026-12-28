// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GIRenderFeature/IndirectParameters.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <Material/SurfaceLighting.h>
#include <RenderScene/RenderSceneTypes.h>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Maho::GPUDriven::LightingShaders
{
inline constexpr std::uint32_t LightingRows = 28;
inline constexpr std::uint32_t GridWords = 16 * 9 * 24 * (32 + 2);
MAHO_BEGIN_SHADER_PARAMETERS(FSurfaceParameters)
    MAHO_UNIFORM_BUFFER(LightingData, LightingRows)
    MAHO_SAMPLED_TEXTURE_2D(BaseMetal, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(NormalRoughness, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(ReverseDepth, NearestClamp)
    MAHO_SAMPLED_UINT_TEXTURE_2D(SurfaceData, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FUnused)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FLocalInputs)
    MAHO_READ_BUFFER(LightTable)
    MAHO_READ_BUFFER(LightLists)
MAHO_END_SHADER_PARAMETERS()

template<std::size_t N>
using TModelInputs = TSampledTextures<"ModelAttribute", N, ERHISamplerType::NearestClamp>;

struct FResources
{
    decltype(FGBuffer::Attributes) Attributes{};
    decltype(FGBuffer::ShadingSignature) ShadingSignature{};
    template<std::size_t N>
    [[nodiscard]] TModelInputs<N> ModelInputs() const
    {
        TModelInputs<N> Out{};
        if constexpr (N > 0)
            for (std::size_t I=0; I<N; ++I) Out[I] = Attributes[I];
        return Out;
    }
    FSurfaceParameters Surface{};
    FLocalInputs LocalInputs{};
    FCardInputs CardInputs{};
    FSkyInputs SkyInputs{};
    std::size_t Mode = 0;
};

// Geometry, light lists and GI are independent of the sampling policy.
class FLightingPasses final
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
    using FMatch = std::function<bool(const FLocalLight&)>;
    [[nodiscard]] bool Initialize(const FRenderContext&, std::string& Error, bool Clustered, bool Mega, MaterialLighting::FModels);
    [[nodiscard]] bool Prepare(const FRenderFrameContext&, const FView&, std::size_t ViewIndex, const FRenderViewResources&,
        const FIndirect&, FLightingOutput&, const FMatch&, FSceneLights&, std::uint64_t& CaptureFloor, FResources&) const;
private:
    struct FPrograms;
    std::shared_ptr<const FPrograms> Programs;
};

} // namespace Maho::GPUDriven::LightingShaders
