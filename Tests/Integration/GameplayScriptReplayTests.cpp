// Copyright (c) 2026 Maho Engine contributors.
#include <ScriptFeature/GameplayScriptReplay.h>
#include <GameplayFramework/GameplayReplayArchive.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace
{
using namespace Maho;
using V = FScriptValue;
using EError = EGameplayReplayError;
constexpr std::uint64_t Scenario = 13001;
constexpr std::size_t KStepLimit = 128;
constexpr auto KFormat = EArchiveFormatType::Binary;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
    std::fprintf(stderr, "GameplayScriptReplay line %d: %s\n", __LINE__, #__VA_ARGS__); return false; \
} } while (false)

struct FRules
{
    using FSeed = std::int64_t;
    struct FInput
    {
        std::int32_t Amount = 0;
        bool Double = false;
    };
    struct FObservation
    {
        std::int64_t Balance = 0;
        std::uint64_t Turn = 0;
        bool operator==(const FObservation&) const = default;
    };

    static constexpr std::string_view Name = "ledger.lua";
    static constexpr std::string_view Source = R"lua(
        Maho.Component{Name='Account', Fields={balance=Maho.Int()}}
        local turn=0
        Maho.GameplayFeature{
            Name='Ledger', Replay=true, Structural=true, Write={'Account'},
            OnAttach=function(ctx)
                ctx:Spawn({Account={balance=ctx.Input}})
                ctx:Output({balance=ctx.Input,turn=turn})
            end,
            OnTick=function(ctx)
                turn=turn+1
                for _,a in ctx:Query('Account') do
                    a.balance=a.balance+ctx.Input.amount*(ctx.Input.double and 2 or 1)
                    ctx:Output({balance=a.balance,turn=turn})
                end
            end
        }
    )lua";

    static V InitialInput(FSeed Seed) { return Seed >= 0 && Seed <= 1000 ? V::MakeInt(Seed) : V{}; }
    static V Input(const FInput& Command)
    {
        if (Command.Amount < 0 || Command.Amount > 1000) return {};
        return V::MakeMap({{"amount", V::MakeInt(Command.Amount)}, {"double", V::MakeBool(Command.Double)}});
    }
    static FObservation Observe(const V& Output, std::uint64_t Tick)
    {
        const auto* Turn = Output.FindMapValue("turn");
        const auto* Balance = Output.FindMapValue("balance");
        if (!Turn || !Turn->IsInt() || Turn->AsInt() < 0 || static_cast<std::uint64_t>(Turn->AsInt()) != Tick
            || !Balance || !Balance->IsInt())
            throw std::runtime_error("invalid ledger observation");
        return {Balance->AsInt(), Tick};
    }
};

using FWorld = TGameplayScriptReplayWorld<FRules>;
using FTape = FWorld::FTape;
struct FNoReplay : FRules
{
    static constexpr std::string_view Source = R"lua(
        Maho.GameplayFeature{Name='LiveOnly', OnTick=function(ctx) end}
    )lua";
};

