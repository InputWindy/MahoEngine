#include "Gameplay/Battle.h"
#include "Gameplay/Scoring.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace Maho::Skirmish
{
namespace
{
constexpr int DX[] = {0, 1, 1, 1, 0, -1, -1, -1};
constexpr int DY[] = {-1, -1, 0, 1, 1, 1, 0, -1};

int At(const FActor& A)
{
    return Key(int(std::round(A.X)), int(std::round(A.Y)));
}

bool Covers(const FActor& A, const FRule& R, const FCell& C)
{
    const int X = C.X - (int(std::round(A.X)) - (R.Width - 1) / 2);
    const int Y = C.Y - (int(std::round(A.Y)) - (R.Height - 1) / 2);
    return X >= 0 && Y >= 0 && X < R.Width && Y < R.Height;
}
} // namespace

int FBattleFeature::Rank(const FActor& A) const
{
    const int Step = Type(A).Cost * Data.VeteranRatio;
    return Step ? std::min(Data.VeteranCap, int(A.Experience / Step)) : 0;
}

bool FBattleFeature::Trait(const FActor& A, std::string_view Name) const
{
    const int Level = Rank(A);
    const auto Has = [&](const auto& List) { return std::find(List.begin(), List.end(), Name) != List.end(); };
    return Level && (Has(Type(A).VeteranAbilities) || (Level > 1 && Has(Type(A).EliteAbilities)));
}

void FBattleFeature::Capture(int Id)
{
    auto& A = Get(Id);
    auto& O = Orders(Id);
    if (Live.contains(O.Target))
    {
        auto& B = Get(O.Target);
        const auto& R = Type(B);
        const bool Friendly = B.Team == A.Team || R.CanBeOccupied;
        if (CanInteract(Data, A, B) && R.Building)
        {
            if (!Walk(Id, int(B.X), int(B.Y), R.Radius + .9f)) return;
            if (Friendly)
                B.HP = R.Strength;
            else
            {
                CreditCapture(World, A.Team, B.Team, R);
                if (B.Team < 0) World.Houses[A.Team].Cash += R.CashStartup;
                B.Team = A.Team;
                B.Repair = false;
                B.LastSightCell = -1;
                Orders(B.Serial) = {};
                Routes.erase(B.Serial);
            }
            A.HP = 0;
            A.Consumed = true;
            if (!A.Team) Announce(R.Name + (Friendly ? " 已修復" : " 已佔領"));
        }
    }
    O = {};
    Routes.erase(Id);
}

// scenario.js uses a 250-word stream. This stream belongs to the match,
// never to the renderer, so skipping frames cannot change resource updates.
std::uint32_t FScenarioRandom::Word()
{
    const auto I = ResourceCursor;
    ResourceCursor = (I + 1) % ResourceStream.size();
    return ResourceStream[I] ^= ResourceStream[(I + 103) % ResourceStream.size()];
}

int FScenarioRandom::Magnitude(int Count)
{
    const auto N = Word();
    return int((std::int32_t(N) < 0 ? 0u - N : N) % unsigned(Count));
}

int FScenarioRandom::Draw(int Count)
{
    if (Count <= 1) return 0;
    const auto Mask = (1u << std::bit_width(unsigned(Count - 1))) - 1u;
    unsigned N;
    do N = Word() & Mask; while (N >= unsigned(Count));
    return int(N);
}

// ore.js gives the left child precedence when equal and does not swap an
// equal parent. std::priority_queue does not specify either tie break.
void FBattleFeature::FOreQueue::Push(int CellKey, int When)
{
    if (std::any_of(Heap.begin(), Heap.end(), [&](const auto& Item) { return Item.first == CellKey; })) return;
    auto I = Heap.size();
    Heap.emplace_back(CellKey, When);
    while (I && Heap[(I - 1) / 2].second > When)
    {
        Heap[I] = Heap[(I - 1) / 2];
        I = (I - 1) / 2;
    }
    Heap[I] = {CellKey, When};
}

int FBattleFeature::FOreQueue::Pop()
{
    const int First = Heap.front().first;
    const auto Last = Heap.back();
    Heap.pop_back();
    if (!Heap.empty())
    {
        std::size_t I = 0;
        while (2 * I + 1 < Heap.size())
        {
            auto J = 2 * I + 1;
            if (J + 1 < Heap.size() && Heap[J + 1].second < Heap[J].second) ++J;
            if (Last.second <= Heap[J].second) break;
            Heap[I] = Heap[J];
            I = J;
        }
        Heap[I] = Last;
    }
    return First;
}

void FScenarioRandom::Seed(unsigned Value)
{
    constexpr std::uint32_t Left[] = {0xbaa96887u, 0x1e17d32cu, 0x03bcdc3cu, 0x0f33d1b2u};
    constexpr std::uint32_t Right[] = {0x4b0f3b58u, 0xe874f0c3u, 0x6955c5a6u, 0x55a7ca46u};
    for (unsigned I = 0; I < ResourceStream.size(); ++I)
    {
        unsigned A = I, B = Value;
        for (int J = 0; J < 4; ++J)
        {
            const auto T = Left[J] ^ A;
            const auto High = unsigned(std::int32_t(T) >> 16), Low = T & 0xffffu;
            const auto Sum = ~(High * High) + Low * Low;
            const auto Next = (((unsigned(std::int32_t(Sum) >> 16) | (Sum << 16)) ^ Right[J]) + High * Low) ^ B;
            B = A;
            A = Next;
        }
        ResourceStream[I] = A;
    }
    ResourceCursor = 0;
}

void FBattleFeature::InitResources()
{
    DepositTimers.assign(Data.Deposits.size(), 0);
    World.DepositFrames.assign(Data.Deposits.size(), 0);
    std::vector<const FCell*> Ore;
    for (const auto& C : Data.Cells)
        if (C.OreFloor && C.Ore && !C.Gem) Ore.push_back(&C);
    std::sort(Ore.begin(), Ore.end(), [](const FCell* A, const FCell* B) {
        if (A->X + A->Y != B->X + B->Y) return A->X + A->Y < B->X + B->Y;
        return A->X < B->X;
    });
    for (const auto* C : Ore)
    {
        const int K = Key(C->X, C->Y);
        if (C->Ore < 12) Growing.Heap.emplace_back(K, 0);
        if (C->Ore <= 1) continue;
        for (int I = 0; I < 8; ++I)
            if (const auto* N = Data.Cell(C->X + DX[I], C->Y + DY[I]); N && N->OreFloor && !N->Ore)
            {
                Spreading.Heap.emplace_back(K, 0);
                break;
            }
    }
    if (Options.Crates)
        for (int I = std::clamp(int(World.Houses.size()), Data.CrateMinimum, Data.CrateMaximum); I > 0; --I)
            SeedCrate();
}

void FBattleFeature::TickResources()
{
    if (Options.Crates) TickCrates();
    const auto Cell = [&](int K) { return Data.Cell(K % 512, K / 512); };
    const auto Gem = [&](int K) { return Cell(K)->Gem && !World.SpentGems.contains(K); };
    const auto Amount = [&](int K) {
        const auto It = World.Minerals.find(K);
        return It != World.Minerals.end() ? It->second : 0;
    };
    const auto Occupied = [&](int K) {
        return std::any_of(World.Actors.begin(), World.Actors.end(),
                           [&](const auto& A) { return !Type(A).Air && At(A) == K; });
    };
    const auto Free = [&](const FCell* C) {
        if (!C || !C->OreFloor || Blocked[C - Data.Cells.data()]) return false;
        const int K = Key(C->X, C->Y);
        return !Amount(K) && !World.Crates.contains(K) && !Occupied(K);
    };
    const auto Spread = [&](int X, int Y) {
        const int Start = Draw(8);
        for (int I = 0; I < 8; ++I)
        {
            const int D = (Start + I) & 7;
            const auto* C = Data.Cell(X + DX[D], Y + DY[D]);
            if (!Free(C)) continue;
            Draw(12); // overlay variant
            const int K = Key(C->X, C->Y);
            for (int J = 0; J < 8; ++J)
            {
                const int Neighbor = Key(C->X + DX[J], C->Y + DY[J]);
                if (Amount(Neighbor) && !Gem(Neighbor)) continue;
                Growing.Push(K, World.Frame + Magnitude(50));
                break;
            }
            World.Minerals[K] = 4;
            if (C->Gem) World.SpentGems.insert(K);
            break;
        }
    };
    for (std::size_t I = 0; I < Data.Deposits.size(); ++I)
    {
        const auto& Site = Data.Deposits[I];
        const auto& Rule = Data.DepositRules.at(Site.Id);
        auto& Timer = DepositTimers[I];
        auto& Frame = World.DepositFrames[I];
        if (!Timer)
        {
            if (Magnitude(1000000) * 1e-6 < Rule.Chance) Timer = World.Frame;
        }
        else if (World.Frame >= Timer + Rule.Interval)
        {
            Timer = World.Frame;
            if (++Frame >= Rule.Steps)
            {
                Timer = Frame = 0;
                Spread(Site.X, Site.Y);
            }
        }
    }
    if (World.Frame >= GrowAt && !Growing.Heap.empty())
    {
        GrowAt = World.Frame + Data.GrowInterval;
        int N = 1 + Magnitude(std::clamp(int(Growing.Heap.size() * Data.GrowFraction), 5, 50));
        while (N-- > 0 && !Growing.Heap.empty())
        {
            const int K = Growing.Pop();
            const auto* C = Cell(K);
            if (!Amount(K) || Gem(K) || Amount(K) >= 12 || Blocked[C - Data.Cells.data()]) continue;
            if (++World.Minerals[K] < 12) Growing.Push(K, World.Frame + Magnitude(50));
            for (int J = 0; J < 8; ++J)
            {
                const auto* Neighbor = Data.Cell(C->X + DX[J], C->Y + DY[J]);
                if (Neighbor && Neighbor->OreFloor && !Amount(Key(Neighbor->X, Neighbor->Y)))
                {
                    if (std::none_of(Spreading.Heap.begin(), Spreading.Heap.end(),
                                     [K](const auto& Item) { return Item.first == K; }))
                        Spreading.Push(K, World.Frame + Magnitude(50));
                    break;
                }
            }
        }
    }
    if (World.Frame >= SpreadAt && !Spreading.Heap.empty())
    {
        SpreadAt = World.Frame + Data.SpreadInterval;
        int N = 1 + Magnitude(std::clamp(int(Spreading.Heap.size() * Data.SpreadFraction), 5, 25));
        while (N > 0 && !Spreading.Heap.empty())
        {
            const int K = Spreading.Pop();
            if (Amount(K) < 2 || Gem(K)) continue;
            const auto* C = Cell(K);
            int Open = 0;
            for (int J = 0; J < 8; ++J)
                if (Free(Data.Cell(C->X + DX[J], C->Y + DY[J]))) ++Open;
            if (!Open) continue;
            --N;
            if (!Occupied(K)) Spread(C->X, C->Y);
            if (Open > 1) Spreading.Push(K, 0);
        }
    }
}

void FBattleFeature::TickCrates()
{
    if (World.Crates.empty())
    {
        SeedCrate();
        return;
    }
    // A replacement crate cannot be collected in the same frame.
    const auto Existing = World.Crates;
    for (const auto& [K, Expiry] : Existing)
    {
        int Collector = 0;
        if (World.Frame < Expiry)
        {
            for (const auto& A : World.Actors)
                if (A.Team >= 0 && !Type(A).Air && !Type(A).Building && At(A) == K)
                {
                    Collector = A.Serial;
                    break;
                }
            if (!Collector) continue;
        }
        int Weight = 0;
        for (const auto& R : Data.Rewards) Weight += R.Weight;
        int Roll = Collector ? Draw(Weight) : 0;
        World.Crates.erase(K);
        SeedCrate();
        if (!Collector) continue;
        for (const auto& R : Data.Rewards)
            if ((Roll -= R.Weight) < 0)
            {
                AwardCrate(Collector, *Data.Cell(K % 512, K / 512), R);
                break;
            }
    }
}

void FBattleFeature::SeedCrate()
{
    if (int(World.Crates.size()) >= Data.CrateMaximum) return;
    for (int I = 0; I < 1000; ++I)
    {
        const auto& C = Data.Cells[Draw(int(Data.Cells.size()))];
        const int K = Key(C.X, C.Y);
        if (!C.Inside || C.Bridge || World.Minerals.contains(K) || World.Crates.contains(K) ||
            !(C.Build || C.Water || (C.Ore && C.OreFloor)))
            continue;
        if (std::any_of(World.Actors.begin(), World.Actors.end(), [&](const FActor& A) {
                const auto& R = Type(A);
                if (R.Air) return false;
                if (Covers(A, R, C)) return true;
                const auto* Yard = R.Id.ends_with("MCV") ? Data.Find(R.DeploysInto) : nullptr;
                return Yard && Covers(A, *Yard, C);
            }))
            continue;
        const double Portion = Draw(2147483647) / 2147483646.0;
        World.Crates[K] = World.Frame + int(Data.CrateRegen * (450 + 1350 * Portion));
        return;
    }
}

void FBattleFeature::AwardCrate(int Id, const FCell& C, const FReward& Prize)
{
    // A reinforcement may reallocate actor rows, retain a copy of the collector.
    const auto U = Get(Id);
    auto& H = World.Houses[U.Team];
    const auto& SideInfo = Side(U.Team);
    bool Base = false, Harvester = false;
    int Vehicles = 0;
    for (const auto& A : World.Actors)
    {
        if (A.Team != U.Team) continue;
        const auto& R = Type(A);
        if (R.Kind == 'V') ++Vehicles;
        if (R.Id == SideInfo.Mcv || std::any_of(Data.Factions.begin(), Data.Factions.end(),
                                                [&](const auto& F) { return R.Id == F.Yard; }))
            Base = true;
        for (std::size_t I = 0; I < 2 && I < Data.Harvesters.size(); ++I)
            if (R.Id == Data.Harvesters[I]) Harvester = true;
    }
    const bool Rescue = !Base && H.Cash > 1500;
    const auto& Money = Data.Rewards.front();
    const auto& Unit = Data.Rewards[1];
    const FReward* R = Rescue ? &Unit : &Prize;
    if ((C.Water && !R->Water) || (R->Name == "Unit" && Vehicles > 50) ||
        (R->Name == "Armor" && U.ArmorBonus != 1) || (R->Name == "Speed" && U.SpeedBonus != 1) ||
        (R->Name == "Firepower" && (U.PowerBonus != 1 || !Type(U).Damage)) ||
        (R->Name == "Veteran" && (!Type(U).Trainable || Rank(U) >= 2)) || (R->Name == "Reveal" && H.CrateVision))
        R = &Money;
    const auto& Name = R->Name;
    int Pay = -1;
    std::string Label;
    if (Name == "Money")
        Pay = int(R->Value) + Draw(901);
    else if (Name == "Unit")
    {
        int Choice = Rescue ? Index(SideInfo.Mcv) : -1;
        bool Refinery = false;
        for (std::size_t I = 0; I < 2 && I < Data.Refineries.size(); ++I)
            if (H.Tech.contains(Data.Refineries[I])) Refinery = true;
        if (Choice < 0 && Refinery && !Harvester)
            for (const auto& Candidate : Data.Harvesters)
                if (const auto* T = Data.Find(Candidate); T && T->Allows(H.Country))
                {
                    Choice = Index(Candidate);
                    break;
                }
        if (Choice < 0)
        {
            std::vector<int> Eligible;
            for (const auto& Candidate : Data.Rules)
            {
                if (Candidate.Kind != 'V' || !Candidate.CrateGoodie) continue;
                if (U.Team && std::find(Data.BaseUnits.begin(), Data.BaseUnits.end(), Candidate.Id) != Data.BaseUnits.end())
                    continue;
                Eligible.push_back(Index(Candidate.Id));
            }
            if (!Eligible.empty()) Choice = Eligible[Draw(int(Eligible.size()))];
        }
        if (Choice >= 0 && Launch(U.Team, Choice, Id))
            Label = Data.Rules[Choice].Name + " 增援";
        else
            Pay = Draw(901);
    }
    else if (Name == "HealBase")
    {
        for (const auto& A : World.Actors)
            if (A.Team == U.Team && !Type(A).Payload && !Type(A).Wall) Get(A.Serial).HP = Type(A).Strength;
        Label = "全面修復";
    }
    else if (Name == "Reveal")
    {
        H.CrateVision = true;
        Label = "地圖全開";
    }
    else
    {
        Label = Name == "Armor" ? "裝甲提升" : Name == "Speed" ? "速度提升" :
                Name == "Firepower" ? "火力提升" : "作戰經驗提升";
        for (const auto& [Serial, Entity] : Live)
        {
            auto& A = Get(Serial);
            const auto& T = Type(A);
            if (A.Team < 0 || A.Riding || T.Payload || T.Wall) continue;
            const auto* Cell = Data.Cell(At(A) % 512, At(A) / 512);
            const float Height = Cell ? (Cell->H - C.H) * .5f : 0.f;
            if (std::hypot(A.X - C.X, A.Y - C.Y, Height) >= Data.CrateRadius) continue;
            if (Name == "Veteran" && T.Trainable && Rank(A) < 2)
            {
                A.Experience = (Rank(A) + 1) * T.Cost * Data.VeteranRatio;
                A.LastSightCell = -1;
            }
            if (Name == "Speed" && !T.Building && A.SpeedBonus == 1) A.SpeedBonus = R->Value;
            if (Name == "Armor" && A.ArmorBonus == 1) A.ArmorBonus = R->Value;
            if (Name == "Firepower" && A.PowerBonus == 1) A.PowerBonus = R->Value;
        }
    }
    if (Pay >= 0)
    {
        H.Cash += Pay;
        Label = "獲得 $" + std::to_string(Pay);
    }
    if (!U.Team) Announce(Label);
    World.Effects.push_back({float(C.X), float(C.Y), 0, R->Effect == "<none>" ? "" : R->Effect,
                             U.Team ? "" : "ubonus", 0, 0, 28});
    Refresh();
}
} // namespace Maho::Skirmish
