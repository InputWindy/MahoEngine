#include "Tests/Smoke.h"
#include "Platform/Display.h"
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
void Require(bool Condition, const std::string& What)
{
    if (!Condition) throw std::runtime_error("smoke: " + What);
}

void VerifyInput(FController& Game, const std::function<void(std::string_view)>& Capture)
{
    // Headless Maho input. 1024x576 logical, 1280x720 physical, 160px pillarboxes.
    using E = HAL::EWindowEvent;
    using K = HAL::EKey;
    using M = HAL::EMouseButton;
    auto Frames = GetInputFrames();
    Require(bool(Frames), "Input service unavailable");
    const HAL::FWindowMetrics Metrics{1024, 576, 1280, 720, 1.25, true};
    std::uint64_t Cursor = 0;
    std::vector<FInputFrame> Input;
    const auto Replay = [&](std::initializer_list<HAL::FWindowEvent> Events) {
        Require(Frames->PollEvents(Cursor + 1, Events, 0, Metrics, false), "input batch");
        Require(Frames->ReadInputFrames(Cursor, Input) == EInputFrameRead::Complete && Input.size() == 1,
                "input history");
        FDisplay::MapInput(Input.front(), 1280, 720);
        Game.Handle(Input.front());
    };
    Replay({{.Type = E::MouseDown, .X = 30, .Y = 212, .Button = M::Left},
            {.Type = E::MouseUp, .X = 30, .Y = 212, .Button = M::Left}});
    Require(Game.Screen().Page == EPage::Title && Game.Screen().MouseX < 0, "pillarbox hit");
    Replay({{.Type = E::MouseDown, .X = 817, .Y = 212, .Button = M::Left},
            {.Type = E::MouseUp, .X = 817, .Y = 212, .Button = M::Left}});
    Require(Game.Screen().Page == EPage::Solo, "scaled menu click");
    Replay({{.Type = E::KeyDown, .Key = K::Enter},
            {.Type = E::KeyUp, .Key = K::Enter},
            {.Type = E::KeyDown, .Key = K::Enter},
            {.Type = E::KeyUp, .Key = K::Enter}});
    Require(Game.Screen().Page == EPage::Loading, "keyboard loading");
    Game.AdvanceUI(BriefingSeconds);
    Require(Game.Screen().Page == EPage::Battle, "keyboard start");
    if (Capture) Capture("02-starting-force");
    constexpr int Buttons[] = {0, 1, 3, 4, 6, 9};
    for (int I = 0; I < 11; ++I)
    {
        auto* Btn = Game.Screen().Hit(55 + I * 52, 589);
        if (I >= 6) Require(!Btn, "inactive command slot");
        else Require(Btn && Btn->Action == EButton::Command && Btn->Value == Buttons[I], "command strip");
    }
    Game.Down(300, 552);
    Game.Move(368, 567);
    Require(Game.Screen().Drag && Game.Screen().CellY >= 0, "final row box select");
    Game.Up(368, 567);
    Require(Game.Screen().Speed == 5 && Game.Screen().TicksPerSecond() == 45, "default speed");
    Game.KeyPress(K::Equal);
    Require(Game.Screen().TicksPerSecond() == 90, "keyboard speed");
    Game.KeyPress(K::Minus);
    Replay({{.Type = E::KeyDown, .Key = K::P},
            {.Type = E::KeyUp, .Key = K::P},
            {.Type = E::KeyDown, .Key = K::LeftControl},
            {.Type = E::KeyDown, .Key = K::Digit1},
            {.Type = E::KeyUp, .Key = K::Digit1},
            {.Type = E::KeyUp, .Key = K::LeftControl},
            {.Type = E::MouseDown, .X = 300, .Y = 300, .Button = M::Right},
            {.Type = E::MouseUp, .X = 300, .Y = 300, .Button = M::Right}});
    Require(Game.Screen().Selected.empty(), "deselect");
    Replay({{.Type = E::KeyDown, .Key = K::Digit1}, {.Type = E::KeyUp, .Key = K::Digit1}});
    std::vector<int> Army;
    for (const auto& A : Game.View().Actors)
        if (A.Team == 0 && A.Serial != Game.View().Houses[0].Home) Army.push_back(A.Serial);
    Require(Army.size() == 19 && Game.Screen().Selected == Army, "recall complete opening army");
    const int OldX = Game.Screen().CameraX, OldY = Game.Screen().CameraY;
    Game.Down(310, 260, true);
    Game.Move(330, 270);
    Game.Up(330, 270);
    Require(Game.Screen().CameraX == OldX + 44 && Game.Screen().CameraY == OldY + 22 &&
            Game.Screen().Selected == Army, "drag camera without cancelling selection");
    Replay({{.Type = E::FocusLost}});
    Require(Game.Screen().Page == EPage::Pause, "pause on focus loss");
    std::puts("PASS Maho Input: scaled click, bottom-edge drag, keyboard speed, group recall, focus loss.");
}
} // namespace

void VerifySockets(std::string_view Name, const std::vector<std::uint8_t>& Pixels)
{
    // These two shots use different skins. All twelve sockets are empty in both shots.
    if (Name != "03-opening" && Name != "09-defeat") return;
    constexpr int Width = FDisplay::CanvasWidth;
    Require(Pixels.size() == Width * FDisplay::CanvasHeight * 4, "sidebar capture size");
    unsigned Lit = 0;
    for (int Y = 226; Y < 276; ++Y)
        for (int X = 654; X < 777; ++X)
        {
            const auto* Top = Pixels.data() + (Y * Width + X) * 4;
            if (Top[0] + Top[1] + Top[2] > 30) ++Lit;
            for (int Row = 1; Row < 6; ++Row)
                if (!std::equal(Top, Top + 3, Top + Row * 50 * Width * 4))
                    throw std::runtime_error("Missing production sockets in " + std::string(Name));
        }
    Require(Lit > 200, "blank sidebar");
    std::printf("PASS %s: six complete production rows.\n", std::string(Name).c_str());
}

