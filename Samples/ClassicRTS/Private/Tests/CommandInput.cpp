#include "UI/Controller.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyCommandInput(const FCatalog& Data)
{
    using A = EAction;
    using K = HAL::EKey;
    using E = HAL::EWindowEvent;
    using M = HAL::EMouseButton;
    using FKeys = std::initializer_list<K>;
    const auto Check = [](bool Ok, const char* What) {
        if (!Ok) throw std::runtime_error(std::string("command input: ") + What);
    };
    FCatalog Land = Data;
    if (Land.LoadedMapIndex != 0) Land.LoadMap(0);
    // An armed factory lets us exercise both actions on exactly the same
    // selection. Link a test satellite to it to reveal the opposing vehicle.
    const auto& Side = Land.Factions[0];
    const auto Edit = [&](const std::string& Name) -> FRule& {
        return Land.Rules.at(&Land.Rule(Name) - Land.Rules.data());
    };
    Edit(Side.Mcv).DeploysInto = Side.Barr;
    auto& Factory = Edit(Side.Barr);
    Factory.Primary = Land.Rule(Side.Tank).Primary;
    Factory.Range = Land.Rule(Side.Tank).Range;
    Factory.Power = 0;
    Factory.SpySat = true;
    FController Game(Land, R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua");
    bool HoldingZ = false;
    const auto Z = [&](bool Down) {
        FInputFrame Frame{};
        HoldingZ = Down;
        Frame.KeysDown.set(unsigned(K::Z), Down);
        Frame.Events.push_back({.Type = Down ? E::KeyDown : E::KeyUp, .Key = K::Z});
        Game.Handle(Frame, 0);
    };
    const auto Tap = [&](K Key) {
        FInputFrame Frame{};
        Frame.KeysDown.set(unsigned(K::Z), HoldingZ);
        Frame.Events.push_back({.Type = E::KeyDown, .Key = Key});
        Frame.Events.push_back({.Type = E::KeyUp, .Key = Key});
        Game.Handle(Frame, 0);
    };
    for (int I = 0; I < 3; ++I) Tap(K::Enter);
    Game.AdvanceUI(BriefingSeconds);
    const auto& V = Game.View();
    const auto& S = Game.Screen();
    const auto TankIt = std::find_if(V.Actors.begin(), V.Actors.end(), [&](const auto& Unit) {
        return !Unit.Team && Land.Rules[Unit.Type].Id == Side.Tank;
    });
    Check(TankIt != V.Actors.end(), "starting tank");
    const int Tank = TankIt->Serial, Home = V.Houses[0].Home, Enemy = V.Houses[1].Home;
    const auto Position = [&](int Id) {
        const auto* Unit = Actor(V, Id);
        Check(Unit != nullptr, "lost actor");
        Game.CameraOn(Id);
        auto Point = Project(Land, S, Unit->X, Unit->Y);
        if (!Land.Rules[Unit->Type].Building) Point.Y -= 8;
        return Point;
    };
    const auto Ground = [&]() -> FPoint {
        for (const auto& C : Land.Cells)
        {
            const int X = C.Px - S.CameraX, Y = C.Py - S.CameraY;
            if (X < 90 || Y < 85 || X > 550 || Y > 460 || !C.Inside || !C.Walk || C.Water ||
                Land.Ground(C.Px, C.Py) != &C)
                continue;
            Game.Move(X, Y);
            if (!Game.Pick()) return {X, Y};
        }
        throw std::runtime_error("command input: no clear ground");
    };
    const auto Hover = [&](FPoint Point, FKeys Keys = {}) {
        FInputFrame Input{};
        for (K Key : Keys)
        {
            Input.Events.push_back({.Type = E::KeyDown, .Key = Key});
            Input.KeysDown.set(unsigned(Key));
        }
        Input.Events.push_back({.Type = E::MouseMove, .X = double(Point.X), .Y = double(Point.Y)});
        Game.Handle(Input, 0);
        Game.AdvanceUI(.01);
        const int Icon = S.CursorIcon;
        FInputFrame Release{};
        for (K Key : Keys) Release.Events.push_back({.Type = E::KeyUp, .Key = Key});
        Game.Handle(Release, 0);
        return Icon;
    };
    const auto Click = [&](FPoint Point, FKeys Keys = {}, M Button = M::Left) {
        FInputFrame Input{};
        Input.KeysDown.set(unsigned(K::Z), HoldingZ);
        const double X = Point.X, Y = Point.Y;
        Input.Events.push_back({.Type = E::MouseMove, .X = X, .Y = Y});
        // Z starts a gesture. Ctrl/Shift/Alt can still change after the button went down.
        for (K Key : Keys)
            if (Key == K::Z) Input.Events.push_back({.Type = E::KeyDown, .Key = Key});
        Input.Events.push_back({.Type = E::MouseDown, .X = X, .Y = Y, .Button = Button});
        for (K Key : Keys)
            if (Key != K::Z) Input.Events.push_back({.Type = E::KeyDown, .Key = Key});
        Input.Events.push_back({.Type = E::MouseUp, .X = X, .Y = Y, .Button = Button});
        for (K Key : Keys) Input.Events.push_back({.Type = E::KeyUp, .Key = Key});
        Game.Handle(Input, 0);
    };
    const auto Order = [&](FPoint Point, A Action, int Subject, int Target, FKeys Keys = {}) {
        const auto Count = Game.Session->Orders().size();
        Click(Point, Keys);
        const auto History = Game.Session->Orders();
        Check(History.size() == Count + 1, "expected one command per click");
        const auto& C = History.back().Order;
        Check(C.Action == Action, "wrong action");
        Check(C.Subject == Subject, "wrong command recipient");
        Check(C.Target == Target, "wrong target");
        return C;
    };

    // Feed absolute camera positions separately from the edge direction.
    // A corner is still scrollable if either of its axes can move.
    auto Boundary = S;
    Boundary.MouseInside = Boundary.CursorFocused = true;
    Boundary.MouseX = Boundary.MouseY = 0;
    Boundary.CameraX = Land.Bounds.X;
    Boundary.CameraY = Land.Bounds.Y;
    Check(EdgePan(Land, Boundary).Id == 16, "blocked north-west edge cursor");
    ++Boundary.CameraX;
    const auto NW = EdgePan(Land, Boundary);
    Check(NW.Id == 8 && NW.DX == -1 && NW.DY == -1, "one free axis at corner");
    Boundary.MouseX = Boundary.MouseY = 1;
    Check(!EdgePan(Land, Boundary).Id, "interior should not scroll");
    Boundary.MouseInside = false;
    Boundary.MouseX = Boundary.MouseY = 0;
    Check(!EdgePan(Land, Boundary).Id, "letterbox should not scroll");
    Hover({799, 300}, {});
    Check(S.CursorHotX == 55 && S.CursorHotY == 21 && (S.CursorId == 3 || S.CursorId == 11),
          "east cursor hotspot");
    const int SelectIcon = Hover(Position(Home), {K::RightControl});
    Check(SelectIcon >= 18 && SelectIcon < 31, "Ctrl before selection still offers an owned unit");
    Check(SelectIcon == 18 && S.CursorHotX == 27 && S.CursorHotY == 21, "selection cursor starts on frame 18");
    Game.AdvanceUI(.063);
    Check(S.CursorIcon == 18, "selection cursor advanced early");
    Game.AdvanceUI(.001);
    Check(S.CursorIcon == 19, "selection cursor 64 ms interval");
    Game.AdvanceUI(.768);
    Check(S.CursorIcon == 18, "selection cursor 13-frame loop");
    std::puts("PASS pointers: edge directions, bounds, hotspots and 64ms animation with reset.");
    Click(Position(Tank));
    Click(Position(Home), {K::LeftShift});
    Check(S.Selected == std::vector<int>{Tank, Home}, "extend selection");
    Click(Position(Home), {K::RightShift});
    Check(S.Selected == std::vector<int>{Tank}, "remove from selection");
    Click(Position(Tank), {K::LeftControl});
    Check(Game.Session->Orders().empty(), "force fire excludes self");

    const auto ClearCells = [&]() {
        std::vector<FPoint> Result;
        for (const auto& C : Land.Cells)
        {
            const int X = C.Px - S.CameraX, Y = C.Py - S.CameraY;
            if (X < 20 || Y < 20 || X > 600 || Y > 535 || !C.Inside || !C.Walk || C.Water ||
                Land.Ground(C.Px, C.Py) != &C)
                continue;
            Game.Move(X, Y);
            if (!Game.Pick()) Result.push_back({X, Y});
            if (Result.size() == 17) break;
        }
        Check(Result.size() == 17, "route test needs seventeen distinct clear cells");
        return Result;
    };
    const auto Cells = ClearCells();
    Z(true);
    Check(S.Route.Active() && S.Route.Members == std::vector<int>{Tank}, "route starts on Z down");
    Click(Position(Tank));
    Check(S.Route.Points.empty(), "route cannot target its own members");
    Click(Cells[0]);
    Click(Cells[0]);
    Tap(K::S);
    Check(S.Route.Points.size() == 1 && Game.Session->Orders().empty(), "duplicate tail and stop suppressed");
    Tap(K::A);
    Click(Cells[1]);
    Click(Cells[2]);
    Check(S.Route.Points.size() == 3 && S.Route.Points[1].Action == A::QueueAttackMove &&
              S.Route.Points[2].Action == A::QueueAttackMove,
          "assault mode persists while editing");
    Click(Cells[1]);
    Click(Cells[3]);
    Check(S.Route.Loop == 1 && S.Route.Points.size() == 3, "loop closes the route");
    Click(Cells[0], {}, M::Right);
    Check(S.Route.Loop == -1 && S.Route.Points.size() == 3, "right-click first undoes the loop");
    Tap(K::Backspace);
    Tap(K::Delete);
    Check(S.Route.Points.size() == 1, "keyboard node undo");
    Tap(K::Escape);
    Z(false);
    Check(!S.Route.Active() && !S.Assault && S.Page == EPage::Battle && Game.Session->Orders().empty(),
          "Escape cancels without pausing or issuing orders");
    Z(true);
    for (auto Cell : Cells) Click(Cell);
    Check(S.Route.Points.size() == 16 && S.HintUntil > S.UISeconds, "route length cap");
    Click(Cells[0]);
    Check(S.Route.Loop == 0, "loop closure at capacity");
    Tap(K::Pause);
    Z(false);
    Check(S.Page == EPage::Pause && !S.Route.Active() && Game.Session->Orders().empty(), "pause discards draft");
    Tap(K::Pause);
    Z(true);
    Click(Cells[0], {K::LeftControl});
    Click(Cells[1]);
    Check(S.Route.Points.size() == 1 && S.Route.Points[0].Terminal &&
              S.Route.Points[0].Action == A::QueueForceAttack, "ground fire ends a draft");
    Click(Cells[0], {}, M::Right);
    Click(Position(Home));
    Click(Ground());
    Check(S.Route.Points.size() == 1 && S.Route.Points[0].Target == Home && S.Route.Points[0].Terminal,
          "friendly interaction ends a draft");
    Tap(K::Escape);
    Z(false);
    Check(Game.Session->Orders().empty(), "cancelled routes must not enter replay");
    const auto Friend = Order(Position(Home), A::ForceAttack, Tank, Home, {K::RightControl});
    Check(S.Selected == std::vector<int>{Tank} && Friend.X == S.CellX && Friend.Y == S.CellY,
          "force fire preserves selection and clicked cell");
    Game.Tick();
    Check(V.PlayerOrders.contains(Tank) && V.PlayerOrders.at(Tank).Force && V.PlayerOrders.at(Tank).Target == Home,
          "friendly force target did not reach simulation");
    const auto Point = Ground();
    const auto BeforeGesture = Game.Session->Orders().size();
    Game.Down(Point.X, Point.Y);
    Z(true);
    Check(!S.Route.Active(), "Z must not steal a pending click");
    Game.Up(Point.X, Point.Y);
    Z(false);
    Check(Game.Session->Orders().size() == BeforeGesture + 1 &&
              Game.Session->Orders().back().Order.Action == A::Move &&
              !Game.Session->Orders().back().Order.Planned, "late Z turned a move into a plan");
    Z(true);
    Game.Down(Point.X, Point.Y);
    Z(false);
    Game.Up(Point.X, Point.Y);
    Check(Game.Session->Orders().size() == BeforeGesture + 1, "mouse-up leaked from a closed draft");
    const auto GroundShot = Order(Point, A::QueueForceAttack, Tank, 0, {K::LeftControl, K::Z});
    Check(GroundShot.X == S.CellX && GroundShot.Y == S.CellY && GroundShot.Planned && GroundShot.RouteStart,
          "queued ground shot");
    Order(Point, A::AttackMove, Tank, 0, {K::LeftControl, K::RightShift});
    Check(Order(Position(Home), A::QueueAttackMove, Tank, 0, {K::RightControl, K::LeftShift, K::Z}).Planned,
          "Ctrl Shift inside Z draft strips object target");
    Check(Order(Point, A::QueueMove, Tank, 0, {K::Z}).Planned, "Z commits a plan");
    Check(!Order(Point, A::QueueMove, Tank, 0, {K::RightShift}).Planned, "Shift queues directly");
    Order(Point, A::ForceAttack, Tank, 0, {K::LeftControl});
    Order(Position(Home), A::Move, Tank, 0, {K::RightAlt});
    Order(Position(Home), A::QueueMove, Tank, 0, {K::LeftAlt, K::LeftShift});
    Order(Point, A::Patrol, Tank, 0, {K::LeftControl, K::LeftAlt});
    Game.Tick();
    Check(V.PlayerOrders.contains(Tank) && V.PlayerOrders.at(Tank).Guard, "Ctrl Alt guards a ground anchor");
    Order(Position(Home), A::Patrol, Tank, Home, {K::LeftControl, K::LeftAlt});
    Game.Tick();
    Check(V.PlayerOrders.contains(Tank) && V.PlayerOrders.at(Tank).Escort &&
          !V.PlayerOrders.at(Tank).Force, "Ctrl Alt escorts an ally without firing");
    Tap(K::A);
    Order(Position(Home), A::Attack, Tank, Home);
    Check(!S.Assault, "target order leaves attack-move mode");
    Game.Tick();
    Check(V.PlayerOrders.contains(Tank) && V.PlayerOrders.at(Tank).Escort, "friendly escort");
    Tap(K::S);
    Click(Position(Home));
    const auto BeforeUnsupported = Game.Session->Orders().size();
    Click(Position(Home), {K::LeftControl, K::LeftShift});
    Check(Game.Session->Orders().size() == BeforeUnsupported &&
          S.NavigationHint == "選取的單位無法攻擊移動", "unarmed construction vehicle rejects attack move");
    const auto BeforeDeploy = Game.Session->Orders().size();
    Click(Position(Home), {K::RightControl});
    Click(Position(Home), {K::LeftShift});
    Check(Game.Session->Orders().size() == BeforeDeploy && S.Selected.empty(),
          "Ctrl does not deploy and Shift removes the construction vehicle");
    Click(Position(Home));
    Order(Position(Home), A::Move, Home, 0, {K::LeftAlt});
    Order(Position(Home), A::Deploy, Home, 0);
    Game.Tick(54);
    const auto* Building = Actor(V, Home);
    Check(Building && !Building->Build && Land.Rules[Building->Type].Id == Side.Barr, "deploy modifier priority");
    Check(V.Revealed && V.Visible(Land, *Actor(V, Enemy)), "powered satellite must reveal enemy");
    const auto Base = Position(Home);
    const auto* Edge = Land.Cell(int(Building->X) + 1, int(Building->Y));
    Check(Edge != nullptr, "building footprint");
    Click(Position(Tank));
    Game.CameraOn(Home);
    const auto Anchor = Order({Edge->Px - S.CameraX, Edge->Py - S.CameraY}, A::Move, Tank, 0, {K::LeftAlt});
    Check(Anchor.X == int(Building->X) && Anchor.Y == int(Building->Y) && S.PingX == Anchor.X && S.PingY == Anchor.Y,
          "Alt moves to the picked object's anchor");
    Click(Base);
    Order(Base, A::Primary, Home, 0);
    Tap(K::L);
    const int Sale = Hover(Base, {K::LeftControl});
    Check(Sale >= 129 && Sale <= 149, "sell cursor before Ctrl");
    Tap(K::L);
    const auto Rally = Order(Ground(), A::Rally, Home, 0, {K::Z});
    Game.Tick();
    Check(Actor(V, Home) && Actor(V, Home)->Rally == Key(Rally.X, Rally.Y), "factory rally");
    Tap(K::A);
    Order(Position(Enemy), A::Attack, Home, Enemy, {K::LeftShift});
    Check(!S.Assault, "manual building attack overrides rally");
    Game.Tick();
    Check(V.PlayerOrders.contains(Home) && V.PlayerOrders.at(Home).Target == Enemy &&
              !V.PlayerOrders.at(Home).Force,
          "normal building target did not reach simulation");
    Order(Position(Enemy), A::ForceAttack, Home, Enemy, {K::RightControl});
    Game.Tick();
    Check(V.PlayerOrders.contains(Home) && V.PlayerOrders.at(Home).Target == Enemy &&
              V.PlayerOrders.at(Home).Force,
          "forced building target did not reach simulation");

    // The tank is already approaching the factory from the Alt order above.
    // Wait for range, then verify both the projectile and its eventual impact.
    const auto InRange = [&]() {
        const auto* Source = Actor(V, Home);
        const auto* Unit = Actor(V, Tank);
        return Source && Unit && std::hypot(Source->X - Unit->X, Source->Y - Unit->Y) <=
                                    Factory.Range + Land.Rules[Unit->Type].Radius;
    };
    for (int I = 0; I < 100 && !InRange(); ++I) Game.Tick();
    Check(InRange(), "tank outside factory weapon range");
    const int Health = Actor(V, Tank)->HP;
    Order(Position(Tank), A::ForceAttack, Home, Tank, {K::LeftControl});
    Game.Tick();
    const auto Shot = std::find_if(V.Effects.begin(), V.Effects.end(), [&](const auto& Effect) {
        return Effect.Name == "shot" && Effect.Source == Home && Effect.Target == Tank;
    });
    Check(Shot != V.Effects.end() && Shot->Duration > 0, "building did not fire at friendly tank");
    Game.Tick(Shot->Duration);
    Check(Actor(V, Tank) && Actor(V, Tank)->HP < Health, "friendly tank did not take damage");
    std::puts("PASS command input: Ctrl fire, Alt anchor, Shift/Z queues, escort, deploy, rally and building attack.");

    Tap(K::S);
    Click(Position(Tank));
    Tap(K::G);
    Game.Tick();
    Check(V.PlayerOrders.contains(Tank) && V.PlayerOrders.at(Tank).Guard, "initial patrol");
    const auto Nodes = ClearCells();
    const auto Start = Game.Session->Orders().size();
    Z(true);
    Click(Nodes[0]);
    Click(Nodes[1], {K::LeftControl, K::LeftShift});
    Click(Nodes[2]);
    Click(Nodes[1]);
    Game.Tick();
    Check(Game.Session->Orders().size() == Start && V.PlayerOrders.at(Tank).Guard &&
              S.Route.Loop == 1 && S.Route.Points.size() == 3,
          "planning leaves the current mission running");
    Z(false);
    const auto Plan = Game.Session->Orders().subspan(Start);
    Check(!S.Route.Active() && Plan.size() == 3 && V.PlayerOrders.at(Tank).Guard,
          "release journals draft without running it early");
    for (int I = 0; I < 3; ++I)
    {
        const auto& C = Plan[I].Order;
        Check(C.Subject == Tank && C.Planned && C.RouteStart == (I == 0) && C.Loop == (I >= 1) &&
                  C.Action == (I == 1 ? A::QueueAttackMove : A::QueueMove),
              "loop flags and attack-move mode");
    }
    Game.Tick();
    Check(V.Waypoints.contains(Tank) && V.Waypoints.at(Tank).size() == 2 &&
              (!V.PlayerOrders.contains(Tank) || !V.PlayerOrders.at(Tank).Guard),
          "route replaces patrol on the next simulation frame");
    const auto Submitted = Game.Session->Orders().size();
    Z(true);
    Click(Nodes[0]);
    FInputFrame Blur{};
    Blur.Events.push_back({.Type = E::FocusLost});
    Game.Handle(Blur, 0);
    Z(false);
    Check(!S.Route.Active() && S.Page == EPage::Pause && Game.Session->Orders().size() == Submitted,
          "focus loss cannot submit a draft");
    std::puts("PASS route input: 16 nodes, terminal targets, loop, undo, cancellation, Z release and delivery.");
}
} // namespace Maho::Skirmish
