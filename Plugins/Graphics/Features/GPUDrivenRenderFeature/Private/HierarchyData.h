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
    };
    using FNodes = std::vector<FNode>;

    FHierarchy(std::shared_ptr<const FScene> InScene, std::shared_ptr<const FTopology> InTopology,
               std::shared_ptr<const FNodes> InNodes)
        : Scene(std::move(InScene)), Topology(std::move(InTopology)), Storage(std::move(InNodes)),
          Nodes(*Storage), Roots(Topology->Roots) {}

    const std::shared_ptr<const FScene> Scene;
    const std::shared_ptr<const FTopology> Topology;
    const std::shared_ptr<const FNodes> Storage;
    const std::span<const FNode> Nodes;
    const std::span<const std::uint32_t> Roots;
};
} // namespace Maho::GPUDriven
