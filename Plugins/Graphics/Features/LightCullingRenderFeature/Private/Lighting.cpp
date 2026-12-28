// Adapted from Maho2 GPUDriven 73e19235e358, copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include "LightBuffers.h"
#include "LightingShaders.h"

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

constexpr std::uint32_t MaxGridLights = 1024;
constexpr std::uint32_t MaxMegaLights = 4096;

struct FGridView
{
    FShaderMatrix4 Projection{};
    float Near{}, Scale{};
    std::uint32_t Count{}, Padding{};
};

struct FGpuLight
{
    FShaderFloat4 Center{}, Radiance{}, Spot{};
    FWords Meta{};
};

static_assert(sizeof(FGridView) == GridRows * 16 && sizeof(FGpuLight) == 64);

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

bool BuildLights(const FView& View, std::size_t ViewIndex, FLightPasses::FSceneLights& SceneLights,
                 FLightList& Out, std::vector<FGpuLight>& Lights)
{
    const auto& L = *View.Lighting;
    if (L.Path > ELightPath::MegaLights) return false;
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
        if (Id) Out.Projected.push_back({Id, Light.Type, Light.Position, Light.Radius});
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
        if (!View.Scene || !SceneLights.Update(View.Scene->Snapshot)) return false;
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
                if (Out.Sun || !Unit(Pack(Ray)) || !Radiance(Pack(Intensity))) return false;
                Out.Sun = FDirectionalLight{{-Ray.X, -Ray.Y, -Ray.Z}, Pack(Intensity)};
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
    return true;
}
} // namespace

namespace LightingShaders
{
bool FLightPasses::FSceneLights::Update(const Gameplay::FRenderSceneSnapshot& Scene)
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

bool FLightPasses::FSceneLights::CaptureCandidateFloor(std::span<const FView> Views, std::uint64_t& Floor)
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

struct FLightPasses::FPrograms
{
    TCompiledShader<FReset> Reset;
    TCompiledShader<FClearGrid> Clear;
    TCompiledShader<FCluster> Cluster;
    bool Mega = false;
};

bool FLightPasses::Initialize(const FRenderContext& Ctx, bool Clustered, bool Mega)
{
    if (Programs || ((Clustered || Mega) && !Ctx.ShaderCompiler)) return false;
    std::string Error;
    auto All = std::make_shared<FPrograms>();
    const auto Compile = [&]<class S>(TCompiledShader<S>& Program)
    {
        Program = Ctx.ShaderCompiler->Compile<S>(Error);
        return static_cast<bool>(Program);
    };
    if (((Clustered || Mega) && !Compile(All->Reset))
        || (Clustered && (!Compile(All->Clear) || !Compile(All->Cluster)))) return false;
    All->Mega = Mega;
    Programs = std::move(All);
    return true;
}

bool FLightPasses::Prepare(const FRenderFrameContext& Ctx, const FView& View, std::size_t ViewIndex, FLightList& Out)
{
    if (!Programs || !Ctx.Caps || !View.Lighting) return false;
    const auto& L = *View.Lighting;
    std::vector<FGpuLight> Lights;
    if (!BuildLights(View, ViewIndex, SceneLights, Out, Lights)) return false;
    if (Lights.empty()) return true;
    const bool Grid = L.Path == ELightPath::Clustered;
    const auto& Caps = Ctx.Caps->Raw;
    if ((Grid ? !Programs->Cluster : !Programs->Mega) || Lights.size()*sizeof(FGpuLight) > Caps.MaxStorageBufferRange)
        return false;
    auto& Graph = Ctx.Builder;
    auto& Result = Out.Buffers;
    Out.Table = Upload(Graph, Lights, EBuffer::Storage, "GPUDriven.LocalLights");
    Out.Count = static_cast<std::uint32_t>(Lights.size());
    Result.Counters = Storage(Graph, 9, "GPUDriven.LightCounters");
    if (!Out.Table.IsValid() || !Result.Counters.IsValid()
        || !Dispatch(Ctx, "GPUDriven.ResetLightCounters", Programs->Reset,
            FReset::FParameters{Result.Counters, Out.Count}, {1,1})) return false;
    if (!Grid) return true;

    if (!Finite(View.ViewProjection) || !Positive(L.Near) || L.Near < .001f || !Positive(L.Far) || L.Far <= L.Near)
        return false;
    Out.Near = L.Near;
    Out.SliceScale = 24.f / std::log(L.Far/L.Near);
    if (!Positive(Out.SliceScale) || !Ctx.Budget.ReserveBytes(GridWords*4)) return false;
    const FGridView U{View.ViewProjection, Out.Near, Out.SliceScale, Out.Count};
    const auto Params = Upload(Graph, std::span(&U, 1), EBuffer::Uniform, "GPUDriven.LightGridView");
    Result.LightGrid = Storage(Graph, GridWords, "GPUDriven.LightGrid");
    return Params.IsValid() && Result.LightGrid.IsValid()
        && Dispatch(Ctx, "GPUDriven.ClearLightGrid", Programs->Clear,
            FClearGrid::FParameters{Result.LightGrid}, {GridWords,1})
        && Dispatch(Ctx, "GPUDriven.ClusteredLightCull", Programs->Cluster,
            FCluster::FParameters{Params, Out.Table, Result.LightGrid, Result.Counters}, {Out.Count,1});
}
} // namespace LightingShaders
} // namespace Maho::GPUDriven
