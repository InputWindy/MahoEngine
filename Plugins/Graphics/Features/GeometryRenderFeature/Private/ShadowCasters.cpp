// Spatial ordering adapted from Maho2 NanoMesh (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <GPUDriven/ShadowCasters.h>
#include <GPUDriven/NanoChannels.h>
#include <NanoMesh/NanoMeshHierarchy.h>
#include "NanoMeshDomain.h"
#include "ShadowSections.h"
#include <atomic>
#include "ShadowBuffers.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <tuple>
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
    U32 Slot, Flags;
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
    U32 ClusterGroups = 0;
    FMaterialSilhouettes Silhouettes;
    bool Programmed = false;
    std::unordered_map<U32, FRHITextureHandle> Slots;
    Private::FShadowInputs Inputs;
    std::vector<VirtualShadow::FBounds> AnimatedBounds;
};

// Projecting a single dirty page should not visit every caster. Spatially
// group immutable cluster records once per publication. Vertex/index streams
// and all material and replacement-group references stay unchanged.
bool GroupClusters(FGeometry& Out, U64 Limit)
{
    auto& Rows = Out.Clusters;
    const auto Count = static_cast<U32>(Rows.size());
    const auto Groups = (Count+63u)/64u;
    if (Count+Groups > Limit/sizeof(FCluster) || Count+Groups > UINT32_MAX/12u) return false;
    FCluster Bounds;
    for (const auto& Row : Rows)
    {
        Bounds.Include(Row.Min);
        Bounds.Include(Row.Max);
    }
    std::array<double,3> Scale{};
    for (unsigned K=0; K<3; ++K)
        if (Bounds.Min[K] != Bounds.Max[K]) Scale[K] = 1023. / (double(Bounds.Max[K])-Bounds.Min[K]);
    for (auto& Row : Rows)
    {
        U32 Key = 0;
        for (unsigned K=0; K<3; ++K)
        {
            const auto Center = (double(Row.Min[K])+Row.Max[K])*.5;
            const auto Grid = static_cast<U32>((Center - Bounds.Min[K])*Scale[K] + .5);
            Key |= Spread[std::min(Grid,1023u)] << K;
        }
        Row.Reserved = Key;
    }
    std::ranges::sort(Rows,[](const FCluster& A, const FCluster& B)
    {
        return A.Reserved == B.Reserved ? A.FirstIndex < B.FirstIndex : A.Reserved < B.Reserved;
    });
    Rows.resize(Count+Groups);
    for (U32 G=0; G<Groups; ++G)
    {
        auto& Group = Rows[Count+G];
        Group.SelfError = MaxFloat;
        bool Unbounded = false;
        for (U32 I=64u*G; I<std::min(Count,64u*(G+1u)); ++I)
        {
            auto& Member = Rows[I];
            Member.Reserved = 0;
            Group.Include(Member.Min);
            Group.Include(Member.Max);
            Group.SelfError = std::min(Group.SelfError,Member.SelfError);
            Group.ParentError = std::max(Group.ParentError,Member.ParentError);
            Unbounded |= Member.ParentError == 0;
        }
        if (Unbounded) Group.ParentError = 0;
    }
    Out.ClusterGroups = Groups;
    return true;
}

class FBuilder
{
public:
    FBuilder(const FShadowScene& Input, const FRHICapabilities& Limits, FGeometry& Result)
        : Scene(Input.Scene), Surfaces(Input.Surfaces), Caps(Limits), Out(Result),
          Images{Limits, Result.Textures, {}, {}}, Remap(Input) {}

