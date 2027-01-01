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
#include <map>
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

// The map is the first-use order actually emitted by FShadowRemap, not
// an assumption about object, section, LOD or palette order. It is valid
// only while the source pools and every emitted section agree.
struct FShadowMap
{
    struct FKey
    {
        FPulledDraw Draw;
        U32 Count, Batch, Group, Binding;
        EGeometry Geometry;
        float Low, High, Displacement;
        FShaderFloat4 MaskUV;
        bool MaterialDependent;
        U32 EndVertex = 0, EndCluster = 0, LocalOffset = 0;
    };
    decltype(FScene::Vertices) Vertices;
    decltype(FScene::Indices) Indices;
    decltype(FScene::VertexDomains) Domains;
    std::vector<FQuantizedBounds> Boxes;
    decltype(FScene::SkinVertices) Skin;
    std::vector<FKey> Keys;
    std::vector<U32> Local;

    // VertexLimit is at most UINT32_MAX/4. Skin entries can therefore
    // refer to an earlier transformed position without consuming a UV.
    static constexpr U32 EarlierPosition = 1u << 31;
    struct FPoint { FShaderFloat3 Position; U32 Blend; };
    struct FBlend
    {
        Private::FShadowVertices::FInfluences Inputs;
        U32 Shared = UINT32_MAX;
    };
    std::vector<FPoint> Points;
    std::vector<FBlend> Blends;
    U32 SharedCount = 0;
    std::vector<U32> Members, MemberOffsets;

    template<class T>
    static bool Equal(const std::vector<T>& A, const std::vector<T>& B)
    {
        return A.size() == B.size() && (A.empty() || !std::memcmp(A.data(),B.data(),A.size()*sizeof(T)));
    }

    bool Matches(const FScene& Scene) const
    {
        // The retained pools own sealed bytes. Editing a copy detaches
        // before changing positions, bone indices, weights or UVs.
        return Indices.data() == Scene.Indices.data()
            && (Skin.empty() || Skin.data() == Scene.SkinVertices.data())
            && (Vertices.empty() || (Vertices.data() == Scene.Vertices.data()
                && Domains.data() == Scene.VertexDomains.data() && Equal(Boxes,Scene.QuantizationBounds)));
    }
};

struct FShadowRanges
{
    struct FPose
    {
        FShaderMatrix4 World;
        std::vector<FShaderMatrix4> Bones;
    };
    std::shared_ptr<const FShadowMap> Map;
    std::vector<FPose> Poses;
    std::vector<FCluster> Clusters;
    // Empty for streams still in first-index order.
    std::vector<U32> OriginalOrder;
};

// A sealed scene can update only the object and candidate pages touched
// by animation. Reuse the validated leading selection when those edits
// exclude its complete LOD chains. Editable packets take the ordinary path.
struct FPrefixSelection
{
    struct FSurfaceKey
    {
        FAssetGuid Material;
        ESurfaceBlend Blend;
        float Opacity, Cutoff;
        FShaderFloat4 UV;
        FRHITextureHandle Albedo;
        U32 Slot;
        FMaterialSilhouette Program;

        explicit FSurfaceKey(const FSurface& S)
            : Material(S.Material), Blend(S.Blend), Opacity(S.Color.W), Cutoff(S.AlphaCutoff),
              UV{S.UVScaleOffset.X,S.UVScaleOffset.Y,S.UVScaleOffset.Z,S.UVScaleOffset.W},
              Albedo(S.Albedo.Texture), Slot(S.Albedo.BindlessIndex), Program(S.Program.Silhouette) {}
        bool operator==(const FSurfaceKey&) const = default;
    };
    decltype(FScene::Candidates) Candidates;
    decltype(FScene::Objects) Objects;
    std::vector<bool> Used;
    std::vector<std::tuple<U32,U32,EGeometry>> Batches;
    std::vector<FSurfaceKey> Surfaces;
    std::vector<std::pair<U32,bool>> Materials;
    std::vector<ESurfaceOutput> Stages;
    U32 Mask = 0, End = 0;
    bool Programmed = false;

    bool Matches(const FShadowScene& Input) const
    {
        const auto& Scene = Input.Scene;
        if (!End || Input.Mask != Mask || Input.Surfaces.size() != Surfaces.size()
            || !Scene.Candidates.SharesOnCopy() || !Scene.Objects.SharesOnCopy()
            || Scene.Candidates.size() != Candidates.size() || Scene.Objects.size() != Objects.size()
            || Scene.Batches.size() != Batches.size()) return false;
        for (std::size_t I=0; I<Batches.size(); ++I)
        {
            const auto& B = Scene.Batches[I];
            if (Batches[I] != std::tie(B.First,B.Count,B.Geometry)) return false;
        }
        for (std::size_t I=0; I<Surfaces.size(); ++I)
            if (Surfaces[I] != FSurfaceKey(Input.Surfaces[I])) return false;
        bool Same = true;
        Scene.Candidates.VisitChangedPages(Candidates,[&](auto Page,auto Now,auto Prior)
        {
            const auto At = Page*Candidates.PageSize;
            if (At < End && std::memcmp(Now.data(),Prior.data(),std::min(Now.size(),End-At)*sizeof(FCandidate)))
                Same = false;
        });
        Scene.Objects.VisitChangedPages(Objects,[&](auto Page,auto Now,auto Prior)
        {
            for (std::size_t I=0; I<Now.size(); ++I)
                if (Used[Page*Objects.PageSize+I]
                    && std::memcmp(&Now[I].World,&Prior[I].World,sizeof(FShaderMatrix4))) Same = false;
        });
        // Selection validates LOD chains per object, including translucent
        // candidates. Reject a split chain even for a currently hidden row.
        for (std::size_t I=End; I<Scene.Candidates.size(); ++I)
        {
            const auto Id = Scene.Candidates[I].Draw.ObjectIndex;
            if (Id >= Used.size() || Used[Id]) return false;
        }
        return Same;
    }
};

