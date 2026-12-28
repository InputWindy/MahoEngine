// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GIRenderFeature/IndirectParameters.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <functional>
#include <memory>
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

struct FResources
{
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
    // Declaration-local, kept by the caller only while visiting views.
    struct FSceneLights
    {
        const Gameplay::FRenderScenePacket* Snapshot = nullptr;
        std::vector<const Gameplay::FRenderProxy*> Items;
    };
    using FMatch = std::function<bool(const FLocalLight&)>;
    [[nodiscard]] bool Initialize(const FRenderContext&, std::string& Error, bool Clustered, bool Mega);
    [[nodiscard]] bool Prepare(const FRenderFrameContext&, const FView&, const FRenderViewResources&,
        const FIndirect&, FLightingOutput&, const FMatch&, FSceneLights&, FResources&) const;
private:
    struct FPrograms;
    std::shared_ptr<const FPrograms> Programs;
};

} // namespace Maho::GPUDriven::LightingShaders
