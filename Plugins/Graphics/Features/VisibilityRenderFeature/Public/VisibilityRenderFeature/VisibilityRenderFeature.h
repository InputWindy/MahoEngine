// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/View.h>
#include <tuple>
#include <vector>

namespace Maho::GPUDriven
{
// Borrowed for graph declaration. No CPU view escapes into recording tasks.
// The first entry is the main camera. Captures retain their original indices.
struct FSelectionInput
{
    const FView* View{};
    FRHIExtent2D Extent{};
    FRDGTextureHandle Previous{};
    bool Resolve = false;
};

struct FSelectionInputs
{
    static constexpr bool bDeclarationOnly = true;
    FRDGBufferHandle Candidates, Windows, Rows;
    FRDGBufferHandle Nodes, Roots, Instances, NanoNodes, Clusters, Ownership;
    std::uint32_t Blends = 0;
    // Windows contains batch starts, then optional program starts followed
    // by one counter index per candidate (UINT32_MAX for unsplit batches).
    std::uint32_t ExtraCommands{}, ExtraCounters{}, DeformedBlends{};
    bool EnableResolve = false;
    std::vector<FSelectionInput> Views;
};

struct FSelection
{
    FOutput Solid{};
    FOutput Masked{};
};

// Only declaration-time operations that cannot be performed in the first
// visibility pass. Implementations own shader handles; consumers borrow
// the interface until the end of declaration.
class IVisibilityQueries
{
public:
    virtual ~IVisibilityQueries() = default;
    virtual bool Retest(const FRenderFrameContext&, const FSelectionInputs&, std::size_t,
                        FRDGTextureHandle, const FOutput&, FSelection&) const = 0;
    virtual bool Compact(const FRenderFrameContext&, const FView&, std::size_t ViewIndex, FRDGBufferHandle, FRDGBufferHandle,
                         FRDGBufferHandle, std::uint32_t, FOutput&, FOutput&) const = 0;
};
struct FSelectedViews
{
    static constexpr bool bDeclarationOnly = true;
    std::vector<FSelection> Views;
    const IVisibilityQueries* Backend{}; // for a second cut against this graph's HZB
};

class FSelectionBackend : public IVisibilityQueries
{
public:
    bool Initialize(const FRenderContext&, bool BVH, bool NanoMesh, bool History);
    bool Record(const FRenderFrameContext&, const FSelectionInputs&, FSelectedViews&) const;
    bool Retest(const FRenderFrameContext&, const FSelectionInputs&, std::size_t,
                FRDGTextureHandle, const FOutput&, FSelection&) const override;
    bool Compact(const FRenderFrameContext&, const FView&, std::size_t ViewIndex, FRDGBufferHandle, FRDGBufferHandle,
                 FRDGBufferHandle, std::uint32_t, FOutput&, FOutput&) const override;
    struct FState;
private:
    std::shared_ptr<const FState> State;
};

template<bool BVH, bool NanoMesh, bool History>
struct TVisibilityTraits
{
    using FInput = FSelectionInputs;
    using FOutput = FSelectedViews;
    using FConsumes = std::tuple<FInput>;
    using FProduces = std::tuple<FOutput, THistoryMode<History>>;
    static constexpr bool bHistory = History;
    struct FBackend : FSelectionBackend
    {
        bool Initialize(const FRenderContext& Ctx)
        {
            return FSelectionBackend::Initialize(Ctx, BVH, NanoMesh, History);
        }
    };
    static constexpr std::string_view Name = BVH ? "Visibility.GPUBVH" : "Visibility.GPU";
    static constexpr int Order = 1;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        FRenderRequirements R{};
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinComputeWorkGroupInvocations = 64;
        R.MinComputeWorkGroupSize = {64, 1, 1};
        R.MinComputeWorkGroupCount = {1, 1, 1};
        R.MinPushConstantBytes = 92;
        R.MinStorageBufferRange = sizeof(FCandidate);
        return R;
    }();
};

template<class TTraits>
using TVisibilityRenderFeature = TGraphRenderFeature<TTraits>;
} // namespace Maho::GPUDriven
