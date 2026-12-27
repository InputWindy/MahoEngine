// Spatial ordering adapted from Maho2 NanoMesh (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <GPUDriven/ShadowCasters.h>
#include <GPUDriven/GPUDrivenRenderFeature.h>
#include <Material/MaterialTypes.h>
#include <NanoMesh/NanoMeshHierarchy.h>
#include "NanoMeshDomain.h"
#include "GeometryUpload.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho::GPUDriven
{
namespace
{
using U32 = std::uint32_t;
using U64 = std::uint64_t;
using U = ERHIBufferUsage;
constexpr U32 MaxTriangles = 128;
constexpr float MaxFloat = std::numeric_limits<float>::max();

// Matches the word layout in VirtualShadow::FPageGeometry.
struct FVertex
{
    FShaderFloat3 Position;
    U32 UV;
};
struct FCluster
{
    FShaderFloat3 Min{MaxFloat, MaxFloat, MaxFloat};
    U32 FirstIndex = 0;
    FShaderFloat3 Max{-MaxFloat, -MaxFloat, -MaxFloat};
    U32 IndexCount = 0;
    U32 MaterialRow = 0;
    float SelfError = 0, ParentError = 0;
    U32 Reserved = 0;

    void Include(const FShaderFloat3& Point)
    {
        for (unsigned K = 0; K < 3; ++K)
        {
            Min[K] = std::min(Min[K], Point[K]);
            Max[K] = std::max(Max[K], Point[K]);
        }
    }
};
struct FMaterial
{
    FShaderFloat4 UVScaleOffset;
    float Opacity, Cutoff;
    U32 Slot, Masked;
};
static_assert(sizeof(FVertex) == 16 && offsetof(FVertex, UV) == 12);
static_assert(sizeof(FCluster) == 48 && offsetof(FCluster, FirstIndex) == 12
              && offsetof(FCluster, IndexCount) == 28 && offsetof(FCluster, MaterialRow) == 32);
static_assert(sizeof(FMaterial) == 32 && offsetof(FMaterial, Opacity) == 16 && offsetof(FMaterial, Slot) == 24);

// Interleave 10 bits per axis. Keep the original triangle number in the
// low word to make ties deterministic even on perfectly planar geometry.
constexpr auto Spread = []
{
    std::array<U32,1024> Codes{};
    for (U32 I = 0; I < Codes.size(); ++I)
        for (unsigned Bit = 0; Bit < 10; ++Bit)
            Codes[I] |= ((I >> Bit) & 1u) << (3 * Bit);
    return Codes;
}();

struct FGeometry
{
    std::vector<FVertex> Vertices;
    std::vector<U32> Indices;
    std::vector<FCluster> Clusters;
    std::vector<FMaterial> Materials;
    std::vector<FSurfaceImage> Textures;
};

class FBuilder
{
public:
    FBuilder(const FScene& Source, std::span<const FSurface> Rows, const FRHICapabilities& Limits, FGeometry& Result)
        : Scene(Source), Surfaces(Rows), Caps(Limits), Out(Result) {}

    bool Build(U32 Mask, std::span<const FNanoSection> Sections, std::string& Error)
    {
        const auto Fail = [&](const char* Reason) { Error = Reason; return false; };
        if (!Mask || std::ranges::none_of(Scene.Candidates,
                [Mask](const auto& C) { return (C.VisibilityMask & Mask) != 0; }))
            return Sections.empty() || Fail("No selected shadow candidate for NanoMesh");
        if (Scene.bRequiresVirtualCut) return Fail("A shadow caster cannot use an unresolved virtual cut");
        if (Surfaces.size() > UINT32_MAX || Scene.Candidates.size() > UINT32_MAX
            || Scene.VertexDomains.size() != Scene.Vertices.size()
            || Scene.QuantizationBounds.size() > std::size_t{UINT16_MAX} + 1
            || !std::ranges::equal(Scene.Materials, Surfaces, {}, std::identity{}, &FSurface::Material))
            return Fail("Invalid shadow caster surface or quantization table");

        std::unordered_map<U32,const FNanoMeshAsset*> Hierarchies;
        for (const auto& Section : Sections)
        {
            if (Section.Candidate >= Scene.Candidates.size() || !Section.Asset || !Section.Asset->IsValid()
                || !Hierarchies.emplace(Section.Candidate,Section.Asset).second)
                return Fail("Invalid or duplicate NanoMesh shadow section");
            const auto& C = Scene.Candidates[Section.Candidate];
            if (!(C.VisibilityMask & Mask) || C.Draw.MaterialIndex >= Surfaces.size()
                || Surfaces[C.Draw.MaterialIndex].Blend == ESurfaceBlend::Translucent
                || C.Center[3] != -1 || C.HalfSize[3] != MaxFloat)
                return Fail("NanoMesh shadows require a selected rigid section without other LODs");
        }
        struct FSelection { const FCandidate* Draw; const FNanoMeshAsset* Asset; };
        std::vector<FSelection> Selected;
        // Every selected object supplies one complete, fine-to-coarse
        // sequence. Several material sections can share the same window.
        std::unordered_map<U32,const FCandidate*> Last;
        std::size_t Count = 0;
        RowsBySurface.assign(Surfaces.size(), UINT32_MAX);
        for (std::size_t I = 0; I < Scene.Candidates.size(); ++I)
        {
            const auto& C = Scene.Candidates[I];
            if (!(C.VisibilityMask & Mask)) continue;
            if (C.Batch >= Scene.Batches.size()) return Fail("Invalid shadow caster batch");
            const auto& Batch = Scene.Batches[C.Batch];
            if (Batch.Geometry != EGeometry::Rigid) return Fail("Selected shadow caster requires a rigid mesh");
            if (I < Batch.First || I - Batch.First >= Batch.Count || C.Draw.MaterialIndex >= Surfaces.size()
                || !std::isfinite(C.Center[3]) || !std::isfinite(C.HalfSize[3]) || C.HalfSize[3] <= C.Center[3])
                return Fail("Invalid shadow caster batch range, material or LOD interval");
            if (C.Draw.ObjectIndex >= Scene.Objects.size()
                || !(C.Center[3] == -1 || C.Center[3] > 0) || !(C.HalfSize[3] > 0))
                return Fail("Invalid shadow object or LOD boundary");
            auto& Previous = Last[C.Draw.ObjectIndex];
            if (!Previous)
            {
                if (C.HalfSize[3] != MaxFloat) return Fail("Missing finest shadow LOD");
            }
            else
            {
                const bool Same = C.Center[3] == Previous->Center[3];
                if (C.HalfSize[3] != (Same ? Previous->HalfSize[3] : Previous->Center[3]))
                    return Fail("Shadow LOD windows must be ordered and continuous");
                for (unsigned K = 0; K < 3; ++K)
                    if (C.HalfSize[K] != Previous->HalfSize[K])
                        return Fail("Shadow LOD windows must share a projection scale");
            }
            Previous = &C;
            if (Surfaces[C.Draw.MaterialIndex].Blend == ESurfaceBlend::Translucent) continue;
            if (!Material(C.Draw.MaterialIndex)) return Fail("Invalid shadow caster material or mask texture binding");
            if (!C.IndexCount || C.IndexCount % 3
                || C.Draw.VertexOffset >= Scene.Vertices.size()
                || C.Draw.IndexOffset >= Scene.Indices.size() || C.IndexCount > Scene.Indices.size() - C.Draw.IndexOffset)
                return Fail("Invalid shadow caster object or geometry range");
            const auto It = Hierarchies.find(static_cast<U32>(I));
            const auto* Asset = It == Hierarchies.end() ? nullptr : It->second;
            const auto Size = Asset ? Asset->Indices.size() : C.IndexCount;
            if (Size > UINT32_MAX - Count) return Fail("Shadow index range overflow");
            Count += Size;
            Selected.push_back({&C,Asset});
        }
        for (const auto& Entry : Last)
            if (Entry.second->Center[3] != -1) return Fail("Missing coarsest shadow LOD");
        if (!Count) return true;
        const auto Limit = Caps.MaxStorageBufferRange;
        const auto VertexLimit = std::min<U64>(Limit / sizeof(FVertex), UINT32_MAX / 4u);
        if (!VertexLimit || Out.Materials.size() > Limit / sizeof(FMaterial)
            || Out.Materials.size() > UINT32_MAX / 8u || Selected.size() > Limit / sizeof(FCluster))
            return Fail("Shadow caster tables exceed device limits");

        Remap.assign(Scene.Vertices.size(), UINT32_MAX);
        Out.Vertices.reserve(std::min({Count, Scene.Vertices.size(), static_cast<std::size_t>(VertexLimit)}));
        Out.Indices.reserve(Count);
        Out.Clusters.reserve(Selected.size() + Count / (3 * MaxTriangles));
        for (const auto& [C, Asset] : Selected)
        {
            if (Asset)
            {
                if (!NanoSection(*C,*Asset,VertexLimit))
                    return Fail("Invalid NanoMesh shadow hierarchy, vertex or device limit");
            }
            else if (!Section(*C, VertexLimit))
                return Fail("Invalid shadow caster vertex, transform, index or storage range");
            if (Out.Clusters.size() > Limit / sizeof(FCluster) || Out.Clusters.size() > UINT32_MAX / 12u)
                return Fail("Shadow caster cluster table exceeds device limits");
        }
        return true;
    }

private:
    bool Material(U32 Id)
    {
        auto& Row = RowsBySurface[Id];
        if (Row != UINT32_MAX) return true;
        const auto& S = Surfaces[Id];
        if (!S.Material.IsValid() || S.Blend > ESurfaceBlend::Masked || !std::isfinite(S.Color.W)
            || !S.UVScaleOffset.IsFinite() || !(S.AlphaCutoff >= 0 && S.AlphaCutoff <= 1)) return false;
        const bool Masked = S.Blend == ESurfaceBlend::Masked;
        if (Masked && !RegisterImage(S.Albedo)) return false;
        const auto& V = S.UVScaleOffset;
        Row = static_cast<U32>(Out.Materials.size());
        Out.Materials.push_back({{V.X,V.Y,V.Z,V.W}, S.Color.W, S.AlphaCutoff,
            Masked ? S.Albedo.BindlessIndex : KInvalidBindlessIndex, Masked ? 1u : 0u});
        return true;
    }

    bool RegisterImage(const FSurfaceImage& Image)
    {
        const auto Slot = Image.BindlessIndex;
        if (!Image.Texture.IsValid())
            return Image.Texture == FRHITextureHandle{} && Slot == KInvalidBindlessIndex;
        const auto& D = Image.Desc;
        if (!Caps.bBindless || Slot >= Caps.MaxBindlessTextures || Slot > FMaterialTextureRef::KSlotMask
            || !D.Width || !D.Height || !D.MipLevels || D.Depth != 1 || D.ArrayLayers != 1 || !D.HasValidUsage()
            || D.Dimension != ERHITextureDimension::Texture2D || D.SampleCount != ERHISampleCount::Count1
            || !HasFlag(D.Usage, ERHITextureUsage::Sampled) || D.Format == ERHIFormat::Unknown
            || IsDepthFormat(D.Format) || IsIntegerColorFormat(D.Format)) return false;
        const auto [Binding, NewSlot] = Slots.emplace(Slot, Image.Texture);
        if (!NewSlot && Binding->second != Image.Texture) return false;
        const auto [It, NewImage] = Images.emplace(Image.Texture.Index, Out.Textures.size());
        if (!NewImage)
        {
            const auto& Other = Out.Textures[It->second];
            return Other.Texture == Image.Texture && Other.Desc.Format == D.Format && Other.Desc.Width == D.Width
                && Other.Desc.Height == D.Height && Other.Desc.MipLevels == D.MipLevels && Other.Desc.Usage == D.Usage;
        }
        Out.Textures.push_back(Image);
        Out.Textures.back().Desc.DebugName = "GPUDriven.ShadowAlpha";
        return true;
    }

    bool Vertex(std::size_t Source, const FShaderMatrix4& M)
    {
        const auto Domain = Scene.VertexDomains[Source];
        if (Domain >= Scene.QuantizationBounds.size()) return false;
        const auto& Box = Scene.QuantizationBounds[Domain];
        FQuantizedPosition Position;
        FQuantizedNormal Normal;
        FQuantizedUV UV;
        if (!QuantizeVertex(Scene.Vertices[Source], Box, Position, Normal, UV)) return false;
        Remap[Source] = static_cast<U32>(Out.Vertices.size());
        return AppendVertex(DecodeQuantizedPosition(Position,Box),UV,M);
    }

    bool AppendVertex(const FShaderFloat3& P, FQuantizedUV UV, const FShaderMatrix4& M)
    {
        FVertex V{};
        for (unsigned K = 0; K < 3; ++K)
        {
            const float X = M[K]*P[0] + M[K+4]*P[1] + M[K+8]*P[2] + M[K+12];
            if (!std::isfinite(X)) return false;
            V.Position[K] = X;
        }
        V.UV = U32{UV.X} | (U32{UV.Y} << 16);
        Out.Vertices.push_back(V);
        return true;
    }

    // A hard cut must never select just some children of a replacement.
    // All members on each side share one threshold. Level and strict
    // monotonicity also exclude cycles, even for a packed, page-ordered DAG.
    static bool Complete(const FNanoMeshAsset& A)
    {
        struct FLink { float Error = 0; U32 Level = 0, Sides = 0; };
        std::vector<FLink> Links;
        auto Join = [&](U32 Group, float Error, U32 Level, U32 Side)
        {
            if (Group >= A.Clusters.size()) return false;
            if (Group >= Links.size()) Links.resize(std::size_t(Group)+1);
            auto& L = Links[Group];
            if (L.Sides && (Error != L.Error || Level != L.Level)) return false;
            L = {Error,Level,L.Sides|Side};
            return true;
        };
        std::size_t Offset = 0;
        for (const auto& C : A.Clusters)
        {
            if (C.VertexOffset || C.FirstIndex != Offset || !C.IndexCount || C.IndexCount%3
                || C.IndexCount>3u*KNanoMeshMaxClusterTriangles || C.IndexCount>A.Indices.size()-Offset
                || C.LodLevel>=KNanoMeshMaxLodLevels || !(C.SelfError>=0 && C.ParentError>C.SelfError)
                || C.ParentError>KNanoMeshRootParentError) return false;
            Offset += C.IndexCount;
            if (C.GroupId == KNanoMeshInvalidGroup)
            {
                if (C.ParentError != KNanoMeshRootParentError) return false;
            }
            else if (!Join(C.GroupId,C.ParentError,C.LodLevel,1)) return false;
            if (C.LodLevel==0)
            {
                if (C.SelfError!=0 || C.GeneratingGroupId!=KNanoMeshInvalidGroup) return false;
            }
            else if (!Join(C.GeneratingGroupId,C.SelfError,C.LodLevel-1,2)) return false;
        }
        return Offset == A.Indices.size() && std::ranges::all_of(Links,[](const FLink& L){return L.Sides==3;});
    }

    bool NanoSection(const FCandidate& C, const FNanoMeshAsset& A, U64 VertexLimit)
    {
        const auto& Draw = C.Draw;
        const auto& M = Scene.Objects[Draw.ObjectIndex].World;
        const auto Domain = Scene.VertexDomains[Draw.VertexOffset];
        if (M[3]!=0 || M[7]!=0 || M[11]!=0 || M[15]!=1 || Domain>=Scene.QuantizationBounds.size()
            || A.Positions.empty() || A.Positions.size()>UINT32_MAX
            || (!A.UV0.empty() && A.UV0.size()!=A.Positions.size())
            || (A.UV0.empty() && Surfaces[Draw.MaterialIndex].Blend==ESurfaceBlend::Masked)
            || !Complete(A)) return false;
        FQuantizedBounds Box = Scene.QuantizationBounds[Domain];
        if (!A.Pages.empty() && !Private::NanoBounds(A,Box)) return false;
        for (unsigned K=0; K<3; ++K)
            if (!std::isfinite(Box.Min[K]) || !(Box.Extent[K]>=0)
                || double(Box.Min[K])+Box.Extent[K]>MaxFloat) return false;

        FMat4 Model;
        std::ranges::copy(M,Model.M);
        const double Scale = NanoMeshInstanceScale(Model);
        if (!(Scale>0 && std::isfinite(Scale))) return false;
        std::vector<U32> Local(A.Positions.size(),UINT32_MAX);
        for (const auto& Src : A.Clusters)
        {
            auto& Cluster = Out.Clusters.emplace_back();
            Cluster.MaterialRow = RowsBySurface[Draw.MaterialIndex];
            Cluster.FirstIndex = static_cast<U32>(Out.Indices.size());
            Cluster.IndexCount = Src.IndexCount;
            Cluster.SelfError = static_cast<float>(Src.SelfError*Scale);
            if (!std::isfinite(Cluster.SelfError) || (Src.SelfError>0 && !Cluster.SelfError)) return false;
            if (Src.GroupId != KNanoMeshInvalidGroup)
            {
                Cluster.ParentError = static_cast<float>(Src.ParentError*Scale);
                if (!std::isfinite(Cluster.ParentError) || Cluster.ParentError<=Cluster.SelfError) return false;
            }
            for (const auto I : std::span(A.Indices).subspan(Src.FirstIndex,Src.IndexCount))
            {
                if (I>=Local.size()) return false;
                if (Local[I]==UINT32_MAX)
                {
                    if (Out.Vertices.size()>=VertexLimit) return false;
                    const auto& V=A.Positions[I];
                    if (!V.IsFinite()) return false;
                    FShaderFloat3 Position{V.X,V.Y,V.Z};
                    // Snap shared positions to the main mesh grid. Simplified
                    // silhouettes can extend outside the original domain.
                    FQuantizedPosition Q;
                    if (QuantizePosition(Position,Box,Q)) Position=DecodeQuantizedPosition(Q,Box);
                    else if (!A.Pages.empty()) return false;
                    FQuantizedUV UV{};
                    if (!A.UV0.empty() && (!QuantizedVertexDetail::EncodeHalf(A.UV0[I].X,UV.X)
                                        || !QuantizedVertexDetail::EncodeHalf(A.UV0[I].Y,UV.Y))) return false;
                    Local[I]=static_cast<U32>(Out.Vertices.size());
                    if (!AppendVertex(Position,UV,M)) return false;
                }
                Out.Indices.push_back(Local[I]);
                Cluster.Include(Out.Vertices[Local[I]].Position);
            }
            Expand(Cluster);
        }
        return true;
    }

    // An authored screen hint is a fraction of a reference view. Convert
    // every window of the object with the same diameter, so the intervals
    // meet exactly even when neighbouring LODs have different sections.
    static bool Window(const FCandidate& C, float& Min, float& Max)
    {
        Min = Max = 0;
        if (C.Center[3] == -1 && C.HalfSize[3] == MaxFloat) return true;
        const auto& H = C.HalfSize;
        const double Width = std::hypot(double(H[0]),H[1],H[2]) * (2./1024.);
        if (!(Width > 0 && std::isfinite(Width)) || !(H[3]>0)
            || !(C.Center[3] == -1 || C.Center[3] > 0)) return false;
        if (H[3] != MaxFloat) Min = static_cast<float>(Width / H[3]);
        if (C.Center[3] > 0) Max = static_cast<float>(Width / C.Center[3]);
        return std::isfinite(Min) && std::isfinite(Max) && (H[3]==MaxFloat || Min>0)
            && (C.Center[3]==-1 || Max>Min);
    }

    bool Section(const FCandidate& C, U64 VertexLimit)
    {
        float Min, Max;
        if (!Window(C,Min,Max)) return false;
        const auto& Draw = C.Draw;
        const auto& M = Scene.Objects[Draw.ObjectIndex].World;
        if (Object != Draw.ObjectIndex)
        {
            if (M[3] != 0 || M[7] != 0 || M[11] != 0 || M[15] != 1) return false;
            Object = Draw.ObjectIndex;
            FirstVertex = static_cast<U32>(Out.Vertices.size());
        }
        const auto Source = std::span(Scene.Indices).subspan(Draw.IndexOffset,C.IndexCount);
        const auto Base = std::size_t{Draw.VertexOffset};
        const auto Available = Scene.Vertices.size() - Base;
        FCluster Bounds;
        for (const auto I : Source)
        {
            if (I >= Available) return false;
            const auto Id = Base + I;
            if (Remap[Id] == UINT32_MAX || Remap[Id] < FirstVertex)
                if (Out.Vertices.size() >= VertexLimit || !Vertex(Id,M)) return false;
            Bounds.Include(Out.Vertices[Remap[Id]].Position);
        }
        const U32 Triangles = C.IndexCount / 3u;
        const auto Index = [&](U32 Corner) { return Remap[Base + Source[Corner]]; };
        const bool Sort = Triangles > MaxTriangles;
        if (Sort)
        {
            Order.resize(Triangles);
            std::array<double,3> Scale{};
            for (unsigned K = 0; K < 3; ++K)
                if (Bounds.Min[K] != Bounds.Max[K])
                    Scale[K] = 1023. / (double(Bounds.Max[K]) - Bounds.Min[K]);
            for (U32 T = 0; T < Triangles; ++T)
            {
                const auto& A = Out.Vertices[Index(3*T)].Position;
                const auto& B = Out.Vertices[Index(3*T+1)].Position;
                const auto& D = Out.Vertices[Index(3*T+2)].Position;
                U32 Key = 0;
                for (unsigned K = 0; K < 3; ++K)
                {
                    const auto Center = (double(A[K]) + B[K] + D[K]) / 3.;
                    const auto Grid = static_cast<U32>((Center - Bounds.Min[K]) * Scale[K] + .5);
                    Key |= Spread[std::min(Grid,1023u)] << K;
                }
                Order[T] = (U64{Key} << 32) | T;
            }
            std::ranges::sort(Order);
        }
        U32 First = 0;
        while (First < Triangles)
        {
            U32 End = std::min(Triangles,First+MaxTriangles);
            // Don't bridge a Morton discontinuity between distant octants.
            if (Sort && End < Triangles)
            {
                const auto Bit = std::bit_floor((Order[First] ^ Order[End-1]) >> 32);
                if (Bit)
                {
                    const auto Boundary = Order[End-1] & ~((Bit << 32)-1);
                    const auto Next = std::lower_bound(Order.begin()+First,Order.begin()+End,Boundary);
                    End = static_cast<U32>(Next-Order.begin());
                }
            }
            auto& Cluster = Out.Clusters.emplace_back();
            Cluster.MaterialRow = RowsBySurface[Draw.MaterialIndex];
            Cluster.FirstIndex = static_cast<U32>(Out.Indices.size());
            Cluster.SelfError = Min;
            Cluster.ParentError = Max;
            Cluster.IndexCount = (End-First)*3;
            for (U32 T = First; T < End; ++T)
            {
                const U32 Corner = (Sort ? static_cast<U32>(Order[T]) : T) * 3u;
                for (unsigned I = 0; I < 3; ++I)
                {
                    const auto Id = Index(Corner+I);
                    Out.Indices.push_back(Id);
                    Cluster.Include(Out.Vertices[Id].Position);
                }
            }
            Expand(Cluster);
            First = End;
        }
        return true;
    }

    // Bounds enclose the exact uploaded world float positions, including
    // planar and mirrored meshes. Expand by one representable step.
    static void Expand(FCluster& Cluster)
    {
        for (unsigned K = 0; K < 3; ++K)
        {
            Cluster.Min[K] = std::nextafter(Cluster.Min[K], -MaxFloat);
            Cluster.Max[K] = std::nextafter(Cluster.Max[K], MaxFloat);
        }
    }

    const FScene& Scene;
    std::span<const FSurface> Surfaces;
    const FRHICapabilities& Caps;
    FGeometry& Out;
    std::unordered_map<U32, FRHITextureHandle> Slots;
    std::unordered_map<U32, std::size_t> Images;
    std::vector<U32> RowsBySurface, Remap;
    std::vector<U64> Order;
    U32 Object = UINT32_MAX, FirstVertex = 0;
};

class FShadowCasters final : public IShadowCasters
{
public:
    explicit FShadowCasters(IRHIResources& Device) : RHI(Device) {}
    ~FShadowCasters() override
    {
        std::array<FRHIBufferHandle,4> Handles{};
        std::size_t Count = 0;
        for (const auto& B : Buffers)
            if (B.Handle.IsValid()) Handles[Count++] = B.Handle;
        if (Count) RHI.DestroyResources({},std::span(Handles).first(Count));
    }

    void OnDeviceFault() noexcept override
    {
        Buffers = {};
        Transfer.OnDeviceFault();
        Pins.OnDeviceFault();
        Textures.clear();
        Lost = true;
    }

    bool Upload(FGeometry& Source)
    {
        if (Source.Clusters.empty()) return true;
        std::vector<FRHIHostBufferWrite> Writes;
        const auto Prepare = [&](unsigned I, std::string_view Name, U Usage, const auto& Data)
        {
            const auto Bytes = std::as_bytes(std::span(Data));
            auto& B = Buffers[I];
            B.Desc = {Bytes.size(), Usage | U::TransferDst, ERHIMemoryUsage::GpuOnly, Name};
            B.Handle = RHI.CreateBuffer(B.Desc);
            Writes.push_back({B.Handle, Bytes});
            return B.Handle.IsValid();
        };
        if (!Prepare(0,"GPUDriven.ShadowVertices", U::Storage, Source.Vertices)
            || !Prepare(1,"GPUDriven.ShadowIndices", U::Index, Source.Indices)
            || !Prepare(2,"GPUDriven.ShadowClusters", U::Storage, Source.Clusters)
            || !Prepare(3,"GPUDriven.ShadowMaterials", U::Storage, Source.Materials)) return false;
        const std::array Targets{&Buffers[0],&Buffers[1],&Buffers[2],&Buffers[3]};
        if (!Transfer.Prepare(RHI,Targets,Writes)) return false;
        Textures = std::move(Source.Textures);
        return Writes.empty();
    }

    void Observe(const FRDGExecution& Execution) const noexcept override
    {
        Transfer.Observe(Execution);
    }

    bool Import(FRDGGraphView& Graph, VirtualShadow::FPageGeometry& Out) const override
    {
        if (Lost || !Graph.IsValid()) return false;
        VirtualShadow::FPageGeometry Next{};
        if (Buffers[0].Handle.IsValid())
        {
            std::uint64_t Bytes = 0, Ranges = 0;
            if (!Transfer.Record(Graph,Pins,"GPUDriven.UploadShadowGeometry",Bytes,Ranges)) return false;
            Next.Vertices = Buffers[0].Import(Graph);
            Next.Indices = Buffers[1].Import(Graph, ERHIBufferState::IndexInput);
            Next.Clusters = Buffers[2].Import(Graph);
            Next.Materials = Buffers[3].Import(Graph);
            if (!Next.Vertices.IsValid() || !Next.Indices.IsValid()
                || !Next.Clusters.IsValid() || !Next.Materials.IsValid()) return false;
            Next.VertexCount = static_cast<U32>(Buffers[0].Desc.SizeBytes / sizeof(FVertex));
            Next.IndexCount = static_cast<U32>(Buffers[1].Desc.SizeBytes / sizeof(U32));
            Next.ClusterCount = static_cast<U32>(Buffers[2].Desc.SizeBytes / sizeof(FCluster));
            Next.MaterialCount = static_cast<U32>(Buffers[3].Desc.SizeBytes / sizeof(FMaterial));
        }
        if (!Textures.empty())
        {
            std::vector<FRDGTextureHandle> Handles;
            Handles.reserve(Textures.size());
            for (const auto& Image : Textures)
            {
                const auto H = Graph.ImportExternalTexture(Image.Desc.DebugName, Image.Texture, Image.Desc);
                if (!H.IsValid()) return false;
                Handles.push_back(H);
            }
            const auto* Rows = Graph.AllocObject<std::vector<FRDGTextureHandle>>(std::move(Handles));
            if (!Rows) return false;
            Next.Textures = *Rows;
        }
        Out = Next;
        return true;
    }

private:
    bool Lost = false;
    IRHIResources& RHI;
    std::array<Private::FBuffer,4> Buffers{};
    mutable Private::FGeometryPins Pins;
    mutable Private::FGeometryUpload Transfer;
    std::vector<FSurfaceImage> Textures;
};
} // namespace

std::unique_ptr<IShadowCasters> CreateShadowCasters(IRHIResources& Device, const FScene& Scene,
    std::span<const FSurface> Surfaces, std::uint32_t Mask, std::string& Error,
    std::span<const FNanoSection> Sections)
{
    Error.clear();
    if (!Device.IsInitialized())
    {
        Error = "Shadow caster creation requires an initialized device";
        return {};
    }
    FGeometry Geometry;
    if (!FBuilder(Scene,Surfaces,Device.GetCapabilities(),Geometry).Build(Mask,Sections,Error)) return {};
    auto Casters = std::make_unique<FShadowCasters>(Device);
    if (!Casters->Upload(Geometry))
    {
        Error = "Shadow caster device buffer creation or staging failed";
        return {};
    }
    return Casters;
}
} // namespace Maho::GPUDriven
