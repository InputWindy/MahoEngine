#include "Tests/Smoke.h"
#include "UI/Painter.h"
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyPicking(FCatalog& Data, const std::string& Script, FPainter& Painter)
{
    const auto Check = [](bool OK, const char* Reason) {
        if (!OK) throw std::runtime_error(std::string("picking: ") + Reason);
    };
    FController Game(Data, Script);
    Game.PickPixel = [&](const FView& V, const FScreen& S) { return Painter.PickPixel(V, S); };
    for (int I = 0; I < 3; ++I) Game.KeyPress(HAL::EKey::Enter);
    Game.AdvanceUI(BriefingSeconds);
    const auto& V = Game.View();
    const auto& S = Game.Screen();
    const auto Click = [&](int X, int Y, bool Right = false) {
        Game.Down(X, Y, Right);
        Game.Up(X, Y);
    };
    const auto Draw = [&] { (void)Painter.Paint(Data, V, S); };
    const auto Selected = [&](int Serial) { return S.Selected.size() == 1 && S.Selected.front() == Serial; };
    const int Base = V.Houses[0].Home;
    const auto* Vehicle = Actor(V, Base);
    Check(Vehicle && Vehicle->Direction == 11 && Data.Rules[Vehicle->Type].Id == "CMCV", "heading");
    const auto [X, Y] = Project(Data, S, Vehicle->X, Vehicle->Y);
    Draw();
    // Two spots on opposite sides of a single image. Neither is in the foot-point fallback.
    Click(X - 20, Y - 25);
    Check(S.Selected.empty() && !Painter.PickPixel(V, S), "transparent corner");
    Click(X + 20, Y - 25);
    Check(Selected(Base) && Painter.PickPixel(V, S) == Base, "solid pixel outside anchor");
    Click(X, Y, true);
    Game.Pan(50, 30);
    Click(X - 30, Y - 55);
    Check(Selected(Base), "same visible pixel after pan");
    Click(X, Y, true);
    Game.Pan(-50, -30);

    // Seed 1 creates three infantry at the same cell. Select each separately
    // through the input path to catch accidental rounding to the tile center.
    const auto* Cell = Data.Cell(27, 61);
    Check(Cell != nullptr, "infantry cell");
    int Count = 0;
    for (const auto& A : V.Actors)
    {
        if (A.Team != 0 || !Data.Rules[A.Type].Foot || std::round(A.X) != Cell->X || std::round(A.Y) != Cell->Y)
            continue;
        const auto [U, W] = Project(Data, S, A.X, A.Y);
        Click(U, W - 9);
        Check(Selected(A.Serial), "click individual infantry");
        Click(U, W, true);
        Game.Down(U - 5, W - 15);
        Game.Move(U + 5, W - 5);
        Game.Up(U + 5, W - 5);
        Check(Selected(A.Serial), "box individual infantry");
        Click(U, W, true);
        ++Count;
    }
    Check(Count == 3, "three infantry in the starting cell");
    Click(X, Y - 9);
    Game.KeyPress(HAL::EKey::D);
    Game.Tick(54);
    Check(!Painter.PickPixel(V, S), "discard stale actor layers");
    Draw();
    const auto* Yard = Actor(V, Base);
    Check(Yard && Data.Rules[Yard->Type].Id == "CACNST", "yard foundation");
    Click(X, Y, true);
    const auto* Corner = Data.Cell(int(Yard->X) + 2, int(Yard->Y) + 2);
    Check(Corner != nullptr, "foundation tile");
    Click(Corner->Px - S.CameraX, Corner->Py - S.CameraY + 8);
    Check(Selected(Base) && !Painter.PickPixel(V, S), "foundation fallback");

    // Isolate the sprite and minimap from the starting army. Full exploration
    // and forced health bars must not disclose the identity of a hidden actor.
    FView Scene;
    Scene.Frame = 40;
    Scene.Revealed = true;
    Scene.Houses[0].Tech.insert("RADAR");
    FScreen Camera;
    Camera.Page = EPage::Battle;
    Camera.AlwaysBars = true;
    Camera.Options.MapIndex = Data.LoadedMapIndex;
    constexpr int CX = FieldWidth / 2, CY = FieldHeight / 2;
    Camera.CameraX = Cell->Px - CX;
    Camera.CameraY = Cell->Py - CY;
    const auto Make = [&](std::string_view Id, int Team = 1, int Serial = 1) {
        FActor A;
        A.Serial = Serial;
        A.Team = Team;
        A.Type = int(&Data.Rule(Id) - Data.Rules.data());
        A.HP = Data.Rules[A.Type].Strength;
        A.X = float(Cell->X);
        A.Y = float(Cell->Y);
        return A;
    };
    const auto Paint = [&] { (void)Painter.Paint(Data, Scene, Camera); };
    const auto OnScreen = [&](const std::string& Name, int OffsetY = 0) {
        const auto& Pic = Painter.Atlas.at(Name);
        return std::any_of(Painter.Batch.begin(), Painter.Batch.end(), [&](const FQuad& Q) {
            return Q.X == CX - Pic.Ax && Q.Y == CY + OffsetY - Pic.Ay && Q.U == Pic.X && Q.V == Pic.Y &&
                   Q.SW == Pic.W && Q.SH == Pic.H;
        });
    };
    const auto ColorAt = [&](const std::string& Name, int U, int W) {
        const auto& Ink = Painter.Atlas.at(Name);
        return std::any_of(Painter.Batch.begin(), Painter.Batch.end(), [&](const FQuad& Q) {
            return Q.U == Ink.X + .5f && Q.V == Ink.Y + .5f && U >= Q.X && U < Q.X + Q.W &&
                   W >= Q.Y && W < Q.Y + Q.H;
        });
    };
    const auto Radar = [&](const std::string& Name) {
        const auto& Map = Data.Bounds;
        return ColorAt(Name, 645 + int(std::round((Cell->Px - Map.X) * 142.0 / Map.Width)),
                       49 + int(std::round((Cell->Py - Map.Y) * 109.0 / Map.Height)));
    };
    const auto Hit = [&] {
        for (Camera.MouseY = CY - 84; Camera.MouseY < CY + 20; ++Camera.MouseY)
            for (Camera.MouseX = CX - 50; Camera.MouseX < CX + 70; ++Camera.MouseX)
                if (Painter.PickPixel(Scene, Camera) == 1) return true;
        return false;
    };
    auto Spy = Make("SPY");
    Spy.DisguiseType = Make("E1").Type;
    Spy.DisguiseTeam = 0;
    Scene.Actors = {Spy};
    Paint();
    Check(OnScreen("unit.E1.11") && !OnScreen("enemy.E1.11.red.0") && !OnScreen("unit.SPY.11") &&
              !ColorAt("green", CX, CY - Painter.Atlas.at("unit.E1.11").Ay - 3) &&
              Radar("green") && !Radar("red") && !Hit(),
          "enemy spy passes as friendly infantry without a hit layer or health bar");
    Scene.Actors.front().FlashUntil = Scene.Frame + 1;
    Paint();
    Check(OnScreen("unit.SPY.11") && Radar("red") && Hit(), "flash exposes a disguised spy");
    Scene.Actors = {Spy, Make("DOG", 0, 2)};
    Scene.Actors.back().X += 2;
    Paint();
    Check(OnScreen("unit.SPY.11") && Radar("red") && Hit(), "nearby detector reveals spy");
    Spy.Team = 0;
    Spy.DisguiseTeam = 1;
    Scene.Actors = {Spy};
    Paint();
    Check(OnScreen("enemy.E1.11.red.0") && Radar("green") && !Radar("red") && Hit(),
          "own spy keeps friendly radar and picking under enemy colors");

    Scene.Frame = Data.CloakingStages + 1;
    Scene.Actors = {Make("MGTK")};
    Scene.Actors.front().StillSince = 0;
    Paint();
    Check(OnScreen("camo.T.1") && !OnScreen("unit.MGTK.11") && !Radar("red") && !Hit(),
          "enemy camouflage draws a tree with no selectable tank");
    Scene.Actors.front().Team = 0;
    Paint();
    Check(OnScreen("camo.T.1") && Radar("green") && Hit(), "own camouflage uses tree hit mask");

    Scene.Actors = {Make("SUB")};
    Paint();
    Check(!OnScreen("unit.SUB.11") && !OnScreen("under.enemy.SUB.11") && !Radar("red") && !Hit(),
          "submerged enemy without sonar");
    Scene.Actors.push_back(Make("DEST", 0, 2));
    Scene.Actors.back().X += 3;
    Paint();
    Check(OnScreen("under.enemy.SUB.11") && Radar("red") && Hit(), "sonar reveals a translucent submarine");
    Scene.Actors.front().ExposedUntil = Scene.Frame + 1;
    Paint();
    Check(OnScreen("unit.SUB.11") && !OnScreen("under.enemy.SUB.11") && Hit(), "exposed submarine is opaque");

    Scene.Actors = {Make("GAGAP")};
    Scene.Gaps = {1};
    Paint();
    Check(ColorAt("black", CX, CY) && !OnScreen("enemy.GAGAP") && !Radar("red") && !Hit(),
          "powered gap hides its generator even on an explored map");
    Scene.Actors.push_back(Make("E1", 0, 2));
    Scene.Actors.back().X += 2;
    Paint();
    Check(!ColorAt("black", CX, CY) && OnScreen("enemy.GAGAP") && Radar("red") && Hit(),
          "friendly sight cuts an opening in the gap");
    Scene.Actors.pop_back();
    Scene.Houses[1].OutageUntil = Scene.Frame + 1;
    Paint();
    Check(!ColorAt("black", CX, CY) && OnScreen("enemy.GAGAP") && Radar("red") && Hit(),
          "enemy outage removes the gap");
    Scene.Houses[0].OutageUntil = Scene.Frame + 1;
    Paint();
    Check(!Radar("red") && Hit(), "player outage blanks radar independently from picking");

    // Both layers of the deployed vehicle use their own anchors and masks.
    // The separate gun is absent throughout the original buildup sequence.
    Scene.Gaps.clear();
    Scene.Houses[0].OutageUntil = 0;
    Scene.Actors = {Make("DMTK", 0)};
    auto& BaseTank = Scene.Actors.front();
    const int DeployedType = BaseTank.Type; // later fixtures replace the actor vector
    BaseTank.Direction = AtlasHeading(0);
    BaseTank.Build = Data.Rule("DMTK").BuildUp;
    Paint();
    Check(OnScreen("build.DMTK.make.0") && Painter.Parts.size() == 1 && Hit(), "tank buildup has no turret");
    BaseTank.Build = 0;
    Paint();
    const auto& Skirt = Painter.Atlas.at("build.DMTK");
    const int Centered = Skirt.Ay - (Skirt.H + 1) / 2;
    const auto At = [&](int Dx, int Dy) {
        Camera.MouseX = CX + Dx;
        Camera.MouseY = CY + Dy;
        return Painter.PickPixel(Scene, Camera);
    };
    Check(OnScreen("build.DMTK", Centered) && OnScreen("unit.MTNKGun.4", 3) &&
              Painter.Parts.size() == 2 && At(0, 7) == 1 && At(34, -9) == 1 &&
              ColorAt("green", CX, CY - (Skirt.H + 1) / 2 - 11),
          "deployed tank base, barrel tip and raised health bar");
    BaseTank.Gun = 0;
    Paint();
    Check(OnScreen("unit.MTNKGun.0", 3) && At(0, -25) == 1 && !At(34, -9), "gun rotates independently of base");
    BaseTank.Team = 1;
    BaseTank.Gun = AtlasHeading(0);
    Paint();
    Check(OnScreen("enemy.MTNKGun.4.red.0", 3) && At(34, -9) == 1, "deployed enemy turret team color");

    // The factory owns the draw order until release. Start its animation at
    // a nonzero frame so a global smoke/ring clock cannot satisfy the test.
    Scene.Actors = {Make("GAWEAP", 0), Make("MTNK", 0, 2)};
    auto& Plant = Scene.Actors.front();
    auto& Truck = Scene.Actors.back();
    Scene.Frame = Plant.SpawnFrame = 53;
    Plant.Bay.Vehicle = Truck.Serial;
    Truck.Egress.Plant = Plant.Serial;
    Truck.Egress.Track = true;
    Truck.Direction = AtlasHeading(0);
    Paint();
    Check(OnScreen("build.GAWEAP.door.idle") && OnScreen("build.GAWEAP.door.smoke.0") &&
              OnScreen("build.GAWEAP.door.ring.0") && !OnScreen("unit.MTNKHull.4") && Painter.Parts.size() == 3,
          "closed factory hides the new vehicle and its hit mask");
    const auto LayerIndex = [&](const std::string& Name) {
        const auto& Pic = Painter.Atlas.at(Name);
        const auto It = std::find_if(Painter.Batch.begin(), Painter.Batch.end(), [&](const FQuad& Q) {
            return Q.U == Pic.X && Q.V == Pic.Y && Q.SW == Pic.W && Q.SH == Pic.H;
        });
        Check(It != Painter.Batch.end(), "missing factory layer");
        return It - Painter.Batch.begin();
    };
    Plant.Bay.Phase = 1;
    Scene.Frame += 6;
    Paint();
    Check(LayerIndex("build.GAWEAP.door.opened") < LayerIndex("unit.MTNKHull.4") &&
              LayerIndex("unit.MTNKHull.4") < LayerIndex("unit.MTNKGun.4") &&
              LayerIndex("unit.MTNKGun.4") < LayerIndex("build.GAWEAP.door.front") &&
              LayerIndex("build.GAWEAP.door.front") < LayerIndex("build.GAWEAP.door.smoke.1") &&
              OnScreen("build.GAWEAP.door.ring.0") && Painter.Parts.size() == 6 && At(9, -6) == Plant.Serial,
          "factory foreground occludes the tank exactly once");
    Plant.Bay.Phase = 2;
    Plant.HP /= 2;
    Scene.Frame += 6;
    Paint();
    Check(OnScreen("build.GAWEAP.door.damaged.opened") && OnScreen("build.GAWEAP.door.damaged.front") &&
              OnScreen("build.GAWEAP.door.damaged.smoke.2") && OnScreen("build.GAWEAP.door.damaged.ring.1"),
          "half-health switches the factory, not the animation clock");
    Plant.Bay.Phase = 3;
    ++Plant.HP;
    Truck.X += 2;
    Paint();
    Check(OnScreen("build.GAWEAP.door.opened") && At(44, 25) == Plant.Serial && At(94, 18) == Truck.Serial,
          "factory masks win overlaps while the exposed barrel remains selectable");
    Plant.Bay.Phase = 4;
    Truck.Egress.Track = false;
    Paint();
    Check(OnScreen("build.GAWEAP.door.opened") && !OnScreen("build.GAWEAP.door.front") &&
              Painter.Parts.size() == 5 && At(44, 25) == Truck.Serial,
          "released vehicle returns to normal depth order before the door shuts");
    Plant.Primary = true;
    Plant.Rally = Key(Cell->X + 3, Cell->Y);
    Camera.Selected = {Plant.Serial};
    Camera.Lines = false;
    Paint();
    const auto Flag = Project(Data, Camera, float(Cell->X + 3), float(Cell->Y));
    Check(OnScreen("status.primary", -52) && ColorAt("yellow", Flag.X - 3, Flag.Y),
          "selected primary and rally flag survive order-line toggle");
    const auto& MapBounds = Data.Bounds;
    Camera.MouseX = 645 + int(std::round((Cell->Px - MapBounds.X) * 142. / MapBounds.Width));
    Camera.MouseY = 49 + int(std::round((Cell->Py - MapBounds.Y) * 109. / MapBounds.Height));
    Check(RadarTarget(Data, Scene, Camera) == Plant.Serial, "factory radar blip");
    Scene.Houses[0].OutageUntil = Scene.Frame + 10;
    Check(!RadarTarget(Data, Scene, Camera), "unpowered radar cannot target hidden blips");
    Scene.Houses[0].OutageUntil = 0;
    Camera.Selected.clear();
    Camera.Lines = true;
    Plant.Primary = false;
    Plant.Rally = -1;
    Plant.Team = 1;
    Plant.Bay = {};
    Paint();
    Check(OnScreen("enemy.GAWEAP.door.idle.red.0"), "closed factory uses enemy remap");
    Plant.Bay.Vehicle = Truck.Serial;
    Truck.Egress.Track = true;
    Plant.Selling = 1;
    Paint();
    Check(!OnScreen("build.GAWEAP.door.idle") && At(94, 18) == Truck.Serial,
          "sale bypasses factory layers and exposes the vehicle");

    // Exercise the real mouse/key path with MCV redeployment disabled.
    using K = HAL::EKey;
    using E = HAL::EWindowEvent;
    FController Tanks(Data, Script);
    Tanks.PickPixel = Game.PickPixel;
    const auto& TS = Tanks.Screen();
    const auto Tap = [&](K Key, K Modifier = K::Unknown) {
        FInputFrame Input{};
        if (Modifier != K::Unknown) Input.Events.push_back({.Type = E::KeyDown, .Key = Modifier});
        Input.Events.push_back({.Type = E::KeyDown, .Key = Key});
        Input.Events.push_back({.Type = E::KeyUp, .Key = Key});
        if (Modifier != K::Unknown) Input.Events.push_back({.Type = E::KeyUp, .Key = Modifier});
        Tanks.Handle(Input, 0);
    };
    const auto Setup = [&](EButton Action) {
        const auto I = std::find_if(TS.Buttons.begin(), TS.Buttons.end(), [&](const auto& B) { return B.Action == Action; });
        Check(I != TS.Buttons.end(), "tank setup button");
        const int Px = I->X + I->W / 2, Py = I->Y + I->H / 2;
        Tanks.Down(Px, Py);
        Tanks.Up(Px, Py);
    };
    Tap(K::Enter);
    Tap(K::Enter);
    for (int I = 0; I < 9 && TS.Options.Country != 0; ++I) Setup(EButton::Country);
    if (TS.Options.Redeploy) Setup(EButton::Redeploy);
    Tap(K::Enter);
    Tanks.AdvanceUI(BriefingSeconds);
    const auto& Match = Tanks.View();
    const auto Candidate = std::find_if(Match.Actors.begin(), Match.Actors.end(), [&](const FActor& A) {
        return !A.Team && Data.Rules[A.Type].Id == "MTNK" &&
               CanPlace(Data, Match, 0, DeployedType, int(A.X), int(A.Y), A.Serial);
    });
    Check(!TS.Options.Redeploy && Candidate != Match.Actors.end(), "starting deployable tank");
    const int TankId = Candidate->Serial;
    const auto [Tx, Ty] = Project(Data, TS, Candidate->X, Candidate->Y);
    const auto Tank = [&]() -> const FActor& {
        const auto* A = Actor(Match, TankId);
        Check(A != nullptr, "serial survives tank transformation");
        return *A;
    };
    const auto TankSelected = [&] { return TS.Selected.size() == 1 && TS.Selected.front() == TankId; };
    const auto TankClick = [&](bool Right = false) {
        Tanks.Down(Tx, Ty, Right);
        Tanks.Up(Tx, Ty);
    };
    const auto Hover = [&] {
        (void)Painter.Paint(Data, Match, TS);
        Tanks.Move(Tx, Ty);
        Tanks.AdvanceUI(.5);
        return TS.CursorIcon;
    };
    Hover();
    TankClick();
    Tap(K::Digit1, K::LeftControl);
    int Mode = Hover();
    Check(TankSelected() && Mode >= 110 && Mode < 119, "selected mobile tank deployment cursor");
    TankClick();
    Tanks.Tick();
    Check(TankSelected() && Tank().Type == DeployedType && Tank().Build > 0, "second click starts tank deployment");
    Tap(K::D);
    Tanks.Tick(Tank().Build);
    Check(TankSelected() && Tank().Type == DeployedType && !Tank().Build, "cannot pack during buildup");
    TankClick(true);
    Tap(K::Digit1);
    Mode = Hover();
    Check(TankSelected() && Mode >= 110 && Mode < 119, "deployed tank group recall and pack cursor");
    Tap(K::K);
    Check(Hover() == 190, "deployed tank rejects repair");
    Tap(K::L);
    Check(Hover() == 149, "deployed tank rejects sale");
    Tap(K::D);
    Tanks.Tick();
    Check(TankSelected() && Data.Rules[Tank().Type].Id == "MTNK", "D packs the tank");
    TankClick(true);
    Tap(K::Digit1);
    Check(TankSelected(), "mobile tank keeps group after packing");
    Draw();
    std::puts("PASS picking: transparent and solid pixels, camera pan, three infantry per cell, box and foundation.");
    std::puts("PASS concealment: disguise tint and masks, spy detection, camouflage, sonar, gap and radar outages.");
    std::puts("PASS tank picking: buildup, base and gun masks, cursors, repeat click, D and group recall.");
    std::puts("PASS factory picking: door phases, damage, foreground, smoke, ring, release and sale.");
}
} // namespace Maho::Skirmish
