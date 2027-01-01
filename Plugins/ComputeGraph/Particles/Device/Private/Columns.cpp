// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeParticlesRDG/Columns.h>
#include <limits>

namespace Maho::ComputeParticlesRDG
{
FLayout::FLayout(std::uint32_t Capacity,std::span<const std::uint32_t> Widths)
{
    constexpr auto Max=std::numeric_limits<std::uint32_t>::max();
    if (!Capacity || Widths.empty() || Widths.size()>Max/Capacity) return;
    std::uint32_t Offset=0;
    for (const auto Width:Widths)
    {
        if (!Width || Width>(Max-Offset)/Capacity) { Fields.clear(); return; }
        const auto Count=Width*Capacity;
        Fields.push_back({Offset,Count,Width});
        Offset+=Count;
    }
    Rows=Capacity;
    Words=Offset;
}

std::optional<FWordRange> FLayout::Column(std::size_t Index,FRange R) const noexcept
{
    if (!Rows || Index>=Fields.size() || R.First>Rows || R.Count>Rows-R.First) return {};
    const auto& Field=Fields[Index];
    return FWordRange{Field.Offset+R.First*Field.Stride,R.Count*Field.Stride,Field.Stride};
}

FDeviceView FDeviceView::Open(FRDGGraphView& Graph,const FRHICapabilities& Caps,
                               FRDGBufferHandle Buffer,const FLayout& Layout,FRange Range)
{
    if (!Graph || Graph.HasBuildError() || !Buffer.IsValid() || !Layout.Column(0,Range) ||
        Layout.Bytes()>Caps.MaxStorageBufferRange || Graph.GetBufferSize(Buffer)!=Layout.Bytes()) return {};
    FDeviceView Result;
    Result.Ticket=Graph.SubmissionTicket();
    if (!Result.Ticket) return {};
    Result.Handle=Buffer;
    Result.Format=Layout;
    Result.Span=Range;
    return Result;
}

bool FDeviceView::BelongsTo(FRDGGraphView& Graph) const noexcept
{
    return Graph && !Graph.HasBuildError() && Handle.IsValid() && Ticket && Ticket==Graph.SubmissionTicket() &&
           Format.Valid() && Graph.GetBufferSize(Handle)==Format.Bytes();
}

std::optional<FStep> OpenStep(const FRecording& R)
{
    const auto& State=R.State;
    if (!State.BelongsTo(R.Graph) || State.From>=State.To || State.To-State.From!=1 ||
        State.Previous==State.Candidate) return {};
    const FRange All{0,R.Layout.Capacity()};
    auto Prior=FDeviceView::Open(R.Graph,R.Caps,State.Previous,R.Layout,All);
    auto Next=FDeviceView::Open(R.Graph,R.Caps,State.Candidate,R.Layout,All);
    if (!Prior.BelongsTo(R.Graph) || !Next.BelongsTo(R.Graph) ||
        R.Graph.GetBufferWrites(State.Previous).PassCount || R.Graph.GetBufferWrites(State.Candidate).PassCount)
        return {};
    return FStep{R.Graph,R.Caps,std::move(Prior),std::move(Next),State.From,State.To};
}

bool HasProducer(const FStep& S)
{
    if (!S.Previous.BelongsTo(S.Graph) || !S.Candidate.BelongsTo(S.Graph) ||
        S.Graph.GetBufferWrites(S.Previous.Buffer()).PassCount) return false;
    const auto Writes=S.Graph.GetBufferWrites(S.Candidate.Buffer());
    return Writes.PassCount && Writes.WriteFirst;
}
} // namespace Maho::ComputeParticlesRDG