    bool Build(const FShadowScene& Input, std::span<const FNanoSection> Sections, U32 MinSpatialClusters,
               std::string& Error)
    {
        const auto Fail = [&](const char* Reason) { Error = Reason; return false; };
        std::vector<Private::FShadowSection> Selected;
        if (!Private::SelectShadowSections(Input,Selected,Error)) return false;
        Out.Silhouettes = CollectSilhouettes(Surfaces);
        if (!Out.Silhouettes.IsValid()) return Fail("Invalid shadow silhouette expression");
        // An animated receiver elsewhere in the scene does not turn this
        // packet into a programmable one. Avoid allocating its columns.
        if (!Out.Silhouettes.Programs.empty() && std::ranges::any_of(Selected, [&](const auto& S)
        {
            const auto& Surface = Surfaces[S.Candidate->Draw.MaterialIndex];
            return S.Programmed && !Private::ConstantHole(Surface);
        }))
        {
            Out.Programmed = true;
            Out.Inputs.Layout = Shadow::FSilhouetteLayout(Out.Silhouettes);
        }
        std::unordered_map<U32,const FNanoSection*> Hierarchies;
        // Bind against the source scene once. Selection may omit any number
        // of valid bindings due to layers, render intent or material coverage.
        for (const auto& Section : Sections)
        {
            if (Section.Candidate >= Scene.Candidates.size() || !Section.Asset || !Section.Asset->IsValid()
                || !Hierarchies.emplace(Section.Candidate,&Section).second)
                return Fail("Invalid or duplicate NanoMesh shadow section");
            const auto& C = Scene.Candidates[Section.Candidate];
            if (!C.Intent.IsValid() || C.Batch >= Scene.Batches.size() || C.Draw.MaterialIndex >= Surfaces.size()
                || C.Draw.ObjectIndex >= Scene.Objects.size() || C.Draw.VertexOffset >= Scene.Vertices.size()
                || C.Center[3] != -1 || C.HalfSize[3] != MaxFloat)
                return Fail("Invalid NanoMesh shadow anchor or authored LOD");
            const auto& Batch = Scene.Batches[C.Batch];
            if (Batch.Geometry != EGeometry::Rigid || Section.Candidate < Batch.First
                || Section.Candidate - Batch.First >= Batch.Count)
                return Fail("NanoMesh shadows require a rigid section belonging to its batch");
        }
        std::size_t Count = 0, Casting = 0, ProgramIndices = 0;
        RowsBySurface.assign(Surfaces.size(), {UINT32_MAX, UINT32_MAX});
        for (const auto& S : Selected)
        {
            const auto& C = *S.Candidate;
            std::size_t Size = C.IndexCount;
            if (!Hierarchies.empty())
            {
                const auto It = Hierarchies.find(static_cast<U32>(&C - Scene.Candidates.data()));
                if (It != Hierarchies.end()) Size = It->second->Asset->Indices.size();
            }
            if (Private::ConstantHole(Surfaces[C.Draw.MaterialIndex])) continue;
            if (!Material(C.Draw.MaterialIndex, S.Programmed)) return Fail("Invalid shadow caster material or mask texture binding");
            if (Size > UINT32_MAX - Count) return Fail("Shadow index range overflow");
            Count += Size;
            if (S.Programmed) ProgramIndices += Size;
            ++Casting;
        }
        if (!Count) return true;
        const auto Limit = Caps.MaxStorageBufferRange;
        const auto VertexLimit = std::min<U64>(Limit / sizeof(FVertex), UINT32_MAX / 4u);
        if (!VertexLimit || Out.Materials.size() > Limit / sizeof(FMaterial)
            || Out.Materials.size() > UINT32_MAX / 8u || Casting > Limit / sizeof(FCluster))
            return Fail("Shadow caster tables exceed device limits");
        const auto& Layout = Out.Inputs.Layout;
        const auto Budget = std::min<U64>(Limit / 4, UINT32_MAX) - Out.Materials.size()*8ull;
        if (!Layout.Fits(1, Out.Materials.size(), Budget))
            return Fail("Shadow silhouette data exceed device limits");
        auto PrefixLimit = VertexLimit;
        if (Layout.VertexWords())
        {
            PrefixLimit = std::min<U64>(VertexLimit, (Budget-Out.Inputs.Materials.size()) / Layout.VertexWords());
            const auto Reserve = std::min<U64>(PrefixLimit, Private::ShadowVertexReserve(Scene, ProgramIndices));
            Out.Inputs.Vertices.reserve(Reserve * Layout.VertexWords());
            // The cluster order may change again during spatial grouping.
            // Stable partition only the emission order, never existing IDs.
            if (ProgramIndices != Count)
                std::stable_partition(Selected.begin(), Selected.end(), [&](const auto& S)
                {
                    return S.Programmed;
                });
        }
        Out.Vertices.reserve(std::min(Private::ShadowVertexReserve(Scene, Count), static_cast<std::size_t>(VertexLimit)));
        Out.Indices.reserve(Count);
        Out.Clusters.reserve(Casting + Count / (3 * MaxTriangles));
        for (const auto& S : Selected)
        {
            const auto& Surface = Surfaces[S.Candidate->Draw.MaterialIndex];
            if (Private::ConstantHole(Surface)) continue;
            const auto MaxVertices = S.Programmed ? PrefixLimit : VertexLimit;
            const auto It = Hierarchies.empty() ? Hierarchies.end()
                : Hierarchies.find(static_cast<U32>(S.Candidate - Scene.Candidates.data()));
            if (It != Hierarchies.end())
            {
                if (!NanoSection(S,*It->second,MaxVertices))
                    return Fail("Invalid NanoMesh shadow hierarchy, vertex or device limit");
            }
            else if (!Section(S, MaxVertices))
                return Fail("Invalid shadow caster vertex, transform, index or storage range");
            if (Out.Clusters.size() > Limit / sizeof(FCluster) || Out.Clusters.size() > UINT32_MAX / 12u)
                return Fail("Shadow caster cluster table exceeds device limits");
        }
        const auto ClusterCount = Out.Clusters.size();
        if (MinSpatialClusters && Out.Clusters.size() >= MinSpatialClusters && !GroupClusters(Out,Limit))
            return Fail("Shadow caster spatial groups exceed device limits");
        if (Out.Programmed) GatherAnimatedBounds(ClusterCount);
        Out.Slots = std::move(Images.Slots);
        return true;
    }

private:
    // Use the spatial order once, at publication. Bound the retain shader's
    // test count per page even for a forest of independently animated leaves.
    void GatherAnimatedBounds(std::size_t Count)
    {
        // Trusted snippets cannot use a global clock. A substring match
        // can only overestimate this dependency (e.g. inside a comment).
        std::vector<std::array<bool,2>> ReadsTime(1);
        for (const auto& P : Out.Silhouettes.Programs)
        {
            const bool Coverage = P.Coverage.find("time") != std::string::npos;
            ReadsTime.push_back({Coverage || P.WorldPositionOffset.find("time") != std::string::npos, Coverage});
        }
        const auto Clusters = std::span(Out.Clusters).first(Count);
        const auto Animated = [&](const FCluster& C)
        {
            constexpr U32 Disable = VirtualShadow::FPageGeometry::DisableDisplacement;
            const auto Program = Out.Materials[C.MaterialRow & ~Disable].Flags >> 1u;
            return ReadsTime[Program][(C.MaterialRow & Disable) != 0];
        };
        const auto GroupSize = (std::ranges::count_if(Clusters, Animated) + 63) / 64;
        std::ptrdiff_t Remaining = 0;
        for (const auto& C : Clusters)
        {
            if (!Animated(C)) continue;
            if (!Remaining)
            {
                Out.AnimatedBounds.push_back({C.Min, C.Max});
                Remaining = GroupSize;
            }
            auto& Box = Out.AnimatedBounds.back();
            for (std::size_t K = 0; K < 3; ++K)
            {
                Box.Min[K] = std::min(Box.Min[K], C.Min[K]);
                Box.Max[K] = std::max(Box.Max[K], C.Max[K]);
            }
            --Remaining;
        }
    }

