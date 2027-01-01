// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <RenderFramework/IRenderFeature.h>
#include <RenderFramework/RenderResources.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>
#include <tuple>
#include <vector>

namespace Maho::Temporal
{
// Deterministic 2,3 Halton jitter in internal pixels. The caller selects
// the sample index. Reuse it on a retry and reset the sequence on a cut.
[[nodiscard]] FShaderFloat2 Jitter(std::uint64_t SampleIndex) noexcept;

struct FCamera
{
    FShaderMatrix4 ViewProjection{}; // Current unjittered clip transform.
    FShaderFloat2 JitterPixels{};    // [-0.5, 0.5], positive right and down.
    bool CameraCut = false;
    float HistoryWeight = 0.9f;      // [0,1]. Zero reseeds the history.
    float DepthTolerance = 0.001f;   // Absolute device depth difference [0,1].
    float MotionFalloff = 0.05f;     // Nonnegative, per display pixel.
    FRHIExtent2D RenderExtent{};    // Captures may override the main scene grid.
    // Stable logical scene/view identity, including the coordinate space.
    // Keep zero for a permanently dedicated history. Change on reassignment,
    // not on ordinary asset edits, camera motion or capture list reordering.
    std::uint64_t SourceId{};
};

class FResolveBackend;

// One stable camera identity, independent of graph slot and capture index.
// Driver only. Initialize during attachment, Resize after drain, Shutdown
// before releasing the device. DeviceFault only forgets invalid resources.
// Allocation and graph declarations may throw. No method waits for the GPU.
class FHistory final
{
public:
    FHistory() = default;
    FHistory(const FHistory&) = delete;
    FHistory& operator=(const FHistory&) = delete;
    ~FHistory() { Shutdown(); }

    // Both display-grid color/depth pairs. Zero means invalid or overflow.
    // Check before attachment. Resize retains the old pairs until success.
    [[nodiscard]] static constexpr std::uint64_t RequiredBytes(FRHIExtent2D Size) noexcept
    {
        constexpr std::uint64_t BytesPerPixel = 2 * (8 + 4); // RGBA16F + R32F
        const auto Pixels = std::uint64_t{Size.Width} * Size.Height;
        return Pixels > UINT64_MAX / BytesPerPixel ? 0 : Pixels * BytesPerPixel;
    }
    [[nodiscard]] bool Initialize(IRHIResources& Device, FRHIExtent2D DisplayExtent);
    [[nodiscard]] bool Resize(FRHIExtent2D DisplayExtent);
    void Shutdown() noexcept;
    void DeviceFault() noexcept;

    // Prepare before geometry. The history follows this declaration's RDG
    // ticket until cancellation or submission. A second reservation while
    // Pending fails. The next Prepare or Resize also polls automatically.
    [[nodiscard]] bool Prepare(const FRenderFrameContext& Ctx, const FCamera& Camera,
                               FTemporalProjection& Out) noexcept;
    // Driver only. Accepted commits a recorded resolve exactly once. Invalid
    // includes cancellation and accepted graphs with no resolve for this view.
    [[nodiscard]] ERDGSubmitStatus Poll() noexcept;
    [[nodiscard]] std::uint64_t GetCommittedGraphId() noexcept { (void)Poll(); return CommittedGraph; }
    [[nodiscard]] FRHIExtent2D GetDisplayExtent() const noexcept { return Extent; }

private:
    friend class FResolveBackend;
    struct FPage { FRHITextureHandle Color{}, Depth{}; };
    struct FCandidate
    {
        FTemporalProjection Projection{};
        FShaderMatrix4 ClipToPrevious{};
        FShaderFloat4 Blend{};
        FRHIExtent2D Grid{};
        std::uint64_t SourceId{};
        ERenderAlpha Alpha{};
        bool ReverseZ{}, Recorded{};
    };
    IRHIResources* RHI{};
    std::array<FPage, 2> Pages{};
    FRHIExtent2D Extent{};
    std::uint32_t Front = 0;
    std::uint64_t CommittedGraph = 0;
    std::uint64_t PreviousSourceId{};
    FShaderMatrix4 Previous{};
    FShaderFloat2 PreviousJitterUV{};
    ERenderAlpha PreviousAlpha{};
    bool PreviousReverseZ{};
    FCandidate Candidate{};
    FRDGSubmissionTicket Pending{};
    ERDGSubmitStatus Status = ERDGSubmitStatus::Invalid;
};

// A null entry opts out. Omit the capture list or match FRenderViews by
// index. Histories are borrowed only on the declaration thread.
struct FRequests
{
    static constexpr bool bDeclarationOnly = true;
    FHistory* Main{};
    std::vector<FHistory*> Captures;
};

struct FResolvedView
{
    FRDGTextureHandle Color{}, Depth{}; // Display-grid scene light and R32 device depth.
    bool HistoryUsed{}, VelocityUsed{}; // Shader variant, before per-pixel rejection.
};

struct FResult
{
    FResolvedView Main{};
    std::vector<FResolvedView> Captures;
};

class FResolveBackend
{
public:
    FResolveBackend();
    ~FResolveBackend();
    [[nodiscard]] bool Initialize(const FRenderContext& Ctx);
    [[nodiscard]] bool Record(const FRenderFrameContext& Ctx, const FRequests& Input, FResult& Out);

private:
    struct FPrograms;
    std::unique_ptr<FPrograms> Programs;
    [[nodiscard]] bool Resolve(const FRenderFrameContext& Ctx, FRenderViewResources& View,
                               FHistory& History, const FTemporalProjection& Projection, FResolvedView& Result);
};

struct FTemporalTraits
{
    using FInput = FRequests;
    using FOutput = FResult;
    using FBackend = FResolveBackend;
    using FConsumes = std::tuple<FSceneColor, FSceneDepth>;
    using FProduces = std::tuple<FOutput>;
    static constexpr std::string_view Name = "Temporal";
    static constexpr std::int32_t Order = 600;
    static constexpr bool Required = true;
    static constexpr FRenderRequirements Requirements = [] {
        FRenderRequirements R;
        R.ShaderCompiler = true;
        R.ShaderFormat = ERHIShaderFormat::SpirV;
        R.SampleCount = ERHISampleCount::Count1;
        R.DepthFormat = ERHIFormat::D32_SFloat;
        R.MinColorAttachments = 2;
        R.MinPushConstantBytes = 96;
        return R;
    }();
};

template<class TTraits>
using TTemporalRenderFeature = TGraphRenderFeature<TTraits>;
} // namespace Maho::Temporal
