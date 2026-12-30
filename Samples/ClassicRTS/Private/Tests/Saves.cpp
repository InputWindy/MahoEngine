#include "UI/Controller.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
namespace FS = std::filesystem;

// Swap the calling thread's save directory for a newly-created private directory.
// Restore it even if an assertion in the middle of the test throws.
struct FIsolatedSlots
{
    FS::path& Active;
    FS::path Original;
    explicit FIsolatedSlots(FS::path& Directory) : Active(Directory)
    {
        const auto Id = std::chrono::steady_clock::now().time_since_epoch().count();
        Original = FS::current_path() / ("MahoSkirmishTest-" + std::to_string(Id));
        if (!FS::create_directory(Original)) throw std::runtime_error("could not isolate test saves");
        Original.swap(Active);
    }
    ~FIsolatedSlots()
    {
        Original.swap(Active);
        std::error_code Ignored;
        FS::remove_all(Original, Ignored);
    }
};

void Expect(bool Success, const char* Message)
{
    if (!Success) throw std::runtime_error(std::string("save verification: ") + Message);
}

std::string Contents(const FS::path& Path)
{
    std::ifstream File(Path, std::ios::binary);
    Expect(bool(File), "missing output");
    return {std::istreambuf_iterator<char>(File), std::istreambuf_iterator<char>()};
}
} // namespace

