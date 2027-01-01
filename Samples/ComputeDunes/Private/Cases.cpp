// Copyright (c) 2026 Maho Engine contributors.
#include "Initial.h"
#include <ComputeDunes/Dust.h>
#include <ComputeDunes/Runtime.h>
#include <ComputeField/SamplingGrid.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>

namespace
{
using namespace Maho;
using namespace Maho::ComputeDunes;
constexpr auto Center = 8 * Side + 8;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "ComputeDunesCases line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

bool Transport()
{
    const auto Initial = Generate();
    FField State;
    CHECK(Initial.Cells[Center].Height == .75f && Initial.Cells[Center].Wetness == 0.f);
    CHECK(Advance(Initial, {}, State) && State.Step == 1 && State.Cells == Initial.Cells);
    FField Spike;
    Spike.Cells[Center].Height = 1.f;
    FField Right, Left;
    CHECK(Advance(Spike, {1.f, 0.f, {}}, Right) && Advance(Spike, {-1.f, 0.f, {}}, Left));
    CHECK(Right.Cells[Center].Height == .75f && Right.Cells[Center + 1].Height == .25f);
    CHECK(Left.Cells[Center - 1].Height == .25f && Left.Cells[Center + 1].Height == 0.f);
    CHECK(Advance(Spike, {1.f, 1.f, {}}, Right));
    CHECK(Right.Cells[Center].Height == 1.f && Right.Cells[Center].Wetness == 1.f);
    CHECK(Advance(Right, {}, Left) && Left.Cells[Center].Wetness == .9375f);

    State = Initial;
    for (int Step = 0; Step < 128; ++Step)
    {
        FField Next;
        CHECK(Advance(State, {.75f, 0.f, {}}, Next));
        State = Next;
    }
    for (std::uint32_t Y = 0; Y < Side; ++Y)
    {
        double Change{};
        for (std::uint32_t X = 0; X < Side; ++X)
        {
            const auto I = Y * Side + X;
            Change += static_cast<double>(State.Cells[I].Height) - Initial.Cells[I].Height;
        }
        CHECK(std::abs(Change) < 1.e-5);
    }
    CHECK(State.Cells != Initial.Cells);

    CHECK(Advance(Initial, {0.f, 0.f, {{8, 8, .25f}}}, State));
    CHECK(State.Cells[Center].Height == .5f && State.Cells[Center + 2] == Initial.Cells[Center + 2]);
    CHECK(State.Cells[Center + Side].Height == Initial.Cells[Center + Side].Height - .125f);
    CHECK(State.Cells[Center - Side - 1].Height == Initial.Cells[Center - Side - 1].Height - .0625f);
    CHECK(Advance(Initial, {0.f, 0.f, {{0, 0, .5f}}}, State));
    CHECK(State.Cells[0].Height == 0.f && State.Cells[Side - 1] == Initial.Cells[Side - 1]);
    FCell Cell;
    CHECK(SampleAt(Initial, 8.5f, 8.f, Cell) && Cell.Height == .7109375f);
    CHECK(SampleAt(Initial, 16.f, 16.f, Cell) && Cell == Initial.Cells.back());
    const auto Nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(!SampleAt(Initial, Nan, 0.f, Cell) && !SampleAt(Initial, 8.f, 16.1f, Cell));
    CHECK(Cell == Initial.Cells.back());
    const auto Old = State;
    CHECK(!Advance(State, {}, State));
    CHECK(!Advance(Initial, {Nan, 0.f, {}}, State));
    CHECK(!Advance(Initial, {0.f, 1.1f, {}}, State));
    CHECK(!Advance(Initial, {0.f, 0.f, {{Side, 0, .3f}}}, State));
    CHECK(!Advance(Initial, {0.f, 0.f, {{0, 0, .51f}}}, State));
    auto Invalid = Initial;
    Invalid.Step = std::numeric_limits<std::uint64_t>::max();
    CHECK(!Advance(Invalid, {}, State));
    CHECK(State == Old);
    return true;
}

bool Particles()
{
    const auto Dry = FirstStep();
    auto Rain = Dry;
    Rain.Rain = 1.f;
    FField A, B;
    CHECK(Advance(Generate(), Dry, A) && Advance(Generate(), Rain, B));
    FDust Dust, Wet;
    CHECK(Dust.Advance(A, Dry) && Dust.Grains().size() == 9);
    CHECK(Wet.Advance(B, Rain) && Wet.Grains().empty());
    const std::vector<FGrain> First(Dust.Grains().begin(), Dust.Grains().end());
    for (const auto& G : First)
    {
        FCell Ground;
        CHECK(SampleAt(A, G.X, G.Y, Ground) && G.Z > Ground.Height && G.Size > 0.f);
    }
    CHECK(Dust.Advance(A, Dry) && !Dust.Advance(A, Rain) && !Dust.Advance(B, Dry));
    auto Skipped = A;
    Skipped.Step += 2;
    CHECK(!Dust.Advance(Skipped, Dry) && std::ranges::equal(First, Dust.Grains()));
    CHECK(Advance(A, {}, B) && Dust.Advance(B, {}));
    CHECK(Dust.Grains().size() == First.size() && Dust.Grains()[0].X != First[0].X);
    FDust Late;
    CHECK(!Late.Advance(B, {}) && Late.Grains().empty());
    FReplayWindow Replay{Generate(), {Dry, {}}};
    CHECK(Late.Restore(Replay, B) && std::ranges::equal(Dust.Grains(), Late.Grains()));
    Replay.Inputs[0].Wind = 0.f;
    CHECK(!Late.Restore(Replay, B) && std::ranges::equal(Dust.Grains(), Late.Grains()));
    Replay.Inputs.pop_back();
    CHECK(!Late.Restore(Replay, B) && std::ranges::equal(Dust.Grains(), Late.Grains()));
    for (int I = 0; I < 3; ++I)
    {
        CHECK(Advance(B, {}, A) && Dust.Advance(A, {}));
        B = A;
    }
    CHECK(Dust.Grains().empty());

    FForcing Many;
    Many.Prints.assign(MaxPrints, FPrint{8, 8, .5f});
    FDust Busy;
    A = Generate();
    for (unsigned I = 1; I <= 10; ++I)
    {
        CHECK(Advance(A, Many, B) && Busy.Advance(B, Many));
        CHECK(Busy.Grains().size() == 64u * std::min(I, 4u));
        A = B;
    }
    Many.Prints.push_back({0, 0, .2f});
    CHECK(!Advance(A, Many, B) && !Busy.Advance(B, Many) && Busy.Grains().size() == 256);
    CHECK(Advance(A, Rain, B) && Busy.Advance(B, Rain) && Busy.Grains().empty());
    return true;
}

bool Codec()
{
    const FRecipe Recipe{6, 40};
    const auto Version = Identify(Recipe);
    CHECK(Version && !Identify({Side, 0}) && !Identify({0, 101}));
    CHECK(Version != Identify({7, 40}) && Version != Identify({6, 41}));
    FInitial Initial{std::make_shared<const FField>(Generate(Recipe)), Version, 0};
    std::vector<std::byte> Bytes;
    CHECK(Encode(Recipe, Initial, Bytes) && Bytes.size() == InitialBytes);
    auto Loaded = Decode(Recipe, Bytes);
    CHECK(Loaded.Value && Loaded.Version == Version && *Loaded.Value == *Initial.Value);
    CHECK(!Decode({6, 41}, Bytes).Value && !Encode({5, 40}, Initial, Bytes));
    ++Initial.Step;
    CHECK(!Encode(Recipe, Initial, Bytes));
    auto Bad = Bytes;
    Bad[48] ^= std::byte{1};
    CHECK(!Decode(Recipe, Bad).Value);
    Bad.pop_back();
    CHECK(!Decode(Recipe, Bad).Value);
    for (const auto Offset : {4u, 8u, 12u, 16u, 24u, 28u, 32u, 36u, 40u})
    {
        Bad = Bytes;
        Bad[Offset] ^= std::byte{1};
        Bad.resize(Bad.size() - 8);
        FAssetBinaryWriter Writer(Bad);
        Writer.WriteU64(ComputeAssetHash64(Bad.data(), Bad.size()));
        CHECK(!Decode(Recipe, Bad).Value);
    }
    for (const float Invalid : {-1.f, 1.5f, std::numeric_limits<float>::quiet_NaN()})
    {
        Bad = Bytes;
        Bad.resize(Bad.size() - 12);
        FAssetBinaryWriter Writer(Bad);
        Writer.WriteF32(Invalid);
        Writer.WriteU64(ComputeAssetHash64(Bad.data(), Bad.size()));
        CHECK(!Decode(Recipe, Bad).Value);
    }
    return true;
}

#include "RuntimeCases.h"
}

int main(int Count, char** Args)
{
    if (Count == 3 && std::string_view(Args[1]) == "--join") return Join(Args[2]) ? 0 : 1;
    if (Count != 1 || !Transport() || !Particles() || !Codec() || !Grid() || !Persistent()) return 1;
    std::printf("ComputeDunes transport_steps=128 dry_burst=9 wet_burst=0 active_peak=256 invalid_codec=rejected "
                "triangles=512 sustained_steps=4096 replay_max=4\n");
    return 0;
}
