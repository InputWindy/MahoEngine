// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/Backend.h>
#include <RDG/IRDG.h>
#include <limits>

namespace Maho { struct FNanoMeshAsset; }

namespace Maho::GPUDriven
{
inline constexpr std::uint32_t KVirtualRoot = UINT32_MAX;

// A cluster refers to a rigid draw candidate in the input geometry pool.
// Bounds are relative to the snapshot origin. Optional cone.xyz points along
// the world normal cone axis, cone.w is sin(half angle), negative disables.
// Only supply a cone for one-sided geometry.
struct FVirtualCluster
{
    std::uint32_t Candidate = 0;
    FShaderFloat3 Center{}, HalfSize{};
    FShaderFloat4 Cone{0, 0, 0, -1};
    // Optional conservative NanoMesh sphere about Center. Zero keeps the
    // anchor AABB. Must enclose the decoded, transformed cluster vertices.
    float SphereRadius = 0;
};

// A tree of replacement sets, at most four children per node. Children live
// together on RefinementPage, or are permanently available with KVirtualRoot.
// The cut emits either this node's cluster range or its children, never both.
// Clusters are also allowed on internal nodes as a coarse representation.
// A pure grouping node with no clusters always descends. Root data is pinned.
struct FVirtualNode
{
    FShaderFloat3 Center{}, HalfSize{};
    float RefineAbove = 0; // projected dimension / viewport dimension, max(x,y)
    std::uint32_t FirstChild = 0, ChildCount = 0;
    std::uint32_t FirstCluster = 0, ClusterCount = 0;
    std::uint32_t RefinementPage = KVirtualRoot;
};

struct FVirtualInstance
{
    std::uint32_t ObjectIndex = 0, Root = 0;
};

// A routed NanoMesh cluster belongs to one parent replacement group and
// can in turn be the product of a finer group. Split a group only when every
// member page and all its coarser predecessors are available.
struct FVirtualCut
{
    std::uint32_t Page = KVirtualRoot, Group = KVirtualRoot, GeneratedBy = KVirtualRoot;
    float MinSize = -1, MaxSize = std::numeric_limits<float>::max();
};

struct FVirtualPageSource
{
    std::uint32_t Candidate = 0, AssetPage = 0;
    std::uint64_t Offset = 0, Bytes = 0;
};

struct FVirtualTree
{
    std::vector<FVirtualInstance> Instances;
    std::vector<FVirtualNode> Nodes;
    std::vector<FVirtualCluster> Clusters;
    // Parent page id or KVirtualRoot. All page ids are local to this tree.
    std::vector<std::uint32_t> Parents;
    std::vector<FVirtualCut> Cuts; // Empty for simple replacement trees.
    std::uint32_t GroupCount = 0;
    std::vector<FVirtualPageSource> SourcePages; // Logical page -> NanoMesh v3 block.
};

struct FVirtualPacket;
struct FVirtualGeometry
{
    std::shared_ptr<const FScene> Scene;
    std::shared_ptr<const FVirtualPacket> Packet;
    // Optional host-owned GpuToCpu / TransferDst buffer of FeedbackBytes bytes.
    // Supply a separate destination per outstanding publication. Do not read
    // it or recycle it until that graph's GPU writes are known to have retired.
    FRHIBufferHandle FeedbackDestination{};
    FShaderFloat3 Eye{}; // relative to the same snapshot origin as the bounds
    std::uint64_t FeedbackBytes = 0;
};

struct FVirtualGeometryOutput
{
    FRDGBufferHandle Mask{};     // prefix of one uint per candidate, including ordinary geometry
    FRDGBufferHandle Feedback{}; // revision and per-page demand counters
    std::uint64_t FeedbackBytes = 0;
    bool HasOcclusionSpheres = false; // Selected NanoMesh spheres follow the mask in the same buffer.
};

// Turn the published rigid LODs into a replacement tree. Sections are leaf
// clusters. A producer with finer meshlet clusters may supply its own tree.
// These CPU entry points borrow arguments only during the call. No device,
// service, driver or ECS is required. Allocation exceptions may propagate.
[[nodiscard]] bool BuildVirtualTree(const FScene& Source, FVirtualTree& Tree, std::string& Error);

// Replace a single-LOD rigid section with the cooked cluster DAG. Each
// section keeps its own material and instance transform. The same immutable
// asset can serve many instances. Its data is borrowed only during expansion.
// The anchor's conservative bounds must cover its replacement and all WPO.
// The feature validates WPO against resident clusters, pads their tight BVH
// during culling and leaves the anchor's screen-size metric unchanged.
struct FNanoSection
{
    std::uint32_t Candidate = 0;
    const FNanoMeshAsset* Asset = nullptr;
    float NormalizedError = 0.001f;
    bool OneSided = false;
    // Optional immutable streams indexed in *decoded* global vertex order.
    // One dense range. No overlap with NMC3 UV1, Color or Custom0.
    std::shared_ptr<const FVertexChannelStore> ExtraChannels{};
};
[[nodiscard]] bool BuildNanoMeshTree(const FScene& Source, std::span<const FNanoSection> Sections,
    FScene& Expanded, FVirtualTree& Tree, std::string& Error);

// Publish an immutable cut of the source pool for one residency set. Only
// resident geometry is packed, all other draw kinds remain ordinary. The host
// supplies a distinct nonzero revision for each streaming publication and
// uses Result.Scene as the FView scene. Invalid inputs leave Result unchanged.
[[nodiscard]] bool PrepareVirtualGeometry(const FScene& Source, const FVirtualTree& Tree,
    std::span<const std::uint32_t> ResidentPages, std::uint64_t Revision,
    FVirtualGeometry& Result, std::string& Error);

// Consume only completed feedback for this publication. Fold demand by page,
// prioritize parents before children and maintain a bounded residency set.
// PrepareVirtualGeometry applies the returned plan on the next publication.
// Neither this function nor the feature performs an implicit GPU wait.
[[nodiscard]] bool PlanVirtualPages(const FVirtualGeometry& Current,
    std::span<const std::uint32_t> Feedback, std::uint32_t PageBudget, std::uint32_t InstallBudget,
    std::vector<std::uint32_t>& NextPages, std::string& Error);
} // namespace Maho::GPUDriven