    U32 MaterialBinding(const Private::FShadowSection& S) const
    {
        const auto Row = RowsBySurface[S.Candidate->Draw.MaterialIndex][S.Programmed];
        return S.Programmed && S.DisableDisplacement ? Row | VirtualShadow::FPageGeometry::DisableDisplacement : Row;
    }

    bool Material(U32 Id, bool Programmed)
    {
        auto& Row = RowsBySurface[Id][Programmed];
        if (Row != UINT32_MAX) return true;
        const auto& S = Surfaces[Id];
        const bool Masked = S.Blend == ESurfaceBlend::Masked;
        U32 Image;
        if (Masked && S.Albedo.Texture.IsValid() && !Images.Add(S.Albedo, Image, true)) return false;
        if (!Out.Inputs.AddMaterial(S, Images, nullptr, Programmed)) return false;
        const auto Program = Programmed ? Out.Silhouettes.Find(S.Program.Silhouette) : 0u;
        if (Program == UINT32_MAX) return false;
        const auto& V = S.UVScaleOffset;
        Row = static_cast<U32>(Out.Materials.size());
        Out.Materials.push_back({{V.X,V.Y,V.Z,V.W}, S.Color.W, S.AlphaCutoff,
            Masked ? S.Albedo.BindlessIndex : KInvalidBindlessIndex, (Program << 1u) | U32(Masked)});
        return true;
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

    bool NanoSection(const Private::FShadowSection& S, const FNanoSection& Section, U64 VertexLimit)
    {
        const auto& C = *S.Candidate;
        const auto& A = *Section.Asset;
        const auto& Draw = C.Draw;
        const auto& M = Scene.Objects[Draw.ObjectIndex].World;
        const auto& Surface = Surfaces[Draw.MaterialIndex];
        const auto Domain = Scene.VertexDomains[Draw.VertexOffset];
        if (M[3]!=0 || M[7]!=0 || M[11]!=0 || M[15]!=1 || Domain>=Scene.QuantizationBounds.size()
            || A.Positions.empty() || A.Positions.size()>UINT32_MAX
            || (!A.UV0.empty() && A.UV0.size()!=A.Positions.size())
            || (A.UV0.empty() && (S.Programmed
                || (Surface.Blend == ESurfaceBlend::Masked && Surface.Albedo.Texture.IsValid())))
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
        FVertexChannelStore Channels;
        const bool Attributes = Out.Inputs.Layout.VertexWords() && S.Programmed;
        if (Attributes && !PackNanoChannels(A, Channels, 0, Section.ExtraChannels.get())) return false;
        std::vector<U32> Local(A.Positions.size(),UINT32_MAX);
        for (const auto& Src : A.Clusters)
        {
            auto& Cluster = Out.Clusters.emplace_back();
            Cluster.MaterialRow = MaterialBinding(S);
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
                    FShaderFloat2 Checked;
                    if (Surface.Blend == ESurfaceBlend::Masked && Surface.Albedo.Texture.IsValid()
                        && !Private::ShadowUV(Surface.UVScaleOffset, UV, Checked)) return false;
                    if (!AppendVertex(Position,UV,M) || (Attributes && !Out.Inputs.AddVertex(Channels, I))) return false;
                }
                Out.Indices.push_back(Local[I]);
                Cluster.Include(Out.Vertices[Local[I]].Position);
            }
            if (!Expand(Cluster, S.DisableDisplacement ? 0.f : Surface.Program.Silhouette.MaxDisplacement))
                return false;
        }
        return true;
    }

