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
inline constexpr std::uint32_t LightingRows = 25;
MAHO_BEGIN_SHADER_PARAMETERS(FProbeInputs)
    MAHO_SAMPLED_TEXTURE_2D(DiffuseProbes, LinearClamp)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FPanorama)
    MAHO_SAMPLED_TEXTURE_2D(SkyPanorama, LinearClamp)
MAHO_END_SHADER_PARAMETERS()

struct FResources
{
    FRDGTextureHandle Panorama{}, Probes{};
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
                                               MaterialLighting::FModels Models, bool Panorama = false, bool Probes = false, bool FilterSun = false);

MAHO_BEGIN_SHADER_PARAMETERS(FSunInputs)
    MAHO_SAMPLED_TEXTURE_2D(SunVisibility, NearestClamp)
MAHO_END_SHADER_PARAMETERS()

[[nodiscard]] std::string BuildSunSource(const char* ShadowSource);

// Optional data disappears from the shader metadata as well as the source.
// An unlit background or a sun-only graph needs no substitute textures.
template<unsigned HasLocal, bool HasCards, bool HasSky, class TSampling, class TShading, bool Panorama = false, bool Probes = false, bool FilterSun = false>
struct TResolve
{
    using FLights = std::conditional_t<(HasLocal != 0), FLocalInputs, FUnused>;
    using FGi = std::conditional_t<HasCards, FCardInputs, FUnused>;
    using FSky = std::conditional_t<HasSky, FSkyInputs, FUnused>;
    using FSun = std::conditional_t<FilterSun, FSunInputs, FUnused>;
    using FVolume = std::conditional_t<Probes, FProbeInputs, FUnused>;
    using FBackground = std::conditional_t<Panorama, FPanorama, FUnused>;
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
        MAHO_INCLUDE_SHADER_PARAMETERS(FBackground, Environment)
        MAHO_INCLUDE_SHADER_PARAMETERS(FVolume, Volume)
        MAHO_INCLUDE_SHADER_PARAMETERS(FSun, Sun)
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
            static const auto Text = BuildFragmentSource(HasLocal, HasCards, HasSky, Source, TShading::Models, Panorama, Probes, FilterSun);
            return Text;
        }
    };
    static constexpr FFragmentSource FragmentSource{};
};

// Trace the policy exactly once per receiver. Neither the visibility pass
// nor its filter has to know the policy's shadow atlas layout.
template<class TPolicy>
struct TSunTrace
{
    using FShadows = typename TPolicy::FParameters;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(LightingData, LightingRows)
        MAHO_SAMPLED_TEXTURE_2D(NormalRoughness, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(ReverseDepth, NearestClamp)
        MAHO_INCLUDE_SHADER_PARAMETERS(FShadows, Shadows)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto VertexSource = TResolve<0,false,false,TPolicy,FStandardShading>::VertexSource;
    struct FFragmentSource
    {
        operator std::string_view() const
        {
            const char* Source = TPolicy::Source();
            if (!Source || !*Source) return {};
            static const auto Text = BuildSunSource(Source);
            return Text;
        }
    };
    static constexpr FFragmentSource FragmentSource{};
};

template<class TPolicy>
struct TSunPass
{
    using FTrace = TSunTrace<TPolicy>;
    TCompiledShader<FTrace> Shader;
    TGraphicsPipeline<FTrace> Pipeline;

