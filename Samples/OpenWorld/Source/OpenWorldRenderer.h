// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/RenderFramework.h>

namespace Maho::OpenWorld
{
// Keep the PC template offscreen. The project explicitly requires both
// capabilities and leaves the choice of shading path to render features.
struct FOpenWorldRenderTraits : TExtendRenderPolicy<TRenderTraits<ERenderProfile::GPUDriven>,
    RenderPolicyMixins::THeadlessSurface>
{
    static constexpr bool bRequireBindless = true;
    static constexpr bool bRequireMultiDrawIndirect = true;
};

using FOpenWorldRenderer = TRenderFramework<ERenderProfile::GPUDriven, FOpenWorldRenderTraits>;
} // namespace Maho::OpenWorld