    bool Section(const Private::FShadowSection& S, U64 VertexLimit)
    {
        const auto& C = *S.Candidate;
        const auto& Draw = C.Draw;
        const auto Source = std::span(Scene.Indices).subspan(Draw.IndexOffset,C.IndexCount);
        const auto& Surface = Surfaces[Draw.MaterialIndex];
        const U32 Group = S.Programmed
            || (Surface.Blend == ESurfaceBlend::Masked && Surface.Albedo.Texture.IsValid())
            ? Draw.MaterialIndex : UINT32_MAX;
        const bool Attributes = Out.Inputs.Layout.VertexWords() && S.Programmed;
        if (!Remap.Map(C,Source,Group,Out.Vertices.size(),[&](const FShaderFloat3& P, FQuantizedUV UV, U32 Id)
        {
            if (Out.Vertices.size() >= VertexLimit) return false;
            FShaderFloat2 Checked;
            if (Surface.Blend == ESurfaceBlend::Masked && Surface.Albedo.Texture.IsValid()
                && !Private::ShadowUV(Surface.UVScaleOffset, UV, Checked)) return false;
            Out.Vertices.push_back({P, U32{UV.X} | (U32{UV.Y} << 16)});
            return !Attributes || Out.Inputs.AddVertex(Scene, C, Id);
        })) return false;
        const U32 Triangles = C.IndexCount / 3u;
        const auto Index = [&](U32 Corner) { return Remap[Source[Corner]]; };
        const bool Sort = Triangles > MaxTriangles;
        if (Sort)
        {
            FCluster Bounds;
            for (const auto I : Source) Bounds.Include(Out.Vertices[Remap[I]].Position);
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
            Cluster.MaterialRow = MaterialBinding(S);
            Cluster.FirstIndex = static_cast<U32>(Out.Indices.size());
            Cluster.SelfError = S.MinTexel;
            Cluster.ParentError = S.MaxTexel;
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
            if (!Expand(Cluster, S.DisableDisplacement ? 0.f : Surface.Program.Silhouette.MaxDisplacement))
                return false;
            First = End;
        }
        return true;
    }

