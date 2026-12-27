// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <LightCullingRenderFeature/LightParameters.h>
#include <tuple>
#include <type_traits>
#include <utility>

namespace Maho::GPUDriven::LightingShaders
{
[[nodiscard]] std::string BuildFragmentSource(unsigned Local, bool Cards, bool Sky, const char* ShadowSource);

// Optional data disappears from the shader metadata as well as the source.
// An unlit background or a sun-only graph needs no substitute textures.
template<unsigned HasLocal, bool HasCards, bool HasSky, class TSampling>
struct TResolve
{
    using FLights = std::conditional_t<(HasLocal != 0), FLocalInputs, FUnused>;
    using FGi = std::conditional_t<HasCards, FCardInputs, FUnused>;
    using FSky = std::conditional_t<HasSky, FSkyInputs, FUnused>;
    using FShadows = typename TSampling::FParameters;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSurfaceParameters, SurfaceInputs)
        MAHO_INCLUDE_SHADER_PARAMETERS(FLights, Lights)
        MAHO_INCLUDE_SHADER_PARAMETERS(FGi, Gi)
        MAHO_INCLUDE_SHADER_PARAMETERS(FShadows, Shadows)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSky, SkyInputs)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto VertexSource = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    vec2 p=vec2((gl_VertexIndex<<1)&2,gl_VertexIndex&2);
    gl_Position=vec4(p*2.0-1.0,0.0,1.0);
}
)glsl";
    // Project code may allocate or throw. Run it under OnAttach's rollback
    // boundary, never in a non-local static initializer before the host.
    struct FFragmentSource
    {
        operator std::string_view() const
        {
            const char* Source = TSampling::Source();
            if (!Source || !*Source) return {};
            static const auto Text = BuildFragmentSource(HasLocal, HasCards, HasSky, Source);
            return Text;
        }
    };
    static constexpr FFragmentSource FragmentSource{};
};

// Keep only shader layouts selected by this pipeline. Bits of the low
// category distinguish no local lights, a clustered grid and reservoirs.
// The two resource layouts never share a dynamic per-pixel branch.
template<class TPolicy, std::size_t I>
using TFinal = TResolve<I % 3, (I>=3), (I>=6), TPolicy>;

template<class TPolicy, class Indices>
class TResolveSet;

template<class TPolicy, std::size_t... I>
class TResolveSet<TPolicy, std::index_sequence<I...>>
{
    std::tuple<TCompiledShader<TFinal<TPolicy, I>>...> Shaders;
    std::tuple<TGraphicsPipeline<TFinal<TPolicy, I>>...> Pipelines;

    template<std::size_t Index>
    bool Shade(const FRenderFrameContext& Ctx, const FResources& Bind, const TPolicy& Sampling, FRDGTextureHandle Target)
    {
        typename TFinal<TPolicy, Index>::FParameters P{};
        P.SurfaceInputs = Bind.Surface;
        if constexpr (Index % 3) P.Lights = Bind.LocalInputs;
        if constexpr (Index >= 3) P.Gi = Bind.CardInputs;
        if constexpr (Index >= 6) P.SkyInputs = Bind.SkyInputs;
        P.Shadows = Sampling.GetParameters();
        P.RenderTargets[0] = {Target, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        auto& Pso = std::get<TGraphicsPipeline<TFinal<TPolicy, Index>>>(Pipelines);
        if (!Pso.IsValid())
        {
            FRHIGraphicsPipelineState Raster{};
            Raster.bDepthTest = Raster.bDepthWrite = false;
            Raster.CullMode = ERHICullMode::None;
            Raster.DebugName = "GPUDriven.Lighting";
            Pso = Ctx.Pipelines.PrepareGraphicsPipeline(std::get<TCompiledShader<TFinal<TPolicy, Index>>>(Shaders), Raster);
            if (!Pso.IsValid()) return false;
            // PrepareGraphicsPipeline owns a copy of the compiled stages.
            std::get<TCompiledShader<TFinal<TPolicy, Index>>>(Shaders) = {};
        }
        return Ctx.Builder.AddPass("GPUDriven.Lighting", Pso, P, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); });
    }
public:
    bool Initialize(const FRenderContext& Ctx, std::string& Error)
    {
        return ((std::get<TCompiledShader<TFinal<TPolicy, I>>>(Shaders) = Ctx.ShaderCompiler->Compile<TFinal<TPolicy, I>>(Error),
                 static_cast<bool>(std::get<TCompiledShader<TFinal<TPolicy, I>>>(Shaders))) && ...);
    }

    bool Record(const FRenderFrameContext& Ctx, const FResources& Bind, const TPolicy& Sampling, FRDGTextureHandle Target)
    {
        return ((Bind.Mode == I && Shade<I>(Ctx, Bind, Sampling, Target)) || ...);
    }
};

template<class Indices, class... P>
auto ResolveSets(std::tuple<P...>*) -> std::tuple<TResolveSet<P, Indices>...>;
} // namespace Maho::GPUDriven::LightingShaders
