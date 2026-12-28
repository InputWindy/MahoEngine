// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/VirtualGeometry.h>
#include <GPUDriven/Detail/QuantizedStreams.h>
#include <unordered_map>

namespace Maho::GPUDriven
{
struct FVirtualNodeData
{
    FShaderFloat3 Center;
    float RefineAbove;
    FShaderFloat3 HalfSize;
    std::uint32_t Page;
    std::uint32_t FirstChild, ChildCount, FirstCluster, ClusterCount;
    std::uint32_t ChildrenResident;
    float Displacement = 0;
    // The instance writes its LOD metric once, after the queue storage.
    // Non-cooked replacement trees keep using their per-node metric.
    std::uint32_t ProjectionWord = 0;
    float MinSize = -1;
};
struct FVirtualClusterData
{
    FShaderFloat3 Center;
    std::uint32_t Candidate;
    FShaderFloat3 HalfSize;
    std::uint32_t VisibilityMask;
    FShaderFloat4 Cone;
    std::uint32_t ProjectionWord = 0;
    float MinSize = -1;
    float MaxSize = std::numeric_limits<float>::max();
    std::uint32_t Page = KVirtualRoot;
    float Displacement = 0;
    float SphereRadius = 0;
    std::uint32_t SphereSlot = 0;
    std::uint32_t Participation = 0;
};
struct FVirtualRootData
{
    std::uint32_t Root;
    std::uint32_t VisibilityMask;
    FShaderFloat3 AnchorCenter{}, AnchorHalf{};
    std::uint32_t Participation = 0;
};
static_assert(sizeof(FVirtualRootData) == 36 && offsetof(FVirtualRootData, Participation) == 32 && sizeof(FVirtualNodeData) == 64 && sizeof(FVirtualClusterData) == 80);
static_assert(offsetof(FVirtualNodeData, ProjectionWord) == 56 && offsetof(FVirtualClusterData, ProjectionWord) == 48
    && offsetof(FVirtualClusterData, SphereSlot) == 72 && offsetof(FVirtualRootData, AnchorHalf) == 20);

inline constexpr std::uint32_t KVirtualFeedbackHeader = 4;

// Converted once per page installation. Keep a strong reference while
// comparing identities across slots so a recycled address cannot alias.
struct FVirtualGeometryChunk
{
    FQuantizedStreams Packed;
    std::uint16_t Domain = 0;
    std::vector<std::uint32_t> Indices; // Relative to this window's VertexBase.
};
struct FVirtualWindow
{
    std::uint32_t VertexBase = 0, IndexBase = 0;
    std::shared_ptr<const FVirtualGeometryChunk> Geometry;
    std::uint32_t ChannelBase = 0; // in words, relative to the streamed payload
};
struct FVirtualRecords
{
    std::shared_ptr<const FScene> Scene;
    // Only file-backed cuts have a BaseScene. Its ordinary geometry is a
    // persistent prefix. The windows following it are ordered by VertexBase
    // and need not be contiguous. Capacities include the prefix in elements.
    std::shared_ptr<const FScene> BaseScene;
    std::vector<FVirtualWindow> Windows;
    std::uint32_t VertexCapacity = 0, IndexCapacity = 0;
    std::uint32_t ChannelCapacity = 0; // in words, excluding the base scene
    std::vector<FVirtualRootData> Instances;
    std::vector<FVirtualNodeData> Nodes;
    std::vector<FVirtualClusterData> Clusters;
    std::vector<std::uint32_t> InitialMask;
    std::vector<std::uint32_t> Parents;
    std::vector<std::uint32_t> Pages;
    std::vector<std::vector<std::uint32_t>> PageGroups;
    // A tight static occlusion sphere cannot represent an animated cluster.
    bool HasDisplacement = false;
    std::uint32_t Levels = 0;
    std::uint32_t SphereCount = 0;

    [[nodiscard]] std::uint64_t FeedbackBytes() const noexcept
    {
        return (KVirtualFeedbackHeader + Parents.size()) * sizeof(std::uint32_t);
    }
};
struct FVirtualPacket
{
    std::shared_ptr<const FVirtualRecords> Records;
    std::uint64_t Revision = 0;
};
} // namespace Maho::GPUDriven
