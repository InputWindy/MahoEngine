// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/RenderFramework.h>

#include <SpriteRenderFeature/SpriteRenderFeature.h>

namespace Maho::PCCanvas
{
using Sprite::FactoryName;
using Sprite::PassName;
using Sprite::FSprite;

// Exercise both output paths with a single live material registry.
enum class ECanvasSpace : std::uint8_t { SceneLinear, DisplayLinear };
struct FFrame
{
    static constexpr bool bDeclarationOnly = true;
    std::span<const FSprite> Sprites;
    FRHIClearColor Clear{0, 0, 0, 0};
    ECanvasSpace Space = ECanvasSpace::SceneLinear;
    std::uint32_t VisibilityMask = ~0u;
    bool bCapture = false;
};

struct FTraits : TExtendRenderPolicy<TRenderTraits<ERenderProfile::Canvas2D>,
    RenderPolicyMixins::THeadlessSurface, RenderPolicyMixins::TEnableShaderCompiler>
{
    static constexpr bool bPreferTileTransient = false;
    static constexpr bool bUseGpuTimings = true;
    static constexpr bool bHasInlineFrameHooks = true;
    static void OnBeforeRecordInline(const FRenderFrameContext& Ctx);
};

struct FCanvasTraits : Sprite::FBatchTraits
{
    using FInput = FFrame;
    using FOutput = FRenderViewResources;
    static constexpr std::int32_t Order = 0;
    static bool Bind(const FRenderFrameContext&, const FFrame&, FRDGRenderTargetBinding&, FOutput&);
    static void Publish(const FRenderFrameContext& Ctx, const FOutput& Out);
};

using FRenderer = TRenderFramework<ERenderProfile::Canvas2D, FTraits>;
using FCanvasFeature = Sprite::TSpriteRenderFeature<FCanvasTraits>;
} // namespace Maho::PCCanvas
