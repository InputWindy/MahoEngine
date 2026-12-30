#pragma once
#include "Model/Match.h"
#include "Gameplay/ScenarioRandom.h"
#include <cstdint>
#include <GameplayFramework/IGameplayFeature.h>
#include <Script/IScript.h>

namespace Maho::Skirmish
{
void VisitBuildingRepair(const FCatalog& Data, FScenarioRandom& Random, FHouse& H, int Team, int Level, int Frame,
                         FActor& A);

struct FPath
{
    int Goal{-1}, Retry{};
    std::deque<int> Waypoints;
    int Focus{};
};
class FBattleFeature final : public IGameplayFeature
{
  public:
    FBattleFeature(const FCatalog& In, FOptions Opt, std::vector<FCommand>& Buffer)
        : Data(In), Options(Opt), Commands(Buffer)
    {
    }
    std::string_view GetName() const noexcept override { return "Battle"; }
    std::int32_t GetOrder() const noexcept override { return 100; }
    bool RequiresFixedStep() const noexcept override { return true; }
    bool OnAttach(const FGameplayContext& Ctx) override;
    void OnFixedTick(const FGameplayTickContext& Ctx) override;
    void OnDetach(const FGameplayContext&) noexcept override
    {
        Live.clear();
        Routes.clear();
        DeparturePaths.clear();
        Waypoints.clear();
        Impacts.clear();
        Resolving.clear();
        Blocked.clear();
        PlantTiles.clear();
        Registry = nullptr;
    }
    void Snapshot(FView& Out) const;
    FScriptValue Intel() const;
    int Resolve(int Team, std::string_view Name) const;

  private:
    friend struct FSupportScenario;
    friend struct FParasiteScenario;
    friend struct FScoreScenario;
    friend struct FDepartureScenario;
    const FCatalog& Data;
    FOptions Options;
    std::vector<FCommand>& Commands;
    IECSRegistry* Registry{};
    // Actor truth lives in ECS. Ordered handles give repeatable iteration, including ties.
    std::map<int, FEntity> Live;
    std::map<int, FPath> Routes;
    // Reverse paths, next step at the back. ECS components own the current subcell target.
    std::map<int, std::vector<int>> DeparturePaths;
    std::map<int, std::deque<FCommand>> Waypoints;
    struct FImpact
    {
        int Due{}, Team{}, Source{}, Target{};
        float X{}, Y{};
        const FWeapon* Weapon{}; // Immutable catalog data, valid for this world's lifetime.
        int Damage{}, DropType{-1};
        bool GroundPoint{};
        int Depth{};
        FSonicWave Wave;
    };
    std::vector<FImpact> Impacts, Resolving;
    std::vector<unsigned char> Blocked;
    std::vector<int> PlantTiles;
    int NextSerial{};
    bool PendingSurrender{};
    FView World; // actor records here are rebuilt for spatial/production queries at synchronization points
    struct FOreQueue
    {
        std::vector<std::pair<int, int>> Heap;
        void Push(int Key, int When);
        int Pop();
    };
    FOreQueue Growing, Spreading;
    std::vector<int> DepositTimers;
    int GrowAt{1}, SpreadAt{1};
    FScenarioRandom Random;
    int Magnitude(int Count) { return Random.Magnitude(Count); }
    int Draw(int Count) { return Random.Draw(Count); }
    void OpenScenario();
    void InitResources();
    void TickResources();
    void TickCrates();
    void SeedCrate();
    void AwardCrate(int Id, const FCell& C, const FReward& Prize);
    void Capture(int Id);
    void Interact(int Id);
    void Infiltrate(int Id);
    void Unload(int Id);
    const FCell* FreeExit(const FActor& Unit, const FActor& Origin, int Radius);
    void AttachParasite(int Id, int HostId, const FWeapon& Weapon);
    void DetachParasite(int HostId, bool Destroy = false);
    bool VisitParasite(int HostId);
    void AdvanceWave(const FImpact& Shot);
    void DeployInfantry(int Id);
    bool DeployArmor(int Id);
    void GuardArmor(int Team);
    void ManageEconomy(int Team);
    void BuildBase(int Team);
    void EvacuateCrew(const FActor& Source, int Value);
    int Rank(const FActor& A) const;
    bool Trait(const FActor& A, std::string_view Name) const;
    FActor& Get(int Serial);
    FOrders& Orders(int Serial);
    const FRule& Type(const FActor& A) const { return Data.Rules[A.Type]; }
    const FFaction& Side(int Team) const { return Data.Factions[FactionIndex(World.Houses[Team].Country)]; }
    int Index(std::string_view Name) const;
    int Spawn(int Team, int Id, int X, int Y, int Build = 0);
    void Refresh();
    void Explore();
    void Recount(int Team);
    void Execute(const FCommand& Command);
    void DeliverRoutes();
    void NextOrder(int Id);
    void Announce(std::string Text);
    void Produce(int Team);
    void TickBuildings(int Team);
    int Factory(int Team, const FRule& R) const;
    bool Launch(int Team, int Id, int Source, bool Produced = false);
    int PlantAt(int X, int Y);
    bool PlantOpen(const FRule& T, int X, int Y);
    bool PlantLink(const FRule& T, int AX, int AY, int BX, int BY);
    void PollBay(int Id);
    void NextDepartureStep(int Id);
    bool LeavePlant(int Id);
    void FinishPlantRally(int Id);
    void StepActors();
    void SettleTraffic();
    bool ClearTraffic(int Id);
    void CheckOutcome();
    bool HoldsGround(int Team);
    void RemoveDefeated(int Team);
    const FWeapon* WeaponFor(const FActor& A, const FActor* Victim, const FCell* Point = nullptr);
    int GroundVictim(int X, int Y);
    void ResolveImpacts();
    void ApplyDamage(int Id, int Team, int Source, const FWeapon& Weapon, double Amount, int Distance256 = 0);
    void CombatLoss(int Id, int Team, int Source);
    void Irradiate(float X, float Y, float Radius, int Team, int Level);
    void TickRadiation();
    void Collect(int Id);
    void Combat(int Id);
    int TeslaCharge(int TowerId);
    void Beam(const FActor& Source, float EndX, float EndY, int Duration, std::string_view Kind);
    void PollPrism(FActor& Tower, int Target, float X, float Y);
    int VisitPrism(FActor& Tower, const FActor* Target, const FCell* Point);
    void SplitBeam(const FImpact& Shot, float X, float Y);
    bool Walk(int Id, int X, int Y, float Stop);
    void Strike(const FCommand& Command);
    void RemoveDead();
};
} // namespace Maho::Skirmish
