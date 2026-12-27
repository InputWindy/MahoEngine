// Adapted from Maho2 SurfaceCache (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <SurfaceCache/ScreenSpace.h>
#include "ScreenShaders.h"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <type_traits>

namespace Maho::SurfaceCache
{
namespace
{
using H=FRDGTextureHandle;
using E=FRHIExtent2D;
using U=ERHITextureUsage;
using F=ERHIFormat;
using Params=std::array<FShaderFloat4,27>;
constexpr FShaderGroupSize Group{8,8,1};

MAHO_BEGIN_SHADER_PARAMETERS(FNone)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FPreviousProbes)
    MAHO_SAMPLED_TEXTURE_2D(uProbeHistoryGeometry, NearestClamp)
    MAHO_READ_TEXTURE_2D(uProbeHistoryRadiance, R16G16B16A16_SFloat)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FProbeFallback)
    MAHO_SAMPLED_TEXTURE_2D(uProbeRadiance, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FPreviousReflection)
    MAHO_READ_TEXTURE_2D(uReflectionHistory, R16G16B16A16_SFloat)
MAHO_END_SHADER_PARAMETERS()

struct FTrace
{
    static constexpr auto GroupSize=Group;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(ScreenParams, 27)
        MAHO_SAMPLED_TEXTURE_2D(uSceneDepth, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(uSceneColor, NearestClamp)
        MAHO_WRITE_TEXTURE_2D(uProbeTrace, R16G16B16A16_SFloat)
        MAHO_WRITE_TEXTURE_2D(uProbeGeometry, R16G16B16A16_SFloat)
    MAHO_END_SHADER_PARAMETERS()
    static inline const auto Source=std::string(Screen::Header)+Screen::Trace;
};
template<bool History>
struct TFilter
{
    static constexpr auto GroupSize=Group;
    using FHistory=std::conditional_t<History,FPreviousProbes,FNone>;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(ScreenParams, 27)
        MAHO_READ_TEXTURE_2D(uProbeTrace, R16G16B16A16_SFloat)
        MAHO_READ_TEXTURE_2D(uProbeGeometry, R16G16B16A16_SFloat)
        MAHO_INCLUDE_SHADER_PARAMETERS(FHistory, Previous)
        MAHO_WRITE_TEXTURE_2D(uProbeRadiance, R16G16B16A16_SFloat)
    MAHO_END_SHADER_PARAMETERS()
    static inline const auto Source=std::string(Screen::Header)+(History ? "#define HAS_HISTORY\n" : "")+Screen::Filter;
};
template<bool Probes>
struct TReflect
{
    static constexpr auto GroupSize=Group;
    using FLighting=std::conditional_t<Probes,FProbeFallback,FNone>;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(ScreenParams, 27)
        MAHO_SAMPLED_TEXTURE_2D(uSceneDepth, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(uNormalRoughness, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(uSceneColor, NearestClamp)
        MAHO_INCLUDE_SHADER_PARAMETERS(FLighting, ProbesIn)
        MAHO_WRITE_BUFFER(uTileData)
        MAHO_WRITE_TEXTURE_2D(uReflectionColor, R16G16B16A16_SFloat)
        MAHO_WRITE_TEXTURE_2D(uReflectionHit, R16G16B16A16_SFloat)
    MAHO_END_SHADER_PARAMETERS()
    static inline const auto Source=std::string(Screen::Header)+(Probes ? "#define USE_PROBES\n" : "")+Screen::Reflect;
};
template<bool History>
struct TTemporal
{
    static constexpr auto GroupSize=Group;
    using FHistory=std::conditional_t<History,FPreviousReflection,FNone>;
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_UNIFORM_BUFFER(ScreenParams, 27)
        MAHO_SAMPLED_TEXTURE_2D(uSceneDepth, NearestClamp)
        MAHO_SAMPLED_TEXTURE_2D(uNormalRoughness, NearestClamp)
        MAHO_READ_TEXTURE_2D(uReflectionColor, R16G16B16A16_SFloat)
        MAHO_READ_TEXTURE_2D(uReflectionHit, R16G16B16A16_SFloat)
        MAHO_INCLUDE_SHADER_PARAMETERS(FHistory, Previous)
        MAHO_WRITE_TEXTURE_2D(uReflectionFinal, R16G16B16A16_SFloat)
    MAHO_END_SHADER_PARAMETERS()
    static inline const auto Source=std::string(Screen::Header)+(History ? "#define HAS_HISTORY\n" : "")+Screen::Temporal;
};

bool Matches(FRDGGraphView& G,H Image,E Extent,F Format=F::R16G16B16A16_SFloat)
{
    const auto D=G.GetTextureDesc(Image);
    return D && D->Dimension==ERHITextureDimension::Texture2D && D->SampleCount==ERHISampleCount::Count1
        && D->Width==Extent.Width && D->Height==Extent.Height && D->Format==Format;
}
H Allocate(FRDGGraphView& G,H Target,E Extent,std::string_view Name)
{
    if (Target.IsValid()) return Matches(G,Target,Extent) ? Target : H{};
    return G.CreateTransientTexture({Extent.Width,Extent.Height,1,F::R16G16B16A16_SFloat,
        U::Sampled|U::Storage|U::TransferSrc,Name});
}
bool ViewParams(const FRenderFrameContext& C,const FScreenView& V,Params& P,E& Size,bool History)
{
    const auto Dot=[](const FShaderFloat3& A,const FShaderFloat3& B)
    {
        return A[0]*B[0]+A[1]*B[1]+A[2]*B[2];
    };
    const auto Unit=[&](const auto& A) { return std::abs(Dot(A,A)-1.f)<.001f; };
    const auto Finite=[](const auto& A) { return std::ranges::all_of(A,[](float X){return std::isfinite(X);}); };
    if (!C.Caps || !Unit(V.Forward) || !Unit(V.Right) || !Unit(V.Up) || !Unit(V.ToSun)
        || !Finite(V.Eye) || !Finite(V.SunColor) || std::abs(Dot(V.Right,V.Up))>.001f
        || std::abs(Dot(V.Forward,V.Right))>.001f || std::abs(Dot(V.Forward,V.Up))>.001f
        || !(V.Near>=.0001f && V.Far>V.Near && V.Far<=65504.f)
        || !(V.TanHalfFovY>0 && V.TanHalfFovY<=100)
        || !(V.Steps>0 && V.Steps<=256 && V.MaxTrace>0 && V.MaxTrace<=65504)
        || !(V.StrideScale>=1.01f && V.StrideScale<=4 && V.Thickness>=.01f && V.Thickness<=100)
        || (History && (!Finite(V.PreviousViewProjection) || V.PreviousViewProjection==FShaderMatrix4{})))
        return false;
    auto& G=C.Builder;
    Size=G.GetTextureExtent(V.Depth);
    if (!Size.Width || !Size.Height || !(Matches(G,V.Depth,Size,F::R32_SFloat) || Matches(G,V.Depth,Size,F::D32_SFloat))
        || !(Matches(G,V.Color,Size) || Matches(G,V.Color,Size,F::R8G8B8A8_UNorm)
        || Matches(G,V.Color,Size,F::B8G8R8A8_UNorm) || Matches(G,V.Color,Size,F::B8G8R8A8_SRGB)
        || Matches(G,V.Color,Size,F::R8G8B8A8_SRGB))) return false;
    const auto Row=[](const FShaderFloat3& A,float W=0) { return FShaderFloat4{A[0],A[1],A[2],W}; };
    P[0]={float(Size.Width),float(Size.Height),0,0};
    P[1]={V.TanHalfFovY,float(Size.Width)/float(Size.Height),V.Near,V.Far};
    P[2]=Row(V.Eye,V.MaxTrace);
    P[3]=Row(V.Forward,64);
    P[4]=Row(V.Right,float(V.Steps));
    P[5]=Row(V.Up,V.StrideScale);
    P[6]=Row(V.ToSun,V.Thickness);
    P[7]=Row(V.SunColor);
    P[11]={1,History?1.f:0.f,1,0};
    for (unsigned I=0;I<9;++I)
    {
        if (!Finite(V.SkySH[I])) return false;
        P[14+I]=Row(V.SkySH[I]);
    }
    for (unsigned I=0;I<4;++I)
        std::copy_n(V.PreviousViewProjection.begin()+4*I,4,P[23+I].begin());
    return true;
}
FRDGBufferHandle Uniform(FRDGGraphView& G,const Params& P)
{
    return G.CreateTransientBuffer({sizeof(P),ERHIBufferUsage::Uniform,ERHIMemoryUsage::CpuToGpu,
        "SurfaceCache.ScreenParams"},std::as_bytes(std::span(P)));
}
E Grid(E Extent,unsigned Step) { return {(Extent.Width-1)/Step+1,(Extent.Height-1)/Step+1}; }

class FScreen final : public IScreenSpace
{
    std::tuple<TCompiledShader<FTrace>,TCompiledShader<TFilter<false>>,TCompiledShader<TFilter<true>>,
        TCompiledShader<TReflect<false>>,TCompiledShader<TReflect<true>>,
        TCompiledShader<TTemporal<false>>,TCompiledShader<TTemporal<true>>> Programs;
    bool Ready=false;
    template<class S>
    bool Pass(const FRenderFrameContext& C,std::string_view Name,typename S::FParameters P,E Extent) const
    {
        const auto PSO=C.Pipelines.GetOrCreateComputePipeline(std::get<TCompiledShader<S>>(Programs));
        const auto Flags=C.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
        return C.Builder.AddPass(Name,PSO,P,Dispatch2D(Extent),Flags);
    }
public:
    bool Initialize(const FRenderContext& C,std::string& Error) override
    {
        if (Ready || !C.ShaderCompiler) return false;
        auto Compile=[&]<class S>(TCompiledShader<S>& Shader)
        {
            Shader=C.ShaderCompiler->Compile<S>(Error);
            return static_cast<bool>(Shader);
        };
        Ready=std::apply([&](auto&... S){return (Compile(S) && ...);},Programs);
        return Ready;
    }

    bool RecordGather(const FRenderFrameContext& C,const FScreenView& V,const FProbeGather& O,
                      FScreenProbes& Out) const override
    {
        const bool History=O.History.Geometry.IsValid();
        Params P{};
        E Size;
        if (!Ready || History!=O.History.Radiance.IsValid() || !ViewParams(C,V,P,Size,History)
            || !O.Downsample || O.Downsample>128 || O.Radius>4 || !(O.DepthThreshold>0 && O.DepthThreshold<=1)
            || !(O.NormalThresholdDegrees>0 && O.NormalThresholdDegrees<=180)) return false;
        auto& G=C.Builder;
        const auto Cells=Grid(Size,O.Downsample);
        const E Atlas{Cells.Width*8,Cells.Height*8};
        if (Atlas.Width>C.Caps->Raw.MaxTextureDimension2D || Atlas.Height>C.Caps->Raw.MaxTextureDimension2D
            || (History && (!Matches(G,O.History.Geometry,Cells) || !Matches(G,O.History.Radiance,Atlas)
            || O.Target.Geometry==O.History.Geometry || O.Target.Radiance==O.History.Radiance))) return false;
        P[0][2]=float(Cells.Width);
        P[0][3]=float(Cells.Height);
        P[8]={8,0,float(O.Downsample),0};
        P[9]={float(O.Radius),1000,O.NormalThresholdDegrees,O.DepthThreshold};
        P[10]={45,.02f,10,0};
        const auto Data=Uniform(G,P);
        const auto Trace=Allocate(G,{},Atlas,"SurfaceCache.ProbeTrace");
        const auto Geo=Allocate(G,O.Target.Geometry,Cells,"SurfaceCache.ProbeGeometry");
        const auto Lit=Allocate(G,O.Target.Radiance,Atlas,"SurfaceCache.ProbeRadiance");
        if (!Pass<FTrace>(C,"SurfaceCache.TraceProbes",{Data,V.Depth,V.Color,Trace,Geo},Atlas)) return false;
        if (History)
        {
            if (!Pass<TFilter<true>>(C,"SurfaceCache.FilterProbes",
                    {Data,Trace,Geo,{O.History.Geometry,O.History.Radiance},Lit},Atlas)) return false;
        }
        else if (!Pass<TFilter<false>>(C,"SurfaceCache.FilterProbes",{Data,Trace,Geo,{},Lit},Atlas)) return false;
        Out={{Lit,Geo},Trace,O.Downsample};
        return true;
    }

    bool RecordReflections(const FRenderFrameContext& C,const FScreenView& V,const FHybridReflections& O,
                           FReflectionOutput& Out) const override
    {
        auto& G=C.Builder;
        E Size;
        Params P{};
        const bool History=O.History.IsValid();
        if (!Ready || !ViewParams(C,V,P,Size,History) || !Matches(G,V.NormalRoughness,Size)
            || (History && (!Matches(G,O.History,Size) || O.History==O.Target))
            || !(O.SmoothThreshold>=0 && O.RoughThreshold>=O.SmoothThreshold && O.RoughThreshold<=1)
            || !(O.TraceRoughness>=0 && O.TraceRoughness<=1 && O.Fade>0 && O.Fade<=1)
            || !(O.GgxBias>=0 && O.GgxBias<=1) || O.SpatialSamples>64) return false;
        if (O.Probes)
        {
            const auto Step=O.Probes->Downsample;
            if (!Step || Step>128) return false;
            const auto Cells=Grid(Size,Step);
            if (!Matches(G,O.Probes->Images.Radiance,{Cells.Width*8,Cells.Height*8})) return false;
            P[13]={float(Cells.Width),float(Cells.Height),float(Step),8};
        }
        P[3][3]=float(V.Steps);
        P[4][3]=V.Thickness;
        P[6][3]=O.GgxBias;
        P[7][3]=O.TraceRoughness;
        P[8]={O.Fade,0,4,0};
        P[9]={8,float(O.SpatialSamples),1000,.001f};
        P[11][0]=O.SpatialSamples?1.f:0.f;
        P[12]={O.SmoothThreshold,O.RoughThreshold,0,0};
        const auto Data=Uniform(G,P);
        const auto Cells=Grid(Size,8);
        const std::uint64_t Bytes=std::uint64_t(Cells.Width)*Cells.Height*4;
        if (Bytes>C.Caps->Raw.MaxStorageBufferRange) return false;
        const auto Tiles=G.CreateTransientBuffer({Bytes,ERHIBufferUsage::Storage|ERHIBufferUsage::TransferSrc,
            ERHIMemoryUsage::GpuOnly,"SurfaceCache.ReflectionTiles"});
        const auto Raw=Allocate(G,{},Size,"SurfaceCache.ReflectionRaw");
        const auto Hits=Allocate(G,{},Size,"SurfaceCache.ReflectionHits");
        const auto Lit=Allocate(G,O.Target,Size,"SurfaceCache.Reflections");
        if (O.Probes)
        {
            if (!Pass<TReflect<true>>(C,"SurfaceCache.TraceReflections",
                {Data,V.Depth,V.NormalRoughness,V.Color,{O.Probes->Images.Radiance},Tiles,Raw,Hits},Size)) return false;
        }
        else if (!Pass<TReflect<false>>(C,"SurfaceCache.TraceReflections",
                {Data,V.Depth,V.NormalRoughness,V.Color,{},Tiles,Raw,Hits},Size)) return false;
        if (History)
        {
            if (!Pass<TTemporal<true>>(C,"SurfaceCache.FilterReflections",
                {Data,V.Depth,V.NormalRoughness,Raw,Hits,{O.History},Lit},Size)) return false;
        }
        else if (!Pass<TTemporal<false>>(C,"SurfaceCache.FilterReflections",
                {Data,V.Depth,V.NormalRoughness,Raw,Hits,{},Lit},Size)) return false;
        Out={Lit,Hits,Tiles};
        return true;
    }
};
} // namespace
std::unique_ptr<IScreenSpace> CreateScreenSpace() { return std::make_unique<FScreen>(); }
} // namespace Maho::SurfaceCache
