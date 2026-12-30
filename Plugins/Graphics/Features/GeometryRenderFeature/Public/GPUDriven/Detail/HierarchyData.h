// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <GPUDriven/Hierarchy.h>
#include <utility>

namespace Maho::GPUDriven
{
class FHierarchy
{
public:
    struct FNode
    {
        FShaderFloat3 Min;
        std::uint32_t End;
        FShaderFloat3 Max;
        std::uint32_t Candidate;
    };
    static_assert(sizeof(FNode) == 32);
    struct FTopology
    {
        std::vector<std::uint32_t> Roots;
        std::vector<std::uint32_t> Leaves; // Candidate row -> DFS node.
        std::vector<std::uint32_t> Parents; // CPU only. Root has no parent.
    };
    using FNodes = std::vector<FNode>;
    static constexpr std::size_t BlockBytes = 4096;
    struct FRecycle;
    struct FMirror
    {
        std::shared_ptr<FRecycle> Pool;
        FNodes Array;
        std::vector<std::uint64_t> Blocks;
        std::uint64_t Revision{};
        bool Complete{};
        ~FMirror();
    };
    struct FRefitStats
    {
        std::uint32_t ComparedRows{}, ChangedLeaves{}, InternalVisits{};
        bool Dense{};
        std::size_t CopiedBytes{};
    };

    FHierarchy(std::shared_ptr<const FScene> InScene, std::shared_ptr<const FTopology> InTopology,
               std::shared_ptr<const FNodes> InNodes)
        : FHierarchy(std::move(InScene), std::move(InTopology), std::move(InNodes), {}) {}
    FHierarchy(std::shared_ptr<const FScene> InScene, std::shared_ptr<const FTopology> InTopology,
               std::shared_ptr<const FNodes> InNodes, FRefitStats InStats,
               std::shared_ptr<const FMirror> InMirror = {})
        : Scene(std::move(InScene)), Topology(std::move(InTopology)), Storage(std::move(InNodes)),
          Nodes(*Storage), Roots(Topology->Roots), Refit(InStats), Mirror(std::move(InMirror)) {}

    const std::shared_ptr<const FScene> Scene;
    const std::shared_ptr<const FTopology> Topology;
    const std::shared_ptr<const FNodes> Storage;
    const std::span<const FNode> Nodes;
    const std::span<const std::uint32_t> Roots;
    const FRefitStats Refit;
    const std::shared_ptr<const FMirror> Mirror;
};
} // namespace Maho::GPUDriven
