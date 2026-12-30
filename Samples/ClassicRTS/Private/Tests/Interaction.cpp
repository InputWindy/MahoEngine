#include "Tests/Smoke.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyInteraction(const FCatalog& Data)
{
    // The test yard supplies radar, a chronosphere and three aircraft docks.
    // Charge and relocation still run through the ordinary fixed-step simulation.
    FCatalog Land = Data;
    const auto& Faction = Land.Factions[0];
    auto& Yard = Land.Rules.at(&Land.Rule(Faction.Yard) - Land.Rules.data());
    const std::string Special = "ChronoSphereSpecial";
    Yard.SuperWeapon = Special;
    Land.Groups.at("RADAR").push_back(Yard.Id);
    Yard.Helipad = true;
    Yard.Docks = 3;
    const auto TypeOf = [&](const std::string& Name) { return int(&Land.Rule(Name) - Land.Rules.data()); };
    const int Power = TypeOf(Faction.Power), Jet = TypeOf("J10"), Plane = TypeOf("ORCA2");
    // Two kinds on one lane, only one of which consumes dock capacity.
    Land.Rules[Jet].Prerequisites.clear();
    Land.Rules[Plane].Prerequisites.clear();
    Land.Rules[Plane].CountryMask |= 1 << 7;
    Land.Rules[Plane].OwnerMask |= 1 << 7;
    Land.Rules[Plane].AirportBound = false;
    Land.ProductionOrder[7][3] = {Jet, Plane};
    FController Game(Land, R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua");
    using K = HAL::EKey;
    const auto& S = Game.Screen();
    const auto Check = [](bool Success, std::string_view Reason) {
        if (!Success) throw std::runtime_error("interaction: " + std::string(Reason));
    };
    const auto Click = [&](int X, int Y, bool Right = false) {
        Game.Down(X, Y, Right);
        Game.Up(X, Y);
    };
    for (int I = 0; I < 3; ++I) Game.KeyPress(K::Enter);
    Game.AdvanceUI(BriefingSeconds);
    const auto& V = Game.View();
    const auto& H = V.Houses[0];
    const auto* MCV = Actor(V, H.Home);
    Check(MCV && MCV->Team == 0 && Land.Rules[MCV->Type].Id == Faction.Mcv, "missing construction vehicle");
    auto* At = Land.Cell(int(MCV->X), int(MCV->Y));
    Check(At != nullptr, "missing starting location");
    Click(At->Px - S.CameraX, At->Py - S.CameraY - 10);
    Game.KeyPress(K::D);
    Game.Tick(54 + Land.Special(Special)->Recharge);
    Check(H.Tech.contains("RADAR") && H.Charge.at(Special) == Land.Special(Special)->Recharge, "charge");
    Game.KeyPress(K::W);
    const auto ClickSpecial = [&](bool Right = false) {
        const auto It = std::find_if(S.Buttons.begin(), S.Buttons.end(), [&](const auto& Btn) {
            return Btn.Action == EButton::Special && Btn.Label == Special;
        });
        Check(It != S.Buttons.end(), "chronosphere button");
        Click(It->X + 12, It->Y + 12, Right);
        if (!Right) Check(S.Targeting == Special, "arming");
    };
    ClickSpecial();
    Click(286, 286);
    Check(S.ChronoSource >= 0 && S.Targeting == Special, "first cell must keep targeting");
    Click(286, 286, true);
    Game.Tick();
    Check(S.ChronoSource == -1 && S.Targeting.empty() &&
          H.Charge.at(Special) == Land.Special(Special)->Recharge, "cancelling the first point");
    const auto Tank = std::find_if(V.Actors.begin(), V.Actors.end(), [&](const auto& A) {
        return A.Team == 0 && Land.Rules[A.Type].Id == Faction.Tank;
    });
    Check(Tank != V.Actors.end(), "missing tank");
    const int Serial = Tank->Serial;
    At = Land.Cell(int(Tank->X), int(Tank->Y));
    Check(At != nullptr, "tank cell");
    const auto Dest = std::find_if(Land.Cells.begin(), Land.Cells.end(), [&](const auto& C) {
        const int X = C.Px - S.CameraX, Y = C.Py - S.CameraY;
        return C.Walk && !C.Water && C.Inside && X > 210 && X < 530 && Y > 380 && Y < 460 &&
               Land.Ground(C.Px, C.Py) == &C;
    });
    Check(Dest != Land.Cells.end(), "destination");
    ClickSpecial();
    Click(At->Px - S.CameraX, At->Py - S.CameraY);
    Check(S.ChronoSource == Key(At->X, At->Y), "replacement source");
    Click(Dest->Px - S.CameraX, Dest->Py - S.CameraY);
    Game.Tick();
    const auto* Moved = Actor(V, Serial);
    Check(Moved && std::abs(Moved->X - Dest->X) < .1f && std::abs(Moved->Y - Dest->Y) < .1f &&
          H.Charge.at(Special) == 1 && S.ChronoSource < 0 && S.Targeting.empty(), "two-point relocation");
    Game.KeyPress(K::P);
    const auto Selection = S.Selected;
    ClickSpecial(true);
    Check(!Selection.empty() && S.Selected == Selection, "right-clicking a special preserves selection");
    const auto Before = std::pair{S.CameraX, S.CameraY};
    Click(717, 100);
    Game.Tick();
    Check(!V.PlayerOrders.empty() && std::pair{S.CameraX, S.CameraY} == Before, "radar order with selection");
    Click(315, 212, true);
    Click(717, 100);
    Check(S.Selected.empty() && std::pair{S.CameraX, S.CameraY} != Before, "radar center without selection");
    std::puts("PASS interaction: cancel and replace chronosphere origin, relocation, radar order and centering.");

    // Dispatch ordered HAL events, including modifier changes between press and
    // release. Multiple gestures before Tick exercise the live command queue.
    using M = HAL::EMouseButton;
    using E = HAL::EWindowEvent;
    const auto Gesture = [&](int Type, M Button, K Modifier = K::Unknown, bool EarlyRelease = false,
                             bool Drag = false) {
        const auto It = std::find_if(S.Buttons.begin(), S.Buttons.end(), [&](const auto& Btn) {
            return Btn.Action == EButton::Produce && Btn.Value == Type;
        });
        Check(It != S.Buttons.end(), "production icon");
        const double X = It->X + 12, Y = It->Y + 12;
        FInputFrame Input{};
        auto& Events = Input.Events;
        Events.push_back({.Type = E::MouseDown, .X = X, .Y = Y, .Button = Button});
        if (Modifier != K::Unknown) Events.push_back({.Type = E::KeyDown, .Key = Modifier});
        if (Drag)
        {
            Events.push_back({.Type = E::MouseMove, .X = X + 12, .Y = Y});
            Events.push_back({.Type = E::MouseMove, .X = X, .Y = Y});
        }
        if (EarlyRelease) Events.push_back({.Type = E::KeyUp, .Key = Modifier});
        Events.push_back({.Type = E::MouseUp, .X = X, .Y = Y, .Button = Button});
        if (Modifier != K::Unknown && !EarlyRelease) Events.push_back({.Type = E::KeyUp, .Key = Modifier});
        Game.Handle(Input, 0);
    };
    Game.KeyPress(K::Q);
    const auto& Buildings = H.Queues[Land.Rules[Power].Lane];
    const int Cash = H.Cash;
    Gesture(Power, M::Left, K::LeftShift, false, true);
    Game.Tick();
    Check(Buildings.empty(), "returning an icon drag to its origin must not enqueue");
    Gesture(Power, M::Left, K::LeftShift);
    Gesture(Power, M::Right, K::RightShift);
    Game.Tick();
    Check(Buildings.size() == 5 && Buildings.front().Paused && !Buildings.front().Left &&
              !Buildings.front().Period && H.Cash == Cash, "same-frame Shift hold leaves all waiting jobs");
    Gesture(Power, M::Left, K::RightShift);
    Game.Tick(H.Interval(Land, Land.Rules[Power]));
    Check(Buildings.size() == 5 && !Buildings.front().Paused && Buildings.front().Paid > 0 &&
              H.Cash == Cash - Buildings.front().Paid,
          "resume without extra jobs");
    Gesture(Power, M::Right, K::LeftShift);
    Game.Tick();
    Check(Buildings.size() == 5 && Buildings.front().Paused && H.Cash < Cash, "pause before refund");
    Gesture(Power, M::Right);
    Game.Tick();
    Check(Buildings.size() == 4 && Buildings.front().Paused && H.Cash < Cash, "one waiting job cancelled");
    Gesture(Power, M::Right, K::RightShift);
    Game.Tick();
    Check(Buildings.empty() && H.Cash == Cash, "cancel and refund paused head");
    Game.KeyPress(K::K);
    Gesture(Power, M::Left, K::RightShift);
    Gesture(Power, M::Left, K::LeftShift);
    Game.Tick();
    Check(Buildings.size() == 5 && S.Repairing, "single building batch and unrelated repair mode");
    Game.KeyPress(K::K);
    Gesture(Power, M::Right, K::LeftShift, true);
    Game.Tick();
    Check(Buildings.size() == 5 && Buildings.front().Paused, "hold before cancelling a building batch");
    Gesture(Power, M::Right, K::LeftShift, true);
    Game.Tick();
    Check(Buildings.size() == 4 && Buildings.front().Paused, "Shift released before mouse-up");
    Gesture(Power, M::Right, K::LeftShift, false, true);
    Game.Tick();
    Check(Buildings.size() == 4 && Buildings.front().Paused, "right-drag must not cancel");
    Gesture(Power, M::Right, K::RightShift);
    Game.Tick();
    Check(Buildings.empty() && H.Cash == Cash, "remove waiting jobs then refund the paused head");
    Gesture(Power, M::Left);
    Game.Tick(Land.Rules[Power].Steps);
    Check(Buildings.size() == 1 && Buildings.front().Step == 54 && Buildings.front().Paused &&
              !Buildings.front().Left && !Buildings.front().Period, "ready building");
    Gesture(Power, M::Left, K::LeftShift);
    Check(S.Placing == Power, "ready icon enters placement");
    Gesture(Power, M::Right);
    Game.Tick();
    Check(S.Placing < 0 && Buildings.empty() && H.Cash == Cash, "ready cancellation and full refund");

    Game.KeyPress(K::R);
    const auto& Aircraft = H.Queues[Land.Rules[Jet].Lane];
    Gesture(Jet, M::Left, K::LeftControl);
    Gesture(Plane, M::Left, K::LeftShift);
    Gesture(Jet, M::Left, K::RightShift);
    Game.Tick();
    Check(Aircraft.size() == 8 && Aircraft[0].Type == Jet && Aircraft[1].Type == Plane &&
              Aircraft[5].Type == Plane && Aircraft[6].Type == Jet && Aircraft[7].Type == Jet,
          "Ctrl is a single order and the dock limit applies within each batch");
    Gesture(Jet, M::Right, K::LeftShift);
    Game.Tick();
    Check(Aircraft.size() == 8 && Aircraft.front().Paused, "mixed queue holds the matching head first");
    Gesture(Jet, M::Right);
    Game.Tick();
    Check(Aircraft.size() == 7 && Aircraft.front().Paused && Aircraft.back().Type == Jet,
          "cancel a waiting copy without resuming the head");
    Gesture(Jet, M::Left, K::RightShift);
    Game.Tick();
    Check(Aircraft.size() == 7 && !Aircraft.front().Paused, "Shift-resume on a unit lane");
    Gesture(Plane, M::Right);
    Game.Tick();
    Check(Aircraft.size() == 6 && Aircraft.back().Type == Jet && !Aircraft.front().Paused,
          "non-head cancellation leaves current production running");
    for (int I = 0; I <= Land.MaximumQueuedObjects / 5; ++I) Gesture(Plane, M::Left, K::LeftShift);
    Game.Tick();
    Check(int(Aircraft.size()) == Land.MaximumQueuedObjects + 1 && Aircraft.front().Type == Jet,
          "active product plus maximum waiting jobs");
    std::puts("PASS production input: Shift batches, event order, drag, mixed queues, pause, refund and caps.");
}
} // namespace Maho::Skirmish
