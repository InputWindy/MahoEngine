#include "UI/Controller.h"

#include <algorithm>
#include <bitset>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
namespace FS = std::filesystem;

// controls.cfg is a sibling of Saves. Isolate their common parent before
// creating any controller, including the one used to check a fresh read.
struct FTestPreferences
{
    FS::path& Active;
    const FS::path Root;
    FS::path Previous;

    explicit FTestPreferences(FS::path& Folder)
        : Active(Folder),
          Root(FS::current_path() /
               ("MahoBindings-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))),
          Previous(Root / "Saves")
    {
        if (!FS::create_directory(Root)) throw std::runtime_error("cannot isolate binding preferences");
        Active.swap(Previous);
    }
    ~FTestPreferences()
    {
        Active.swap(Previous);
        std::error_code Ignored;
        FS::remove_all(Root, Ignored);
    }
};
} // namespace

void VerifyBindings(const FCatalog& Data)
{
    using K = HAL::EKey;
    using E = HAL::EWindowEvent;
    using B = EButton;
    const auto Check = [](bool Ok, const char* What) {
        if (!Ok) throw std::runtime_error(std::string("bindings: ") + What);
    };
    FTestPreferences Isolate(FController::SaveDirectory());
    const auto File = Isolate.Root / "controls.cfg";
    Check(FController::SaveDirectory().parent_path() == Isolate.Root, "settings outside test folder");
    FCatalog Land = Data;
    if (Land.LoadedMapIndex != 0) Land.LoadMap(0);
    constexpr auto Observer = R"lua(
        Maho.GameplayFeature {
            Name="Observer", Order=10, Before={"Battle"},
            OnFixedTick=function(ctx) end
        }
    )lua";
    FController Game(Land, Observer);
    const auto& S = Game.Screen();
    constexpr std::string_view Defaults = "DXSGAHPTZQWERLKBMFNUYC";
    static_assert(Defaults.size() == FBindings::Count);
    const auto VerifyKeys = [&](std::string_view Expected) {
        for (int I = 0; I < FBindings::Count; ++I)
            Check(S.Keys.Key(I) == Expected[I] && S.Keys.Find(Expected[I]) == I, "key order or reverse lookup");
    };

    // A duplicate must not steal another action's valid saved letter.
    constexpr auto Legacy = "2 3 4 0 1 1 1 0\n";
    std::ofstream(File) << Legacy << "keys XX?D\n";
    Game.ReadControls();
    Check(S.Keys.Key(0) == 'X' && S.Keys.Key(1) == 'A' && S.Keys.Key(2) == 'S' && S.Keys.Key(3) == 'D',
          "duplicate, invalid and missing bindings");
    for (int I = 0; I < FBindings::Count; ++I)
        Check(S.Keys.Find(S.Keys.Key(I)) == I, "duplicate after restoring partial file");
    std::ofstream(File) << Legacy;
    Game.ReadControls();
    VerifyKeys(Defaults);
    Check(S.CameraSpeed == 2 && S.EffectsVolume == 3 && S.SpeechVolume == 4 && !S.Lines && S.Hints &&
              S.AlwaysBars && S.Classic && !S.Muted, "legacy preferences");
    const FControls Original = S;