    // Bounds enclose the exact uploaded world float positions, including
    // planar and mirrored meshes. Expand by one representable step.
    static bool Expand(FCluster& Cluster, float Displacement)
    {
        for (unsigned K = 0; K < 3; ++K)
        {
            const float Min = Cluster.Min[K] - Displacement, Max = Cluster.Max[K] + Displacement;
            if (!std::isfinite(Min) || !std::isfinite(Max)) return false;
            Cluster.Min[K] = std::nextafter(Min, -MaxFloat);
            Cluster.Max[K] = std::nextafter(Max, MaxFloat);
        }
        return true;
    }

    const FScene& Scene;
    std::span<const FSurface> Surfaces;
    const FRHICapabilities& Caps;
    FGeometry& Out;
    Private::FShadowImages Images;
    // Pure WPO materials can have both a static and an animated binding.
    // Programmed coverage shares one row even if only some instances move.
    std::vector<std::array<U32, 2>> RowsBySurface;
    std::vector<U64> Order;
    Private::FShadowRemap Remap;
};

class FShadowCasters final : public Shadow::IVirtualCasters
{
public:
    explicit FShadowCasters(IRHIResources& Device) : Buffers(Device)
    {
        // Keys belong to this producer. A live provider must never mix
        // independently allocated keys. Saturate at zero (no page reuse).
        static std::atomic<U64> Next{1};
        Revision = Next.load(std::memory_order_relaxed);
        while (Revision && !Next.compare_exchange_weak(Revision, Revision + 1, std::memory_order_relaxed)) {}
    }
    U64 CacheRevision() const noexcept override { return Revision; }
    bool Publish(FGeometry&& Geometry, FVirtualCasterHistory& History);
    void OnDeviceFault() noexcept override
    {
        Buffers.OnDeviceFault();
        Textures.clear();
    }
    bool Upload(FGeometry& Source, bool RetainInputs)
    {
        if (Source.Clusters.empty()) return true;
        Textures = std::move(Source.Textures);
        if (Source.Programmed)
        {
            if (RetainInputs) Silhouettes = Source.Silhouettes;
            else Silhouettes = std::move(Source.Silhouettes);
        }
        AnimatedBounds = std::move(Source.AnimatedBounds);
        ClusterGroups = Source.ClusterGroups;
        MaterialCount = static_cast<U32>(Source.Materials.size());
        auto Materials = std::as_bytes(std::span(Source.Materials));
        // Keep the old four streams, including a copy-free static path.
        // Extra material and vertex columns trail the fixed material rows.
        std::vector<U32> Packed;
        if (Source.Programmed && Source.Inputs.Layout.Extended())
        {
            const auto& Extra = Source.Inputs;
            if (const auto Stride = Extra.Layout.VertexWords())
                ProgramVertexCount = static_cast<U32>(Extra.Vertices.size() / Stride);
            Packed.reserve(MaterialCount*8ull + Extra.Materials.size() + Extra.Vertices.size());
            Packed.resize(MaterialCount*8ull);
            std::memcpy(Packed.data(), Materials.data(), Materials.size());
            Packed.insert(Packed.end(), Extra.Materials.begin(), Extra.Materials.end());
            Packed.insert(Packed.end(), Extra.Vertices.begin(), Extra.Vertices.end());
            Materials = std::as_bytes(std::span(Packed));
        }
        return Buffers.Upload({{
            {"GPUDriven.ShadowVertices", U::Storage, std::as_bytes(std::span(Source.Vertices))},
            {"GPUDriven.ShadowIndices", U::Index, std::as_bytes(std::span(Source.Indices))},
            {"GPUDriven.ShadowClusters", U::Storage, std::as_bytes(std::span(Source.Clusters))},
            {"GPUDriven.ShadowMaterials", U::Storage, Materials}
        }});
    }
    void OnSubmission(const FRDGExecution& Execution) const noexcept override
    {
        Buffers.Observe(Execution);
    }

