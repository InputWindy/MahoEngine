// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
// Copyright (c) 2026 Maho Engine contributors.
#pragma once
#include <RDG/IRDG.h>
#include <array>
#include <cstdint>

namespace Maho::HZB
{
// One driver-owned history per camera. The host owns both images and keeps
// them until all GPU readers/writers retire. Hold the RDG lease through
// Reset or destruction. Submission decides publication, never GPU lifetime.
class FHistory final
{
public:
    FHistory() = default;
    FHistory(const FHistory&) = delete;
    FHistory& operator=(const FHistory&) = delete;

    // Id identifies the camera, source and coordinate space. Zero is valid
    // for a dedicated history. Prepare may replace an unimported candidate.
    // Once imported, an unresolved graph prevents reuse without waiting.
    [[nodiscard]] bool Prepare(const std::array<FRHITextureHandle, 2>& Images,
                               FRHIExtent2D Grid, std::uint64_t Id, bool CameraCut = false) noexcept;
    [[nodiscard]] FRHITextureHandle Previous() const noexcept { return Read; }
    [[nodiscard]] FRHITextureHandle Current() const noexcept { return Candidate.Image; }
    [[nodiscard]] bool Import(FRDGGraphView& Graph, FRHIExtent2D Grid,
                              FRDGTextureHandle& Target, FRDGTextureHandle& Prior);
    // A replacement producer must confirm the complete pyramid once, on
    // this graph and this target. Its writes must survive graph pruning.
    [[nodiscard]] bool MarkRecorded(const FRDGGraphView& Graph, FRDGTextureHandle Depth,
                                    FRDGTextureHandle Target) noexcept;
    [[nodiscard]] ERDGSubmitStatus Poll() noexcept;
    [[nodiscard]] std::uint64_t GetCommittedGraphId() noexcept { (void)Poll(); return CommittedGraph; }
    // After drain on resize/shutdown, or on device loss.
    void Reset() noexcept;
    [[nodiscard]] static FRHITextureDesc Describe(FRHIExtent2D Extent) noexcept;
    // Logical bytes of one complete R32F pyramid. Zero for invalid size or
    // overflow. A host retaining a pair must provision both before use.
    [[nodiscard]] static std::uint64_t RequiredBytes(FRHIExtent2D Extent) noexcept;

private:
    struct FImage
    {
        FRHITextureHandle Image{};
        FRHIExtent2D Grid{};
        std::uint64_t SourceId{};
    };
    FImage Committed{}, Candidate{};
    std::uint64_t CommittedGraph{};
    FRHITextureHandle Read{};
    FRDGTextureHandle Imported{};
    FRDGSubmissionTicket Pending{};
    ERDGSubmitStatus Status = ERDGSubmitStatus::Invalid;
    bool Recorded = false;
};

} // namespace Maho::HZB
