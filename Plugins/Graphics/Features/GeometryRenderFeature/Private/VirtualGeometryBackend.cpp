// Adapted from Maho2 GPUDriven and NanoMesh (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <GPUDriven/Detail/VirtualGeometryData.h>
#include "NanoMeshDomain.h"
#include <GPUDriven/NanoChannels.h>
#include <GPUDriven/VirtualStreaming.h>
#include <Runtime/Async/TaskSystem.h>
#include <atomic>
#include <NanoMesh/NanoMeshCodec.h>
#include <NanoMesh/NanoMeshHierarchy.h>
#include <StreamingCore/Residency.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <numeric>
#include <tuple>
#include <utility>

namespace Maho::GPUDriven
{
namespace
{
constexpr auto KMaximum = std::numeric_limits<float>::max();

void CopyIdentities(const FScene& Source, FScene& Out)
{
    Out.Identities = Source.Identities;
    if (Out.Identities.empty()) return;
    if (!Source.SourceMaterialRows.empty()) Out.SourceMaterialRows = Source.SourceMaterialRows;
    else
    {
        Out.SourceMaterialRows.reserve(Source.Candidates.size());
        for (const auto& C : Source.Candidates) Out.SourceMaterialRows.push_back(C.Draw.MaterialIndex);
    }
}

bool Finite(const auto& V)
{
    return std::ranges::all_of(V, [](float A) { return std::isfinite(A); });
}
bool ValidBox(const auto& Value)
{
    return Finite(Value.Center) && Finite(Value.HalfSize)
        && std::ranges::all_of(Value.HalfSize, [](float A) { return A >= 0; });
}
bool Fits(std::uint32_t First, std::uint32_t Count, std::size_t Capacity)
{
    return First <= Capacity && Count <= Capacity - First;
}

FShaderFloat3 XYZ(const FShaderFloat4& V) { return {V[0], V[1], V[2]}; }

bool ValidDomains(const FScene& Scene)
{
    return Scene.QuantizationBounds.size() <= std::size_t{UINT16_MAX} + 1u
        && Scene.Channels.EndVertex() <= Scene.Vertices.size() && Scene.SkinChannels.EndVertex() <= Scene.SkinVertices.size()
        && (Scene.MaterialDisplacements.empty() || Scene.MaterialDisplacements.size() == Scene.Materials.size())
        && Scene.VertexDomains.size() == Scene.Vertices.size()
        && std::ranges::all_of(Scene.VertexDomains, [&](auto Id) { return Id < Scene.QuantizationBounds.size(); });
}

bool ClusterShape(const FShaderMatrix4& M, std::span<const FStaticMeshVertex> Vertices,
                  std::span<const std::uint32_t> Indices, bool OneSided, FVirtualCluster& Cluster,
                  const FNanoBoundingSphere* Sphere, const FQuantizedBounds& Bounds)
{
    if (Indices.empty() || Indices.size() % 3) return false;
    FShaderFloat3 Lo{KMaximum, KMaximum, KMaximum}, Hi{-KMaximum, -KMaximum, -KMaximum};
    double DecodedRadiusSq = 0;
    for (auto Index : Indices)
    {
        if (Index >= Vertices.size()) return false;
        const auto& P = Vertices[Index].Position;
        if (Sphere)
        {
            // Page quantization can push a vertex past its cooked sphere.
            const double X = double(P[0]) - Sphere->Center.X;
            const double Y = double(P[1]) - Sphere->Center.Y;
            const double Z = double(P[2]) - Sphere->Center.Z;
            DecodedRadiusSq = std::max(DecodedRadiusSq, X*X + Y*Y + Z*Z);
        }
        for (unsigned Axis = 0; Axis < 3; ++Axis)
        {
            const float V = M[Axis]*P[0] + M[Axis+4]*P[1] + M[Axis+8]*P[2] + M[Axis+12];
            if (!std::isfinite(V)) return false;
            Lo[Axis] = std::min(Lo[Axis], V);
            Hi[Axis] = std::max(Hi[Axis], V);
        }
    }
    // Bound the UNORM16 half-step and reconstruct rounding before any
    // world-space rejection. Use the full affine product, including shear.
    FShaderFloat3 Pad{};
    for (unsigned Axis = 0; Axis < 3; ++Axis)
    {
        for (unsigned I = 0; I < 3; ++I)
        {
            const float E = Bounds.Extent[I];
            const float Q = E / 131070.f + 4.f * std::numeric_limits<float>::epsilon()
                * (std::abs(Bounds.Min[I]) + E);
            Pad[Axis] += std::abs(M[I * 4 + Axis]) * Q;
        }
        const float Center = std::midpoint(Lo[Axis], Hi[Axis]);
        Cluster.Center[Axis] = Center;
        Cluster.HalfSize[Axis] = std::max(Center - Lo[Axis], Hi[Axis] - Center) + Pad[Axis];
    }
    if (!ValidBox(Cluster)) return false;
    const auto QuantizationError = std::hypot(Pad[0], Pad[1], Pad[2]);
    if (Sphere && Sphere->Radius > 0 && Sphere->Center.IsFinite())
    {
        // Bound the squared maximum stretch by the largest absolute row
        // sum of M^T M. This also covers reflections, shear and nonuniform
        // scale. Recenter on the existing cluster table's tight AABB center.
        double StretchSq = 0, ShiftSq = 0, Roundoff = 0;
        const auto& B = Sphere->Center;
        for (unsigned I = 0; I < 3; ++I)
        {
            double Row = 0;
            for (unsigned J = 0; J < 3; ++J)
                Row += std::abs(double(M[I*4]) * M[J*4] + double(M[I*4+1]) * M[J*4+1]
                              + double(M[I*4+2]) * M[J*4+2]);
            StretchSq = std::max(StretchSq, Row);
            const double X = double(M[I])*B.X, Y = double(M[I+4])*B.Y, Z = double(M[I+8])*B.Z;
            const double Shift = X + Y + Z + M[I+12] - Cluster.Center[I];
            ShiftSq += Shift*Shift;
            Roundoff += std::abs(X) + std::abs(Y) + std::abs(Z) + std::abs(M[I+12]);
        }
        const double R = std::max(double(Sphere->Radius), std::sqrt(DecodedRadiusSq)) * std::sqrt(StretchSq);
        const double Padded = R + std::sqrt(ShiftSq) + QuantizationError + 2.e-6 * (R + Roundoff + 1.);
        if (Padded < KMaximum) Cluster.SphereRadius = static_cast<float>(Padded);
    }
    if (!OneSided) return true;
    // Transform actual face normals. A transformed local cone alone is
    // not conservative under shear, reflections or stretching.
    float Uncertainty = 0;
    const auto TriangleNormal = [&](std::size_t I)
    {
        const auto& A = Vertices[Indices[I]].Position;
        const auto Edge = [&](std::size_t J)
        {
            const auto& B = Vertices[Indices[J]].Position;
            const FVec3 V{B[0] - A[0], B[1] - A[1], B[2] - A[2]};
            return FVec3{M[0]*V.X + M[4]*V.Y + M[8]*V.Z, M[1]*V.X + M[5]*V.Y + M[9]*V.Z,
                         M[2]*V.X + M[6]*V.Y + M[10]*V.Z};
        };
        const auto E = Edge(I + 1), F = Edge(I + 2);
        const auto N = E.Cross(F);
        // Each edge has two moving endpoints. Bound the change to its
        // cross product, then to the normalized face direction. Slivers
        // whose winding can flip must not contribute a rejecting cone.
        const float Delta = 2.f * QuantizationError;
        const float Area = std::sqrt(N.LengthSq());
        const float Error = Delta * (std::sqrt(E.LengthSq()) + std::sqrt(F.LengthSq()) + Delta);
        if (!std::isfinite(Area) || !(Area > Error)) Uncertainty = 2;
        else Uncertainty = std::max(Uncertainty, 2.f * Error / Area);
        return N.Normalized();
    };
    FVec3 Axis{};
    for (std::size_t I = 0; I < Indices.size(); I += 3) Axis += TriangleNormal(I);
    Axis = Axis.Normalized();
    float MinCos = 1.f;
    for (std::size_t I = 0; I < Indices.size(); I += 3) MinCos = std::min(MinCos, Axis.Dot(TriangleNormal(I)));
    MinCos -= Uncertainty;
    if (MinCos > 0) Cluster.Cone = {Axis.X, Axis.Y, Axis.Z, std::sqrt(1 - MinCos * MinCos)};
    return true;
}

bool ClusterBox(const FScene& Source, const FCandidate& C, FVirtualCluster& Cluster, bool OneSided = false,
                const FNanoBoundingSphere* Sphere = nullptr)
{
    if (!C.IndexCount || !Fits(C.Draw.IndexOffset, C.IndexCount, Source.Indices.size())
        || C.Draw.ObjectIndex >= Source.Objects.size() || C.Draw.VertexOffset >= Source.Vertices.size()
        || Source.VertexDomains.size() != Source.Vertices.size()) return false;
    const auto Indices = std::span(Source.Indices).subspan(C.Draw.IndexOffset, C.IndexCount);
    const auto Domains = std::span(Source.VertexDomains).subspan(C.Draw.VertexOffset);
    if (Indices.front() >= Domains.size()) return false;
    const auto Domain = Domains[Indices.front()];
    if (Domain >= Source.QuantizationBounds.size() || std::ranges::any_of(Indices, [&](auto I)
        { return I >= Domains.size() || Domains[I] != Domain; })) return false;
    return ClusterShape(Source.Objects[C.Draw.ObjectIndex].World, std::span(Source.Vertices).subspan(C.Draw.VertexOffset),
        Indices, OneSided, Cluster, Sphere, Source.QuantizationBounds[Domain]);
}

struct FStreamedCluster
{
    const FVirtualCluster* Shape = nullptr;
    std::uint32_t VertexBase = 0, IndexOffset = 0;
};

struct FPublication
{
    const FScene& Source;
    const FVirtualTree& Tree;
    FVirtualRecords& Data;
    std::vector<bool> Resident;
    std::vector<std::uint32_t> CandidateClusters;
    std::vector<bool> Include;
    std::span<const FStreamedCluster> Streamed{};

