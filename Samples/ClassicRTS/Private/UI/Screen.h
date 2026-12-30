#pragma once
#include "Model/Match.h"
#include "UI/Bindings.h"
#include <cmath>

namespace Maho::Skirmish
{
// Shared by world projection, hit testing, camera bounds and the radar rectangle.
inline constexpr int FieldWidth = 632, FieldHeight = 568;
inline constexpr std::array FooterIcons{0, 1, 3, 4, 6, 9};
inline constexpr double BriefingSeconds = 1.45;
inline constexpr const char* Countries[] = {"美國", "韓國", "法國", "德國", "英國", "利比亞", "伊拉克", "中國", "蘇俄"};

enum class EPage
{
    Title,
    Solo,
    Setup,
    Maps,
    Files,
    Loading,
    Battle,
    Pause,
    Results
};
enum class EButton
{
    Solo,
    Skirmish,
    Back,
    Quit,
    Start,
    OpenMaps,
    SelectMap,
    ConfirmMap,
    MapPage,
    SaveGame,
    LoadGame,
    FileSlot,
    Crates,
    Fast,
    Redeploy,
    Country,
    Enemy,
    Pace,
    Credits,
    Count,
    Difficulty,
    Super,
    Pause,
    Preferences,
    Setting,
    Resume,
    Restart,
    Menu,
    Sell,
    Repair,
    Tab,
    Produce,
    Special,
    Scroll,
    Command,
    FoldBar,
    Keyboard,
    KeySlot,
    BindKey,
    ResetKeys,
    Surrender,
    CancelSurrender,
    Results,
    Continue
};
struct FButton
{
    EButton Action;
    int X, Y, W, H;
    int Value{};
    std::string Label;
    bool Contains(int Px, int Py) const { return Px >= X && Px < X + W && Py >= Y && Py < Y + H; }
};
struct FAlarm
{
    int X{}, Y{}, Frame{};
};
struct FBookmark
{
    int X{}, Y{};
    bool Set{};
};
struct FRoutePoint
{
    int X{}, Y{}, Target{};
    EAction Action{};
    bool Terminal{};
};
struct FRouteDraft
{
    static constexpr int Limit = 16;
    std::vector<int> Members;
    std::vector<FRoutePoint> Points;
    int Loop{-1};
    [[nodiscard]] bool Active() const { return !Members.empty(); }
};
struct FControls
{
    bool AlwaysBars{}, Muted{}, Lines{true}, Classic{true}, Hints{true};
    int EffectsVolume{7}, SpeechVolume{10}, CameraSpeed{6};
    FBindings Keys;
    bool operator==(const FControls&) const = default;
};
struct FScreen : FControls
{
    EPage Page = EPage::Title;
    FOptions Options;
    EPage ReturnTo = EPage::Title;
    int MapChoice{}, MapFirst{}, ChronoSource{-1};
    bool Saving{}, Adjusting{}, ConfirmSurrender{};
    bool EditingKeys{}, BarFolded{}, ButtonDraft{}, RouteHeld{};
    int KeyIndex{};
    char PendingKey{};
    std::array<bool, 2> TeamAvailable{};
    std::string Notice;
    int MouseX{}, MouseY{}, DownX{}, DownY{}, CameraX{}, CameraY{}, Tab{}, Scroll{}, Speed = 5;
    double UISeconds{}, LoadTime{}, HoverAt{};
    [[nodiscard]] bool ShowTooltip() const
    {
        return Hints && MouseInside && !Pressed && !Panning && !Drag && UISeconds - HoverAt > .5 &&
               (Placing < 0 || MouseX >= FieldWidth);
    }
    std::array<FBookmark, 4> Bookmarks;
    std::vector<int> Markers;
    std::vector<FAlarm> Reports;
    int Following{}, CheerUntil{};
    bool Marking{};
    std::string NavigationHint;
    double HintUntil{};
    int CursorIcon{-1}, CursorId{-1}, CursorHotX{}, CursorHotY{};
    double CursorStart{};
    bool CursorFocused{true};
    int PingX{}, PingY{}, PingUntil{};
    FRouteDraft Route;
    bool Panning{}, MouseInside{}, HostilePing{};
    std::array<bool, 4> HasProduction{};
    [[nodiscard]] int TicksPerSecond() const
    {
        constexpr int Rates[] = {8, 10, 15, 20, 30, 45, 90};
        return Rates[Speed];
    }
    bool Drag{}, Selling{}, Repairing{}, Pressed{}, Assault{};
    int Placing = -1, CellX = -1, CellY = -1;
    bool ValidPlot{};
    std::string Targeting;
    std::vector<int> Selected;
    std::vector<FButton> Buttons;
    [[nodiscard]] const FButton* Hit(int X, int Y) const
    {
        for (auto I = Buttons.rbegin(); I != Buttons.rend(); ++I)
            if (I->Contains(X, Y)) return &*I;
        return nullptr;
    }
};

void LayoutBattle(const FCatalog& Data, const FView& V, FScreen& S);
struct FEdgePan
{
    int DX{}, DY{}, Id{};
};
FEdgePan EdgePan(const FCatalog& Data, const FScreen& S);
int RadarTarget(const FCatalog& Data, const FView& View, const FScreen& S);

struct FPoint
{
    int X, Y;
};

// Use the fractional offset for every consumer. Multiple infantry may occupy
// the same map cell. Web Math.round resolves half-pixels toward positive infinity.
inline FPoint Project(const FCatalog& Data, const FScreen& S, float X, float Y)
{
    const auto* C = Data.Cell(int(std::round(X)), int(std::round(Y)));
    if (!C) return {-10000, -10000};
    const float Dx = X - float(C->X), Dy = Y - float(C->Y);
    return {C->Px + int(std::floor((Dx - Dy) * 30 + .5f)) - S.CameraX,
            C->Py + int(std::floor((Dx + Dy) * 15 + .5f)) - S.CameraY};
}
} // namespace Maho::Skirmish
