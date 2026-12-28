// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GIRenderFeature/IndirectParameters.h>
#include <LightCullingRenderFeature/LightParameters.h>
#include <tuple>
#include <type_traits>
#include <utility>

namespace Maho::GPUDriven::LightingShaders
{
inline constexpr std::uint32_t LightingRows = 23;
struct FResources
{
    FRDGBufferHandle View{};
    FSurfaceInputs Surface{};
    FLocalInputs LocalInputs{};
    FCardInputs CardInputs{};
    FSkyInputs SkyInputs{};
    std::size_t Mode = 0;
};

[[nodiscard]] bool PrepareLighting(const FRenderFrameContext&, const FView&, const FRenderViewResources&,
    const FSurfaceLayout&, const FLightList&, const FSurfaceInputs* ReservoirSurface, const FIndirect&, FResources&);

[[nodiscard]] std::string BuildFragmentSource(unsigned Local, bool Cards, bool Sky, const char* ShadowSource,
                                               MaterialLighting::FModels Models);

// Optional data disappears from the shader metadata as well as the source.
// An unlit background or a sun-only graph needs no substitute textures.
template<unsigned HasLocal, bool HasCards, bool HasSky, class TSampling, class TShading>
struct TResolve
{
    using FLights = std::conditional_t<(HasLocal != 0), FLocalInputs, FUnused>;
    using FGi = std::conditional_t<HasCards, FCardInputs, FUnused>;
    using FSky = std::conditional_t<HasSky, FSkyInputs, FUnused>;
    using FShadows = typename TSampling::FParameters;
    static constexpr auto AttributeCount = MaterialLighting::PayloadCount(TShading::Models);
    using FModelInputs = TModelInputs<AttributeCount>;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(LightingData, LightingRows)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSurfaceTextures, SurfaceInputs)
        MAHO_INCLUDE_SHADER_PARAMETERS(FModelInputs, Attributes)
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
            static const auto Text = BuildFragmentSource(HasLocal, HasCards, HasSky, Source, TShading::Models);
            return Text;
        }
    };
    static constexpr FFragmentSource FragmentSource{};
};

// Keep only shader layouts selected by this pipeline. Bits of the low
// category distinguish no local lights, a clustered grid and reservoirs.
// The two resource layouts never share a dynamic per-pixel branch.
template<class TPolicy, class Indices, class TShading>
class TResolveSet;

template<class TPolicy, class TShading, std::size_t... I>
class TResolveSet<TPolicy, std::index_sequence<I...>, TShading>
{
    template<std::size_t Index>
    using TFinal = TResolve<Index % 3, (Index>=3), (Index>=6), TPolicy, TShading>;
    std::tuple<TCompiledShader<TFinal<I>>...> Shaders;
    std::tuple<TGraphicsPipeline<TFinal<I>>...> Pipelines;

    template<std::size_t Index>
    bool Shade(const FRenderFrameContext& Ctx, const FResources& Bind, const TPolicy& Sampling, FRDGTextureHandle Target)
    {
        typename TFinal<Index>::FParameters P{};
        P.LightingData = Bind.View;
        P.SurfaceInputs = Bind.Surface.Textures;
        P.Attributes = Bind.Surface.ModelInputs<TFinal<Index>::AttributeCount>();
        if constexpr (Index % 3) P.Lights = Bind.LocalInputs;
        if constexpr (Index >= 3) P.Gi = Bind.CardInputs;
        if constexpr (Index >= 6) P.SkyInputs = Bind.SkyInputs;
        P.Shadows = Sampling.GetParameters();
        P.RenderTargets[0] = {Target, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        auto& Pso = std::get<TGraphicsPipeline<TFinal<Index>>>(Pipelines);
        if (!Pso.IsValid())
        {
            FRHIGraphicsPipelineState Raster{};
            Raster.bDepthTest = Raster.bDepthWrite = false;
            Raster.CullMode = ERHICullMode::None;
            Raster.DebugName = "GPUDriven.Lighting";
            Pso = Ctx.Pipelines.PrepareGraphicsPipeline(std::get<TCompiledShader<TFinal<Index>>>(Shaders), Raster);
            if (!Pso.IsValid()) return false;
            // PrepareGraphicsPipeline owns a copy of the compiled stages.
            std::get<TCompiledShader<TFinal<Index>>>(Shaders) = {};
        }
        return Ctx.Builder.AddPass("GPUDriven.Lighting", Pso, P, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); });
    }
public:
    bool Initialize(const FRenderContext& Ctx, std::string& Error)
    {
        return ((std::get<TCompiledShader<TFinal<I>>>(Shaders) = Ctx.ShaderCompiler->Compile<TFinal<I>>(Error),
                 static_cast<bool>(std::get<TCompiledShader<TFinal<I>>>(Shaders))) && ...);
    }

    bool Record(const FRenderFrameContext& Ctx, const FResources& Bind, const TPolicy& Sampling, FRDGTextureHandle Target)
    {
        return ((Bind.Mode == I && Shade<I>(Ctx, Bind, Sampling, Target)) || ...);
    }
};

template<class Indices, class TShading, class... P>
auto ResolveSets(std::tuple<P...>*) -> std::tuple<TResolveSet<P, Indices, TShading>...>;
} // namespace Maho::GPUDriven::LightingShaders
