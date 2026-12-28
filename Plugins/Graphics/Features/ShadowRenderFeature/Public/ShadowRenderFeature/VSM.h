// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ShadowRenderFeature/ShadowRenderFeature.h>
#include <ShadowRenderFeature/VirtualCasters.h>
#include <ShadowRenderFeature/VSMSampling.h>
#include <VirtualShadowMap/VirtualShadowMap.h>

namespace Maho::Shadow
{
// Use a separate persistent page cache per view. Casters may be shared.
// Camera, receivers, lights and casters must use the same relative origin.
// The owner retains GPU resources through retirement and handles device loss.
struct FLiveVSM
{
    VirtualShadow::ILiveShadowMap* Provider = nullptr;
    const IVirtualCasters* Casters = nullptr;
    VirtualShadow::FClipmapResolution Resolution{};
    VirtualShadow::FShadowFilter Filter{2.e-7f,4,4,1.f};
    std::uint64_t Revision = 0;
    std::span<const VirtualShadow::FBounds> Invalidate;
    FShaderMatrix4 ViewProjection{};
    FShaderFloat3 Camera{};
    FShaderFloat3 Direction{0,0,-1}; // light travel
    bool CameraCut = false; // evaluate this view's own pressure immediately
    float MaterialTime = 0;

    // On the declaration driver, report each submission before reuse. This
    // neither waits for retirement nor transfers ownership of the providers.
    [[nodiscard]] bool Observe(const FRDGExecution& Execution) const noexcept
    {
        if (!Casters || !Provider) return false;
        Casters->Observe(Execution);
        return Provider->Observe(Execution);
    }
};

struct FVSMSettings
{
    VirtualShadow::FClipmapResolution Resolution{};
    VirtualShadow::FShadowFilter Filter{2.e-7f,4,4,1.f};
    bool CameraCut = false;
};

struct FVSMRequest
{
    const VirtualShadow::FVirtualShadows* Prebuilt = nullptr;
    const FLiveVSM* Live = nullptr;
    std::uint64_t PreparedGraph = 0;
    [[nodiscard]] bool Matches(const FRDGGraphView& Graph) const noexcept
    {
        return !PreparedGraph || PreparedGraph == Graph.GetGraphId();
    }
};

// Optional graph-local telemetry, independent of the lighting contract.
// Attach a consumer pass to read counters. No implicit readback or wait.
struct FVSMFeedback
{
    struct FView
    {
        FRDGBufferHandle Counters{}, PageTable{};
    private:
        template<bool> friend class TVirtualShadowBackend;
        // Graph-local import cache, never dereferenced after declaration.
        const VirtualShadow::ILiveShadowMap* Writer = nullptr;
        const IVirtualCasters* Source = nullptr;
        VirtualShadow::FPageGeometry Geometry{};
    };
    FView Main;
    std::vector<FView> Captures;
};

template<bool WithTextures>
class TVirtualShadowBackend
{
public:
    bool Initialize(const FRenderContext&, std::string&) noexcept { return true; }
    // One share per live writer. Assign the remainder in declaration
    // order (main, then captures), skipping absent and prebuilt views.
    struct FPageShares
    {
        std::uint32_t PerView = UINT32_MAX;
        std::uint64_t Extra = 0;
    };
    [[nodiscard]] static FPageShares PlanViews(const FRenderFeatureBudget&, const FVSMRequest* Main,
        std::span<const FVSMRequest* const> Captures) noexcept;
    [[nodiscard]] bool Record(const FRenderFrameContext&, const FVSMRequest&,
        const FRenderViewResources*, std::size_t Index, FVSMSampling& Out, FPageShares& Plan) const;
};

struct FPrebuiltVSMTraits
{
    using FRequest = VirtualShadow::FVirtualShadows;
    using FSamplingPolicy = FVSMSampling;
    using Backend = TPrebuiltShadowBackend<FRequest, FSamplingPolicy>;
    static constexpr std::string_view Name = "Shadow.VSM.Prebuilt";
    static constexpr std::int32_t Order = 100;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = FSamplingPolicy::Requirements;
};

// The live path declares the minimum for one level and multi-draw page
// rasterization. The external provider validates its actual pool, command
// budget and view-dependent sizes when those inputs become available.
template<bool WithTextures>
struct TVSMTraits
{
    using FRequest = FVSMRequest;
    using FSamplingPolicy = FVSMSampling;
    using Backend = TVirtualShadowBackend<WithTextures>;

    // Driver only. Publish in this graph. Null requires aborting the graph.
    // Observe Casters and Provider after submission, before their next use.
    // The provider must use a single revision domain for its lifetime.
    [[nodiscard]] static const FRequest* Prepare(FRDGGraphView& Graph, const FShadowView& View,
        const IVirtualCasters& Casters, VirtualShadow::ILiveShadowMap& Provider,
        const FVSMSettings& Settings = {}) noexcept
    {
        struct FPacket
        {
            FLiveVSM Live;
            FRequest Request;
            FPacket(const FLiveVSM& Source, std::uint64_t Id) : Live(Source), Request{nullptr, &Live, Id} {}
            FPacket(const FPacket&) = delete;
        };
        const auto* Packet = Graph.AllocObject<FPacket>(FLiveVSM{&Provider, &Casters,
            Settings.Resolution, Settings.Filter, Casters.CacheRevision(), {},
            View.ViewProjection, View.Camera, View.Direction, Settings.CameraCut, View.MaterialTime}, Graph.GetGraphId());
        return Packet ? &Packet->Request : nullptr;
    }

    static constexpr std::string_view Name = WithTextures ? "Shadow.VSM" : "Shadow.VSM.Untextured";
    static constexpr std::int32_t Order = 100;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = []
    {
        auto R = FSamplingPolicy::Requirements;
        R.ShaderCompiler = true;
        R.Bindless = WithTextures;
        R.MinBindlessTextures = WithTextures ? 1u : 0u;
        R.MultiDrawIndirect = true;
        R.MinIndirectDrawCount = 2;
        R.DrawIndirectCount = true;
        R.DrawIndirectFirstInstance = true;
        R.DepthAttachment = true;
        R.ReverseZ = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.MinVertexClipDistances = 4;
        R.MinColorAttachments = 1;
        R.MinPushConstantBytes = VirtualShadow::LivePushConstantBytes;
        R.MinComputeWorkGroupInvocations = 64;
        R.MinComputeWorkGroupSize = {64, 8, 1}; // 64x1 page kernels and 8x8 depth marking
        R.MinComputeWorkGroupCount = {VirtualShadow::RootPages * VirtualShadow::RootPages / 64u, 1, 1};
        R.MinStorageBufferRange = VirtualShadow::TableStride * 20ull;
        return R;
    }();
};

using FVSMTraits = TVSMTraits<true>;
using FUntexturedVSMTraits = TVSMTraits<false>;
} // namespace Maho::Shadow
