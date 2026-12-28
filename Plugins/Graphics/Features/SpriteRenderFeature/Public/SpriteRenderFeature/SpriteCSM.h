// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <SpriteRenderFeature/SpriteRenderFeature.h>
#include <ShadowRenderFeature/CSMSampling.h>
#include <ShadowRenderFeature/ShadowRenderFeature.h>

namespace Maho::Sprite
{
// Orthographic sprite plane in the same relative space as the CSM projections.
// Origin corresponds to raster corner (0,0). PixelX and PixelY are world-space
// steps per logical pixel and must span a finite, non-degenerate plane.
struct FReceiverPlane
{
    FShaderFloat3 Origin{};
    FShaderFloat3 PixelX{1,0,0};
    FShaderFloat3 PixelY{0,1,0};
};

template<class TItem>
struct TPlaneRequest
{
    static constexpr bool bDeclarationOnly = true;
    std::span<const TItem> Sprites;
    FRHIClearColor Clear{0,0,0,0};
    FReceiverPlane Plane{};
    std::uint32_t VisibilityMask = ~0u;
    bool bCapture = false;
};

using FPlaneRequest = TPlaneRequest<FSprite>;

template<class TSurfaces = FDefaultSurfaces>
struct TPlaneCSMTraits : TCanvasTraits<FSceneColor, TSurfaces>
{
    using Backend = TBatchBackend<FReceiverPlane, !TSurfaces::Programs.empty()>;
    using FInput = TPlaneRequest<typename Backend::FItem>;
    using FOutput = FSceneColor;
    using FShadowPipeline = Shadow::TShadowPipeline<Shadow::FCSMSampling>;
    static constexpr std::int32_t Order = 200;
    static constexpr auto Requirements = []() consteval
    {
        auto R = CombineRenderRequirements(FBatchTraits::Requirements, FShadowPipeline::Requirements);
        // Pixel scale (vec2) followed by three aligned vec4s.
        R.MinPushConstantBytes = 4 * sizeof(FShaderFloat4);
        return R;
    }();

    static bool Bind(const FRenderFrameContext& Ctx, const FInput& In, FRDGRenderTargetBinding& Target, FOutput& Out)
    {
        return TCanvasTraits<FSceneColor, TSurfaces>::Bind(Ctx, {In.Sprites, In.Clear, In.VisibilityMask, In.bCapture}, Target, Out);
    }
    static bool Draw(const FRenderFrameContext& Ctx, auto& Batch, const FInput& In, FRDGRenderTargetBinding Target)
    {
        return Batch.Record(Ctx, In.Sprites, Target, In.Plane, In.VisibilityMask, In.bCapture);
    }
};

using FPlaneCSMTraits = TPlaneCSMTraits<>;
} // namespace Maho::Sprite
