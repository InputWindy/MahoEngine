// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeParticles/Simulation.h>
#include <ComputeParticlesRDG/Columns.h>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Maho::ParticleTest
{
using namespace ComputeParticles;
using namespace ComputeParticlesRDG;
using U=std::uint32_t;
constexpr U Slots=67, Fields=8, Births=2, EventLimit=8, Life=4;
constexpr FSchedule StepRules{Life,EventLimit,Births,Slots};
constexpr std::array<U,Fields> Widths{1,1,1,1,1,1,1,1};
constexpr std::array<U,4> EventWidths{1,1,1,1};
using FWords=std::array<U,Fields*Slots>;
using FData=TDataSet<U,float,float,U>;
struct FEvent
{
    std::uint64_t Step{},Sequence{};
    U Lane{};
    float Height{},Velocity{};
    bool operator==(const FEvent&) const = default;
};
using FState=TSimulation<FEvent,FData>;

[[nodiscard]] std::vector<FEvent> MakeBatch(U Step,U Count);
[[nodiscard]] FState Advance(const FState& Prior,U Step,std::span<const FEvent> Batch);

struct FMove
{
    static constexpr FShaderGroupSize GroupSize{64,1,1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Prior)
        MAHO_READ_BUFFER(Events)
        MAHO_WRITE_BUFFER(Next)
        MAHO_SHADER_VALUE(U, Capacity)
        MAHO_SHADER_VALUE(U, Now)
        MAHO_SHADER_VALUE(U, EventCount)
        MAHO_SHADER_VALUE(U, EventStride)
        MAHO_SHADER_VALUE(U, Lifetime)
        MAHO_SHADER_VALUE(U, CountPerEvent)
    MAHO_END_SHADER_PARAMETERS()
    static const std::string_view Source;
};

struct FInputs
{
    const TComputePipeline<FMove>& Pipeline;
    std::vector<FEvent> Batch;
};

struct FDeviceInputs
{
    const TComputePipeline<FMove>& Pipeline;
    FDeviceView Events;
};

struct FPlan
{
    Compute::FGraph Graph;
    Compute::TResourceRef<FRecording> Device=Graph.Input<FRecording>("Particle.Device");
    Compute::TResourceRef<FInputs> Input=Graph.Input<FInputs>("Particle.Input");
    Compute::TResourceRef<FDeviceInputs> EventView;
    Compute::TResourceRef<FDeviceView> Output;
    FPlan();
    [[nodiscard]] bool Record(const FRecording& Recording,FInputs Inputs) const;
};
} // namespace Maho::ParticleTest
