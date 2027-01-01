// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeDunes/Dust.h>
#include <ComputeParticles/Emitter.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Maho::ComputeDunes
{
namespace
{
using namespace ComputeParticles;

struct FSource
{
    std::uint64_t Step{}, Sequence{};
    std::uint32_t X{}, Y{};
    float Lift{};
    bool operator==(const FSource&) const = default;
};

// Four ticks of history, one ridge source plus up to eight footfalls per tick.
constexpr FSchedule Rules{DustLifetime, MaxPrints + 1, 8, DustLifetime * (MaxPrints + 1) * 8};
constexpr float Edge = static_cast<float>(Side - 1);
using FRows = TDataSet<float, float, float, float, float>; // X, Y, lift, diameter, drift
using FState = TSimulation<FSource, FRows>;
using FDraws = TDataSet<FGrain>;

std::vector<FSource> Sources(const FField& Field, const FForcing& Input)
{
    std::vector<FSource> Events;
    const auto Add = [&](std::uint32_t X, std::uint32_t Y, float Energy)
    {
        const float Dry = 1.f - Field.Cells[Y * Side + X].Wetness;
        Events.push_back({Field.Step, Events.size(), X, Y, Dry * Energy});
    };
    if (std::abs(Input.Wind) > .25f)
    {
        const auto Peak = std::ranges::max_element(Field.Cells, {}, &FCell::Height);
        const auto I = static_cast<std::uint32_t>(Peak - Field.Cells.begin());
        Add(I % Side, I / Side, std::abs(Input.Wind) * .5f);
    }
    for (const auto& P : Input.Prints) Add(P.X, P.Y, P.Depth * 2.f);
    return Events;
}

bool Spawn(const FSource& E, FIdentity Key, FRows::FRow& Row)
{
    const auto Index = Key.Ordinal;
    const float Sign = (Index & 1u) ? -1.f : 1.f;
    const float Offset = .25f + .32f * static_cast<float>(Index / 2);
    const float X = std::clamp(static_cast<float>(E.X) + Sign * Offset, 0.f, Edge);
    const float Y = std::clamp(static_cast<float>(E.Y) + (static_cast<float>(Index % 3) - 1.f) * .55f, 0.f, Edge);
    Row = {X, Y, .08f + .015f * static_cast<float>(Index), .5f + E.Lift * .9f, Sign * .1f};
    return true;
}
}

struct FDust::FImpl
{
    FState State;
    FDraws Draws{Rules.Capacity};
    FField Last;
    FForcing Input;
};

FDust::FDust() : Impl(std::make_unique<FImpl>()) {}
FDust::~FDust() = default;

bool FDust::Advance(const FField& After, const FForcing& Input)
{
    if (!Impl->Last.Step && After.Step!=1) return false;
    return Integrate(After,Input);
}

bool FDust::Restore(const FReplayWindow& History, const FField& Current)
{
    // No child emissions or contacts feed back into this emitter. Every
    // surviving grain was born within the last DustLifetime forcing records.
    const auto Count=std::min<std::uint64_t>(Current.Step,DustLifetime);
    if (History.Inputs.size()!=Count || History.Base.Step!=Current.Step-Count ||
        !Valid(History.Base)) return false;
    FDust Restored;
    auto Before=History.Base;
    for (const auto& Input:History.Inputs)
    {
        FField After;
        if (!ComputeDunes::Advance(Before,Input,After) || !Restored.Integrate(After,Input)) return false;
        Before=After;
    }
    if (Before!=Current) return false;
    Impl.swap(Restored.Impl);
    return true;
}

bool FDust::Integrate(const FField& After, const FForcing& Input)
{
    if (!After.Step || !Valid(After) || !Valid(Input)) return false;
    if (After.Step == Impl->Last.Step) return After == Impl->Last && Input == Impl->Input;
    const auto Events = Sources(After, Input);
    const auto Count = [](const FSource& E)
    {
        return static_cast<std::uint32_t>(std::ceil(E.Lift * static_cast<float>(Rules.MaxBirths)));
    };
    const auto Update = [&](FIdentity, FRows::FRow& Row, const auto&)
    {
        auto& [X, Y, Lift, Size, Drift] = Row;
        X += Input.Wind * .75f + Drift;
        Y += Drift * .25f;
        Lift += .035f;
        Size *= .8f;
        return X < 0.f || X > Edge || Y < 0.f || Y > Edge || Input.Rain >= .75f
            ? EResponse::Retire : EResponse::Keep;
    };
    FState Candidate;
    if (!Impl->State.Advance(Rules, Impl->State.Ticket(After.Step), Events, Count, Spawn, Update, Candidate))
        return false;

    FDraws Draws(Rules.Capacity);
    if (!ProjectRows(Candidate.Rows(), Draws, [&](FIdentity, const FRows::FRow& Row, FDraws::FRow& Out)
    {
        const auto& [X, Y, Lift, Size, Drift] = Row;
        FCell Ground;
        if (!SampleAt(After, X, Y, Ground)) return EResponse::Reject;
        Out = {FGrain{X, Y, Ground.Height + Lift, Size}};
        return EResponse::Keep;
    })) return false;
    Impl->Input = Input;
    Impl->Last = After;
    Impl->State = std::move(Candidate);
    Impl->Draws = std::move(Draws);
    return true;
}

std::span<const FGrain> FDust::Grains() const noexcept
{
    return Impl->Draws.Column<0>();
}
}