    bool BuildForest()
    {
        const auto Count = Tree.Nodes.size();
        if (!Count || Count > UINT32_MAX / 16u || Tree.Instances.empty() || Tree.Instances.size() > Count
            || Tree.Clusters.empty() || Tree.Clusters.size() > Source.Candidates.size()
            || Source.Candidates.size() > UINT32_MAX / 16u || Tree.Parents.size() > Tree.Clusters.size()
            || Tree.Clusters.size() > UINT32_MAX / 24u || Tree.GroupCount > Tree.Clusters.size()
            || (!Tree.Cuts.empty() && Tree.Cuts.size() != Tree.Clusters.size()))
            return false;
        for (auto Parent : Tree.Parents)
        {
            unsigned Depth = 0;
            while (Parent != KVirtualRoot)
            {
                if (Parent >= Tree.Parents.size() || ++Depth >= 32) return false;
                Parent = Tree.Parents[Parent];
            }
        }
        Resident.resize(Tree.Parents.size());
        for (auto Page : Data.Pages)
        {
            if (Page >= Resident.size() || Resident[Page]) return false;
            Resident[Page] = true;
        }
        for (auto Page : Data.Pages)
        {
            const auto Parent = Tree.Parents[Page];
            if (Parent != KVirtualRoot && (Parent >= Resident.size() || !Resident[Parent])) return false;
        }

        struct FVisit { std::uint32_t Root, Node, Page, Level; };
        std::vector<FVisit> Queue;
        std::vector<bool> Seen(Count), Mapped(Tree.Parents.size());
        Queue.reserve(Count);
        Data.Instances.reserve(Tree.Instances.size());
        Data.Nodes.resize(Count);
        Data.Clusters.resize(Tree.Clusters.size());
        CandidateClusters.assign(Source.Candidates.size(), KVirtualRoot);
        Include.resize(Tree.Clusters.size());
        std::vector<bool> Ready(Tree.GroupCount, true), Reached(Tree.GroupCount, true);
        std::vector<std::vector<std::uint32_t>> Dependencies(Tree.GroupCount);
        Data.PageGroups.resize(Tree.GroupCount);
        for (const auto& Cut : Tree.Cuts)
        {
            if (!std::isfinite(Cut.MinSize) || !std::isfinite(Cut.MaxSize) || Cut.MinSize > Cut.MaxSize
                || (Cut.GeneratedBy == KVirtualRoot ? Cut.MaxSize != KMaximum : Cut.GeneratedBy >= Tree.GroupCount))
                return false;
            if (Cut.Group == KVirtualRoot)
            {
                if (Cut.Page != KVirtualRoot || Cut.MinSize >= 0) return false;
                continue;
            }
            if (Cut.Group >= Tree.GroupCount || Cut.Page >= Resident.size() || Cut.MinSize < 0) return false;
            Mapped[Cut.Page] = true;
            auto& Parts = Data.PageGroups[Cut.Group];
            if (Parts.empty() || Parts.back() != Cut.Page) Parts.push_back(Cut.Page);
            if (!Resident[Cut.Page]) Ready[Cut.Group] = false;
            if (Cut.GeneratedBy != KVirtualRoot)
            {
                if (Cut.GeneratedBy >= Cut.Group) return false;
                Dependencies[Cut.Group].push_back(Cut.GeneratedBy);
            }
        }
        std::erase_if(Data.PageGroups, [](const auto& G) { return G.size() < 2; });
        // A DAG group may span several pages or have multiple coarser
        // parents. Block all of its descendants until the last one is ready.
        for (auto G = Tree.GroupCount; G > 0; --G)
            if (!Ready[G - 1])
                for (const auto Child : Dependencies[G - 1]) Ready[Child] = Reached[Child] = false;
        // The fine side opens strictly above the coarse side's inclusive
        // limit. Check both sides even for cold pages. Equal consecutive
        // limits are legal (e.g. zero error forces the finest resident cut).
        enum : unsigned { Fine = 1, Coarse = 2 };
        struct FBoundary { std::uint32_t Owner = KVirtualRoot; float Size = 0; unsigned Sides = 0; };
        std::vector<FBoundary> Boundaries(Tree.GroupCount);
        const auto Join = [&](std::uint32_t Group, std::uint32_t Owner, float Size, unsigned Side)
        {
            auto& B = Boundaries[Group];
            if (B.Sides && (B.Owner != Owner || B.Size != Size)) return false;
            B = {Owner, Size, B.Sides | Side};
            return true;
        };
        // One projection per instance, including sections sharing an object.
        const auto ProjectionBase = static_cast<std::uint32_t>(4 + Count*2 + Tree.Clusters.size());
        std::vector<bool> Anchored(Tree.Instances.size());
        std::vector<bool> Assigned(Tree.Clusters.size());
        for (const auto& Object : Tree.Instances)
        {
            if (Object.Root >= Count || Object.ObjectIndex >= Source.Objects.size() || Seen[Object.Root]) return false;
            Seen[Object.Root] = true;
            Queue.push_back({static_cast<std::uint32_t>(Data.Instances.size()), Object.Root, KVirtualRoot, 1});
            Data.Instances.push_back({Object.Root, 0});
            const auto& M = Source.Objects[Object.ObjectIndex].World;
            if (!std::ranges::all_of(M, [](float X) { return std::isfinite(X); })) return false;
        }

        // Check single ownership before allowing any shader to append to the
        // queues. Cycles, diamonds, unreachable nodes, orphan clusters, and
        // references to another object's data all fail publication.
        for (std::size_t Cursor = 0; Cursor < Queue.size(); ++Cursor)
        {
            const auto [Owner, Id, Page, Level] = Queue[Cursor];
            if (Level > 32) return false;
            const auto& N = Tree.Nodes[Id];
            if (!ValidBox(N) || !std::isfinite(N.RefineAbove) || N.RefineAbove < 0 || N.ChildCount > 4
                || !Fits(N.FirstChild, N.ChildCount, Count)
                || !Fits(N.FirstCluster, N.ClusterCount, Tree.Clusters.size())
                || (!N.ChildCount && !N.ClusterCount)) return false;
            const bool Live = Page == KVirtualRoot || Resident[Page];
            if (Live) Data.Levels = std::max(Data.Levels, Level);
            const auto P = N.RefinementPage;
            if (P != KVirtualRoot)
            {
                // All children of a streamed cut share a page, so a failed
                // request cannot expose a partially refined region.
                if (!N.ChildCount || !N.ClusterCount || P >= Resident.size() || Tree.Parents[P] != Page) return false;
                Mapped[P] = true;
            }
            const auto ChildPage = P == KVirtualRoot ? Page : P;
            const bool ChildrenLive = Live && (P == KVirtualRoot || Resident[P]);
            Data.Nodes[Id] = {N.Center, N.RefineAbove, N.HalfSize, P, N.FirstChild, N.ChildCount,
                N.FirstCluster, N.ClusterCount, ChildrenLive ? 1u : 0u};
            for (std::uint32_t I = 0; I < N.ChildCount; ++I)
            {
                const auto Child = N.FirstChild + I;
                if (Seen[Child]) return false;
                Seen[Child] = true;
                Queue.push_back({Owner, Child, ChildPage, Level + 1});
            }
            for (std::uint32_t I = 0; I < N.ClusterCount; ++I)
            {
                const auto Index = N.FirstCluster + I;
                const auto* Shape = Streamed.empty() ? nullptr : Streamed[Index].Shape;
                const auto& C = Shape ? *Shape : Tree.Clusters[Index];
                const auto& V = C.Cone;
                if (Assigned[Index] || !ValidBox(C) || !Finite(V) || V[3] > 1
                    || (V[3] >= 0 && std::abs(V[0]*V[0] + V[1]*V[1] + V[2]*V[2] - 1) > .001f)
                    || C.Candidate >= Source.Candidates.size() || CandidateClusters[C.Candidate] != KVirtualRoot)
                    return false;
                const auto& Draw = Source.Candidates[C.Candidate];
                if (Draw.Draw.ObjectIndex != Tree.Instances[Owner].ObjectIndex
                    || Draw.Batch >= Source.Batches.size() || Source.Batches[Draw.Batch].Geometry != EGeometry::Rigid)
                    return false;
                Assigned[Index] = true;
                CandidateClusters[C.Candidate] = Index;
                auto& Item = Data.Clusters[Index];
                Item = {C.Center, KVirtualRoot, C.HalfSize, Draw.VisibilityMask, V};
                if (!Draw.Intent.IsValid()) return false;
                Item.Participation = Draw.Intent.Flags;
                const auto ObjectCenter = XYZ(Draw.Center);
                const auto ObjectHalf = XYZ(Draw.HalfSize);
                Include[Index] = Live;
                if (!Tree.Cuts.empty())
                {
                    auto& Root = Data.Instances[Owner];
                    if (!Anchored[Owner])
                    {
                        Root.AnchorCenter = ObjectCenter;
                        Root.AnchorHalf = ObjectHalf;
                        Anchored[Owner] = true;
                    }
                    else if (Root.AnchorCenter!=ObjectCenter || Root.AnchorHalf!=ObjectHalf) return false;
                    Item.ProjectionWord = ProjectionBase + Owner;
                    const auto& Cut = Tree.Cuts[Index];
                    if ((Cut.Group != KVirtualRoot && !Join(Cut.Group, Owner, Cut.MinSize, Fine))
                        || (Cut.GeneratedBy != KVirtualRoot && !Join(Cut.GeneratedBy, Owner, Cut.MaxSize, Coarse)))
                        return false;
                    if (std::isfinite(C.SphereRadius) && C.SphereRadius >= *std::ranges::max_element(C.HalfSize))
                        Item.SphereRadius = C.SphereRadius;
                    Item.Page = Cut.Page;
                    Item.MinSize = Cut.MinSize;
                    if (Cut.GeneratedBy != KVirtualRoot && Ready[Cut.GeneratedBy]) Item.MaxSize = Cut.MaxSize;
                    if (Cut.Group != KVirtualRoot)
                    {
                        Include[Index] = Live && Ready[Cut.Group];
                        if (!Reached[Cut.Group]) Item.VisibilityMask = 0;
                    }
                }
                if (Draw.Draw.MaterialIndex >= Source.Materials.size()) return false;
                if (!Source.MaterialDisplacements.empty())
                {
                    const float D = Draw.Intent.Allows(Gameplay::ERenderParticipation::VertexDisplacement)
                        ? Source.MaterialDisplacements[Draw.Draw.MaterialIndex] : 0.f;
                    if (!(D >= 0 && std::isfinite(D))) return false;
                    Item.Displacement = D;
                    Data.HasDisplacement |= D > 0;
                    for (unsigned K=0; K<3; ++K)
                        if (!std::isfinite(C.HalfSize[K]+D)) return false;
                }
                Data.Instances[Owner].VisibilityMask |= Item.VisibilityMask;
                if (Item.VisibilityMask) Data.Instances[Owner].Participation |= Item.Participation;
            }
        }
        if (!std::ranges::all_of(Boundaries, [](const FBoundary& B) { return B.Sides == (Fine | Coarse); }))
            return false;
        // Cooked nodes get their static boxes fitted below. A replacement
        // tree already uses displaced object bounds for its LOD metric.
        // Give it just the extra culling margin needed to contain the
        // decoded children, without counting their displacement twice.
        if (Data.HasDisplacement && Tree.Cuts.empty())
            for (auto It = Queue.rbegin(); It != Queue.rend(); ++It)
            {
                auto& N = Data.Nodes[It->Node];
                const auto IncludeMargin = [&](const auto& Child)
                {
                    for (unsigned I=0; I<3; ++I)
                    {
                        const double Reach = std::abs(double(Child.Center[I])-N.Center[I])
                            + Child.HalfSize[I] + Child.Displacement;
                        if (Reach <= N.HalfSize[I]+N.Displacement) continue;
                        if (Reach > KMaximum) return false;
                        float Outside = static_cast<float>(Reach);
                        if (Outside < Reach) Outside = std::nextafter(Outside,KMaximum);
                        auto Delta = Outside-N.HalfSize[I];
                        if (N.HalfSize[I]+Delta < Outside) Delta = std::nextafter(Delta,KMaximum);
                        N.Displacement = std::max(N.Displacement, Delta);
                    }
                    return true;
                };
                for (unsigned I=0; I<N.ClusterCount; ++I)
                    if (!IncludeMargin(Data.Clusters[N.FirstCluster+I])) return false;
                for (unsigned I=0; I<N.ChildCount; ++I)
                    if (!IncludeMargin(Data.Nodes[N.FirstChild+I])) return false;
                if (!std::isfinite(*std::ranges::max_element(N.HalfSize)+N.Displacement)) return false;
            }
        // Cooked node spheres predate both quantizers. Cover the actual
        // resident children from the leaves up, keeping the original center
        // and the screen-size metric of replacement-tree nodes unchanged.
        if (!Tree.Cuts.empty())
            for (auto It = Queue.rbegin(); It != Queue.rend(); ++It)
            {
                auto& N = Data.Nodes[It->Node];
                const auto Cover = [&](const auto& Child)
                {
                    for (unsigned I = 0; I < 3; ++I)
                        N.HalfSize[I] = std::max(N.HalfSize[I],
                            std::abs(N.Center[I] - Child.Center[I]) + Child.HalfSize[I]);
                };
                N.ProjectionWord = ProjectionBase + It->Root;
                // A node with explicit refinement must still request its page.
                // Otherwise no descendant can draw or emit feedback at or
                // below the smallest exclusive size threshold of the subtree.
                N.MinSize = N.Page==KVirtualRoot ? KMaximum : -1.f;
                auto IncludeChild = [&](const auto& Child)
                {
                    Cover(Child);
                    N.Displacement = std::max(N.Displacement, Child.Displacement);
                    N.MinSize = std::min(N.MinSize,Child.MinSize);
                };
                for (unsigned I = 0; I < N.ClusterCount; ++I) IncludeChild(Data.Clusters[N.FirstCluster + I]);
                for (unsigned I = 0; I < N.ChildCount; ++I) IncludeChild(Data.Nodes[N.FirstChild + I]);
                if (!ValidBox(N) || !std::isfinite(*std::ranges::max_element(N.HalfSize)+N.Displacement)) return false;
            }
        return Queue.size() == Count && std::ranges::find(Assigned, false) == Assigned.end()
            && std::ranges::find(Mapped, false) == Mapped.end();
    }