    bool Import(FRDGGraphView& Graph, VirtualShadow::FPageGeometry& Out) const override
    {
        if (!Buffers.Record(Graph,"GPUDriven.UploadShadowGeometry")) return false;
        VirtualShadow::FPageGeometry Next{};
        if (Base) Next.Transition = {Base, Revision, Changes};
        if (Buffers[0].Handle.IsValid())
        {
            Next.Vertices = Buffers[0].Import(Graph);
            Next.Indices = Buffers[1].Import(Graph, ERHIBufferState::IndexInput);
            Next.Clusters = Buffers[2].Import(Graph);
            Next.Materials = Buffers[3].Import(Graph);
            if (!Next.Vertices.IsValid() || !Next.Indices.IsValid()
                || !Next.Clusters.IsValid() || !Next.Materials.IsValid()) return false;
            Next.VertexCount = static_cast<U32>(Buffers[0].Desc.SizeBytes / sizeof(FVertex));
            Next.IndexCount = static_cast<U32>(Buffers[1].Desc.SizeBytes / sizeof(U32));
            Next.ClusterGroupCount = ClusterGroups;
            Next.ClusterCount = static_cast<U32>(Buffers[2].Desc.SizeBytes / sizeof(FCluster)) - ClusterGroups;
            Next.MaterialCount = MaterialCount;
            if (!Silhouettes.Programs.empty())
            {
                Next.Silhouettes = &Silhouettes;
                Next.ProgramVertexCount = ProgramVertexCount;
                Next.AnimatedBounds = AnimatedBounds;
                Next.TimeInvariant = AnimatedBounds.empty();
            }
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
    U64 Revision = 0, Base = 0;
    std::vector<VirtualShadow::FBounds> Changes;
    U32 ClusterGroups = 0, MaterialCount = 0, ProgramVertexCount = 0;
    FMaterialSilhouettes Silhouettes;
    std::vector<VirtualShadow::FBounds> AnimatedBounds;
    Private::TShadowBuffers<4> Buffers;
    std::vector<FSurfaceImage> Textures;
};

// Reflection for the active silhouette stages only. Sparse field numbers
// must not make all preceding values, textures or vertex columns dependencies.
struct FReads
{
    std::vector<U32> Samples, Values, Attributes;
    bool BaseUV = false;

    bool Include(std::string_view Code, const Shadow::FSilhouetteLayout& Layout)
    {
        BaseUV |= Code.find("uv0") != std::string_view::npos;
        FMaterialInputUsage Used{};
        const auto& V = Layout.Vertex;
        bool Valid = true;
        const auto Column = [&](const std::vector<U32>& Stream, U32 Id, U32 Offset, U32 Words)
        {
            const auto It = std::ranges::lower_bound(Stream, Id);
            if (It == Stream.end() || *It != Id) { Valid = false; return; }
            const auto Start = Offset + Words * static_cast<U32>(It - Stream.begin());
            for (U32 I=0; I<Words; ++I) Attributes.push_back(Start + I);
        };
        return MaterialExpressionDetail::Check(Code, false, true, Used, [&](std::string_view Name, U32 Id)
        {
            if (Name == "SampleLevel") Samples.push_back(Id);
            else if (Name == "GetValue") Values.push_back(Layout.Inputs.Textures + 4 * Id);
            else if (Name == "GetUV")
            {
                if (Id) Column(V.UVs, Id, 0, 2);
                else BaseUV = true;
            }
            else if (Name == "GetColor") Column(V.Colors, Id, static_cast<U32>(2*V.UVs.size()), 4);
            else if (Name == "GetData") Column(V.Data, Id, static_cast<U32>(2*V.UVs.size()+4*V.Colors.size()), 4);
            else Valid = false;
        }) && Valid;
    }
};
} // namespace

// Immutable CPU-only comparison baseline. It does not point to a previous
// baseline. Publishing again is independent of frame slots and GPU retirement.
struct FVirtualCasterSnapshot
{
    U64 Revision = 0, ImageRevision = 0;
    FGeometry Data;
    std::vector<std::array<FReads,2>> Reads;

