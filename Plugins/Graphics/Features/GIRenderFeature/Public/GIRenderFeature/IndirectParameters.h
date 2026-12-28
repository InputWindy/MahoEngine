// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/View.h>
#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>
#include <array>

namespace Maho::GPUDriven::LightingShaders
{
MAHO_BEGIN_SHADER_PARAMETERS(FCardInputs)
    MAHO_READ_BUFFER(CardTable)
    MAHO_READ_BUFFER(CardSets)
    MAHO_SAMPLED_TEXTURE_2D(CardRadiance, LinearClamp)
    MAHO_SAMPLED_TEXTURE_2D(CardDepth, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FSkyInputs)
    MAHO_SAMPLED_TEXTURE_CUBE(SkyCube, LinearClamp)
MAHO_END_SHADER_PARAMETERS()

struct FIndirect
{
    std::array<FShaderFloat4, 9> Sky{};
    FShaderFloat4 Gi{}, Scale{};
    FCardInputs CardInputs{};
    FSkyInputs SkyInputs{};
    std::size_t Mode = 0;
    std::uint32_t LookupNodes = 0;
};

} // namespace Maho::GPUDriven::LightingShaders
