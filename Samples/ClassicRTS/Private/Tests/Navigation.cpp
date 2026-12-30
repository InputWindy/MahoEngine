#include "UI/Controller.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace Maho::Skirmish
{
void VerifyNavigation(FCatalog& Data, const std::string& Script)
{
    using K = HAL::EKey;
    using E = HAL::EWindowEvent;
    const auto Check = [](bool Ok, const char* What) {
        if (!Ok) throw std::runtime_error(std::string("navigation: ") + What);
    };
    FCatalog Land = Data;
    FController Game(Land, Script);
    Game.S.Options.Country = 7;
    Game.S.Options.Units = 6;
    Game.Activate({EButton::Start});
    Game.AdvanceUI(BriefingSeconds);
    const auto& S = Game.Screen();
    const auto Press = [&](K Key, K Modifier = K::Unknown) {
        FInputFrame Event{};
        if (Modifier != K::Unknown) Event.Events.push_back({.Type = E::KeyDown, .Key = Modifier});
        Event.Events.push_back({.Type = E::KeyDown, .Key = Key});
        Event.Events.push_back({.Type = E::KeyUp, .Key = Key});
        if (Modifier != K::Unknown) Event.Events.push_back({.Type = E::KeyUp, .Key = Modifier});
        Game.Handle(Event, 0);
    };
    const auto Camera = [&]() { return std::pair{S.CameraX, S.CameraY}; };
    const auto Expected = [&](const FCell& C) {
        const auto& B = Land.Bounds;
        return std::pair{std::clamp(C.Px - 324, B.X, B.X + B.Width - FieldWidth),
                         std::clamp(C.Py - 230, B.Y, B.Y + B.Height - FieldHeight)};
    };
    const auto Position = [&](int Id) -> const FCell& {
        const auto* A = Actor(Game.View(), Id);
        if (!A) throw std::runtime_error("navigation: lost unit");
        auto* C = Land.Cell(int(std::round(A->X)), int(std::round(A->Y)));
        if (!C) throw std::runtime_error("navigation: unit outside map");
        return *C;
    };
    const auto Original = Camera();
    Press(K::F4, K::LeftControl);
    Game.Pan(333, 271);
    Press(K::F4);
    Check(Camera() == Original && S.Bookmarks[3].Set, "save and recall bookmark");
    Press(K::F3);
    Check(Camera() == Original && !S.Bookmarks[2].Set && S.HintUntil > S.UISeconds, "unset bookmark");
    Press(K::P);
    auto Army = S.Selected;
    Check(Army.size() >= 2, "army selection");
    Press(K::Digit1, K::RightControl);
    const int FirstVisible = Army.front();
    std::sort(Army.begin(), Army.end());
    Check(Game.Groups[0] == Army, "group follows object order");
    Press(K::N);
    Check(S.Selected.size() == 1 && S.Selected.front() != FirstVisible, "next unit");
    Press(K::M);
    Check(S.Selected.size() == 1 && S.Selected.front() == FirstVisible, "previous unit");
    const auto Unit = Army.front();
    const auto Centered = Expected(Position(Unit));
    Game.Pan(820, 730);
    const auto Away = Camera();
    Press(K::Digit1);
    Check(S.Selected == Army && Camera() == Away, "single group recall");
    Game.AdvanceUI(.2);
    Press(K::Digit1);
    Check(Camera() == Centered, "repeat group recall centers");
    Game.Pan(820, 730);
    // N/M ended on the first screen-drawn unit. Group recall instead centers
    // on the first registry member, so these two pans can start at different cells.
    const auto AfterRecallPan = Camera();
    Check(AfterRecallPan != Centered, "camera must leave the group before expiry check");
    Game.AdvanceUI(.6);
    Press(K::Digit1);
    Check(Camera() == AfterRecallPan && S.Selected == Army, "expired double-tap");
    Press(K::Digit1, K::LeftAlt);
    Check(Camera() == Centered, "Alt group camera");
    const auto Other = Army.back();
    Game.S.Selected = {Other, Unit, Unit, Game.View().Houses[1].Home};
    Press(K::Digit2, K::LeftControl);
    Check(Game.Groups[1] == std::vector<int>{Unit, Other} && Game.Groups[0].size() == Army.size() - 2 &&
              std::none_of(Game.Groups[0].begin(), Game.Groups[0].end(), [&](int Id) {
                  return Id == Other || Id == Unit;
              }), "group members exclusive, unique and friendly");
    Game.S.Selected = {Unit};
    Press(K::Digit3, K::LeftControl);
    Check(Game.Groups[1] == std::vector<int>{Other} && Game.Groups[2] == std::vector<int>{Unit},
          "move one member to another group");
    Press(K::Digit2, K::LeftShift);
    Press(K::Digit2, K::LeftShift);
    Check(S.Selected == std::vector<int>{Unit, Other}, "append group exactly once");
    Press(K::Digit2, K::LeftAlt);
    Check(S.Selected == std::vector<int>{Other} && Camera() == Expected(Position(Other)),
          "Alt replaces selection when first member differs");
    Game.S.Selected = {Other, Unit};
    Press(K::Digit2, K::LeftAlt);
    Check(S.Selected == std::vector<int>{Other, Unit}, "Alt retains same leading group");
    Game.S.Selected.clear();
    Press(K::Digit3, K::LeftControl);
    Check(Game.Groups[2].empty() && Game.Groups[1] == std::vector<int>{Other}, "record empty group");
    Game.S.Selected = {Unit};
    Press(K::Digit3);
    Check(S.Selected.empty(), "recall empty group");
    Game.CameraOn(Unit);
    Game.S.Selected = {Game.View().Houses[0].Home};
    Press(K::P, K::LeftShift);
    Check(S.Selected.front() == Game.View().Houses[0].Home && S.Selected.size() > 1,
          "Shift P retains noncombat selection");
    Game.S.Selected = {Unit};
    FInputFrame Hold{};
    Hold.Events.push_back({.Type = E::KeyDown, .Key = K::T});
    Hold.KeysDown.set(unsigned(K::T));
    Game.Handle(Hold, 0);
    Game.AdvanceUI(.6);
    Hold.Events = {{.Type = E::KeyUp, .Key = K::T}};
    Hold.KeysDown.reset();
    Game.Handle(Hold, 0);
    Check(S.Selected == std::vector<int>{Unit}, "long T does not select");
    Press(K::T);
    Check(!S.Selected.empty(), "same type in viewport");
    Press(K::T);
    const int Kind = Actor(Game.View(), Unit)->Type;
    const auto Count = std::count_if(Game.View().Actors.begin(), Game.View().Actors.end(),
                                     [&](const auto& A) { return A.Team == 0 && A.Type == Kind; });
    Check(S.Selected.size() == std::size_t(Count), "all units of selected type");
    const auto Healthy = S.Selected;
    for (auto Key : {K::U, K::Y})
    {
        Press(Key);
        Check(S.Selected.empty(), "classic first empty subset");
        Game.AdvanceUI(.7);
        Press(Key);
        Check(S.Selected.empty(), "classic second empty subset");
        Press(Key);
        Check(S.Selected == Healthy, "classic subset cycle has no double-tap timer");
        Press(Key, K::LeftShift);
        Check(S.Selected == Healthy, "append subset");
    }
    Game.S.Classic = false;
    Press(K::U);
    Check(S.Selected == Healthy, "modern skip empty subsets");
    Game.S.Classic = true;
    Press(K::F);
    Check(S.Following == S.Selected.front(), "begin following");
    Game.Pan(5, 0);
    Check(S.Following == 0, "manual camera cancels follow");
    Press(K::F);
    Game.S.Selected.clear();
    Game.Tick();
    Check(!S.Following, "deselect cancels follow");

    Press(K::B, K::LeftControl);
    Press(K::M, K::LeftControl);
    Check(S.AlwaysBars && S.Muted && !S.Marking, "modifier preferences");
    Press(K::H);
    Game.Move(324, 230);
    Check(S.CellX >= 0, "base camera");
    for (int I = 0; I < 9; ++I)
    {
        Press(K::B);
        Game.Down(324, 230);
        Game.Up(324, 230);
    }
    Check(!S.Marking && S.Markers.size() == 8, "marker cap");
    Press(K::Delete);
    Check(S.Markers.size() == 7, "remove marker");
    Press(K::B);
    Press(K::Escape);
    Check(!S.Marking && S.Page == EPage::Battle, "cancel marker");

    const auto& A = Land.Starts[0];
    const auto& B = Land.Starts[1];
    const std::array Events{FEffect{float(A.X), float(A.Y), 0, "alarm"},
                            FEffect{float(A.X + 1), float(A.Y), 0, "alarm"},
                            FEffect{float(B.X), float(B.Y), 0, "alarm"}};
    Game.RecordAlarms(Events);
    Check(S.Reports.size() == 2, "nearby hit suppression");
    Press(K::Space);
    Check(S.Page == EPage::Battle && Camera() == Expected(B), "recent alarm");
    Press(K::Space);
    Check(Camera() == Expected(A), "cycle alarms");
    Game.AdvanceUI(1.7);
    Press(K::Space);
    Check(Camera() == Expected(B), "alarm cycle timeout");
    Press(K::Space, K::LeftShift);
    Check(S.Page == EPage::Pause, "pause with active reports");
    Press(K::Pause);
    Check(S.Page == EPage::Battle, "resume");
    unsigned Seed = 2;
    Game.NewSeed = [&] { return Seed++; };
    Game.Activate({EButton::Start});
    Game.AdvanceUI(BriefingSeconds);
    const auto& Player = Game.View().Houses[0];
    Check(S.Options.Seed == 2 && Player.StartX == B.X && Player.StartY == B.Y &&
              S.CameraX == B.Px - 316 && S.CameraY == B.Py - 200, "camera on random second spawn");
    const auto InitialBoxes = Game.View().Crates;
    Game.Pan(320, 50);
    Game.Tick(60);
    Game.Activate({EButton::Restart});
    Game.AdvanceUI(BriefingSeconds);
    Check(Seed == 3 && S.Options.Seed == 2 && Game.View().Crates == InitialBoxes &&
              S.CameraX == B.Px - 316 && S.CameraY == B.Py - 200, "restart must preserve seed and home");
    Game.Activate({EButton::Start});
    Game.AdvanceUI(BriefingSeconds);
    Check(Seed == 4 && S.Options.Seed == 3 && Game.View().Houses[0].StartX == A.X &&
              Game.View().Houses[0].StartY == A.Y && S.CameraX == A.Px - 316 && S.CameraY == A.Py - 200,
          "new battle must draw a fresh seed");
    std::puts("PASS starting camera: random second site, restart with same seed, new battle with fresh seed.");
    std::puts("PASS navigation: groups, bookmarks, follow, subsets, markers, alarm cycling and pause.");
}
} // namespace Maho::Skirmish
