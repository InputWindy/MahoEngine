// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "Lighting.h"
#include "LightingShaders.h"
#include <GPUDriven/GPUDrivenRenderFeature.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <tuple>
#include <utility>
#include <vector>

namespace Maho::GPUDriven
{
namespace
{
using namespace LightingShaders;
using FWords = std::array<std::uint32_t, 4>;
using FBuffer = FRDGBufferHandle;
using FTexture = FRDGTextureHandle;
using EBuffer = ERHIBufferUsage;

constexpr std::uint32_t GridWords = 16 * 9 * 24 * (32 + 2);
constexpr std::uint32_t MaxGridLights = 1024;
constexpr std::uint32_t MaxMegaLights = 4096;
constexpr std::uint32_t MaxProjections = 41;

struct FGpuView
{
    FShaderMatrix4 Inverse{}, Projection{};
    FShaderFloat4 CameraNear{}, SunFar{}, SunRgbLog{};
    FWords Samples{}, Search{};
    std::array<FShaderFloat4, 9> Sky{};
    FShaderFloat4 Gi{}, Scale{};
    FShaderFloat4 FogColorDensity{}, FogParams{};
};

struct FGpuLight
{
    FShaderFloat4 Center{}, Radiance{}, Spot{};
    FWords Meta{};
};

struct FGpuShadow
{
    FShaderFloat4 Params{}, Trace{}, Tuning{}, Sun{};
    std::array<FShadowProjection, MaxProjections> Projections{};
};

static_assert(sizeof(FGpuView) == LightingRows * 16 && sizeof(FGpuLight) == 64);
static_assert(sizeof(FGpuShadow) == 455 * 16 && sizeof(FShadowProjection) == 176);
static_assert(sizeof(FSurfaceCard) == 112 && sizeof(FSurfaceCardSet) == 80);

bool Finite(const auto& Values)
{
    return std::ranges::all_of(Values, [](float V) { return std::isfinite(V); });
}
bool Positive(float V) { return V > 0 && std::isfinite(V); }
bool Nonnegative(float V) { return V >= 0 && std::isfinite(V); }
bool Radiance(const FShaderFloat3& Value)
{
    return std::ranges::all_of(Value, Nonnegative);
}
bool Unit(const FShaderFloat3& D)
{
    return std::abs(D[0]*D[0] + D[1]*D[1] + D[2]*D[2] - 1.f) < .001f;
}

FShaderFloat4 Extend(const FShaderFloat3& V, float W)
{
    return {V[0], V[1], V[2], W};
}
FShaderFloat3 Pack(FVec3 V) { return {V.X,V.Y,V.Z}; }

struct FResources
{
    FSurfaceParameters Surface;
    FLocalInputs LocalInputs;
    FShadowInputs ShadowInputs;
    FCascadeInputs CascadeInputs;
    FCardInputs CardInputs;
    FSkyInputs SkyInputs;
};

bool BuildView(const FRenderFrameContext& Ctx, const FView& View, FGpuView& Data, std::vector<FGpuLight>& Lights)
{
    const auto& L = *View.Lighting;
    if (L.Shadows && (L.Cascades || L.Shadows->Projections.size()>MaxProjections)) return false;
    if (!Finite(L.Camera) || !Radiance(L.SunRadiance) || !Positive(L.Near) || !Positive(L.Far)
        || L.Near < .001f || L.Far <= L.Near || !Nonnegative(L.SkyScale) || !(std::abs(L.CosThetaAO) <= 1)
        || !Radiance(L.FogColor) || !Nonnegative(L.FogDensity) || !Nonnegative(L.FogHeightFalloff)
        || !Nonnegative(L.FogStartDistance) || !std::isfinite(L.FogBaseHeight)
        || L.Path > ELightPath::MegaLights) return false;
    FMat4 Projection, Inverse;
    std::ranges::copy(View.ViewProjection, Projection.M);
    if (!Projection.TryInverse(Inverse)) return false;
    std::ranges::copy(Inverse.M, Data.Inverse.begin());
    Data.Projection = View.ViewProjection;
    Data.CameraNear = Extend(L.Camera, L.Near);
    Data.SunFar = {View.Sun[0], View.Sun[1], View.Sun[2], L.Far};
    const auto Scale = 24.f / std::log(L.Far/L.Near);
    if (!Positive(Scale)) return false;
    Data.SunRgbLog = {L.SunRadiance[0]*View.Sun[3], L.SunRadiance[1]*View.Sun[3], L.SunRadiance[2]*View.Sun[3], Scale};
    for (std::size_t I = 0; I < L.SkySH.size(); ++I)
    {
        if (!Finite(L.SkySH[I])) return false;
        Data.Sky[I] = Extend(L.SkySH[I], 0);
    }
    Data.Scale = {0, L.SkyScale, L.CosThetaAO, 0};
    Data.FogColorDensity = Extend(L.FogColor,L.FogDensity);
    Data.FogParams = {L.FogHeightFalloff,L.FogStartDistance,L.FogBaseHeight,0};
    const auto& M = L.Mega;
    const bool Mega = L.Path == ELightPath::MegaLights;
    if (Mega && (!M.Candidates || M.Candidates > 64 || !M.SpatialSamples || M.SpatialSamples > 16
        || !M.Radius || M.Radius > 4096)) return false;
    const auto MaxLights = Mega ? MaxMegaLights : MaxGridLights;
    if (L.Lights.size() > MaxLights) return false;
    Lights.reserve(L.Lights.size());
    const auto Add = [&](const FLocalLight& Light)
    {
        if (Lights.size() >= MaxLights || !Finite(Light.Position) || !Positive(Light.Radius)
            || !Positive(1.f/Light.Radius) || !Radiance(Light.Radiance)
            || (Light.Type != ELocalLight::Point && Light.Type != ELocalLight::Spot)) return false;
        const auto Id = Light.ShadowProjection;
        if (Id && (!L.Shadows || Id <= L.Shadows->SunLevels || Id > L.Shadows->Projections.size())) return false;
        if (Id)
        {
            const auto Table = L.Shadows->Projections;
            const auto& First = Table[Id-1];
            const auto Point = Light.Type==ELocalLight::Point;
            if (!(First.Meta[3] & (Point ? 4u : 8u))
                || First.LightParams!=Extend(Light.Position, Light.Radius)) return false;
            if (Point)
            {
                // A point emitter always references the +X face of a full
                // six-projection group, including when two cubes are adjacent.
                auto Start=Id-1u;
                while (Start>L.Shadows->SunLevels && (Table[Start-1].Meta[3]&4u)) --Start;
                if ((Id-1u-Start)%6u) return false;
            }
        }
        FGpuLight G{};
        G.Center = Extend(Light.Position, 1.f/Light.Radius);
        G.Radiance = Extend(Light.Radiance, 0);
        G.Meta = {static_cast<std::uint32_t>(Light.Type), Id ? 1u : 0u, 0, Id};
        if (Light.Type == ELocalLight::Spot)
        {
            if (!Unit(Light.Direction) || !(Light.CosOuter >= -1.f && Light.CosInner <= 1.f
                && Light.CosInner > Light.CosOuter)) return false;
            const auto Ramp = 1.f/(Light.CosInner-Light.CosOuter);
            if (!Positive(Ramp)) return false;
            G.Spot = Extend(Light.Direction, Light.CosOuter);
            G.Meta[2] = std::bit_cast<std::uint32_t>(Ramp);
        }
        Lights.push_back(G);
        return true;
    };
    for (const auto& Light : L.Lights)
        if (!Add(Light)) return false;
    if (L.IncludeSceneLights)
    {
        bool HasSun = View.Sun[3] > 0;
        for (const auto& Page : View.Scene->Snapshot->Pages)
        {
            if (!Page) return false;
            for (const auto& Proxy : Page->Proxies)
            {
                const auto* Item = std::get_if<Gameplay::FLightProxy>(&Proxy.Payload);
                if (!Item || !(Proxy.VisibilityMask & View.VisibilityMask)) continue;
                const auto Ray = Proxy.Rotation.RotateVector(FVec3{0,0,-1});
                const auto Intensity = Item->Color * Item->Intensity;
                if (Item->Kind == Gameplay::ELightKind::Directional)
                {
                    if (HasSun || !Unit(Pack(Ray)) || !Radiance(Pack(Intensity))) return false;
                    Data.SunFar = {-Ray.X, -Ray.Y, -Ray.Z, L.Far};
                    Data.SunRgbLog = Extend(Pack(Intensity), Scale);
                    HasSun = true;
                }
                else
                {
                    FLocalLight LocalLight{Pack(Proxy.RelativePosition), Item->Range, Pack(Intensity)};
                    if (Item->Kind == Gameplay::ELightKind::Spot)
                    {
                        LocalLight.Type = ELocalLight::Spot;
                        LocalLight.Direction = Pack(Ray);
                        LocalLight.CosOuter = std::cos(Item->OuterConeRad);
                        LocalLight.CosInner = std::cos(Item->OuterConeRad * .8f);
                    }
                    if (!Add(LocalLight)) return false;
                }
            }
        }
    }
    Data.Samples = {static_cast<std::uint32_t>(Lights.size()), M.Candidates,
                    static_cast<std::uint32_t>(Ctx.FrameNumber), M.Seed};
    Data.Search = {M.SpatialSamples, M.Radius, Mega ? 1u : 0u, 0};
    return true;
}

template<class T>
FBuffer Upload(FRDGGraphView& Graph, const T& Span, EBuffer Usage, std::string_view Name)
{
    const auto Bytes = std::as_bytes(std::span(Span));
    return Graph.CreateTransientBuffer({Bytes.size(), Usage, ERHIMemoryUsage::CpuToGpu, Name}, Bytes);
}

FBuffer Storage(FRDGGraphView& Graph, std::uint64_t Words, std::string_view Name)
{
    return Graph.CreateTransientBuffer({Words*4, EBuffer::Storage | EBuffer::TransferSrc, ERHIMemoryUsage::GpuOnly, Name});
}

FTexture Sampled(FRDGGraphView& Graph, const FLightingImage& Image, std::string_view Name)
{
    if (Image.Texture.IsValid() == Image.GraphTexture.IsValid()) return {};
    return Image.GraphTexture.IsValid() ? Image.GraphTexture : Graph.ImportExternalTexture(Name, Image.Texture, Image.Desc);
}

bool BuildCards(const FRenderFrameContext& Ctx, const FSurfaceCache& Cache, FGpuView& Data, FResources& Resources)
{
    auto& Graph = Ctx.Builder;
    auto& Inputs = Resources.CardInputs;
    if (const auto* P = Cache.Provider)
    {
        if (!Cache.Cards.empty() || !Cache.Objects.empty() || Cache.Radiance.Texture.IsValid()
            || Cache.Depth.Texture.IsValid() || Cache.Radiance.GraphTexture.IsValid()
            || Cache.Depth.GraphTexture.IsValid() || !Nonnegative(Cache.Scale)
            || !Positive(Cache.DepthTolerance) || !Nonnegative(Cache.SpecularScale)
            || !P->CardCount || !P->ObjectCount || P->CardCount>(1u<<24) || P->ObjectCount>P->CardCount
            || Graph.GetBufferSize(P->Cards)!=P->CardCount*sizeof(FSurfaceCard)
            || Graph.GetBufferSize(P->Objects)!=P->ObjectCount*sizeof(FSurfaceCardSet)) return false;
        const auto R = Graph.GetTextureDesc(P->Radiance);
        const auto D = Graph.GetTextureDesc(P->Depth);
        const auto S = Graph.GetTextureDesc(P->SkyCube);
        if (!R || !D || !S || !R->Width || R->Width!=R->Height || R->Width!=D->Width || R->Height!=D->Height
            || S->Dimension!=ERHITextureDimension::TextureCube) return false;
        for (unsigned K=0; K<P->SkySH.size(); ++K)
        {
            if (Data.Sky[K]!=FShaderFloat4{} || !Finite(P->SkySH[K])) return false;
            Data.Sky[K]=Extend(P->SkySH[K],0);
        }
        Data.Gi={float(P->CardCount),float(P->ObjectCount),float(R->Width),Cache.DepthTolerance};
        Data.Scale[0]=Cache.Scale;
        Data.Scale[3]=Cache.SpecularScale;
        Inputs={P->Cards,P->Objects,P->Radiance,P->Depth};
        Resources.SkyInputs={P->SkyCube};
        return true;
    }
    if (Cache.Cards.empty() || Cache.Objects.empty() || Cache.Cards.size() > (1u<<24)
        || Cache.Objects.size() > (1u<<24) || !Nonnegative(Cache.Scale) || !Positive(Cache.DepthTolerance)
        || Cache.Cards.size_bytes() > Ctx.Caps->Raw.MaxStorageBufferRange
        || Cache.Objects.size_bytes() > Ctx.Caps->Raw.MaxStorageBufferRange) return false;
    Inputs.CardRadiance = Sampled(Graph, Cache.Radiance, "GPUDriven.CardRadiance");
    Inputs.CardDepth = Sampled(Graph, Cache.Depth, "GPUDriven.CardDepth");
    const auto Color = Graph.GetTextureDesc(Inputs.CardRadiance);
    const auto Depth = Graph.GetTextureDesc(Inputs.CardDepth);
    if (!Color || !Depth || !Color->Width || Color->Width != Color->Height || Color->Width != Depth->Width
        || Color->Height != Depth->Height) return false;
    const float Edge = static_cast<float>(Color->Width);
    for (const auto& Card : Cache.Cards)
    {
        if ((Card.Meta[3] & 3) != 3) continue;
        const auto& R = Card.AtlasRect;
        if (!Finite(Card.WorldOrigin) || !Finite(Card.WorldAxisXExtentX) || !Finite(Card.WorldAxisYExtentY)
            || !Finite(Card.WorldAxisZ) || !Unit({Card.WorldAxisZ[0], Card.WorldAxisZ[1], Card.WorldAxisZ[2]})
            || !Finite(R) || R[0]<0 || R[1]<0 || R[2]<1 || R[3]<0
            || R[0]+R[2]>Edge || R[1]+(R[3]>.5f ? R[3] : R[2])>Edge) return false;
    }
    for (const auto& Set : Cache.Objects)
    {
        if (!(Set.Meta[3]&1u) || !Set.Meta[1]) continue;
        if (!Finite(Set.WorldBoundsCenter) || !Finite(Set.WorldBoundsExtent)
            || Set.Meta[2] > Cache.Cards.size() || Set.Meta[1] > Cache.Cards.size()-Set.Meta[2]) return false;
        for (unsigned I = 0; I < 6; ++I)
        {
            const auto Count = (Set.Lookup[I] >> 16) & 255;
            if (Count && (Set.Lookup[I] & 65535) + Count > Set.Meta[1]) return false;
        }
    }
    Data.Gi = {static_cast<float>(Cache.Cards.size()), static_cast<float>(Cache.Objects.size()), Edge, Cache.DepthTolerance};
    Data.Scale[0] = Cache.Scale;
    Inputs.CardTable = Upload(Graph, Cache.Cards, EBuffer::Storage, "GPUDriven.CardTable");
    Inputs.CardSets = Upload(Graph, Cache.Objects, EBuffer::Storage, "GPUDriven.CardSets");
    return Inputs.CardTable.IsValid() && Inputs.CardSets.IsValid();
}

bool BuildCascades(const FRenderFrameContext& Ctx, const FSunCascades& Source, FCascadeInputs& Inputs)
{
    struct FData
    {
        std::array<FShaderMatrix4,4> Projections{};
        FShaderFloat4 Settings{}, Bias{};
    } U;
    static_assert(sizeof(FData)==18*16);
    const auto Count=Source.WorldToClip.size();
    if (!Count || Count>4 || sizeof(U)>Ctx.Caps->Raw.MaxUniformBufferRange
        || !(Source.Strength>=0 && Source.Strength<=1 && Source.AmbientLift>=0 && Source.AmbientLift<=1
        && Source.MinimumVisibility>=0 && Source.MinimumVisibility<=1) || !std::isfinite(Source.DepthBias)
        || !Nonnegative(Source.NormalOffset) || !Nonnegative(Source.OffsetPerLevel)) return false;
    U.Settings={float(Count),Source.Strength,Source.AmbientLift,Source.MinimumVisibility};
    U.Bias={Source.DepthBias,Source.NormalOffset,Source.OffsetPerLevel,0};
    for (std::size_t I=0; I<Count; ++I)
    {
        const auto& M=Source.WorldToClip[I];
        if (!Finite(M) || !Positive(M[2]*M[2]+M[6]*M[6]+M[10]*M[10])) return false;
        U.Projections[I]=M;
    }
    auto& Graph=Ctx.Builder;
    Inputs.CascadeDepth=Sampled(Graph,Source.Atlas,"GPUDriven.CascadeDepth");
    const auto D=Graph.GetTextureDesc(Inputs.CascadeDepth);
    if (!D || !D->Width || D->Width!=D->Height || D->Width%2 || D->Dimension!=ERHITextureDimension::Texture2D
        || D->SampleCount!=ERHISampleCount::Count1
        || !(D->Format==ERHIFormat::D32_SFloat || D->Format==ERHIFormat::R32_SFloat)) return false;
    Inputs.CascadeData=Upload(Graph,std::span(&U,1),EBuffer::Uniform,"GPUDriven.CascadeData");
    return Inputs.CascadeData.IsValid();
}

bool BuildShadows(const FRenderFrameContext& Ctx, const FVirtualShadows& Shadows, const FGpuView& Data,
                  FShadowInputs& Inputs)
{
    auto& Graph = Ctx.Builder;
    if (Shadows.Projections.empty() || Shadows.Projections.size() > MaxProjections
        || Shadows.SunLevels > 17 || Shadows.SunLevels > Shadows.Projections.size() || !Positive(Shadows.NearRadius)
        || !std::isfinite(Shadows.DepthBias) || Shadows.Rays > 16 || !Shadows.Steps || Shadows.Steps > 32
        || !Positive(Shadows.RayNear) || !Positive(Shadows.PixelScale) || !Positive(Shadows.SlopeClamp)
        || Shadows.GraphPageTable.IsValid() != Shadows.PageTable.empty()
        || Shadows.PageTable.size_bytes() > Ctx.Caps->Raw.MaxStorageBufferRange
        || sizeof(FGpuShadow) > Ctx.Caps->Raw.MaxUniformBufferRange) return false;
    Inputs.PhysicalDepth = Sampled(Graph, Shadows.PhysicalPool, "GPUDriven.ShadowDepth");
    const auto Depth = Graph.GetTextureDesc(Inputs.PhysicalDepth);
    if (!Depth || Depth->Format != ERHIFormat::R32_UInt || Depth->Width%128 || Depth->Height%128) return false;
    const std::uint64_t TableBytes = Shadows.GraphPageTable.IsValid()
        ? Graph.GetBufferSize(Shadows.GraphPageTable) : Shadows.PageTable.size_bytes();
    // All eight mip levels belong to the projection. A truncated last
    // level must never land inside another light's mip-zero allocation.
    if (TableBytes != Shadows.Projections.size()*VirtualShadow::TableStride*sizeof(std::uint32_t)
        || TableBytes > Ctx.Caps->Raw.MaxStorageBufferRange) return false;
    FGpuShadow U{};
    U.Params = {static_cast<float>(Shadows.Projections.size()), static_cast<float>(Shadows.SunLevels),
                Shadows.NearRadius, Shadows.SunLevels ? 1.f : 0.f};
    U.Trace = {Shadows.RayNear, static_cast<float>(Shadows.Rays), static_cast<float>(Shadows.Steps), Shadows.DepthBias};
    U.Tuning = {Shadows.SlopeClamp, Shadows.PixelScale, Shadows.Rays ? 1.f : 0.f, 1};
    U.Sun = Data.SunFar;
    unsigned CubeFace=0;
    for (std::size_t I = 0; I < Shadows.Projections.size(); ++I)
    {
        const auto& P = Shadows.Projections[I];
        if (!Finite(P.WorldToShadowUv) || !Finite(P.ShadowViewToClip) || !Finite(P.Params) || !Finite(P.LightParams)
            || P.Meta[0]!=I*VirtualShadow::TableStride || P.Meta[1]!=0 || P.Meta[2]!=16384
            || !(std::abs(P.Params[0]+P.Params[1])<=64)) return false;
        const auto Kind=P.Meta[3]&~1u;
        if ((I<Shadows.SunLevels) != (Kind==2u)) return false;
        if (Kind==4u)
        {
            if (!(P.LightParams[3]>0) || (CubeFace && P.LightParams!=Shadows.Projections[I-CubeFace].LightParams))
                return false;
            CubeFace=(CubeFace+1u)%6u;
        }
        else if (CubeFace || (Kind!=2u && Kind!=8u)) return false;
        U.Projections[I] = P;
    }
    if (CubeFace) return false;
    Inputs.ShadowData = Upload(Graph, std::span(&U,1), EBuffer::Uniform, "GPUDriven.ShadowData");
    Inputs.VsmPageTable = Shadows.GraphPageTable.IsValid() ? Shadows.GraphPageTable
        : Upload(Graph, Shadows.PageTable, EBuffer::Storage, "GPUDriven.ShadowPages");
    return Inputs.ShadowData.IsValid() && Inputs.VsmPageTable.IsValid();
}

template<class S, class P>
bool Dispatch(const FRenderFrameContext& Ctx, std::string_view Name, const TCompiledShader<S>& Shader, P Args,
              FRHIExtent2D Extent)
{
    const auto Flags = Ctx.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    return Ctx.Builder.AddPass(Name, Ctx.Pipelines.GetOrCreateComputePipeline(Shader), std::move(Args),
                               Dispatch2D(Extent), Flags);
}

template<std::size_t I>
using TFinal = TResolve<(I&1)!=0,(I%6)>=2,(I/6)==1,(I%6)>=4,(I/6)==2>;

template<std::size_t... I>
auto FinalShaders(std::index_sequence<I...>) -> std::tuple<TCompiledShader<TFinal<I>>...>;

template<std::size_t... I>
auto FinalPipelines(std::index_sequence<I...>) -> std::tuple<TGraphicsPipeline<TFinal<I>>...>;
} // namespace

struct FLightingPasses::FPrograms
{
    TCompiledShader<FReset> Reset;
    TCompiledShader<FClearGrid> Clear;
    TCompiledShader<FCluster> Cluster;
    TCompiledShader<TMega<false>> Sample;
    TCompiledShader<TMega<true>> Reuse;
    decltype(FinalShaders(std::make_index_sequence<18>{})) Final;
    // Prepared graphics pipelines own their shader words and attachment variants.
    // The driver alone touches this attachment-local cache.
    mutable decltype(FinalPipelines(std::make_index_sequence<18>{})) Pipelines;