void VerifySaves(const FCatalog& Data, const std::string& Script)
{
    Expect(FController::SaveDirectory().is_absolute(), "HAL user data directory");
    FIsolatedSlots Isolate(FController::SaveDirectory());
    const auto Legacy = FController::SaveDirectory() / "slot-1.sav";
    const std::string LegacyData = "MahoSkirmish-1\nlegacy replay placeholder\n";
    std::ofstream(Legacy, std::ios::binary) << LegacyData;
    const auto Previous = FController::SaveDirectory() / "MahoSkirmish-2-slot-1.sav";
    const std::string PreviousData = "MahoSkirmish-2\nprevious replay placeholder\n";
    std::ofstream(Previous, std::ios::binary) << PreviousData;
    const auto LastVersion = FController::SaveDirectory() / "MahoSkirmish-3-slot-1.sav";
    const std::string LastData = "MahoSkirmish-3\nprevious combat format\n";
    std::ofstream(LastVersion, std::ios::binary) << LastData;
    const auto PriorSlot = FController::SaveDirectory() / "MahoSkirmish-4-slot-1.sav";
    const std::string PriorData = "MahoSkirmish-4\npre-espionage format\n";
    std::ofstream(PriorSlot, std::ios::binary) << PriorData;
    const auto IntelligenceSlot = FController::SaveDirectory() / "MahoSkirmish-5-slot-1.sav";
    const std::string IntelligenceData = "MahoSkirmish-5\npre-deployment format\n";
    std::ofstream(IntelligenceSlot, std::ios::binary) << IntelligenceData;
    const auto DeploymentSlot = FController::SaveDirectory() / "MahoSkirmish-6-slot-1.sav";
    const std::string DeploymentData = "MahoSkirmish-6\nprior map and economy rules\n";
    std::ofstream(DeploymentSlot, std::ios::binary) << DeploymentData;
    const auto UrbanSlot = FController::SaveDirectory() / "MahoSkirmish-7-slot-1.sav";
    const std::string UrbanData = "MahoSkirmish-7\nprior computer policy\n";
    std::ofstream(UrbanSlot, std::ios::binary) << UrbanData;
    const auto EconomySlot = FController::SaveDirectory() / "MahoSkirmish-8-slot-1.sav";
    const std::string EconomyData = "MahoSkirmish-8\nprior support weapons\n";
    std::ofstream(EconomySlot, std::ios::binary) << EconomyData;
    const auto SupportSlot = FController::SaveDirectory() / "MahoSkirmish-9-slot-1.sav";
    const std::string SupportData = "MahoSkirmish-9\nprior attachment and wave state\n";
    std::ofstream(SupportSlot, std::ios::binary) << SupportData;
    const auto ParasiteSlot = FController::SaveDirectory() / "MahoSkirmish-10-slot-1.sav";
    const std::string ParasiteData = "MahoSkirmish-10\nprior match scores\n";
    std::ofstream(ParasiteSlot, std::ios::binary) << ParasiteData;
    const auto ScoreSlot = FController::SaveDirectory() / "MahoSkirmish-11-slot-1.sav";
    const std::string ScoreData = "MahoSkirmish-11\nprior factory departures\n";
    std::ofstream(ScoreSlot, std::ios::binary) << ScoreData;
    FCatalog Land = Data;
    if (Land.LoadedMapIndex != 0) Land.LoadMap(0);
    FController Game(Land, Script);
    Expect(!Game.HasSave(1) && !Game.Save(1) && !Game.Load(9), "empty slot and invalid slot");
    auto& Settings = Game.S.Options;
    Settings.Country = 7;
    Settings.Enemy = 8;
    Settings.Cash = 9300;
    Settings.Units = 2;
    Settings.Level = 2;
    Settings.Super = false;
    Settings.Fast = false;
    Settings.Redeploy = false;
    Settings.Crates = true;
    Settings.Seed = 9237;
    Settings.MapIndex = 0;
    Game.Activate({EButton::Start});
    Game.AdvanceUI(BriefingSeconds);
    const auto& Actors = Game.View().Actors;
    const auto Base = std::find_if(Actors.begin(), Actors.end(), [&](const auto& A) {
        return A.Team == 0 && Land.Rules[A.Type].Id.ends_with("MCV");
    });
    Expect(Base != Actors.end(), "missing construction vehicle");
    const int Yard = Base->Serial;
    Game.Session->Send({EAction::Deploy, 0, Yard});
    Game.Tick(54);
    const int Power = int(&Land.Rule("CAPOWR") - Land.Rules.data());
    FCommand Batch{EAction::Order, 0, 0, Power};
    Batch.Quantity = 5;
    Game.Session->Send(Batch);
    Batch.Action = EAction::Hold;
    Game.Session->Send(Batch);
    Game.Session->Send({EAction::Order, 0, 0, Power});
    Game.Tick(23);
    const auto& Queue = Game.View().Houses[0].Queues[0];
    Expect(Queue.size() == 5 && Queue.front().Paid > 0 && !Queue.front().Paused, "in-progress production");
    Game.Session->Send({EAction::Hold, 0, 0, Power}); // deliberately not ticked yet
    Game.KeyPress(HAL::EKey::P);
    Expect(!Game.S.Selected.empty(), "empty army");
    Game.Groups[0] = Game.S.Selected;
    Game.Groups[9] = {Yard};
    Game.S.Speed = 3;
    Game.S.Tab = 1;
    Game.S.Muted = Game.S.AlwaysBars = true;
    Game.S.Bookmarks[2] = {Game.S.CameraX, Game.S.CameraY, true};
    Game.S.Markers = {Key(Land.Starts.front().X, Land.Starts.front().Y)};
    Game.Pan(115, 47);
    Game.Activate({EButton::Pause});
    Expect(!Game.Save(0) && !Game.Save(9) && Game.Save(1) && Game.HasSave(1), "write paused game");
    Expect(FController::SavePath(1) != Legacy && Contents(Legacy) == LegacyData, "legacy slot overwritten");

    FCatalog Other = Land;
    if (Other.Maps.size() > 1) Other.LoadMap(1);
    FController Loaded(Other, Script);
    Loaded.S.EffectsVolume = 4;
    Loaded.S.Classic = false;
    int Sounds = 0;
    Loaded.Sound = [&](std::string_view) { ++Sounds; };
    Expect(Loaded.Load(1) && Sounds == 0 && Loaded.S.Page == EPage::Battle, "silent resume");
    Expect(Loaded.View().Frame == Game.View().Frame && Other.LoadedMapIndex == 0 &&
               Loaded.S.CameraX == Game.S.CameraX && Loaded.S.CameraY == Game.S.CameraY &&
               Loaded.S.Speed == 3 && Loaded.S.Tab == 1 && Loaded.S.Selected == Game.S.Selected &&
               !Loaded.S.Muted && !Loaded.S.AlwaysBars && !Loaded.S.Classic && Loaded.S.EffectsVolume == 4 &&
               Loaded.S.Bookmarks[2].Set && Loaded.S.Markers == Game.S.Markers &&
               Loaded.Groups == Game.Groups,
           "screen and groups");
    const auto& Restored = Loaded.View().Houses[0].Queues[0];
    const auto History = Loaded.Session->Orders();
    Expect(History.size() == 5 && History[1].Order.Action == EAction::Order && History[1].Order.Quantity == 5 &&
               History[2].Order.Action == EAction::Hold && History[2].Order.Quantity == 5 &&
               History[3].Order.Quantity == 1 && History.back().Order.Quantity == 1,
           "batch quantities lost during replay");
    Expect(Restored.size() == 5 && !Restored.front().Paused, "pending command ran early");
    const auto First = FController::SavePath(1);
    const auto Last = FController::SavePath(8);
    Expect(Loaded.Save(8) && Contents(First) == Contents(Last), "re-saving changed the snapshot");
    Game.Activate({EButton::Resume});
    Game.Tick();
    Loaded.Tick();
    Expect(!Restored.empty() && Restored.front().Paused, "pending command missing");
    for (auto* C : {&Game, &Loaded})
    {
        C->Session->Send({EAction::Order, 0, 0, Power});
        C->Tick(600);
    }
    Expect(Game.Save(1) && Loaded.Save(8) && Contents(First) == Contents(Last), "continued games diverged");
    Expect(Loaded.Load(8), "load overwritten slot");
    const auto* Active = Loaded.Session.get();
    const int Frame = Loaded.View().Frame;
    const auto Original = Contents(Last);
    auto Broken = Original;
    Broken.back() ^= 1;
    std::ofstream(Last, std::ios::binary) << Broken;
    Expect(!Loaded.Load(8) && Loaded.Session.get() == Active && Loaded.View().Frame == Frame,
           "corrupt input displaced the active game");
    FS::resize_file(Last, 4);
    Expect(!Loaded.HasSave(8) && !Loaded.Load(8), "truncated slot");
    Expect(Loaded.Save(8) && Contents(Last) == Original, "recovery after failed load");
    Expect(Contents(Legacy) == LegacyData, "legacy slot changed on re-save");
    Expect(Contents(Previous) == PreviousData, "previous slot changed on re-save");
    Expect(Contents(LastVersion) == LastData, "combat slot changed on re-save");
    Expect(Contents(PriorSlot) == PriorData, "v4 slot changed on re-save");
    Expect(Contents(IntelligenceSlot) == IntelligenceData, "v5 slot changed on re-save");
    Expect(Contents(DeploymentSlot) == DeploymentData, "v6 slot changed on re-save");
    Expect(Contents(UrbanSlot) == UrbanData, "v7 slot changed on re-save");
    Expect(Contents(EconomySlot) == EconomyData, "v8 slot changed on re-save");
    Expect(Contents(SupportSlot) == SupportData, "v9 slot changed on re-save");
    Expect(Contents(ParasiteSlot) == ParasiteData, "v10 slot changed on re-save");
    Expect(Contents(ScoreSlot) == ScoreData, "v11 slot changed on re-save");

    // Replay a surrender before its first update and during the countdown.
    {
        FController PendingLoss(Land, Script), Queued(Land, Script), During(Land, Script);
        PendingLoss.S.Options = {.Country = 7, .Enemy = 0, .Units = 3, .Crates = false, .Seed = 91};
        PendingLoss.Activate({EButton::Start});
        PendingLoss.AdvanceUI(BriefingSeconds);
        PendingLoss.Tick(17);
        PendingLoss.Session->Send({EAction::Surrender});
        PendingLoss.Session->Send({EAction::Surrender});
        Expect(PendingLoss.Session->Orders().size() == 1 && PendingLoss.Save(6) && Queued.Load(6), "pending surrender");
        for (auto* C : {&PendingLoss, &Queued})
        {
            C->Tick(43);
            C->Session->Send({EAction::Surrender});
            Expect(C->View().Houses[0].DefeatFrame == 18 && C->Session->Orders().size() == 1 &&
                   C->View().Winner < 0, "surrender countdown");
        }
        Expect(PendingLoss.Save(6) && During.Load(6), "restore surrender countdown");
        for (auto* C : {&PendingLoss, &Queued, &During})
        {
            C->Tick(Data.SavourDelay);
            const auto& Result = C->View();
            Expect(Result.Frame == 18 + Data.SavourDelay && Result.Winner == 1 &&
                   Result.Houses[0].Losses == PendingLoss.View().Houses[0].Losses &&
                   Result.Houses[1].Score == PendingLoss.View().Houses[1].Score, "surrender replay diverged");
        }
        std::printf("PASS surrender saves: pending and mid-countdown, duplicates ignored, final frame %d.\n",
                    PendingLoss.View().Frame);
    }
    // The same opening as force.tsv's advance-after-kill, this time with the
    // shipping Commander running. Save after enqueueing, before impact.
    Game.S.Options = FOptions{.Country = 7, .Enemy = 0, .Units = 10, .Crates = false, .Seed = 1};
    Game.Activate({EButton::Start});
    Game.AdvanceUI(BriefingSeconds);
    Game.Session->Send({EAction::ForceAttack, 0, 8, 0, 31, 53, 7});
    Game.Tick();
    Game.Session->Send({EAction::QueueForceAttack, 0, 8, 0, 29, 57, 0});
    Game.Tick();
    Expect(Game.Save(2) && Loaded.Load(2), "resume shell and queued ground attack");
    for (auto* C : {&Game, &Loaded})
    {
        const auto& V = C->View();
        Expect(V.Frame == 2 && V.Waypoints.at(8).size() == 1 && V.Waypoints.at(8).front() == Key(29, 57) &&
                   std::any_of(V.Effects.begin(), V.Effects.end(), [](const auto& E) {
                       return E.Name == "shot" && E.Source == 8 && E.Target == 7 && E.Duration - E.Age == 8;
                   }),
               "flight or destination lost");
        C->Tick(8);
        const auto* Target = Actor(C->View(), 7);
        Expect(Target && Target->HP == 310, "wrong impact on tick 10");
        C->Tick(261);
        const auto& Next = C->View().PlayerOrders.at(8);
        Expect(!Actor(C->View(), 7) && Next.Force && !Next.Target && Next.X == 29 && Next.Y == 57,
               "queued attack did not advance on tick 271");
        const auto& PlayerStats = C->View().Houses[0];
        Expect(PlayerStats.Losses == 1 && !PlayerStats.Kills && !PlayerStats.KillPoints, "friendly fire score");
    }
    Expect(Game.Save(2) && Loaded.Save(3) && Contents(FController::SavePath(2)) == Contents(FController::SavePath(3)),
           "combat replay diverged");
    FCommand Planned{EAction::QueueMove, 0, 8, 0, 31, 56};
    Planned.Planned = Planned.RouteStart = Planned.Loop = true;
    Game.Session->Send(Planned);
    Planned.RouteStart = false;
    Planned.Y = 55;
    Game.Session->Send(Planned);
    Expect(Game.Save(4) && Loaded.Load(4), "read pending route");
    for (auto* C : {&Game, &Loaded})
    {
        C->Tick(105);
        const auto& Loop = C->View().Repeating.at(8);
        Expect(Loop.size() == 2 && Loop.front() && Loop.back(), "lost patrol loop");
    }
    Expect(Game.Save(4) && Loaded.Save(5) && Contents(FController::SavePath(4)) == Contents(FController::SavePath(5)),
           "patrol replay diverged");

    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua";
    // Build both plants on the normal map. Order the soldier when the tank
    // spawns so the replay starts with both a live rail and a claimed foot slot.
    {
        FController Run(Land, Observer), Copy(Land, Observer);
        Run.S.Options = {.Country = 7, .Enemy = 8, .Units = 0, .Crates = false, .Seed = 1};
        Run.Activate({EButton::Start});
        Run.AdvanceUI(BriefingSeconds);
        const auto& Scene = Run.View();
        const auto Type = [&](std::string_view Id) { return int(&Land.Rule(Id) - Land.Rules.data()); };
        const auto Find = [&](std::string_view Id) {
            const int Index = Type(Id);
            for (const auto& A : Scene.Actors)
                if (!A.Team && A.Type == Index) return A.Serial;
            throw std::runtime_error("save verification: missing " + std::string(Id));
        };
        const auto Order = [&](std::string_view Id) {
            Run.Session->Send({EAction::Order, 0, 0, Type(Id)});
            Run.Tick(Land.Rule(Id).Steps);
        };
        const auto Build = [&](std::string_view Id, int X, int Y) {
            Order(Id);
            Run.Session->Send({EAction::Place, 0, 0, Type(Id), X, Y});
            Run.Tick(Land.Rule(Id).BuildUp);
            Expect(Scene.Houses[0].Tech.contains(Id), "departure setup building");
        };
        Run.Session->Send({EAction::Deploy, 0, Scene.Houses[0].Home});
        Run.Tick(54);
        Build("CAPOWR", 31, 56);
        Build("CAREFN", 24, 54);
        Build("CAHAND", 31, 59);
        Build("CAWEAP", 30, 53);
        const int Plant = Find("CAWEAP"), Barracks = Find("CAHAND");
        Run.Session->Send({EAction::Rally, 0, Plant, 0, 36, 53});
        Run.Session->Send({EAction::Rally, 0, Barracks, 0, 35, 60});
        Order("LTNK");
        Run.Tick();
        const int Tank = Find("LTNK");
        Order("PLA");
        Run.Tick(3);
        const int Soldier = Find("PLA");
        const int SavedFrame = Scene.Frame;
        const auto Unit = [](const FView& State, int Id) -> const FActor& {
            const auto* A = Actor(State, Id);
            Expect(A != nullptr, "departure actor missing");
            return *A;
        };
        const auto CheckDeparture = [&](const FView& State) {
            const auto& Armor = Unit(State, Tank);
            const auto& Bay = Unit(State, Plant).Bay;
            const auto& Foot = Unit(State, Soldier);
            Expect(State.Frame == SavedFrame && Bay.Vehicle == Tank && Bay.Phase == 3 &&
                       Armor.PlantRally == Plant && Armor.Egress.Track && Armor.Egress.Index > 0 &&
                       Armor.Egress.Index < 68, "tank not on active exit rail");
            Expect(Foot.PlantRally == Barracks && Foot.Egress.HasStep && Foot.Egress.Plant == Barracks &&
                       State.DeparturePaths.contains(Soldier) && !State.DeparturePaths.at(Soldier).empty(),
                   "infantry departure claim lost");
        };
        CheckDeparture(Scene);
        const auto EqualSlots = [&] { return Contents(FController::SavePath(6)) == Contents(FController::SavePath(7)); };
        Expect(Run.Save(6) && Copy.Load(6) && Copy.Save(7) && EqualSlots(), "mid-departure replay diverged");
        CheckDeparture(Copy.View());
        bool Closing = false;
        for (int I = 0; I < 240; ++I)
        {
            Run.Tick();
            Copy.Tick();
            const auto& Bay = Unit(Scene, Plant).Bay;
            Closing |= Bay.Phase == 4;
            Expect(Bay.Phase == Unit(Copy.View(), Plant).Bay.Phase, "factory door timing diverged");
            for (int Id : {Tank, Soldier})
            {
                const auto& A = Unit(Scene, Id);
                const auto& B = Unit(Copy.View(), Id);
                Expect(A.X == B.X && A.Y == B.Y && A.Moving == B.Moving && A.PlantRally == B.PlantRally,
                       "departure movement diverged");
            }
        }
        const auto Parked = [&](int Id, int X, int Y) {
            const auto& A = Unit(Scene, Id);
            return !A.Moving && !A.PlantRally && !A.Egress.Plant && !Scene.DeparturePaths.contains(Id) &&
                   std::hypot(A.X - X, A.Y - Y) <= .08f;
        };
        Expect(Closing && !Unit(Scene, Plant).Bay.Vehicle && Parked(Tank, 36, 53) && Parked(Soldier, 35, 60),
               "factory door or rally did not finish");
        Expect(Run.Save(6) && Copy.Save(7) && EqualSlots(), "departure results diverged");
        std::printf("PASS departure save: frame %d, tank rail and foot claim, door closed and both rallied at %d.\n",
                    SavedFrame, Scene.Frame);
    }
    // A save between the two clicks and arrival must preserve the disguise
    // and resume exactly one infiltration. Keep both fixtures out of the AI.
    FCatalog Intel = Data;
    Intel.LoadMap(0);
    Intel.CivicSites.clear();
    Intel.Starts = {*Intel.Cell(27, 57), *Intel.Cell(34, 57)};
    Intel.Factions[0].Mcv = "CAHAND";
    Intel.Factions[0].Inf = Intel.Factions[0].Tank = "SPY";
    Intel.Factions[1].Mcv = "GAREFN";
    Intel.Factions[1].Tank = Intel.Factions[1].Inf = "ENGINEER";
    Intel.Rules[&Intel.Rule("CAHAND") - Intel.Rules.data()].Sight = 10;
    FController InGame(Intel, Observer), Resumed(Intel, Observer);
    InGame.S.Options = {.Country = 7, .Enemy = 0, .Cash = 9999, .Units = 3, .Crates = false, .Seed = 16, .Fast = false};
    InGame.Activate({EButton::Start});
    InGame.AdvanceUI(BriefingSeconds);
    const auto& V = InGame.View();
    int Spy = 0, Uniform = 0;
    for (const auto& A : V.Actors)
    {
        if (A.Team == 0 && Intel.Rules[A.Type].Agent) Spy = A.Serial;
        if (A.Team == 1 && Intel.Rules[A.Type].Foot && V.Visible(Intel, A)) Uniform = A.Serial;
    }
    Expect(Spy && Uniform, "infiltration save setup");
    for (int Id : {Uniform, V.Houses[1].Home})
    {
        const auto* B = Actor(V, Id);
        InGame.Session->Send({EAction::Attack, 0, Spy, 0, int(B->X), int(B->Y), Id});
        InGame.Tick();
    }
    Expect(InGame.Save(6) && Resumed.Load(6), "load infiltration in progress");
    for (auto* C : {&InGame, &Resumed})
    {
        const auto& Scene = C->View();
        const auto* Unit = Actor(Scene, Spy);
        Expect(Unit && Unit->DisguiseTeam == 1 && Scene.PlayerOrders.at(Spy).Infiltrate, "infiltration state lost");
        C->Tick(420);
        Expect(!Actor(Scene, Spy) && Scene.Houses[0].Cash == 14998 && Scene.Houses[1].Cash == 5000,
               "infiltration after replay");
    }
    Expect(InGame.Save(6) && Resumed.Save(7) && Contents(FController::SavePath(6)) == Contents(FController::SavePath(7)),
           "infiltration replay diverged");
    // Exercise actual controller input, approach and repeated pulses. Unlike
    // the Web unit snapshots, the troops start outside support range.
    {
        auto CoilMap = Data;
        CoilMap.LoadMap(0);
        CoilMap.Factions[0].Mcv = "TESLA";
        CoilMap.Factions[0].Tank = CoilMap.Factions[0].Inf = "SHK";
        FController Charging(CoilMap, Observer), Again(CoilMap, Observer);
        Charging.S.Options = {.Country = 7, .Enemy = 8, .Units = 3, .Crates = false, .Seed = 16, .Fast = false};
        Charging.Activate({EButton::Start});
        Charging.AdvanceUI(BriefingSeconds);
        const auto& Scene = Charging.View();
        const int Coil = Scene.Houses[0].Home;
        const auto* Tower = Actor(Scene, Coil);
        for (const auto& A : Scene.Actors)
            if (!A.Team && CoilMap.Rules[A.Type].Id == "SHK" && Charging.S.Selected.size() < 2)
                Charging.S.Selected.push_back(A.Serial);
        Expect(Tower && !Scene.Houses[0].Powered() && Charging.S.Selected.size() == 2, "unpowered support setup");
        const auto Pair = Charging.S.Selected;
        const auto Plot = Project(CoilMap, Charging.S, Tower->X, Tower->Y);
        Charging.Move(Plot.X, Plot.Y);
        Charging.AdvanceUI(0);
        Expect(Charging.S.CursorId == 21 && Charging.S.CursorIcon >= 58 && Charging.S.CursorIcon < 63,
               "charge cursor");
        Charging.Down(Plot.X, Plot.Y);
        Charging.Up(Plot.X, Plot.Y);
        Charging.Tick();
        Expect(Charging.S.Selected == Pair && Scene.PlayerOrders.at(Pair.front()).Interact &&
               Scene.PlayerOrders.at(Pair.back()).Interact, "charge order from selection");
        const auto Both = [&] {
            for (const int Id : Pair)
            {
                const auto* A = Actor(Scene, Id);
                if (!A || A->BoostTarget != Coil || A->BoostUntil <= Scene.Frame) return false;
            }
            return Actor(Scene, Coil)->Overpowered;
        };
        while (!Both() && Scene.Frame < 360 && Scene.Winner < 0) Charging.Tick();
        Expect(Both(), "troops could not approach coil");
        const int Contact = Scene.Frame;
        Expect(Charging.Save(6) && Again.Load(6), "restore active charging");
        for (auto* C : {&Charging, &Again})
        {
            C->Tick(80);
            for (const int Id : Pair)
                Expect(Actor(C->View(), Id)->BoostUntil > C->View().Frame, "charge not renewed");
            C->KeyPress(HAL::EKey::S);
            C->Tick();
            Expect(!Actor(C->View(), Coil)->Overpowered, "charge remained after stop");
        }
        Expect(Charging.Save(6) && Again.Save(7) &&
               Contents(FController::SavePath(6)) == Contents(FController::SavePath(7)), "charge replay diverged");
        std::printf("PASS coil controls: two troops in contact at frame %d, 80 ticks after resume and stop.\n",
                    Contact);
    }
    // Order a wounded tank to a depot. A move is not yet a service visit.
    // Resume during the paid repair interval, then sell through the UI.
    {
        auto DepotMap = Data;
        DepotMap.LoadMap(0);
        DepotMap.Factions[0].Mcv = "GADEPT";
        DepotMap.Factions[0].Tank = DepotMap.Factions[0].Inf = "MTNK";
        FController Repair(DepotMap, Observer), ServiceCopy(DepotMap, Observer);
        Repair.S.Options = {.Country = 7, .Enemy = 8, .Units = 6, .Crates = false, .Seed = 16, .Fast = false};
        Repair.Activate({EButton::Start});
        Repair.AdvanceUI(BriefingSeconds);
        const auto& Scene = Repair.View();
        const int Depot = Scene.Houses[0].Home;
        std::vector<int> Tanks;
        for (const auto& A : Scene.Actors)
            if (A.Team == 0 && DepotMap.Rules[A.Type].Id == "MTNK") Tanks.push_back(A.Serial);
        Expect(Tanks.size() >= 2, "service setup");
        const int Customer = Tanks.front(), Gunner = Tanks.back();
        const auto& Rule = DepotMap.Rule("MTNK");
        const auto* Tank = Actor(Scene, Customer);
        Repair.Session->Send({EAction::ForceAttack, 0, Gunner, 0, int(Tank->X), int(Tank->Y), Customer});
        for (int I = 0; I < 360 && Actor(Scene, Customer)->HP == Rule.Strength; ++I) Repair.Tick();
        Repair.Session->Send({EAction::Stop, 0, Gunner});
        Repair.Tick();
        Expect(Actor(Scene, Customer) && Actor(Scene, Customer)->HP < Rule.Strength, "tank not wounded");
        Repair.S.Selected = {Customer};
        const auto* Facility = Actor(Scene, Depot);
        const auto AtDepot = Project(DepotMap, Repair.S, Facility->X, Facility->Y);
        Repair.Move(AtDepot.X, AtDepot.Y);
        Repair.AdvanceUI(0);
        Repair.Down(AtDepot.X, AtDepot.Y);
        Repair.Up(AtDepot.X, AtDepot.Y);
        Repair.Tick();
        Expect(Scene.PlayerOrders.contains(Customer) && Scene.PlayerOrders.at(Customer).Interact &&
               !CanSell(DepotMap, Scene, *Actor(Scene, Customer)), "early vehicle sale");
        for (int I = 0; I < 360 && !CanSell(DepotMap, Scene, *Actor(Scene, Customer)); ++I) Repair.Tick();
        Expect(CanSell(DepotMap, Scene, *Actor(Scene, Customer)), "tank could not enter service");
        const int Balance = Scene.Houses[0].Cash;
        Repair.Tick(7);
        Expect(Repair.Save(6) && ServiceCopy.Load(6), "restore service timer");
        for (auto* C : {&Repair, &ServiceCopy})
        {
            C->Tick(8);
            const auto& State = C->View();
            Expect(State.Houses[0].Cash == Balance - Rule.UnitRepairCost, "service step charge");
            const auto* Client = Actor(State, Customer);
            Expect(Client != nullptr, "missing tank at sale");
            const auto AtTank = Project(DepotMap, C->S, Client->X, Client->Y);
            C->Activate({EButton::Sell});
            C->Move(AtTank.X, AtTank.Y - 7);
            C->AdvanceUI(0);
            Expect(C->S.CursorId == 31 && C->S.CursorIcon >= 139 && C->S.CursorIcon < 149, "vehicle sale cursor");
            C->Down(AtTank.X, AtTank.Y - 7);
            C->Up(AtTank.X, AtTank.Y - 7);
            C->Tick();
            Expect(!Actor(State, Customer) && Actor(State, Depot) &&
                   State.Houses[0].Cash == Balance - Rule.UnitRepairCost + Rule.SellValue, "depot vehicle sale");
        }
        Expect(Repair.Save(6) && ServiceCopy.Save(7) &&
               Contents(FController::SavePath(6)) == Contents(FController::SavePath(7)), "service replay diverged");
        std::printf("PASS depot controls: approach, resume after 7 frames, charged %d, sold for %d.\n",
                    Rule.UnitRepairCost, Rule.SellValue);
    }
    // Synthetic starts isolate the save format from opponent choices and
    // production. Exercise the actual controller and fixed-step registry.
    for (const bool Wave : {false, true})
    {
        auto Map = Data;
        Map.LoadMap(0);
        Map.CivicSites.clear();
        Map.Starts = {*Map.Cell(27, 57), *Map.Cell(32, 57)};
        Map.Factions[0].Mcv = Wave ? "DLPH" : "DRON";
        Map.Factions[1].Mcv = Wave ? "LCRF" : "AMCV";
        Map.Rules[&Map.Rule(Map.Factions[0].Mcv) - Map.Rules.data()].Sight = 12;
        FController Live(Map, Observer), Copy(Map, Observer);
        Live.S.Options = {.Country = 7, .Enemy = 0, .Units = 0, .Crates = false, .Seed = 16, .Fast = false};
        Live.Activate({EButton::Start});
        Live.AdvanceUI(BriefingSeconds);
        const auto& LiveView = Live.View();
        const int Id = LiveView.Houses[0].Home, Host = LiveView.Houses[1].Home;
        const auto* Target = Actor(LiveView, Host);
        Expect(Target && LiveView.Visible(Map, *Target), "missing service test target");
        const int InitialHP = Target->HP;
        Live.S.Selected = {Id};
        const auto Plot = Project(Map, Live.S, Target->X, Target->Y);
        Live.Move(Plot.X, Plot.Y);
        Live.AdvanceUI(0);
        Live.Down(Plot.X, Plot.Y);
        Live.Up(Plot.X, Plot.Y);
        const auto InFlight = [&] { return Wave ? !LiveView.Waves.empty() : !LiveView.Attached.empty(); };
        while (!InFlight() && LiveView.Frame < 120 && LiveView.Winner < 0) Live.Tick();
        Expect(InFlight(), Wave ? "wave not launched" : "drone failed to latch");
        Live.Tick(5);
        Expect(InFlight() && Live.Save(6) && Copy.Load(6), "restore attachment or wave");
        for (auto* C : {&Live, &Copy})
        {
            const auto& Scene = C->View();
            if (Wave)
                Expect(Scene.Waves.size() == 1 && Scene.Waves.front().Head > .2, "wave position lost");
            else
                Expect(!Actor(Scene, Id) && Scene.Attached.size() == 1 && Scene.Attached.front().Serial == Id &&
                       Actor(Scene, Host)->Parasite == Id, "hidden rider lost");
            C->Tick(Wave ? 19 : 60);
            Expect(Actor(Scene, Host) && Actor(Scene, Host)->HP < InitialHP, "no damage after restore");
        }
        Expect(Live.Save(6) && Copy.Save(7) &&
               Contents(FController::SavePath(6)) == Contents(FController::SavePath(7)), "attachment replay diverged");
        std::printf("PASS %s save: click, resume, HP %d -> %d and equal replay.\n",
                    Wave ? "sonic" : "attachment", InitialHP, Actor(LiveView, Host)->HP);
    }
    Game.S.Options = {.Country = 0, .Enemy = 8, .Units = 10, .Crates = false, .Seed = 1, .Fast = false};
    Game.Activate({EButton::Start});
    Game.AdvanceUI(BriefingSeconds);
    const int Deployed = int(&Land.Rule("DMTK") - Land.Rules.data());
    const auto& Army = Game.View().Actors;
    const auto Ready = std::find_if(Army.begin(), Army.end(), [&](const FActor& A) {
        return !A.Team && Land.Rules[A.Type].Id == "MTNK" &&
               CanPlace(Land, Game.View(), 0, Deployed, int(A.X), int(A.Y), A.Serial);
    });
    Expect(Ready != Army.end(), "armored vehicle for replay");
    const int Armor = Ready->Serial;
    const int BaseId = Game.View().Houses[0].Home;
    Game.Session->Send({EAction::Deploy, 0, BaseId});
    Game.Session->Send({EAction::Deploy, 0, Armor});
    Game.Tick(31);
    Game.Session->Send({EAction::Sell, 0, BaseId});
    Game.Tick();
    Expect(Game.Save(4) && Loaded.Load(4), "resume sale before evacuation");
    for (auto* C : {&Game, &Loaded})
    {
        const auto* Unit = Actor(C->View(), Armor);
        Expect(Unit && Unit->Type == Deployed && Unit->Build == Land.Rule("DMTK").BuildUp - 32,
               "deployed vehicle progress lost");
        C->Tick(24);
        Expect(!Actor(C->View(), BaseId), "sale not completed");
        C->Session->Send({EAction::Deploy, 0, Armor});
        C->Tick();
        Unit = Actor(C->View(), Armor);
        Expect(Unit && Land.Rules[Unit->Type].Id == "MTNK", "cannot pack after reload");
    }
    Expect(Game.Save(4) && Loaded.Save(5) && Contents(FController::SavePath(4)) == Contents(FController::SavePath(5)),
           "deployment and sale replay diverged");
    std::puts("PASS replay: same-slot v5/v6/v7 isolation, armor buildup, crew evacuation, refund and repacking.");
    const auto Arena = std::find_if(Land.Maps.begin(), Land.Maps.end(),
                                    [](const auto& M) { return M.Code == "ARENA"; });
    Expect(Arena != Land.Maps.end(), "new urban scenario");
    Game.S.Options = {.Cash = 7500, .Level = 3, .Seed = 84, .MapIndex = int(Arena - Land.Maps.begin())};
    Game.Activate({EButton::Start});
    Game.AdvanceUI(BriefingSeconds);
    Expect(Game.View().Houses[0].Cash == 7500 && Game.View().Houses[1].Cash == 37500,
           "difficulty changed player cash or omitted AI bonus");
    Game.Tick(15);
    Expect(Game.Save(4) && Loaded.Load(4) && Other.Maps.at(Other.LoadedMapIndex).Code == "ARENA",
           "resume on urban map");
    for (auto* C : {&Game, &Loaded})
    {
        const auto& Units = C->View().Actors;
        Expect(std::count_if(Units.begin(), Units.end(), [&](const FActor& A) {
                   return A.Team == -1 && A.CivicImage >= 0 && Land.Rules[A.Type].Id == "CATHOSP";
               }) == 2, "urban hospital placement after resume");
        C->Tick(145);
    }
    Expect(Game.Save(4) && Loaded.Save(5) && Contents(FController::SavePath(4)) == Contents(FController::SavePath(5)),
           "updated map replay diverged");
    std::puts("PASS urban replay: ARENA, two neutral hospitals, hard AI cash 37500, identical after 145 more ticks.");
    std::puts("PASS saves: isolated and legacy slots, map, camera, groups, batch and pending orders, "
              "600 replay ticks, corruption, shell in flight, force queue, pending patrol and disguised infiltration.");
}
} // namespace Maho::Skirmish
