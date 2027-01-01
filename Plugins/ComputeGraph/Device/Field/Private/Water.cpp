// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeFieldRDG/Water.h>

#include <cmath>

namespace Maho::ComputeFieldRDG
{
const std::string_view FIntegrate::Source = R"glsl(#version 450
#include <Maho/Parameters.glsl>
float h(uint i) { return uintBitsToFloat(Prior[2u*i]); }
void main() {
    uvec2 p = gl_GlobalInvocationID.xy;
    uint w = Params.Width;
    if (p.x >= w || p.y >= Params.Height) return;
    uint i = p.y*w+p.x;
    precise float x = h(p.x == 0u ? i : i-1u) + h(p.x+1u == w ? i : i+1u);
    precise float y = h(p.y == 0u ? i : i-w) + h(p.y+1u == Params.Height ? i : i+w);
    precise float lap = (x+y) - 4.0*h(i);
    precise float v = (uintBitsToFloat(Prior[2u*i+1u])+lap*0.125)*0.96875;
    for (uint k=0u; k<Params.EventCount; ++k) {
        uint e=4u*k;
        if (Events[e]==Params.Step && Events[e+1u]==p.x && Events[e+2u]==p.y)
            v+=uintBitsToFloat(Events[e+3u]);
    }
    Next[2u*i] = floatBitsToUint(h(i)+v);
    Next[2u*i+1u] = floatBitsToUint(v);
}
)glsl";

namespace
{
using namespace ComputeField;

bool Record(Compute::FContext& Context)
{
    const auto& R = Context.Read<FRecording>(0);
    const auto& Events = Context.Read<std::vector<FImpulse>>(1);
    auto& Graph = R.Graph;
    const auto Count = std::uint64_t{R.Size.Width} * R.Size.Height;
    const auto& State = R.State;
    constexpr auto Group = FIntegrate::GroupSize;
    if (!State.BelongsTo(Graph) || Graph.HasBuildError() || !Count || Count > MaxCells
        || !R.Pipeline.IsValid() || State.To > UINT32_MAX
        || State.From >= State.To || State.To-State.From > R.MaxSubsteps
        || State.Previous == State.Candidate || Graph.GetBufferWrites(State.Previous).PassCount
        || Graph.GetBufferWrites(State.Candidate).PassCount
        || Group.X > R.Caps.MaxComputeWorkGroupSize[0] || Group.Y > R.Caps.MaxComputeWorkGroupSize[1]
        || Group.Z > R.Caps.MaxComputeWorkGroupSize[2] || !R.Caps.MaxComputeWorkGroupCount[2]
        || Group.X * Group.Y * Group.Z > R.Caps.MaxComputeWorkGroupInvocations
        || (R.Size.Width-1)/FIntegrate::GroupSize.X+1 > R.Caps.MaxComputeWorkGroupCount[0]
        || (R.Size.Height-1)/FIntegrate::GroupSize.Y+1 > R.Caps.MaxComputeWorkGroupCount[1]) return false;
    const auto Bytes = Count * sizeof(FCell);
    if (Bytes > R.Caps.MaxStorageBufferRange || Graph.GetBufferSize(State.Previous) != Bytes
        || Graph.GetBufferSize(State.Candidate) != Bytes) return false;

    std::vector<FImpulse> Active;
    for (const auto& Event : Events)
    {
        if (!Event.Step || Event.X >= R.Size.Width || Event.Y >= R.Size.Height
            || !std::isfinite(Event.Strength)) return false;
        if (Event.Step <= State.From || Event.Step > State.To) continue;
        if (Active.size() >= UINT32_MAX / 4 ||
            Active.size() >= R.Caps.MaxStorageBufferRange / sizeof(FImpulse)) return false;
        Active.push_back(Event);
    }
    // A valid descriptor is still required for a loop with zero trips.
    const auto EventCount = Active.size();
    if (!EventCount) Active.emplace_back();
    const auto Upload = std::as_bytes(std::span(Active));
    if (Upload.size() > R.Caps.MaxStorageBufferRange) return false;
    const auto Impulses = Graph.CreateTransientBuffer({Upload.size(), ERHIBufferUsage::Storage,
        ERHIMemoryUsage::CpuToGpu, "Water.Impulses"}, Upload);
    if (!Impulses.IsValid()) return false;

    // Two alternating transient buffers bound scratch storage even when the
    // caller requests multiple steps. Leave both persistent buffers intact
    // until the last pass publishes its candidate.
    std::array<FRDGBufferHandle,2> Scratch{};
    auto Source = State.Previous;
    for (auto Step = State.From+1; Step <= State.To; ++Step)
    {
        auto Target = State.Candidate;
        if (Step != State.To)
        {
            auto& Temp = Scratch[Step%2];
            if (!Temp.IsValid())
                Temp = Graph.CreateTransientBuffer({Bytes, ERHIBufferUsage::Storage,
                    ERHIMemoryUsage::GpuOnly, "Water.Substep"});
            Target = Temp;
        }
        const FIntegrate::FParameters P{Source, Impulses, Target, R.Size.Width, R.Size.Height,
            static_cast<std::uint32_t>(Step), static_cast<std::uint32_t>(EventCount)};
        if (!Target.IsValid() || !Graph.AddPass("Water.Advance", R.Pipeline, P,
                Dispatch2D(R.Size), ERDGPassFlags::AsyncCompute)) return false;
        Source = Target;
    }
    return Context.Write(Source);
}
}

Compute::TResourceRef<FRDGBufferHandle> AddWater(Compute::FGraph& Plan, std::string_view Name,
    Compute::TResourceRef<FRecording> Recording, Compute::TResourceRef<std::vector<ComputeField::FImpulse>> Log)
{
    const Compute::FPort Inputs[]{Recording,Log};
    return Plan.Add<FRDGBufferHandle>({Name,ComputeField::SolverRevision,Compute::EPolicy::Transient,
        0,Compute::ETransfer::Upload}, Inputs, Record);
}
}