    bool Prepare()
    {
        if (Data.Programmed)
        {
            for (const auto& P : Data.Silhouettes.Programs)
            {
                auto& R = Reads.emplace_back();
                if (!R[1].Include(P.Coverage, Data.Inputs.Layout)) return false;
                R[0] = R[1];
                if (!R[0].Include(P.WorldPositionOffset, Data.Inputs.Layout)) return false;
            }
        }
        // Remove group records after upload. Neither spatial ordering nor
        // dense buffer offsets are persistent identities. Sorting by the
        // actual box finds old and new coverage even after compaction.
        Data.Clusters.resize(Data.Clusters.size() - Data.ClusterGroups);
        std::ranges::sort(Data.Clusters, [](const FCluster& A, const FCluster& B)
        {
            return std::tie(A.Min,A.Max,A.FirstIndex) < std::tie(B.Min,B.Max,B.FirstIndex);
        });
        return true;
    }

    bool Same(const FCluster& A, const FVirtualCasterSnapshot& Old, const FCluster& B, bool SameTable) const
    {
        if (A.SelfError != B.SelfError || A.ParentError != B.ParentError || A.IndexCount != B.IndexCount)
            return false;
        constexpr U32 Disable = VirtualShadow::FPageGeometry::DisableDisplacement;
        const auto Row = A.MaterialRow & ~Disable, Prior = B.MaterialRow & ~Disable;
        const auto& X = Data.Materials[Row];
        const auto& Y = Old.Data.Materials[Prior];
        if (X.Flags != Y.Flags || ((A.MaterialRow ^ B.MaterialRow) & Disable)) return false;
        const auto SameSlot = [&](U32 I, U32 J)
        {
            // Equal numeric slots or texture handles alone cannot detect
            // in-place texel edits, recycled handles and sampler changes.
            return ImageRevision && ImageRevision == Old.ImageRevision && I == J
                && Data.Slots.at(I) == Old.Data.Slots.at(J);
        };
        bool UV = false;
        if (X.Flags & 1u)
        {
            if (X.Slot != Y.Slot || std::memcmp(&X.Opacity,&Y.Opacity,2*sizeof(float))) return false;
            if (X.Slot != KInvalidBindlessIndex)
            {
                if (!SameSlot(X.Slot,Y.Slot) || X.UVScaleOffset != Y.UVScaleOffset) return false;
                UV = true;
            }
        }
        const auto& Curr = Data.Inputs;
        const auto& Prev = Old.Data.Inputs;
        const FReads* Use = nullptr;
        if (const auto Program = X.Flags >> 1u)
        {
            if (!SameTable) return false;
            Use = &Reads[Program-1][(A.MaterialRow & Disable) != 0];
            UV |= Use->BaseUV;
            const auto M = Curr.Layout.MaterialWords();
            for (const auto I : Use->Samples)
                if (!SameSlot(Curr.Materials[Row*M+I], Prev.Materials[Prior*M+I])) return false;
            for (const auto I : Use->Values)
                if (std::memcmp(&Curr.Materials[Row*M+I], &Prev.Materials[Prior*M+I], 4*sizeof(U32))) return false;
        }
        const auto Stride = Curr.Layout.VertexWords();
        for (U32 I=0; I<A.IndexCount; ++I)
        {
            const auto S = Data.Indices[A.FirstIndex + I], T = Old.Data.Indices[B.FirstIndex + I];
            // Signed zero and UV payloads can be inspected by a program.
            if (std::memcmp(&Data.Vertices[S], &Old.Data.Vertices[T], UV ? sizeof(FVertex) : sizeof(FShaderFloat3)))
                return false;
            if (Use)
                for (const auto K : Use->Attributes)
                    if (Curr.Vertices[S*Stride+K] != Prev.Vertices[T*Stride+K]) return false;
        }
        return true;
    }

