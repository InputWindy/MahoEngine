#include "UI/Controller.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace Maho::Skirmish
{
namespace
{
using B = EButton;
using K = HAL::EKey;
using M = HAL::EMouseButton;
constexpr int CanvasWidth = 800, CanvasHeight = 600;
constexpr int MapRows = 13;
// A vehicle hidden inside its closed bay has no independent hit area.
// While the door is open, its exposed pixels are registered by the plant.
bool InsideBay(const FView& V, const FActor& Unit, bool ClosedOnly)
{
    if (!Unit.Egress.Track) return false;
    const auto* Plant = Actor(V, Unit.Egress.Plant);
    return Plant && Plant->HP > 0 && !Plant->Selling && !Plant->Riding && Plant->Bay.Vehicle == Unit.Serial &&
           (!ClosedOnly || !Plant->Bay.Phase);
}
bool MapNavigation(K Key)
{
    return Key == K::Up || Key == K::Down || Key == K::PageUp || Key == K::PageDown ||
           Key == K::Home || Key == K::End;
}
constexpr const char* Levels[] = {"", "簡單", "中等", "冷酷"};
bool Field(int X, int Y)
{
    return X >= 0 && Y >= 0 && X < FieldWidth && Y < FieldHeight;
}
bool FooterArea(int X, int Y)
{
    return X >= 0 && X < FieldWidth && Y >= FieldHeight && Y < CanvasHeight;
}
bool Mini(int X, int Y)
{
    return X >= 645 && Y >= 49 && X < 787 && Y < 158;
}
} // namespace

FController::FController(FCatalog& In, std::string Script) : Data(In), Source(std::move(Script))
{
    S.Options.Enemy = 0;
    S.Options.Units = 10;
    Layout();
}

namespace
{
auto ButtonWriter(FScreen& S)
{
    S.Buttons.clear();
    return [&S](B Act, int X, int Y, int W, int H, std::string Text = "", int Value = 0) {
        S.Buttons.push_back({Act, X, Y, W, H, Value, std::move(Text)});
    };
}
} // namespace

void FController::Layout()
{
    const auto Put = ButtonWriter(S);
    const auto SideKey = [&](B Act, int Row, const char* Label) { Put(Act, 645, 199 + 42 * Row, 146, 42, Label); };
    const auto& O = S.Options;
    switch (S.Page)
    {
    case EPage::Title:
        SideKey(B::Solo, 0, "單人遊戲");
        SideKey(B::Quit, 8, "退出遊戲");
        return;
    case EPage::Solo:
        SideKey(B::LoadGame, 1, "載入儲存遊戲");
        SideKey(B::Skirmish, 2, "遭遇戰");
        SideKey(B::Back, 8, "返回");
        return;
    case EPage::Setup:
        SideKey(B::Start, 1, "開始遊戲");
        SideKey(B::OpenMaps, 2, "自訂戰役");
        SideKey(B::Back, 8, "返回");
        Put(B::Country, 349, 78, 120, 24, Countries[O.Country]);
        Put(B::Enemy, 349, 105, 120, 24, Countries[O.Enemy]);
        Put(B::Difficulty, 133, 105, 152, 24, Levels[O.Level]);
        Put(B::Pace, 400, 295, 131, 24, std::to_string(S.Speed));
        Put(B::Credits, 400, 322, 131, 24, std::to_string(O.Cash));
        Put(B::Count, 400, 349, 131, 24, std::to_string(O.Units));
        Put(B::Fast, 132, 294, 152, 24, "快速遊戲");
        Put(B::Redeploy, 132, 322, 152, 24, "基地重新部署");
        Put(B::Crates, 132, 350, 152, 24, "升級工具箱");
        Put(B::Super, 132, 378, 152, 24, "超級武器");
        return;
    case EPage::Maps:
        SideKey(B::ConfirmMap, 0, "使用地圖");
        SideKey(B::Back, 8, "取消");
        S.MapFirst = std::clamp(S.MapFirst, 0, std::max(0, int(Data.Maps.size()) - MapRows));
        for (int I = 0; I < MapRows && S.MapFirst + I < int(Data.Maps.size()); ++I)
            Put(B::SelectMap, 308, 181 + I * 21, 240, 21, Data.Maps[S.MapFirst + I].Name, S.MapFirst + I);
        if (S.MapFirst > 0) Put(B::MapPage, 308, 466, 113, 31, "上一頁", -1);
        if (S.MapFirst + MapRows < int(Data.Maps.size())) Put(B::MapPage, 435, 466, 113, 31, "下一頁", 1);
        return;
    case EPage::Files:
        SideKey(B::Back, 8, "取消");
        for (int I = 1; I <= 8; ++I)
        {
            const bool Exists = HasSave(I);
            if (S.Saving || Exists)
                Put(B::FileSlot, 154, 118 + 46 * (I - 1), 320, 40,
                    std::to_string(I) + (Exists ? "    遭遇戰" : "    空白"), I);
        }
        return;
    case EPage::Loading:
        return;
    case EPage::Results:
        SideKey(B::Continue, 8, "繼續");
        return;
    case EPage::Pause:
        if (S.ConfirmSurrender)
        {
            Put(B::Surrender, 327, 257, 146, 42, "確定投降");
            Put(B::CancelSurrender, 327, 301, 146, 42, "取消");
            Put(B::Resume, 327, 345, 146, 42, "回到任務");
        }
        else if (S.EditingKeys)
        {
            for (int I = 0; I < FBindings::Count; ++I)
            {
                std::string Name(S.Keys.Label(I, S.Classic));
                Put(B::KeySlot, 105 + I / 11 * 298, 107 + I % 11 * 28, 292, 27, Name, I);
            }
            Put(B::BindKey, 136, 473, 146, 42, "指定");
            Put(B::ResetKeys, 327, 473, 146, 42, "全部重設");
            Put(B::Keyboard, 518, 473, 146, 42, "返回");
        }
        else if (S.Adjusting)
        {
            static constexpr const char* Names[] = {"鏡頭速度", "音效音量", "語音音量", "指令線",
                                                    "生命值", "提示", "經典鍵位", "遊戲速度"};
            for (int I = 0; I < 8; ++I) Put(B::Setting, 258, 139 + I * 38, 284, 33, Names[I], I);
            Put(B::Keyboard, 248, 452, 146, 42, "自訂鍵盤功能鍵");
            Put(B::Preferences, 406, 452, 146, 42, "返回");
        }
        else
        {
            Put(B::Resume, 327, 169, 146, 42, "繼續遊戲");
            Put(B::SaveGame, 327, 213, 146, 42, "儲存遊戲");
            Put(B::LoadGame, 327, 257, 146, 42, "載入儲存遊戲");
            Put(B::Preferences, 327, 301, 146, 42, "控制");
            Put(B::Restart, 327, 345, 146, 42, "重新開始");
            Put(B::Menu, 327, 389, 146, 42, "返回主菜單");
            if (SurrenderAvailable(View())) Put(B::Surrender, 327, 433, 146, 42, "投降");
        }
        return;
    case EPage::Battle:
        break;
    }
    for (int I = 0; I < 2; ++I) S.TeamAvailable[I] = !MembersOf(I).empty();
    LayoutBattle(Data, View(), S);
}

void LayoutBattle(const FCatalog& Data, const FView& V, FScreen& S)
{
    const auto Put = ButtonWriter(S);
    const auto& O = S.Options;
    if (V.Winner >= 0)
    {
        Put(B::Results, 327, 400, 146, 42, "查看積分");
        return;
    }
    Put(B::Pause, 716, 16, 84, 29, "選項");
    Put(B::Repair, 654, 163, 62, 34, "修理");
    Put(B::Sell, 716, 163, 65, 34, "出售");
    for (int I = 0; I < 4; ++I)
        Put(B::Tab, 652 + 32 * I, 195, 32, 30, "", I);
    const auto& H = V.Houses[0];
    // Artwork identifiers in the six configured slots are sparse.
    Put(B::FoldBar, S.BarFolded ? 576 : 4, FieldHeight, 28, 32, S.BarFolded ? "展開指令列" : "收起指令列");
    if (!S.BarFolded)
    {
        static constexpr const char* Labels[] = {"第一隊 (1)", "第二隊 (2)", "選擇同類 (T)",
                                                 "部署／收回 (D)", "警戒 (G)", "路徑規劃 (Z)"};
        for (int I = 0; I < int(FooterIcons.size()); ++I)
            Put(B::Command, 32 + I * 52, FieldHeight, 52, 32, S.Keys.Hint(Labels[I]), FooterIcons[I]);
    }
    std::vector<int> Types;
    for (int I = 0; I < 4; ++I)
    {
        auto Choices = ProductionList(Data, V, O, 0, I);
        S.HasProduction[I] = !Choices.empty() || (I == 1 && !H.Charge.empty());
        if (I == S.Tab) Types = std::move(Choices);
    }
    std::vector<std::string> Powers;
    if (S.Tab == 1)
        for (const auto& [Name, Charge] : H.Charge)
        {
            Powers.push_back(Name);
            const int Entry = -int(Powers.size());
            if (O.Country == 7 && Name == "ParaDropSpecial")
                Types.insert(Types.begin(), Entry);
            else
                Types.push_back(Entry);
        }
    const int Size = int(Types.size());
    const int MaxScroll = std::max(0, (Size + 1) / 2 - 6);
    S.Scroll = std::clamp(S.Scroll, 0, MaxScroll);
    for (int Slot = 0; Slot < 12 && Slot + 2 * S.Scroll < Size; ++Slot)
    {
        int X = 654 + 63 * (Slot % 2), Y = 228 + 50 * (Slot / 2), I = Slot + 2 * S.Scroll;
        if (Types[I] >= 0)
            Put(B::Produce, X, Y, 62, 50, Data.Rules[Types[I]].Name, Types[I]);
        else
            Put(B::Special, X, Y, 62, 50, Powers[-1 - Types[I]]);
    }
    if (MaxScroll)
    {
        Put(B::Scroll, 670, 526, 49, 36, "", -1);
        Put(B::Scroll, 719, 526, 49, 36, "", 1);
    }
}

void FController::ResetMode()
{
    if (S.Placing >= 0) S.HintUntil = 0;
    S.Placing = -1;
    S.Targeting.clear();
    S.ChronoSource = -1;
    S.Marking = false;
    S.Selling = S.Repairing = S.ValidPlot = S.Assault = false;
}

void FController::Activate(FButton Button, bool Right)
{
    auto& O = S.Options;
    const int D = Right ? -1 : 1;
    if (S.Page != EPage::Battle) Play("umenucl1");
    switch (Button.Action)
    {
    case B::Solo:
        S.Page = EPage::Solo;
        break;
    case B::Skirmish:
        S.Page = EPage::Setup;
        break;
    case B::OpenMaps:
        S.Page = EPage::Maps;
        S.MapChoice = O.MapIndex;
        LastMapClick = -1;
        S.MapFirst = (S.MapChoice / MapRows) * MapRows;
        break;
    case B::SelectMap:
        if (!Right && S.MapChoice == Button.Value && S.UISeconds - LastMapClick < .39)
        {
            O.MapIndex = S.MapChoice;
            S.Page = EPage::Setup;
        }
        else
        {
            LastMapClick = Right ? -1 : S.UISeconds;
            S.MapChoice = Button.Value;
        }
        break;
    case B::MapPage:
        LastMapClick = -1;
        S.MapFirst += Button.Value * MapRows;
        break;
    case B::ConfirmMap:
        O.MapIndex = S.MapChoice;
        S.Page = EPage::Setup;
        break;
    case B::SaveGame:
    case B::LoadGame:
        S.Saving = Button.Action == B::SaveGame;
        S.ReturnTo = S.Page;
        S.Page = EPage::Files;
        S.Notice.clear();
        break;
    case B::FileSlot:
        if (S.Saving)
        {
            if (Save(Button.Value)) S.Page = EPage::Battle;
            else S.Notice = "存檔失敗";
        }
        else if (!Load(Button.Value)) S.Notice = "讀檔失敗";
        break;
    case B::Back:
        S.Page = S.Page == EPage::Maps ? EPage::Setup : S.Page == EPage::Files ? S.ReturnTo :
                 S.Page == EPage::Setup ? EPage::Solo : EPage::Title;
        break;
    case B::Quit:
        Quit = true;
        break;
    case B::Country:
        O.Country = (O.Country + 9 + D) % 9;
        break;
    case B::Enemy:
        O.Enemy = (O.Enemy + 9 + D) % 9;
        break;
    case B::Pace:
        break;
    case B::Command:
        Footer(Button.Value, Right);
        break;
    case B::FoldBar:
        if (!Right) S.BarFolded = !S.BarFolded;
        break;
    case B::Credits:
        O.Cash = std::clamp(O.Cash + D * 100, 5000, 10000);
        break;
    case B::Count:
        O.Units = std::clamp(O.Units + D, 1, 10);
        break;
    case B::Difficulty:
        O.Level = 1 + (O.Level + 2 + D) % 3;
        break;
    case B::Fast:
        O.Fast = !O.Fast;
        break;
    case B::Redeploy:
        O.Redeploy = !O.Redeploy;
        break;
    case B::Crates:
        O.Crates = !O.Crates;
        break;
    case B::Super:
        O.Super = !O.Super;
        break;
    case B::Pause:
        FinishRoute(false);
        ResetMode();
        CancelPointer();
        S.EditingKeys = S.Adjusting = false;
        S.ConfirmSurrender = false;
        S.Page = EPage::Pause;
        break;
    case B::Surrender:
        CancelPointer();
        if (S.Page != EPage::Pause || !Session || !SurrenderAvailable(View()))
        {
            S.ConfirmSurrender = false;
            break;
        }
        if (!S.ConfirmSurrender)
        {
            S.ConfirmSurrender = true;
            break;
        }
        S.ConfirmSurrender = false;
        S.Page = EPage::Battle;
        Session->Send({EAction::Surrender});
        break;
    case B::CancelSurrender:
        CancelPointer();
        S.ConfirmSurrender = false;
        break;
    case B::Preferences:
        S.Adjusting = !S.Adjusting;
        break;
    case B::Keyboard:
        CancelPointer();
        S.PendingKey = 0;
        S.EditingKeys = !S.EditingKeys;
        break;
    case B::KeySlot:
        S.KeyIndex = Button.Value;
        S.PendingKey = 0;
        break;
    case B::BindKey:
        if (S.PendingKey) S.Keys.Assign(S.KeyIndex, S.PendingKey);
        S.PendingKey = 0;
        break;
    case B::ResetKeys:
        S.Keys = FBindings{};
        S.PendingKey = 0;
        break;
    case B::Setting: {
        const int Position = std::clamp(S.MouseX - Button.X - 114, 0, 126);
        switch (Button.Value)
        {
        case 0: S.CameraSpeed = 1 + (Position * 5 + 63) / 126; break;
        case 1: S.EffectsVolume = (Position * 10 + 63) / 126; break;
        case 2: S.SpeechVolume = (Position * 10 + 63) / 126; break;
        case 3: S.Lines = !S.Lines; break;
        case 4: S.AlwaysBars = !S.AlwaysBars; break;
        case 5: S.Hints = !S.Hints; break;
        case 6: S.Classic = !S.Classic; break;
        case 7: S.Speed = (Position * 6 + 63) / 126; break;
        }
        break;
    }
    case B::Resume:
        CancelPointer();
        S.ConfirmSurrender = false;
        S.Page = EPage::Battle;
        break;
    case B::Results:
        if (S.Page != EPage::Battle || View().Winner < 0) break;
        CancelPointer();
        ResetMode();
        // Keep the final simulation snapshot available for the score table.
        S.Page = EPage::Results;
        break;
    case B::Continue:
    case B::Menu:
        CancelPointer();
        Session.reset();
        ResetMode();
        S.Selected.clear();
        S.Page = Button.Action == B::Continue ? EPage::Setup : EPage::Title;
        break;
    case B::Start:
    case B::Restart: {
        const int Speed = S.Speed;
        auto Settings = O;
        if (Button.Action == B::Start && NewSeed) Settings.Seed = NewSeed();
        const FControls Controls = S;
        Session.reset();
        if (Data.LoadedMapIndex != Settings.MapIndex) Data.LoadMap(Settings.MapIndex);
        Session = std::make_unique<FSession>(Data, Settings, Source);
        Groups = {};
        Navigation = {};
        S = FScreen{};
        S.Options = Settings;
        static_cast<FControls&>(S) = Controls;
        LastPick = 0;
        S.Speed = Speed;
        S.Page = EPage::Loading;
        Center();
        Play("unewgame");
        break;
    }
    case B::Repair: {
        bool Old = S.Repairing;
        ResetMode();
        S.Repairing = !Old;
        break;
    }
    case B::Sell: {
        bool Old = S.Selling;
        ResetMode();
        S.Selling = !Old;
        break;
    }
    case B::Tab:
        ResetMode();
        S.Tab = Button.Value;
        S.Scroll = 0;
        Play("utab");
        break;
    case B::Scroll:
        S.Scroll += Button.Value;
        break;
    case B::Produce: {
        const int Id = Button.Value;
        const auto& R = Data.Rules.at(Id);
        const auto& Q = View().Houses[0].Queues.at(R.Lane);
        if (!Right && R.Building && !Q.empty() && Q.front().Type == Id && Q.front().Step == 54)
        {
            ResetMode();
            S.Placing = Id;
            Play("uselbuil");
        }
        else
        {
            if (Right && !Q.empty() && S.Placing == Q.front().Type) ResetMode();
            const bool Shift = HeldKeys[unsigned(K::LeftShift)] || HeldKeys[unsigned(K::RightShift)];
            // Mouse-up samples the modifier. The live queue may already have
            // changed by the time this command executes in the next fixed step.
            FCommand Command{Right ? EAction::Hold : EAction::Order, 0, 0, Id};
            Command.Quantity = Shift ? 5 : 1;
            Session->Send(std::move(Command));
            Play("uqeue");
        }
        break;
    }
    case B::Special: {
        ResetMode();
        const auto& H = View().Houses[0];
        if (!Right && !H.Suspended.contains(Button.Label) && H.Charge.contains(Button.Label) &&
            H.Charge.at(Button.Label) >= Data.Special(Button.Label)->Recharge)
            S.Targeting = Button.Label;
        break;
    }
    }
    Layout();
    UpdatePlot();
}

FEdgePan EdgePan(const FCatalog& Data, const FScreen& S)
{
    const int X = S.MouseX, Y = S.MouseY;
    if (!S.MouseInside || !S.CursorFocused || (X >= 1 && X < 799 && Y >= 1 && Y < 599)) return {};
    const int DX = X < 128 ? -1 : X > 672 ? 1 : 0;
    const int DY = Y < 126 ? -1 : Y > 474 ? 1 : 0;
    const int Facing = DY < 0 ? (DX < 0 ? 7 : DX > 0 ? 1 : 0) :
                       DY > 0 ? (DX < 0 ? 5 : DX > 0 ? 3 : 4) : DX < 0 ? 6 : 2;
    const auto& B = Data.Bounds;
    const bool CanX = DX < 0 ? S.CameraX > B.X : DX > 0 && S.CameraX + FieldWidth < B.X + B.Width;
    const bool CanY = DY < 0 ? S.CameraY > B.Y : DY > 0 && S.CameraY + FieldHeight < B.Y + B.Height;
    return {DX, DY, (CanX || CanY ? 1 : 9) + Facing};
}

void FController::Pan(int X, int Y)
{
    if (X || Y) S.Following = 0;
    const auto& Bds = Data.Bounds;
    S.CameraX = std::clamp(S.CameraX + X, Bds.X, Bds.X + Bds.Width - FieldWidth);
    S.CameraY = std::clamp(S.CameraY + Y, Bds.Y, Bds.Y + Bds.Height - FieldHeight);
    UpdatePlot();
}
void FController::Center()
{
    const auto& Player = View().Houses[0];
    const auto& C = *Data.Cell(Player.StartX, Player.StartY);
    Pan(C.Px - S.CameraX - FieldWidth / 2, C.Py - S.CameraY - 200);
}
void FController::Radar(int X, int Y)
{
    const auto& Bds = Data.Bounds;
    Pan(Bds.X + (X - 645) * Bds.Width / 142 - S.CameraX - FieldWidth / 2,
        Bds.Y + (Y - 49) * Bds.Height / 109 - S.CameraY - FieldHeight / 2);
}
void FController::SelectAll()
{
    ExpandSelection(K::P, HeldKeys[unsigned(K::LeftShift)] || HeldKeys[unsigned(K::RightShift)]);
}
void FController::UpdatePlot()
{
    S.CellX = S.CellY = -1;
    S.ValidPlot = false;
    if (S.Page != EPage::Battle || !Field(S.MouseX, S.MouseY)) return;
    if (const auto* C = Data.Ground(S.MouseX + S.CameraX, S.MouseY + S.CameraY))
    {
        S.CellX = C->X;
        S.CellY = C->Y;
        S.ValidPlot = S.Placing >= 0 && CanPlace(Data, View(), 0, S.Placing, C->X, C->Y);
    }
}

const FActor* FController::Pick() const
{
    if (PickPixel)
        if (const auto* A = Actor(View(), PickPixel(View(), S)); A && View().Visible(Data, *A)) return A;

    // screen.js keeps thin units and the foundations of buildings clickable even
    // when the cursor misses a solid pixel. Match stable back-to-front drawing.
    const FActor* Hit = nullptr;
    int Depth = std::numeric_limits<int>::min();
    for (const auto& A : View().Actors)
    {
        if (A.HP <= 0 || A.Riding || !View().Visible(Data, A) || InsideBay(View(), A, false)) continue;
        const auto& T = Data.Rules[A.Type];
        const auto [X, Y] = Project(Data, S, A.X, A.Y);
        const int Layer = Y + (T.Air ? 600 : 0);
        if (Layer < Depth) continue;
        if (T.Building)
        {
            const int LocalX = S.CellX - int(A.X) + (T.Width - 1) / 2;
            const int LocalY = S.CellY - int(A.Y) + (T.Height - 1) / 2;
            if (LocalX < 0 || LocalX >= T.Width || LocalY < 0 || LocalY >= T.Height) continue;
        }
        else if (std::abs(S.MouseX - X) >= (T.Foot ? 5 : 10) ||
                 std::abs(S.MouseY - Y + (T.Air ? 44 : 0) + 8) >= 9) continue;
        Hit = &A;
        Depth = Layer;
    }
    return Hit;
}

void FController::AtField(bool FromRadar)
{
    if (!Session || S.CellX < 0) return;
    if (S.Marking)
    {
        MarkField();
        return;
    }
    if (S.Placing >= 0)
    {
        if (S.ValidPlot)
        {
            Session->Send({EAction::Place, 0, 0, S.Placing, S.CellX, S.CellY});
            ResetMode();
            Play("uplace");
        }
        else
        {
            const auto Tiles = InspectPlot(Data, View(), 0, S.Placing, S.CellX, S.CellY);
            const auto Bad = std::find_if(Tiles.begin(), Tiles.end(), [](auto& T) { return !T.Reason.empty(); });
            S.NavigationHint = Bad == Tiles.end() ? "無法建造於此" : Bad->Reason;
            S.HintUntil = S.UISeconds + 55. / S.TicksPerSecond();
            Play("CannotDeployHere");
        }
        return;
    }
    if (!S.Targeting.empty())
    {
        const auto* C = Data.Cell(S.CellX, S.CellY);
        if (!C || !C->Inside) return;
        if (S.Targeting == "ChronoSphereSpecial" && S.ChronoSource < 0)
        {
            S.ChronoSource = Key(S.CellX, S.CellY);
            Play("ucommand");
            return;
        }
        Session->Send({EAction::Strike, 0, 0, 0, S.CellX, S.CellY, std::max(0, S.ChronoSource), S.Targeting});
        ResetMode();
        return;
    }
    const auto* Cell = Data.Cell(S.CellX, S.CellY);
    if (!Cell) return;
    const FActor* A = FromRadar ? Actor(View(), RadarTarget(Data, View(), S)) : Pick();
    if (A && FromRadar)
    {
        Cell = Data.Cell(int(std::round(A->X)), int(std::round(A->Y)));
        if (!Cell) return;
    }
    const bool Own = A && A->Team == 0;
    if (S.Repairing || S.Selling)
    {
        if (!Own) return;
        const auto& R = Data.Rules[A->Type];
        if (S.Repairing ? R.Building && !A->Build && !A->Selling && R.Repairable && A->HP < R.Strength :
                           CanSell(Data, View(), *A))
        {
            Session->Send({S.Repairing ? EAction::Repair : EAction::Sell, 0, A->Serial});
            if (R.Building) Play("urepair");
        }
        return;
    }

    const auto Either = [&](K Left, K Right) { return HeldKeys[unsigned(Left)] || HeldKeys[unsigned(Right)]; };
    const bool Shift = Either(K::LeftShift, K::RightShift);
    const bool Ctrl = Either(K::LeftControl, K::RightControl);
    const bool Alt = Either(K::LeftAlt, K::RightAlt);
    if (S.Route.Active())
    {
        if (Alt && A) Cell = Data.Cell(int(std::round(A->X)), int(std::round(A->Y)));
        if (!Cell) return;
        const auto Mode = Ctrl && !Shift ? EAction::ForceAttack :
                          (Ctrl && Shift) || S.Assault ? EAction::AttackMove : EAction::Move;
        StageRoute(*Cell, Alt || (Ctrl && Shift) ? nullptr : A, Mode);
        return;
    }
    // A ward takes priority over a force-fire target, including on the radar.
    if (Ctrl && Alt)
    {
        if (A && (!Own || A->Selling)) return;
        if (A) Cell = Data.Cell(int(std::round(A->X)), int(std::round(A->Y)));
        if (!Cell) return;
        bool Sent = false;
        for (int Id : S.Selected)
        {
            const auto* Unit = Actor(View(), Id);
            if (!Unit || Unit == A || Unit->Team || Unit->Riding || Unit->HP <= 0) continue;
            const auto& R = Data.Rules[Unit->Type];
            if (R.Building || R.Payload || R.AirportBound || (!A && (R.Miner || R.Range <= 0))) continue;
            Session->Send({Shift ? EAction::QueuePatrol : EAction::Patrol, 0, Id, 0, Cell->X, Cell->Y,
                           A ? A->Serial : 0});
            Sent = true;
        }
        if (Sent)
        {
            S.PingX = Cell->X;
            S.PingY = Cell->Y;
            S.HostilePing = false;
            S.PingUntil = View().Frame + 22;
            Play("ucommand");
            ResetMode();
        }
        return;
    }
    // Ctrl+Shift is one attack-move gesture, not an implicit queue modifier.
    if (Ctrl && Shift && !S.Selected.empty())
    {
        if (!CanAssault())
        {
            S.NavigationHint = "選取的單位無法攻擊移動";
            S.HintUntil = S.UISeconds + 1.5;
            return;
        }
        GroupOrder(*Cell, nullptr, EAction::AttackMove, false);
        return;
    }
    if (Own)
    {
        const auto& R = Data.Rules[A->Type];
        const bool Again = S.Selected.size() == 1 && S.Selected.front() == A->Serial;
        if (Again && !Shift && !Ctrl && !Alt &&
            (R.Id.ends_with("MCV") || R.DeployTank || !A->Passengers.empty() || R.Deployable ||
             (R.DeployFire && R.Secondary == "PsiWave") ||
             R.Id == "E1" || R.Id == "PLA" || R.Id == "DESO"))
        {
            KeyPress(K::D);
            return;
        }
        const auto FriendlyRole = [&](int Id) {
            const auto* Unit = Actor(View(), Id);
            return Unit && CanInteract(Data, *Unit, *A);
        };
        if (!Ctrl && !Alt && !S.Assault &&
            !std::any_of(S.Selected.begin(), S.Selected.end(), FriendlyRole))
        {
            const bool Double = Again && LastPick == A->Serial && S.UISeconds - LastPickTime < .39;
            const bool Yard = R.Id.ends_with("CNST");
            if (Yard && Double)
            {
                KeyPress(K::D);
                return;
            }
            if (Again && !Shift)
            {
                if (!R.Building && Double)
                {
                    S.Selected.clear();
                    for (const auto& U : View().Actors)
                    {
                        if (U.Team != 0 || U.Type != A->Type || U.Riding) continue;
                        const auto [X, Y] = Project(Data, S, U.X, U.Y);
                        if (Field(X, Y)) S.Selected.push_back(U.Serial);
                    }
                    return;
                }
                if (!Yard && !R.Factory.empty())
                {
                    Session->Send({EAction::Primary, 0, A->Serial});
                    Play("uselbuil");
                    return;
                }
            }
            if (!Shift) S.Selected.clear();
            if (!std::erase(S.Selected, A->Serial)) S.Selected.push_back(A->Serial);
            LastPickTime = S.UISeconds;
            LastPick = A->Serial;
            ResetMode();
            Play(R.Building ? "uselbuil" : "ucommand");
            return;
        }
    }
    if (S.Selected.empty()) return;
    // Alt strips the object but keeps its anchor cell.
    if (Alt && A)
    {
        Cell = Data.Cell(int(std::round(A->X)), int(std::round(A->Y)));
        if (!Cell) return;
        A = nullptr;
    }
    const auto Mode = Ctrl ? EAction::ForceAttack : S.Assault ? EAction::AttackMove : EAction::Move;
    GroupOrder(*Cell, A, Mode, Shift);
}

void FController::Move(int X, int Y)
{
    if (!S.MouseInside || S.MouseX != X || S.MouseY != Y) S.HoverAt = S.UISeconds;
    S.MouseX = X;
    S.MouseY = Y;
    S.MouseInside = X >= 0 && Y >= 0 && X < CanvasWidth && Y < CanvasHeight;
    if (PanButton != M::Unknown && S.Page == EPage::Battle && View().Winner < 0)
    {
        const int DX = std::clamp(X, 0, CanvasWidth - 1) - S.DownX;
        const int DY = std::clamp(Y, 0, CanvasHeight - 1) - S.DownY;
        if (S.Panning || std::hypot(DX, DY) > 5)
        {
            // Anchor to the press, so event coalescing and map bounds cannot
            // accumulate motion or turn a return to the origin into a click.
            S.Panning = true;
            if (!Field(S.DownX, S.DownY)) return;
            Pan(PanOriginX + int(std::round(DX * 2.2)) - S.CameraX,
                PanOriginY + int(std::round(DY * 2.2)) - S.CameraY);
            return;
        }
    }
    if (S.Pressed && S.Page == EPage::Battle && FooterArea(S.DownX, S.DownY) &&
        std::hypot(X - S.DownX, Y - S.DownY) > 5)
        S.Drag = true;
    if (RadarDrag && (S.Drag || std::hypot(X - S.DownX, Y - S.DownY) > 5))
    {
        S.Drag = true;
        Radar(std::clamp(X, 645, 786), std::clamp(Y, 49, 157));
    }
    if (S.Pressed && Held && (Held->Action == B::Produce || Held->Action == B::Special) &&
        std::hypot(X - S.DownX, Y - S.DownY) > 5)
    {
        S.Following = 0;
        S.Drag = true;
    }
    if (S.Pressed && S.Page == EPage::Battle && Field(S.DownX, S.DownY) && S.Placing < 0 &&
        std::hypot(X - S.DownX, Y - S.DownY) > 5)
    {
        S.Following = 0;
        S.Drag = true;
    }
    UpdatePlot();
}

void FController::CancelPointer()
{
    S.Pressed = S.Drag = S.Panning = RightDown = RadarDrag = false;
    PanButton = M::Unknown;
    Held.reset();
}

void FController::BeginPan(int X, int Y, M Button)
{
    CancelPointer();
    Move(X, Y);
    if (!S.MouseInside || S.Page != EPage::Battle || View().Winner >= 0) return;
    S.DownX = X;
    S.DownY = Y;
    PanOriginX = S.CameraX;
    PanOriginY = S.CameraY;
    PanButton = Button;
}

void FController::Down(int X, int Y, bool Right)
{
    S.HoverAt = S.UISeconds;
    const bool Finished = S.Page == EPage::Battle && View().Winner >= 0;
    if (Right && S.Page == EPage::Battle && !Finished)
    {
        BeginPan(X, Y, M::Right);
        return;
    }
    CancelPointer();
    Move(X, Y);
    if (!S.MouseInside || S.Page == EPage::Loading) return;
    S.DownX = X;
    S.DownY = Y;
    RightDown = Right;
    if (Right && S.Page != EPage::Setup && !Finished) return;
    S.Pressed = true;
    if (const auto* Btn = S.Hit(X, Y)) Held = *Btn;
    if (S.Page != EPage::Battle || View().Winner >= 0) return;
    const auto& Player = View().Houses[0];
    if (Mini(X, Y) && Player.Powered() && Player.Tech.contains("RADAR"))
    {
        RadarDrag = true;
        return;
    }
    if (S.Route.Active()) return;
    if (Held && Held->Action == B::Produce)
    {
        const auto& R = Data.Rules[Held->Value];
        const auto& Q = View().Houses[0].Queues[R.Lane];
        if (R.Building && !Q.empty() && Q.front().Type == Held->Value && Q.front().Step == 54)
        {
            Activate(*Held);
            Held.reset();
        }
    }
}
void FController::Up(int X, int Y)
{
    S.HoverAt = S.UISeconds;
    if (PanButton != M::Unknown)
    {
        Move(X, Y);
        const bool Click = PanButton == M::Right && !S.Panning && S.MouseInside;
        CancelPointer();
        if (!Click || S.Page != EPage::Battle || View().Winner >= 0) return;
        const auto* Btn = S.Hit(X, Y);
        if (FooterArea(S.DownX, S.DownY))
        {
            if (Btn && Btn->Action == B::Command && Btn->Value < 2 && Btn->Contains(S.DownX, S.DownY))
                Activate(*Btn, true);
            return;
        }
        if (Btn && Btn->Contains(S.DownX, S.DownY) &&
            (Btn->Action == B::Produce || Btn->Action == B::Special) && !S.Route.Active())
            Activate(*Btn, true);
        else if (!(Field(S.DownX, S.DownY) && Field(X, Y)) && !(Mini(S.DownX, S.DownY) && Mini(X, Y)))
            return;
        else if (S.Route.Active())
            UndoRoutePoint();
        else if (S.Placing >= 0 || !S.Targeting.empty() || S.Selling || S.Repairing || S.Assault || S.Marking)
            ResetMode();
        else
            S.Selected.clear();
        Layout();
        return;
    }
    if (!S.Pressed) return;
    Move(X, Y);
    if (S.Page == EPage::Battle && View().Winner >= 0)
    {
        if (S.MouseInside) Activate({B::Results});
        else CancelPointer();
        return;
    }
    S.Pressed = false;
    const bool Drag = S.Drag;
    S.Drag = false;
    if (S.Page == EPage::Battle && FooterArea(S.DownX, S.DownY))
    {
        // The footer owns the entire gesture, including empty and folded slots.
        // A drag which returns to the pressed slot is still a drag.
        const auto* Hit = S.Hit(X, Y);
        if (!Drag && Hit && Held && Hit->X == Held->X && Held->Contains(X, Y) &&
            Hit->Action == Held->Action && Hit->Value == Held->Value)
            Activate(*Hit);
        Held.reset();
        return;
    }
    if (S.Route.Active() && (Drag || (Held && Held->Action != B::Pause)))
    {
        CancelPointer();
        return;
    }
    if (RadarDrag)
    {
        RadarDrag = false;
        if (!Drag && Mini(X, Y))
        {
            if (S.Selected.empty() && S.Targeting.empty() && !S.Marking) Radar(X, Y);
            else if (S.Placing < 0)
            {
                const auto& Bounds = Data.Bounds;
                if (const auto* C = Data.Ground(Bounds.X + (X - 645) * Bounds.Width / 142,
                                                Bounds.Y + (Y - 49) * Bounds.Height / 109))
                {
                    S.CellX = C->X;
                    S.CellY = C->Y;
                    AtField(true);
                    UpdatePlot();
                }
            }
        }
        return;
    }
    if (Held)
    {
        auto Btn = std::move(*Held);
        Held.reset();
        if (Btn.Action == B::Produce || Btn.Action == B::Special)
        {
            // Non-drag clicks use the icon under the pointer on release, even
            // if the sidebar reflowed when a production limit changed.
            const auto* Hit = S.Hit(X, Y);
            if (!Drag && Hit && Hit->Contains(S.DownX, S.DownY) &&
                (Hit->Action == B::Produce || Hit->Action == B::Special)) Activate(*Hit);
            return;
        }
        if (!Btn.Contains(X, Y)) return;
        if (Btn.Action == B::Credits || Btn.Action == B::Count || Btn.Action == B::Pace)
        {
            const int N = std::clamp(X - Btn.X, 0, 80);
            if (Btn.Action == B::Pace)
                S.Speed = (N * 6 + 40) / 80;
            else if (Btn.Action == B::Credits)
                S.Options.Cash = 5000 + 100 * ((N * 50 + 40) / 80);
            else
                S.Options.Units = 1 + (N * 9 + 40) / 80;
            Layout();
            return;
        }
        Activate(Btn, RightDown);
        return;
    }
    if (S.Page != EPage::Battle || View().Winner >= 0) return;
    if (Drag && S.Placing < 0)
    {
        ResetMode();
        if (!HeldKeys[unsigned(K::LeftShift)] && !HeldKeys[unsigned(K::RightShift)]) S.Selected.clear();
        for (const auto& A : View().Actors)
        {
            if (A.Team || Data.Rules[A.Type].Building || InsideBay(View(), A, true)) continue;
            auto [U, V] = Project(Data, S, A.X, A.Y);
            V -= 10;
            if (Data.Rules[A.Type].Air) V -= 44;
            if (U >= std::min(X, S.DownX) && U <= std::max(X, S.DownX) && V >= std::min(Y, S.DownY) &&
                V <= std::max(Y, S.DownY) && Field(U, V) &&
                std::find(S.Selected.begin(), S.Selected.end(), A.Serial) == S.Selected.end())
                S.Selected.push_back(A.Serial);
        }
    }
    else if (Field(X, Y) && (Field(S.DownX, S.DownY) || S.Placing >= 0))
        AtField();
    Layout();
}

void FController::KeyPress(K Key)
{
    if (S.Page == EPage::Loading) return;
    if (S.Page == EPage::Results || (S.Page == EPage::Battle && View().Winner >= 0))
    {
        if (Key == K::Enter || Key == K::Escape)
            Activate({S.Page == EPage::Results ? B::Continue : B::Results});
        return;
    }
    if (S.Page == EPage::Pause && S.EditingKeys)
    {
        if (Key == K::Escape) Activate({B::Keyboard});
        else if (Key >= K::A && Key <= K::Z && !HeldKeys[unsigned(K::LeftControl)] &&
                 !HeldKeys[unsigned(K::RightControl)] && !HeldKeys[unsigned(K::LeftAlt)] &&
                 !HeldKeys[unsigned(K::RightAlt)] && !HeldKeys[unsigned(K::LeftMeta)] &&
                 !HeldKeys[unsigned(K::RightMeta)])
            S.PendingKey = char('A' + int(Key) - int(K::A));
        return;
    }
    if (S.Page == EPage::Pause && S.ConfirmSurrender && Key == K::Escape)
    {
        Activate({B::CancelSurrender});
        return;
    }
    if (S.Page == EPage::Maps && MapNavigation(Key))
    {
        const int Last = int(Data.Maps.size()) - 1;
        const int Step = (Key == K::PageDown || Key == K::PageUp) ? MapRows - 1 : 1;
        const int Delta = (Key == K::Down || Key == K::PageDown) ? Step : -Step;
        S.MapChoice = Key == K::Home ? 0 : Key == K::End ? Last : std::clamp(S.MapChoice + Delta, 0, Last);
        S.MapFirst = std::clamp(S.MapFirst, S.MapChoice - MapRows + 1, S.MapChoice);
        LastMapClick = -1;
        Layout();
        return;
    }
    if (S.Page == EPage::Battle && View().Winner < 0 && Key == K::Z && (S.Pressed || PanButton != M::Unknown))
        return;
    if (S.Page == EPage::Battle && View().Winner < 0 && RouteKey(Key)) return;
    if (S.Page == EPage::Battle && View().Winner < 0 && Navigate(Key)) return;
    if (Key == K::Escape)
    {
        if (S.Page == EPage::Battle &&
            (S.Placing >= 0 || !S.Targeting.empty() || S.Selling || S.Repairing || S.Assault || S.Marking))
            ResetMode();
        else if (S.Page == EPage::Battle && !S.Selected.empty())
        {
            S.Selected.clear();
            Layout();
        }
        else if (S.Page == EPage::Battle)
            Activate({B::Pause});
        else if (S.Page == EPage::Pause && S.Adjusting)
            Activate({B::Preferences});
        else if (S.Page == EPage::Pause)
            Activate({B::Resume});
        else if (S.Page != EPage::Title)
            Activate({B::Back});
        return;
    }
    if (Key == K::Enter || Key == K::Space ||
        (Key == K::Pause && (S.Page == EPage::Pause || S.Page == EPage::Battle)))
    {
        if (S.Page == EPage::Title)
            Activate({B::Solo});
        else if (S.Page == EPage::Solo)
            Activate({B::Skirmish});
        else if (S.Page == EPage::Setup)
            Activate({B::Start});
        else if (S.Page == EPage::Pause)
            Activate({B::Resume});
        else if (S.Page == EPage::Maps)
            Activate({B::ConfirmMap});
        else if (S.Page == EPage::Battle && View().Winner < 0)
            Activate({B::Pause});
        return;
    }
    if (S.Page != EPage::Battle || View().Winner >= 0) return;
    if (Key == K::D) DeploySelection();
    if (Key == K::P) SelectAll();
    if (Key == K::A)
    {
        if (!S.Assault && !CanAssault()) return Hint("選取的單位無法攻擊移動");
        if (!S.Assault && S.Selected.empty()) Hint("請先選擇部隊");
        const bool Old = S.Assault;
        ResetMode();
        S.Assault = !Old;
    }
    if (Key == K::K) Activate({B::Repair});
    if (Key == K::L) Activate({B::Sell});
    if (Key == K::X) Scatter();
    if (Key == K::S || Key == K::G)
    {
        ResetMode();
        for (int Id : S.Selected)
        {
            const auto* A = Actor(View(), Id);
            if (!A) continue;
            if (Key == K::G && !Guardable(*A)) continue;
            Session->Send({Key == K::S ? EAction::Stop : EAction::Guard, 0, Id});
        }
    }
    if (Key == K::Equal) S.Speed = std::min(6, S.Speed + 1);
    if (Key == K::Minus) S.Speed = std::max(0, S.Speed - 1);
    if (Key == K::P || Key == K::D) Layout();
    constexpr K Keys[] = {K::Q, K::W, K::E, K::R};
    for (int I = 0; I < 4; ++I)
        if (Key == Keys[I])
        {
            S.Tab = I;
            S.Scroll = 0;
            ResetMode();
            Layout();
            const auto& Q = View().Houses[0].Queues[I];
            if (!Q.empty() && Q.front().Step == 54 && Data.Rules[Q.front().Type].Building)
                S.Placing = Q.front().Type;
            UpdatePlot();
        }
}

void FController::Tick(int Count)
{
    if (S.Page != EPage::Battle || View().Winner >= 0) return;
    for (int N = 0; N < Count && View().Winner < 0; ++N)
    {
        Session->Step();
        RecordAlarms(View().Effects);
        for (const auto& Effect : View().Effects)
            if (Effect.Age == 0 && Effect.Sound == "uplace" && Effect.Source)
                if (const auto* Built = Actor(View(), Effect.Source);
                    Built && !Built->Team && Data.Rules[Built->Type].Id.ends_with("CNST"))
                    S.Tab = S.Scroll = 0;
    }
    if (View().Winner >= 0 || View().Houses[0].DefeatFrame) FinishRoute(false);
    if (View().Winner >= 0)
    {
        // A button held before the outcome must not dismiss it on release.
        CancelPointer();
        ResetMode();
    }
    if (View().Houses[0].DefeatFrame)
    {
        Groups = {};
        S.Selected.clear();
    }
    std::erase_if(S.Selected, [&](int Id) {
        const auto* A = Actor(View(), Id);
        return !A || A->Team != 0;
    });
    if (S.Placing >= 0)
    {
        const auto& Q = View().Houses[0].Queues[Data.Rules[S.Placing].Lane];
        if (Q.empty() || Q.front().Type != S.Placing) ResetMode();
    }
    Follow();
    Layout();
    UpdatePlot();
}

void FController::NumberGroup(int Index, bool Repeated, bool Keyboard)
{
    if (S.Page != EPage::Battle || View().Winner >= 0 || unsigned(Index) >= Groups.size()) return;
    const auto HeldEither = [&](K L, K R) {
        return Keyboard && (HeldKeys[unsigned(L)] || HeldKeys[unsigned(R)]);
    };
    auto& Group = Groups[Index];
    if (HeldEither(K::LeftControl, K::RightControl))
    {
        AssignGroup(Index);
        Layout();
        return;
    }
    const std::set<int> Members(Group.begin(), Group.end());
    const bool Alt = HeldEither(K::LeftAlt, K::RightAlt);
    const auto* First = S.Selected.empty() ? nullptr : Actor(View(), S.Selected.front());
    const bool Keep = Alt ? First && Selectable(*First) && !Data.Rules[First->Type].Building &&
                                  Members.contains(First->Serial)
                          : HeldEither(K::LeftShift, K::RightShift);
    if (!Keep) S.Selected.clear();
    std::set<int> Seen(S.Selected.begin(), S.Selected.end());
    for (const auto& A : View().Actors)
        if (Members.contains(A.Serial) && Selectable(A) && Seen.insert(A.Serial).second)
            S.Selected.push_back(A.Serial);
    Navigation.SubsetKey = Navigation.ExpandedKey = K::Unknown;
    if (Alt || Repeated)
    {
        S.Following = 0;
        if (!S.Selected.empty()) CameraOn(S.Selected.front());
    }
    Layout();
}

void FController::Handle(const FInputFrame& Frame, double DeltaSeconds)
{
    using E = HAL::EWindowEvent;
    S.CursorFocused = Frame.Metrics.Focused || !Frame.Window;
    // Some input providers report only the held-key snapshot. Prefer explicit
    // edges, which preserve their ordering relative to mouse-up in one frame.
    const K RouteKeyCode = S.Keys.Physical(K::Z);
    const bool RouteEdge = std::any_of(Frame.Events.begin(), Frame.Events.end(), [&](const auto& Event) {
        return (Event.Type == E::KeyDown || Event.Type == E::KeyUp) && Event.Key == RouteKeyCode;
    });
    if (S.Page == EPage::Battle && !RouteEdge && Frame.KeysDown[unsigned(RouteKeyCode)] &&
        !HeldKeys[unsigned(RouteKeyCode)] && !S.Route.Active())
    {
        KeyPress(K::Z);
        SnapshotRoute = S.Route.Active();
    }
    for (const auto& Event : Frame.Events)
    {
        const int X = int(std::floor(Event.X)), Y = int(std::floor(Event.Y));
        switch (Event.Type)
        {
        case E::MouseMove:
            Move(X, Y);
            break;
        case E::MouseDown:
            if (Event.Button == M::Middle)
                BeginPan(X, Y, M::Middle);
            else if (Event.Button == M::Left || Event.Button == M::Right)
                Down(X, Y, Event.Button == M::Right);
            break;
        case E::MouseUp:
            if (PanButton != M::Unknown ? Event.Button == PanButton
                                         : S.Pressed && Event.Button == (RightDown ? M::Right : M::Left))
                Up(X, Y);
            else
                Move(X, Y);
            break;
        case E::KeyDown:
            if (unsigned(Event.Key) < HeldKeys.size()) HeldKeys.set(unsigned(Event.Key));
            if (Event.Repeat && !(S.Page == EPage::Maps && MapNavigation(Event.Key))) break;
            if (S.Page == EPage::Battle)
            {
                const K Action = S.Keys.Action(Event.Key);
                if (Action != K::Unknown) KeyPress(Action);
            }
            else
                KeyPress(Event.Key);
            break;
        case E::KeyUp:
            if (Event.Key == RouteKeyCode && !S.ButtonDraft) FinishRoute(true);
            if (Event.Key == S.Keys.Physical(K::T) && HeldKeys[unsigned(Event.Key)]) ReleaseType();
            if (unsigned(Event.Key) < HeldKeys.size()) HeldKeys.reset(unsigned(Event.Key));
            break;
        case E::Wheel:
            Move(X, Y);
            if (S.Page == EPage::Maps && Event.DeltaY != 0)
            {
                LastMapClick = -1;
                S.MapFirst += Event.DeltaY > 0 ? -3 : 3;
                Layout();
                break;
            }
            if (S.Page != EPage::Battle || View().Winner >= 0 || !S.MouseInside || PanButton != M::Unknown) break;
            if (X >= FieldWidth && Event.DeltaY != 0)
            {
                S.Scroll += Event.DeltaY > 0 ? -1 : 1;
                Layout();
            }
            else if (X < FieldWidth)
            {
                // HAL reports notches, positive right/up. Use 100 CSS pixels
                // per notch with the web game's horizontal and vertical gains.
                Pan(int(std::round(Event.DeltaX * 50)), int(std::round(-Event.DeltaY * 60)));
            }
            break;
        case E::FocusLost:
        case E::CaptureLost:
        case E::Resync:
            if (Event.Type != E::CaptureLost) FinishRoute(false);
            if (Event.Type != E::CaptureLost) Navigation.TypeDown = -1;
            if (Event.Type != E::CaptureLost) HeldKeys.reset();
            CancelPointer();
            S.MouseInside = false;
            if (Event.Type == E::FocusLost && S.Page == EPage::Battle && View().Winner < 0) Activate({B::Pause});
            break;
        default:
            break;
        }
    }
    if (!RouteEdge && SnapshotRoute && !S.ButtonDraft && !Frame.KeysDown[unsigned(RouteKeyCode)])
        FinishRoute(true);
    S.RouteHeld = Frame.KeysDown[unsigned(S.Keys.Physical(K::Z))];
    HeldKeys = Frame.KeysDown;
    if (S.Page != EPage::Battle || View().Winner >= 0)
    {
        if (PanButton != M::Unknown) CancelPointer();
        return;
    }
    if (!S.Pressed && PanButton == M::Unknown)
    {
        const auto DownKey = [&](K Key) { return int(Frame.KeysDown[static_cast<unsigned>(Key)]); };
        int DX = DownKey(K::Right) - DownKey(K::Left);
        int DY = DownKey(K::Down) - DownKey(K::Up);
        // The web game scrolls at the edges of the whole canvas, including
        // the sidebar and command strip. Unvisited and letterbox pixels do not count.
        if (const auto Edge = EdgePan(Data, S); Edge.Id)
        {
            if (Edge.DX) DX = Edge.DX;
            if (Edge.DY) DY = Edge.DY;
        }
        const auto Pixels = int(std::round(std::clamp(DeltaSeconds, 0.0, .13) * 470.0 * S.CameraSpeed / 6.0));
        if (Pixels && (DX || DY)) Pan(Pixels * DX, Pixels * DY);
    }
}
} // namespace Maho::Skirmish
