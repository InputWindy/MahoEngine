// Copyright (c) 2026 Maho Engine contributors.
#include <TemporalRenderFeature/TemporalRenderFeature.h>

#include "Images.h"
#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Maho::Temporal
{
namespace
{
float RadicalInverse(std::uint64_t Index, std::uint64_t Base) noexcept
{
    float Result = 0;
    float Position = 1;
    while (Index)
    {
        Position /= static_cast<float>(Base);
        Result += Position * static_cast<float>(Index % Base);
        Index /= Base;
    }
    return std::clamp(Result, 0.f, 1.f);
}

bool Finite(const FShaderMatrix4& Matrix) noexcept
{
    return std::ranges::all_of(Matrix, [](float X) { return std::isfinite(X); });
}

bool Unit(float X) noexcept { return X >= 0 && X <= 1; }
} // namespace

FShaderFloat2 Jitter(std::uint64_t SampleIndex) noexcept
{
    return {RadicalInverse(SampleIndex + 1, 2) - .5f, RadicalInverse(SampleIndex + 1, 3) - .5f};
}

bool FHistory::Initialize(IRHIResources& Device, FRHIExtent2D Size)
{
    if (RHI || !Device.IsInitialized() || !RequiredBytes(Size)) return false;
    const auto Limit = Device.GetCapabilities().MaxTextureDimension2D;
    if (Limit && (Size.Width > Limit || Size.Height > Limit)) return false;

    // Roll back partially allocated pairs on either invalid handles or exceptions.
    FHistory Next;
    Next.RHI = &Device;
    for (auto& P : Next.Pages)
    {
        P.Color = Device.CreateTexture(Detail::ColorImage(Size));
        if (!P.Color.IsValid()) return false;
        P.Depth = Device.CreateTexture(Detail::DepthImage(Size));
        if (!P.Depth.IsValid()) return false;
    }
    Pages = Next.Pages;
    Extent = Size;
    RHI = std::exchange(Next.RHI, nullptr);
    return true;
}

bool FHistory::Resize(FRHIExtent2D Size)
{
    if (!RHI || Poll() == ERDGSubmitStatus::Pending || Candidate.Projection.GraphId) return false;
    if (Extent == Size) return true;

    // Keep both previous pages intact on failure. Resize is only legal after drain.
    FHistory Next;
    if (!Next.Initialize(*RHI, Size)) return false;
    Shutdown();
    Pages = Next.Pages;
    Extent = Size;
    RHI = std::exchange(Next.RHI, nullptr);
    return true;
}

void FHistory::Shutdown() noexcept
{
    if (RHI)
    {
        for (const auto& P : Pages)
        {
            if (P.Color.IsValid()) RHI->DestroyTexture(P.Color);
            if (P.Depth.IsValid()) RHI->DestroyTexture(P.Depth);
        }
    }
    DeviceFault();
}

void FHistory::DeviceFault() noexcept
{
    RHI = nullptr;
    Pages = {};
    Extent = {};
    Front = 0;
    CommittedGraph = 0;
    PreviousSourceId = 0;
    Previous = {};
    PreviousAlpha = {};
    PreviousReverseZ = false;
    Candidate = {};
    Pending = {};
    Status = ERDGSubmitStatus::Invalid;
}

bool FHistory::Prepare(const FRenderFrameContext& Ctx, const FCamera& Camera,
                       FTemporalProjection& Out) noexcept
{
    if (!RHI || !Ctx.Builder || Poll() == ERDGSubmitStatus::Pending || Candidate.Projection.GraphId)
        return false;
    const auto GraphId = Ctx.Builder.GetGraphId();
    const auto Grid = Camera.RenderExtent == FRHIExtent2D{} ? Ctx.TargetExtent : Camera.RenderExtent;
    if (!GraphId || GraphId == CommittedGraph || !Grid.Width || !Grid.Height
        || !Finite(Camera.ViewProjection) || !Unit(Camera.HistoryWeight) || !Unit(Camera.DepthTolerance)
        || !std::isfinite(Camera.MotionFalloff) || Camera.MotionFalloff < 0
        || !(std::abs(Camera.JitterPixels[0]) <= .5f && std::abs(Camera.JitterPixels[1]) <= .5f)) return false;

    FMat4 Current, Inverse;
    std::ranges::copy(Camera.ViewProjection, Current.M);
    if (!Current.TryInverse(Inverse)) return false;

    FCandidate Next{};
    Next.Grid = Grid;
    Next.SourceId = Camera.SourceId;
    Next.Blend = {Camera.HistoryWeight, Camera.DepthTolerance, Camera.MotionFalloff, 0.f};
    auto& P = Next.Projection;
    P.GraphId = GraphId;
    P.StableViewProjection = Camera.ViewProjection;
    P.HasHistory = CommittedGraph && Next.SourceId == PreviousSourceId
        && !Camera.CameraCut && Camera.HistoryWeight > 0;
    P.PreviousViewProjection = P.HasHistory ? Previous : P.StableViewProjection;
    P.JitterUV = {Camera.JitterPixels[0] / static_cast<float>(Grid.Width),
                  Camera.JitterPixels[1] / static_cast<float>(Grid.Height)};

    // Preserve depth and W. The RHI viewport maps clip (-1,-1) to top left.
    P.RasterViewProjection = P.StableViewProjection;
    for (std::size_t I = 0; I < 16; I += 4)
    {
        P.RasterViewProjection[I] += 2 * P.JitterUV[0] * P.StableViewProjection[I + 3];
        P.RasterViewProjection[I + 1] += 2 * P.JitterUV[1] * P.StableViewProjection[I + 3];
    }
    if (!Finite(P.RasterViewProjection)) return false;
    if (P.HasHistory)
    {
        FMat4 Old;
        std::ranges::copy(Previous, Old.M);
        const auto Transform = Old * Inverse;
        std::ranges::copy(Transform.M, Next.ClipToPrevious.begin());
        if (!Finite(Next.ClipToPrevious)) return false;
    }
    Candidate = Next;
    Status = ERDGSubmitStatus::Invalid; // Prepared, not yet observed.
    Out = P;
    return true;
}

bool FHistory::Observe(const FRDGExecution& Execution) noexcept
{
    if (!Execution || !Candidate.Recorded || Pending || Execution.GraphId != Candidate.Projection.GraphId)
        return false;
    Pending = Execution;
    const auto State = Poll();
    return State == ERDGSubmitStatus::Pending || State == ERDGSubmitStatus::Accepted;
}

ERDGSubmitStatus FHistory::Poll() noexcept
{
    if (!Pending) return Status;
    Status = Pending.GetStatus();
    if (Status == ERDGSubmitStatus::Pending) return Status;
    if (Status == ERDGSubmitStatus::Accepted)
    {
        Front ^= 1u;
        CommittedGraph = Candidate.Projection.GraphId;
        PreviousSourceId = Candidate.SourceId;
        Previous = Candidate.Projection.StableViewProjection;
        PreviousAlpha = Candidate.Alpha;
        PreviousReverseZ = Candidate.ReverseZ;
    }
    Pending = {};
    Candidate = {};
    return Status;
}

void FHistory::Discard() noexcept
{
    if (!Pending) Candidate = {};
}
} // namespace Maho::Temporal