    bool Record(const FRenderFrameContext& Ctx, const FResources& Bind, const TPolicy& Sampling, FSunInputs& Out)
    {
        if (!Pipeline.IsValid())
        {
            FRHIGraphicsPipelineState Raster{};
            Raster.bDepthTest = Raster.bDepthWrite = false;
            Raster.CullMode = ERHICullMode::None;
            Raster.DebugName = "GPUDriven.SunVisibility";
            Pipeline = Ctx.Pipelines.PrepareGraphicsPipeline(Shader, Raster);
            if (!Pipeline.IsValid()) return false;
            Shader = {};
        }
        using U = ERHITextureUsage;
        Out.SunVisibility = Ctx.Builder.CreateTransientTexture({Ctx.TargetExtent.Width, Ctx.TargetExtent.Height,
            1, ERHIFormat::R16G16B16A16_SFloat, U::ColorAttachment | U::Sampled, "Deferred.SunVisibility"});
        if (!Out.SunVisibility.IsValid()) return false;
        typename FTrace::FParameters P{};
        P.LightingData = Bind.View;
        P.NormalRoughness = Bind.Surface.Textures.NormalRoughness;
        P.ReverseDepth = Bind.Surface.Textures.ReverseDepth;
        P.Shadows = Sampling.GetParameters();
        P.RenderTargets[0] = {Out.SunVisibility, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        return Ctx.Builder.AddPass("GPUDriven.SunVisibility", Pipeline, P, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); });
    }
};

// Keep only shader layouts selected by this pipeline. Bits of the low
// category distinguish no local lights, a clustered grid and reservoirs.
// The two resource layouts never share a dynamic per-pixel branch.
template<class TPolicy, class Indices, class TShading, bool FilterSun = false>
class TResolveSet;

template<class TPolicy, class TShading, bool FilterSun, std::size_t... I>
class TResolveSet<TPolicy, std::index_sequence<I...>, TShading, FilterSun>
{
    std::conditional_t<FilterSun, TSunPass<TPolicy>, FUnused> Sun;
    template<std::size_t Index>
    using TFinal = TResolve<Index % 3, (Index%9>=3), (Index%9>=6), TPolicy, TShading, (Index%18>=9), (Index>=18), FilterSun>;
    std::tuple<TCompiledShader<TFinal<I>>...> Shaders;
    std::tuple<TGraphicsPipeline<TFinal<I>>...> Pipelines;

    template<std::size_t Index>
    bool Shade(const FRenderFrameContext& Ctx, const FResources& Bind, const TPolicy& Sampling, FRDGTextureHandle Target)
    {
        typename TFinal<Index>::FParameters P{};
        P.LightingData = Bind.View;
        if constexpr (FilterSun)
            if (!Sun.Record(Ctx, Bind, Sampling, P.Sun)) return false;
        P.SurfaceInputs = Bind.Surface.Textures;
        P.Attributes = Bind.Surface.ModelInputs<TFinal<Index>::AttributeCount>();
        if constexpr (Index % 3) P.Lights = Bind.LocalInputs;
        if constexpr (Index % 9 >= 3) P.Gi = Bind.CardInputs;
        if constexpr (Index % 9 >= 6) P.SkyInputs = Bind.SkyInputs;
        if constexpr (Index % 18 >= 9) P.Environment = {Bind.Panorama};
        if constexpr (Index >= 18) P.Volume = {Bind.Probes};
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
        if constexpr (FilterSun)
        {
            Sun.Shader = Ctx.ShaderCompiler->Compile<TSunTrace<TPolicy>>(Error);
            if (!Sun.Shader) return false;
        }
        return ((std::get<TCompiledShader<TFinal<I>>>(Shaders) = Ctx.ShaderCompiler->Compile<TFinal<I>>(Error),
                 static_cast<bool>(std::get<TCompiledShader<TFinal<I>>>(Shaders))) && ...);
    }

    bool Record(const FRenderFrameContext& Ctx, const FResources& Bind, const TPolicy& Sampling, FRDGTextureHandle Target)
    {
        return ((Bind.Mode == I && Shade<I>(Ctx, Bind, Sampling, Target)) || ...);
    }
};

template<class Indices, class TShading, bool FilterSun, class... P>
auto ResolveSets(std::tuple<P...>*) -> std::tuple<TResolveSet<P, Indices, TShading, FilterSun>...>;
} // namespace Maho::GPUDriven::LightingShaders