    template<std::size_t I = 0>
    bool Shade(const FRenderFrameContext& Ctx, unsigned Mask, const FResources& Bind, FTexture Target) const
    {
        if (I != Mask)
        {
            if constexpr (I < 17) return Shade<I+1>(Ctx, Mask, Bind, Target);
            else return false;
        }
        typename TFinal<I>::FParameters P{};
        P.SurfaceInputs = Bind.Surface;
        if constexpr (I&1) P.Lights = Bind.LocalInputs;
        if constexpr ((I%6)>=2) P.Gi = Bind.CardInputs;
        if constexpr ((I/6)==1) P.Vsm = Bind.ShadowInputs;
        if constexpr ((I/6)==2) P.Csm = Bind.CascadeInputs;
        if constexpr ((I%6)>=4) P.SkyInputs = Bind.SkyInputs;
        P.RenderTargets[0] = {Target, ERHILoadOp::DontCare, ERHIStoreOp::Store};
        auto& Pso = std::get<I>(Pipelines);
        if (!Pso.IsValid())
        {
            FRHIGraphicsPipelineState Raster{};
            Raster.bDepthTest = Raster.bDepthWrite = false;
            Raster.CullMode = ERHICullMode::None;
            Raster.DebugName = "GPUDriven.Lighting";
            Pso = Ctx.Pipelines.PrepareGraphicsPipeline(std::get<I>(Final), Raster);
            if (!Pso.IsValid()) return false;
        }
        return Ctx.Builder.AddPass("GPUDriven.Lighting", Pso, P, [](FGraphicsPassContext& Cmd) { Cmd.Draw(3); });
    }
};

bool FLightingPasses::Initialize(const FRenderContext& Ctx, std::string& Error)
{
    if (Programs || !Ctx.ShaderCompiler) return false;
    auto All = std::make_shared<FPrograms>();
    const auto Compile = [&]<class S>(TCompiledShader<S>& Program)
    {
        Program = Ctx.ShaderCompiler->Compile<S>(Error);
        return static_cast<bool>(Program);
    };
    if (!Compile(All->Reset) || !Compile(All->Clear) || !Compile(All->Cluster)
        || !Compile(All->Sample) || !Compile(All->Reuse)
        || !std::apply([&](auto&... Variant) { return (Compile(Variant) && ...); }, All->Final)) return false;
    Programs = std::move(All);
    return true;
}

bool FLightingPasses::Record(const FRenderFrameContext& Ctx, const FView& View, const FRenderViewResources& From,
                             FRDGTextureHandle FinalColor, FLightingOutput& Output) const
{
    if (!Programs || !Ctx.Caps || !View.Lighting || !View.Scene || !View.Scene->Snapshot
        || !FinalColor.IsValid() || FinalColor == From.GBuffer.BaseColorMetallic || !Ctx.TargetExtent.Width || !Ctx.TargetExtent.Height)
        return false;
    const auto& L = *View.Lighting;
    auto& Graph = Ctx.Builder;
    const auto& Caps = Ctx.Caps->Raw;
    const auto& G = From.GBuffer;
    const auto IsInput = [&](FRDGTextureHandle Handle, ERHIFormat Format)
    {
        const auto Desc = Graph.GetTextureDesc(Handle);
        return Desc && Desc->Format == Format && Desc->Width == Ctx.TargetExtent.Width
            && Desc->Height == Ctx.TargetExtent.Height && Desc->Dimension == ERHITextureDimension::Texture2D
            && Desc->ArrayLayers == 1 && Desc->Depth == 1 && Desc->SampleCount == ERHISampleCount::Count1
            && Desc->HasValidUsage() && HasFlag(Desc->Usage, ERHITextureUsage::Sampled);
    };
    if (G.BaseColorMetallic == G.NormalRoughness || !IsInput(G.BaseColorMetallic, ERHIFormat::R16G16B16A16_SFloat)
        || !IsInput(G.NormalRoughness, ERHIFormat::R16G16B16A16_SFloat)
        || !IsInput(G.SurfaceData, ERHIFormat::R32G32_UInt)) return false;
    FGpuView U{};
    std::vector<FGpuLight> Lights;
    FResources Bind{};
    if (!BuildView(Ctx, View, U, Lights) || sizeof(U) > Caps.MaxUniformBufferRange
        || Lights.size()*sizeof(FGpuLight) > Caps.MaxStorageBufferRange) return false;
    if (L.SurfaceCache && !BuildCards(Ctx, *L.SurfaceCache, U, Bind)) return false;
    if (L.Cascades && !BuildCascades(Ctx, *L.Cascades, Bind.CascadeInputs)) return false;
    if (L.Shadows && !BuildShadows(Ctx, *L.Shadows, U, Bind.ShadowInputs)) return false;
    const auto Params = Upload(Graph, std::span(&U,1), EBuffer::Uniform, "GPUDriven.LightView");
    Bind.Surface = {Params, From.GBuffer.BaseColorMetallic, From.GBuffer.NormalRoughness, From.SceneDepth.Texture, From.GBuffer.SurfaceData};
    FLightingOutput Result{};
    if (!Lights.empty())
    {
        const auto Table = Upload(Graph, Lights, EBuffer::Storage, "GPUDriven.LocalLights");
        const auto Count = static_cast<std::uint32_t>(Lights.size());
        Result.Counters = Storage(Graph, 9, "GPUDriven.LightCounters");
        if (!Dispatch(Ctx, "GPUDriven.ResetLightCounters", Programs->Reset,
            FReset::FParameters{Result.Counters, Count}, {1,1})) return false;
        if (L.Path == ELightPath::Clustered)
        {
            if (GridWords*4 > Caps.MaxStorageBufferRange) return false;
            Result.LightGrid = Storage(Graph, GridWords, "GPUDriven.LightGrid");
            if (!Dispatch(Ctx, "GPUDriven.ClearLightGrid", Programs->Clear,
                    FClearGrid::FParameters{Result.LightGrid}, {GridWords,1})
                || !Dispatch(Ctx, "GPUDriven.ClusteredLightCull", Programs->Cluster,
                    FCluster::FParameters{Params, Table, Result.LightGrid, Result.Counters}, {Count,1})) return false;
            Bind.LocalInputs = {Table, Result.LightGrid};
        }
        else
        {
            const auto Pixels = std::uint64_t{Ctx.TargetExtent.Width} * Ctx.TargetExtent.Height;
            if (Pixels > Caps.MaxStorageBufferRange/16 || Pixels > UINT32_MAX/64) return false;
            const auto First = Storage(Graph, Pixels*4, "GPUDriven.CandidatesRIS");
            Result.Reservoirs = Storage(Graph, Pixels*4, "GPUDriven.Reservoirs");
            if (!Dispatch(Ctx, "GPUDriven.MegaLightsSampling", Programs->Sample,
                    TMega<false>::FParameters{Bind.Surface, Table, Result.Counters, {}, First}, Ctx.TargetExtent)
                || !Dispatch(Ctx, "GPUDriven.MegaLightsReuse", Programs->Reuse,
                    TMega<true>::FParameters{Bind.Surface, Table, Result.Counters, {First}, Result.Reservoirs},
                    Ctx.TargetExtent)) return false;
            Bind.LocalInputs = {Table, Result.Reservoirs};
        }
    }
    const bool HasSky = L.SurfaceCache && L.SurfaceCache->Provider;
    // Two local-light modes, three GI sources and three shadow sources.
    const unsigned Mask = (Lights.empty() ? 0u : 1u) + (HasSky ? 4u : L.SurfaceCache ? 2u : 0u)
        + (L.Shadows ? 6u : L.Cascades ? 12u : 0u);
    if (!Programs->Shade(Ctx, Mask, Bind, FinalColor)) return false;
    Output = Result;
    return true;
}
} // namespace Maho::GPUDriven