    void Compare(const FVirtualCasterSnapshot& Old, std::vector<VirtualShadow::FBounds>& Edits) const
    {
        const bool SameTable = Data.Silhouettes == Old.Data.Silhouettes;
        const auto Include = [&](const FCluster& C)
        {
            if (Edits.empty() || Edits.back().Min != C.Min || Edits.back().Max != C.Max)
                Edits.push_back({C.Min,C.Max});
        };
        auto I = Data.Clusters.begin(), J = Old.Data.Clusters.begin();
        const auto End = Data.Clusters.end(), Last = Old.Data.Clusters.end();
        while (I != End && J != Last)
        {
            const auto A = std::tie(I->Min,I->Max), B = std::tie(J->Min,J->Max);
            if (A < B) Include(*I++);
            else if (B < A) Include(*J++);
            else
            {
                if (!Same(*I,Old,*J,SameTable)) Include(*I);
                ++I;
                ++J;
            }
        }
        while (I != End) Include(*I++);
        while (J != Last) Include(*J++);

        // Bound per-page GPU work for broad edits. Merging nearby boxes
        // can conservatively redraw neighbours but never loses a removal.
        constexpr std::size_t MaxEdits = 64;
        if (Edits.size() <= MaxEdits) return;
        const auto Width = (Edits.size()-1)/MaxEdits + 1;
        for (std::size_t K=0; K<Edits.size(); ++K)
        {
            auto& Box = Edits[K/Width];
            if (K%Width == 0) Box = Edits[K];
            else for (unsigned D=0; D<3; ++D)
            {
                Box.Min[D] = std::min(Box.Min[D], Edits[K].Min[D]);
                Box.Max[D] = std::max(Box.Max[D], Edits[K].Max[D]);
            }
        }
        Edits.resize((Edits.size()-1)/Width + 1);
        Edits.shrink_to_fit();
    }
};

namespace
{
bool FShadowCasters::Publish(FGeometry&& Geometry, FVirtualCasterHistory& History)
{
    auto Snapshot = std::make_shared<FVirtualCasterSnapshot>();
    Snapshot->Data = std::move(Geometry);
    Snapshot->ImageRevision = History.ImageRevision;
    if (!Snapshot->Prepare()) return false;
    if (Revision && History.Last && History.Last->Revision)
    {
        Snapshot->Compare(*History.Last, Changes);
        if (Changes.empty()) Revision = History.Last->Revision;
        else Base = History.Last->Revision;
    }
    Snapshot->Revision = Revision;
    History.Last = std::move(Snapshot);
    return true;
}
} // namespace

std::unique_ptr<Shadow::IVirtualCasters> CreateVirtualCasters(IRHIResources& Device, const FShadowScene& Input,
    std::string& Error,
    std::span<const FNanoSection> Sections, std::uint32_t MinSpatialClusters, FVirtualCasterHistory* History)
{
    Error.clear();
    if (!Device.IsInitialized())
    {
        Error = "Shadow caster creation requires an initialized device";
        return {};
    }
    FGeometry Geometry;
    if (!FBuilder(Input,Device.GetCapabilities(),Geometry).Build(Input,Sections,MinSpatialClusters,Error)) return {};
    auto Casters = std::make_unique<FShadowCasters>(Device);
    if (!Casters->Upload(Geometry, History != nullptr))
    {
        Error = "Shadow caster device buffer creation or staging failed";
        return {};
    }
    if (History && !Casters->Publish(std::move(Geometry), *History))
    {
        Error = "Unsupported shadow material dependency";
        return {};
    }
    return Casters;
}
} // namespace Maho::GPUDriven
