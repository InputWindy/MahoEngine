// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <ComputeParticles/Simulation.h>

namespace Maho::ComputeParticles
{
// Exact rational rate at a zero-based tick relative to emitter activation.
// No mutable fractional carry or multiplication by an unbounded clock.
struct FBirthRate
{
    std::uint32_t Births{}, Steps{};
    [[nodiscard]] constexpr std::optional<std::uint32_t> At(std::uint64_t Tick) const noexcept
    {
        if (!Steps) return {};
        const auto Phase=Tick%Steps;
        return static_cast<std::uint32_t>(((Phase+1)*Births)/Steps-(Phase*Births)/Steps);
    }
};

// Project the same frozen rows for any number of consumers. Retire excludes
// one row from this output only. Reject or overflow preserves the old output.
template<class TSource,class TOutput,class TProject>
[[nodiscard]] bool ProjectRows(const TSource& Source,TOutput& Out,TProject&& Project)
{
    TOutput Next(Out.Capacity());
    if (!Next.Reserve(std::min(Source.Size(),Next.Capacity()))) return false;
    for (std::size_t I=0; I<Source.Size(); ++I)
    {
        const auto Key=Source.Keys()[I];
        const auto Input=Source.Read(I);
        typename TOutput::FRow Output{};
        const auto Decision=Project(Key,Input,Output);
        if (Decision==EResponse::Retire) continue;
        if (Decision!=EResponse::Keep || !Next.Append(Key,std::move(Output))) return false;
    }
    Out=std::move(Next);
    return true;
}

// A domain codec supplies validated per-tick inputs, including empty steps.
// Start with a fresh simulation or an authoritative state. External input
// alone is recorded. The update kernel regenerates internal events.
template<class TState,class TInput,class TAdvance>
[[nodiscard]] bool ReplaySteps(const TState& Base,std::span<const TInput> Inputs,
                               std::size_t MaxSteps,TAdvance&& Advance,TState& Out)
{
    if (Inputs.empty() || Inputs.size()>MaxSteps) return false;
    TState Current;
    const auto* Prior=&Base;
    for (const auto& Input:Inputs)
    {
        if (Prior->Events().Ready())
        {
            const auto Last=Prior->Events().Now();
            if (Last==std::numeric_limits<std::uint64_t>::max() || Input.Step!=Last+1) return false;
        }
        TState Next;
        if (!Advance(*Prior,Prior->Ticket(Input.Step),Input,Next) ||
            !Next.Events().Ready() || Next.Events().Now()!=Input.Step ||
            Next.Generation()!=Prior->Generation()) return false;
        Current=std::move(Next);
        Prior=&Current;
    }
    Out=std::move(Current);
    return true;
}
} // namespace Maho::ComputeParticles
