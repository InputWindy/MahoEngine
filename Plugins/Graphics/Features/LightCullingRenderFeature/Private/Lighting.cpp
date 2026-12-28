// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <RenderFramework/DispatchLimits.h>
#include "LightingShaders.h"
#include <GPUDriven/View.h>
#include <GIRenderFeature/GIRenderFeature.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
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

constexpr std::uint32_t MaxGridLights = 1024;
constexpr std::uint32_t MaxMegaLights = 4096;

struct FGpuView
{
    FShaderMatrix4 Inverse{}, Projection{};
    FShaderFloat4 CameraNear{}, SunFar{}, SunRgbLog{};
    FWords Samples{}, Search{};
    std::array<FShaderFloat4, 9> Sky{};
    FShaderFloat4 Gi{}, Scale{};
    FShaderFloat4 FogColorDensity{}, FogParams{};
    FShaderFloat4 BackgroundUpper{}, BackgroundLower{};
};

struct FGpuLight
{
    FShaderFloat4 Center{}, Radiance{}, Spot{};
    FWords Meta{};
};

static_assert(sizeof(FGpuView) == LightingRows * 16 && sizeof(FGpuLight) == 64);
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

bool BuildView(const FRenderFrameContext& Ctx, const FView& View, const FLightingPasses::FMatch& Matches,
               FLightingPasses::FSceneLights& SceneLights, FGpuView& Data, std::vector<FGpuLight>& Lights)
{
    const auto& L = *View.Lighting;
    if (!(L.AmbientLift >= 0 && L.AmbientLift <= 1)) return false;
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
    if (L.Background)
    {
        if (!Radiance(L.Background->Upper) || !Radiance(L.Background->Lower)) return false;
        Data.BackgroundUpper = Extend(L.Background->Upper,1);
        Data.BackgroundLower = Extend(L.Background->Lower,1);
    }
    Data.FogColorDensity = Extend(L.FogColor,L.FogDensity);
    Data.FogParams = {L.FogHeightFalloff,L.FogStartDistance,L.FogBaseHeight,L.AmbientLift};
    const auto& M = L.Mega;
    const bool Mega = L.Path == ELightPath::MegaLights;
    if (Mega && !M.IsValid()) return false;
    const auto MaxLights = Mega ? MaxMegaLights : MaxGridLights;
    if (L.Lights.size() > MaxLights) return false;
    Lights.reserve(L.Lights.size());
    const auto Add = [&](const FLocalLight& Light)
    {
        if (Lights.size() >= MaxLights || !Finite(Light.Position) || !Positive(Light.Radius)
            || !Positive(1.f/Light.Radius) || !Radiance(Light.Radiance)
            || (Light.Type != ELocalLight::Point && Light.Type != ELocalLight::Spot)) return false;
        const auto Id = Light.ShadowProjection;
        if (Id && !Matches(Light)) return false;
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
        if (SceneLights.Snapshot != View.Scene->Snapshot.get())
        {
            SceneLights.Snapshot = nullptr;
            SceneLights.Items.clear();
            for (const auto& Page : View.Scene->Snapshot->Pages)
            {
                if (!Page) return false;
                for (const auto& Proxy : Page->Proxies)
                    if (std::holds_alternative<Gameplay::FLightProxy>(Proxy.Payload))
                        SceneLights.Items.push_back(&Proxy);
            }
            SceneLights.Snapshot = View.Scene->Snapshot.get();
        }
        for (const auto* Entry : SceneLights.Items)
        {
            const auto& Proxy = *Entry;
            if (!(Proxy.VisibilityMask & View.VisibilityMask)) continue;
            const auto* Item = std::get_if<Gameplay::FLightProxy>(&Proxy.Payload);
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

template<class S, class P>
bool Dispatch(const FRenderFrameContext& Ctx, std::string_view Name, const TCompiledShader<S>& Shader, P Args,
              FRHIExtent2D Extent)
{
    if (!FitsDispatch2D<S>(*Ctx.Caps, Extent)) return false;
    const auto Flags = Ctx.Caps->bAsyncComputeActive ? ERDGPassFlags::AsyncCompute : ERDGPassFlags::None;
    return Ctx.Builder.AddPass(Name, Ctx.Pipelines.GetOrCreateComputePipeline(Shader), std::move(Args),
                               Dispatch2D(Extent), Flags);
}

} // namespace

namespace LightingShaders
{
struct FLightingPasses::FPrograms
{
    TCompiledShader<FReset> Reset;
    TCompiledShader<FClearGrid> Clear;
    TCompiledShader<FCluster> Cluster;
    TCompiledShader<TMega<false>> Sample;
    TCompiledShader<TMega<true>> Reuse;
};

bool FLightingPasses::Initialize(const FRenderContext& Ctx, std::string& Error, bool Clustered, bool Mega)
{
    if (Programs || !Ctx.ShaderCompiler) return false;
    auto All = std::make_shared<FPrograms>();
    const auto Compile = [&]<class S>(TCompiledShader<S>& Program)
    {
        Program = Ctx.ShaderCompiler->Compile<S>(Error);
        return static_cast<bool>(Program);
    };
    if (((Clustered || Mega) && !Compile(All->Reset))
        || (Clustered && (!Compile(All->Clear) || !Compile(All->Cluster)))
        || (Mega && (!Compile(All->Sample) || !Compile(All->Reuse)))) return false;
    Programs = std::move(All);
    return true;
}

bool FLightingPasses::Prepare(const FRenderFrameContext& Ctx, const FView& View, const FRenderViewResources& From,
                             const FIndirect& Indirect, FLightingOutput& Output, const FMatch& Matches, FSceneLights& SceneLights, FResources& Bind) const
{
    if (!Programs || !Ctx.Caps || !View.Lighting || !View.Scene || !View.Scene->Snapshot
        || !Ctx.TargetExtent.Width || !Ctx.TargetExtent.Height)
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
    if (!BuildView(Ctx, View, Matches, SceneLights, U, Lights)
        || Lights.size()*sizeof(FGpuLight) > Caps.MaxStorageBufferRange) return false;
    if (!Lights.empty() && L.Path == ELightPath::MegaLights)
    {
        const auto Bytes = L.Mega.ReservoirBytesFor(Ctx.TargetExtent);
        const auto Single = Bytes / (L.Mega.SpatialSamples == 1 ? 1u : 2u);
        if (!Bytes || Single > Caps.MaxStorageBufferRange
            || (L.Mega.MaxReservoirBytes && Bytes > L.Mega.MaxReservoirBytes)) return false;
    }
    U.Sky = Indirect.Sky;
    U.Scale = Indirect.Scale;
    U.Gi = Indirect.Gi;
    U.Search[3] = Indirect.LookupNodes;
    Bind.CardInputs = Indirect.CardInputs;
    Bind.SkyInputs = Indirect.SkyInputs;
    const auto Params = Upload(Graph, std::span(&U,1), EBuffer::Uniform, "GPUDriven.LightView");
    Bind.Surface = {Params, From.GBuffer.BaseColorMetallic, From.GBuffer.NormalRoughness, From.SceneDepth.Texture, From.GBuffer.SurfaceData};
    FLightingOutput Result{};
    if (!Lights.empty())
    {
        if (Caps.MaxPushConstantBytes < sizeof(std::uint32_t)
            || (L.Path == ELightPath::Clustered ? !Programs->Cluster : !Programs->Sample)) return false;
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
            const auto Words = std::uint64_t{Ctx.TargetExtent.Width} * Ctx.TargetExtent.Height * 2;
            const bool Reuse = L.Mega.SpatialSamples > 1;
            const auto First = Storage(Graph, Words, Reuse ? "GPUDriven.CandidatesRIS" : "GPUDriven.Reservoirs");
            if (!First.IsValid() || !Dispatch(Ctx, "GPUDriven.MegaLightsSampling", Programs->Sample,
                    TMega<false>::FParameters{Bind.Surface, Table, Result.Counters, {}, First}, Ctx.TargetExtent))
                return false;
            Result.Reservoirs = First;
            if (Reuse)
            {
                Result.Reservoirs = Storage(Graph, Words, "GPUDriven.Reservoirs");
                if (!Result.Reservoirs.IsValid() || !Dispatch(Ctx, "GPUDriven.MegaLightsReuse", Programs->Reuse,
                        TMega<true>::FParameters{Bind.Surface, Table, Result.Counters, {First}, Result.Reservoirs},
                        Ctx.TargetExtent)) return false;
            }
            Bind.LocalInputs = {Table, Result.Reservoirs};
        }
    }
    Bind.Mode = (Lights.empty() ? 0u : L.Path == ELightPath::Clustered ? 1u : 2u) + 3u * Indirect.Mode;
    Output = Result;
    return true;
}
} // namespace LightingShaders
} // namespace Maho::GPUDriven