    std::bitset<256> Held;
    const auto Key = [&](K Code, bool Down) {
        FInputFrame Frame{};
        Held.set(unsigned(Code), Down);
        Frame.KeysDown = Held;
        Frame.Events.push_back({.Type = Down ? E::KeyDown : E::KeyUp, .Key = Code});
        Game.Handle(Frame, 0);
    };
    const auto Tap = [&](K Code) {
        Key(Code, true);
        Key(Code, false);
    };
    const auto Click = [&](double X, double Y) {
        FInputFrame Frame{};
        Frame.KeysDown = Held;
        Frame.Events.push_back({.Type = E::MouseMove, .X = X, .Y = Y});
        Frame.Events.push_back({.Type = E::MouseDown, .X = X, .Y = Y, .Button = HAL::EMouseButton::Left});
        Frame.Events.push_back({.Type = E::MouseUp, .X = X, .Y = Y, .Button = HAL::EMouseButton::Left});
        Game.Handle(Frame, 0);
    };
    const auto Hit = [&](B Action, int Index = 0) {
        const auto It = std::find_if(S.Buttons.begin(), S.Buttons.end(), [&](const FButton& Button) {
            return Button.Action == Action && Button.Value == Index;
        });
        Check(It != S.Buttons.end(), "missing keyboard control");
        Click(It->X + It->W / 2, It->Y + It->H / 2);
    };
    const auto Open = [&] {
        Hit(B::Pause);
        Hit(B::Preferences);
        Hit(B::Keyboard);
        Check(S.Page == EPage::Pause && S.EditingKeys && !S.PendingKey, "keyboard page");
    };
    const auto Close = [&] {
        Tap(K::Escape);
        Check(S.Page == EPage::Pause && S.Adjusting && !S.EditingKeys, "escape to preferences");
        Tap(K::Escape);
        Check(S.Page == EPage::Pause && !S.Adjusting, "escape to pause");
        Hit(B::Resume);
        Check(S.Page == EPage::Battle, "resume after editing");
    };

    Game.S.Options = {.Country = 7, .Enemy = 0, .Units = 10, .Crates = false, .Seed = 1};
    for (int I = 0; I < 3; ++I) Tap(K::Enter);
    Game.AdvanceUI(BriefingSeconds);
    Check(S.Page == EPage::Battle && Game.Save(1), "save before remapping");
    Open();
    for (int I = 0; I < FBindings::Count; ++I)
    {
        Hit(B::KeySlot, I);
        Check(S.KeyIndex == I, "unreachable action row");
    }
    Hit(B::KeySlot, 0);
    for (K Modifier : {K::LeftControl, K::RightControl, K::LeftAlt, K::RightAlt, K::LeftMeta, K::RightMeta})
    {
        Key(Modifier, true);
        Tap(K::V);
        Key(Modifier, false);
        Check(!S.PendingKey, "recorded a modified key");
    }
    Tap(K::Digit1);
    Hit(B::BindKey);
    Check(!S.PendingKey && S.Keys.Key(0) == 'D', "non-letter assigned");
    Tap(K::V);
    Check(S.PendingKey == 'V' && S.Keys.Key(0) == 'D', "binding applied before confirmation");
    Hit(B::BindKey);
    Check(!S.PendingKey && S.Keys.Find('D') == -1 && S.Keys.Key(0) == 'V', "assign unused letter");
    Hit(B::KeySlot, 7);
    Tap(K::Z);
    Check(S.PendingKey == 'Z' && S.Keys.Key(8) == 'Z', "swap applied before confirmation");
    Hit(B::BindKey);
    VerifyKeys("VXSGAHPZTQWERLKBMFNUYC");
    Check(S.Keys.Hint("部署 (D) (T) (Z)") == "部署 (V) (Z) (T)", "shortcut hints");
    Tap(K::I);
    Close();
    VerifyKeys("VXSGAHPZTQWERLKBMFNUYC");
    Check(Game.Session->Orders().empty() && !S.Route.Active(), "editor leaked an order");
    const FControls Custom = S;
    Game.WriteControls();
    FController Fresh(Land, Observer);
    Fresh.ReadControls();
    Check(static_cast<const FControls&>(Fresh.Screen()) == Custom, "new preferences round trip");
    Check(Game.Load(1) && static_cast<const FControls&>(S) == Custom, "loading a match replaced new bindings");