struct FRigidPrefix : FShadowRanges
{
    FPrefixSelection Selection;
    std::vector<FCluster> Groups; // only complete blocks of 64
    // The CPU stream is immutable even when a shader reads a new texture
    // or time each frame. Only these rows can depend on material state.
    std::vector<U32> MaterialClusters;
    bool Sorted = false;
    U32 VertexCount = 0, IndexCount = 0;
    std::vector<FVertex> Depth;
    std::vector<U32> Elements;
};

using FStreams = Private::TShadowBuffers<4>;
// A single spare belongs to live packet owners only. History keeps no GPU
// allocation alive. Branches atomically claim exclusive retired storage.
struct FRetiredStreams
{
    std::atomic<std::shared_ptr<FStreams>> Spare;
};

struct FGeometry
{
    std::weak_ptr<FRetiredStreams> Retired;
    U32 Index(U32 I) const
    {
        return !Prefix ? Indices[I] : I < Prefix->IndexCount ? Prefix->Elements[I] : Indices[I-Prefix->IndexCount];
    }
    const FVertex& Vertex(U32 I) const
    {
        return !Prefix ? Vertices[I] : I < Prefix->VertexCount ? Prefix->Depth[I] : Vertices[I-Prefix->VertexCount];
    }
    std::shared_ptr<const FRigidPrefix> Prefix;
    FShadowRanges Tail;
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
void SortSpatial(std::span<FCluster> Rows)
{
    FCluster Bounds;
    for (const auto& Row : Rows)
    {
        Bounds.Include(Row.Min);
        Bounds.Include(Row.Max);
    }
    std::array<double,3> Scale{};
    for (unsigned K=0; K<3; ++K)
        if (Bounds.Min[K] != Bounds.Max[K]) Scale[K] = 1023. / (double(Bounds.Max[K])-Bounds.Min[K]);
    const auto Less = [](const FCluster& A, const FCluster& B)
    {
        return A.Reserved == B.Reserved ? A.FirstIndex < B.FirstIndex : A.Reserved < B.Reserved;
    };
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
    std::ranges::sort(Rows,Less);
    for (auto& Row : Rows) Row.Reserved = 0;
}

template<class TRead>
FCluster Group(U32 First, U32 End, TRead Read)
{
    FCluster Result;
    Result.SelfError = MaxFloat;
    bool Unbounded = false;
    for (U32 I=First; I<End; ++I)
    {
        const auto& Member = Read(I);
        Result.Include(Member.Min);
        Result.Include(Member.Max);
        Result.SelfError = std::min(Result.SelfError,Member.SelfError);
        Result.ParentError = std::max(Result.ParentError,Member.ParentError);
        Unbounded |= Member.ParentError == 0;
    }
    if (Unbounded) Result.ParentError = 0;
    return Result;
}

// The page shader consumes groups of 64 consecutive clusters. Sorting
// separate spatial runs changes no membership or draw IDs. Only the last
// incomplete static group can acquire new members from the moving tail.
bool GroupClusters(FGeometry& Out, U64 Limit)
{
    auto& Rows = Out.Clusters;
    const auto N = Out.Prefix ? static_cast<U32>(Out.Prefix->Clusters.size()) : 0u;
    const auto Count = static_cast<U32>(Rows.size()) + N;
    const auto Groups = (Count+63u)/64u;
    if (Count+Groups > Limit/sizeof(FCluster) || Count+Groups > UINT32_MAX/12u) return false;
    SortSpatial(Rows);
    Rows.reserve(Rows.size()+Groups);
    if (Out.Prefix)
        Rows.insert(Rows.end(),Out.Prefix->Groups.begin(),Out.Prefix->Groups.end());
    const auto Read = [&](U32 I) -> const FCluster&
    {
        return I<N ? Out.Prefix->Clusters[I] : Rows[I-N];
    };
    const U32 Cached = Out.Prefix ? static_cast<U32>(Out.Prefix->Groups.size()) : 0u;
    for (U32 G=Cached; G<Groups; ++G)
        Rows.push_back(Group(64u*G,std::min(Count,64u*(G+1u)),Read));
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
               std::string& Error, bool Retain, const FGeometry* Previous)
    {
        const auto Fail = [&](const char* Reason) { Error = Reason; return false; };
        const auto* Cached = Previous && Sections.empty() ? Previous->Prefix.get() : nullptr;
        if (Cached && (Cached->Sorted != (MinSpatialClusters && Cached->Clusters.size() >= MinSpatialClusters)
            || !Cached->Map->Matches(Scene) || !Cached->Selection.Matches(Input))) Cached = nullptr;
        std::vector<Private::FShadowSection> Selected;
        if (!Private::SelectShadowSections(Input,Selected,Out.Silhouettes,Error,Cached ? Cached->Selection.End : 0u))
            return false;
        // An animated receiver elsewhere in the scene does not turn this
        // packet into a programmable one. Avoid allocating its columns.
        if ((Cached && Cached->Selection.Programmed)
            || (!Out.Silhouettes.Programs.empty() && std::ranges::any_of(Selected, [&](const auto& S)
        {
            const auto& Surface = Surfaces[S.Candidate->Draw.MaterialIndex];
            return S.Programmed && !Private::ConstantHole(Surface);
        })))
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
        if (Cached) Stages = Cached->Selection.Stages;
        Private::IncludeShadowStages(Selected, Surfaces, Stages);
        if (Cached)
        {
            Count = Cached->IndexCount;
            Casting = Cached->Map->Keys.size();
            for (const auto& [Id,Programmed] : Cached->Selection.Materials)
                if (!Material(Id,Programmed)) return Fail("Invalid shadow caster material or mask texture binding");
        }
        for (const auto& S : Selected)
        {
            const auto& C = *S.Candidate;
            std::size_t Size = C.IndexCount;
            if (!Hierarchies.empty())
            {
                const auto It = Hierarchies.find(S.CandidateIndex);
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
        const auto Reserve = [&](std::size_t Indices)
        {
            Out.Vertices.reserve(std::min(Private::ShadowVertexReserve(Scene, Indices),
                                           static_cast<std::size_t>(VertexLimit)));
            Out.Indices.reserve(Indices);
        };
        const auto Estimate = Casting + Count / (3 * MaxTriangles);
        // UV0 is already encoded in FVertex. Extra vertex columns still
        // require the normal partitioned path. Current material tables,
        // image revisions and time dependency never belong to this prefix.
        std::span<const Private::FShadowSection> Remaining = Selected;
        if (Cached)
        {
            if (Cached->VertexCount > VertexLimit || Cached->Clusters.size() > Limit / sizeof(FCluster))
                return Fail("Retained shadow geometry exceeds device limits");
            Out.Prefix = Previous->Prefix;
            Out.Retired = Previous->Retired;
        }
        else if (Retain && Sections.empty() && !Layout.VertexWords() && !Remaining.empty()
            && Scene.Vertices.SharesOnCopy() && Scene.Indices.SharesOnCopy() && Scene.VertexDomains.SharesOnCopy())
        {
            const auto Rigid = [&](const Private::FShadowSection& S)
            {
                const auto& C = *S.Candidate;
                return Scene.Batches[C.Batch].Geometry == EGeometry::Rigid
                    && !Private::ConstantHole(Surfaces[C.Draw.MaterialIndex]);
            };
            std::size_t N = 0;
            while (N < Remaining.size() && Rigid(Remaining[N])) ++N;
            if (N && (N == Remaining.size()
                      || Scene.Batches[Remaining[N].Candidate->Batch].Geometry != EGeometry::Rigid))
            {
                const auto Prefix = Remaining.first(N);
                const auto* Old = Previous ? Previous->Prefix.get() : nullptr;
                const auto Match = MatchRanges(Prefix,Old);
                if (Match == EReuse::Clean
                    && Old->Sorted == (MinSpatialClusters && Old->Clusters.size() >= MinSpatialClusters))
                {
                    if (Old->VertexCount > VertexLimit || Old->Clusters.size() > Limit / sizeof(FCluster))
                        return Fail("Retained shadow geometry exceeds device limits");
                    Out.Prefix = Previous->Prefix;
                    Out.Retired = Previous->Retired;
                }
                else
                {
                    Reserve(Count);
                    Out.Clusters.reserve(Estimate);
                    auto Saved = std::make_shared<FRigidPrefix>();
                    if (!EmitRanges(Prefix,*Saved,Match,Old,
                        Old ? &Old->Depth : nullptr,Old ? &Old->Elements : nullptr,0,VertexLimit,Limit/sizeof(FCluster)))
                        return Fail("Invalid shadow caster vertex, transform, index or storage range");
                    Saved->VertexCount = static_cast<U32>(Out.Vertices.size());
                    Saved->IndexCount = static_cast<U32>(Out.Indices.size());
                    Saved->Depth.swap(Out.Vertices);
                    Saved->Elements.swap(Out.Indices);
                    Remap.Reset();
                    Saved->Clusters.swap(Out.Clusters);
                    auto& Rows = Saved->Clusters;
                    Saved->Sorted = MinSpatialClusters && Rows.size() >= MinSpatialClusters;
                    if (Saved->Sorted)
                    {
                        // FirstIndex increases strictly in emission order.
                        // Its rank breaks spatial ties identically. Keep one
                        // ordinal per cluster instead of a second 48-byte row.
                        std::vector<U32> First;
                        First.reserve(Rows.size());
                        for (U32 I=0; I<Rows.size(); ++I)
                            First.push_back(std::exchange(Rows[I].FirstIndex,I));
                        SortSpatial(Rows);
                        Saved->OriginalOrder.reserve(Rows.size());
                        for (auto& C : Rows)
                        {
                            Saved->OriginalOrder.push_back(C.FirstIndex);
                            C.FirstIndex = First[C.FirstIndex];
                        }
                        Saved->Groups.reserve(Rows.size()/64);
                        for (U32 I=0; I+64<=Rows.size(); I+=64)
                            Saved->Groups.push_back(Group(I,I+64,[&](U32 Id) -> const FCluster& { return Rows[Id]; }));
                    }
                    constexpr auto Disable = VirtualShadow::FPageGeometry::DisableDisplacement;
                    for (U32 I=0; I<Rows.size(); ++I)
                        if (Out.Materials[Rows[I].MaterialRow & ~Disable].Flags)
                            Saved->MaterialClusters.push_back(I);
                    if (Scene.Objects.SharesOnCopy() && Scene.Candidates.SharesOnCopy()
                        && !Shadow::FSilhouetteLayout(Out.Silhouettes).VertexWords())
                    {
                        auto& Proof = Saved->Selection;
                        Proof.Objects = Scene.Objects;
                        Proof.Candidates = Scene.Candidates;
                        Proof.Mask = Input.Mask;
                        Proof.End = Prefix.back().CandidateIndex+1;
                        Proof.Used.resize(Scene.Objects.size());
                        for (U32 I=0; I<Proof.End; ++I)
                        {
                            const auto Id = Scene.Candidates[I].Draw.ObjectIndex;
                            if (Id < Proof.Used.size()) Proof.Used[Id] = true;
                        }
                        for (const auto& B : Scene.Batches)
                            Proof.Batches.emplace_back(B.First,B.Count,B.Geometry);
                        for (const auto& M : Surfaces) Proof.Surfaces.emplace_back(M);
                        // A later dynamic tail can drop or add the only moving
                        // object for a material shared with the static prefix.
                        Private::IncludeShadowStages(Prefix, Surfaces, Proof.Stages);
                        for (const auto& S : Prefix)
                        {
                            const auto Id = S.Candidate->Draw.MaterialIndex;
                            if (RowsBySurface[Id][S.Programmed] == Proof.Materials.size())
                                Proof.Materials.emplace_back(Id,S.Programmed);
                            Proof.Programmed |= S.Programmed;
                        }
                    }
                    Out.Prefix = std::move(Saved);
                }
                Remaining = Remaining.subspan(N);
            }
        }
        const auto BaseClusters = Out.Prefix ? Out.Prefix->Clusters.size() : 0;
        const auto TailIndices = Count - (Out.Prefix ? Out.Prefix->IndexCount : 0);
        Reserve(TailIndices);
        Out.Clusters.reserve(Out.Prefix ? Remaining.size()+TailIndices/(3*MaxTriangles) : Estimate);
        if (Retain && Sections.empty() && !Layout.VertexWords() && !Remaining.empty()
            && Scene.Indices.SharesOnCopy() && std::ranges::all_of(Remaining,[&](const auto& S)
            {
                const auto& C = *S.Candidate;
                const auto Kind = Scene.Batches[C.Batch].Geometry;
                if (Private::ConstantHole(Surfaces[C.Draw.MaterialIndex])) return false;
                if (Kind == EGeometry::Skin) return Scene.SkinVertices.SharesOnCopy();
                return Kind == EGeometry::Rigid && Scene.Vertices.SharesOnCopy() && Scene.VertexDomains.SharesOnCopy();
            }))
        {
            const auto* Old = Previous ? &Previous->Tail : nullptr;
            const auto Match = MatchRanges(Remaining,Old);
            const auto Base = Previous && Previous->Prefix ? Previous->Prefix->VertexCount : 0u;
            if (!EmitRanges(Remaining,Out.Tail,Match,Old,Previous ? &Previous->Vertices : nullptr,
                Previous ? &Previous->Indices : nullptr,Base,VertexLimit-(Out.Prefix ? Out.Prefix->VertexCount : 0u),
                std::min<U64>(Limit/sizeof(FCluster),UINT32_MAX/12u)-BaseClusters))
                return Fail("Invalid shadow caster vertex, transform, index or storage range");
            // The moving upload will be spatially grouped and reordered
            // again for history comparison. Preserve local, pre-base rows.
            Out.Tail.Clusters = Out.Clusters;
            Remaining = {};
        }
        for (const auto& S : Remaining)
        {
            const auto& Surface = Surfaces[S.Candidate->Draw.MaterialIndex];
            if (Private::ConstantHole(Surface)) continue;
            const auto MaxVertices = (S.Programmed ? PrefixLimit : VertexLimit)
                - (Out.Prefix ? Out.Prefix->VertexCount : 0);
            const auto It = Hierarchies.empty() ? Hierarchies.end()
                : Hierarchies.find(S.CandidateIndex);
            if (It != Hierarchies.end())
            {
                if (!NanoSection(S,*It->second,MaxVertices))
                    return Fail("Invalid NanoMesh shadow hierarchy, vertex or device limit");
            }
            else if (!Section(S, MaxVertices))
                return Fail("Invalid shadow caster vertex, transform, index or storage range");
            if (Out.Clusters.size()+BaseClusters > Limit / sizeof(FCluster)
                || Out.Clusters.size()+BaseClusters > UINT32_MAX / 12u)
                return Fail("Shadow caster cluster table exceeds device limits");
        }
        if (Out.Prefix)
        {
            for (auto& Id : Out.Indices) Id += Out.Prefix->VertexCount;
            for (auto& C : Out.Clusters)
                C.FirstIndex += Out.Prefix->IndexCount;
        }
        const auto ClusterCount = Out.Clusters.size();
        if (MinSpatialClusters && Out.Clusters.size()+BaseClusters >= MinSpatialClusters && !GroupClusters(Out,Limit))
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
        const auto Visit = [&](auto&& Append)
        {
            if (Out.Prefix)
                for (const auto I : Out.Prefix->MaterialClusters)
                {
                    const auto& C = Out.Prefix->Clusters[I];
                    if (Animated(C)) Append(C);
                }
            for (const auto& C : Clusters)
                if (Animated(C)) Append(C);
        };
        std::size_t Total = 0, Remaining = 0;
        Visit([&](const FCluster&) { ++Total; });
        const auto GroupSize = (Total + 63) / 64;
        Visit([&](const FCluster& C)
        {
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
        });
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
        if (!Out.Inputs.AddMaterial(S, Programmed ? Stages[Id] : ESurfaceOutput{}, Images)) return false;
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

    // Low words are already in increasing triangle order. Three stable
    // 10-bit passes over the Morton code preserve that tie-break exactly.
    // Keep the comparison sort for small sections to avoid clearing bins.
    void SortTriangles()
    {
        if (Order.size() < 1024)
        {
            std::ranges::sort(Order);
            return;
        }
        ScratchOrder.resize(Order.size());
        for (unsigned Shift = 32; Shift < 62; Shift += 10)
        {
            std::array<U32, 1024> Offsets{};
            const auto Bin = [Shift](U64 Value) { return (Value >> Shift) & 1023u; };
            for (const auto Value : Order) ++Offsets[Bin(Value)];
            U32 End = 0;
            for (auto& Offset : Offsets)
            {
                const U32 Count = Offset;
                Offset = End;
                End += Count;
            }
            for (const auto Value : Order) ScratchOrder[Offsets[Bin(Value)]++] = Value;
            Order.swap(ScratchOrder);
        }
    }

    enum class EReuse { None, Clean, Dirty };

    FShadowMap::FKey Key(const Private::FShadowSection& S) const
    {
        const auto& C = *S.Candidate;
        const auto& Surface = Surfaces[C.Draw.MaterialIndex];
        const bool Mask = Surface.Blend == ESurfaceBlend::Masked && Surface.Albedo.Texture.IsValid();
        const auto& V = Surface.UVScaleOffset;
        return {C.Draw,C.IndexCount,C.Batch,S.Programmed || Mask ? C.Draw.MaterialIndex : UINT32_MAX,
            MaterialBinding(S),Scene.Batches[C.Batch].Geometry,S.MinTexel,S.MaxTexel,
            S.DisableDisplacement ? 0.f : Surface.Program.Silhouette.MaxDisplacement,
            Mask ? FShaderFloat4{V.X,V.Y,V.Z,V.W} : FShaderFloat4{},
            S.Programmed || Surface.Blend == ESurfaceBlend::Masked};
    }

    using FSections = std::span<const Private::FShadowSection>;

    static bool StartsPose(FSections Rows, std::size_t I)
    {
        return !I || Rows[I].Candidate->Batch != Rows[I-1].Candidate->Batch
            || Rows[I].Candidate->Draw.ObjectIndex != Rows[I-1].Candidate->Draw.ObjectIndex;
    }

    bool SamePose(const FCandidate& C, const FShadowRanges::FPose& Old) const
    {
        const auto& B = Scene.Batches[C.Batch];
        return !std::memcmp(&Scene.Objects[C.Draw.ObjectIndex].World,&Old.World,sizeof(Old.World))
            && (B.Geometry != EGeometry::Skin || FShadowMap::Equal(B.Bones,Old.Bones));
    }

    EReuse MatchRanges(FSections Rows, const FShadowRanges* Old) const
    {
        if (!Old || !Old->Map || Old->Map->Keys.size() != Rows.size() || !Old->Map->Matches(Scene))
            return EReuse::None;
        std::size_t Pose = 0;
        auto Result = EReuse::Clean;
        for (std::size_t I=0; I<Rows.size(); ++I)
        {
            const auto K = Key(Rows[I]);
            const auto& P = Old->Map->Keys[I];
            const auto& B = Scene.Batches[K.Batch];
            if (B.First >= Scene.Candidates.size() || B.Count > Scene.Candidates.size()-B.First
                || (B.Geometry == EGeometry::Skin && B.ObjectIndex != K.Draw.ObjectIndex)
                || K.Batch != P.Batch || K.Geometry != P.Geometry || K.Group != P.Group || K.Binding != P.Binding
                || K.Count != P.Count || K.Low != P.Low || K.High != P.High || K.Displacement != P.Displacement
                || K.MaterialDependent != P.MaterialDependent || K.MaskUV != P.MaskUV || std::memcmp(&K.Draw,&P.Draw,sizeof(K.Draw)))
                return EReuse::None;
            if (StartsPose(Rows,I) && !SamePose(*Rows[I].Candidate,Old->Poses[Pose++]))
                Result = EReuse::Dirty;
        }
        return Result;
    }

    // Scratch lookup tables exist only during the initial map build.
    // Retain one source point per pooled ID, independent of UV splits.
    struct FSkinCapture
    {
        struct FUse { U32 Point, Output; std::size_t Pose; };
        std::unordered_map<std::size_t,FUse> Points;
        std::map<Private::FShadowVertices::FInfluences,U32> Blends;

        U32 Point(FShadowMap& Map, std::size_t Id, std::size_t Pose, U32 Output)
        {
            const auto [At,Fresh] = Points.try_emplace(Id,FUse{static_cast<U32>(Map.Points.size()),Output,Pose});
            if (Fresh)
            {
                const auto& V = std::as_const(Map.Skin)[Id];
                const auto [It,New] = Blends.try_emplace(Private::FShadowVertices::FInfluences(V),
                                                         static_cast<U32>(Map.Blends.size()));
                if (New) Map.Blends.push_back({It->first});
                else if (auto& B = Map.Blends[It->second]; B.Shared == UINT32_MAX)
                    B.Shared = Map.SharedCount++;
                Map.Points.push_back({{V.Position[0],V.Position[1],V.Position[2]},It->second});
            }
            else if (At->second.Pose == Pose)
                return FShadowMap::EarlierPosition | At->second.Output;
            else
            {
                At->second.Output = Output;
                At->second.Pose = Pose;
            }
            return At->second.Point;
        }
    };

    struct FSkinMatrix
    {
        FMat4 Transform;
        std::size_t Pose = 0;
    };

    static bool SkinPoint(const Private::FShadowVertices& Reader, const FShadowMap& Map, U32 Id,
                          std::size_t Pose, std::vector<FSkinMatrix>& Shared, FShaderFloat3& Position)
    {
        const auto& P = Map.Points[Id];
        const auto& B = Map.Blends[P.Blend];
        FMat4 Single;
        const FMat4* Matrix = &Single;
        if (B.Shared == UINT32_MAX)
        {
            if (!Reader.SkinMatrix(B.Inputs,Single)) return false;
        }
        else
        {
            auto& Entry = Shared[B.Shared];
            if (Entry.Pose != Pose)
            {
                if (!Reader.SkinMatrix(B.Inputs,Entry.Transform)) return false;
                Entry.Pose = Pose;
            }
            Matrix = &Entry.Transform;
        }
        const auto V = (*Matrix * FVec4{P.Position[0],P.Position[1],P.Position[2],1.f}).XYZ();
        if (!V.IsFinite()) return false;
        Position = {V.X,V.Y,V.Z};
        return true;
    }

    bool EmitRanges(FSections Rows, FShadowRanges& Next, EReuse Match, const FShadowRanges* Old,
        const std::vector<FVertex>* Depth, const std::vector<U32>* Elements, U32 OldBase,
        U64 VertexLimit, U64 ClusterLimit)
    {
        ClusterLimit = std::min<U64>(ClusterLimit,UINT32_MAX/12u);
        std::shared_ptr<FShadowMap> Capture;
        std::unordered_map<U32,U32> Offsets;
        if (Match == EReuse::None)
        {
            Capture = std::make_shared<FShadowMap>();
            Capture->Indices = Scene.Indices;
            Capture->Keys.reserve(Rows.size());
            Next.Map = Capture;
        }
        else
        {
            if (Depth->size() > VertexLimit || Old->Clusters.size() > ClusterLimit) return false;
            Next.Map = Old->Map;
            Out.Vertices = *Depth;
            Out.Indices = *Elements;
            if (OldBase) for (auto& Id : Out.Indices) Id -= OldBase;
            if (Old->OriginalOrder.empty()) Out.Clusters = Old->Clusters;
            else
            {
                Out.Clusters.resize(Old->Clusters.size());
                for (U32 I=0; I<Old->Clusters.size(); ++I)
                    Out.Clusters[Old->OriginalOrder[I]] = Old->Clusters[I];
            }
        }
        Private::FShadowVertices Reader(Scene,{});
        FSkinCapture Skin;
        // Transforms are scratch for this build alone. Even identical
        // influence IDs cannot cross an object or palette boundary.
        std::vector<FSkinMatrix> Matrices(Match == EReuse::Dirty ? Next.Map->SharedCount : 0u);
        bool Dirty = false;
        U32 Vertex = 0, Cluster = 0;
        for (std::size_t I=0; I<Rows.size(); ++I)
        {
            const auto& S = Rows[I];
            const auto& C = *S.Candidate;
            const auto& B = Scene.Batches[C.Batch];
            if (StartsPose(Rows,I))
            {
                Dirty = Match == EReuse::Dirty && !SamePose(C,Old->Poses[Next.Poses.size()]);
                auto& Pose = Next.Poses.emplace_back();
                Pose.World = Scene.Objects[C.Draw.ObjectIndex].World;
                if (B.Geometry == EGeometry::Skin) Pose.Bones = B.Bones;
            }
            if (Capture)
            {
                if (B.Geometry == EGeometry::Skin && Capture->Skin.empty()) Capture->Skin = Scene.SkinVertices;
                if (B.Geometry == EGeometry::Rigid && Capture->Vertices.empty())
                {
                    Capture->Vertices = Scene.Vertices;
                    Capture->Domains = Scene.VertexDomains;
                    Capture->Boxes = Scene.QuantizationBounds;
                }
                auto& Local = Capture->Local;
                const auto Start = static_cast<U32>(Local.size());
                auto Output = static_cast<U32>(Out.Vertices.size());
                if (!Section(S,VertexLimit,&Local) || Out.Clusters.size() > ClusterLimit) return false;
                auto& K = Capture->Keys.emplace_back(Key(S));
                K.EndVertex = static_cast<U32>(Out.Vertices.size());
                K.EndCluster = static_cast<U32>(Out.Clusters.size());
                K.LocalOffset = Start;
                if (B.Geometry == EGeometry::Skin)
                    for (auto& Id : std::span(Local).subspan(Start))
                        Id = Skin.Point(*Capture,std::size_t{C.Draw.VertexOffset}+Id,Next.Poses.size(),Output++);
                // Many instances draw the same mesh. The source range is
                // only a lookup hint: preceding sections and UV splits can
                // change the actual first-use mapping. Verify every entry.
                if (Local.size() > Start)
                {
                    const auto [It,New] = Offsets.try_emplace(C.Draw.IndexOffset,Start);
                    if (!New && Local.size()-Start <= Start-It->second
                        && std::equal(Local.begin()+Start,Local.end(),Local.begin()+It->second))
                    {
                        K.LocalOffset = It->second;
                        Local.resize(Start);
                    }
                }
                continue;
            }
            const auto& K = Next.Map->Keys[I];
            if (Dirty)
            {
                if (!Reader.Select(C)) return false;
                const auto& Map = *Next.Map;
                U32 Local = K.LocalOffset;
                if (K.Geometry == EGeometry::Skin)
                {
                    for (; Vertex<K.EndVertex; ++Vertex)
                    {
                        const U32 Id = Map.Local[Local++];
                        auto& P = Out.Vertices[Vertex].Position;
                        if (Id & FShadowMap::EarlierPosition)
                            P = Out.Vertices[Id & ~FShadowMap::EarlierPosition].Position;
                        else if (!SkinPoint(Reader,Map,Id,Next.Poses.size(),Matrices,P)) return false;
                    }
                }
                else for (; Vertex<K.EndVertex; ++Vertex)
                {
                    FQuantizedUV UV;
                    if (!Reader.Read(Map.Local[Local++],Out.Vertices[Vertex].Position,UV,false)) return false;
                }
                // Topology and encoded UVs are unchanged. Refit every
                // original triangle of the moved instance, including
                // vertices shared with earlier sections of the same pose.
                for (; Cluster<K.EndCluster; ++Cluster)
                {
                    auto& Row = Out.Clusters[Cluster];
                    Row.Min = {MaxFloat,MaxFloat,MaxFloat};
                    Row.Max = {-MaxFloat,-MaxFloat,-MaxFloat};
                    if (Map.MemberOffsets.empty())
                    {
                        for (U32 J=0; J<Row.IndexCount; ++J)
                            Row.Include(Out.Vertices[Out.Indices[Row.FirstIndex+J]].Position);
                    }
                    else for (U32 J=Map.MemberOffsets[Cluster]; J<Map.MemberOffsets[Cluster+1]; ++J)
                        Row.Include(Out.Vertices[Map.Members[J]].Position);
                    if (!Expand(Row,K.Displacement)) return false;
                }
            }
            Vertex = K.EndVertex;
            Cluster = K.EndCluster;
        }
        if (Capture && !Capture->Points.empty())
        {
            // Drop only repeated IDs within each cluster. First-use order
            // preserves selection of equal extrema, including signed zero.
            std::vector<U32> Seen(Out.Vertices.size(),UINT32_MAX);
            Capture->MemberOffsets.push_back(0);
            for (U32 I=0; I<Out.Clusters.size(); ++I)
            {
                const auto& C = Out.Clusters[I];
                for (const auto Id : std::span(Out.Indices).subspan(C.FirstIndex,C.IndexCount))
                    if (Seen[Id] != I)
                    {
                        Seen[Id] = I;
                        Capture->Members.push_back(Id);
                    }
                Capture->MemberOffsets.push_back(static_cast<U32>(Capture->Members.size()));
            }
        }
        return true;
    }

    bool Section(const Private::FShadowSection& S, U64 VertexLimit, std::vector<U32>* Local = nullptr)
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
            if (Local) Local->push_back(Id);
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
            SortTriangles();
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
    std::vector<ESurfaceOutput> Stages;
    std::vector<U64> Order, ScratchOrder;
    Private::FShadowRemap Remap;
};

class FShadowCasters final : public Shadow::IVirtualCasters
{
public:
    explicit FShadowCasters(IRHIResources& Device) : Storage(std::make_shared<FStreams>(Device)), Buffers(*Storage)
    {
        // Keys belong to this producer. A live provider must never mix
        // independently allocated keys. Saturate at zero (no page reuse).
        static std::atomic<U64> Next{1};
        Revision = Next.load(std::memory_order_relaxed);
        while (Revision && !Next.compare_exchange_weak(Revision, Revision + 1, std::memory_order_relaxed)) {}
    }
    ~FShadowCasters() override
    {
        if (Published && Retired && Buffers.Retire()) Retired->Spare.store(std::move(Storage));
    }
    U64 CacheRevision() const noexcept override { return Revision; }
    bool Publish(FGeometry&& Geometry, FVirtualCasterHistory& History);
    void OnDeviceFault() noexcept override
    {
        Buffers.OnDeviceFault();
        if (Retired)
        {
            if (auto Spare = Retired->Spare.exchange({})) Spare->OnDeviceFault();
            Retired.reset();
        }
        Textures.clear();
    }
    bool Upload(FGeometry& Source, bool RetainInputs)
    {
        if (Source.Clusters.empty() && !Source.Prefix) return true;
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
        std::span<const std::byte> Depth, Elements, Clusters;
        std::shared_ptr<FStreams> Spare;
        if (Source.Prefix)
        {
            Retired = Source.Retired.lock();
            if (!Retired) Retired = std::make_shared<FRetiredStreams>();
            Source.Retired = Retired;
            Spare = Retired->Spare.exchange({});
            Clusters = std::as_bytes(std::span(Source.Prefix->Clusters));
            Depth = std::as_bytes(std::span(Source.Prefix->Depth));
            Elements = std::as_bytes(std::span(Source.Prefix->Elements));
        }
        // Spatial subdivision changes the number of moving clusters even
        // when vertex and element counts remain constant. Keep one group's
        // headroom and pass the logical count separately to the page shader.
        ClusterCount = static_cast<U32>(Clusters.size()/sizeof(FCluster) + Source.Clusters.size() - ClusterGroups);
        const U64 Headroom = Source.Prefix && Source.Clusters.size() > ClusterGroups ? 64u*sizeof(FCluster) : 0u;
        return Buffers.Upload({{
            {"GPUDriven.ShadowVertices", U::Storage, std::as_bytes(std::span(Source.Vertices)), Depth},
            {"GPUDriven.ShadowIndices", U::Index, std::as_bytes(std::span(Source.Indices)), Elements},
            {"GPUDriven.ShadowClusters", U::Storage, std::as_bytes(std::span(Source.Clusters)), Clusters, Headroom},
            {"GPUDriven.ShadowMaterials", U::Storage, Materials}
        }},Spare.get());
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
            Next.ClusterCount = ClusterCount;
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
    U32 ClusterGroups = 0, ClusterCount = 0, MaterialCount = 0, ProgramVertexCount = 0;
    FMaterialSilhouettes Silhouettes;
    std::vector<VirtualShadow::FBounds> AnimatedBounds;
    bool Published = false;
    std::shared_ptr<FStreams> Storage;
    FStreams& Buffers;
    std::shared_ptr<FRetiredStreams> Retired;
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

    static bool Less(const FCluster& A, const FCluster& B)
    {
        return std::tie(A.Min,A.Max,A.FirstIndex) < std::tie(B.Min,B.Max,B.FirstIndex);
    }

    // Normally only the moving suffix needs ordering and comparison. When
    // the prefix changes, restore the complete order for exact invalidation.
    std::span<const FCluster> Ordered(bool Shared, std::vector<FCluster>& Scratch) const
    {
        if (!Data.Prefix || Shared) return Data.Clusters;
        Scratch = Data.Prefix->Clusters;
        Scratch.insert(Scratch.end(),Data.Clusters.begin(),Data.Clusters.end());
        std::ranges::sort(Scratch,Less);
        return Scratch;
    }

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
        std::ranges::sort(Data.Clusters,Less);
        return true;
    }

    bool Same(const FCluster& A, const FVirtualCasterSnapshot& Old, const FCluster& B, bool SameTable,
              bool SharedVertices = false) const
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
        if (SharedVertices) return true;
        const auto Stride = Curr.Layout.VertexWords();
        for (U32 I=0; I<A.IndexCount; ++I)
        {
            const auto S = Data.Index(A.FirstIndex + I), T = Old.Data.Index(B.FirstIndex + I);
            // Signed zero and UV payloads can be inspected by a program.
            if (std::memcmp(&Data.Vertex(S), &Old.Data.Vertex(T), UV ? sizeof(FVertex) : sizeof(FShaderFloat3)))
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
        std::vector<FCluster> Scratch, Previous;
        const bool Shared = Data.Prefix == Old.Data.Prefix;
        if (Shared && Data.Prefix)
        {
            // Sharing proves identity of the mapped positions and UVs,
            // never of opacity, a shader expression or an in-place image
            // edit. Compare the material once per run in spatial order.
            U32 Prior = 0;
            bool First = true, Changed = false;
            for (const auto Id : Data.Prefix->MaterialClusters)
            {
                const auto& C = Data.Prefix->Clusters[Id];
                if (First || C.MaterialRow != Prior)
                {
                    First = false;
                    Prior = C.MaterialRow;
                    Changed = !Same(C,Old,C,SameTable,true);
                }
                if (Changed) Include(C);
            }
        }
        const auto CurrentRows = Ordered(Shared,Scratch), OldRows = Old.Ordered(Shared,Previous);
        auto I = CurrentRows.begin(), J = OldRows.begin();
        const auto End = CurrentRows.end(), Last = OldRows.end();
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
    Published = true;
    return true;
}
} // namespace

struct FVirtualCasterDraft
{
    IRHIResources* Source = nullptr;
    bool Tracked = false;
    FVirtualCasterHistory Base;
    FGeometry Geometry;

    bool Prepare(IRHIResources& Device, const FShadowScene& Input, std::string& Error,
        std::span<const FNanoSection> Sections, std::uint32_t Minimum, const FVirtualCasterHistory* History)
    {
        Error.clear();
        if (!Device.IsInitialized())
        {
            Error = "Shadow caster creation requires an initialized device";
            return false;
        }
        Source = &Device;
        Tracked = History != nullptr;
        if (Tracked) Base = *History;
        const auto* Previous = Base.Last ? &Base.Last->Data : nullptr;
        return FBuilder(Input,Device.GetCapabilities(),Geometry).Build(Input,Sections,Minimum,Error,Tracked,Previous);
    }

    std::unique_ptr<Shadow::IVirtualCasters> Publish(IRHIResources& Device,
        std::string& Error, FVirtualCasterHistory* History)
    {
        auto Casters = std::make_unique<FShadowCasters>(Device);
        if (!Casters->Upload(Geometry,Tracked))
        {
            Error = "Shadow caster device buffer creation or staging failed";
            return {};
        }
        if (Tracked && !Casters->Publish(std::move(Geometry),*History))
        {
            Error = "Unsupported shadow material dependency";
            return {};
        }
        return Casters;
    }
};

void FDestroyVirtualCasterDraft::operator()(FVirtualCasterDraft* Draft) const noexcept
{
    delete Draft;
}

FPreparedVirtualCasters PrepareVirtualCasters(IRHIResources& Device, const FShadowScene& Input,
    std::string& Error, std::span<const FNanoSection> Sections, std::uint32_t Minimum,
    const FVirtualCasterHistory* History)
{
    FPreparedVirtualCasters Draft(new FVirtualCasterDraft);
    if (!Draft->Prepare(Device,Input,Error,Sections,Minimum,History)) return {};
    return Draft;
}

std::unique_ptr<Shadow::IVirtualCasters> PublishVirtualCasters(IRHIResources& Device,
    FPreparedVirtualCasters Draft, std::string& Error, FVirtualCasterHistory* History)
{
    Error.clear();
    if (!Draft || Draft->Source != &Device || !Device.IsInitialized())
    {
        Error = "Shadow caster draft requires its original live device";
        return {};
    }
    if (Draft->Tracked != (History != nullptr) || (History &&
        (History->Last != Draft->Base.Last || History->ImageRevision != Draft->Base.ImageRevision)))
    {
        Error = "Shadow caster history changed during preparation";
        return {};
    }
    return Draft->Publish(Device,Error,History);
}

std::unique_ptr<Shadow::IVirtualCasters> CreateVirtualCasters(IRHIResources& Device, const FShadowScene& Input,
    std::string& Error, std::span<const FNanoSection> Sections, std::uint32_t Minimum, FVirtualCasterHistory* History)
{
    FVirtualCasterDraft Draft;
    if (!Draft.Prepare(Device,Input,Error,Sections,Minimum,History)) return {};
    return Draft.Publish(Device,Error,History);
}
} // namespace Maho::GPUDriven
