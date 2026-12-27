// Adapted from Maho2 GPUDriven and SpatialAccel (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <GPUDriven/Detail/HierarchyData.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <algorithm>

namespace Maho::GPUDriven
{
namespace
{
FAabb3 Bounds(const FCandidate& C)
{
    const auto& P = C.Center;
    const auto& E = C.HalfSize;
    if (E[0] < 0 || E[1] < 0 || E[2] < 0) return {};
    return FAabb3::FromCenterExtent({P[0], P[1], P[2]}, {E[0], E[1], E[2]});
}

// Same-count refits keep both DFS escape indices and the GPU frontier.
// Compare contiguous candidate rows, including the case of reordered objects
// or rebased world coordinates. No mutable index or previous scene is retained.
std::shared_ptr<const FHierarchy> Refit(std::shared_ptr<const FScene> Scene, const FHierarchy& Old)
{
    std::shared_ptr<FHierarchy::FNodes> Changed;
    std::vector<std::uint8_t> Dirty;
    const auto& Leaves = Old.Topology->Leaves;
    for (std::size_t I = 0; I < Leaves.size(); ++I)
    {
        const auto& A = Old.Scene->Candidates[I];
        const auto& B = Scene->Candidates[I];
        if (A.Center[0] == B.Center[0] && A.Center[1] == B.Center[1] && A.Center[2] == B.Center[2]
            && A.HalfSize[0] == B.HalfSize[0] && A.HalfSize[1] == B.HalfSize[1] && A.HalfSize[2] == B.HalfSize[2])
            continue;
        const auto Box = Bounds(B);
        if (!Box.IsValid()) return {};
        if (!Changed)
        {
            Changed = std::make_shared<FHierarchy::FNodes>(*Old.Storage);
            Dirty.resize(Old.Nodes.size());
        }
        const auto Leaf = Leaves[I];
        auto& Node = (*Changed)[Leaf];
        Node.Min = {Box.Min.X, Box.Min.Y, Box.Min.Z};
        Node.Max = {Box.Max.X, Box.Max.Y, Box.Max.Z};
        Dirty[Leaf] = 1;
    }
    if (!Changed) return std::make_shared<FHierarchy>(std::move(Scene), Old.Topology, Old.Storage);

    // RefitBvh walks reverse preorder, so both children precede each parent.
    // Stop propagation wherever the exact union is unchanged.
    auto& Nodes = *Changed;
    for (std::size_t I = Nodes.size(); I-- > 0;)
    {
        auto& Node = Nodes[I];
        if (Node.Candidate != UINT32_MAX) continue;
        const auto First = I + 1;
        const auto Second = Nodes[First].End;
        if (!Dirty[First] && !Dirty[Second]) continue;
        const auto& A = Nodes[First];
        const auto& B = Nodes[Second];
        for (unsigned Axis = 0; Axis < 3; ++Axis)
        {
            const auto Lo = std::min(A.Min[Axis], B.Min[Axis]);
            const auto Hi = std::max(A.Max[Axis], B.Max[Axis]);
            if (Node.Min[Axis] != Lo || Node.Max[Axis] != Hi) Dirty[I] = 1;
            Node.Min[Axis] = Lo;
            Node.Max[Axis] = Hi;
        }
    }
    return std::make_shared<FHierarchy>(std::move(Scene), Old.Topology, std::move(Changed));
}
} // namespace

std::shared_ptr<const FHierarchy> BuildHierarchy(std::shared_ptr<const FScene> Scene,
    ISpatialAccelService& Service, const std::shared_ptr<const FHierarchy>& Previous)
{
    if (!Scene || Scene->Candidates.empty() || Scene->Candidates.size() > UINT32_MAX / 16) return {};
    const auto Count = static_cast<std::uint32_t>(Scene->Candidates.size());
    if (Previous && Previous->Scene == Scene) return Previous;
    if (Previous && Previous->Topology->Leaves.size() == Count)
        return Refit(std::move(Scene), *Previous);
    const auto Release = [&Service](ISpatialIndex* Index) noexcept
    {
        try { (void)Service.DestroyIndex(Index); }
        catch (...) {} // Preserve an existing exception during stack unwinding.
    };
    std::unique_ptr<ISpatialIndex, decltype(Release)> Tree(
        Service.CreateIndex({ESpaceDimType::Space3D, Count, 0.f, 0.f, "GPUDriven.TLAS"}), Release);
    if (!Tree) return {};
    for (std::uint32_t I = 0; I < Count; ++I)
    {
        const auto Box = Bounds(Scene->Candidates[I]);
        if (!Box.IsValid() || !Tree->Insert(Box, I).IsValid()) return {};
    }
    std::vector<FSpatialBvhNode> Source;
    if (!Tree->ExportHierarchy(Source) || Source.size() != 2u * Count - 1 || Source[0].End != Source.size()) return {};
    if (!Service.DestroyIndex(Tree.release())) return {};
    auto Topology = std::make_shared<FHierarchy::FTopology>();
    Topology->Leaves.assign(Count, UINT32_MAX);
    auto Nodes = std::make_shared<FHierarchy::FNodes>();
    Nodes->reserve(Source.size());
    std::uint32_t End = 0;
    for (std::uint32_t I = 0; I < Source.size(); ++I)
    {
        const auto& N = Source[I];
        if (N.End <= I || N.End > Source.size() || !N.Bounds.IsValid()) return {};
        if (N.Proxy.IsValid())
        {
            if (N.End != I + 1 || N.UserData >= Count || Topology->Leaves[N.UserData] != UINT32_MAX
                || !N.Bounds.Contains(Bounds(Scene->Candidates[N.UserData]))) return {};
            Topology->Leaves[N.UserData] = I;
        }
        else if (I + 1 >= N.End || Source[I + 1].End <= I + 1 || Source[I + 1].End >= N.End
            || Source[Source[I + 1].End].End != N.End || !N.Bounds.Contains(Source[I + 1].Bounds)
            || !N.Bounds.Contains(Source[Source[I + 1].End].Bounds)) return {};
        // Partition the DFS frontier. Each lane follows its own escape links
        // over at most 32 leaves. No per-thread traversal stack is needed.
        if (I >= End && N.End - I <= 63)
        {
            Topology->Roots.push_back(I);
            End = N.End;
        }
        const auto Lo = N.Bounds.Min, Hi = N.Bounds.Max;
        Nodes->push_back({{Lo.X,Lo.Y,Lo.Z}, N.End, {Hi.X,Hi.Y,Hi.Z},
            N.Proxy.IsValid() ? static_cast<std::uint32_t>(N.UserData) : UINT32_MAX});
    }
    if (std::ranges::find(Topology->Leaves, UINT32_MAX) != Topology->Leaves.end()) return {};
    return std::make_shared<FHierarchy>(std::move(Scene), std::move(Topology), std::move(Nodes));
}
} // namespace Maho::GPUDriven
