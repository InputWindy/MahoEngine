// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <GIRenderFeature/GIRenderFeature.h>
#include <SurfaceCache/SurfaceCache.h>
#include <algorithm>
#include <cmath>

namespace Maho::GPUDriven
{
namespace
{
using namespace LightingShaders;
using FTexture = FRDGTextureHandle;
using FBuffer = FRDGBufferHandle;
using EBuffer = ERHIBufferUsage;
static_assert(sizeof(FSurfaceCard) == 112 && sizeof(FSurfaceCardSet) == 80);
bool Finite(const auto& Values)
{
    return std::ranges::all_of(Values, [](float V) { return std::isfinite(V); });
}
bool Positive(float V) { return V > 0 && std::isfinite(V); }
bool Nonnegative(float V) { return V >= 0 && std::isfinite(V); }
bool Unit(const FShaderFloat3& D)
{
    return std::abs(D[0]*D[0] + D[1]*D[1] + D[2]*D[2] - 1.f) < .001f;
}

FShaderFloat4 Extend(const FShaderFloat3& V, float W)
{
    return {V[0], V[1], V[2], W};
}
template<class T>
FBuffer Upload(FRDGGraphView& Graph, const T& Span, EBuffer Usage, std::string_view Name)
{
    const auto Bytes = std::as_bytes(std::span(Span));
    return Graph.CreateTransientBuffer({Bytes.size(), Usage, ERHIMemoryUsage::CpuToGpu, Name}, Bytes);
}

FTexture Sampled(FRDGGraphView& Graph, const FLightingImage& Image, std::string_view Name)
{
    if (Image.Texture.IsValid() == Image.GraphTexture.IsValid()) return {};
    return Image.GraphTexture.IsValid() ? Image.GraphTexture : Graph.ImportExternalTexture(Name, Image.Texture, Image.Desc);
}

bool BuildCards(const FRenderFrameContext& Ctx, const FSurfaceCache& Cache, FIndirect& Data)
{
    using SurfaceCache::FCardLookup;
    auto& Graph = Ctx.Builder;
    auto& Inputs = Data.CardInputs;
    if (const auto* P = Cache.Provider)
    {
        if (Cache.Lookup || !Cache.Cards.empty() || !Cache.Objects.empty() || Cache.Radiance.Texture.IsValid()
            || Cache.Depth.Texture.IsValid() || Cache.Radiance.GraphTexture.IsValid()
            || Cache.Depth.GraphTexture.IsValid() || !Nonnegative(Cache.Scale)
            || !Positive(Cache.DepthTolerance) || !Nonnegative(Cache.SpecularScale)
            || P->DeferredCards>P->CardCount || bool(P->DeferredCards)!=bool(P->OldestDeferred)
            || !P->CardCount || !P->ObjectCount || P->CardCount>(1u<<24) || P->ObjectCount>P->CardCount
            || Graph.GetBufferSize(P->Cards)!=P->CardCount*sizeof(FSurfaceCard)
            || (P->IndexedObjects && !FCardLookup::NodeCount(P->ObjectCount))
            || Graph.GetBufferSize(P->Objects)!=FCardLookup::TableBytes(P->ObjectCount,P->IndexedObjects)
            || Graph.GetBufferSize(P->Objects)>Ctx.Caps->Raw.MaxStorageBufferRange
            || Graph.GetBufferSize(P->Cards)>Ctx.Caps->Raw.MaxStorageBufferRange) return false;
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
        if (P->IndexedObjects && Cache.DepthTolerance <= 1)
            Data.LookupNodes = FCardLookup::NodeCount(P->ObjectCount);
        Inputs={P->Cards,P->Objects,P->Radiance,P->Depth};
        Data.SkyInputs={P->SkyCube};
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
        if (!Finite(Card.CenterExtentZ) || !Finite(Card.WorldOrigin) || !Finite(Card.WorldAxisXExtentX) || !Finite(Card.WorldAxisYExtentY)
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
    if (Cache.Lookup && Cache.Lookup->Nodes() && Cache.DepthTolerance <= 1)
    {
        if (!Cache.Lookup->Matches(Cache.Objects)
            || Cache.Lookup->Packet().size_bytes() > Ctx.Caps->Raw.MaxStorageBufferRange) return false;
        Data.LookupNodes = Cache.Lookup->Nodes();
        Inputs.CardSets = Upload(Graph, Cache.Lookup->Packet(), EBuffer::Storage, "GPUDriven.CardIndex");
    }
    else Inputs.CardSets = Upload(Graph, Cache.Objects, EBuffer::Storage, "GPUDriven.CardSets");
    return Inputs.CardTable.IsValid() && Inputs.CardSets.IsValid();
}

} // namespace

bool BuildSurfaceCapture(const FView& View, std::span<const FCardCaptureSource> Sources,
    const SurfaceCache::ISurfaceCache& Cache, std::uint32_t AtlasEdge, SurfaceCache::FCapture& Out,
    std::string& Error)
{
    Out = {};
    Error.clear();
    const auto Purpose = View.Purpose(0);
    if (!View.Scene || Purpose != Gameplay::ERenderParticipation::ContributeGI)
    {
        Error = "GI capture requires an indirect view of a frozen scene.";
        return false;
    }
    std::vector<SurfaceCache::FMesh> Selected;
    for (const auto& Source : Sources)
    {
        if (Source.Scene != View.Scene.get() || Source.CandidateIndex >= View.Scene->Candidates.size())
        {
            Error = "GI capture source does not belong to the requested scene.";
            return false;
        }
        const auto& Candidate = View.Scene->Candidates[Source.CandidateIndex];
        if (!Candidate.Intent.IsValid() || Candidate.Draw.ObjectIndex >= View.Scene->Objects.size())
        {
            Error = "GI capture source has an invalid instance or render intent.";
            return false;
        }
        if (!(Candidate.VisibilityMask & View.VisibilityMask) || !Candidate.Intent.Allows(Purpose)) continue;
        if (!Source.Mesh)
        {
            Error = "GI contributor has no capture mesh.";
            return false;
        }
        Selected.push_back(*Source.Mesh);
    }
    return Selected.empty() || Cache.Build(Selected, AtlasEdge, Out, Error);
}

bool PrepareIndirect(const FRenderFrameContext& Ctx, const FLighting& L, LightingShaders::FIndirect& Data)
{
    Data = {};
    if (!Ctx.Caps || !Nonnegative(L.SkyScale) || !(std::abs(L.CosThetaAO) <= 1)) return false;
    for (std::size_t I = 0; I < L.SkySH.size(); ++I)
    {
        if (!Finite(L.SkySH[I])) return false;
        Data.Sky[I] = Extend(L.SkySH[I], 0);
    }
    Data.Scale = {0, L.SkyScale, L.CosThetaAO, 0};
    if (!L.SurfaceCache) return true;
    Data.Mode = L.SurfaceCache->Provider ? 2u : 1u;
    return BuildCards(Ctx, *L.SurfaceCache, Data);
}
} // namespace Maho::GPUDriven
