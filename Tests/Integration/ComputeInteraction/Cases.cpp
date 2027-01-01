// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeField/Water.h>
#include <ComputeGraph/Graph.h>
#include <ComputeParticles/Simulation.h>

#include <array>
#include <cstdio>

namespace
{
using namespace Maho::Compute;
using namespace Maho::ComputeField;
using namespace Maho::ComputeParticles;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "Interaction line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

struct FSignal
{
    std::uint64_t Step, Sequence;
    std::uint32_t X, Y;
    float Height, Velocity;
    bool Splash{};
    bool operator==(const FSignal&) const = default;
};
using FColumns = TDataSet<std::uint32_t, std::uint32_t, float, float>;
using FSparks = TSimulation<FSignal, FColumns>;
using FImpulses = std::vector<FImpulse>;

bool Simulate(const FSparks& Previous, FSparks& Next)
{
    const auto Step = Previous.Events().Ready() ? Previous.Events().Now() + 1 : 0;
    const std::array<FSignal, 2> Births{{{0, 7, 3, 2, .25f, -.5f}, {0, 9, 5, 1, 4.f, -.25f}}};
    // Redeliver the deferred signal through the external input as well. Its
    // (step, sequence) must still yield one splash and one water impulse.
    const auto Batch = Step ? Previous.Pending() : std::span<const FSignal>(Births);
    return Previous.Advance({4, 2, 1, 8}, Step, Batch,
        [](const FSignal& E, FIdentity, FColumns::FRow& Row)
        {
            Row = {E.X, E.Y, E.Height, E.Velocity};
            return true;
        },
        [Step](FIdentity Key, FColumns::FRow& Row, const auto& Send)
        {
            auto& [X, Y, Height, Velocity] = Row;
            Height += Velocity;
            if (Height > 0.f) return EResponse::Keep;
            return Send(FSignal{Step + 1, 100 + Key.Sequence, X, Y, 0.f, -Velocity, true})
                ? EResponse::Retire : EResponse::Reject;
        }, Next);
}

FImpulses Impulses(const FSparks& Sparks)
{
    FImpulses Result;
    for (const auto& E : Sparks.Events().Events())
        if (E.Splash && E.Step == Sparks.Events().Now())
            Result.push_back({static_cast<std::uint32_t>(E.Step), E.X, E.Y, -E.Velocity});
    return Result;
}

bool CheckInteraction()
{
    FGraph Graph;
    const auto Start = Graph.Input<FSparks>("PreviousSparks");
    const auto Surface = Graph.Input<FField>("PreviousWater");
    const auto Camera = Graph.Input<float>("CameraX", true);
    const auto Sparks = Graph.Add<FSparks>("Fall", {Start}, [](FContext& C)
    {
        FSparks Next;
        return Simulate(C.Read<FSparks>(0), Next) && C.Write(std::move(Next));
    });
    const auto Hits = Graph.Map("SplashImpulses", Impulses, Sparks);
    const auto Water = Graph.Add<FField>("Waves", {Surface, Hits}, [](FContext& C)
    {
        FField Next;
        return Advance(C.Read<FField>(0), C.Read<FImpulses>(1), Next) && C.Write(std::move(Next));
    });
    const auto Facing = Graph.Map("ViewX", [](const FSparks& State, float Eye)
    {
        return static_cast<float>(State.Rows().Column<0>().at(0)) - Eye;
    }, Sparks, Camera);
    std::string Error;
    CHECK(Graph.Compile(Error));
    FInstance World;
    FRun Empty(Graph, World);
    CHECK(Empty.Execute() && Empty.Stats().Executed == 0 && !Empty.Explain(Sparks));
    FSparks Previous;
    CHECK(Simulate({}, Previous));
    auto Field = MakeField(7, 5);
    constexpr auto Cell = 2 * 7 + 3;
    for (std::uint32_t Step = 1; Step <= 3; ++Step)
    {
        FSparks Reference;
        FField Expected;
        CHECK(Simulate(Previous, Reference));
        const auto Events = Impulses(Reference);
        CHECK(Advance(Field, Events, Expected));
        CHECK(Reference.Pending().size() == (Step == 1 ? 1u : 0u));
        CHECK(Events.size() == (Step == 2 ? 1u : 0u));
        if (Step == 2)
        {
            CHECK(Reference.Rows().Size() == 2 && Expected.Cells[Cell].Height == -.5f);
            // Supply an empty interaction stream while water still advances.
            // No particle or camera input is bound, so a stray demand would fail.
            FRun Quiet(Graph, World);
            CHECK(Quiet.Bind(Surface, Step, Field) && Quiet.Bind(Hits, Step, FImpulses{}));
            CHECK(Quiet.AdvanceFrom(Step - 1) && Quiet.Require(Water) && Quiet.Execute());
            CHECK(Quiet.Stats().Executed == 1 && !Quiet.Explain(Sparks));
            CHECK(Quiet.Get<FField>(Water)->Cells[Cell].Height == 0.f);
            Quiet.Cancel();
        }
        const auto Bind = [&](FRun& Run)
        {
            return Run.Bind(Start, Step, Previous) && Run.Bind(Surface, Step, Field) && Run.Require(Water);
        };
        if (Step <= 2)
        {
            FRun Cancelled(Graph, World);
            CHECK(Bind(Cancelled) && Cancelled.AdvanceFrom(Step - 1) && Cancelled.Execute());
            CHECK(*Cancelled.Get<FSparks>(Sparks) == Reference && *Cancelled.Get<FField>(Water) == Expected);
            Cancelled.Cancel();
            CHECK(!Cancelled.Commit() && World.Step() == Step - 1 && !Cancelled.Get<FField>(Water));
        }
        FRun Tick(Graph, World);
        CHECK(Bind(Tick) && Tick.AdvanceFrom(Step - 1) && Tick.Execute());
        CHECK(Tick.Stats().Executed == 3 && !Tick.Explain(Facing));
        CHECK(*Tick.Get<FSparks>(Sparks) == Reference && *Tick.Get<FField>(Water) == Expected);
        CHECK(Tick.Get<FImpulses>(Hits)->size() == Events.size() && Tick.Commit() && World.Step() == Step);
        if (Step == 2)
        {
            FRun Views(Graph, World);
            CHECK(Bind(Views) && Views.Bind(Camera, 1, 0.f, 11) && Views.Bind(Camera, 2, 2.f, 12));
            CHECK(Views.Require(Facing, 11) && Views.Require(Facing, 12) && Views.Execute());
            CHECK(Views.Stats().Executed == 2 && Views.Stats().Reused == 3);
            CHECK(*Views.Get<float>(Facing, 11) - *Views.Get<float>(Facing, 12) == 2.f);
            CHECK(Views.Get<FField>(Water) == Tick.Get<FField>(Water));
            CHECK(Views.Get<FSparks>(Sparks) == Tick.Get<FSparks>(Sparks));
            CHECK(Views.Commit() && World.Step() == Step);
            FRun Moved(Graph, World);
            CHECK(Bind(Moved) && Moved.Bind(Camera, 3, 1.f, 11) && Moved.Bind(Camera, 2, 2.f, 12));
            CHECK(Moved.Require(Facing, 11) && Moved.Require(Facing, 12) && Moved.Execute());
            CHECK(Moved.Stats().Executed == 1 && Moved.Stats().Reused == 4);
            CHECK(*Moved.Get<float>(Facing, 11) == *Views.Get<float>(Facing, 11) - 1.f);
            CHECK(Moved.Get<FImpulses>(Hits) == Tick.Get<FImpulses>(Hits));
            CHECK(Moved.Commit() && World.Step() == Step);
        }
        Previous = *Tick.Get<FSparks>(Sparks);
        Field = *Tick.Get<FField>(Water);
    }
    CHECK(Field.Cells[Cell + 1].Height < 0.f && Field.Step == 3);
    std::puts("ComputeInteraction steps=3 impulses=1 cancelled_retries=2 views=2 moved_kernels=1");
    return true;
}
}

int main() { return CheckInteraction() ? 0 : 1; }
