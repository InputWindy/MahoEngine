// Adapted from Maho2 VirtualShadowMap (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RDG/PassParameters.h>

namespace Maho::Shadow
{
// A sampled external image starts in ShaderRead. Its owner retains the image
// through completion of every graph using it. Or provide one graph-local image
// from an earlier pass via the blackboard. Only one form may be set.
struct FImage
{
    FRHITextureHandle Texture{};
    FRHITextureDesc Desc{};
    FRDGTextureHandle GraphTexture{};
};
} // namespace Maho::Shadow
