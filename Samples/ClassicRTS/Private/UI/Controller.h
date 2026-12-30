#pragma once
#include "Gameplay/Session.h"
#include "UI/Screen.h"
#include <Input/IInputFrames.h>
#include <functional>
#include <optional>

namespace Maho::Skirmish
{
class FController
{
  public:
    FController(FCatalog& Data, std::string Script);
    void Handle(const FInputFrame& Frame, double DeltaSeconds = 1.0 / 60.0);
    void Move(int X, int Y);
    void Down(int X, int Y, bool Right = false);
    void Up(int X, int Y);
    void KeyPress(HAL::EKey Key);
    void AdvanceUI(double Seconds);
    void Tick(int Count = 1);
    void Pan(int X, int Y);
    bool Save(int Slot);
    bool Load(int Slot);
    static bool HasSave(int Slot);
    void ReadControls();
    void WriteControls() const;
    [[nodiscard]] const FScreen& Screen() const { return S; }
    [[nodiscard]] const FView& View() const { return Session ? Session->View() : Empty; }
    bool Quit{};
    std::function<void(std::string_view)> Sound;
    std::function<unsigned()> NewSeed;
    std::function<bool()> ToggleFullscreen;
    std::function<int(const FView&, const FScreen&)> PickPixel;

  private:
    friend void VerifySaves(const FCatalog&, const std::string&);
    friend void VerifyNavigation(FCatalog&, const std::string&);
    friend void VerifyCommandInput(const FCatalog&);
    friend void VerifyFooter(const FCatalog&);
    friend void VerifyBindings(const FCatalog&);
    static std::filesystem::path& SaveDirectory();
    static std::filesystem::path SavePath(int Slot);
    FCatalog& Data;
    std::string Source;
    FScreen S;
    FView Empty;
    std::unique_ptr<FSession> Session;
    std::optional<FButton> Held;
    bool RightDown{}, RadarDrag{};
    HAL::EMouseButton PanButton = HAL::EMouseButton::Unknown;
    int PanOriginX{}, PanOriginY{};
    int LastPick{};
    double LastPickTime{-1};
    double LastMapClick{-1};
    void BeginPan(int X, int Y, HAL::EMouseButton Button);
    void CancelPointer();
    std::bitset<256> HeldKeys;
    std::array<std::vector<int>, 10> Groups;
    struct FNavigation
    {
        HAL::EKey Previous = HAL::EKey::Unknown;
        double LastKey{-1}, LastAlarm{-2};
        std::size_t AlarmIndex{}, Cycle{};
        HAL::EKey SubsetKey = HAL::EKey::Unknown;
        std::vector<int> SubsetPool, LastSubset;
        HAL::EKey ExpandedKey = HAL::EKey::Unknown;
        std::vector<int> Expanded;
        double TypeDown{-1};
    } Navigation;
    bool Navigate(HAL::EKey Key);
    void NumberGroup(int Index, bool Repeated = false, bool Keyboard = false);
    void AssignGroup(int Index);
    std::vector<int> MembersOf(int Index) const;
    void Footer(int Id, bool Right);
    void Hint(std::string Message);
    bool CanAssault() const;
    bool Guardable(const FActor& Unit) const;
    void DeploySelection();
    bool Selectable(const FActor& A) const;
    std::vector<int> ScreenTroops() const;
    void SelectSubset(HAL::EKey Key, bool Extend);
    void ExpandSelection(HAL::EKey Key, bool Extend);
    void ReleaseType();
    void CameraOn(int Serial);
    void CameraAt(int X, int Y);
    void Follow();
    void MarkField();
    void RecordAlarms(std::span<const FEffect> Effects);
    void Scatter();
    bool RouteKey(HAL::EKey Key);
    void StageRoute(const FCell& Cell, const FActor* Target, EAction Mode);
    void UndoRoutePoint();
    void FinishRoute(bool Commit);
    bool SnapshotRoute{};
    static bool CanForceAttack(const FRule& Rule);
    void GroupOrder(const FCell& Destination, const FActor* Target, EAction Mode, bool Queue);
    int PointerIcon() const;
    void Layout();
    void Activate(FButton B, bool Right = false);
    void ResetMode();
    void Play(std::string_view Id)
    {
        if (Sound && !S.Muted) Sound(Id);
    }
    void AtField(bool FromRadar = false);
    void Center();
    void Radar(int X, int Y);
    void SelectAll();
    void UpdatePlot();
    const FActor* Pick() const;
};
} // namespace Maho::Skirmish