    // Select one of several troops of the same type. T and Z now have each
    // other's physical release events, including the long-press cutoff.
    bool Pair = false;
    for (int I = 0; I < 12 && !Pair; ++I)
    {
        Tap(K::N);
        Check(S.Selected.size() == 1, "cycle selection");
        const auto* Selected = Actor(Game.View(), S.Selected.front());
        Check(Selected != nullptr, "selected a missing unit");
        const auto Visible = Game.ScreenTroops();
        Pair = std::count_if(Visible.begin(), Visible.end(), [&](int Id) {
            const auto* Unit = Actor(Game.View(), Id);
            return Unit && Unit->Type == Selected->Type;
        }) >= 2;
    }
    Check(Pair, "no matching troops on screen");
    Key(K::Z, true);
    Game.AdvanceUI(.6);
    Key(K::Z, false);
    Check(!S.Route.Active() && S.Selected.size() == 1, "long selection press");
    Key(K::Z, true);
    Check(!S.Route.Active() && S.Selected.size() == 1, "same type expanded on key down");
    Key(K::Z, false);
    Check(S.Selected.size() > 1, "same type did not expand on release");
    const auto Members = S.Selected;
    Key(K::T, true);
    Check(S.Route.Members == Members, "reassigned route did not begin");
    for (const auto& Cell : Land.Cells)
    {
        const int X = Cell.Px - S.CameraX, Y = Cell.Py - S.CameraY;
        if (!Cell.Inside || !Cell.Walk || Cell.Water || X < 40 || X > 580 || Y < 65 || Y > 490 ||
            Land.Ground(Cell.Px, Cell.Py) != &Cell) continue;
        Game.Move(X, Y);
        if (Game.Pick()) continue;
        Click(X, Y);
        break;
    }
    Check(S.Route.Points.size() == 1 && Game.Session->Orders().empty(), "route committed before release");
    Key(K::T, false);
    const auto Log = Game.Session->Orders();
    Check(!S.Route.Active() && Log.size() == Members.size(), "route did not commit on release");
    for (std::size_t I = 0; I < Members.size(); ++I)
        Check(Log[I].Order.Planned && Log[I].Order.RouteStart && Log[I].Order.Subject == Members[I] &&
                  Log[I].Order.Action == EAction::QueueMove, "wrong planned command");
    FInputFrame Snapshot{};
    Snapshot.KeysDown.set(unsigned(K::T));
    Game.Handle(Snapshot, 0);
    Check(S.Route.Active(), "missing reassigned held-key route");
    Game.Handle(FInputFrame{}, 0);
    Check(!S.Route.Active(), "held-key route not released");

    const int Home = Game.View().Houses[0].Home;
    for (std::size_t I = 0; I < Game.View().Actors.size(); ++I)
    {
        Tap(K::N);
        if (S.Selected.size() == 1 && S.Selected.front() == Home) break;
    }
    Check(S.Selected == std::vector<int>{Home}, "select construction vehicle");
    Tap(K::D);
    Check(Game.Session->Orders().size() == Members.size(), "unassigned key dispatched");
    Tap(K::V);
    Check(Game.Session->Orders().size() == Members.size() + 1 &&
              Game.Session->Orders().back().Order.Action == EAction::Deploy &&
              Game.Session->Orders().back().Order.Subject == Home, "new deployment key ignored");
    Game.Tick();
    const auto* Yard = Actor(Game.View(), Home);
    Check(Yard && Land.Rules[Yard->Type].Building, "deployment did not reach simulation");

    Open();
    Tap(K::V);
    Hit(B::ResetKeys);
    Check(!S.PendingKey && static_cast<const FControls&>(S) == Original, "reset changed other preferences");
    Close();
    Game.WriteControls();
    Fresh.ReadControls();
    Check(static_cast<const FControls&>(Fresh.Screen()) == Original, "reset not persisted");
    std::printf("PASS bindings: %d rows, V deploy, T/Z swap and release, %zu planned moves, reset and legacy config.\n",
                FBindings::Count, Members.size());
}
} // namespace Maho::Skirmish
