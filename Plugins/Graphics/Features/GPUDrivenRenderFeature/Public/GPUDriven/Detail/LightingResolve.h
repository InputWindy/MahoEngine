// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <RDG/IRDG.h>
#include <GPUDriven/GPUDrivenRenderFeature.h>
#include <ShaderCompiler/IShaderCompiler.h>
#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>
#include <ShadowRenderFeature/ShadowRenderFeature.h>

#include <functional>
#include <memory>
#include <string_view>
#include <tuple>
#include <utility>
#include <string>
#include <type_traits>

namespace Maho::GPUDriven::LightingShaders
{
inline constexpr std::uint32_t LightingRows = 26;
[[nodiscard]] std::string BuildFragmentSource(bool Local, bool Cards, bool Sky, const char* ShadowSource);

MAHO_BEGIN_SHADER_PARAMETERS(FSurfaceParameters)
    MAHO_UNIFORM_BUFFER(LightingData, LightingRows)
    MAHO_SAMPLED_TEXTURE_2D(BaseMetal, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(NormalRoughness, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(ReverseDepth, NearestClamp)
    MAHO_SAMPLED_UINT_TEXTURE_2D(SurfaceData, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FUnused)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FLocalInputs)
    MAHO_READ_BUFFER(LightTable)
    MAHO_READ_BUFFER(LightLists)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FCardInputs)
    MAHO_READ_BUFFER(CardTable)
    MAHO_READ_BUFFER(CardSets)
    MAHO_SAMPLED_TEXTURE_2D(CardRadiance, LinearClamp)
    MAHO_SAMPLED_TEXTURE_2D(CardDepth, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FSkyInputs)
    MAHO_SAMPLED_TEXTURE_CUBE(SkyCube, LinearClamp)
MAHO_END_SHADER_PARAMETERS()
// Optional data disappears from the shader metadata as well as the source.
// An unlit background or a sun-only graph needs no substitute textures.
template<bool HasLocal, bool HasCards, bool HasSky, class TSampling>
struct TResolve
{
    using FLights = std::conditional_t<HasLocal, FLocalInputs, FUnused>;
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

struct FResources
{
    FSurfaceParameters Surface{};
    FLocalInputs LocalInputs{};
    FCardInputs CardInputs{};
    FSkyInputs SkyInputs{};
    std::size_t Mode = 0;
};

// Geometry, light lists and GI are independent of the sampling policy.
class FLightingPasses final
{
public:
    using FMatch = std::function<bool(const FLocalLight&)>;
    [[nodiscard]] bool Initialize(const FRenderContext&, std::string& Error);
    [[nodiscard]] bool Prepare(const FRenderFrameContext&, const FView&, const FRenderViewResources&,
        FRDGTextureHandle, FLightingOutput&, const FMatch&, FResources&) const;
private:
    struct FPrograms;
    std::shared_ptr<const FPrograms> Programs;
};

// Two local-light modes x three GI modes, per distinct sampling layout.
// A producer's quality settings never enter the shader permutation key.
inline constexpr std::size_t LightVariants = 6;
template<class TPolicy, std::size_t I>
using TFinal = TResolve<(I&1)!=0, (I>=2), (I>=4), TPolicy>;

template<class TPolicy, class Indices = std::make_index_sequence<LightVariants>>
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
        if constexpr (Index & 1) P.Lights = Bind.LocalInputs;
        if constexpr (Index >= 2) P.Gi = Bind.CardInputs;
        if constexpr (Index >= 4) P.SkyInputs = Bind.SkyInputs;
        P.Shadows = Sampling.GetParameters();
        P.RenderTargets[0] = {Target, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        auto& Pso = std::get<Index>(Pipelines);
        if (!Pso.IsValid())
        {
            FRHIGraphicsPipelineState Raster{};
            Raster.bDepthTest = Raster.bDepthWrite = false;
            Raster.CullMode = ERHICullMode::None;
            Raster.DebugName = "GPUDriven.Lighting";
            Pso = Ctx.Pipelines.PrepareGraphicsPipeline(std::get<Index>(Shaders), Raster);
            if (!Pso.IsValid()) return false;
            // PrepareGraphicsPipeline owns a copy of the compiled stages.
            std::get<Index>(Shaders) = {};
        }
        return Ctx.Builder.AddPass("GPUDriven.Lighting", Pso, P, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); });
    }
public:
    bool Initialize(const FRenderContext& Ctx, std::string& Error)
    {
        return ((std::get<I>(Shaders) = Ctx.ShaderCompiler->Compile<TFinal<TPolicy, I>>(Error),
                 static_cast<bool>(std::get<I>(Shaders))) && ...);
    }

    bool Record(const FRenderFrameContext& Ctx, const FResources& Bind, const TPolicy& Sampling, FRDGTextureHandle Target)
    {
        return ((Bind.Mode == I && Shade<I>(Ctx, Bind, Sampling, Target)) || ...);
    }
};

template<class... P>
auto ResolveSets(std::tuple<P...>*) -> std::tuple<TResolveSet<P>...>;
} // namespace Maho::GPUDriven::LightingShaders
