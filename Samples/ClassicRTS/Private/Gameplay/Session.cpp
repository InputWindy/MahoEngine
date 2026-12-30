#include "Gameplay/Session.h"
#include "Gameplay/Battle.h"
#include <algorithm>
#include <stdexcept>

namespace Maho::Skirmish
{
using V = FScriptValue;
FSession::FSession(const FCatalog& Data, const FOptions& Opt, std::string_view Source)
    : Catalog(Data), Options(Opt)
{
    Battle = Game.AddFeature<FBattleFeature>(Catalog, Options, Pending);
    if (!Battle) throw std::runtime_error("cannot install battle");
    const auto Issue = [this](const FGameplayContext&, FEntity, const V& Args) {
        const auto* Value = Args.FindMapValue("role");
        if (!Value) throw std::runtime_error("missing order role");
        const std::string Role(Value->AsString());
        FCommand C{EAction::Order, 1};
        if (Role == "deploy")
            C.Action = EAction::Deploy;
        else if (Role == "place")
        {
            C.Action = EAction::Place;
            C.Type = -1;
        }
        else if (Role == "guardArmor")
            C.Action = EAction::GuardArmor;
        else if (Role == "computer")
            C.Action = EAction::EnableComputer;
        else if (Role == "economy")
            C.Action = EAction::ManageEconomy;
        else if (Role == "buildBase")
            C.Action = EAction::BuildBase;
        else if (Role == "assault")
            C.Action = EAction::Assault;
        else if (Role == "strike")
            C.Action = EAction::Strike;
        else
        {
            C.Type = Battle->Resolve(1, Role);
            if (C.Type < 0) throw std::runtime_error("unknown Commander role: " + Role);
        }
        Pending.push_back(C);
        return TScriptResult<V>::Ok({});
    };
    if (!Scripts.Bind({"Issue", false, true, Issue}) ||
        !Scripts.Load(GetServiceRegistry(), Source, "Commander.lua") || !Scripts.Install(Game) ||
        !Game.Initialize({.WorldName = "Skirmish"}))
        throw std::runtime_error("gameplay setup failed: " + std::string(Scripts.Error()));
    Publish();
}

void FSession::Send(FCommand Order)
{
    if (Order.Team != 0 || Snapshot.Winner >= 0) return;
    if (Order.Action == EAction::Surrender &&
        (!SurrenderAvailable(Snapshot) || std::any_of(Pending.begin(), Pending.end(),
            [](const auto& C) { return C.Action == EAction::Surrender; }))) return;
    // Lua regenerates computer commands from the same snapshots during replay.
    Journal.push_back({Snapshot.Frame, Order});
    Pending.push_back(std::move(Order));
}

void FSession::Publish()
{
    if (!Game.WithCompletedTick([&](auto&, const auto&) { Battle->Snapshot(Snapshot); }))
        throw std::runtime_error("incomplete gameplay frame");
}

void FSession::Step()
{
    if (Snapshot.Winner >= 0) return;
    if (!Scripts.SetInput(Battle->Intel()) ||
        Game.Tick({.FrameNumber = std::uint64_t(Snapshot.Frame) + 1, .DeltaTime = FMatchTraits::DefaultFixedDt}) !=
            EGameplayTickResult::Success)
        throw std::runtime_error("gameplay tick " + std::string(Game.GetFailedFeatureName()) + " " +
                                 std::string(Scripts.Error()));
    Publish();
}
} // namespace Maho::Skirmish
