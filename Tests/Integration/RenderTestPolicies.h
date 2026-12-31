// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <RenderFramework/RenderTraits.h>

namespace Maho::RenderTests
{
using namespace RenderPolicyMixins;

struct FCompute : TComposeRenderPolicy<THeadlessSurface, TPruneMaterial, TPruneShaderCompiler, TCanvas2DDefaults>
{
    static constexpr bool bPreferAsyncCompute = true;
};

template <template <typename> class Surface>
struct TCanvas : TComposeRenderPolicy<TEnableMaterial, TEnableShaderCompiler, TCanvas2DDefaults, Surface>
{
    static constexpr bool bPreferTileTransient = true;
};
using FCanvas = TCanvas<TWindowedSurface>;
using FOfflineCanvas = TCanvas<THeadlessSurface>;

template <template <typename> class Surface>
using TDriven = TComposeRenderPolicy<TEnableMaterial, TEnableShaderCompiler, TGPUDrivenArch, Surface>;
using FDriven = TDriven<TWindowedSurface>;
using FOfflineDriven = TDriven<THeadlessSurface>;

template <template <typename> class Surface>
using TMobile = TComposeRenderPolicy<TEnableMaterial, TEnableShaderCompiler, TMobileTBDRArch, Surface>;
using FMobile = TMobile<TWindowedSurface>;
using FOfflineMobile = TMobile<THeadlessSurface>;
} // namespace Maho::RenderTests