bool SaveAndRestore(const IArchiveService& Archive)
{
    FTape Tape;
    std::unique_ptr<TGameplayScriptReplayWorld<FNoReplay>> Unsupported;
    const auto Rejected = Tape.Start(Unsupported, 5, Scenario);
    CHECK(Rejected.Error == EError::UnsupportedFeature && Rejected.Feature == "LiveOnly" && !Unsupported);

    std::unique_ptr<FWorld> Live;
    CHECK(Tape.Start(Live, 17, Scenario) && Tape.Initial == FRules::FObservation{17, 0});
    CHECK(Tape.Record(*Live, {}, {-1, false}, KStepLimit).Error == EError::Input && !Tape.Count);
    CHECK(Tape.Record(*Live, {.FrameNumber=1, .DeltaTime=0}, {2, false}, KStepLimit));
    CHECK(Tape.Record(*Live, {.FrameNumber=1, .DeltaTime=0.125}, {3, true}, KStepLimit));
    CHECK(Tape.Record(*Live, {.FrameNumber=9, .DeltaTime=0.25}, {7, false}, KStepLimit));
    const auto Saved = Live->Observe();
    CHECK(Saved == FRules::FObservation{32, 3});
    std::vector<std::byte> Bytes;
    CHECK(Archive.Serialize(Tape, KFormat, Bytes).bSucceeded && !Bytes.empty() && Bytes.size() <= 65536);

    // Load into an unrelated live world. Failed attempts must preserve both
    // its script state and the recording it can still append to.
    FTape Other;
    std::unique_ptr<FWorld> Restored;
    CHECK(Other.Start(Restored, 90, Scenario) && Other.Record(*Restored, {}, {5, true}, KStepLimit));
    const auto* Original = Restored.get();
    const auto Before = Restored->Observe();
    CHECK(LoadGameplayReplay(Archive, std::span(Bytes).first(Bytes.size() - 1), Other, Restored,
        Scenario, KStepLimit).Error == EError::InvalidRecording);
    CHECK(LoadGameplayReplay(Archive, Bytes, Other, Restored, Scenario, 2).Error == EError::Capacity);
    CHECK(LoadGameplayReplay(Archive, Bytes, Other, Restored, Scenario + 1, KStepLimit).Error == EError::WrongScenario);
    auto Bad = Tape;
    ++Bad.Steps[1].Expected.Balance;
    std::vector<std::byte> Divergent;
    CHECK(Archive.Serialize(Bad, KFormat, Divergent).bSucceeded);
    const auto Failure = LoadGameplayReplay(Archive, Divergent, Other, Restored, Scenario, KStepLimit);
    CHECK(Failure.Error == EError::Diverged && Failure.Tick == 2);
    CHECK(Restored.get() == Original && Restored->Observe() == Before && Other.Seed == 90 && Other.Count == 1);
    CHECK(Other.Record(*Restored, {}, {1, false}, KStepLimit) && Restored->Observe().Balance == 101);
    CHECK(LoadGameplayReplay(Archive, Bytes, Other, Restored, Scenario, KStepLimit));
    CHECK(Other.Count == Tape.Count && Restored->Observe() == Saved && Live->Observe() == Saved);

    // Exercise both the reconstructed ECS balance and the private Lua turn counter.
    for (int I = 0; I < 16; ++I)
    {
        const FGameplayFrameParams Params{.FrameNumber=10u + static_cast<unsigned>(I), .DeltaTime=0.0625};
        const FRules::FInput Command{I, I % 2 == 0};
        CHECK(Tape.Record(*Live, Params, Command, KStepLimit) && Other.Record(*Restored, Params, Command, KStepLimit));
        CHECK(Restored->Observe() == Live->Observe());
    }
    CHECK(Other.Restore(Restored, Scenario) && Restored->Observe() == FRules::FObservation{208, 19});
    return true;
}
#undef CHECK
} // namespace

bool TestGameplayScriptReplay()
{
    auto Reflect = Maho::GetReflectRegistry();
    auto Archive = Maho::GetArchiveService();
    if (!Reflect || !Archive) return false;
    using FInput = FRules::FInput;
    using FObservation = FRules::FObservation;
    bool Input = false, Observation = false, Replay = false, Passed = false;
    try
    {
        Input = Maho::TReflectTypeBuilder<FInput>("Ledger.Input")
            .Field("Amount", &FInput::Amount).Field("Double", &FInput::Double).Register(*Reflect);
        Observation = Input && Maho::TReflectTypeBuilder<FObservation>("Ledger.Observation")
            .Field("Balance", &FObservation::Balance).Field("Turn", &FObservation::Turn).Register(*Reflect);
        Replay = Observation && Maho::RegisterReplay<FTape>(*Reflect, "Ledger.Replay");
        Passed = Replay && SaveAndRestore(*Archive);
    }
    catch (...) { Passed = false; }
    if (Replay && !Maho::UnregisterReplay<FTape>(*Reflect)) Passed = false;
    if (Observation && !Reflect->UnregisterType(Maho::TypeToken<FObservation>())) Passed = false;
    if (Input && !Reflect->UnregisterType(Maho::TypeToken<FInput>())) Passed = false;
    return Passed;
}
