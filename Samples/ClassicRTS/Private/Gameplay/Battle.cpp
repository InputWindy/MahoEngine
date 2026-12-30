#include "Gameplay/Battle.h"
#include "Gameplay/Scoring.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace Maho::Skirmish
{
int FBattleFeature::Index(std::string_view Name) const
{
    const auto* R = Data.Find(Name);
    return R ? int(R - Data.Rules.data()) : -1;
}

int FBattleFeature::Resolve(int Team, std::string_view Name) const
{
    const auto& S = Side(Team);
    if (Name == "power") return Index(World.Houses[Team].AlternatePower ? "NAPOWR" : S.Power);
    if (Name == "refinery") return Index(S.Ref);
    if (Name == "barracks") return Index(S.Barr);
    if (Name == "factory") return Index(S.Factory);
    if (Name == "radar") return Index(World.Houses[Team].Country == 0 ? "AMRADR" : S.Radar);
    if (Name == "lab") return Index(S.Lab);
    if (Name == "soldier") return Index(S.Inf);
    if (Name == "tank") return Index(S.Tank);
    if (Name == "miner") return Index(Data.Rule(S.Ref).FreeUnit);
    if (Name == "super") return Index(S.Super);
    return -1;
}

FScriptValue FBattleFeature::Intel() const
{
    // Lua receives only the computer's economy, technology and readiness.
    const auto& H = World.Houses[1];
    const auto* Home = Actor(World, H.Home);
    const int Difficulty = std::clamp(Options.Level, 1, 3) - 1;
    using V = FScriptValue;
    const auto I = [](int N) { return V::MakeInt(N); };
    int Forces = 0, Ready = 0, Armed = 0, Miners = 0;
    for (const auto& A : World.Actors)
    {
        if (A.Team != 1 || Type(A).Building) continue;
        if (Type(A).Miner)
            ++Miners;
        else if (Type(A).Damage > 0)
            ++Forces;
    }
    for (int Lane : {0, 1})
        if (!H.Queues[Lane].empty() && H.Queues[Lane].front().Step == 54) ++Ready;
    for (const auto& [Name, Charge] : H.Charge)
        if (Data.Special(Name) && Charge >= Data.Special(Name)->Recharge) ++Armed;
    return V::MakeMap({{"frame", I(World.Frame)},
                       {"mcv", I(Home && Home->Team == 1 && Type(*Home).Id == Side(1).Mcv)},
                       {"deployAt", I(Data.AutoDeployDelay[Difficulty])},
                       {"teamDelay", I(Data.TeamDelay[Difficulty])},
                       {"surplus", I(Data.PowerSurplus)},
                       {"level", I(Options.Level)},
                       {"cash", I(H.Cash)},
                       {"yard", I(H.Tech.contains(Side(1).Yard))},
                       {"power", I(H.Tech.contains("POWER"))},
                       {"net", I(H.Capacity - H.Drain)},
                       {"refinery", I(H.Tech.contains("PROC"))},
                       {"barracks", I(H.Tech.contains("BARRACKS"))},
                       {"factory", I(H.Tech.contains("FACTORY"))},
                       {"radar", I(H.Tech.contains("RADAR"))},
                       {"lab", I(H.Tech.contains("TECH"))},
                       {"super", I(Options.Super && !H.Tech.contains(Side(1).Super))},
                       {"ready", I(Ready)},
                       {"busy", I(!H.Queues[0].empty())},
                       {"forces", I(Forces)},
                       {"miners", I(Miners)},
                       {"infantry", I(int(H.Queues[2].size()))},
                       {"vehicles", I(int(H.Queues[3].size()))},
                       {"armed", I(Armed)}});
}

FActor& FBattleFeature::Get(int Id)
{
    return *Registry->GetComponent<FActor>(Live.at(Id));
}
FOrders& FBattleFeature::Orders(int Id)
{
    return *Registry->GetComponent<FOrders>(Live.at(Id));
}

int FBattleFeature::Spawn(int Team, int Id, int X, int Y, int Build)
{
    const auto& R = Data.Rules.at(Id);
    FActor A{++NextSerial, Team, Id, R.Strength, Build};
    A.SpawnFrame = World.Frame;
    if (R.Building) PlantTiles.clear();
    A.X = float(X);
    A.Y = float(Y);
    auto Entity = Registry->CreateEntity(A, FOrders{});
    if (!Registry->IsAlive(Entity)) throw std::runtime_error("actor allocation failed");
    Live.emplace(A.Serial, Entity);
    World.Actors.push_back(A);
    return A.Serial;
}

void FBattleFeature::Refresh()
{
    PlantTiles.clear();
    World.Actors.clear();
    World.Attached.clear();
    const auto& Read = std::as_const(*Registry);
    for (auto [Id, E] : Live)
    {
        const auto& A = *Read.GetComponent<FActor>(E);
        if (!A.Riding) World.Actors.push_back(A);
        else if (A.HP > 0)
        {
            const auto Host = Live.find(A.Riding);
            if (Host != Live.end())
            {
                const auto& Seats = Read.GetComponent<FActor>(Host->second)->Passengers;
                if (std::find(Seats.begin(), Seats.end(), Id) != Seats.end()) continue;
            }
            World.Attached.push_back(A);
        }
    }
}

void FBattleFeature::Announce(std::string Text)
{
    World.Message = std::move(Text);
    World.MessageUntil = World.Frame + 110;
}

// Revisit a stationary actor when its veteran sight radius changes.
void FBattleFeature::Explore()
{
    World.Gaps.clear();
    for (const auto& [Id, E] : Live)
    {
        auto& A = Get(Id);
        if (A.Team < 0 || A.HP <= 0 || A.Build > 0 || A.Riding) continue;
        if (Type(A).GapRadiusInCells > 0) World.Gaps.push_back(Id);
        if (A.Team) continue;
        const auto* Origin = Data.Cell(int(std::round(A.X)), int(std::round(A.Y)));
        if (!Origin) continue;
        const int Cell = Key(Origin->X, Origin->Y);
        const int Radius = Data.SightRadius(Type(A), Trait(A, "SIGHT"));
        if (A.LastSightCell == Cell && A.LastSightRange == Radius) continue;
        A.LastSightCell = Cell;
        A.LastSightRange = Radius;
        Data.RevealGround(*Origin, Radius, World.Explored);
    }
}

bool FBattleFeature::OnAttach(const FGameplayContext& Ctx)
{
    Registry = Ctx.Registry;
    if (!Registry || Data.Starts.size() < 2 || Options.Cash < 0) return false;
    World.Explored.resize(Data.Cells.size());
    for (const auto& C : Data.Cells)
        if (C.Ore && C.Inside) World.Minerals.emplace(Key(C.X, C.Y), C.Ore);
    Random.Seed(Options.Seed);
    for (const auto& Site : Data.Sites)
    {
        const int TypeId = Index(Site.Id);
        if (TypeId < 0 || !Data.Rules[TypeId].Building) return false;
        auto& A = Get(Spawn(-1, TypeId, Site.X, Site.Y));
        // Fixed sites truncate. Civilian buildings below use nearest rounding.
        A.HP = std::max(1, Type(A).Strength * Site.Condition / 256);
    }
    for (const auto& Site : Data.CivicSites)
    {
        if (!Data.Cell(Site.X, Site.Y)) continue;
        const auto TypeId = Index(Site.Id);
        if (TypeId < 0 || !Data.Rules[TypeId].Civic) return false;
        const int Id = Spawn(-1, TypeId, Site.X, Site.Y);
        auto& A = Get(Id);
        A.CivicImage = Site.CivicImage;
        A.HP = std::max(1, (Type(A).Strength * Site.Condition + 128) / 256);
    }
    OpenScenario();
    Refresh();
    InitResources();
    Explore();
    Announce("選取基地車，按 D 展開");
    return true;
}

void FBattleFeature::Snapshot(FView& Out) const
{
    Out = World;
    Out.DeparturePaths = DeparturePaths;
    const auto& Read = std::as_const(*Registry);
    for (const auto& Shot : Impacts)
        if (Shot.Wave.Start) Out.Waves.push_back(Shot.Wave);
    for (const auto& A : Out.Actors)
    {
        if (A.Team != 0) continue;
        const auto& Order = *Read.GetComponent<FOrders>(Live.at(A.Serial));
        if (Order.Moving || Order.Target || Order.Guard || Order.Force) Out.PlayerOrders.emplace(A.Serial, Order);
        if (const auto It = Waypoints.find(A.Serial); It != Waypoints.end())
            for (const auto& Next : It->second)
            {
                Out.Waypoints[A.Serial].push_back(Key(Next.X, Next.Y));
                Out.Repeating[A.Serial].push_back(Next.Loop);
            }
    }
}

void FBattleFeature::Execute(const FCommand& C)
{
    const int T = C.Team;
    auto& H = World.Houses[T];
    if (H.DefeatFrame) return;
    if (C.Action == EAction::Surrender)
    {
        if (!T && SurrenderAvailable(World)) PendingSurrender = true;
        return;
    }
    int Id = C.Subject;
    if (C.Action == EAction::EnableComputer)
    {
        if (T)
        {
            H.Computer = true;
            H.BuildTime = Data.ComputerBuildTime[std::clamp(Options.Level, 1, 3) - 1];
        }
        return;
    }
    if (C.Action == EAction::ManageEconomy)
    {
        if (T && H.Computer) ManageEconomy(T);
        return;
    }
    if (C.Action == EAction::BuildBase)
    {
        if (T && H.Computer && !H.Liquidating && !H.Recovering) BuildBase(T);
        return;
    }
    if (C.Action == EAction::GuardArmor)
    {
        if (T) GuardArmor(T);
        return;
    }
    if (C.Action == EAction::Strike)
    {
        if (T == 0)
            Strike(C);
        else
            for (const auto& [Name, N] : H.Charge)
            {
                if (N < Data.Special(Name)->Recharge) continue;
                for (auto& A : World.Actors)
                    if (!A.Team && Type(A).Building)
                    {
                        auto Target = C;
                        Target.X = int(A.X);
                        Target.Y = int(A.Y);
                        Target.Special = Name;
                        Strike(Target);
                        break;
                    }
                break;
            }
        return;
    }
    if (C.Action == EAction::Assault)
    {
        const FActor* Target = nullptr;
        for (const auto& A : World.Actors)
        {
            const auto& R = Type(A);
            if (A.Team == T || A.Team < 0 || A.HP <= 0 || R.Wall) continue;
            if (R.Building || R.Id.ends_with("MCV"))
            {
                Target = &A;
                break;
            }
        }
        if (Target)
            for (auto& A : World.Actors)
                if (A.Team == T && !Type(A).Building && !Type(A).Miner && Type(A).Damage > 0)
                {
                    Orders(A.Serial) = {0, int(Target->X), int(Target->Y), 0, true, true};
                    Routes.erase(A.Serial);
                }
        return;
    }
    if (C.Action == EAction::Order || C.Action == EAction::Hold || C.Action == EAction::Place)
    {
        int IndexOf = C.Type;
        if (C.Action == EAction::Place && T && C.Type < 0)
        {
            IndexOf = -1;
            for (int Lane : {0, 1})
                if (!H.Queues[Lane].empty() && H.Queues[Lane].front().Step == 54)
                    IndexOf = H.Queues[Lane].front().Type;
        }
        if (IndexOf < 0 || IndexOf >= int(Data.Rules.size())) return;
        const auto& R = Data.Rules[IndexOf];
        if (R.Lane < 0 || R.Lane >= 6) return;
        auto& Q = H.Queues[R.Lane];
        if (C.Quantity != 1 && C.Quantity != 5) return;
        const auto Start = [&](FJob& Job, int Sequence) {
            Job.Sequence = Sequence;
            Job.Paused = false;
            Job.Left = Job.Period = H.Interval(Data, Data.Rules[Job.Type]);
        };
        if (C.Action == EAction::Hold)
        {
            if (Q.empty()) return;
            auto& Active = Q.front();
            // Even a Shift click suspends only the running job. Further clicks
            // remove the first matching waiting jobs before refunding the head.
            if (Active.Type == IndexOf && !Active.Paused && Active.Step < 54)
            {
                Active.Paused = true;
                Active.Left = Active.Period = 0;
                if (!T) Announce("已暫停");
                return;
            }
            for (int I = 0; I < C.Quantity; ++I)
            {
                const auto It = std::find_if(Q.begin() + 1, Q.end(),
                                             [&](const auto& Job) { return Job.Type == IndexOf; });
                if (It != Q.end())
                    Q.erase(It);
                else
                {
                    if (Q.front().Type != IndexOf) break;
                    const int Sequence = Q.front().Sequence;
                    H.Cash += Q.front().Paid;
                    Q.pop_front();
                    if (!Q.empty()) Start(Q.front(), Sequence);
                    if (!T) Announce("已取消");
                    break;
                }
                if (!T) Announce("已取消");
            }
        }
        else if (C.Action == EAction::Order)
        {
            if (!Q.empty() && Q.front().Type == IndexOf && Q.front().Paused && Q.front().Step < 54)
            {
                if (Factory(T, R)) Start(Q.front(), Q.front().Sequence);
                return;
            }
            // A building lane must be idle at the start of this gesture.
            // MaximumQueuedObjects counts the waiting list only.
            if ((R.Building && !Q.empty()) || !Factory(T, R)) return;
            for (int I = 0; I < C.Quantity && int(Q.size()) <= Data.MaximumQueuedObjects; ++I)
            {
                if (!Available(Data, World, Options, T, IndexOf)) break;
                FJob Job{IndexOf};
                if (Q.empty())
                {
                    Start(Job, ++H.FactorySequence);
                    if (!T) Announce("建造中");
                }
                Q.push_back(Job);
            }
        }
        else
        {
            if (!R.Building || Q.empty() || Q.front().Step != 54 || Q.front().Type != IndexOf ||
                !Factory(T, R)) return;
            int X = C.X, Y = C.Y;
            const auto* Requested = Data.Cell(X, Y);
            if (!T && (!Requested || !World.Known(Data, *Requested))) return;
            if (T)
            {
                int Distance = 1000000;
                for (const auto& Cell : Data.Cells)
                {
                    const int DX = Cell.X - H.StartX, DY = Cell.Y - H.StartY;
                    if (DX * DX + DY * DY >= Distance || std::abs(DX) > 15 || std::abs(DY) > 15) continue;
                    if (CanPlace(Data, World, T, IndexOf, Cell.X, Cell.Y))
                    {
                        X = Cell.X;
                        Y = Cell.Y;
                        Distance = DX * DX + DY * DY;
                    }
                }
            }
            if (!CanPlace(Data, World, T, IndexOf, X, Y))
            {
                if (!T) Announce("無法放置");
                return;
            }
            // world.js place shifts the building queue directly. Its next
            // job receives a new sequence on the following factory update.
            Q.pop_front();
            if (R.Wall)
                for (const auto* Cell : WallSpan(Data, World, T, IndexOf, X, Y))
                {
                    const int Extra = Spawn(T, IndexOf, Cell->X, Cell->Y, 1);
                    Get(Extra).Span = true;
                }
            Spawn(T, IndexOf, X, Y, std::max(1, R.BuildUp));
            CreditBuild(H); // one placement, including any connecting wall segments
            if (!T) Announce("放置完成");
        }
        return;
    }
    if (T == 1 && C.Action == EAction::Deploy)
        for (const auto& A : World.Actors)
            if (A.Team == 1 && Type(A).Id == Side(T).Mcv)
            {
                Id = A.Serial;
                break;
            }
    if (!Live.contains(Id)) return;
    auto& A = Get(Id);
    if (A.Team != T || A.HP <= 0 || A.Build > 0 || A.Selling || A.Riding) return;
    // Explicit commands replace the plant's rally order, but cannot skip
    // the occupied bay or the first step onto clear ground.
    const auto OverrideRally = [&] {
        A.PlantRally = 0;
        if (A.Egress.Plant)
        {
            A.Egress.Redirect = true;
            A.Moving = false;
        }
    };
    const auto& R = Type(A);
    const auto RefuseDeployment = [&] {
        if (T) return;
        const int Building = Index(R.DeploysInto);
        if (Building >= 0 && Data.Rules[Building].Building)
        {
            // deploySelected reports the first failed footprint tile in
            // inspectPlot order, ignoring only the deploying unit itself.
            const int X = int(std::round(A.X)), Y = int(std::round(A.Y));
            for (const auto& Tile : InspectPlot(Data, World, T, Building, X, Y, Id))
                if (!Tile.Reason.empty())
                {
                    Announce(std::string(Tile.Reason));
                    return;
                }
        }
        Announce("無法在此部署");
    };
    if (C.Action == EAction::Deploy && A.Egress.Plant)
    {
        if (R.DeployTank || R.Id.ends_with("MCV")) RefuseDeployment();
        return;
    }
    if (C.Action == EAction::Deploy && R.DeployTank)
    {
        if (!DeployArmor(Id)) RefuseDeployment();
        return;
    }
    if (C.Action == EAction::Sell && !R.Building)
    {
        const auto& Job = Orders(Id);
        const auto* Site = Live.contains(Job.Target) ? &Get(Job.Target) : nullptr;
        if (!CanRedeem(Data, A, Job, Site)) return;
        const int Refund = A.Span ? 0 : T ? R.ComputerSellValue : R.SellValue;
        H.Cash += Refund;
        if (!T)
            World.Effects.push_back({Site->X, Site->Y, 0, "income", "ubonus", 0, 0, 65, Id, Site->Serial, Refund});
        // RemoveDead also retires the passengers. Do not run the building
        // sale animation, award a kill or leave a new customer waiting.
        A.Consumed = true;
        A.HP = 0;
        Orders(Id) = {};
        Routes.erase(Id);
        Waypoints.erase(Id);
        return;
    }
    if ((C.Action == EAction::Sell && !R.Sellable) || (C.Action == EAction::Repair && !R.Repairable))
        return;
    if (C.Action == EAction::Rally || C.Action == EAction::Primary)
    {
        if (!R.Building || R.Factory.empty() || R.Id == Side(T).Yard) return;
        if (C.Action == EAction::Rally)
        {
            const auto* Cell = Data.Cell(C.X, C.Y);
            if (Cell && Cell->Inside) A.Rally = Key(C.X, C.Y);
        }
        else
            for (const auto& [Serial, Entity] : Live)
            {
                auto& B = Get(Serial);
                if (B.Team == T && Type(B).Factory == R.Factory && Type(B).Boat == R.Boat)
                    B.Primary = Serial == Id;
            }
        return;
    }
    if (C.Action == EAction::Patrol || C.Action == EAction::QueuePatrol)
    {
        if (R.Building || R.AirportBound || R.Payload || !Data.Cell(C.X, C.Y)) return;
        const auto* Ward = Live.contains(C.Target) ? &Get(C.Target) : nullptr;
        if (C.Target && (!Ward || Ward == &A || Ward->HP <= 0 || Ward->Selling || Ward->Team != T || Ward->Riding))
            return;
        if (!C.Target && (R.Miner || R.Range <= 0)) return;
        auto& O = Orders(Id);
        if (C.Action == EAction::QueuePatrol && !O.Escort && !O.Guard && (O.Moving || O.Target || O.Force))
        {
            auto Next = C;
            Next.Action = EAction::Patrol;
            Waypoints[Id].push_back(Next);
            return;
        }
        OverrideRally();
        Waypoints.erase(Id);
        Routes.erase(Id);
        A.Stance = false;
        A.Clearance = -1;
        O = Ward ? FOrders{.Target = C.Target, .X = C.X, .Y = C.Y, .Moving = true, .Escort = true}
                 : FOrders{.X = C.X, .Y = C.Y, .Guard = true};
        return;
    }
    if (C.Action == EAction::QueueMove || C.Action == EAction::QueueAttack ||
        C.Action == EAction::QueueAttackMove || C.Action == EAction::QueueForceAttack)
    {
        if (C.Target == Id) return;
        auto Next = C;
        Next.Action = C.Action == EAction::QueueMove ? EAction::Move :
                      C.Action == EAction::QueueAttack ? EAction::Attack :
                      C.Action == EAction::QueueForceAttack ? EAction::ForceAttack : EAction::AttackMove;
        const auto& Current = Orders(Id);
        if ((Current.Moving || Current.Target || Current.Guard || Current.Force || Waypoints.contains(Id)) &&
            (!R.Building || C.Action == EAction::QueueForceAttack))
            Waypoints[Id].push_back(Next);
        else Execute(Next);
        return;
    }
    if (C.Action == EAction::ForceAttack || C.Action == EAction::Attack)
    {
        const auto* Aim = Live.contains(C.Target) ? &Get(C.Target) : nullptr;
        if (C.Target && (!Aim || Aim->HP <= 0 || Aim->Riding || Aim == &A || (!T && !World.Visible(Data, *Aim))))
            return;
        if (C.Action == EAction::ForceAttack || R.Building)
        {
            const auto* Point = Data.Cell(C.X, C.Y);
            const bool Force = C.Action == EAction::ForceAttack;
            if (!Point || (!Force && (!Aim || Aim->Team == T)) || !WeaponFor(A, Aim, Point)) return;
            // A point stays at the ordered cell even if its occupant moves. An
            // object order follows the live serial. Invalid orders keep the route.
            Orders(Id) = {.Target = C.Target, .X = C.X, .Y = C.Y, .Force = Force};
            OverrideRally();
            A.Clearance = -1;
            Waypoints.erase(Id);
            Routes.erase(Id);
            return;
        }
        if (!Aim) return;
    }
    // A rejected attempt must leave the MCV's queued orders intact.
    const bool DeployBase = C.Action == EAction::Deploy && R.Id.ends_with("MCV");
    const int Yard = DeployBase ? Index(R.DeploysInto) : -1;
    if (DeployBase && (Yard < 0 || !CanPlace(Data, World, T, Yard, int(std::round(A.X)), int(std::round(A.Y)), Id)))
    {
        RefuseDeployment();
        return;
    }
    Waypoints.erase(Id);
    A.Clearance = -1;
    if (C.Action == EAction::Stop)
    {
        OverrideRally();
        Orders(Id) = {};
        Routes.erase(Id);
        return;
    }
    if (C.Action == EAction::Deploy && R.Id == Side(T).Yard && Options.Redeploy)
    {
        const int Mcv = Index(R.UndeploysInto.empty() ? Side(T).Mcv : R.UndeploysInto);
        if (Mcv < 0) return;
        A.HP = (A.HP * Data.Rules[Mcv].Strength + R.Strength - 1) / R.Strength;
        A.Type = Mcv;
        A.Repair = false;
        A.LastSightCell = -1;
        Orders(Id) = {};
        Routes.erase(Id);
        Refresh();
    }
    else if (DeployBase)
    {
        const int X = int(std::round(A.X)), Y = int(std::round(A.Y));
        A.HP = (A.HP * Data.Rules[Yard].Strength + R.Strength - 1) / R.Strength;
        A.Type = Yard;
        // The Web replaces the MCV without killing it via damage. Its old
        // rider stays hidden and neither follows nor bites the new yard.
        A.Parasite = A.BiteAt = 0;
        A.Build = std::max(1, Data.Rules[Yard].BuildUp);
        A.X = float(X);
        A.Y = float(Y);
        A.LastSightCell = -1;
        Orders(Id) = {};
        Routes.erase(Id);
        Refresh();
        if (!T)
        {
            World.Effects.push_back({A.X, A.Y, 0, "", "uplace", 0, 0, 8, Id});
            Announce("建造中");
        }
    }
    else if (C.Action == EAction::Deploy && !A.Passengers.empty())
    {
        Unload(Id);
        Refresh();
    }
    else if (C.Action == EAction::Deploy && R.Foot && R.Deployable)
        DeployInfantry(Id);
    else if (C.Action == EAction::Sell && R.Sellable)
    {
        A.Repair = false;
        // The computer sells inside this tick. Its first sale step is next tick.
        A.Selling = std::max(1, R.SaleDuration) + int(H.Computer);
        Orders(Id) = {};
        Routes.erase(Id);
    }
    else if (C.Action == EAction::Repair && R.Repairable)
        A.Repair = !A.Repair;
    else if (!R.Building)
    {
        auto& O = Orders(Id);
        if (C.Action == EAction::Guard && R.Range > 0 && !R.Miner)
            O = {0, int(std::round(A.X)), int(std::round(A.Y)), 0, false, false, true};
        else if (C.Action == EAction::Attack && R.Agent && Get(C.Target).Team != T && Type(Get(C.Target)).Foot)
        {
            const auto& B = Get(C.Target);
            A.DisguiseType = B.Type;
            A.DisguiseTeam = B.Team;
            A.Stance = false;
            O = {};
            World.Effects.push_back({A.X, A.Y, 0, "hit", "SpyAttack", 0, 0, 8});
            if (!T) Announce("偽裝成功");
        }
        else if (C.Action == EAction::Attack && R.Agent && Get(C.Target).Team >= 0 &&
                 Get(C.Target).Team != T && Type(Get(C.Target)).Building && Type(Get(C.Target)).Spyable)
        {
            const auto& B = Get(C.Target);
            O = {.Target = C.Target, .X = int(B.X), .Y = int(B.Y), .Moving = true, .Infiltrate = true};
        }
        else if (C.Action == EAction::Attack && CanReleaseByWave(Data, A, Get(C.Target)))
            O = {C.Target, C.X, C.Y, 0, true, true};
        else if (C.Action == EAction::Attack && Live.contains(C.Target) && CanInteract(Data, A, Get(C.Target)))
        {
            const auto& B = Get(C.Target);
            if (!T && !World.Visible(Data, B)) return;
            // A wounded engineer visits an owned hospital before considering repair.
            const bool CaptureTarget = R.Engineer && Type(B).Building && !HospitalPatient(Data, A, B);
            O = {C.Target, int(B.X), int(B.Y), 0, true, false, false, CaptureTarget, !CaptureTarget};
        }
        else if (C.Action == EAction::Attack && Get(C.Target).Team == T)
            O = {.Target = C.Target, .X = C.X, .Y = C.Y, .Moving = true, .Escort = true};
        else if (C.Action == EAction::Attack)
            O = {C.Target, C.X, C.Y, 0, true, true};
        else if ((C.Action == EAction::Move || C.Action == EAction::AttackMove) && Data.Cell(C.X, C.Y))
            O = {0, C.X, C.Y, 0, true, C.Action == EAction::AttackMove};
        else
            return;
        OverrideRally();
        if (O.Moving) A.Stance = false;
        Routes.erase(Id);
    }
}

void FBattleFeature::RemoveDead()
{
    // Passengers retain their own ECS entity while aboard. Resolve losses
    // first so a passenger created before its carrier also retires this tick.
    for (const auto& [Id, E] : Live)
        if (const auto& A = Get(Id); A.HP <= 0)
            for (int Passenger : A.Passengers)
                if (Live.contains(Passenger))
                {
                    Get(Passenger).HP = 0;
                    Get(Passenger).Consumed = true;
                }
    for (const auto& [Id, Entity] : Live)
    {
        auto& A = Get(Id);
        if (A.Parasite && (A.HP <= 0 || Get(A.Parasite).HP <= 0))
            DetachParasite(Id, Get(A.Parasite).HP <= 0);
    }
    for (auto It = Live.begin(); It != Live.end();)
    {
        const auto A = Get(It->first);
        if (A.HP > 0)
        {
            ++It;
            continue;
        }
        const auto& R = Type(A);
        if (R.Civic) World.Ruins.push_back({R.Id, int(A.X), int(A.Y), A.CivicImage, 0});
        if (A.Selling >= 0 && !A.Consumed)
            World.Effects.push_back({A.X, A.Y, 0, R.Building ? "twlt100" : R.Foot ? "death." + R.Id : "blast",
                                     "gexp05a", 0, 0, R.Building ? 40 : R.Foot ? 36 : 19, A.Team});
        Routes.erase(It->first);
        DeparturePaths.erase(It->first);
        Waypoints.erase(It->first);
        if (!Registry->DestroyEntity(It->second)) throw std::runtime_error("cannot retire actor");
        It = Live.erase(It);
    }
}

bool FBattleFeature::HoldsGround(int Team)
{
    const auto& H = World.Houses[Team];
    const auto Base = std::find_if(Data.BaseUnits.begin(), Data.BaseUnits.end(), [&](const auto& Name) {
        const auto* R = Data.Find(Name);
        return R && (R->OwnerMask & (1 << H.Country));
    });
    const auto Sustains = [&](const FRule& R) {
        if (R.Insignificant) return false;
        // The imported construction yards deploy back into their MCVs.
        // Other packable buildings (e.g. DMTK) count as vehicles.
        return !Options.Fast || (Base != Data.BaseUnits.end() && R.Id == *Base) ||
               (R.Building && (R.UndeploysInto.empty() || R.Id.ends_with("CNST")));
    };
    // The public view omits passengers. They still count in a standard battle.
    for (const auto& [Id, Entity] : Live)
    {
        const auto& A = Get(Id);
        if (A.Team == Team && A.HP > 0 && Sustains(Type(A))) return true;
    }
    // Only the first item has been allocated, even if its factory has just
    // disappeared. Produce cancels that item later in this same frame.
    return std::any_of(H.Queues.begin(), H.Queues.end(), [&](const auto& Queue) {
        return !Queue.empty() && Sustains(Data.Rules[Queue.front().Type]);
    });
}

void FBattleFeature::RemoveDefeated(int Team)
{
    auto& H = World.Houses[Team];
    H.DefeatFrame = World.Frame;
    H.Queues = {};
    H.Charge.clear();
    H.Suspended.clear();
    for (const auto& [Id, Entity] : Live)
    {
        auto& A = Get(Id);
        if (A.Team != Team || A.HP <= 0) continue;
        const auto& R = Type(A);
        FPassengers Foreign;
        for (int P : A.Passengers)
            if (Live.contains(P) && Get(P).HP > 0 && Get(P).Riding == Id && Get(P).Team != Team)
                Foreign.Ids.at(Foreign.Count++) = P;
        A.Passengers = Foreign;
        if (!Foreign.empty())
        {
            Unload(Id);
            for (int P : A.Passengers)
            {
                auto& Passenger = Get(P);
                if (Passenger.Team >= 0) CreditLoss(World.Houses[Passenger.Team], Type(Passenger));
                Passenger.HP = 0;
            }
            A.Passengers = {};
        }
        if (R.Civic || R.NeedsEngineer)
        {
            A.Team = -1;
            A.Taken = A.IFVMode = A.NextSoldier = A.Selling = 0;
            A.Primary = false;
            A.Repair = false;
            A.Rally = A.LastSightCell = -1;
            Orders(Id) = {};
            Routes.erase(Id);
            Waypoints.erase(Id);
            continue;
        }
        if (A.Riding && Live.contains(A.Riding))
        {
            auto& Host = Get(A.Riding);
            if (Host.Parasite == Id) Host.Parasite = Host.BiteAt = 0;
            FPassengers Left;
            for (int P : Host.Passengers)
                if (P != Id) Left.Ids.at(Left.Count++) = P;
            if (Left.size() < Host.Passengers.size())
            {
                Host.Passengers = Left;
                Host.Taken = std::max(0, Host.Taken - R.Size);
                Host.IFVMode = Left.empty() ? 0 : Type(Get(Left[0])).IFVMode;
            }
        }
        if (A.Parasite && Get(A.Parasite).Team != Team) DetachParasite(Id);
        // RemoveDead emits the ordinary destruction effects without granting
        // a killer credit. Do not expose hidden troops or unseen explosions.
        A.Consumed = A.Riding || !World.Visible(Data, A);
        CreditLoss(H, R);
        A.HP = 0;
    }
    RemoveDead();
    Refresh();
    Recount(Team);
    Announce(Team ? "電腦 1 已被擊敗！" : "玩家 已被擊敗！");
}

void FBattleFeature::CheckOutcome()
{
    // A human defeat replaces an earlier pending victory. If the opponent
    // falls later, the original loss deadline is retained.
    const int Player = World.Houses[0].DefeatFrame;
    const int Computer = World.Houses[1].DefeatFrame;
    const int Verdict = Player ? Player : Computer;
    if (Verdict && World.Frame >= Verdict + Data.SavourDelay)
    {
        TallyScores(World, Random);
        World.Winner = Player ? 1 : 0;
        return;
    }
    for (int Team = 0; Team < int(World.Houses.size()); ++Team)
        if (!World.Houses[Team].DefeatFrame && ((!Team && PendingSurrender) || !HoldsGround(Team)))
            RemoveDefeated(Team);
    PendingSurrender = false;
}

void FBattleFeature::OnFixedTick(const FGameplayTickContext& Ctx)
{
    if (!Ctx.SynchronizeAll())
    {
        Ctx.Fail();
        return;
    }
    if (World.Winner >= 0) return;
    ++World.Frame;
    std::erase_if(World.Effects, [](FEffect& E) { return ++E.Age >= (E.Duration ? E.Duration : 30); });
    for (const auto& C : Commands)
        if (!C.Team && !C.Planned) Execute(C);
    RemoveDead();
    Refresh();
    CheckOutcome();
    if (World.Winner >= 0)
    {
        Commands.clear();
        return;
    }
    DeliverRoutes();
    for (int T = 0; T < 2; ++T)
        Produce(T);
    // Commander runs in the earlier Lua feature. Apply its decisions after
    // this frame's factory work, so new AI orders never receive a free step.
    for (const auto& C : Commands)
    {
        if (!C.Team) continue;
        const auto& H = World.Houses[C.Team];
        // The emergency branch has already submitted its replacement job.
        // Discard normal spending from the same Lua poll, not combat orders.
        if ((H.Recovering || H.Liquidating) && (C.Action == EAction::Order || C.Action == EAction::Place))
            continue;
        Execute(C);
    }
    Commands.clear();
    // Web factoryStep precedes tickUnit. A newly commissioned building
    // affects the next production step and never receives an early charge.
    for (int T = 0; T < 2; ++T)
        TickBuildings(T);
    RemoveDead();
    Refresh();
    StepActors();
    RemoveDead();
    Refresh();
    for (int T = 0; T < 2; ++T) Recount(T);
    if (World.Frame % 8 == 0) Explore();
    TickResources();
}
} // namespace Maho::Skirmish