    bool Pack(FScene& Out)
    {
        Out.Snapshot = Source.Snapshot;
        Out.Materials = Source.Materials;
        Out.Objects = Source.Objects;
        CopyIdentities(Source, Out);
        Out.SkinVertices = Source.SkinVertices;
        Out.SkinChannels = Source.SkinChannels;
        Out.MaterialDisplacements = Source.MaterialDisplacements;
        Out.QuantizationBounds = Source.QuantizationBounds;
        // Each unique resident window is copied once regardless of instance
        // count. Nonresident pages consume no vertex or index storage.
        using FKey = std::tuple<EGeometry, std::uint32_t, std::uint32_t, std::uint32_t>;
        std::map<FKey, std::uint32_t> Copied;
        std::vector<std::uint32_t> VertexMap(Source.Vertices.size(), KVirtualRoot);
        std::uint32_t Next = 0;
        for (std::size_t I = 0; I < Source.Batches.size(); ++I)
        {
            const auto& Batch = Source.Batches[I];
            if (Batch.First != Next || !Batch.Count || !Fits(Next, Batch.Count, Source.Candidates.size())
                || Batch.Geometry > EGeometry::Landscape) return false;
            auto& Target = Out.Batches.emplace_back(Batch);
            Target.First = static_cast<std::uint32_t>(Out.Candidates.size());
            Target.Count = 0;
            const auto End = Next + Batch.Count;
            while (Next < End)
            {
                const auto Id = Next++;
                const auto& C = Source.Candidates[Id];
                if (C.Batch != I) return false;
                const auto Cluster = CandidateClusters[Id];
                if (Cluster != KVirtualRoot)
                {
                    if (!Include[Cluster]) continue;
                    Data.Clusters[Cluster].Candidate = static_cast<std::uint32_t>(Out.Candidates.size());
                }
                const auto& D = C.Draw;
                if (!C.IndexCount || C.IndexCount % 3 || D.ObjectIndex >= Out.Objects.size()
                    || D.MaterialIndex >= Out.Materials.size()) return false;
                auto& Copy = Out.Candidates.emplace_back(C);
                if (Data.BaseScene)
                {
                    if (Cluster != KVirtualRoot)
                    {
                        const auto& Location = Streamed[Cluster];
                        if (!Location.Shape) return false;
                        Copy.Draw.VertexOffset = Location.VertexBase;
                        Copy.Draw.IndexOffset = Location.IndexOffset;
                    }
                    else if (!Fits(D.IndexOffset, C.IndexCount, Data.BaseScene->Indices.size())) return false;
                }
                else
                {
                    if (!Fits(D.IndexOffset, C.IndexCount, Source.Indices.size())) return false;
                    const bool Static = Batch.Geometry == EGeometry::Rigid || Batch.Geometry == EGeometry::Spline;
                    const FKey Key{Static ? EGeometry::Rigid : Batch.Geometry, D.VertexOffset, D.IndexOffset, C.IndexCount};
                    const auto [Range, Fresh] = Copied.try_emplace(Key, static_cast<std::uint32_t>(Out.Indices.size()));
                    if (Fresh)
                    {
                        if (C.IndexCount > UINT32_MAX - Out.Indices.size()) return false;
                        for (const auto Local : std::span(Source.Indices).subspan(D.IndexOffset, C.IndexCount))
                        {
                            if (!Static)
                            {
                                Out.Indices.push_back(Local);
                                continue;
                            }
                            const auto Vertex = std::uint64_t{D.VertexOffset} + Local;
                            if (Vertex >= VertexMap.size() || Out.Vertices.size() >= UINT32_MAX) return false;
                            auto& To = VertexMap[static_cast<std::size_t>(Vertex)];
                            if (To == KVirtualRoot)
                            {
                                To = static_cast<std::uint32_t>(Out.Vertices.size());
                                Out.Vertices.push_back(Source.Vertices[static_cast<std::size_t>(Vertex)]);
                                Out.VertexDomains.push_back(Source.VertexDomains[static_cast<std::size_t>(Vertex)]);
                                if (!Source.Channels.empty() && !Out.Channels.AppendVertex(To, Source.Channels,
                                        static_cast<std::uint32_t>(Vertex))) return false;
                            }
                            Out.Indices.push_back(To);
                        }
                    }
                    Copy.Draw.IndexOffset = Range->second;
                    if (Static) Copy.Draw.VertexOffset = 0;
                }
                if (Cluster != KVirtualRoot)
                {
                    // The GPU traversal now owns LOD selection. A coarse cut
                    // must also draw when its finer page has not arrived yet.
                    Copy.Center[3] = -1;
                    Copy.HalfSize[3] = KMaximum;
                    const auto& Tight = Data.Clusters[Cluster];
                    for (unsigned Axis = 0; Axis < 3; ++Axis)
                    {
                        // Quantized positions can exceed the anchor by a
                        // fraction of a texel. Publish a conservative BVH
                        // leaf without changing the source's LOD metric.
                        const double Reach = std::abs(double(Copy.Center[Axis]) - Tight.Center[Axis])
                            + Tight.HalfSize[Axis] + Tight.Displacement;
                        if (Reach > KMaximum) return false;
                        auto& Half = Copy.HalfSize[Axis];
                        if (Half < Reach)
                        {
                            Half = static_cast<float>(Reach);
                            if (Half < Reach) Half = std::nextafter(Half,KMaximum);
                        }
                    }
                    if (Tight.SphereRadius > 0 && !Tight.Displacement)
                    {
                        Data.Clusters[Cluster].SphereSlot = ++Data.SphereCount;
                    }
                }
                Data.InitialMask.push_back(Cluster == KVirtualRoot ? 1u : 0u);
                ++Target.Count;
            }
            if (!Target.Count) return false;
        }
        return Next == Source.Candidates.size();
    }
};
} // namespace

bool BuildVirtualTree(const FScene& Source, FVirtualTree& Tree, std::string& Error)
{
    Error.clear();
    FVirtualTree Next;
    const auto Fail = [&Error](const char* Reason) { Error = Reason; return false; };
    if (Source.Candidates.size() > UINT32_MAX / 16u) return Fail("Virtual geometry candidate address overflow");
    for (const auto& Batch : Source.Batches)
    {
        if (Batch.Geometry != EGeometry::Rigid) continue;
        if (!Fits(Batch.First, Batch.Count, Source.Candidates.size())) return Fail("Invalid rigid cluster range");
        const auto End = Batch.First + Batch.Count;
        std::uint32_t I = Batch.First;
        while (I < End)
        {
            const auto Object = Source.Candidates[I].Draw.ObjectIndex;
            std::uint32_t Child = KVirtualRoot;
            float Threshold = KMaximum;
            // The section backend emits an object's LODs finest first. Build
            // the tree from the leaves so the coarse root can always be drawn.
            while (I < End && Source.Candidates[I].Draw.ObjectIndex == Object)
            {
                const auto& C = Source.Candidates[I];
                if (C.HalfSize[3] != Threshold || !std::isfinite(C.Center[3]) || C.Center[3] >= Threshold)
                    return Fail("Rigid LOD intervals must be ordered and continuous");
                FVirtualNode Node;
                Node.Center = XYZ(C.Center);
                Node.HalfSize = XYZ(C.HalfSize);
                if (!ValidBox(Node)) return Fail("Invalid virtual object bounds");
                if (Child != KVirtualRoot)
                {
                    Node.FirstChild = Child;
                    Node.ChildCount = 1;
                    Node.RefineAbove = Threshold;
                }
                Node.FirstCluster = static_cast<std::uint32_t>(Next.Clusters.size());
                do
                {
                    const auto& Section = Source.Candidates[I];
                    FVirtualCluster Cluster;
                    Cluster.Candidate = I;
                    if (Section.HalfSize[3] != Threshold || !ClusterBox(Source, Section, Cluster))
                        return Fail("Invalid virtual section bounds or index stream");
                    Next.Clusters.push_back(Cluster);
                    ++Node.ClusterCount;
                    ++I;
                }
                while (I < End && Source.Candidates[I].Draw.ObjectIndex == Object
                    && Source.Candidates[I].Center[3] == C.Center[3]);
                Threshold = C.Center[3];
                Child = static_cast<std::uint32_t>(Next.Nodes.size());
                Next.Nodes.push_back(Node);
            }
            if (Threshold >= 0) return Fail("Missing coarsest virtual LOD");
            Next.Instances.push_back({Object, Child});
            auto Parent = KVirtualRoot;
            while (Next.Nodes[Child].ChildCount)
            {
                auto& Node = Next.Nodes[Child];
                Node.RefinementPage = static_cast<std::uint32_t>(Next.Parents.size());
                Next.Parents.push_back(Parent);
                Parent = Node.RefinementPage;
                Child = Node.FirstChild;
            }
        }
    }
    if (Next.Instances.empty()) return Fail("A virtual tree needs a rigid mesh");
    Tree = std::move(Next);
    return true;
}

namespace
{
// The file-backed and full-asset paths must agree on every vertex attribute.
bool AppendVertices(const auto& Asset, std::vector<FStaticMeshVertex>& Vertices,
                    FVertexChannelStore& Channels, const FVertexChannelStore* Extra, std::uint32_t First,
                    const FQuantizedBounds* ValidateDomain = nullptr)
{
    if (Asset.Positions.size() != Asset.Normals.size() || Asset.Positions.size() != Asset.UV0.size()) return false;
    const FNanoAttributeStream* Tangents = nullptr;
    for (const auto& Field : Asset.Attributes)
    {
        const auto Select = [&](const FNanoAttributeStream*& Slot, unsigned Count)
        {
            if (Slot || Field.ComponentCount != Count || Field.Data.size() != Asset.Positions.size() * std::uint64_t{Count})
                return false;
            Slot = &Field;
            return true;
        };
        if (Field.AttributeType == ENanoAttributeType::Tangent && !Select(Tangents, 4)) return false;
    }
    const auto Base = Vertices.size();
    if (Base > UINT32_MAX || !PackNanoChannels(Asset, Channels, static_cast<std::uint32_t>(Base), Extra, First))
        return false;
    Vertices.reserve(Base + Asset.Positions.size());
    for (std::size_t I = 0; I < Asset.Positions.size(); ++I)
    {
        const auto& Pos = Asset.Positions[I];
        const auto& N = Asset.Normals[I];
        const auto& UV = Asset.UV0[I];
        if (!Pos.IsFinite() || !N.IsFinite() || N.LengthSq() == 0 || !UV.IsFinite()) return false;
        auto& Vertex = Vertices.emplace_back();
        Vertex.Position[0] = Pos.X;
        Vertex.Position[1] = Pos.Y;
        Vertex.Position[2] = Pos.Z;
        Vertex.Normal[0] = N.X;
        Vertex.Normal[1] = N.Y;
        Vertex.Normal[2] = N.Z;
        Vertex.UV0[0] = UV.X;
        Vertex.UV0[1] = UV.Y;
        if (Tangents)
        {
            std::copy_n(Tangents->Data.data() + I * 4, 4, Vertex.Tangent);
            const FVec3 T{Vertex.Tangent[0], Vertex.Tangent[1], Vertex.Tangent[2]};
            if (!T.IsFinite() || N.Cross(T).LengthSq() == 0
                || !std::isfinite(Vertex.Tangent[3]) || Vertex.Tangent[3] == 0) return false;
        }
        else
        {
            // With no tangent stream the basis is defined by the normal.
            const auto T = (std::abs(N.Z) > .9f ? FVec3{0, 1, 0} : FVec3{0, 0, 1}).Cross(N).Normalized();
            Vertex.Tangent[0] = T.X;
            Vertex.Tangent[1] = T.Y;
            Vertex.Tangent[2] = T.Z;
        }
        // Streamed pages are encoded immediately. A fully expanded asset
        // otherwise defers encoding until upload, so preflight it here.
        if (ValidateDomain)
        {
            FQuantizedPosition Position;
            if (!QuantizePosition(Vertex.Position, *ValidateDomain, Position)
                || std::abs(UV.X) >= 65520.f || std::abs(UV.Y) >= 65520.f
                || !FQuantizedStreams::ValidBasis(Vertex)) return false;
        }
    }
    return true;
}

struct FCookedPool
{
    std::uint32_t VertexBase{}, IndexBase{}, PageBase{};
    std::uint16_t Domain = 0;
    std::vector<FNanoHierarchyNode> Nodes;

