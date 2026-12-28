// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <SpriteRenderFeature/SpriteCSM.h>
#include "Batch.h"

namespace Maho::Sprite
{
template<>
struct Detail::TLighting<FReceiverPlane>
{
    using FSampling = Shadow::FCSMSampling;
    using FShadowPipeline = FPlaneCSMTraits::FShadowPipeline;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSampling::FParameters, Cascades)
        MAHO_SHADER_VALUE(FShaderFloat4, PlaneOrigin)
        MAHO_SHADER_VALUE(FShaderFloat4, PlaneX)
        MAHO_SHADER_VALUE(FShaderFloat4, PlaneY)
    MAHO_END_SHADER_PARAMETERS()

    static constexpr std::string_view Code = R"glsl(
vec3 SpriteWorld() {
    return Params.PlaneOrigin.xyz + Params.PlaneX.xyz * gl_FragCoord.x + Params.PlaneY.xyz * gl_FragCoord.y;
}
vec3 SpriteNormal() { return vec3(Params.PlaneOrigin.w, Params.PlaneX.w, Params.PlaneY.w); }
float SpriteVisibility(FMaterialPixelParams mp) {
    return SampleDirectionalShadow(mp.WorldPos, mp.WorldNormal, gl_FragCoord.xy);
}
)glsl";
    static void Emit(std::string& Out)
    {
        Out += FSampling::Source();
        Out += Code;
    }
    static void Hash(FMaterialHasher& H) noexcept
    {
        H.AppendText(FSampling::Source());
        H.AppendText(Code);
    }
    static bool Prepare(const FRenderFrameContext& Ctx, const FReceiverPlane& Plane, FParameters& Out)
    {
        const FShadowPipeline::FViews* Shadows = nullptr;
        if (!Ctx.Blackboard || !FShadowPipeline::Read(*Ctx.Blackboard, Shadows)
            || !Shadows || !Shadows->Captures.empty()) return false;
        const auto* Sampling = Shadows->Main.Get<FSampling>();
        if (!Sampling || !Sampling->IsValidFor(Ctx.Builder)) return false;

        const auto& O = Plane.Origin;
        const auto& X = Plane.PixelX;
        const auto& Y = Plane.PixelY;
        for (int I = 0; I < 3; ++I)
        {
            const auto Range = std::abs(double(O[I])) + std::abs(double(X[I])) * Ctx.TargetExtent.Width
                + std::abs(double(Y[I])) * Ctx.TargetExtent.Height;
            if (!(Range <= std::numeric_limits<float>::max())) return false;
        }
        const double A = double(X[1])*Y[2] - double(X[2])*Y[1];
        const double B = double(X[2])*Y[0] - double(X[0])*Y[2];
        const double C = double(X[0])*Y[1] - double(X[1])*Y[0];
        const double Length = std::hypot(A, B, C);
        if (!(Length > 0)) return false;
        Out.Cascades = Sampling->GetParameters();
        Out.PlaneOrigin = {O[0], O[1], O[2], static_cast<float>(A/Length)};
        Out.PlaneX = {X[0], X[1], X[2], static_cast<float>(B/Length)};
        Out.PlaneY = {Y[0], Y[1], Y[2], static_cast<float>(C/Length)};
        return true;
    }
};
} // namespace Maho::Sprite