void Smoke(FController& Game, const FCatalog& Data, const std::function<void(std::string_view)>& Capture,
           bool LongTest)
{
    using K = HAL::EKey;
    using B = EButton;
    const auto Save = [&](std::string_view Name) {
        Game.AdvanceUI(0);
        if (Capture) Capture(Name);
    };
    const auto Click = [&](int X, int Y, bool Right = false) {
        Game.Down(X, Y, Right);
        Game.Up(X, Y);
    };
    const auto Button = [&](B Action, int Type = -1) {
        for (const auto& Btn : Game.Screen().Buttons)
            if (Btn.Action == Action && (Type < 0 || Type == Btn.Value)) return Btn;
        throw std::runtime_error("missing button " + std::to_string(int(Action)) + " " +
                                 (Type >= 0 ? Data.Rules[Type].Id : "") + " at " +
                                 std::to_string(Game.View().Frame));
    };
    const auto Hit = [&](B Action, int Type = -1, bool Right = false) {
        const auto Btn = Button(Action, Type);
        Click(Btn.X + Btn.W / 2, Btn.Y + Btn.H / 2, Right);
    };
    const auto Type = [&](const std::string& Id) { return int(&Data.Rule(Id) - Data.Rules.data()); };
    const auto Cash = [&]() { return Game.View().Houses[0].Cash; };
    const auto Has = [&](int Team, const std::string& Id) {
        return std::any_of(Game.View().Actors.begin(), Game.View().Actors.end(),
                           [&](const auto& A) { return A.Team == Team && Data.Rules[A.Type].Id == Id; });
    };
    const auto EnemySite = [&]() -> const FCell& {
        const auto& Enemy = Game.View().Houses[1];
        return *Data.Cell(Enemy.StartX, Enemy.StartY);
    };
    const auto Home = [&]() -> const FActor& {
        const auto* Base = Actor(Game.View(), Game.View().Houses[0].Home);
        Require(Base && Base->Team == 0, "player base");
        return *Base;
    };
    bool ChineseHUD = false, AlliedHUD = false;
    const auto CaptureBar = [&](int Country) {
        bool& Done = Country == 7 ? ChineseHUD : AlliedHUD;
        if (Done || (Country != 7 && Country != 0) || !Capture) return;
        Done = true;
        const std::string Prefix = Country == 7 ? "footer-cn-" : "footer-us-";
        Save(Prefix + "expanded");
        const auto Press = [&](int X, const char* Name) {
            Game.Down(X, 583);
            Save(Prefix + Name);
            // Drag out of the slot so that taking a picture dispatches no command.
            Game.Up(X, 547);
        };
        constexpr const char* Labels[] = {"team1", "team2", "type", "deploy", "guard", "plan"};
        for (int Slot = 0; Slot < 6; ++Slot) Press(58 + Slot * 52, Labels[Slot]);
        Press(18, "collapse");
        Hit(B::FoldBar);
        Save(Prefix + "folded");
        Press(590, "expand");
        Hit(B::FoldBar);
        Hit(B::Command, 9);
        Require(Game.Screen().ButtonDraft, "latched button draft");
        Game.Move(320, 281);
        Save(Prefix + "latched");
        Game.KeyPress(K::Escape);
    };
    const auto Start = [&](int Country, int InitialUnits = 2) {
        if (Game.Screen().Page != EPage::Setup)
        {
            Hit(B::Solo);
            Hit(B::Skirmish);
        }
        for (int I = 0; I < 9 && Game.Screen().Options.Enemy != 8; ++I) Hit(B::Enemy, -1, true);
        Require(Game.Screen().Options.Enemy == 8, "computer choice");
        if (Game.Screen().Options.Crates) Hit(B::Crates);
        for (int I = 0; I < 9 && Game.Screen().Options.Country != Country; ++I)
            Hit(B::Country);
        Require(Game.Screen().Options.Country == Country, "country selection");
        if (Game.Screen().Options.Units != InitialUnits) Click(400 + ((InitialUnits - 1) * 80 + 4) / 9, 359);
        Require(Game.Screen().Options.Units == InitialUnits, "unit count slider");
        if (Country == 7 && InitialUnits == 2) Save("02-setup");
        Hit(B::Start);
        Require(Game.Screen().Page == EPage::Loading && Game.View().Frame == 0, "briefing at frame zero");
        Game.AdvanceUI(BriefingSeconds / 2);
        Game.Tick(55);
        if (Country == 7 && InitialUnits == 2) Save("02-briefing");
        Require(Game.Screen().Page == EPage::Loading && !Game.View().Frame, "loading must not debit time");
        Game.AdvanceUI(BriefingSeconds / 2);
        Require(Game.Screen().Page == EPage::Battle && Cash() == Game.Screen().Options.Cash, "settings to battle");
        Require(!Game.View().Known(Data, EnemySite()), "new match shroud");
        const auto& A = Home();
        const auto* C = Data.Cell(int(A.X), int(A.Y));
        Require(C && Data.Rules[A.Type].Id.ends_with("MCV"), "MCV");
        Click(C->Px - Game.Screen().CameraX, C->Py - Game.Screen().CameraY - 9);
        Require(Game.Screen().Selected.size() == 1 && Game.Screen().Selected.front() == A.Serial, "select MCV");
        if (Country == 7 && InitialUnits == 2) Save("03-opening");
        CaptureBar(Country);
        Game.KeyPress(K::D);
        Game.Tick(54);
        Require(Game.View().Houses[0].Tech.contains(Data.Factions[FactionIndex(Country)].Yard), "deploy");
        const auto& Rival = Game.View().Houses[1];
        const auto* RivalHome = Actor(Game.View(), Rival.Home);
        const auto& Faction = Data.Factions[FactionIndex(Rival.Country)];
        const int StartAt = Data.AutoDeployDelay[Game.Screen().Options.Level - 1];
        Require(Rival.Computer && RivalHome &&
                    Data.Rules[RivalHome->Type].Id == (Game.View().Frame < StartAt ? Faction.Mcv : Faction.Yard),
                "Lua deployment follows opponent difficulty");
    };
    const auto Construct = [&](const std::string& Id, bool TestCancel, bool Drag) {
        const int I = Type(Id);
        const auto& R = Data.Rules[I];
        Game.KeyPress(R.Tab == 0 ? K::Q : K::W);
        const auto Icon = Button(B::Produce, I);
        const int IX = Icon.X + 11, IY = Icon.Y + 12, Before = Cash();
        Click(IX, IY);
        if (TestCancel)
        {
            Game.Tick(50);
            Require(Cash() < Before, "construction debits");
            Click(IX, IY, true);
            Game.Tick(1);
            const int Paused = Cash();
            Game.Tick(30);
            Require(Cash() == Paused, "hold");
            Click(IX, IY, true);
            Game.Tick(1);
            Require(Cash() == Before, "refund");
            Click(IX, IY);
        }
        const auto Wait = Data.Interval(R, Game.View().Houses[0].Capacity, Game.View().Houses[0].Drain) * 54;
        if (Id == "CAHAND")
        {
            const int Midpoint = Wait / 54 * 28;
            Game.Tick(Midpoint);
            const auto& Player = Game.View().Houses[0];
            Require(Player.Queues[0].front().Step == 28 && Player.Queues[0].front().Paid == 525 &&
                    Player.Cash - Player.Income == 6875, "barracks steps and debits");
            Save("04-barracks-queue");
            Game.KeyPress(K::E);
            Require(!Game.Screen().HasProduction[2], "barracks in queue does not grant infantry");
            Save("04-barracks-wait");
            Game.KeyPress(K::Q);
            Game.Tick(Wait - Midpoint - 1);
        }
        else Game.Tick(Wait - 1);
        const auto Progress = [&]() {
            const auto& Q = Game.View().Houses[0].Queues[R.Lane];
            return Q.empty() ? -1 : Q.front().Step;
        };
        Require(Progress() == 53, "step 53 for " + Id + " got " + std::to_string(Progress()));
        Game.Tick();
        Require(Progress() == 54, "ready " + Id);
        if (TestCancel)
        {
            Require(Before - Cash() == R.Cost, "exact price " + Id);
            Game.Move(IX, IY);
            Game.AdvanceUI(.5);
            Require(!Game.Screen().ShowTooltip(), "premature production tooltip");
            Game.AdvanceUI(.001);
            Require(Game.Screen().ShowTooltip(), "production tooltip not shown");
            Save("41-ready");
            Click(IX, IY);
            const auto& Yard = Home();
            const auto* At = Data.Cell(int(Yard.X), int(Yard.Y));
            Click(At->Px - Game.Screen().CameraX, At->Py - Game.Screen().CameraY);
            Require(Game.Screen().Placing == I && !Game.Screen().ValidPlot && Progress() == 54, "reject overlap");
            Require(Game.Screen().NavigationHint == "與其他建築重疊", "placement failure reason");
            // Move to a foundation straddling the old yard. The same preview
            // must contain both blocked and clear cells before retrying.
            bool Mixed = false;
            for (int X = At->X - 2; X <= At->X + 2 && !Mixed; ++X)
                for (int Y = At->Y - 2; Y <= At->Y + 2 && !Mixed; ++Y)
                {
                    const auto* C = Data.Cell(X, Y);
                    if (!C || Data.Ground(C->Px, C->Py) != C) continue;
                    const auto Tiles = InspectPlot(Data, Game.View(), 0, I, X, Y);
                    const auto Overlap = std::count_if(Tiles.begin(), Tiles.end(), [](const auto& T) {
                        return T.Reason == "與其他建築重疊";
                    });
                    const auto Clear = std::count_if(Tiles.begin(), Tiles.end(), [](const auto& T) {
                        return T.Reason.empty();
                    });
                    if (!Overlap || !Clear || std::size_t(Overlap + Clear) != Tiles.size()) continue;
                    Game.Move(C->Px - Game.Screen().CameraX, C->Py - Game.Screen().CameraY);
                    Mixed = !Game.Screen().ValidPlot && Game.Screen().CellX == X && Game.Screen().CellY == Y;
                }
            Require(Mixed, "partially blocked placement preview");
            Save("42-overlap");
            Click(300, 230, true);
            Require(Game.Screen().Placing < 0 && Progress() == 54 && !Game.Screen().HintUntil, "keep order on cancel");
            Game.KeyPress(K::Q);
            Require(Game.Screen().Placing == I, "Q must restore the paid building");
            Game.KeyPress(K::Escape);
        }
        int PX = -1, PY = -1;
        for (const auto& C : Data.Cells)
        {
            const int X = C.Px - Game.Screen().CameraX, Y = C.Py - Game.Screen().CameraY;
            if (X < 80 || X > 550 || Y < 124 || Y > 465 || !Game.View().Known(Data, C) ||
                !CanPlace(Data, Game.View(), 0, I, C.X, C.Y))
                continue;
            if (Data.Ground(C.Px, C.Py) != &C) continue;
            if (PX < 0 || std::hypot(X - 365, Y - 316) < std::hypot(PX - 365, PY - 316))
            {
                PX = X;
                PY = Y;
            }
        }
        Require(PX >= 0, "visible site " + Id);
        // Tech changes during construction can reorder the sidebar. Operate
        // the ready button at its current location, as a player would.
        const auto ReadyIcon = Button(B::Produce, I);
        Game.Down(ReadyIcon.X + 11, ReadyIcon.Y + 12);
        if (!Drag)
        {
            Game.Up(ReadyIcon.X + 11, ReadyIcon.Y + 12);
            Game.Down(PX + 8, PY + 5);
        }
        Game.Move(PX, PY);
        Require(Game.Screen().Placing == I && Game.Screen().ValidPlot,
                "placement mode " + Id + " on frame " + std::to_string(Game.View().Frame) + " placing=" +
                    std::to_string(Game.Screen().Placing) + " site=" + std::to_string(Game.Screen().ValidPlot));
        if (Id == "CAPOWR")
        {
            Save("04-power-plot");
            std::puts("PASS building hints: 500ms cutoff, blocked foundation, retained order and drag retry.");
        }
        const int Paid = Cash();
        Game.Up(PX, PY);
        Game.Tick(1);
        Require(Has(0, Id) && Progress() == -1, "place " + Id);
        if (TestCancel) Require(Cash() == Paid, "no extra debit");
        Game.Tick(R.BuildUp / 2);
        if (Id == "CAPOWR") Save("04-raising");
        if (Id == "CAHAND")
        {
            Game.KeyPress(K::E);
            Require(!Game.Screen().HasProduction[2], "infantry before barracks animation ends");
        }
        Game.Tick(R.BuildUp - R.BuildUp / 2);
        Require(Game.View().Houses[0].Tech.contains(Id), "online " + Id);
    };
    Save("01-menu");
    VerifyInput(Game, Capture);
    Hit(B::Menu);
    Start(7);
    Require(Game.View().Houses[0].Constructed == 0, "deployment counted as production");
    Construct("CAPOWR", true, true);
    Require(Game.View().Houses[0].Capacity == Data.Rule("CAPOWR").Power, "power");
    Construct("CAREFN", false, false);
    Require(Has(0, "CHAR"), "free miner");
    Require(Game.View().Houses[0].Constructed == 2, "gift or cancelled order counted as construction");
    Game.KeyPress(K::E);
    Require(!Game.Screen().HasProduction[2], "refinery alone must not unlock infantry");
    Save("04-before-barracks");
    Construct("CAHAND", false, true);
    Require(Game.Screen().Tab == 2 && Game.Screen().HasProduction[2], "live infantry unlock on completion");
    Save("04-barracks-unlocked");
    Game.KeyPress(K::E);
    Hit(B::Produce, Type("PLA"));
    Hit(B::Produce, Type("PLA"));
    const auto Units = [&](const std::string& Id) {
        return std::count_if(Game.View().Actors.begin(), Game.View().Actors.end(),
                             [&](const FActor& A) { return A.Team == 0 && Data.Rules[A.Type].Id == Id; });
    };
    const auto Troops = Units("PLA");
    Game.Tick(Data.Rule("PLA").Steps * 2 + 2);
    Require(Units("PLA") == Troops + 2 && Game.View().Houses[0].Queues[2].empty(), "two infantry");
    Game.Move(50, 410);
    Save("05-base");
    Game.KeyPress(K::Pause);
    const int Frame = Game.View().Frame;
    Game.Tick(90);
    Require(Game.View().Frame == Frame && Game.Screen().Page == EPage::Pause, "pause");
    Hit(B::Preferences);
    Hit(B::Setting, 3);
    Require(!Game.Screen().Lines, "disable command lines");
    Hit(B::Setting, 3);
    Require(Game.Screen().Lines, "enable command lines");
    Save("05-controls");
    Hit(B::Keyboard);
    Hit(B::KeySlot, 8);
    Game.KeyPress(K::T);
    Save("43-hotkeys");
    Game.KeyPress(K::Escape);
    Require(Game.Screen().Keys.Key(8) == 'Z', "unconfirmed key swap");
    const auto SpeedBtn = Button(B::Setting, 7);
    const int OldSpeed = Game.Screen().Speed;
    for (int I = 0; I <= 6; ++I)
    {
        constexpr int Rates[] = {8, 10, 15, 20, 30, 45, 90};
        Click(SpeedBtn.X + 114 + I * 21, SpeedBtn.Y + 16);
        Require(Game.Screen().TicksPerSecond() == Rates[I], "seven game speeds");
    }
    Click(SpeedBtn.X + 114 + 21 * OldSpeed, SpeedBtn.Y + 16);
    Game.KeyPress(K::Escape);
    Require(Game.Screen().Page == EPage::Pause && !Game.Screen().Adjusting, "controls back");
    Game.KeyPress(K::Escape);
    Construct("CAWEAP", false, false);
    const auto Tanks = Units("LTNK");
    Game.KeyPress(K::R);
    Hit(B::Produce, Type("LTNK"));
    Game.Tick(Data.Rule("LTNK").Steps + 1);
    Require(Units("LTNK") == Tanks + 1, "tank rollout");
    const auto& Delivered = Game.View().Actors;
    const auto Vehicle = std::find_if(Delivered.begin(), Delivered.end(), [&](const auto& A) {
        return !A.Team && A.Type == Type("LTNK") && A.Egress.Track;
    });
    Require(Vehicle != Delivered.end(), "tank should wait inside the plant");
    const int TankId = Vehicle->Serial, PlantId = Vehicle->Egress.Plant;
    const auto* Factory = Actor(Game.View(), PlantId);
    Require(Factory && Factory->Bay.Vehicle == TankId && Factory->Bay.Phase == 0, "closed door before first poll");
    Game.Move(50, 410);
    Save("06-factory");
    std::printf("China: frame=%d cash=%d income=%d actors=%zu\n", Game.View().Frame, Cash(),
                Game.View().Houses[0].Income, Game.View().Actors.size());
    Require(Game.View().Houses[0].Income > 0, "ore delivered");
    Require(Game.View().Houses[0].OrePoints > 0 && Game.View().Houses[0].Constructed == 7,
            "ore and delivered production totals");
    if (LongTest)
    {
        for (int I = 0; I < 20; ++I)
            Hit(B::Produce, Type("LTNK"));
        Game.KeyPress(K::E);
        for (int I = 0; I < 16; ++I)
            Hit(B::Produce, Type("PLA"));
        const auto Attack = [&]() {
            const FCell* Goal = &EnemySite();
            for (const auto& A : Game.View().Actors)
            {
                if (A.Team != 1 || !Game.View().Visible(Data, A) || !Data.Rules[A.Type].Building ||
                    Data.Rules[A.Type].Wall)
                    continue;
                Goal = Data.Cell(int(A.X), int(A.Y));
                break;
            }
            Game.KeyPress(K::P);
            Game.KeyPress(K::P); // expand the on-screen selection to the whole army
            if (Game.Screen().Selected.empty()) return;
            Game.KeyPress(K::A);
            Require(Game.Screen().Assault, "attack move");
            Game.Pan(Goal->Px - 316 - Game.Screen().CameraX, Goal->Py - 260 - Game.Screen().CameraY);
            Click(Goal->Px - Game.Screen().CameraX, Goal->Py - Game.Screen().CameraY);
            Require(!Game.Screen().Assault, "attack move accepted");
        };
        for (int I = 0; I < 200 && Game.View().Winner < 0; ++I)
        {
            if (I >= 15 && I % 2 == 1) Attack();
            if (!I)
            {
                // Observe the first production cycle without delaying subsequent orders.
                int Open = 0, Rail = 0, Clear = 0, Close = 0;
                const int Delivery = Game.View().Frame;
                const int OldX = Game.Screen().CameraX, OldY = Game.Screen().CameraY;
                const auto* F = Actor(Game.View(), PlantId);
                const auto* Site = Data.Cell(int(F->X), int(F->Y));
                Game.Pan(Site->Px - 306 - OldX, Site->Py - 254 - OldY);
                Save("37-bay-closed");
                for (int Age = 1; Age <= 180; ++Age)
                {
                    Game.Tick();
                    const auto* Plant = Actor(Game.View(), PlantId);
                    const auto* Tank = Actor(Game.View(), TankId);
                    Require(Plant && Tank, "factory cycle interrupted");
                    if (!Open && Plant->Bay.Phase > 0)
                    {
                        Open = Age;
                        Save("38-bay-open");
                    }
                    if (!Rail && Tank->Egress.Track && Tank->Egress.Index >= 50)
                    {
                        Require(Plant->Bay.Phase == 3 && Tank->Moving, "drive before door ready");
                        Rail = Age;
                        Save("39-bay-drive");
                    }
                    if (!Clear && !Tank->Egress.Plant)
                    {
                        Clear = Age;
                        Save("40-bay-clear");
                    }
                    if (!Close && !Plant->Bay.Vehicle) Close = Age;
                }
                Game.Pan(OldX - Game.Screen().CameraX, OldY - Game.Screen().CameraY);
                Require(Open == 1 && Rail >= Open + 39 && Clear > Rail && Close >= Rail + 39, "factory cycle timing");
                std::printf("PASS factory cycle: delivery %d, open +%d, rail +%d, parked +%d, closed +%d.\n",
                            Delivery, Open, Rail, Clear, Close);
            }
            else Game.Tick(180);
            if (I == 34) Save("07-attack");
        }
        const auto Report = [&]() {
            const auto& Result = Game.View();
            std::printf("Long match: winner=%d frame=%d time=%s\n", Result.Winner, Result.Frame,
                        MatchDuration(Result.Frame).c_str());
            for (const int I : ScoreOrder(Result))
            {
                const auto& H = Result.Houses[I];
                std::printf("Team %d: kills=%d losses=%d constructed=%d combat=%d ore=%lld score=%d\n",
                            I, H.Kills, H.Losses, H.Constructed, H.KillPoints, static_cast<long long>(H.OrePoints), H.Score);
                Require(H.Score >= H.KillPoints + H.OrePoints, "score below base");
                if (H.DefeatFrame) Require(H.Score == H.KillPoints + H.OrePoints, "defeated side got a bonus");
            }
        };
        Require(Game.View().Winner == 0, "player win with mixed attack");
        Require(Game.View().Houses[0].Kills > 0 && Game.View().Houses[1].Losses >= Game.View().Houses[0].Kills,
                "combat totals missing");
        Save("08-result");
        Click(42, 36);
        Require(Game.Screen().Page == EPage::Results, "click to see victory scores");
        Report();
        Save("34-victory-score");
        Hit(B::Continue);
        Require(Game.Screen().Page == EPage::Setup, "continue to skirmish setup");
        Start(0);
        Game.Tick(22000);
        std::printf("Idle base: winner=%d frame=%d\n", Game.View().Winner, Game.View().Frame);
        Require(Game.View().Winner == 1, "AI must be able to finish an undefended match");
        Save("09-defeat");
        Game.KeyPress(K::Escape);
        Require(Game.Screen().Page == EPage::Results, "escape to see defeat scores");
        Report();
        Save("35-defeat-score");
        Game.KeyPress(K::Enter);
        Require(Game.Screen().Page == EPage::Setup, "continue by keyboard");
        Start(8);
        const int Before = Game.View().Frame;
        Require(!Game.Screen().Selected.empty(), "deployed base selection");
        Game.KeyPress(K::Escape);
        Require(Game.Screen().Page == EPage::Battle && Game.Screen().Selected.empty(), "escape clears selection");
        Game.KeyPress(K::Escape);
        Hit(B::Surrender);
        Require(Game.Screen().ConfirmSurrender, "no surrender confirmation");
        Save("36-surrender");
        Hit(B::CancelSurrender);
        Require(!Game.Screen().ConfirmSurrender && Game.Screen().Page == EPage::Pause, "cancel surrender");
        Hit(B::Surrender);
        Game.KeyPress(K::Escape);
        Require(!Game.Screen().ConfirmSurrender && Game.Screen().Page == EPage::Pause, "escape confirmation");
        Hit(B::Resume);
        Game.Tick();
        Require(SurrenderAvailable(Game.View()) && Game.View().Frame == Before + 1, "cancel changed match");
        Game.KeyPress(K::Escape);
        Hit(B::Surrender);
        Hit(B::Surrender);
        Require(Game.Screen().Page == EPage::Battle && !Game.View().Houses[0].DefeatFrame, "instant surrender");
        Game.Tick();
        Require(Game.View().Houses[0].DefeatFrame == Before + 2 && !SurrenderAvailable(Game.View()),
                "surrender did not retire the player");
        Game.KeyPress(K::Escape);
        const auto& Buttons = Game.Screen().Buttons;
        Require(std::none_of(Buttons.begin(), Buttons.end(), [](const auto& Item) {
            return Item.Action == B::Surrender;
        }), "repeat surrender offered");
        Hit(B::Resume);
        Game.Tick(Data.SavourDelay - 1);
        Require(Game.View().Winner < 0, "surrender delay cut short");
        Game.Tick();
        Require(Game.View().Winner == 1 && Game.View().Houses[0].Losses > 0 &&
                Game.View().Houses[1].Kills == 0, "surrender awarded combat kills");
        Game.KeyPress(K::Enter);
        Require(Game.Screen().Page == EPage::Results, "enter to see surrender scores");
        Game.KeyPress(K::Escape);
        Require(Game.Screen().Page == EPage::Setup, "escape from score table");
        std::printf("PASS result controls: win, loss, cancel twice, surrender frame %d, end frame %d.\n",
                    Before + 2, Before + 2 + Data.SavourDelay);
        Start(7, 10);
        // A move order crosses the shroud without stopping at the first defender.
        const auto& Scout = EnemySite();
        Game.KeyPress(K::P);
        Game.Pan(Scout.Px - 316 - Game.Screen().CameraX, Scout.Py - 260 - Game.Screen().CameraY);
        Click(Scout.Px - Game.Screen().CameraX, Scout.Py - Game.Screen().CameraY);
        for (int I = 0; I < 40 && !Game.View().Known(Data, Scout); ++I)
            Game.Tick(90);
        Require(Game.View().Known(Data, Scout), "scouting reveals the other base");
        std::printf("PASS scout: frame=%d\n", Game.View().Frame);
        Game.KeyPress(K::Pause);
        Hit(B::Menu);
        Start(7, 10);
        Game.KeyPress(K::P);
        Require(!Game.Screen().Selected.empty(), "select army");
        Hit(B::Command, 0);
        Game.Move(56, 581);
        Game.AdvanceUI(.52);
        Save("44-team");
        Hit(B::Command, 9);
        Click(389, 410);
        Click(276, 421);
        Game.Move(324, 585);
        Save("45-button-plan");
        Game.KeyPress(K::Escape);
        Click(500, 385);
        Game.Tick(5);
        Game.Move(465, 380);
        Game.AdvanceUI(.1);
        Require(Game.Screen().CursorIcon >= 31 && Game.Screen().CursorIcon <= 41 &&
                !Game.View().PlayerOrders.empty() && Game.Screen().PingUntil > Game.View().Frame, "move feedback");
        Save("10-orders");
        FInputFrame Modifier;
        Modifier.KeysDown.set(unsigned(K::Z));
        Modifier.Events.push_back({.Type = HAL::EWindowEvent::KeyDown, .Key = K::Z});
        Game.Handle(Modifier);
        Click(389, 410);
        Click(276, 421);
        Click(205, 347);
        Click(389, 410);
        Require(Game.Screen().Route.Points.size() == 3 && Game.Screen().Route.Loop == 0 &&
                    Game.View().Waypoints.empty(), "edit a patrol before dispatch");
        Save("10-patrol");
        FInputFrame Released;
        Released.Events.push_back({.Type = HAL::EWindowEvent::KeyUp, .Key = K::Z});
        Game.Handle(Released);
        Game.Tick();
        Require(!Game.View().Waypoints.empty() && !Game.Screen().Route.Active(), "queue additional destinations");
        Save("11-route");
        Hit(B::Command, 6);
        Game.Tick();
        Require(std::any_of(Game.View().PlayerOrders.begin(), Game.View().PlayerOrders.end(),
                            [](const auto& Pair) { return Pair.second.Guard; }), "guard");
        Game.KeyPress(K::X);
        Game.Tick();
        Require(!Game.View().PlayerOrders.empty(), "scatter");
        Game.KeyPress(K::S);
        Game.Tick();
        Require(Game.View().PlayerOrders.empty() && Game.View().Waypoints.empty(), "stop");
        Game.KeyPress(K::A);
        Require(Game.Screen().Assault, "attack move hotkey");
        Game.KeyPress(K::S);
        std::puts("PASS loading, right drag, command strip, move cursor, guides, guard, scatter, stop.");
    }
    for (int Country : {0, 8})
    {
        if (Game.View().Winner < 0)
        {
            Game.KeyPress(K::Pause);
            Hit(B::Menu);
        }
        else
        {
            Hit(B::Results);
            Hit(B::Continue);
        }
        Start(Country);
        const auto& Faction = Data.Factions[FactionIndex(Country)];
        Construct(Faction.Power, true, Country == 8);
        Require(Game.View().Houses[0].Capacity == Data.Rule(Faction.Power).Power, "faction power");
        if (LongTest && Country == 0)
        {
            // No synthetic units or extra cash. Exercise the ordinary player
            // path from the lobby through both technology gates to delivery.
            const int Spy = Type("SPY");
            Construct("GAREFN", false, false);
            Construct("GAPILE", false, false);
            const auto Listed = [&] {
                const auto List = ProductionList(Data, Game.View(), Game.Screen().Options, 0, 2);
                return std::find(List.begin(), List.end(), Spy) != List.end();
            };
            Require(!Listed(), "spy available without battle lab");
            Construct("GAWEAP", false, false);
            Construct("GAPOWR", false, false);
            Construct("AMRADR", false, false);
            // Launch transport production before the lab. The vehicle
            // queue and the construction yard can work in parallel.
            Game.KeyPress(K::R);
            Hit(B::Produce, Type("SHAD"));
            Construct("GATECH", false, false);
            Require(Listed(), "spy missing after battle lab");
            Game.KeyPress(K::E);
            Hit(B::Produce, Spy);
            for (int I = 0; I < 60 && !Units("SPY") && Game.View().Winner < 0; ++I) Game.Tick(45);
            Require(Units("SPY") == 1, "spy not delivered");
            Game.Move(50, 410);
            Save("15-spy");
            std::printf("PASS spy production: lobby, MCV, Allied tech chain, infantry tab, rollout frame=%d.\n",
                        Game.View().Frame);
            Construct("GASPYSAT", false, false);
            const auto& Scene = Game.View();
            Require(Scene.Revealed, "powered satellite did not reveal infantry");
            const auto& Camera = Game.Screen();
            const auto AgentIt = std::find_if(Scene.Actors.begin(), Scene.Actors.end(), [&](const FActor& A) {
                return A.Team == 0 && A.Type == Spy;
            });
            Require(AgentIt != Scene.Actors.end(), "lost spy while building satellite");
            const int Agent = AgentIt->Serial;
            const auto Aim = [&](const FActor& A) {
                auto Point = Project(Data, Camera, A.X, A.Y);
                Game.Pan(Point.X - 310, Point.Y - 260);
                Point = Project(Data, Camera, A.X, A.Y);
                const auto& Rule = Data.Rules[A.Type];
                Click(Point.X, Point.Y - (Rule.Building ? 0 : Rule.Air ? 52 : 8));
            };
            Aim(*Actor(Scene, Agent));
            Require(Camera.Selected == std::vector<int>{Agent}, "spy selection");
            // Disguise prevents targeting, but does not stop a tank on the
            // road from crushing infantry. Test recall before changing route.
            const auto FindVisible = [&](bool Infantry) {
                const auto Target = std::find_if(Scene.Actors.begin(), Scene.Actors.end(), [&](const FActor& A) {
                    const auto& R = Data.Rules[A.Type];
                    return A.Team == 1 && Scene.Visible(Data, A) &&
                           (Infantry ? R.Foot : R.Id == "NAREFN" && !A.Build);
                });
                Require(Target != Scene.Actors.end(), "visible infiltration target");
                return *Target;
            };
            const auto Infantry = FindVisible(true);
            Aim(Infantry);
            Game.Tick();
            const auto* Disguised = Actor(Scene, Agent);
            Require(Disguised && Disguised->DisguiseType == Infantry.Type && Disguised->DisguiseTeam == 1 &&
                    !Scene.Detected(Data, *Disguised, 1), "copy visible infantry uniform");
            const auto Site = FindVisible(false);
            Aim(Site);
            Game.Tick();
            Require(Scene.PlayerOrders.contains(Agent) && Scene.PlayerOrders.at(Agent).Infiltrate &&
                    Scene.PlayerOrders.at(Agent).Target == Site.Serial, "refinery dispatch");
            Save("16-infiltrate");
            Game.Tick(180);
            const auto* Moving = Actor(Scene, Agent);
            Require(Moving && Moving->Moving && !Scene.Detected(Data, *Moving, 1) &&
                    Scene.PlayerOrders.at(Agent).Infiltrate, "disguised approach");
            const auto Point = Project(Data, Camera, Moving->X, Moving->Y);
            Game.Pan(Point.X - 310, Point.Y - 260);
            Save("17-disguise");
            Game.KeyPress(K::S);
            Game.Tick();
            Require(!Scene.PlayerOrders.contains(Agent) && Actor(Scene, Agent), "stop before infiltration");
            std::puts("PASS spy dispatch: powered satellite, disguise, enemy refinery, 180 moving ticks and recall.");

            // Fly the same spy across the river, avoiding the bridge shared
            // with incoming tanks. All orders still go through the local UI.
            for (int I = 0; I < 60 && !Units("SHAD") && Scene.Winner < 0; ++I) Game.Tick(45);
            const auto Helicopter = std::find_if(Scene.Actors.begin(), Scene.Actors.end(), [&](const auto& A) {
                return !A.Team && Data.Rules[A.Type].Id == "SHAD";
            });
            Require(Helicopter != Scene.Actors.end(), "Nighthawk ready");
            Require(Actor(Scene, Agent) != nullptr, "spy survived until boarding");
            const int Flight = Helicopter->Serial;
            const auto Select = [&](int Serial) {
                for (std::size_t I = 0; I < Scene.Actors.size() && Camera.Selected != std::vector<int>{Serial}; ++I)
                    Game.KeyPress(K::N);
                Require(Camera.Selected == std::vector<int>{Serial}, "cycle to friendly unit");
            };
            Select(Agent);
            const auto FlightPoint = Project(Data, Camera, Helicopter->X, Helicopter->Y);
            Game.Pan(FlightPoint.X - 310, FlightPoint.Y - 260);
            const auto FlightIcon = Project(Data, Camera, Helicopter->X, Helicopter->Y);
            Click(FlightIcon.X, FlightIcon.Y - 52);
            Game.Tick();
            for (int I = 0; I < 90 && Actor(Scene, Agent) && Scene.Winner < 0; ++I) Game.Tick(10);
            const auto* Carrier = Actor(Scene, Flight);
            Require(Carrier && Carrier->Passengers.size() == 1 && Carrier->Passengers[0] == Agent &&
                        !Actor(Scene, Agent), "spy boarded Nighthawk");
            Select(Flight);
            Save("18-spy-airlift");

            // Choose a vacant landing site beside the refinery, with room to
            // disembark and away from the enemy's visible ground vehicles.
            const FCell* Landing = nullptr;
            double Best = -1;
            for (const auto& C : Data.Cells)
            {
                const double Range = std::hypot(C.X - Site.X, C.Y - Site.Y);
                if (!C.Inside || !C.Walk || C.Water || Range < 4 || Range > 6 || Data.Ground(C.Px, C.Py) != &C)
                    continue;
                double Space = 7;
                for (const auto& B : Scene.Actors)
                    if (Scene.Visible(Data, B))
                        Space = std::min(Space, std::hypot(double(C.X) - B.X, double(C.Y) - B.Y) -
                                                     Data.Rules[B.Type].Radius);
                if (Space > Best)
                {
                    Landing = &C;
                    Best = Space;
                }
            }
            Require(Landing && Best > 1, "open landing zone");
            Game.Pan(Landing->Px - Camera.CameraX - 310, Landing->Py - Camera.CameraY - 260);
            Click(Landing->Px - Camera.CameraX, Landing->Py - Camera.CameraY);
            Game.Tick();
            for (int I = 0; I < 650 && Scene.PlayerOrders.contains(Flight) && Scene.Winner < 0; ++I) Game.Tick();
            Carrier = Actor(Scene, Flight);
            Require(Carrier && std::hypot(Carrier->X - Landing->X, Carrier->Y - Landing->Y) < .2f,
                    "Nighthawk landed by refinery");
            Game.KeyPress(K::D);
            Game.Tick();
            const auto* Landed = Actor(Scene, Agent);
            Require(Landed && Landed->DisguiseType == Infantry.Type && Landed->DisguiseTeam == 1 &&
                        !Scene.Detected(Data, *Landed, 1), "spy kept disguise during airlift");
            Select(Agent);
            Aim(Site);
            Game.Tick();
            Require(Scene.PlayerOrders.contains(Agent) && Scene.PlayerOrders.at(Agent).Infiltrate &&
                        Scene.PlayerOrders.at(Agent).Target == Site.Serial, "final refinery approach");
            Save("19-spy-approach");
            const int Before = Cash() - Scene.Houses[0].Income;
            for (int I = 0; I < 480 && Actor(Scene, Agent) && Scene.Winner < 0; ++I) Game.Tick();
            const int Stolen = Cash() - Scene.Houses[0].Income - Before;
            Require(!Actor(Scene, Agent) && !Scene.PlayerOrders.contains(Agent) && Actor(Scene, Site.Serial) &&
                        Actor(Scene, Site.Serial)->Team == 1 && Stolen > 0 &&
                        Scene.Message == "獲得資金 $" + std::to_string(Stolen),
                    "refinery infiltration, net credits=" + std::to_string(Stolen) + " " + Scene.Message);
            Save("20-spy-success");
            std::printf("PASS spy infiltration: airlift, disguise retained, refinery transfer=$%d frame=%d.\n",
                        Stolen, Scene.Frame);
        }
    }
    if (LongTest)
    {
        Game.KeyPress(K::Pause);
        Hit(B::Menu);
        Hit(B::Solo);
        Hit(B::Skirmish);
        Hit(B::OpenMaps);
        Hit(B::MapPage, 1);
        Require(Game.Screen().MapFirst == 13, "page through battlefields");
        Hit(B::MapPage);
        Hit(B::SelectMap, 1);
        Save("12-maps");
        Hit(B::ConfirmMap);
        Require(Game.Screen().Options.MapIndex == 1, "choose a battlefield");
        Hit(B::Start);
        Game.AdvanceUI(BriefingSeconds);
        Require(Data.LoadedMapIndex == 1, "switch terrain");
        Game.Tick(4);
        Save("13-islands");
        const auto Base = Home();
        auto* Point = Data.Cell(int(Base.X), int(Base.Y));
        Require(Point != nullptr, "island base location");
        Click(Point->Px - Game.Screen().CameraX, Point->Py - Game.Screen().CameraY - 9);
        Game.KeyPress(K::D);
        Game.Tick(54);
        Require(Has(0, "NACNST"), "island deployment");
        Game.KeyPress(K::D);
        Game.Tick();
        Require(Has(0, Data.Factions[2].Mcv), "fold yard on alternate terrain");
        Game.KeyPress(K::Pause);
        Hit(B::Menu);
        Hit(B::Solo);
        Hit(B::Skirmish);
        Hit(B::OpenMaps);
        Hit(B::SelectMap, 0);
        Hit(B::ConfirmMap);
        Hit(B::Start);
        Game.AdvanceUI(BriefingSeconds);
        Require(Data.LoadedMapIndex == 0, "restore default terrain");
        Save("14-restored");
        std::puts("PASS switch and restore terrain through menu, deployment and packing.");

        Game.KeyPress(K::Pause);
        Hit(B::Menu);
        Start(0, 10);
        const auto& Scene = Game.View();
        const auto& Camera = Game.Screen();
        const int Mobile = Type("MTNK"), Fixed = Type("DMTK");
        const auto Find = std::find_if(Scene.Actors.begin(), Scene.Actors.end(), [&](const FActor& A) {
            return !A.Team && A.Type == Mobile &&
                   CanPlace(Data, Scene, 0, Fixed, int(std::round(A.X)), int(std::round(A.Y)), A.Serial);
        });
        Require(Find != Scene.Actors.end(), "deployable tank at start");
        const int Serial = Find->Serial;
        auto Center = Project(Data, Camera, Find->X, Find->Y);
        Game.Pan(Center.X - 316, Center.Y - 264);
        Center = Project(Data, Camera, Find->X, Find->Y);
        Click(Center.X, Center.Y - 8);
        const auto Selected = [&](int Kind) {
            const auto* A = Actor(Scene, Serial);
            return A && A->Type == Kind && Camera.Selected == std::vector<int>{Serial};
        };
        Require(Selected(Mobile), "select starting tank");
        Game.KeyPress(K::D);
        Game.Move(520, 370);
        const int Mid = Data.Rule("DMTK").BuildUp / 2;
        Game.Tick(Mid);
        Require(Selected(Fixed) && Actor(Scene, Serial)->Build > 0, "deployed tank in progress");
        Save("21-deploying");
        Game.Tick(Data.Rule("DMTK").BuildUp - Mid);
        Require(Selected(Fixed) && !Actor(Scene, Serial)->Build, "tank is a working emplacement");
        Save("22-deployed");
        Game.KeyPress(K::D);
        Game.Tick();
        Require(Selected(Mobile), "tank mobile again");
        Save("23-mobile");
        std::puts("PASS tank controls: opening force, stationary conversion and repack, selection retained.");

        Game.KeyPress(K::Pause);
        Hit(B::Menu);
        Hit(B::Solo);
        Hit(B::Skirmish);
        Hit(B::OpenMaps);
        const int LastMap = int(Data.Maps.size()) - 1;
        Game.KeyPress(K::End);
        Game.KeyPress(K::Down);
        Require(Game.Screen().MapChoice == LastMap && Game.Screen().MapFirst == LastMap - 12,
                "last battlefield in view");
        Game.KeyPress(K::PageUp);
        Require(Game.Screen().MapChoice == LastMap - 12, "previous keyboard page");
        Game.KeyPress(K::Home);
        Game.KeyPress(K::Up);
        Require(!Game.Screen().MapChoice && !Game.Screen().MapFirst, "first battlefield");
        Game.KeyPress(K::PageDown);
        Game.KeyPress(K::Down);
        Require(Game.Screen().MapChoice == 13 && Game.Screen().MapFirst == 1, "scroll past visible list");
        Game.KeyPress(K::Escape);
        Require(Game.Screen().Page == EPage::Setup && !Game.Screen().Options.MapIndex, "cancel map preview");
        Hit(B::OpenMaps);
        Game.KeyPress(K::End);
        Save("24-map-list");
        Game.KeyPress(K::Enter);
        Require(Game.Screen().Options.MapIndex == LastMap, "confirm last map");
        Hit(B::OpenMaps);
        Hit(B::SelectMap, LastMap);
        Game.AdvanceUI(.5);
        Hit(B::SelectMap, LastMap);
        Require(Game.Screen().Page == EPage::Maps, "two clicks separated in time");
        Hit(B::SelectMap, LastMap);
        Require(Game.Screen().Page == EPage::Setup, "double click confirms map");
        for (int I = 0; I < 3 && Game.Screen().Options.Level != 3; ++I) Hit(B::Difficulty);
        Click(400, 332);
        Hit(B::Start);
        Game.AdvanceUI(BriefingSeconds);
        Require(Data.LoadedMapIndex == LastMap && Game.Screen().Page == EPage::Battle && Cash() == 5000 &&
                    Game.View().Houses[1].Cash == 25000, "hard AI starting credits on last map");
        Save("25-custom-start");
        std::printf("PASS map chooser: arrows, page, home/end, cancel, enter, double click, %s, cash 5000/25000.\n",
                    Data.Maps[LastMap].Code.c_str());

        Game.KeyPress(K::Pause);
        Hit(B::Menu);
        Hit(B::Solo);
        Hit(B::Skirmish);
        Hit(B::OpenMaps);
        Game.KeyPress(K::Home);
        for (int I = 0; I < LastMap && Data.Maps[Game.Screen().MapChoice].Code != "ARENA"; ++I)
            Game.KeyPress(K::Down);
        Require(Data.Maps[Game.Screen().MapChoice].Code == "ARENA", "urban map listed");
        Save("26-arena-list");
        Game.KeyPress(K::Enter);
        Hit(B::Start);
        Game.AdvanceUI(BriefingSeconds);
        Require(Data.Maps.at(Data.LoadedMapIndex).Code == "ARENA", "open urban battlefield");
        const auto& StartCell = Home();
        const FCell* Hospital = nullptr;
        float Nearest = 1e6f;
        for (const auto& Site : Game.View().Actors)
        {
            if (Site.Team >= 0 || !Data.Rules[Site.Type].Hospital) continue;
            const float D = std::hypot(StartCell.X - Site.X, StartCell.Y - Site.Y);
            if (D >= Nearest) continue;
            Nearest = D;
            Hospital = Data.Cell(int(Site.X), int(Site.Y));
        }
        Require(Hospital != nullptr, "missing hospital in ARENA");
        Game.KeyPress(K::P);
        Game.Pan(Hospital->Px - 316 - Game.Screen().CameraX, Hospital->Py - 275 - Game.Screen().CameraY);
        Click(Hospital->Px - Game.Screen().CameraX, Hospital->Py - Game.Screen().CameraY);
        for (int I = 0; I < 80 && !Game.View().Known(Data, *Hospital); ++I) Game.Tick(48);
        Require(Game.View().Known(Data, *Hospital), "reveal a new urban hospital through player orders");
        Game.Tick(45);
        Save("27-arena-scout");
        std::printf("PASS urban scout: ARENA, hospital at %d,%d revealed by frame %d.\n",
                    Hospital->X, Hospital->Y, Game.View().Frame);
    }
    std::puts("PASS menu/settings, 3 factions, Lua opponent, hold/refund, invalid retry, drag & click placement, "
              "ore, queues and pause.");
}
} // namespace Maho::Skirmish