    bool Append(const FNanoMeshAsset& Asset, FScene& Out, FVirtualTree& Tree, std::uint32_t SourceCandidate,
                bool Sparse, const FVertexChannelStore* Extra)
    {
        if ((!Sparse && !FNanoMeshCodec::Validate(Asset)) || !Asset.RootPageCount || Asset.RootPageCount > Asset.Pages.size()
            || Asset.Positions.size() != Asset.Normals.size() || Asset.Positions.size() != Asset.UV0.size()
            || Asset.Positions.size() > UINT32_MAX - Out.Vertices.size()
            || Asset.Indices.size() > UINT32_MAX - Out.Indices.size()
            || Asset.Pages.size() > UINT32_MAX - Tree.Parents.size()) return false;
        // The v3 payload omits the derived node layer. Rebuild the exact same
        // four-wide ordering from its decoded, page-ordered cluster records.
        if (Asset.HierarchyNodes.empty())
        {
            FNanoHierarchyBuildStats Stats{};
            if (!BuildNanoMeshHierarchy(Asset, Nodes, &Stats) || Stats.RootCount != 1) return false;
        }
        else
        {
            if (Asset.HierarchyRootCount != 1) return false;
            Nodes = Asset.HierarchyNodes;
        }
        if (Nodes.empty()) return false;
        VertexBase = static_cast<std::uint32_t>(Out.Vertices.size());
        IndexBase = static_cast<std::uint32_t>(Out.Indices.size());
        PageBase = static_cast<std::uint32_t>(Tree.Parents.size());
        if (Out.QuantizationBounds.size() > UINT16_MAX) return false;
        Domain = static_cast<std::uint16_t>(Out.QuantizationBounds.size());
        if (!Private::NanoBounds(Asset, Out.QuantizationBounds.emplace_back())) return false;
        Out.Indices.insert(Out.Indices.end(), Asset.Indices.begin(), Asset.Indices.end());
        if (!Sparse && !AppendVertices(Asset, Out.Vertices.Edit(), Out.Channels, Extra, 0, &Out.QuantizationBounds.back())) return false;
        if (!Sparse) Out.VertexDomains.resize(Out.Vertices.size(), Domain);
        std::vector<std::uint32_t> Generators(Asset.Groups.size(), KVirtualRoot);
        for (const auto& Cluster : Asset.Clusters)
        {
            if (Cluster.PageIndex >= Asset.Pages.size() || Cluster.VertexOffset
                || (Cluster.GroupId != KVirtualRoot && Cluster.GroupId >= Asset.Groups.size())
                || (Cluster.GeneratingGroupId != KVirtualRoot && Cluster.GeneratingGroupId >= Asset.Groups.size()))
                return false;
            if (Cluster.GeneratingGroupId != KVirtualRoot)
                Generators[Cluster.GeneratingGroupId] =
                    std::min(Generators[Cluster.GeneratingGroupId], Cluster.PageIndex);
        }
        for (std::uint32_t Page = Asset.RootPageCount; Page < Asset.Pages.size(); ++Page)
        {
            const auto& Range = Asset.Pages[Page];
            if (!Range.ClusterCount || !Fits(Range.FirstCluster, Range.ClusterCount, Asset.Clusters.size())) return false;
            const auto Group = Asset.Clusters[Range.FirstCluster].GroupId;
            if (Group == KVirtualRoot || Generators[Group] >= Page) return false;
            // Promote the coarser page first. Group readiness additionally
            // enforces every other predecessor of a shared DAG child.
            const auto P = Generators[Group];
            Tree.Parents.push_back(P < Asset.RootPageCount ? KVirtualRoot : PageBase + (P - Asset.RootPageCount));
            Tree.SourcePages.push_back({SourceCandidate, Page, Range.FileOffset, Range.DiskBytes});
        }
        return true;
    }
};

bool ExpandSection(const FNanoSection& Input, const FCookedPool& Pool, const FCandidate& Anchor,
                   FScene& Out, FVirtualTree& Tree, bool Sparse)
{
    const auto& Asset = *Input.Asset;
    if (Anchor.Draw.ObjectIndex >= Out.Objects.size() || Anchor.Center[3] != -1 || Anchor.HalfSize[3] != KMaximum
        || !std::isfinite(Input.NormalizedError) || Input.NormalizedError < 0
        || Asset.Groups.size() > UINT32_MAX - Tree.GroupCount
        || Pool.Nodes.size() > UINT32_MAX - Tree.Nodes.size()
        || Asset.Clusters.size() > UINT32_MAX - Tree.Clusters.size()
        || Asset.Clusters.size() > UINT32_MAX - Out.Candidates.size()) return false;
    const auto& M = Out.Objects[Anchor.Draw.ObjectIndex].World;
    const auto NodeBase = static_cast<std::uint32_t>(Tree.Nodes.size());
    const auto ClusterBase = static_cast<std::uint32_t>(Tree.Clusters.size());
    const auto GroupBase = Tree.GroupCount;
    Tree.GroupCount += static_cast<std::uint32_t>(Asset.Groups.size());
    Tree.Instances.push_back({Anchor.Draw.ObjectIndex, NodeBase});
    for (const auto& Record : Pool.Nodes)
    {
        if (!Record.IsValid() || (Record.NumChildren && !Fits(Record.ChildrenStartIndex, Record.NumChildren, Pool.Nodes.size()))
            || (Record.ClusterCount && !Fits(Record.FirstCluster, Record.ClusterCount, Asset.Clusters.size())))
            return false;
        FVirtualNode N;
        const auto& S = Record.Bounds;
        for (unsigned I = 0; I < 3; ++I)
        {
            const FVec3 Row{M[I], M[I+4], M[I+8]};
            N.Center[I] = Row.Dot({S.X, S.Y, S.Z}) + M[I+12];
            N.HalfSize[I] = S.W * std::sqrt(Row.LengthSq());
        }
        N.ChildCount = Record.NumChildren;
        N.FirstChild = N.ChildCount ? NodeBase + Record.ChildrenStartIndex : 0;
        N.ClusterCount = Record.ClusterCount;
        N.FirstCluster = N.ClusterCount ? ClusterBase + Record.FirstCluster : 0;
        Tree.Nodes.push_back(N);
    }
    const auto Limit = [&](float Error)
    {
        return Error <= 0 ? KMaximum : std::min(KMaximum, (2 * Asset.TotalBounds.Radius * Input.NormalizedError) / Error);
    };
    for (const auto& Cluster : Asset.Clusters)
    {
        FVirtualCluster C;
        C.Candidate = static_cast<std::uint32_t>(Out.Candidates.size());
        auto& Item = Out.Candidates.emplace_back(Anchor);
        Item.Draw.VertexOffset = Pool.VertexBase;
        Item.Draw.IndexOffset = Sparse ? KVirtualRoot : Pool.IndexBase + Cluster.FirstIndex;
        Item.IndexCount = Cluster.IndexCount;
        if (!std::isfinite(Cluster.SelfError) || Cluster.SelfError < 0
            || !std::isfinite(Cluster.ParentError) || Cluster.ParentError < Cluster.SelfError) return false;
        if (Sparse)
        {
            // Keep metadata for GPU page requests, never any dummy geometry.
            for (unsigned I = 0; I < 3; ++I)
            {
                const FVec3 Row{M[I], M[I+4], M[I+8]};
                C.Center[I] = Row.Dot(Cluster.Bounds.Center) + M[I+12];
                C.HalfSize[I] = Cluster.Bounds.Radius * std::sqrt(Row.LengthSq());
            }
        }
        else if (!ClusterBox(Out, Item, C, Input.OneSided, &Cluster.Bounds)) return false;
        Tree.Clusters.push_back(C);
        FVirtualCut Cut;
        if (Cluster.PageIndex >= Asset.RootPageCount)
            Cut.Page = Pool.PageBase + (Cluster.PageIndex - Asset.RootPageCount);
        if (Cluster.GroupId != KVirtualRoot)
        {
            Cut.Group = GroupBase + Cluster.GroupId;
            Cut.MinSize = Limit(Cluster.ParentError);
        }
        if (Cluster.GeneratingGroupId != KVirtualRoot)
        {
            Cut.GeneratedBy = GroupBase + Cluster.GeneratingGroupId;
            Cut.MaxSize = Limit(Cluster.SelfError);
        }
        Tree.Cuts.push_back(Cut);
    }
    return true;
}
} // namespace

static bool ExpandNanoMesh(const FScene& Source, std::span<const FNanoSection> Sections, bool Sparse,
                       FScene& Expanded, FVirtualTree& Tree, std::string& Error)
{
    Error.clear();
    const auto Fail = [&Error](const char* Reason) { Error = Reason; return false; };
    if (Sections.empty() || !Source.Snapshot || Source.bRequiresVirtualCut) return Fail("Expected NanoMesh sections and a scene");
    if (!ValidDomains(Source)) return Fail("Invalid base mesh quantization domains");
    std::map<std::uint32_t, const FNanoSection*> Targets;
    std::map<std::pair<const FNanoMeshAsset*,const FVertexChannelStore*>, FCookedPool> Pools;
    for (const auto& Section : Sections)
    {
        if (!Section.Asset || Section.Candidate >= Source.Candidates.size()
            || !Targets.emplace(Section.Candidate, &Section).second)
            return Fail("Invalid or duplicate NanoMesh source candidate");
    }
    FScene Out;
    Out.Snapshot = Source.Snapshot;
    Out.Materials = Source.Materials;
    Out.MaterialDisplacements = Source.MaterialDisplacements;
    Out.Objects = Source.Objects;
    CopyIdentities(Source, Out);
    Out.Batches = Source.Batches;
    Out.QuantizationBounds = Source.QuantizationBounds;
    if (!Sparse)
    {
        Out.Vertices = Source.Vertices;
        Out.VertexDomains = Source.VertexDomains;
        Out.Channels = Source.Channels;
        Out.SkinChannels = Source.SkinChannels;
        Out.SkinVertices = Source.SkinVertices;
        Out.Indices = Source.Indices;
    }
    FVirtualTree Next;
    std::size_t Current = 0;
    for (auto& Batch : Out.Batches)
    {
        if (Batch.First != Current || !Batch.Count || Batch.Count > Source.Candidates.size() - Current)
            return Fail("Invalid source batch");
        const auto End = Current + Batch.Count;
        Batch.First = static_cast<std::uint32_t>(Out.Candidates.size());
        while (Current < End)
        {
            const auto Index = static_cast<std::uint32_t>(Current++);
            const auto& Anchor = Source.Candidates[Index];
            const auto It = Targets.find(Index);
            if (It == Targets.end())
            {
                Out.Candidates.push_back(Anchor);
                continue;
            }
            if (Batch.Geometry != EGeometry::Rigid) return Fail("NanoMesh requires a rigid section");
            const auto& Input = *It->second;
            auto [Found, Fresh] = Pools.try_emplace(std::make_pair(Input.Asset,Input.ExtraChannels.get()));
            if (Fresh && Out.QuantizationBounds.size() > UINT16_MAX) return Fail("NanoMesh 16-bit domain overflow");
            if (Fresh && !Found->second.Append(*Input.Asset, Out, Next, Index, Sparse, Input.ExtraChannels.get()))
                return Fail("Invalid NanoMesh payload, hierarchy, domain, page or attribute");
            if (!ExpandSection(Input, Found->second, Anchor, Out, Next, Sparse))
                return Fail("Invalid NanoMesh section or source LOD range");
        }
        Batch.Count = static_cast<std::uint32_t>(Out.Candidates.size() - Batch.First);
    }
    if (Current != Source.Candidates.size()) return Fail("Incomplete source coverage");
    Expanded = std::move(Out);
    Tree = std::move(Next);
    return true;
}

bool BuildNanoMeshTree(const FScene& Source, std::span<const FNanoSection> Sections,
                       FScene& Expanded, FVirtualTree& Tree, std::string& Error)
{
    return ExpandNanoMesh(Source, Sections, false, Expanded, Tree, Error);
}

static bool PublishGeometry(const FScene& Source, const FVirtualTree& Tree,
    std::span<const std::uint32_t> ResidentPages, std::uint64_t Revision,
    FVirtualGeometry& Result, std::string& Error, const std::shared_ptr<FVirtualRecords>& Data,
    std::span<const FStreamedCluster> Streamed)
{
    Error.clear();
    if (!Revision || !Source.Snapshot || Source.bRequiresVirtualCut || !ValidDomains(Source)
        || ResidentPages.size() > Tree.Parents.size()
        || (Data->BaseScene && Streamed.size() != Tree.Clusters.size()))
    {
        Error = "Invalid virtual geometry revision, snapshot or page set";
        return false;
    }
    Data->Pages.assign(ResidentPages.begin(), ResidentPages.end());
    FPublication Publish{Source, Tree, *Data, {}, {}, {}, Streamed};
    if (!Publish.BuildForest())
    {
        Error = "Invalid virtual tree, cluster ownership or page dependencies";
        return false;
    }
    auto Pool = std::make_shared<FScene>();
    if (!Publish.Pack(*Pool))
    {
        Error = "Invalid resident cluster or draw range";
        return false;
    }
    Pool->bRequiresVirtualCut = true;
    Data->Scene = Pool;
    Data->Parents = Tree.Parents;
    auto Packet = std::make_shared<FVirtualPacket>(FVirtualPacket{Data, Revision});
    Result = {std::move(Pool), std::move(Packet), {}, {}, Data->FeedbackBytes()};
    return true;
}

bool PrepareVirtualGeometry(const FScene& Source, const FVirtualTree& Tree,
    std::span<const std::uint32_t> ResidentPages, std::uint64_t Revision,
    FVirtualGeometry& Result, std::string& Error)
{
    return PublishGeometry(Source, Tree, ResidentPages, Revision, Result, Error,
                           std::make_shared<FVirtualRecords>(), {});
}

static bool SelectPages(const FVirtualGeometry& Current, std::span<const std::uint32_t> Feedback,
    std::uint32_t PageBudget, std::uint32_t InstallBudget, std::vector<std::uint32_t>& NextPages,
    std::string& Error, std::span<const std::uint64_t> Costs, std::uint64_t Available)
{
    Error.clear();
    const auto* Data = Current.Packet ? Current.Packet->Records.get() : nullptr;
    if (!Data || Current.Scene != Data->Scene || Feedback.size_bytes() != Data->FeedbackBytes()
        || Feedback[0] != static_cast<std::uint32_t>(Current.Packet->Revision)
        || Feedback[1] != static_cast<std::uint32_t>(Current.Packet->Revision >> 32u)
        || Feedback[2] != Data->Parents.size() || Feedback[3] > Data->Clusters.size())
    {
        Error = "Incomplete, foreign or stale virtual feedback";
        return false;
    }

    const auto Hits = Feedback.subspan(KVirtualFeedbackHeader);
    if (std::accumulate(Hits.begin(), Hits.end(), std::uint64_t{}) > Data->Nodes.size() + Data->Clusters.size())
    {
        Error = "Invalid virtual geometry demand count";
        return false;
    }
    // Off-screen siblings still belong to one replacement group. Promote
    // all parts together or one cold sibling could block refinement forever.
    std::vector<std::uint32_t> Folded;
    if (!Data->PageGroups.empty())
    {
        Folded.assign(Hits.begin(), Hits.end());
        for (const auto& Group : Data->PageGroups)
        {
            std::uint32_t Peak = 0;
            for (const auto Page : Group) Peak = std::max(Peak, Hits[Page]);
            for (const auto Page : Group) Folded[Page] = std::max(Folded[Page], Peak);
        }
    }
    if (!Streaming::PlanPages(Data->Parents, Folded.empty() ? Hits : std::span<const std::uint32_t>(Folded),
                              Data->Pages, PageBudget, InstallBudget, NextPages, Costs, Available))
    {
        Error = "Invalid demand or page dependencies";
        return false;
    }
    return true;
}
bool PlanVirtualPages(const FVirtualGeometry& Current, std::span<const std::uint32_t> Feedback,
    std::uint32_t PageBudget, std::uint32_t InstallBudget, std::vector<std::uint32_t>& NextPages,
    std::string& Error)
{
    return SelectPages(Current, Feedback, PageBudget, InstallBudget, NextPages, Error, {}, UINT64_MAX);
}
#include "VirtualGeometryStreaming.inl"
} // namespace Maho::GPUDriven
