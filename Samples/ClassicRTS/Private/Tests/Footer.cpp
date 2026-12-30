#include "Tests/Smoke.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyFooter(const FCatalog& Data)
{
    using B = EButton;
    using E = HAL::EWindowEvent;
    using K = HAL::EKey;
    using M = HAL::EMouseButton;
    using IDs = std::vector<int>;
    constexpr FPoint First{58, 584}, Second{110, 584}, Type{162, 584}, Deploy{214, 584}, Guard{266, 584},
        Plan{318, 584}, Fold{17, 584}, Expand{589, 584};
    constexpr std::array Icons{0, 1, 3, 4, 6, 9};
    FCatalog Land = Data;
    // Replay the two reference sessions using their seeds, button centers
    // and destination cells. Native transformations keep the original serial.
    for (const bool US : {false, true})
    {
        FController Game(Land, R"lua(
            Maho.GameplayFeature {
                Name="Observer", Order=10, Before={"Battle"},
                OnFixedTick=function(ctx) end
            }
        )lua");
        Game.S.Options = {.Country = US ? 0 : 7, .Enemy = 0, .Units = 10, .Seed = US ? 210859u : 534562750u};
        Game.Activate({B::Start});
        Game.AdvanceUI(BriefingSeconds);
        Game.Tick(11);
        const auto& S = Game.Screen();
        const auto& V = Game.View();
        const auto Check = [&](bool Ok, const char* What) {
            if (!Ok) throw std::runtime_error(std::string(US ? "footer US " : "footer CN ") +
                                              std::to_string(V.Frame) + ": " + What);
        };
        const auto Unit = [&](int Id) -> const FActor& {
            const auto* A = Actor(V, Id);
            Check(A && !A->Team, "missing player unit");
            return *A;
        };
        const auto History = [&] { return Game.Session->Orders().size(); };
        const auto Camera = [&] { return std::pair{S.CameraX, S.CameraY}; };
        FInputFrame Input{};
        const auto Flush = [&] {
            Game.Handle(Input, 0);
            Input.Events.clear();
        };
        const auto KeyEdge = [&](K Key, bool Down) {
            Input.KeysDown.set(unsigned(Key), Down);
            Input.Events.push_back({.Type = Down ? E::KeyDown : E::KeyUp, .Key = Key});
            Flush();
        };
        const auto Tap = [&](K Key) {
            KeyEdge(Key, true);
            KeyEdge(Key, false);
        };
        const auto Mouse = [&](E Event, FPoint P, M Button = M::Left) {
            Input.Events.push_back({.Type = Event, .X = double(P.X), .Y = double(P.Y), .Button = Button});
            Flush();
        };
        const auto Click = [&](FPoint P, M Button = M::Left, K Modifier = K::Unknown) {
            Mouse(E::MouseMove, P);
            Mouse(E::MouseDown, P, Button);
            if (Modifier != K::Unknown) KeyEdge(Modifier, true);
            Mouse(E::MouseUp, P, Button);
            if (Modifier != K::Unknown) KeyEdge(Modifier, false);
        };
        const auto Select = [&](int Id) {
            Click({308, 266}, M::Right);
            const auto& A = Unit(Id);
            auto P = Project(Land, S, A.X, A.Y);
            P.Y -= 8;
            Click(P);
            Check(S.Selected == IDs{Id}, "select by field click");
        };
        const auto Tile = [&](FPoint Cell) {
            return Project(Land, S, float(Cell.X), float(Cell.Y));
        };
        const auto Strip = [&](bool Folded) {
            Check(S.BarFolded == Folded, "fold state");
            const int Cap = Folded ? 576 : 4;
            for (int X = 0; X < FieldWidth; ++X)
            {
                const int I = (X - 32) / 52;
                const auto* Hit = S.Hit(X, 584);
                if (X >= Cap && X < Cap + 28)
                    Check(Hit && Hit->Action == B::FoldBar && Hit->W == 28 && Hit->X == Cap, "fold hit area");
                else if (!Folded && X >= 32 && I < int(Icons.size()))
                    Check(Hit && Hit->Action == B::Command && Hit->Value == Icons[I] &&
                              Hit->X == 32 + 52 * I && Hit->Y == 568 && Hit->W == 52 && Hit->H == 32,
                          "command hit area or icon");
                else
                    Check(!Hit, "inactive background has a hit area");
            }
        };
        const auto Inert = [&] {
            const auto Before = History();
            const auto Selection = S.Selected;
            for (int X : {370, 420, 472, 524, 565, 615})
            {
                Click({X, 584});
                Click({X, 584}, M::Right);
            }
            for (auto P : {Type, Deploy, Guard, Plan, Fold}) Click(P, M::Right);
            Check(History() == Before && S.Selected == Selection && !S.Route.Active() && !S.Assault &&
                      !S.BarFolded, "right click or unused slot issued an order");
        };

        const int Army = US ? 7 : 9, Soldier = US ? 15 : 11, Tank = 9, Home = V.Houses[0].Home;
        const auto& Side = Land.Factions[FactionIndex(S.Options.Country)];
        Strip(false);
        Click({300, 255}, M::Right);
        for (auto P : {First, Second, Type, Deploy, Guard, Plan}) Click(P);
        Inert();
        Check(!History() && Game.Groups[0].empty() && Game.Groups[1].empty() && S.Selected.empty(),
              "empty selection");
        Select(Army);
        Click(Deploy);
        Game.Tick(US ? 60 : 1);
        if (US)
        {
            Check(Land.Rules[Unit(Army).Type].Id == "DMTK", "armor deployment");
            Click(Deploy);
            Game.Tick();
        }
        Check(Land.Rules[Unit(Army).Type].Id == Side.Tank && S.Selected == IDs{Army}, "mobile tank");

        Mouse(E::MouseDown, First);
        Check(S.Pressed && Game.Groups[0].empty(), "assigned on mouse down");
        Mouse(E::MouseUp, First);
        Select(Soldier);
        Click(Second);
        Check(Game.Groups[0] == IDs{Army} && Game.Groups[1] == IDs{Soldier}, "record two groups");
        Game.Pan(475, 438);
        const auto Away = Camera();
        Click(First);
        Check(S.Selected == IDs{Army} && Camera() == Away, "recall moved the camera");
        Click(First);
        Check(Camera() == std::pair{US ? 666 : 426, 225}, "second click centers first member");
        Game.CameraOn(Home);
        Click(Second, M::Left, K::LeftShift);
        Click(Second, M::Left, K::RightShift);
        Check(S.Selected == IDs{Army, Soldier}, "Shift appends once");
        Click(First, M::Right);
        Check(Game.Groups[0].empty() && Game.Groups[1] == IDs{Soldier} &&
                  S.Selected == IDs{Army, Soldier}, "right click disbands without deselecting");
        Click(First);
        Check(Game.Groups[0] == IDs{Army, Soldier} && Game.Groups[1].empty(), "exclusive group ownership");
        Select(Tank);
        Click(First, M::Left, K::LeftControl);
        Check(Game.Groups[0] == IDs{Tank}, "Ctrl replaces an occupied group");
        Select(Soldier);
        Click(Second);
        Click(Deploy);
        Game.Tick();
        Check(Unit(Soldier).Stance, "infantry deploy");
        Click(Deploy);
        Game.Tick();
        Check(!Unit(Soldier).Stance, "infantry undeploy");
        Click(First);
        const auto SameType = [&] {
            Click(Type);
            Check(S.Selected.size() == (US ? 5u : 4u) &&
                      std::all_of(S.Selected.begin(), S.Selected.end(), [&](int Id) {
                          return Unit(Id).Type == Unit(Tank).Type;
                      }), "visible same-type selection");
            Select(Tank);
        };
        SameType();

        Click(Tile(US ? FPoint{24, 59} : FPoint{21, 51}));
        Game.Tick(5);
        Check(V.PlayerOrders.contains(Tank) && V.PlayerOrders.at(Tank).Moving, "field movement");
        Inert();
        Game.Tick(2);
        Check(V.PlayerOrders.contains(Tank) && V.PlayerOrders.at(Tank).Moving, "movement interrupted");
        Click(Guard);
        Game.Tick();
        Check(V.PlayerOrders.contains(Tank) && V.PlayerOrders.at(Tank).Guard, "guard did not replace movement");

        const auto Before = History();
        const auto Centered = Camera();
        const auto Drag = [&](FPoint Start, FPoint Via, FPoint End, M Button = M::Left) {
            Mouse(E::MouseDown, Start, Button);
            Mouse(E::MouseMove, Via);
            Mouse(E::MouseUp, End, Button);
        };
        Drag(Guard, {35, 38}, {35, 38});
        Drag(Deploy, Guard, Guard);
        Drag({136, 584}, {133, 584}, {133, 584});
        Drag(Guard, {272, 584}, Guard);
        Drag(First, {314, 276}, First, M::Right);
        Drag({370, 584}, {314, 276}, {314, 276});
        Check(Camera() == Centered && S.Selected == IDs{Tank} && Game.Groups[0] == IDs{Tank} &&
                  Game.Groups[1] == IDs{Soldier} && History() == Before, "drag leaked a command, selection or pan");
        Click(Fold);
        Strip(true);
        for (auto P : {First, Second, Type, Deploy, Guard, Plan, Fold}) Click(P);
        Click(Expand, M::Right);
        Check(S.BarFolded && !S.Route.Active() && S.Selected == IDs{Tank} && History() == Before,
              "folded controls responded");
        Click(Expand);
        Strip(false);
        SameType();

        const FPoint P = US ? FPoint{23, 63} : FPoint{21, 51}, Q = US ? FPoint{25, 59} : FPoint{22, 55};
        const FPoint R = US ? FPoint{23, 59} : FPoint{20, 53}, T = US ? FPoint{27, 59} : FPoint{24, 53};
        Click(Plan);
        Check(S.ButtonDraft && S.Route.Members == IDs{Tank}, "planning button");
        Click(Tile(P));
        Click(Tile(Q));
        Tap(K::Z);
        Click(Plan, M::Right);
        Click(First, M::Right);
        for (auto Button : {Second, Type, Deploy, Guard, Fold, Expand}) Click(Button);
        Check(S.ButtonDraft && S.Route.Points.size() == 2 && History() == Before && !S.BarFolded &&
                  Game.Groups[0] == IDs{Tank} && S.Selected == IDs{Tank}, "button draft lost on unrelated input");
        Click(Tile(Q), M::Right);
        Check(S.Route.Points.size() == 1 && S.Route.Points.front().X == P.X &&
                  S.Route.Points.front().Y == P.Y, "right click undoes one waypoint");
        Tap(K::Backspace);
        Check(S.Route.Points.empty() && S.ButtonDraft, "undo to empty draft");
        Click(Tile(P));
        Tap(K::Escape);
        Check(!S.Route.Active() && !S.ButtonDraft && S.Page == EPage::Battle && History() == Before,
              "Escape submitted or paused");

        const auto Travel = [&](FPoint A, FPoint BCell, bool Keyboard) {
            const auto Start = History();
            if (Keyboard) KeyEdge(K::Z, true);
            else Click(Plan);
            Check(S.Route.Active() && S.ButtonDraft != Keyboard, "draft owner");
            Click(Tile(A));
            Click(Tile(BCell));
            Game.Tick(3);
            Check(History() == Start && S.Route.Points.size() == 2, "route sent while editing");
            if (Keyboard) KeyEdge(K::Z, false);
            else Click(Plan);
            Check(!S.Route.Active() && !S.ButtonDraft && History() == Start + 2, "route was not sent exactly once");
            for (int I = 0; I < 2; ++I)
            {
                const auto& C = Game.Session->Orders()[Start + I].Order;
                const auto Goal = I ? BCell : A;
                Check(C.Subject == Tank && C.Action == EAction::QueueMove && C.Planned &&
                          C.RouteStart == (I == 0) && C.X == Goal.X && C.Y == Goal.Y, "wrong planned order");
            }
            Game.Tick(272);
            const auto& End = Unit(Tank);
            Check(std::round(End.X) == BCell.X && std::round(End.Y) == BCell.Y && !End.Moving &&
                      !V.Waypoints.contains(Tank), Keyboard ? "keyboard route destination" : "button route destination");
        };
        Travel(P, Q, false);
        Travel(R, T, true);
        Select(Home);
        Tap(K::R);
        const auto AtHome = History();
        Click(Deploy, M::Right);
        Check(History() == AtHome && S.Selected == IDs{Home}, "right deploy on base vehicle");
        if (US)
        {
            Click(Deploy);
            Game.Tick();
            Check(History() == AtHome + 1 && Land.Rules[Unit(Home).Type].Id == Side.Mcv, "occupied foundation");
            Check(S.Tab == 3 && V.Message == "有部隊擋住地基", "blocked yard needs a reason and unchanged tab");
            Select(Tank);
            Click(Tile(R));
            Game.Tick(216);
            Select(Home);
        }
        Click(Deploy);
        Game.Tick();
        Check(Land.Rules[Unit(Home).Type].Id == Side.Yard, "deploy on clear foundation");
        Check(S.Tab == 0, "successful deployment did not return to the building tab");

        // A physical Z release must not reissue a keyboard draft already
        // committed by the button. A building alone cannot start a new one.
        Click(Plan);
        Check(!S.Route.Active() && !S.ButtonDraft, "building accepted as route member");
        Select(Tank);
        const auto Mixed = History();
        KeyEdge(K::Z, true);
        Click(Tile(Q));
        Click(Plan);
        Check(!S.Route.Active() && History() == Mixed + 1, "button did not commit keyboard draft");
        KeyEdge(K::Z, false);
        Check(!S.ButtonDraft && !S.Route.Active() && History() == Mixed + 1, "Z release duplicated route");

        // The route is edited as a group. Joining twice must neither duplicate
        // a member nor modify the numbered group that supplied it.
        Click(Plan);
        Click(Tile(P));
        KeyEdge(K::LeftShift, true);
        Tap(K::Digit2);
        Tap(K::Digit2);
        KeyEdge(K::LeftShift, false);
        Check(S.Route.Members == IDs{Tank, Soldier} && S.Selected == S.Route.Members &&
                  Game.Groups[1] == IDs{Soldier} && History() == Mixed + 1, "join route by Shift+2");
        Click(Plan);
        Check(History() == Mixed + 3 && !S.Route.Active(), "joined route not sent once per member");
        Tap(K::Escape);
        Check(S.Page == EPage::Battle && S.Selected.empty(), "clear selection before pause");
        Tap(K::Escape);
        Check(S.Page == EPage::Pause, "empty selection should open options");
    }
    std::puts("PASS Web round 24 footer: CN/US inputs, groups, type, deployment, guard, drags, fold, "
              "undo/cancel, four two-point routes, Shift+2 join and Esc ordering.");
}
} // namespace Maho::Skirmish
