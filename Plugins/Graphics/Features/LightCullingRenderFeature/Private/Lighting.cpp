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
#include <iterator>
#include <utility>
#include <variant>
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

// A project can publish an externally built packet. Never dereference an
// untrusted page offset or assume that a cached light still has that type.
const Gameplay::FRenderProxy* SceneRow(const Gameplay::FRenderScenePacket& Scene, std::size_t Row)
{
    constexpr auto Capacity = Gameplay::FRenderProxyPage::Capacity;
    const auto Index = Row / Capacity;
    if (Index >= Scene.Pages.size()) return nullptr;
    const auto& Page = Scene.Pages[Index];
    if (!Page || Row % Capacity >= Page->Proxies.size()) return nullptr;
    return &Page->Proxies[Row % Capacity];
}

bool Eligible(const Gameplay::FRenderProxy& Proxy, const FView& View, std::size_t Index)
{
    return (Proxy.VisibilityMask & View.VisibilityMask) && Proxy.Intent.Allows(View.Purpose(Index));
}

std::uint32_t CandidateFloor(const FMegaLights& Settings)
{
    return Settings.MinCandidates ? Settings.MinCandidates : Settings.Candidates;
}

bool BuildView(const FRenderFrameContext& Ctx, const FView& View, std::size_t ViewIndex, const FLightingPasses::FMatch& Matches,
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
        if (!SceneLights.Update(View.Scene->Snapshot)) return false;
        for (const auto Row : SceneLights.Rows)
        {
            const auto* Proxy = SceneRow(*View.Scene->Snapshot, Row);
            if (!Proxy || !Proxy->Intent.IsValid()) return false;
            const auto* Item = std::get_if<Gameplay::FLightProxy>(&Proxy->Payload);
            if (!Item) return false;
            if (!Eligible(*Proxy, View, ViewIndex)) continue;
            const auto Ray = Proxy->Rotation.RotateVector(FVec3{0,0,-1});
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
                FLocalLight LocalLight{Pack(Proxy->RelativePosition), Item->Range, Pack(Intensity)};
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
// Only the layout selected at attach time owns compiled programs. A pair
// keeps the two reservoir passes on exactly the same typed attribute list.
template<std::size_t N>
struct TMegaPrograms
{
    TCompiledShader<TMega<false,N>> Sample;
    TCompiledShader<TMega<true,N>> Reuse;

    bool Compile(const IShaderCompiler& Compiler, MaterialLighting::FModels Models, std::string& Error)
    {
        Sample = Compiler.CompileCompute<TMega<false,N>>(Models, Error);
        if (!Sample) return false;
        Reuse = Compiler.CompileCompute<TMega<true,N>>(Models, Error);
        return static_cast<bool>(Reuse);
    }

    bool Record(const FRenderFrameContext& Ctx, bool Spatial, FBuffer Table,
                const FResources& Bind, FLightingOutput& Result) const
    {
        if (!Sample || !Reuse) return false;
        const auto Words = std::uint64_t{Ctx.TargetExtent.Width} * Ctx.TargetExtent.Height * 2;
        const auto First = Storage(Ctx.Builder, Words, Spatial ? "GPUDriven.CandidatesRIS" : "GPUDriven.Reservoirs");
        const auto Attributes = Bind.ModelInputs<N>();
        if (!First.IsValid() || !Dispatch(Ctx, "GPUDriven.MegaLightsSampling", Sample,
                typename TMega<false,N>::FParameters{Bind.Surface, Attributes, Table, Result.Counters, {}, First},
                Ctx.TargetExtent)) return false;
        Result.Reservoirs = First;
        if (Spatial)
        {
            Result.Reservoirs = Storage(Ctx.Builder, Words, "GPUDriven.Reservoirs");
            if (!Result.Reservoirs.IsValid() || !Dispatch(Ctx, "GPUDriven.MegaLightsReuse", Reuse,
                    typename TMega<true,N>::FParameters{Bind.Surface, Attributes, Table, Result.Counters, {First}, Result.Reservoirs},
                    Ctx.TargetExtent)) return false;
        }
        return true;
    }
};

template<std::size_t... N>
auto MegaVariants(std::index_sequence<N...>) -> std::variant<TMegaPrograms<N>...>;

bool FLightingPasses::FSceneLights::Update(const Gameplay::FRenderSceneSnapshot& Scene)
{
    Visited = 0;
    if (!Scene) return false;
    if (Scene == Snapshot) return true;
    const auto Changes = Scene->ChangesSince(Snapshot);
    if (Changes)
    {
        // Compaction may move a light into a row vacated by a different
        // key. Apply removals and additions simultaneously, never in input order.
        std::vector<std::size_t> Removed, Added;
        for (const auto& Change : *Changes)
        {
            ++Visited;
            if (Change.Key.Kind != Gameplay::ERenderProxyKind::Light) continue;
            const auto Matches = [&](const auto& Packet, std::size_t Row)
            {
                const auto* Proxy = SceneRow(*Packet, Row);
                return Proxy && Proxy->Key() == Change.Key;
            };
            if ((Change.IsAddition() && Change.IsRemoval())
                || (!Change.IsAddition() && !Matches(Snapshot, Change.Before))
                || (!Change.IsRemoval() && !Matches(Scene, Change.After))) return false;
            if (Change.After == Change.Before) continue;
            if (!Change.IsAddition()) Removed.push_back(Change.Before);
            if (!Change.IsRemoval()) Added.push_back(Change.After);
        }
        if (!Removed.empty() || !Added.empty())
        {
            std::ranges::sort(Removed);
            std::ranges::sort(Added);
            std::vector<std::size_t> Next;
            Next.reserve(Rows.size()+Added.size());
            std::ranges::set_difference(Rows,Removed,std::back_inserter(Next));
            if (Next.size() + Removed.size() != Rows.size()) return false;
            const auto Split = Next.size();
            Next.insert(Next.end(),Added.begin(),Added.end());
            std::inplace_merge(Next.begin(),Next.begin()+Split,Next.end());
            if (std::ranges::adjacent_find(Next) != Next.end()) return false;
            Rows.swap(Next);
        }
    }
    else
    {
        std::vector<std::size_t> Next;
        constexpr auto Capacity = Gameplay::FRenderProxyPage::Capacity;
        for (std::size_t I = 0; I < Scene->Pages.size(); ++I)
        {
            const auto& Page = Scene->Pages[I];
            if (!Page || Page->Proxies.empty() || Page->Proxies.size() > Capacity
                || (I + 1 != Scene->Pages.size() && Page->Proxies.size() != Capacity)) return false;
            for (const auto& Proxy : Page->Proxies)
            {
                if (std::holds_alternative<Gameplay::FLightProxy>(Proxy.Payload)) Next.push_back(Visited);
                ++Visited;
            }
        }
        Rows.swap(Next);
    }
    Snapshot = Scene;
    return true;
}

bool FLightingPasses::FSceneLights::CaptureCandidateFloor(std::span<const FView> Views, std::uint64_t& Floor)
{
    // All color views share the same grid. Reserve in candidates per pixel.
    // Look ahead only with a finite allowance and secondary cameras.
    Floor = 0;
    for (std::size_t I = 0; I < Views.size(); ++I)
    {
        const auto& View = Views[I];
        const auto* L = View.Lighting;
        if (View.DepthOnly || !L || L->Path != ELightPath::MegaLights) continue;
        if (!L->Mega.IsValid()) return false;
        if (L->Lights.empty())
        {
            if (!L->IncludeSceneLights) continue;
            if (!View.Scene || !Update(View.Scene->Snapshot)) return false;
            bool Any = false;
            for (auto Row : Rows)
            {
                const auto* Proxy = SceneRow(*Snapshot, Row);
                if (!Proxy) return false;
                const auto* Item = std::get_if<Gameplay::FLightProxy>(&Proxy->Payload);
                if (!Item) return false;
                if (Item->Kind != Gameplay::ELightKind::Directional && Eligible(*Proxy, View, I + 1))
                {
                    Any = true;
                    break;
                }
            }
            if (!Any) continue;
        }
        Floor += CandidateFloor(L->Mega);
    }
    return true;
}

struct FLightingPasses::FPrograms
{
    TCompiledShader<FReset> Reset;
    TCompiledShader<FClearGrid> Clear;
    TCompiledShader<FCluster> Cluster;
    using FCounts = std::make_index_sequence<FGBuffer::MaxAttributes+1>;
    decltype(MegaVariants(FCounts{})) Reservoirs;
    FMaterialHash128 Signature{};
    std::uint32_t AttributeCount{};
};

bool FLightingPasses::Initialize(const FRenderContext& Ctx, std::string& Error, bool Clustered, bool Mega,
                                 MaterialLighting::FModels Models)
{
    if (Programs || !Ctx.ShaderCompiler || !MaterialLighting::Validate(Models)
        || MaterialLighting::PayloadCount(Models)>FGBuffer::MaxAttributes) return false;
    auto All = std::make_shared<FPrograms>();
    const auto Compile = [&]<class S>(TCompiledShader<S>& Program)
    {
        Program = Ctx.ShaderCompiler->Compile<S>(Error);
        return static_cast<bool>(Program);
    };
    if (((Clustered || Mega) && !Compile(All->Reset))
        || (Clustered && (!Compile(All->Clear) || !Compile(All->Cluster)))) return false;
    All->AttributeCount = MaterialLighting::PayloadCount(Models);
    All->Signature = MaterialLighting::Signature(Models);
    if (Mega)
    {
        const auto Build = [&]<std::size_t... N>(std::index_sequence<N...>)
        {
            return ((All->AttributeCount == N
                && All->Reservoirs.emplace<N>().Compile(*Ctx.ShaderCompiler,Models,Error)) || ...);
        };
        if (!Build(FPrograms::FCounts{})) return false;
    }
    Programs = std::move(All);
    return true;
}

bool FLightingPasses::Prepare(const FRenderFrameContext& Ctx, const FView& View, std::size_t ViewIndex, const FRenderViewResources& From,
                             const FIndirect& Indirect, FLightingOutput& Output, const FMatch& Matches,
                             FSceneLights& SceneLights, std::uint64_t& CaptureFloor, FResources& Bind) const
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
        || !IsInput(G.SurfaceData, ERHIFormat::R32G32_UInt)
        || G.ShadingSignature != std::array{Programs->Signature.High, Programs->Signature.Low}) return false;
    for (std::size_t I = 0; I < G.Attributes.size(); ++I)
    {
        const auto A = G.Attributes[I];
        if (I >= Programs->AttributeCount)
        {
            if (A != FRDGTextureHandle{}) return false;
            continue;
        }
        if (A == G.BaseColorMetallic || A == G.NormalRoughness || A == From.Velocity.Texture
            || !IsInput(A,ERHIFormat::R16G16B16A16_SFloat)
            || std::ranges::count(G.Attributes,A) != 1) return false;
    }
    Bind.Attributes = G.Attributes;
    Bind.ShadingSignature = G.ShadingSignature;
    FGpuView U{};
    std::vector<FGpuLight> Lights;
    if (!BuildView(Ctx, View, ViewIndex, Matches, SceneLights, U, Lights)
        || Lights.size()*sizeof(FGpuLight) > Caps.MaxStorageBufferRange) return false;
    if (!Lights.empty() && L.Path == ELightPath::MegaLights)
    {
        const auto Bytes = L.Mega.ReservoirBytesFor(Ctx.TargetExtent);
        const auto Single = Bytes / (L.Mega.SpatialSamples == 1 ? 1u : 2u);
        if (!Bytes || Single > Caps.MaxStorageBufferRange
            || (L.Mega.MaxReservoirBytes && Bytes > L.Mega.MaxReservoirBytes)
            || !Ctx.Budget.ReserveBytes(Bytes)) return false;
        const auto Pixels = std::uint64_t(Ctx.TargetExtent.Width)*Ctx.TargetExtent.Height;
        if (ViewIndex && Ctx.Budget.WorkItems != UINT64_MAX)
        {
            const auto Floor = CandidateFloor(L.Mega);
            if (Floor > CaptureFloor) return false;
            CaptureFloor -= Floor;
        }
        if (L.Mega.MinCandidates)
        {
            const auto PerPixel = Ctx.Budget.Remaining() / Pixels;
            const auto Available = PerPixel - std::min(PerPixel, CaptureFloor);
            U.Samples[1] = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
                Available, L.Mega.MinCandidates, L.Mega.Candidates));
        }
        Ctx.Budget.Charge(Pixels*U.Samples[1]);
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
            || (L.Path == ELightPath::Clustered && !Programs->Cluster)) return false;
        const auto Table = Upload(Graph, Lights, EBuffer::Storage, "GPUDriven.LocalLights");
        const auto Count = static_cast<std::uint32_t>(Lights.size());
        Result.Counters = Storage(Graph, 9, "GPUDriven.LightCounters");
        if (!Dispatch(Ctx, "GPUDriven.ResetLightCounters", Programs->Reset,
            FReset::FParameters{Result.Counters, Count}, {1,1})) return false;
        if (L.Path == ELightPath::Clustered)
        {
            if (GridWords*4 > Caps.MaxStorageBufferRange || !Ctx.Budget.ReserveBytes(GridWords*4)) return false;
            Result.LightGrid = Storage(Graph, GridWords, "GPUDriven.LightGrid");
            if (!Dispatch(Ctx, "GPUDriven.ClearLightGrid", Programs->Clear,
                    FClearGrid::FParameters{Result.LightGrid}, {GridWords,1})
                || !Dispatch(Ctx, "GPUDriven.ClusteredLightCull", Programs->Cluster,
                    FCluster::FParameters{Params, Table, Result.LightGrid, Result.Counters}, {Count,1})) return false;
            Bind.LocalInputs = {Table, Result.LightGrid};
        }
        else
        {
            if (!std::visit([&](const auto& Pair) {
                return Pair.Record(Ctx, L.Mega.SpatialSamples > 1, Table, Bind, Result);
            }, Programs->Reservoirs)) return false;
            Bind.LocalInputs = {Table, Result.Reservoirs};
        }
    }
    Bind.Mode = (Lights.empty() ? 0u : L.Path == ELightPath::Clustered ? 1u : 2u) + 3u * Indirect.Mode;
    Output = Result;
    return true;
}
} // namespace LightingShaders
} // namespace Maho::GPUDriven
