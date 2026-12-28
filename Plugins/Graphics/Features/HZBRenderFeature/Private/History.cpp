// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <HZBRenderFeature/History.h>

#include <algorithm>
#include <bit>
#include <cstdint>

namespace Maho::HZB
{

bool FHistory::Prepare(const std::array<FRHITextureHandle, 2>& Images, FRHIExtent2D Grid,
                       std::uint64_t Id, bool CameraCut) noexcept
{
    if (Poll() == ERDGSubmitStatus::Pending) return false;
    Candidate = {};
    Read = {};
    if (!Images[0].IsValid() || !Images[1].IsValid() || Images[0] == Images[1]
        || !Grid.Width || !Grid.Height) return false;

    // Keep the last accepted pyramid intact even on a cut. A failed cut
    // can still be retried with the original camera and exact depth grid.
    const auto Last = Committed.Image;
    Candidate = {Images[Last == Images[0] ? 1 : 0], Grid, Id};
    if (!CameraCut && Committed.SourceId == Id && Committed.Grid == Grid
        && (Images[0] == Last || Images[1] == Last)) Read = Last;
    return true;
}

bool FHistory::Import(FRDGGraphView& Graph, FRHIExtent2D Grid, FRDGTextureHandle& Target,
                      FRDGTextureHandle& Prior)
{
    if (!Graph || Pending || !Candidate.Image.IsValid() || Candidate.Grid != Grid
        || &Target == &Prior) return false;
    Pending = Graph.SubmissionTicket();
    if (!Pending) return false;
    const auto Desc = Describe(Grid);
    Imported = Graph.ImportExternalTexture("HZB.Current", Candidate.Image, Desc, ERHITextureState::Undefined);
    if (!Imported.IsValid()) return false;
    Prior = Read.IsValid() ? Graph.ImportExternalTexture("HZB.Previous", Read, Desc) : FRDGTextureHandle{};
    if (Read.IsValid() && !Prior.IsValid()) return false;
    Target = Imported;
    return true;
}

bool FHistory::MarkRecorded(const FRDGGraphView& Graph, FRDGTextureHandle Depth,
                            FRDGTextureHandle Target) noexcept
{
    if (!Pending || Recorded || Pending != Graph.SubmissionTicket()
        || !Target.IsValid() || Target != Imported) return false;
    // Different grids can have identical padded dimensions.
    const auto Source = Graph.GetTextureDesc(Depth);
    if (!Source || Source->Width != Candidate.Grid.Width || Source->Height != Candidate.Grid.Height) return false;
    Recorded = true;
    return true;
}

ERDGSubmitStatus FHistory::Poll() noexcept
{
    if (!Pending) return Status;
    Status = Pending.GetStatus();
    if (Status == ERDGSubmitStatus::Pending) return Status;
    if (Status == ERDGSubmitStatus::Accepted && !Recorded) Status = ERDGSubmitStatus::Invalid;
    if (Status == ERDGSubmitStatus::Accepted)
    {
        Committed = Candidate;
        CommittedGraph = Pending.GraphId;
    }
    Candidate = {};
    Read = {};
    Imported = {};
    Pending = {};
    Recorded = false;
    return Status;
}

void FHistory::Reset() noexcept
{
    Committed = Candidate = {};
    CommittedGraph = 0;
    Read = {};
    Imported = {};
    Pending = {};
    Status = ERDGSubmitStatus::Invalid;
    Recorded = false;
}

FRHITextureDesc FHistory::Describe(FRHIExtent2D Extent) noexcept
{
    // bit_ceil of half the extent is representable even for UINT32_MAX.
    const auto Half = [](std::uint32_t N) { return N ? std::bit_ceil(N / 2u + N % 2u) : 0u; };
    const auto Width = Half(Extent.Width);
    const auto Height = Half(Extent.Height);
    return {Width, Height, static_cast<std::uint32_t>(std::bit_width((std::max)(Width, Height))),
        ERHIFormat::R32_SFloat, ERHITextureUsage::Sampled | ERHITextureUsage::Storage, "GPUDriven.HZB"};
}

std::uint64_t FHistory::RequiredBytes(FRHIExtent2D Extent) noexcept
{
    if (!Extent.Width || !Extent.Height) return 0;
    const auto Desc = Describe(Extent);
    std::uint64_t Bytes = 0;
    for (std::uint32_t Mip = 0; Mip < Desc.MipLevels; ++Mip)
    {
        const auto Width = (std::max)(1u, Desc.Width >> Mip);
        const auto Height = (std::max)(1u, Desc.Height >> Mip);
        const auto Texels = std::uint64_t{Width} * Height;
        if (Texels > (UINT64_MAX - Bytes) / 4) return 0;
        Bytes += Texels * 4;
    }
    return Bytes;
}

} // namespace Maho::HZB
