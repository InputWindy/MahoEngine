// Adapted from Maho2 GPUDriven and SpatialAccel (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <GPUDriven/Detail/HierarchyData.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <algorithm>
#include <mutex>

namespace Maho::GPUDriven
{
// At most one spare contiguous allocation per refit lineage. Its actual
// block revisions can differ from the direct predecessor in either
// direction (skipped frames, branches or out-of-order retirement).
struct FHierarchy::FRecycle
{
    std::mutex Mutex;
    FNodes Spare;
    std::vector<std::uint64_t> Blocks;
    std::uint64_t Last{};
};

FHierarchy::FMirror::~FMirror()
{
    if (!Pool || !Complete) return;
    std::scoped_lock Lock(Pool->Mutex);
    if (!Pool->Spare.empty()) return;
    Pool->Spare = std::move(Array);
    Pool->Blocks = std::move(Blocks);
}

namespace
{
constexpr auto BlockNodes = FHierarchy::BlockBytes/sizeof(FHierarchy::FNode);
static_assert(BlockNodes * sizeof(FHierarchy::FNode) == FHierarchy::BlockBytes);

std::shared_ptr<FHierarchy::FMirror> ForkNodes(const FHierarchy& Old, FHierarchy::FRefitStats& Stats)
{
    auto Copy = std::make_shared<FHierarchy::FMirror>();
    if (Old.Mirror)
    {
        auto& Pool = *Old.Mirror->Pool;
        std::scoped_lock Lock(Pool.Mutex);
        if (Pool.Last < UINT64_MAX)
        {
            Copy->Pool = Old.Mirror->Pool;
            Copy->Revision = ++Pool.Last;
            Copy->Array.swap(Pool.Spare);
            Copy->Blocks.swap(Pool.Blocks);
        }
    }
    if (!Copy->Pool)
    {
        Copy->Pool = std::make_shared<FHierarchy::FRecycle>();
        Copy->Revision = ++Copy->Pool->Last;
        Copy->Blocks.resize((Old.Nodes.size()+BlockNodes-1)/BlockNodes);
    }
    if (Copy->Array.empty())
    {
        Copy->Array = *Old.Storage;
        Stats.CopiedBytes = Old.Nodes.size_bytes();
        if (Old.Mirror && Old.Mirror->Pool == Copy->Pool) Copy->Blocks = Old.Mirror->Blocks;
    }
    else for (std::size_t I=0; I<Copy->Blocks.size(); ++I)
    {
        if (Copy->Blocks[I] == Old.Mirror->Blocks[I]) continue;
        const auto Start = I*BlockNodes;
        const auto Count = std::min(BlockNodes, Old.Nodes.size()-Start);
        std::copy_n(Old.Nodes.data()+Start, Count, Copy->Array.data()+Start);
        Copy->Blocks[I] = Old.Mirror->Blocks[I];
        Stats.CopiedBytes += Count*sizeof(FHierarchy::FNode);
    }
    return Copy;
}

FAabb3 Bounds(const FCandidate& C)
{
    const auto& P = C.Center;
    const auto& E = C.HalfSize;
    if (E[0] < 0 || E[1] < 0 || E[2] < 0) return {};
    return FAabb3::FromCenterExtent({P[0], P[1], P[2]}, {E[0], E[1], E[2]});
}

// A preorder parent has a smaller index than either child. A descending
// frontier therefore finalizes both children before visiting a parent, even
// for unbalanced trees and overlapping dirty paths.
bool RefitParent(FHierarchy::FNodes& Nodes, std::uint32_t I)
{
    auto& Node = Nodes[I];
    const auto& A = Nodes[I+1];
    const auto& B = Nodes[A.End];
    bool Changed = false;
    for (unsigned Axis = 0; Axis < 3; ++Axis)
    {
        const auto Lo = std::min(A.Min[Axis], B.Min[Axis]);
        const auto Hi = std::max(A.Max[Axis], B.Max[Axis]);
        if (Node.Min[Axis] != Lo || Node.Max[Axis] != Hi) Changed = true;
        Node.Min[Axis] = Lo;
        Node.Max[Axis] = Hi;
    }
    return Changed;
}

std::shared_ptr<const FHierarchy> Refit(std::shared_ptr<const FScene> Scene, const FHierarchy& Old)
{
    std::shared_ptr<FHierarchy::FMirror> Changed;
    FHierarchy::FRefitStats Stats;
    const auto& Leaves = Old.Topology->Leaves;
    const auto& Parents = Old.Topology->Parents;
    // Bound the sparse frontier. Dense edits use the original linear pass
    // instead of maintaining a large heap. An older topology is valid too.
    const auto Limit = Parents.size() == Old.Nodes.size()
        ? std::max<std::size_t>(8, Leaves.size()/64) : 0;
    std::vector<std::uint32_t> Frontier;
    std::vector<std::uint8_t> Dirty;
    bool Invalid = false;
    // Page identity skips only immutable shared data. A new producer, reorder,
    // or rebase compares actual bounds at each potentially changed row.
    Scene->Candidates.VisitChangedPages(Old.Scene->Candidates, [&](std::size_t Page, auto Now, auto Before)
    {
        if (Invalid) return;
        Stats.ComparedRows += static_cast<std::uint32_t>(Now.size());
        for (std::size_t J = 0; J < Now.size(); ++J)
        {
            const auto& A = Before[J];
            const auto& B = Now[J];
            if (A.Center[0] == B.Center[0] && A.Center[1] == B.Center[1] && A.Center[2] == B.Center[2]
                && A.HalfSize[0] == B.HalfSize[0] && A.HalfSize[1] == B.HalfSize[1] && A.HalfSize[2] == B.HalfSize[2])
                continue;
            const auto Box = Bounds(B);
            if (!Box.IsValid()) { Invalid = true; return; }
            if (!Changed) Changed = ForkNodes(Old, Stats);
            const auto Leaf = Leaves[Page * TSceneRows<FCandidate>::PageSize + J];
            Changed->Blocks[Leaf/BlockNodes] = Changed->Revision;
            auto& Node = Changed->Array[Leaf];
            Node.Min = {Box.Min.X, Box.Min.Y, Box.Min.Z};
            Node.Max = {Box.Max.X, Box.Max.Y, Box.Max.Z};
            if (++Stats.ChangedLeaves <= Limit)
                Frontier.push_back(Leaf);
            else
            {
                if (!Stats.Dense)
                {
                    Stats.Dense = true;
                    Dirty.resize(Old.Nodes.size());
                    for (auto Index : Frontier) Dirty[Index] = 1;
                }
                Dirty[Leaf] = 1;
            }
        }
    });
    if (Invalid) return {};
    if (!Changed) return std::make_shared<FHierarchy>(std::move(Scene), Old.Topology, Old.Storage, Stats, Old.Mirror);

    auto& Nodes = Changed->Array;
    const auto Update = [&](std::uint32_t I)
    {
        Changed->Blocks[I/BlockNodes] = Changed->Revision;
        return RefitParent(Nodes, I);
    };
    if (Stats.Dense)
    {
        for (auto I = static_cast<std::uint32_t>(Nodes.size()); I-- > 0;)
        {
            if (Nodes[I].Candidate != UINT32_MAX) continue;
            ++Stats.InternalVisits;
            if (Dirty[I+1] || Dirty[Nodes[I+1].End]) Dirty[I] = Update(I);
        }
    }
    else if (Nodes.size() > 1)
    {
        for (auto& Index : Frontier) Index = Parents[Index];
        std::make_heap(Frontier.begin(), Frontier.end());
        while (!Frontier.empty())
        {
            const auto I = Frontier.front();
            do
            {
                std::pop_heap(Frontier.begin(), Frontier.end());
                Frontier.pop_back();
            } while (!Frontier.empty() && Frontier.front() == I);
            ++Stats.InternalVisits;
            if (Update(I) && I != 0)
            {
                Frontier.push_back(Parents[I]);
                std::push_heap(Frontier.begin(), Frontier.end());
            }
        }
    }
    // Only a completed refit can donate its spare after the last old
    // storage reference (including a graph or capture) goes away.
    Changed->Complete = true;
    std::shared_ptr<const FHierarchy::FNodes> Storage(Changed, &Nodes);
    return std::make_shared<FHierarchy>(std::move(Scene), Old.Topology, std::move(Storage), Stats, std::move(Changed));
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
    Topology->Parents.assign(Source.size(), UINT32_MAX);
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
        else
        {
            Topology->Parents[I+1] = I;
            Topology->Parents[Source[I+1].End] = I;
        }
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
