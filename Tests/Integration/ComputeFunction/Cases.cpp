// Copyright (c) 2026 Maho Engine contributors.
#include <ComputeFunction/Charge.h>
#include <ComputeGraph/Replay.h>
#include <Asset/AssetFormat.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

namespace
{
using namespace Maho;
using namespace Maho::Compute;
using namespace Maho::Charge;

#define CHECK(Expr) do { if (!(Expr)) { std::fprintf(stderr, "ComputeFunction line %d: %s\n", \
    __LINE__, #Expr); return false; } } while (false)

bool Columns()
{
    Expr::FBuilder B;
    const auto X = B.Argument("Position", 2, "metres");
    const auto Y = B.Argument("Bias");
    const auto K = B.Capture("Gain");
    B.Output("Offset", Y + K);
    B.Output("Scaled", X * K);
    B.Output("Unused", B.Capture("UnusedInput"));
    Expr::FProgram Program;
    std::string Error;
    CHECK(B.Compile({"Scaled", "Offset"}, Program, Error) && Program.Inputs().size() == 3);
    Expr::FValue Positions[]{{0.f, 0.f}, {1.f, 2.f}, {-2.f, 3.f}};
    const Expr::FValue Bias[]{1.f, 2.f, 3.f};
    FColumn Data[]{{"Bias", Bias}, {"Position", Positions, "metres"}};
    FCapture Fixed[]{{"Gain", 2.f}};
    FState Result;
    constexpr auto Budget = 4 * sizeof(Expr::FValue);
    CHECK(EvaluateRows(Program, Data, Fixed, {1, 2}, Budget, Result, Error));
    CHECK(Result.size() == 4 && Result[0].Width == 2 && Result[1].Width == 1);
    CHECK(Result[0].Data[0] == 2.f && Result[0].Data[1] == 4.f && Result[1].Data[0] == 4.f);
    CHECK(Result[2].Data[0] == -4.f && Result[2].Data[1] == 6.f && Result[3].Data[0] == 5.f);
    CHECK(!EvaluateRows(Program, Data, Fixed, {2, 2}, Budget, Result, Error));
    CHECK(!EvaluateRows(Program, Data, Fixed, {1, 2}, Budget - 1, Result, Error));
    CHECK(!EvaluateRows(Program, Data, Fixed, {std::numeric_limits<std::size_t>::max(), 1}, Budget, Result, Error));
    CHECK(!EvaluateRows(Program, Data, {}, {1, 2}, Budget, Result, Error));
    Fixed[0].Name = "Position";
    CHECK(!EvaluateRows(Program, Data, Fixed, {1, 2}, Budget, Result, Error));
    Fixed[0].Name = "Gain";
    Data[1].Semantic = "pixels";
    CHECK(!EvaluateRows(Program, Data, Fixed, {1, 2}, Budget, Result, Error));
    Data[1].Semantic = "metres";
    Positions[2] = 0.f; // first row succeeds, second row has a mismatched width
    CHECK(!EvaluateRows(Program, Data, Fixed, {1, 2}, Budget, Result, Error));
    CHECK(Result.size() == 4 && Result[2].Data[1] == 6.f && !Error.empty());
    return true;
}

bool ReplayContract()
{
    FModel Model, Foreign;
    const FRecipe Recipe{19, 7, 3, -2};
    const auto Initial = Model.Replay(Recipe);
    CHECK(Initial.Value);
    auto State = Initial;
    std::string Error;
    unsigned Bound{}, Identified{};
    auto Replay = [&](auto Next, unsigned Target, unsigned Budget, unsigned FailAt)
    {
        return ReplayTo(Model.Plan, Model.Previous, Next, State, Target, Budget,
            [&](FRun& Run, std::uint64_t) { ++Bound; return Model.Bind(Run, Recipe.Feed); },
            [&](const FRun& Run)
            {
                ++Identified;
                return Identified == FailAt ? FRevision{} : Model.Produced(Run);
            }, State, Error);
    };
    auto Unchanged = [&]
    {
        return Initial.Value == State.Value && Initial.Step == State.Step && Initial.Version == State.Version;
    };
    CHECK(!Replay(Model.Next, 2, 1, 0) && !Error.empty());
    CHECK(!Replay(Model.Next, 6, 2, 0));
    CHECK(!Replay(Foreign.Next, 3, 0, 0));
    CHECK(!Replay(Model.Previous, 3, 0, 0));
    CHECK(Replay(Model.Next, 3, 0, 0) && !Bound && !Identified && Error.empty() && Unchanged());
    // An in-place retry must see the original sample even when a prefix succeeded privately.
    CHECK(!Replay(Model.Next, 6, 3, 2) && Bound == 2 && Identified == 2 && Unchanged());
    CHECK(Replay(Model.Next, 6, 3, 0) && Bound == 5 && Identified == 5 && Error.empty());
    auto Expected = Recipe;
    Expected.Step = 6;
    CHECK(State.Step == 6 && State.Version == Model.Replay(Expected).Version);
    return true;
}

bool Checkpoint()
{
    FModel Model;
    const FRecipe Recipe{239, 37, 5, 7};
    const FKey Key{Recipe, Model.Revision};
    const auto Live = Model.Replay(Recipe);
    std::vector<std::byte> Data;
    CHECK(Live.Value && Key.Encode(Live, Data));
    auto Loaded = Key.Decode(Data);
    CHECK(Loaded.Value && Loaded.Value->size() == Recipe.Count);
    auto Alternate = Loaded;
    const std::int32_t Future[]{12, -8, 3}, Other[]{12, -8, 9}, Bad[]{12, 257};
    CHECK(!Model.Advance(Loaded, Bad) && Loaded.Step == Recipe.Step && Loaded.Version == Live.Version);
    CHECK(Model.Advance(Loaded, Future) && Loaded.Step == Recipe.Step + 3);
    CHECK(Model.Advance(Alternate, Other) && Alternate.Version != Loaded.Version);
    CHECK(!Key.Encode(Loaded, Data));
    for (std::size_t I = 0; I < Recipe.Count; ++I)
    {
        // Independent scalar oracle. Includes the wrap of the initial row pattern.
        float Oracle = static_cast<float>(1 + (I + Recipe.First) % 251) / 256.f;
        auto Apply = [&](std::int32_t V) { Oracle = std::clamp(.875f * Oracle + static_cast<float>(V) / 256.f, 0.f, 1.f); };
        for (unsigned J = 0; J < Recipe.Step; ++J) Apply(Recipe.Feed);
        CHECK(std::abs((*Live.Value)[I].Data[0] - Oracle) <= 1.e-6f);
        for (auto Value : Future) Apply(Value);
        CHECK(std::abs((*Loaded.Value)[I].Data[0] - Oracle) <= 1.e-6f);
        CHECK((*Alternate.Value)[I].Data[0] > (*Loaded.Value)[I].Data[0]);
    }
    auto Changed = Key;
    ++Changed.Program;
    CHECK(!Changed.Decode(Data).Value);
    Changed = Key;
    ++Changed.Recipe.Count;
    CHECK(!Changed.Decode(Data).Value);
    Changed = Key;
    ++Changed.Recipe.Feed;
    CHECK(!Changed.Decode(Data).Value);
    Changed = Key;
    Changed.Recipe.First = Cells - 1;
    CHECK(!Changed.Version() && !Model.Replay(Changed.Recipe).Value);
    Data.back() ^= std::byte{1};
    CHECK(!Key.Decode(Data).Value);
    Data.pop_back();
    CHECK(!Key.Decode(Data).Value);
    // Out-of-range value with a consistent checksum must still be rejected.
    Data.resize(Data.size() - 11);
    FAssetBinaryWriter W(Data);
    W.WriteF32(2.f);
    W.WriteU64(ComputeAssetHash64(Data.data(), Data.size()));
    CHECK(!Key.Decode(Data).Value);
    return true;
}
}

int main()
{
    return Columns() && ReplayContract() && Checkpoint() ? 0 : 1;
}
