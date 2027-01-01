// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeGraph/Graph.h>
#include <ComputeRDG/Record.h>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::ComputeParticlesRDG
{
// One storage allocation with contiguous columns. Width is measured in 32-bit words
// per element. There is no implicit header, stride padding, semantic or row identity.
struct FRange
{
    std::uint32_t First{}, Count{};
};

struct FWordRange
{
    std::uint32_t Offset{}, Count{}, Stride{};
};

class FLayout
{
public:
    FLayout() = default;
    FLayout(std::uint32_t Capacity,std::span<const std::uint32_t> Widths);
    [[nodiscard]] bool Valid() const noexcept { return Rows!=0 && !Fields.empty(); }
    [[nodiscard]] std::uint32_t Capacity() const noexcept { return Rows; }
    [[nodiscard]] std::uint64_t Bytes() const noexcept { return std::uint64_t{Words}*4; }
    [[nodiscard]] std::size_t Columns() const noexcept { return Fields.size(); }
    [[nodiscard]] std::optional<FWordRange> Column(std::size_t Index,FRange Range) const noexcept;
private:
    std::uint32_t Rows{},Words{};
    std::vector<FWordRange> Fields;
};

// Views never own a graph, buffer or timeline. They may be passed between transient
// logical nodes during the current recording only. Empty row ranges are valid inputs.
class FDeviceView
{
public:
    [[nodiscard]] static FDeviceView Open(FRDGGraphView& Graph,const FRHICapabilities& Caps,
        FRDGBufferHandle Buffer,const FLayout& Layout,FRange Range);
    [[nodiscard]] bool BelongsTo(FRDGGraphView& Graph) const noexcept;
    [[nodiscard]] FRDGBufferHandle Buffer() const noexcept { return Handle; }
    [[nodiscard]] FRange Range() const noexcept { return Span; }
    [[nodiscard]] const FLayout& Layout() const noexcept { return Format; }
    [[nodiscard]] std::optional<FWordRange> Column(std::size_t Index) const noexcept
    {
        return Format.Column(Index,Span);
    }
private:
    FRDGSubmissionTicket Ticket;
    FRDGBufferHandle Handle;
    FLayout Format;
    FRange Span{};
};

// Borrow these resources inside FBufferState::RecordRDG. The owner retains exclusive
// persistent storage and owns publication, cancellation and retirement.
struct FRecording
{
    FRDGGraphView& Graph;
    const FRHICapabilities& Caps;
    ComputeRDG::FBufferStep State;
    FLayout Layout;
};

struct FStep
{
    FRDGGraphView& Graph;
    const FRHICapabilities& Caps;
    FDeviceView Previous, Candidate;
    std::uint64_t From{}, To{};

    // A dense full-state producer writes every slot, including inactive rows.
    template<class TShader>
    [[nodiscard]] bool Dispatch(std::string_view Name,const TComputePipeline<TShader>& Pipeline,
                                const typename TShader::FParameters& Params) const
    {
        constexpr auto Size=TShader::GroupSize;
        static_assert(Size.X>0 && Size.Y==1 && Size.Z==1);
        const auto Count=Candidate.Range().Count;
        if (!Count || !Previous.BelongsTo(Graph) || !Candidate.BelongsTo(Graph) ||
            !Pipeline.IsValid() || Size.X>Caps.MaxComputeWorkGroupSize[0] ||
            !Caps.MaxComputeWorkGroupSize[1] || !Caps.MaxComputeWorkGroupSize[2] ||
            !Caps.MaxComputeWorkGroupCount[1] || !Caps.MaxComputeWorkGroupCount[2] ||
            Size.X>Caps.MaxComputeWorkGroupInvocations ||
            (Count-1)/Size.X+1>Caps.MaxComputeWorkGroupCount[0]) return false;
        return Graph.AddPass(Name,Pipeline,Params,Dispatch2D({Count,1}),ERDGPassFlags::AsyncCompute);
    }
};

[[nodiscard]] std::optional<FStep> OpenStep(const FRecording& Recording);
[[nodiscard]] bool HasProducer(const FStep& Step);

// A read-only pair for consumers that need to compare occupants across one
// accepted state and its successor. Freeze after recording the producer,
// during FBufferState::RecordRDG. Neither view owns the device resources.
class FTransition final
{
public:
    [[nodiscard]] static FTransition Capture(const FRecording& Recording);
    [[nodiscard]] bool BelongsTo(FRDGGraphView& Graph) const noexcept;
    [[nodiscard]] const FDeviceView& Previous() const noexcept { return Input; }
    [[nodiscard]] const FDeviceView& Current() const noexcept { return Output; }
    [[nodiscard]] std::uint64_t Step() const noexcept { return Time; }
private:
    FDeviceView Input,Output;
    std::uint64_t Time{},Writers{};
};

// Input may itself be the output of any earlier logical producer, e.g. a filtered
// event batch or another device view. The callback only records RDG operations.
// Its output is graph-local and automatically excluded from cross-graph reuse.
template<class TInput,class TRecord>
[[nodiscard]] Compute::TResourceRef<FDeviceView> AddKernel(
    Compute::FGraph& Plan,std::string_view Name,Compute::TResourceRef<FRecording> Device,
    Compute::TResourceRef<TInput> Input,TRecord Record,Compute::FRevision Revision=1)
{
    return Plan.Add<FDeviceView>(Name,{Device,Input},
        [Record=std::move(Record)](Compute::FContext& Context)
        {
            const auto Step=OpenStep(Context.Read<FRecording>(0));
            if (!Step || !Record(*Step,Context.Read<TInput>(1)) || !HasProducer(*Step)) return false;
            return Context.Write(Step->Candidate);
        },Revision,Compute::EPolicy::Transient);
}
} // namespace Maho::ComputeParticlesRDG
