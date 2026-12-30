#include "Gameplay/Session.h"
#include "Tests/Smoke.h"

#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyEmergency(const FCatalog& Data)
{
    // Delay ordinary spending until the no-income threshold. The script
    // never requests a refinery or a miner and never places the refinery.
    const FOptions Opt{.Country = 7, .Enemy = 8, .Units = 0, .Crates = false, .Fast = false};
    FSession Game(Data, Opt, R"lua(
        Maho.GameplayFeature {
            Name="Emergency", Order=10, Before={"Battle"}, Access={Commands={"Issue"}},
            OnFixedTick=function(ctx)
                local now=ctx.Input.frame+1
                local function issue(role) ctx:Command("Issue",0,{role=role}) end
                if now==1 then issue("computer") issue("deploy")
                elseif now==40 then issue("power")
                elseif now<=1000 and now%30==0 then issue("place")
                elseif now==4999 then issue("economy")
                elseif now>=5000 and (now-5000)%30==0 then issue("economy") issue("buildBase") end
            end
        }
    )lua");
    const auto& V = Game.View();
    const auto& H = V.Houses[1];
    const auto& Side = Data.Factions[FactionIndex(Opt.Enemy)];
    const auto& Q = H.Queues[0];
    for (int I = 0; I < 4999; ++I) Game.Step();
    if (V.Frame != 4999 || !H.Tech.contains(Side.Power) || H.Tech.contains("PROC") || H.Income ||
        H.Recovering || !Q.empty())
        throw std::runtime_error("emergency: expected idle powered base without income before frame 5000");
    Game.Step();
    if (!H.Recovering || Q.size() != 1 || Data.Rules[Q.front().Type].Id != Side.Ref)
        throw std::runtime_error("emergency: recovery did not preempt ordinary production");
    int Delivered = 0;
    for (int I = 0; I < 4000 && V.Winner < 0; ++I)
    {
        Game.Step();
        if (!Delivered && H.Tech.contains("PROC"))
            for (const auto& A : V.Actors)
                if (A.Team == 1 && Data.Rules[A.Type].Id == Data.Rule(Side.Ref).FreeUnit) Delivered = V.Frame;
        if (H.Recovering) continue;
        if (!Delivered || Q.empty() || Data.Rules[Q.front().Type].Id == Side.Ref)
            throw std::runtime_error("emergency: recovery ended without miner or normal order");
        std::printf("PASS emergency: recovery at 5000, free miner at %d, resumed %s at %d.\n",
                    Delivered, Data.Rules[Q.front().Type].Id.c_str(), V.Frame);
        return;
    }
    throw std::runtime_error("emergency: recovery stalled");
}
} // namespace Maho::Skirmish
