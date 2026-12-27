// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/GPUDrivenRenderFeature.h>

namespace Maho::GPUDriven
{

// The caller supplies a single-sample D32 reverse-Z image and a distinct
// pyramid of Describe(DepthExtent). Pixel p maps to p >> (level + 1).
// The caller owns both images and publishes history only after submission.
class FOcclusionPasses
{
public:
    [[nodiscard]] bool Initialize(const FRenderContext& Context);
    [[nodiscard]] bool Record(const FRenderFrameContext& Context,
        FRDGTextureHandle Depth, FRDGTextureHandle Pyramid) const;

private:
    struct FDepthMin;
    struct FReduce;
    TCompiledShader<FDepthMin> Base;
    TCompiledShader<FReduce> Reduce;
};

} // namespace Maho::GPUDriven
