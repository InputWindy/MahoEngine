#include "Painter.h"
#include "Screen.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
using std::to_string;
constexpr std::string_view PlayerName = "Commander";

unsigned NextGlyph(std::string_view& Utf8)
{
    const auto First = static_cast<unsigned char>(Utf8.front());
    Utf8.remove_prefix(1);
    if (First < 128) return First;
    if (First < 194 || First > 244) return '?';
    const int Count = First < 224 ? 1 : First < 240 ? 2 : 3;
    unsigned Code = First & (63u >> Count);
    for (int I = 0; I < Count; ++I)
    {
        if (Utf8.empty() || (Utf8.front() & 192) != 128) return '?';
        Code = Code * 64 + (Utf8.front() & 63);
        Utf8.remove_prefix(1);
    }
    return Code;
}

int HalfEms(std::string_view Label)
{
    int Total = 0;
    while (!Label.empty())
        Total += NextGlyph(Label) < 128 ? 1 : 2;
    return Total;
}

int Width(std::string_view Label) { return HalfEms(Label) * 8; }

bool Hover(const FButton& B, const FScreen& S)
{
    return B.Contains(S.MouseX, S.MouseY);
}

std::string_view Hint(EButton Button)
{
    switch (Button)
    {
    case EButton::Solo:
        return "開始單人遊戲。";
    case EButton::Skirmish:
        return "挑選戰場和對手。";
    case EButton::Start:
        return "開始遊戲。";
    case EButton::Back:
        return "返回上一頁。";
    case EButton::Quit:
        return "退出遊戲。";
    case EButton::Country:
        return "選擇作戰國家。";
    case EButton::Enemy:
        return "選擇敵方國家。";
    case EButton::Difficulty:
        return "選擇電腦難度。";
    case EButton::Pace:
        return "遊戲速度";
    case EButton::Credits:
        return "調整起始資金。";
    case EButton::Count:
        return "調整部隊數量。";
    case EButton::Super:
        return "允許使用超級武器。";
    default:
        return {};
    }
}
} // namespace

FPainter::FPainter(const std::filesystem::path& Content)
{
    std::ifstream Input(Content / "atlas.tsv");
    if (!Input) throw std::runtime_error("Cannot open Skirmish/atlas.tsv");
    std::string Line;
    while (std::getline(Input, Line))
    {
        std::istringstream Row(Line);
        FRegion R{};
        std::string Name;
        if (!(Row >> Name >> R.X >> R.Y >> R.W >> R.H >> R.Ax >> R.Ay) || R.X < 0 || R.Y < 0 || R.W <= 0 ||
            R.H <= 0 || R.X > int(FDisplay::AtlasSide) - R.W || R.Y > int(FDisplay::AtlasSide) - R.H ||
            !Atlas.emplace(Name, R).second)
            throw std::runtime_error("Invalid atlas entry: " + Line);
    }
    for (auto Key : {"terrain", "menu.title", "black", "white", "green", "yellow", "red", "shade", "panel", "dark",
                     "steel", "glyph.63", "glyphw.63", "glyphb.63", "status.parasite", "menu.scorea",
                     "menu.scores", "scorePanel", "score.prompt", "status.primary", "plotTip", "hoverTip",
                     "guideOutline", "guideGreen", "guideCore", "rallyLine"})
        if (!Atlas.contains(Key)) throw std::runtime_error(std::string("Missing atlas entry: ") + Key);
    for (auto Key : {"link.charge", "link.support", "link.split", "link.beam", "link.electric",
                     "link.radiation", "link.white", "link.wave", "link.mend"})
        if (!Atlas.contains(Key) || Atlas.at(Key).W != 256 || Atlas.at(Key).H != 1)
            throw std::runtime_error(std::string("Invalid link ramp: ") + Key);
    Batch.reserve(1600);
    HitMask.resize(FDisplay::AtlasSide * FDisplay::AtlasSide / 8);
    std::ifstream Mask(Content / "hit.bin", std::ios::binary);
    if (!Mask.read(reinterpret_cast<char*>(HitMask.data()), HitMask.size()) || Mask.peek() != EOF)
        throw std::runtime_error("missing or invalid selection mask");
}

int FPainter::PickPixel(const FView& View, const FScreen& S) const
{
    if (View.Frame != HitFrame || S.Options.MapIndex != HitMap || S.Options.Seed != HitSeed) return 0;
    const int X = S.CameraX + S.MouseX, Y = S.CameraY + S.MouseY;
    for (auto It = Parts.rbegin(); It != Parts.rend(); ++It)
    {
        const auto& R = It->Sprite;
        const int U = X - It->X, V = Y - It->Y;
        if (U < 0 || V < 0 || U >= R.W || V >= R.H) continue;
        const auto Bit = (R.Y + V) * FDisplay::AtlasSide + R.X + U;
        if (HitMask[Bit >> 3] & (1u << (Bit & 7))) return It->Serial;
    }
    return 0;
}

// Clip the world before drawing opaque or transparent interface elements.
// A flat fill samples the center of one texel even when stretched.
void FPainter::Quad(int X, int Y, int W, int H, int U, int V, int SW, int SH, bool Terrain)
{
    if (W <= 0 || H <= 0 || X >= ClipWidth || Y >= ClipHeight || X + W <= 0 || Y + H <= 0) return;
    const int X0 = std::max(0, X), Y0 = std::max(0, Y);
    const int X1 = std::min(ClipWidth, X + W), Y1 = std::min(ClipHeight, Y + H);
    const float ScaleX = float(SW) / float(W), ScaleY = float(SH) / float(H);
    Batch.push_back({float(X0), float(Y0), float(X1 - X0), float(Y1 - Y0),
                     float(U) + (SW ? float(X0 - X) * ScaleX : .5f), float(V) + (SH ? float(Y0 - Y) * ScaleY : .5f),
                     float(X1 - X0) * ScaleX, float(Y1 - Y0) * ScaleY, Terrain});
}

void FPainter::Image(std::string_view Id, int X, int Y, int W, int H)
{
    const auto It = Atlas.find(Id);
    if (It == Atlas.end()) return;
    const FRegion& R = It->second;
    Quad(X - R.Ax, Y - R.Ay, W > 0 ? W : R.W, H > 0 ? H : R.H, R.X, R.Y, R.W, R.H);
}

void FPainter::Fill(std::string_view Color, int X, int Y, int W, int H)
{
    const auto& R = Atlas.find(Color)->second;
    Quad(X, Y, W, H, R.X, R.Y, 0, 0);
}

void FPainter::Border(std::string_view Color, int X, int Y, int W, int H)
{
    if (W <= 0 || H <= 0) return;
    Fill(Color, X, Y, W, 1);
    Fill(Color, X, Y + H - 1, W, 1);
    Fill(Color, X, Y, 1, H);
    Fill(Color, X + W - 1, Y, 1, H);
}

void FPainter::Text(std::string_view Label, int X, int CenterY, bool Center, bool White)
{
    if (Center) X -= Width(Label) / 2;
    while (!Label.empty())
    {
        const unsigned Code = NextGlyph(Label);
        if (Code != 32 && Code != 12288)
        {
            auto Id = to_string(Code);
            if (!Atlas.contains("glyph." + Id)) Id = "63";
            Image("glyphb." + Id, X + 1, CenterY - 7);
            Image((White ? "glyphw." : "glyph.") + Id, X, CenterY - 8);
        }
        X += Code < 128 ? 8 : 16;
    }
}

void FPainter::MenuKey(const FButton& B, const FScreen& S)
{
    const bool Hot = Hover(B, S);
    Image(Hot ? S.Pressed ? "menu.key.2" : "menu.key.1" : "menu.key.0", B.X, B.Y, B.W, B.H);
    Text(B.Label, B.X + B.W / 2, B.Y + B.H / 2, true, Hot);
}

void FPainter::Menu(const FCatalog& Data, const FScreen& S)
{
    const bool Setup = S.Page == EPage::Setup;
    Image(Setup || S.Page == EPage::Maps || S.Page == EPage::Files ? "menu.setup" : "menu.title", 0, 0);
    Image("menu.rack", 632, 0);
    Image("menu.bar", 0, 568);
    const auto Preview = [&](int Index) {
        const auto Key = "preview." + to_string(Index);
        Fill("black", 644, 37, 144, 112);
        const auto It = Atlas.find(Key);
        if (It == Atlas.end())
        {
            Image("menu.preview", 644, 37, 144, 112);
            return;
        }
        const auto& R = It->second;
        const auto Scale = std::min(144. / R.W, 112. / R.H);
        const int W = int(R.W * Scale), H = int(R.H * Scale);
        Image(Key, 716 - W / 2, 93 - H / 2, W, H);
    };
    if (S.Page == EPage::Maps || S.Page == EPage::Files)
    {
        if (S.Page == EPage::Maps)
        {
            Preview(S.MapChoice);
            Text("自訂戰役", 716, 18, true);
            Text("選擇迎擊", 316, 100, true);
            Text("遊戲類型", 197, 159, true);
            Text("遊戲地圖", 423, 159, true);
            Fill("panel", 93, 181, 206, 273);
            Border("red", 93, 181, 206, 273);
            Text("作戰", 106, 193);
            Fill("panel", 308, 181, 240, 273);
            Border("red", 308, 181, 240, 273);
            Text(Data.Maps.at(S.MapChoice).Code, 716, 180, true);
        }
        else
        {
            Text(S.Saving ? "儲存遊戲" : "載入儲存遊戲", 716, 18, true);
            Text("選擇存檔", 314, 81, true);
            for (int I = 1; I <= 8; ++I)
            {
                const int Y = 118 + (I - 1) * 46;
                Fill("panel", 154, Y, 320, 40);
                Border("red", 154, Y, 320, 40);
                Text(to_string(I) + "    空白", 168, Y + 20);
            }
            if (!S.Notice.empty()) Text(S.Notice, 314, 523, true);
        }
        for (const auto& B : S.Buttons)
        {
            if (B.X >= FieldWidth) { MenuKey(B, S); continue; }
            const bool Selected = B.Action == EButton::SelectMap && S.MapChoice == B.Value;
            const bool Hot = Hover(B, S);
            Fill(Selected || Hot ? "red" : "panel", B.X + 1, B.Y + 1, B.W - 2, B.H - 2);
            if (B.Action != EButton::SelectMap) Border(Hot ? "yellow" : "red", B.X, B.Y, B.W, B.H);
            Text(B.Label, B.X + (B.Action == EButton::FileSlot ? 14 : 7), B.Y + B.H / 2, false, Hot || Selected);
        }
        return;
    }
    Text(Setup ? "遭遇戰模式" : S.Page == EPage::Solo ? "單人遊戲" : "主選單", 716, 18, true);
    if (!Setup)
    {
        Image("menu.meter", 671, 48);
        if (S.Page == EPage::Title) Text("版本 1.0", 717, 589, true);
    }
    else
    {
        Preview(S.Options.MapIndex);
        Fill("black", 647, 163, 139, 65);
        Text("作戰", 716, 180, true);
        Text(Data.Maps.at(S.Options.MapIndex).Name, 716, 205, true);
        Text("指揮官", 209, 62, true);
        Text("國家", 410, 62, true);
        Text("顏色", 503, 62, true);
        Fill("panel", 133, 78, 152, 24);
        Border("red", 133, 78, 152, 24);
        Text(PlayerName, 138, 90);
        Image("flag." + to_string(S.Options.Country), 296, 78);
        Image("flag." + to_string(S.Options.Enemy), 296, 105);
        Fill("green", 475, 78, 56, 24);
        Fill("red", 475, 105, 56, 24);
    }

    for (const auto& B : S.Buttons)
    {
        const bool Hot = Hover(B, S);
        const int Cy = B.Y + B.H / 2;
        switch (B.Action)
        {
        case EButton::Country:
        case EButton::Enemy:
        case EButton::Difficulty:
            Fill("panel", B.X, B.Y, B.W, B.H);
            Border(Hot ? "yellow" : "red", B.X, B.Y, B.W, B.H);
            Image("menu.down", B.X + B.W - 19, B.Y + 1);
            Text(B.Label, B.X + 5, Cy, false, Hot);
            break;
        case EButton::Fast:
        case EButton::Redeploy:
        case EButton::Crates:
        case EButton::Super:
            Image((B.Action == EButton::Fast ? S.Options.Fast : B.Action == EButton::Redeploy ? S.Options.Redeploy :
                   B.Action == EButton::Crates ? S.Options.Crates : S.Options.Super) ? "menu.check" : "menu.uncheck",
                  B.X, B.Y + 2);
            Text(B.Label, B.X + 26, Cy, false, Hot);
            break;
        case EButton::Pace:
        case EButton::Credits:
        case EButton::Count: {
            const bool Money = B.Action == EButton::Credits;
            const bool Pace = B.Action == EButton::Pace;
            Text(Pace ? "遊戲速度" : Money ? "資金" : "部隊數", 299, Cy);
            Fill("panel", B.X, B.Y, B.W, B.H);
            Border(Hot ? "yellow" : "red", B.X, B.Y, B.W, B.H);
            const int Step = Pace ? S.Speed * 68 / 6 : Money ? (S.Options.Cash - 5000) * 68 / 5000 : (S.Options.Units - 1) * 68 / 9;
            Image("menu.grip", B.X + 1 + std::clamp(Step, 0, 68), B.Y + 1);
            Border("red", B.X + B.W - 50, B.Y, 50, B.H);
            Text(B.Label, B.X + B.W - 25, Cy, true, Hot);
            break;
        }
        default:
            MenuKey(B, S);
            break;
        }
    }
    if (const auto* B = S.Hit(S.MouseX, S.MouseY))
    {
        Text(Hint(B->Action), 10, 584);
        if (B->Action == EButton::Country || B->Action == EButton::Enemy || B->Action == EButton::Difficulty)
            Text("右鍵反向調整", 525, 584);
    }
}

void FPainter::UpdateFog(const FCatalog& Data, const FView& V)
{
    if (V.Revealed) return;
    bool Reset = FogMap != &Data || V.Frame < FogFrame || PreviousExplored.size() != V.Explored.size() ||
                 FogWidth != (Data.Width + FogStep - 1) / FogStep ||
                 FogHeight != (Data.Height + FogStep - 1) / FogStep;
    FogFrame = V.Frame;
    if (!Reset && PreviousExplored == V.Explored) return;
    // Radar infiltration, restarting or loading a different save can revoke
    // cells without changing the catalog or decreasing the frame number.
    if (!Reset)
        for (std::size_t I = 0; I < PreviousExplored.size(); ++I)
            if (PreviousExplored[I] && !V.Explored[I])
            {
                Reset = true;
                break;
            }
    if (Reset)
    {
        FogMap = &Data;
        FogWidth = (Data.Width + FogStep - 1) / FogStep;
        FogHeight = (Data.Height + FogStep - 1) / FogStep;
        Fog.assign(FogWidth * FogHeight, 3);
        PreviousExplored.assign(V.Explored.size(), 0);
    }

    // screen.js paintFog opens ellipses in doubled-Y screen coordinates.
    // Accumulate the least opaque layer from each newly explored center.
    constexpr int Radius = 71;
    const auto Count = std::min(V.Explored.size(), Data.Cells.size());
    for (std::size_t I = 0; I < Count; ++I)
    {
        if (!V.Explored[I] || PreviousExplored[I]) continue;
        const auto& C = Data.Cells[I];
        const int Left = std::max(0, (C.Px - Radius) / FogStep);
        const int Right = std::min(FogWidth - 1, (C.Px + Radius) / FogStep);
        const int Top = std::max(0, (C.Py - Radius / 2) / FogStep);
        const int Bottom = std::min(FogHeight - 1, (C.Py + Radius / 2) / FogStep);
        for (int Y = Top; Y <= Bottom; ++Y)
        {
            const int Dy = 2 * (Y * FogStep + FogStep / 2 - C.Py);
            for (int X = Left; X <= Right; ++X)
            {
                auto& Alpha = Fog[Y * FogWidth + X];
                if (!Alpha) continue;
                const int Dx = X * FogStep + FogStep / 2 - C.Px, D2 = Dx * Dx + Dy * Dy;
                const unsigned char Layer = D2 <= 44 * 44 ? 0 : D2 <= 58 * 58 ? 1 : D2 <= Radius * Radius ? 2 : 3;
                Alpha = std::min(Alpha, Layer);
            }
        }
    }
    PreviousExplored = V.Explored;
}

void FPainter::DrawFog(int X, int Y, int W, int H, int SourceX, int SourceY, int SourceW, int SourceH)
{
    const bool Radar = W != SourceW || H != SourceH;
    // Snap the field to world texels, so moving the camera does not cause
    // the edge to flicker. Radar samples once per destination pixel.
    const int Step = Radar ? 1 : FogStep;
    const int StartX = Radar ? 0 : -(SourceX % Step);
    const int StartY = Radar ? 0 : -(SourceY % Step);
    for (int J = StartY; J < H; J += Step)
    {
        const int Py = Radar ? SourceY + (2 * J + 1) * SourceH / (2 * H) : SourceY + J;
        const auto* Row = Fog.data() + std::clamp(Py / FogStep, 0, FogHeight - 1) * FogWidth;
        int Begin = StartX, Layer = 0;
        for (int I = StartX; I < W + Step; I += Step)
        {
            const int Px = Radar ? SourceX + (2 * I + 1) * SourceW / (2 * W) : SourceX + I;
            const int Next = I < W ? Row[std::clamp(Px / FogStep, 0, FogWidth - 1)] : 0;
            if (Next == Layer) continue;
            if (Layer)
            {
                const int Length = std::min(I, W) - Begin;
                Fill(Layer == 3 ? "black" : "shade", X + Begin, Y + J, Length, Step);
                if (Layer == 2) Fill("shade", X + Begin, Y + J, Length, Step);
            }
            Begin = I;
            Layer = Next;
        }
    }
}

void FPainter::DrawGaps(const FCatalog& Data, const FView& V, const FScreen& S)
{
    // This is a temporary screen-space mask. Overlapping sight disks cut a
    // single opening through all generators without erasing the exploration map.
    constexpr int W = (FieldWidth + FogStep - 1) / FogStep, H = (FieldHeight + FogStep - 1) / FogStep;
    std::array<unsigned char, W * H> Mask{};
    bool Active = false;
    const auto Disk = [&](const FActor& A, int Radius, bool Reveal)
    {
        if (Radius <= 0) return;
        const auto [X, Y] = Project(Data, S, A.X, A.Y);
        const int Left = std::max(0, (X - Radius) / FogStep);
        const int Right = std::min(W - 1, (X + Radius) / FogStep);
        const int Top = std::max(0, (Y - Radius / 2) / FogStep);
        const int Bottom = std::min(H - 1, (Y + Radius / 2) / FogStep);
        if (Left > Right || Top > Bottom) return;
        Active = true;
        for (int Row = Top; Row <= Bottom; ++Row)
        {
            const int Dy = 2 * (Row * FogStep + FogStep / 2 - Y);
            for (int Col = Left; Col <= Right; ++Col)
            {
                const int Dx = Col * FogStep + FogStep / 2 - X;
                const int D2 = Dx * Dx + Dy * Dy;
                if (D2 > Radius * Radius) continue;
                auto& Pixel = Mask[Row * W + Col];
                if (Reveal) Pixel = 0;
                else
                {
                    // screen.js holds full opacity up to .86r and fades to zero by r.
                    const int Alpha = std::min(16, int(std::round((1. - std::sqrt(D2) / Radius) * (16. / .14))));
                    Pixel = static_cast<unsigned char>(Pixel + ((16 - Pixel) * Alpha + 8) / 16);
                }
            }
        }
    };
    for (int Id : V.Gaps)
        if (const auto* A = Actor(V, Id); A && A->Team > 0 && !A->Build && V.Houses[A->Team].Powered())
            Disk(*A, Data.Rules[A->Type].GapRadiusInCells * 42, false);
    if (!Active) return;
    for (const auto& A : V.Actors)
        if (A.Team == 0 && A.HP > 0 && !A.Build && !A.Riding)
        {
            const int Sight = A.LastSightRange >= 0 ? A.LastSightRange : Data.SightRadius(Data.Rules[A.Type], false);
            Disk(A, Sight * 42, true);
        }
    std::array<FRegion, 17> Levels{};
    for (int I = 1; I < 16; ++I) Levels[I] = Atlas.at("gap." + to_string(I));
    Levels[16] = Atlas.at("black");
    for (int Row = 0; Row < H; ++Row)
        for (int Col = 0; Col < W;)
        {
            const auto Alpha = Mask[Row * W + Col];
            const int Start = Col++;
            while (Col < W && Mask[Row * W + Col] == Alpha) ++Col;
            if (Alpha)
                Quad(Start * FogStep, Row * FogStep, (Col - Start) * FogStep, FogStep,
                     Levels[Alpha].X, Levels[Alpha].Y, 0, 0);
        }
}

void FPainter::World(const FCatalog& Data, const FView& V, const FScreen& S)
{
    ClipWidth = FieldWidth;
    ClipHeight = FieldHeight;
    const auto& Zone = Data.Maps[Data.LoadedMapIndex].Zone;
    if (Data.LoadedMapIndex)
        Quad(0, 0, FieldWidth, FieldHeight, S.CameraX - Data.Bounds.X, S.CameraY - Data.Bounds.Y,
             FieldWidth, FieldHeight, true);
    else
    {
        const auto& Land = Atlas.at("terrain");
        Quad(0, 0, FieldWidth, FieldHeight, Land.X + S.CameraX, Land.Y + S.CameraY, FieldWidth, FieldHeight);
    }

    for (auto [Index, Count] : V.Minerals)
    {
        if (Count <= 0) continue;
        const FCell* C = Data.Cell(Index % 512, Index / 512);
        if (!C || !V.Known(Data, *C)) continue;
        const int X = C->Px - S.CameraX, Y = C->Py - S.CameraY;
        if (X < -30 || X > FieldWidth + 30 || Y < -20 || Y > FieldHeight + 20) continue;
        const auto Variant = to_string((3 * C->X + C->Y) % 5);
        const bool Gem = C->Gem && !V.SpentGems.contains(Index);
        Image((Gem ? "gem." : "ore.") + Variant + "." + to_string(std::min(Count, 12) - 1), X, Y);
    }
    for (std::size_t I = 0; I < Data.Deposits.size() && I < V.DepositFrames.size(); ++I)
    {
        if (V.DepositFrames[I] <= 0) continue;
        const auto& Source = Data.Deposits[I];
        const auto* C = Data.Cell(Source.X, Source.Y);
        if (!C || !V.Known(Data, *C)) continue;
        Image("mine." + Source.Id + Zone + "." + to_string(V.DepositFrames[I]),
              C->Px - S.CameraX, C->Py - S.CameraY);
    }
    for (const auto& Ruin : V.Ruins)
    {
        const auto* C = Data.Cell(Ruin.X, Ruin.Y);
        if (!C || !V.Known(Data, *C)) continue;
        Image("civic." + to_string(Ruin.CivicImage) + ".rubble", C->Px - S.CameraX, C->Py - S.CameraY);
    }
    for (const auto& Q : V.Radiation)
    {
        const auto* C = Data.Cell(int(std::round(Q.X)), int(std::round(Q.Y)));
        if (!C || Q.End <= V.Frame || !V.Known(Data, *C)) continue;
        const int X = C->Px - S.CameraX, Y = C->Py - S.CameraY;
        const float Radius = Q.Radius * 42.f;
        if (X + Radius < 0 || X - Radius > FieldWidth || Y + Radius * .5f < 0 || Y - Radius * .5f > FieldHeight)
            continue;
        // screen.js draws a fading 2:1 radial glow. Approximate its alpha
        // with three layers of the atlas's translucent radiation swatch.
        const float Peak = .55f * (Q.End - V.Frame) / (Q.End - Q.Born);
        for (int J = -int(Radius * .5f); J <= int(Radius * .5f); ++J)
        {
            const float Dither = (float((J * 13) & 31) + .5f) / 32.f;
            float Alpha = 0.f;
            for (int Layer = 0; Layer < 3; ++Layer)
            {
                const float Step = (1.f - Alpha) * (63.f / 255.f);
                const float Limit = Alpha + Step * Dither;
                if (Limit >= Peak) break;
                const float R = Radius * (1.f - Limit / Peak);
                if (2 * std::abs(J) >= R) break;
                const int Span = int(std::sqrt(R * R - 4.f * J * J));
                Fill("radiationGlow", X - Span, Y + J, Span * 2 + 1, 1);
                Alpha += Step;
            }
        }
    }
    for (const auto& [Index, Expiry] : V.Crates)
    {
        const auto* C = Data.Cell(Index % 512, Index / 512);
        if (!C || Expiry <= V.Frame || !V.Known(Data, *C)) continue;
        Image((C->Water ? "crate.water." : "crate.") + Zone, C->Px - S.CameraX, C->Py - S.CameraY);
    }

    if (!V.Gaps.empty()) DrawGaps(Data, V, S);
    struct FVisible
    {
        const FActor* Actor;
        const FRule* Rule;
        FPoint Origin;
        int Depth;
    };
    std::vector<FVisible> Order;
    std::map<int, const FActor*> Walls;
    Order.reserve(V.Actors.size());
    for (const auto& A : V.Actors)
    {
        if (A.HP <= 0 || A.Riding) continue;
        // A tracked vehicle is painted by its live factory, even while the
        // closed first phase hides it. Selling the factory releases the layer.
        if (A.Egress.Track)
        {
            const auto* Plant = Actor(V, A.Egress.Plant);
            if (Plant && !Plant->Riding && !Plant->Selling && Plant->Bay.Vehicle == A.Serial) continue;
        }
        auto P = Project(Data, S, A.X, A.Y);
        if (P.X < -280 || P.X > FieldWidth + 220 || P.Y < -200 || P.Y > FieldHeight + 290) continue;
        if (!V.DisplayActor(Data, A)) continue;
        const FRule& R = Data.Rules[A.Type];
        if (R.Wall) Walls.emplace(Key(int(A.X), int(A.Y)), &A);
        Order.push_back({&A, &R, P, P.Y + (R.Air ? 600 : 0)});
    }
    std::stable_sort(Order.begin(), Order.end(),
                     [](const FVisible& A, const FVisible& B) { return A.Depth < B.Depth; });
    const auto RegisterPart = [&](const FRegion& Layer, int X, int Y, int Serial)
    {
        if (Serial) Parts.push_back({Serial, X - Layer.Ax + S.CameraX, Y - Layer.Ay + S.CameraY, Layer});
    };
    const auto DrawFrame = [&](const auto& Entry, int X, int Y, int Serial = 0)
    {
        if (Entry == Atlas.end()) return;
        const auto& Layer = Entry->second;
        RegisterPart(Layer, X, Y, Serial);
        Quad(X - Layer.Ax, Y - Layer.Ay, Layer.W, Layer.H, Layer.X, Layer.Y, Layer.W, Layer.H);
        if (!Entry->first.starts_with("enemy.")) return;
        const std::string Prefix = Entry->first + ".red.";
        for (auto I = Atlas.lower_bound(Prefix); I != Atlas.end() && I->first.starts_with(Prefix); ++I)
        {
            const auto& Patch = I->second;
            Quad(X - Patch.Ax, Y - Patch.Ay, Patch.W, Patch.H, Patch.X, Patch.Y, Patch.W, Patch.H);
        }
    };
    const auto DrawActor = [&](const auto& Draw, const FVisible& Item) -> void
    {
        const auto& A = *Item.Actor;
        const auto& R = *Item.Rule;
        auto [X, Y] = Item.Origin;
        // Disguises can have a visible silhouette without an identifiable unit.
        // Such a sprite must have neither a hit mask nor any status overlays.
        const bool Concealed = V.Concealed(Data, A);
        const bool Hidden = Concealed && A.Team > 0 && !V.Detected(Data, A, 0);
        const bool ShowDisguise = Concealed && (A.Team == 0 || Hidden);
        const bool Tree = ShowDisguise && R.DisguiseWhenStill;
        const bool Spy = ShowDisguise && A.DisguiseType >= 0 && A.DisguiseType < int(Data.Rules.size());
        const auto& Appearance = Spy ? Data.Rules[A.DisguiseType] : R;
        const int ColorTeam = Spy && A.DisguiseTeam >= 0 ? A.DisguiseTeam : A.Team;
        const int PickId = Hidden ? 0 : A.Serial;
        if (R.Air)
        {
            Image("shadow", X - 16, Y - 7, 32, 14);
            Y -= 44;
        }
        std::string Base = A.CivicImage >= 0
                                     ? "civic." + to_string(A.CivicImage)
                                     : (ColorTeam == 1 ? "enemy." : R.Building ? "build." : "unit.") + Appearance.Id;
        if (Concealed && R.Underwater) Base = "under." + Base;
        const std::string Direction = "." + to_string(A.Direction & 15);
        std::string Name = R.Building ? Base : Base + Direction;
        const int SinceShot = V.Frame + 10 - A.FiringUntil;
        const bool Shooting = V.Frame < A.FiringUntil;
        // clip.* rows store the source sequence length and rate in Ax and Ay.
        // The production clock, on-map construction and factory animations use
        // distinct time bases in the web client. All pause with the simulation.
        const auto Clip = [&](const std::string& Key) -> const FRegion*
        {
            const auto Entry = Atlas.find("clip." + Appearance.Id + Key);
            return Entry == Atlas.end() ? nullptr : &Entry->second;
        };
        const auto* House = A.Team >= 0 && A.Team < int(V.Houses.size()) ? &V.Houses[A.Team] : nullptr;
        std::string Action, Door;
        bool Working = false;
        if (Tree)
        {
            const auto& Code = Data.Maps[Data.LoadedMapIndex].Code;
            const char Climate = Code.size() > 1 ? Code[Code.size() - 2] : 'T';
            Name = std::string("camo.") + (Climate == 'S' || Climate == 'U' ? Climate : 'T') + "." +
                   to_string(A.Serial % 4);
        }
        else if (R.Wall)
        {
            // Same-owner orthogonal links in web world.js order.
            const int Here = Key(int(A.X), int(A.Y));
            int Links = 0, Bit = 1;
            for (int Offset : {-512, 1, 512, -1})
            {
                const auto Near = Walls.find(Here + Offset);
                if (Near != Walls.end() && Near->second->Team == A.Team && Near->second->Type == A.Type)
                    Links |= Bit;
                Bit *= 2;
            }
            const int Stage = std::clamp(3 * (R.Strength - A.HP) / std::max(1, R.Strength), 0, 2);
            Action = ".wall." + (Zone == "tem" ? std::string{} : Zone + ".") + to_string(16 * Stage + Links);
        }
        else if (R.Building)
        {
            if (A.Build > 0 || A.Selling > 0)
            {
                if (const auto* Make = Clip(".make"))
                {
                    const double Progress = A.Selling ? double(A.Selling) / std::max(1, R.SaleDuration) :
                                                        1.0 - double(A.Build) / std::max(1, R.BuildUp);
                    Action = ".make." + to_string(std::clamp(int(Progress * Make->Ax), 0, Make->Ax - 1));
                }
            }
            else if (Atlas.contains(Name + ".door.idle"))
            {
                // The second set of door layers is damage at or below half HP,
                // independent of the phase that opens the door.
                Door = A.HP * 2 <= R.Strength ? ".door.damaged" : ".door";
                Action = Door + (A.Bay.Phase > 0 ? ".opened" : ".idle");
            }
            else
            {
                if (A.HP * 2 < R.Strength && Atlas.contains(Name + ".damaged")) Action = ".damaged";
                if (House && !House->Queues[0].empty())
                {
                    if (const auto* Work = Clip(Action + ".work"))
                    {
                        Action += ".work." + to_string((V.Frame / 4) % Work->Ax);
                        Working = true;
                    }
                }
            }
        }
        else if (R.Foot && !A.Moving && !Shooting && V.Frame >= A.DeployAt && V.Frame - A.DeployAt < 30)
        {
            const std::string Sequence = A.Stance ? ".Deploy" : ".Undeploy";
            if (const auto* Track = Clip(Sequence))
                Name = Base + Sequence + "." + to_string((V.Frame - A.DeployAt) * Track->Ax / 30);
        }
        else if (A.Stance || Shooting || A.Moving)
        {
            const std::string Sequence = A.Stance ? (Shooting ? ".deployedFire" : ".deployed")
                                                  : (Shooting ? ".shoot" : ".walk");
            if (const auto* Track = Clip(Sequence))
                Action = Sequence + "." + to_string((V.Frame / 4) % Track->Ax);
        }
        else if (R.Foot && !R.Air && V.Frame >= 75)
        {
            const int Age = V.Frame + A.Serial * 97;
            const bool Cheer = (V.Winner == 0 || V.Frame < S.CheerUntil) && A.Team == 0 && Clip(".Cheer");
            const std::string Sequence = Cheer ? ".Cheer" : (Age / 347) % 2 ? ".Idle2" : ".Idle1";
            if (const auto* Track = Clip(Sequence))
            {
                const int Pose = Cheer ? (V.Frame / 2) % Track->Ax : (Age % 347) / 4;
                if (Pose < Track->Ax) Name = Base + Sequence + "." + to_string(Pose);
            }
        }
        const auto* Variant = A.IFVMode > 0 ? Clip(".turret." + to_string(A.IFVMode)) : nullptr;
        if (Variant)
            Name = (A.Team == 1 ? "enemy.TURRET" : "unit.TURRET") + to_string(Variant->Ax) + Direction;
        auto It = Action.empty() ? Atlas.end() : Atlas.find(Name + Action);
        if (It == Atlas.end()) It = Atlas.find(Name);
        if (It == Atlas.end()) return;
        if (R.Foot && !R.Air) Image("shadow", X - 5, Y - 2, 12, 4);
        if (R.Kind == 'V' && !R.Boat && !R.Air && !R.Underwater && !Tree)
        {
            const int Radius = std::clamp(It->second.W * 38 / 100, 7, 25);
            Image("shadow", X + 4 - Radius, Y - 1 - Radius / 2, Radius * 2, Radius);
        }
        const auto Hull = R.Kind == 'V' && !Variant && !Tree ? Atlas.find(Base + "Hull" + Direction) : Atlas.end();
        // screen.js tankBaseFrame centers the cropped stationary base on the
        // cell. Construction frames retain their original per-frame anchors.
        const bool Deployed = R.TickTank && !A.Build && !A.Selling;
        const int BodyY = Deployed ? Y + It->second.Ay - (It->second.H + 1) / 2 : Y;
        if (Hull != Atlas.end())
        {
            const int Gun = (A.Gun < 0 ? A.Direction : A.Gun) & 15;
            const double Angle = (Gun - 4) * std::acos(-1.0) / 8;
            const double Kick = Shooting ? std::max(0, 6 - SinceShot) * .5 : 0;
            DrawFrame(Hull, X, Y, PickId);
            DrawFrame(Atlas.find(Base + "Gun." + to_string(Gun)),
                      X - int(std::round(std::cos(Angle) * Kick)), Y - int(std::round(std::sin(Angle) * Kick)), PickId);
        }
        else DrawFrame(It, X, BodyY, Door.empty() ? PickId : 0);
        if (Hidden) return;
        if (!Door.empty())
        {
            const auto* Vehicle = A.Bay.Phase > 0 && A.Bay.Vehicle ? Actor(V, A.Bay.Vehicle) : nullptr;
            if (Vehicle && Vehicle->Egress.Track && !Data.Rules[Vehicle->Type].Building &&
                V.DisplayActor(Data, *Vehicle))
            {
                const auto Origin = Project(Data, S, Vehicle->X, Vehicle->Y);
                Draw(Draw, FVisible{Vehicle, &Data.Rules[Vehicle->Type], Origin, Origin.Y});
                DrawFrame(Atlas.find(Name + Door + ".front"), X, Y, PickId);
            }
            const int Age = std::max(0, V.Frame - A.SpawnFrame);
            for (const auto* Suffix : {".smoke", ".ring"})
            {
                const auto Key = Door + Suffix;
                if (const auto* Track = Clip(Key))
                {
                    const int Pose = Age / Track->Ay % Track->Ax;
                    DrawFrame(Atlas.find(Name + Key + "." + to_string(Pose)), X, Y, PickId);
                }
            }
            // screen.js adds the complete factory hit box after the embedded
            // vehicle. Even the background pixels have priority in overlaps.
            RegisterPart(It->second, X, Y, PickId);
        }
        else if (R.Building && !A.Build && !A.Selling && !Working)
        {
            for (int Index = 0;; ++Index)
            {
                const auto Key = Action + ".motion." + to_string(Index);
                const auto* Motion = Clip(Key);
                if (!Motion) break;
                const int Frame = int((6LL * V.Frame / Motion->Ay) % Motion->Ax);
                DrawFrame(Atlas.find(Name + Key + "." + to_string(Frame)), X, Y, A.Serial);
            }
            if (House && !R.SuperWeapon.empty() && Clip(".special.0"))
            {
                const auto* Info = Data.Special(R.SuperWeapon);
                const auto Charge = House->Charge.find(R.SuperWeapon);
                const int Done = Charge == House->Charge.end() ? 0 : Charge->second;
                const int Remaining = Info ? Info->Recharge - Done : 0;
                const bool Silo = R.SuperWeapon == "MultiSpecial";
                int Phase = !Info || Charge == House->Charge.end() ? 0 : Remaining <= 0 ? 2
                            : Silo ? int(Remaining <= 32) : int(Done > 0);
                const int SinceUse = V.Frame - A.LastUsed;
                if (A.LastUsed >= 0 && SinceUse >= 0 && SinceUse < (Silo ? 52 : 64))
                    Phase = Silo && SinceUse < 20 ? 2 : 3;
                if (Phase == 3 && !Clip(".special.3")) Phase = 2;
                const auto Key = ".special." + to_string(Phase);
                if (const auto* Special = Clip(Key))
                {
                    int Frame = (V.Frame / 5) % Special->Ax;
                    if (Silo && Phase == 1) Frame = (32 - Remaining) * Special->Ax / 32;
                    if (Silo && Phase == 3) Frame = (SinceUse - 20) * Special->Ax / 32;
                    const auto Part = Atlas.find(Name + Key + "." + to_string(Frame));
                    DrawFrame(Part, X, Y, A.Serial);
                    // The silo's base is an empty pixel. Its animated layer is
                    // also the visible extent for health bars and hover.
                    if (Part != Atlas.end() && It->second.W == 1) It = Part;
                }
                if (Silo && A.LastUsed >= 0 && SinceUse >= 10 && SinceUse < 55)
                {
                    const int Age = SinceUse - 10;
                    if (Age < 28) Image("fx.nuketo." + to_string(Age * 24 / 28), X, Y - 42);
                    // Only the portion above the silo mouth is visible.
                    const int OldClip = ClipHeight;
                    ClipHeight = std::clamp(Y - 43, 0, OldClip);
                    const auto RiseY = [&](double T) { return Y + 107 - int(std::round(T * 5 + .43 * T * T)); };
                    for (int I = 0; I < 12 && Age >= I * 1.65; ++I)
                        Image("fx.nukepuff." + to_string(I * 20 / 12), X, RiseY(Age - I * 1.65));
                    Image(A.Team == 1 ? "missile.rise.red" : "missile.rise", X, RiseY(Age));
                    ClipHeight = OldClip;
                }
            }
        }
        if (Deployed)
        {
            const int Gun = (A.Gun < 0 ? A.Direction : A.Gun) & 15;
            const auto Turret = (A.Team == 1 ? "enemy." : "unit.") + R.UndeploysInto + "Gun." + to_string(Gun);
            DrawFrame(Atlas.find(Turret), X, Y + 3, PickId);
        }
        const auto& Pic = It->second;
        const int Top = BodyY - Pic.Ay;
        if (R.Civic && !A.Passengers.empty())
        {
            const int Left = X - R.MaxOccupants * 5 / 2;
            const auto Color = A.Team == 0 ? "green" : A.Team == 1 ? "red" : "white";
            for (int I = 0; I < R.MaxOccupants; ++I)
                Fill(I < A.Passengers.size() ? Color : "dark", Left + I * 5, Y + 2, 4, 5);
        }
        if (A.Repair || (R.Building && A.ServiceUntil > V.Frame))
            Image("fx.wrench." + to_string((V.Frame / 4) % 7), X, Y - 48);
        if (!A.Build && R.Building && A.HP * 100 < R.Strength * 47)
            Image("fx.fire." + to_string((V.Frame % 45) * 30 / 45), X - 13, Y - 22);
        if (A.Shield > 0 || A.FlashUntil > V.Frame)
        {
            const auto Color = A.Shield > 0 ? "red" : "white";
            const int H = int(R.Radius * 15) + 4, W = int(R.Radius * 30) + 9;
            int Previous = 0;
            for (int Row = H; Row >= 0; --Row)
            {
                const int Span = int(std::round(W * std::sqrt(1. - double(Row * Row) / (H * H))));
                for (int Sign : {-1, 1})
                {
                    Fill(Color, X - Span, Y - 6 + Sign * Row, Span - Previous + 2, 2);
                    Fill(Color, X + Previous - 1, Y - 6 + Sign * Row, Span - Previous + 2, 2);
                }
                Previous = Span;
            }
        }

        if (A.Parasite && V.Frame % 20 < 15) Image("status.parasite", X, Y - 22);
        const bool Selected = std::find(S.Selected.begin(), S.Selected.end(), A.Serial) != S.Selected.end();
        if (A.Team == 0 && (Spy || (Tree && (Selected || S.AlwaysBars))))
            for (int Dy = -4; Dy <= 4; ++Dy)
            {
                const int Half = 4 - std::abs(Dy);
                Fill("green", X - Half, Y - (Tree ? 8 : 34) + Dy, Half * 2 + 1, 1);
            }
        const bool Hot = R.TickTank || !Door.empty() || A.Egress.Track ? PickPixel(V, S) == A.Serial :
            S.MouseX >= X - Pic.Ax && S.MouseX < X - Pic.Ax + Pic.W && S.MouseY >= Top && S.MouseY < Top + Pic.H;
        if (!S.AlwaysBars && !Selected && !Hot && !A.Build && A.HP >= R.Strength) return;
        const int W = R.Building ? std::max(38, R.Width * 26) : R.Foot ? 18 : 36;
        const int Left = X - W / 2, Bar = std::max(2, Top + (R.TickTank ? -11 : R.Building ? 9 : -3));
        const int Hp = std::clamp(W * A.HP / std::max(1, R.Strength), 0, W);
        Fill("black", Left - 1, Bar - 1, W + 2, 5);
        Fill("dark", Left, Bar, W, 3);
        Fill(Hp > W / 2 ? "green" : Hp > W / 4 ? "yellow" : "red", Left, Bar, Hp, 3);
        for (int I = 2; I < Hp; I += 3)
            Fill("shade", Left + I, Bar, 1, 3);
        if (A.Build)
        {
            const int Done = W - W * A.Build / std::max(1, R.BuildUp);
            Fill("black", Left - 1, Bar + 5, W + 2, 5);
            Fill("yellow", Left, Bar + 6, std::clamp(Done, 0, W), 3);
        }
        if (Selected && (A.Primary || R.Id.ends_with("CNST"))) Image("status.primary", X, Y - 52);
        if (!R.Civic && !A.Passengers.empty())
        {
            const int Seats = std::max(1, R.Passengers);
            for (int I = 0; I < std::min(Seats, 12); ++I)
                Fill(I < A.Passengers.size() ? "lime" : "dark", Left + I * W / Seats, Bar + 5,
                     std::max(1, W / Seats - 1), 3);
            Text(to_string(A.Passengers.size()) + "/" + to_string(Seats), X, Y + 14, true);
        }
        if (A.Experience > 0 && R.Cost > 0 && Data.VeteranRatio > 0)
        {
            const int Rank = std::min(2, int(A.Experience / (Data.VeteranRatio * R.Cost)));
            for (int I = 0; I < Rank; ++I)
            {
                Fill("yellow", Left + I * 8, Bar - 6, 5, 2);
                Fill("yellow", Left + I * 8 + 2, Bar - 8, 1, 6);
            }
        }
        if (!Selected) return;
        const int Z = R.Foot ? 5 : 10;
        for (int Sign : {-1, 1})
        {
            const int Edge = X + Sign * std::max(10, W / 2);
            Fill("white", Edge, Y - Z, 1, Z + Z / 2);
            Fill("white", Edge - (Sign > 0 ? 4 : 0), Y - Z, 5, 1);
            Fill("white", Edge - (Sign > 0 ? 4 : 0), Y + Z / 2, 5, 1);
        }
        if (R.Miner) Fill("yellow", Left, Bar + 5, W * A.Cargo / std::max(1, R.Storage), 2);
        if (!R.Building && !A.Passengers.empty())
            Text("▣ " + to_string(A.Passengers.size()), X, Y + 13, true);
        if (R.Kind == 'A' && A.Ammo >= 0)
            for (int I = 0; I < R.Ammo; ++I)
                Fill(I < A.Ammo ? "yellow" : "dark", Left + I * 7, Bar + 5, 5, 3);
    };
    for (const auto& Item : Order)
        DrawActor(DrawActor, Item);

    // Batch straight segments as horizontal or vertical runs. A shallow line
    // uses one strip per row instead of one quad per pixel along its length.
    const auto Stroke = [&](FPoint Start, FPoint End, std::string_view Color, int Thickness, int Offset = 0)
    {
        if (std::max(Start.X, End.X) < -Thickness || std::max(Start.Y, End.Y) < -Thickness ||
            std::min(Start.X, End.X) >= FieldWidth + Thickness || std::min(Start.Y, End.Y) >= FieldHeight + Thickness)
            return;
        const auto& Texel = Atlas.find(Color)->second;
        const int U = Texel.X + Offset;
        const bool Steep = std::abs(End.Y - Start.Y) > std::abs(End.X - Start.X);
        if (Steep)
        {
            std::swap(Start.X, Start.Y);
            std::swap(End.X, End.Y);
        }
        if (Start.X > End.X) std::swap(Start, End);
        const int Dx = End.X - Start.X, Dy = End.Y - Start.Y;
        const int Rows = std::abs(Dy) + 1;
        int Left = Start.X;
        for (int Row = 0; Row < Rows; ++Row)
        {
            const int Right = Row + 1 == Rows ? End.X + 1 : Start.X + ((2 * Row + 1) * Dx + Rows - 1) / (2 * (Rows - 1));
            const int Top = Start.Y + (Dy < 0 ? -Row : Row) - Thickness / 2;
            if (Steep) Quad(Top, Left, Thickness, Right - Left, U, Texel.Y, 0, 0);
            else Quad(Left, Top, Right - Left, Thickness, U, Texel.Y, 0, 0);
            Left = Right;
        }
    };

    for (const auto& Fx : V.Effects)
    {
        if (Fx.Age < 0 || Fx.Name == "report") continue;
        const auto* C = Data.Cell(int(std::round(Fx.X)), int(std::round(Fx.Y)));
        if (!C || !V.Known(Data, *C)) continue;
        const auto [X, Y] = Project(Data, S, Fx.X, Fx.Y);
        const int Duration = Fx.Duration > 0 ? Fx.Duration : 30;
        if (Fx.Age >= Duration) continue;
        const double Progress = double(Fx.Age) / Duration;
        if (Fx.Name == "income")
        {
            const auto Label = "+" + to_string(Fx.Value);
            int Left = X - int(Label.size()) * 4;
            const int Top = Y - 58 - int(Progress * 34);
            for (const auto Ch : Label)
            {
                const auto Id = to_string(int(Ch));
                Image("glyphb." + Id, Left + 1, Top + 1);
                Image("income." + Id, Left, Top);
                Left += 8;
            }
            continue;
        }
        const bool Link = Fx.Name == "charge" || Fx.Name == "support" || Fx.Name == "split" ||
                          Fx.Name == "wave" || Fx.Name == "mend";
        if (Link || Fx.Name == "shot" || Fx.Name == "beam")
        {
            const auto* Source = Actor(V, Fx.Source);
            const auto* Target = Actor(V, Fx.Target);
            if (Source && !V.Visible(Data, *Source)) continue;
            if (Target && !V.Visible(Data, *Target)) continue;
            const auto* From = Source ? &Data.Rules[Source->Type] : nullptr;
            const bool Small = From && From->Foot;
            const bool Air = Target && Data.Rules[Target->Type].Air;
            // A link copies its endpoints when fired. Keep moving actors from
            // dragging an old support beam along with the next order.
            const bool Follow = Target && Fx.Name == "shot";
            auto End = Project(Data, S, Follow ? Target->X : Fx.EndX, Follow ? Target->Y : Fx.EndY);
            if (End.X == -10000) continue;
            if (Fx.Name != "shot")
            {
                FPoint Start{X, Y - (From && From->Building ? 56 : 14)};
                int Height = Air ? 55 : 10;
                std::string_view Color = "link.beam";
                if (Fx.Name == "wave")
                {
                    Start.Y = Y - 7;
                    Height = 7;
                    Color = "link.wave";
                }
                else if (Fx.Name == "mend")
                {
                    Start.Y = Y - 12;
                    Height = 10;
                    Color = "link.mend";
                }
                else if (Fx.Name == "charge")
                {
                    Start.Y = Y - 12;
                    Height = 55;
                    Color = "link.charge";
                }
                else if (Fx.Name == "support")
                {
                    Start.Y = Y - 56;
                    Height = 56;
                    Color = "link.support";
                }
                else if (Fx.Name == "split")
                {
                    Start.Y = Y - 10;
                    Height = 10;
                    Color = "link.split";
                }
                else if (From && (From->Primary == "ElectricBolt" || From->Primary == "CoilBolt"))
                    Color = "link.electric";
                else if (From && From->Id == "DESO")
                    Color = "link.radiation";
                End.Y -= Height;
                const double Remaining = double(Duration - Fx.Age) / Duration;
                const int Glow = int(std::round(255 * .25 * Remaining));
                const int Core = int(std::round(255 * (.88 * Remaining + .12)));
                Stroke(Start, End, Color, 9, Glow);
                Stroke(Start, End, Color, 3, Core);
                Stroke(Start, End, "link.white", 1, Core);
            }
            else
            {
                const FPoint Start{X, Y - (From && From->Air ? 60 : From && From->Building ? 54 : 14)};
                End.Y -= Air ? 55 : 9;
                const auto At = [&](double T)
                {
                    return FPoint{Start.X + int(std::round((End.X - Start.X) * T)),
                                  Start.Y + int(std::round((End.Y - Start.Y) * T))};
                };
                Stroke(At(Progress), At(std::min(1.0, Progress + .14)), Small ? "tracer" : "shell", Small ? 1 : 2);
            }
            continue;
        }
        if (Fx.Name == "nukefall")
        {
            const double Left = 1.0 - Progress;
            const int Height = int(std::round(760.0 * (1.36 * Left - .36 * Left * Left)));
            Image(Fx.Source == 1 ? "missile.fall.red" : "missile.fall", X, Y - Height);
            continue;
        }
        if (Fx.Name.starts_with("death."))
        {
            const auto Key = Fx.Name.substr(6) + ".Die1";
            const auto Clip = Atlas.find("clip." + Key);
            if (Clip != Atlas.end())
            {
                const int Count = Clip->second.Ax;
                const int Index = std::min(Count - 1, int(Progress * Count * 1.25));
                DrawFrame(Atlas.find((Fx.Source == 1 ? "enemy." : "unit.") + Key + "." + to_string(Index)), X, Y);
            }
            else Image("fx.hit." + to_string(int(Progress * 12)), X, Y);
            continue;
        }
        const auto Clip = Atlas.find("clip.fx." + Fx.Name);
        if (Clip == Atlas.end()) continue;
        const int Offset = Fx.Name.starts_with("wccloud") ? 190 : Fx.Name.starts_with("wclbolt") ? 105
                           : Fx.Name == "nukeanim" ? 60 : Fx.Name == "nuketo" ? 42 : Fx.Name == "muzzle" ? 14 : 0;
        Image("fx." + Fx.Name + "." + to_string(int(Progress * Clip->second.Ax)), X, Y - Offset);
        if (Fx.Name == "nukeanim" && Fx.Age < 59) Image("fx.nukepuff." + to_string(Fx.Age * 20 / 59), X, Y);
    }
    if (!V.Revealed) DrawFog(0, 0, FieldWidth, FieldHeight, S.CameraX, S.CameraY, FieldWidth, FieldHeight);
    Guides(Data, V, S);
    if (S.Placing < 0 || S.Page != EPage::Battle || V.Winner >= 0) Guide.Type = -1;
    if (S.Placing >= 0 && S.Page == EPage::Battle && V.Winner < 0)
        Placement(Data, V, S);
    else if (!S.Targeting.empty())
    {
        if (const auto* C = Data.Cell(S.CellX, S.CellY)) Image("tile.red", C->Px - S.CameraX, C->Py - S.CameraY);
    }
    else if (S.Drag && !S.Route.Active() && S.DownX < FieldWidth && S.DownY < FieldHeight)
    {
        Border("white", std::min(S.MouseX, S.DownX), std::min(S.MouseY, S.DownY), std::abs(S.MouseX - S.DownX),
               std::abs(S.MouseY - S.DownY));
    }
    if (V.MessageUntil > V.Frame && !V.Message.empty())
    {
        const auto Message = V.Message == "選取基地車，按 D 展開" ?
                                 std::string("選取基地車，按 ") + S.Keys.Key(0) + " 展開" : V.Message;
        Fill("shade", 0, 0, Width(Message) + 14, 24);
        Text(Message, 7, 12, false, true);
    }
    if (!V.Houses[0].Powered())
    {
        const int Y = S.Placing >= 0 ? 519 : 548;
        Fill("panel", 7, Y - 13, 80, 26);
        Text(V.Houses[0].OutageUntil ? "電力中斷" : "電力不足", 15, Y);
    }
    if (S.Hints && S.Page == EPage::Battle && V.Winner < 0 && S.Placing < 0 && S.Tab >= 0 && S.Tab < 2 &&
        !S.Route.Active() && !S.Selling && !S.Repairing && !S.Marking && !S.Assault && S.Targeting.empty())
    {
        const auto& Queue = V.Houses[0].Queues[S.Tab];
        if (!Queue.empty() && Queue.front().Step == 54)
        {
            const auto& R = Data.Rules[Queue.front().Type];
            const auto Tip = R.Name + "就緒　點圖示或按 " + S.Keys.Key(S.Tab ? 10 : 9) + " 放置";
            const int Y = V.Houses[0].Powered() ? 547 : 515;
            Fill("plotTip", 7, Y - 12, Width(Tip) + 16, 24);
            Text(Tip, 15, Y);
        }
    }
    ClipWidth = 800;
    ClipHeight = 600;
}

void FPainter::Placement(const FCatalog& Data, const FView& V, const FScreen& S)
{
    const auto Tiles = InspectPlot(Data, V, 0, S.Placing, S.CellX, S.CellY);
    std::string_view Reason;
    for (const auto& T : Tiles)
    {
        if (Reason.empty()) Reason = T.Reason;
        if (T.Cell)
            Image(T.Reason.empty() ? "tile.green" : "tile.red", T.Cell->Px - S.CameraX, T.Cell->Py - S.CameraY);
    }
    if (!S.Hints) return;
    const bool Valid = !Tiles.empty() && Reason.empty();
    if (!Valid)
    {
        if (Guide.Type != S.Placing || Guide.Map != Data.LoadedMapIndex || Guide.Seed != S.Options.Seed ||
            Guide.CameraX != S.CameraX || Guide.CameraY != S.CameraY ||
            Guide.Frame > V.Frame || V.Frame - Guide.Frame >= 5)
        {
            Guide = {S.Placing, Data.LoadedMapIndex, V.Frame, S.CameraX, S.CameraY, S.Options.Seed, {}};
            for (const auto& C : Data.Cells)
            {
                const int X = C.Px - S.CameraX, Y = C.Py - S.CameraY;
                if (X < 8 || X >= FieldWidth - 8 || Y < 12 || Y > FieldHeight - 12 || !C.Inside ||
                    !V.Known(Data, C) || !CanPlace(Data, V, 0, S.Placing, C.X, C.Y) ||
                    Data.Ground(C.Px, C.Py) != &C) continue;
                Guide.Sites.emplace_back(X, Y);
            }
        }
        for (auto [X, Y] : Guide.Sites)
        {
            Fill("guideOutline", X - 3, Y - 3, 7, 7);
            Fill("guideGreen", X - 2, Y - 2, 5, 5);
            Fill("guideCore", X - 1, Y - 1, 3, 3);
        }
    }
    std::string Tip = Data.Rules[S.Placing].Name + "　";
    if (!Reason.empty()) Tip.append(Reason).append("　");
    Tip += Valid ? "左鍵建造" : Guide.Sites.empty() ? "請移至基地旁的空地" : "點綠點放置";
    Fill("plotTip", 7, 535, Width(Tip) + 16, 24);
    Text(Tip, 15, 547);
}

void FPainter::Guides(const FCatalog& Data, const FView& V, const FScreen& S)
{
    for (int Id : S.Selected)
    {
        const auto Order = V.PlayerOrders.find(Id);
        const auto* A = Actor(V, Id);
        if (!A || !V.Visible(Data, *A)) continue;
        const auto Segment = [&](FPoint Start, FPoint End) {
            const auto [X,Y] = Start;
            const auto [U,W] = End;
            const int Span = std::max(std::abs(U-X), std::abs(W-Y));
            if (X == -10000 || U == -10000) return;
            for (int I = 0; I < Span; ++I)
                if (I % 9 < 5) Fill("waypointLine", X + (U-X)*I/Span, Y + (W-Y)*I/Span, 1, 1);
            Fill("waypointDot", U-2, W-2, 5, 5);
        };
        if (A->Rally >= 0)
        {
            const auto Rally = Project(Data, S, float(A->Rally % 512), float(A->Rally / 512));
            const auto [X,Y] = Rally;
            const auto [U,W] = Project(Data, S, A->X, A->Y);
            if (X == -10000 || U == -10000) continue;
            const int Span = std::max(std::abs(U-X), std::abs(W-Y));
            for (int I = 0; I < Span; ++I)
                Fill("rallyLine", X + (U-X)*I/Span, Y + (W-Y)*I/Span, 1, 1);
            Fill("yellow", X - 4, Y - 10, 2, 20);
            Fill("yellow", X - 2, Y - 10, 11, 8);
        }
        if (Order == V.PlayerOrders.end()) continue;
        const auto& O = Order->second;
        if (!O.Moving && !O.Target && !O.Force && !O.Guard) continue;
        const auto* Target = O.Target ? Actor(V, O.Target) : nullptr;
        if (Target && !V.Visible(Data, *Target)) continue;
        const auto [X, Y] = Project(Data, S, A->X, A->Y);
        const auto [U, W] = Project(Data, S, Target ? Target->X : float(O.X), Target ? Target->Y : float(O.Y));
        if (U == -10000 || X == -10000) continue;
        const auto It = V.Waypoints.find(Id);
        if (It != V.Waypoints.end() || (S.RouteHeld && O.Moving))
        {
            FPoint Last{U,W};
            Segment({X, Y}, Last);
            if (It != V.Waypoints.end()) for (int Dest : It->second)
            {
                const auto End = Project(Data, S, float(Dest % 512), float(Dest / 512));
                Segment(Last, End);
                Last = End;
            }
        }
        if (!S.Lines) continue;
        // Patrol and assault have different fixed mid-route images in pointer.js.
        if (O.Guard || O.Assault)
        {
            const auto Dest = Project(Data, S, float(O.X), float(O.Y));
            const int DX = Dest.X - X, DY = Dest.Y - Y;
            if (Dest.X != -10000 && std::hypot(DX, DY) >= 37)
            {
                const int Span = std::max(std::abs(DX), std::abs(DY));
                for (int I = 0; I < Span; ++I)
                    Fill(O.Guard ? "patrolLine" : "assaultLine", X + DX*I/Span, Y + DY*I/Span, 1, 1);
                Image("cursor." + to_string(Data.Pointers.at(O.Guard ? 76 : 77).Frame),
                      int(std::floor((X + Dest.X) * .5)) - 28, int(std::floor((Y + Dest.Y) * .5)) - 21);
            }
            if (!Target) continue;
        }
        const int FromY = Y - (Data.Rules[A->Type].Air ? 54 : 10);
        const int EndY = W - (Target || O.Force ? 10 : 0);
        const int Steps = std::max(std::abs(U - X), std::abs(EndY - FromY));
        if (!Steps) continue;
        const auto Color = Target && Target->Team == A->Team ? "lime" :
                           Target || O.Assault || O.Force ? "brightred" : "yellow";
        for (int I = 0; I <= Steps; I += 2)
        {
            if (!Target && !O.Force && (I / 5) % 2) continue;
            const int PX = X + (U - X) * I / Steps, PY = FromY + (EndY - FromY) * I / Steps;
            if (PX >= 0 && PX < FieldWidth && PY >= 0 && PY < FieldHeight) Fill(Color, PX, PY, 2, 2);
        }
        Fill(Color, U - 2, EndY - 2, 5, 5);
    }
    if (S.Marking) Text("配置心靈信標", 12, 545);
    if (S.UISeconds < S.HintUntil) Text(S.NavigationHint, 12, 42);
    for (int Key : S.Markers)
    {
        const auto [X,Y] = Project(Data, S, float(Key % 512), float(Key / 512));
        Fill("white", X, Y-24, 2, 24);
        for (int I=0; I<12; ++I) Fill("lime", X+2+I, Y-24+I/3, 1, 10-I/2);
    }
    if (S.ChronoSource >= 0)
    {
        const auto [X,Y] = Project(Data, S, float(S.ChronoSource % 512), float(S.ChronoSource / 512));
        Border("lime", X - 19, Y - 10, 38, 20);
        Text("選擇目的地", 12, 545);
    }
    if (S.Route.Active() && S.Page == EPage::Battle && V.Winner < 0)
    {
        // Draft points stay visible even when the player hides normal order lines.
        const auto& Draft = S.Route;
        const int Count = int(Draft.Points.size());
        const auto Node = [&](int Index) {
            const auto& P = Draft.Points[Index];
            return Project(Data, S, float(P.X), float(P.Y));
        };
        const auto Dashed = [&](FPoint From, FPoint To, std::string_view Color, int Thickness) {
            const int DX = To.X - From.X, DY = To.Y - From.Y;
            const int Steps = std::max(std::abs(DX), std::abs(DY));
            for (int N = 0; N < Steps; N += Thickness)
            {
                if (N % 10 >= 6) continue;
                Fill(Color, From.X + DX * N / Steps, From.Y + DY * N / Steps, Thickness, Thickness);
            }
        };
        if (Count)
            for (int Id : Draft.Members)
                if (const auto* Unit = Actor(V, Id); Unit && V.Visible(Data, *Unit))
                    Dashed(Project(Data, S, Unit->X, Unit->Y), Node(0), "routeLead", 1);
        for (int I = 1; I < Count; ++I) Dashed(Node(I - 1), Node(I), "routeLine", 2);
        if (Draft.Loop >= 0) Dashed(Node(Count - 1), Node(Draft.Loop), "routeLoop", 2);
        for (int I = 0; I < Count; ++I)
        {
            const auto [X, Y] = Node(I);
            Image(std::string(I == Draft.Loop ? "route.loop." : "route.node.") + to_string(I+1), X, Y);
        }
        const std::string Status = Draft.Loop >= 0 ? "循環至第 " + to_string(Draft.Loop + 1) + " 點  " :
                                   Count && Draft.Points.back().Terminal ? "已設終點  " : "";
        const auto Message = "路徑 " + to_string(Count) + "/16  " + Status +
                             (S.ButtonDraft ? "再按路徑鈕執行" : "鬆開按鍵執行") + "  右鍵撤回  Esc 取消";
        const int W = std::max(390, Width(Message) + 18);
        Fill("routePanel", 315 - W / 2, 533, W, 25);
        Text(Message, 315, 545, true);
    }
    if (S.PingUntil <= V.Frame) return;
    const auto [U, W] = Project(Data, S, float(S.PingX), float(S.PingY));
    const double Radius = 8. + 15. * (S.PingUntil - V.Frame) / 22.;
    for (int I = 0; I < 120; ++I)
    {
        const double Angle = I * 6.283185307179586 / 120;
        Fill(S.HostilePing ? "brightred" : "lime", U + int(1.5 * Radius * std::cos(Angle)),
             W + int(Radius * std::sin(Angle)), 2, 2);
    }
}

void FPainter::Sidebar(const FCatalog& Data, const FView& V, const FScreen& S)
{
    const auto& Player = V.Houses[0];
    const std::string Side = FactionIndex(Player.Country) == 1 ? "hud.1." : "hud.0.";
    const auto Hud = [&](const std::string& Key, int X, int Y) { Image(Side + Key, X, Y); };
    const auto* Hot = S.Hit(S.MouseX, S.MouseY);
    Fill("black", 632, 0, 168, 600);
    Hud("top", 632, 0);
    Hud("credits", 632, 0);
    Hud("optbtn.0", 716, 20);
    Hud("diplobtn.0", 644, 20);
    Hud("radar.0", 632, 48);
    Hud("side1", 632, 158);
    Text(to_string(Player.Cash), 716, 9, true);
    if (Player.Powered() && Player.Tech.contains("RADAR"))
    {
        const auto& Map = Data.Bounds;
        if (Data.LoadedMapIndex)
            Quad(645, 49, 142, 109, 0, 0, Map.Width, Map.Height, true);
        else
        {
            const auto& Land = Atlas.at("terrain");
            Quad(645, 49, 142, 109, Land.X + Map.X, Land.Y + Map.Y, Map.Width, Map.Height);
        }
        if (!V.Revealed) DrawFog(645, 49, 142, 109, Map.X, Map.Y, Map.Width, Map.Height);
        auto MapX = [&](int X) { return 645 + ((X - Map.X) * 142 + Map.Width / 2) / Map.Width; };
        auto MapY = [&](int Y) { return 49 + ((Y - Map.Y) * 109 + Map.Height / 2) / Map.Height; };
        for (const auto& A : V.Actors)
        {
            const int Team = V.RadarTeam(Data, A);
            if (Team == -2) continue;
            const FCell* C = Data.Cell(int(std::round(A.X)), int(std::round(A.Y)));
            if (!C || !C->Inside) continue;
            const bool Building = Data.Rules[A.Type].Building;
            Fill(Team == 0 ? "green" : Team == 1 ? "red" : "white",
                 MapX(C->Px), MapY(C->Py), Building ? 4 : 2, Building ? 3 : 2);
        }
        for (int Key : S.Markers)
            if (auto* C = Data.Cell(Key % 512, Key / 512))
                Fill("lime", MapX(C->Px)-1, MapY(C->Py)-1, 4, 4);
        for (const auto& Alarm : S.Reports)
            if (auto* C = Data.Cell(Alarm.X, Alarm.Y); C && V.Frame - Alarm.Frame < 400)
            {
                const int R = 2 + (V.Frame - Alarm.Frame) % 54 / 6;
                Border("brightred", MapX(C->Px) - R, MapY(C->Py) - R, 2*R, 2*R);
            }
        Border("white", MapX(S.CameraX), MapY(S.CameraY), FieldWidth * 142 / Map.Width,
               FieldHeight * 109 / Map.Height);
    }
    Hud(S.Repairing ? "repair.1" : "repair.0", 664, 164);
    Hud(S.Selling ? "sell.1" : "sell.0", 717, 164);
    // Both skins' side2b has an opaque black interior. Use the complete pair of sockets on every row.
    for (int I = 0; I < 6; ++I)
        Hud("side2", FieldWidth, 226 + I * 50);
    Hud("side3", 632, 526);
    Hud("addon", 632, 552);
    const int Energy = std::max({1, Player.Capacity, Player.Drain});
    const int Limit = Energy > 500 ? 88 : (19 * Energy + 99) / 100;
    for (int I = 0; I < Limit; ++I)
        Hud(I * Energy < Limit * Player.Drain ? "powerp.2"
            : Player.Powered()                ? "powerp.0"
                                              : "powerp.1",
            632, 524 - I * 3);

    Hud("bar", 0, FieldHeight);
    Hud("rendcap", 604, FieldHeight);
    const auto Pressed = [&](int X, int W) {
        return S.Pressed && !S.Drag && S.DownX >= X && S.DownX < X + W && S.DownY >= FieldHeight &&
               S.MouseX >= X && S.MouseX < X + W && S.MouseY >= FieldHeight && S.MouseY < 600;
    };
    const int FoldX = S.BarFolded ? 576 : 4;
    Hud(Pressed(FoldX, 28) ? "lendcap.1" : "lendcap.0", FoldX, FieldHeight);
    if (!S.BarFolded)
    {
        for (int Slot = 0; Slot < 11; ++Slot) Hud("bttnbkgd", 32 + Slot * 52, FieldHeight);
        // Keep the battle HUD visible behind modal menus, without input targets.
        for (int Slot = 0; Slot < int(FooterIcons.size()); ++Slot)
        {
            const int X = 32 + Slot * 52;
            const bool Down = Pressed(X, 52) || (FooterIcons[Slot] == 9 && S.Route.Active());
            Hud("button0" + to_string(FooterIcons[Slot]) + (Down ? ".1" : ".0"), X, FieldHeight);
        }
    }
    if (S.Hints && V.Winner < 0 && !S.HasProduction[S.Tab] && (S.Tab == 2 || S.Tab == 3))
    {
        const auto& Faction = Data.Factions[FactionIndex(Player.Country)];
        const auto& Required = S.Tab == 2 ? Faction.Barr : Faction.Factory;
        const auto& Queue = Player.Queues[0];
        const auto& R = Data.Rule(Required);
        const auto Sites = std::find_if(V.Actors.begin(), V.Actors.end(), [&](const FActor& A) {
            return !A.Team && A.Build > 0 && Data.Rules[A.Type].Id == Required;
        });
        int Progress = -1;
        std::string Status = S.Tab == 2 ? "需要兵營" : "需要戰車工廠";
        if (Sites != V.Actors.end())
        {
            Status = "建造中";
            Progress = 100 - Sites->Build * 100 / std::max(1, R.BuildUp);
        }
        else if (!Queue.empty() && Data.Rules[Queue.front().Type].Id == Required)
        {
            const auto& Job = Queue.front();
            Status = Job.Step >= 54 ? "就緒 (Q)" : Job.Paused ? "已暫停" : Job.Short ? "缺資金" : "建造中 (Q)";
            Progress = Job.Step * 100 / 54;
        }
        Fill("shade", 655, 239, 122, Progress < 0 ? 24 : 35);
        Text(S.Keys.Hint(Status), 716, 251, true, true);
        if (Progress >= 0)
        {
            Fill("dark", 664, 263, 104, 4);
            Fill("yellow", 664, 263, std::clamp(Progress, 0, 100) * 104 / 100, 4);
        }
    }
    std::string Tip;
    std::string Detail, Power;
    for (const auto& B : S.Buttons)
    {
        const bool Over = Hot == &B;
        const int X = B.X, Y = B.Y;
        switch (B.Action)
        {
        case EButton::FoldBar:
            if (Over) Tip = B.Label;
            break;
        case EButton::Command:
            if (Over)
            {
                Tip = B.Label;
                if (B.Value < 2)
                    Detail = S.TeamAvailable[B.Value] ? "左鍵選取，再按居中，右鍵解散" : "左鍵將選取單位編入此隊";
                if (B.Value == 9)
                    Detail = S.Route.Active() ? "再按執行，右鍵撤回，Esc 取消" : "按一下開始，再按執行";
            }
            break;
        case EButton::Tab: {
            static constexpr std::array Labels{"建築 (Q)", "防禦及特殊武器 (W)", "步兵 (E)", "戰車和飛機 (R)"};
            Hud("tab0" + to_string(B.Value) + (B.Value == S.Tab ? ".1" : ".0"), X, Y + 1);
            if (Over) Tip = S.Keys.Hint(Labels.at(B.Value));
            break;
        }
        case EButton::Scroll:
            Hud(std::string(B.Value < 0 ? "r-up." : "r-dn.") + (Over ? "1" : "0"), X, Y + 4);
            if (Over) Tip = B.Value < 0 ? "向上捲動" : "向下捲動";
            break;
        case EButton::Pause:
        case EButton::Repair:
        case EButton::Sell:
            if (Over) Tip = B.Label;
            break;
        case EButton::Produce:
        case EButton::Special: {
            const bool Special = B.Action == EButton::Special;
            const auto* Rule = Special ? nullptr : &Data.Rules[B.Value];
            const auto& Id = Rule ? Rule->Id : B.Label;
            Image("icon." + Id, X, Y);
            int Step = -1, Queued = 0;
            std::string Badge;
            if (Rule)
            {
                const auto& Queue = Player.Queues.at(Rule->Lane);
                if (Over)
                {
                    Tip = Rule->Name;
                    if (Rule->Building && !Queue.empty() && Queue.front().Type == B.Value &&
                        Queue.front().Step == 54)
                        Detail = "點選或拖至基地旁放置";
                    else if (Rule->Cost > 0)
                        Detail = "$ " + to_string(Rule->Cost);
                    if (Rule->Power) Power = "電力 " + to_string(Rule->Power);
                }
                if (!Queue.empty())
                {
                    const auto& Job = Queue.front();
                    if (Job.Type == B.Value)
                    {
                        Step = Job.Step;
                        Badge = Step >= 54 ? "就緒" : Job.Paused ? "等待" : Job.Short ? "缺資金" : "";
                    }
                    else if (Rule->Building)
                        Fill("shade", X, Y, 60, 48);
                    if (!Rule->Building)
                    {
                        const auto Count = std::count_if(Queue.begin(), Queue.end(),
                                                         [&](const FJob& J) { return J.Type == B.Value; });
                        Queued = int(Count);
                    }
                }
            }
            else if (const auto* Info = Data.Special(Id))
            {
                if (Over) Tip = Info->Name;
                const auto Charge = Player.Charge.find(Id);
                const int Done = Charge == Player.Charge.end() ? 0 : Charge->second;
                Step = Done * 54 / std::max(1, Info->Recharge);
                const int Time = std::max(0, Info->Recharge - Done) / 15;
                Badge = Player.Suspended.contains(Id) || (Info->Powered && !Player.Powered()) ? "停電"
                        : Step >= 54                       ? "就緒"
                                     : to_string(Time / 60) + (Time % 60 < 10 ? ":0" : ":") + to_string(Time % 60);
            }
            if (Step >= 0 && Step < 54)
            {
                Hud("clock." + to_string(Step), X, Y);
                Fill("yellow", X, Y + 46, Step * 60 / 54, 2);
            }
            if (Queued > 0) Text(to_string(Queued), X + 4, Y + 10, false, true);
            if (!Badge.empty())
            {
                Fill("shade", X + 7, Y + 1, 46, 18);
                Text(Badge, X + 30, Y + 10, true);
            }
            if (Over || Step >= 0 || S.Targeting == Id) Border("yellow", X, Y, 60, 48);
            break;
        }
        default:
            break;
        }
    }

    if (S.Page != EPage::Battle || V.Winner >= 0) return;
    if (!S.ShowTooltip()) return;
    if (S.MouseX >= 633 && S.MouseX < 651 && S.MouseY >= 225 && S.MouseY < 528)
        Tip = "電力 " + to_string(Player.Drain) + "/" + to_string(Player.Capacity);
    if (Tip.empty() && S.MouseX < FieldWidth && S.MouseY < FieldHeight)
        if (const auto* A = Actor(V, PickPixel(V, S)); A && V.Visible(Data, *A))
            Tip = Data.Rules[A->Type].Name;
    if (!Tip.empty())
    {
        const int W = std::max({Width(Tip), Width(Detail), Width(Power)}) + 14;
        const int H = 24 + 18 * (int(!Detail.empty()) + int(!Power.empty()));
        const int X = std::max(2, std::min(798 - W, S.MouseX + 13)), Y = std::min(597 - H, S.MouseY + 18);
        Fill("hoverTip", X, Y, W, H);
        Border("hoverBorder", X, Y, W, H);
        Text(Tip, X + 6, Y + 12);
        if (!Detail.empty()) Text(Detail, X + 6, Y + 30);
        if (!Power.empty()) Text(Power, X + 6, Y + H - 12);
    }
}

void FPainter::Modal(const FView& V, const FScreen& S)
{
    if (V.Winner >= 0)
    {
        // panel.js modal() leaves the battlefield visible beneath the outcome.
        Image(V.Winner == 0 ? "victory" : "loss", 98, 228);
        Image("score.prompt", 316, 367);
        return;
    }
    if (S.Page != EPage::Pause) return;
    Fill("shade", 0, 0, 800, 600);
    if (S.EditingKeys)
    {
        Fill("dark", 86, 54, 628, 482);
        Border("steel", 86, 54, 628, 482);
        Border("black", 88, 56, 624, 478);
        Text("自訂鍵盤功能鍵", 400, 80, true);
        for (const auto& B : S.Buttons)
        {
            if (B.Action != EButton::KeySlot)
            {
                MenuKey(B, S);
                continue;
            }
            const bool Selected = S.KeyIndex == B.Value;
            Fill(Selected ? "steel" : "panel", B.X, B.Y, B.W, B.H);
            if (Hover(B, S) || Selected) Border("yellow", B.X, B.Y, B.W, B.H);
            Text(B.Label, B.X + 10, B.Y + 13, false, Selected);
            Text(std::string(1, S.Keys.Key(B.Value)), B.X + B.W - 22, B.Y + 13, true, true);
        }
        const auto Id = S.KeyIndex;
        const auto Active = std::string(S.Keys.Label(Id, S.Classic));
        const auto Pending = S.PendingKey ? "輸入新鍵  " + std::string(1, S.PendingKey) : "按下 A 至 Z";
        Text(Active + "    目前快捷鍵  " + S.Keys.Key(Id) + "    " + Pending, 400, 433, true);
        const int Other = S.Keys.Find(S.PendingKey);
        if (Other >= 0 && Other != Id)
            Text("與「" + std::string(S.Keys.Label(Other, S.Classic)) + "」交換按鍵", 400, 455, true, true);
        return;
    }
    const int X = S.Adjusting || S.ConfirmSurrender ? 228 : 288;
    const int Top = S.ConfirmSurrender ? 180 : S.Adjusting ? 88 : 117;
    Fill("dark", X, Top, 800 - X * 2, 600 - Top * 2);
    Border("steel", X, Top, 800 - X * 2, 600 - Top * 2);
    Border("black", X + 2, Top + 2, 796 - X * 2, 596 - Top * 2);
    if (S.ConfirmSurrender)
        Text("確定要投降並結束這場戰鬥嗎？", 400, 218, true);
    else
        Text(S.Adjusting ? "控制" : "遊戲暫停", 400, Top + 27, true);
    for (const auto& B : S.Buttons)
    {
        if (B.Action != EButton::Setting)
        {
            MenuKey(B, S);
            continue;
        }
        const int Values[] = {S.CameraSpeed, S.EffectsVolume, S.SpeechVolume, S.Lines, S.AlwaysBars,
                              S.Hints, S.Classic, S.Speed};
        const auto N = Values[B.Value];
        const int Y = B.Y + 16;
        Text(B.Label, B.X + 4, Y, false, Hover(B,S));
        if (B.Value >= 3 && B.Value <= 6)
            Image(N ? "menu.check" : "menu.uncheck", B.X + 114, Y - 10);
        else
        {
            const int FillWidth = B.Value == 0 ? (N-1)*126/5 : B.Value == 7 ? N*126/6 : N*126/10;
            Fill("panel", B.X+114, Y-4, 126, 8);
            Fill("red", B.X+114, Y-4, FillWidth, 8);
            Image("menu.grip", B.X+108+FillWidth, Y-11);
            Text(to_string(N), B.X+266, Y, true, true);
        }
    }
}

void FPainter::Results(const FView& V, const FScreen& S)
{
    Image(FactionIndex(V.Houses[0].Country) == 1 ? "menu.scorea" : "menu.scores", 0, 0);
    Image("menu.rack", 632, 0);
    Image("menu.bar", 0, 568);
    Image("menu.meter", 671, 48);
    Text("遭遇戰積分", 715, 17, true);

    // client.js score(): 442px border-box, 6px padding, 112/78/80/80/80 columns.
    // Accumulate half-pixels so odd-sized SimSun digits still align at the right edge.
    const auto Cell = [&](const std::string& Style, int Size, std::string_view Label, int X, int Y,
                          bool Right = false) {
        int X2 = X * 2 - (Right ? HalfEms(Label) * Size : 0);
        const auto Prefix = "score." + Style + ".";
        while (!Label.empty())
        {
            const auto Code = NextGlyph(Label);
            if (Code != 32) Image(Prefix + to_string(Code), (X2 + 1) / 2, Y);
            X2 += Code < 128 ? Size : Size * 2;
        }
    };
    Fill("scorePanel", 95, 114, 442, 148);
    Cell("title", 15, V.Winner == 0 ? "勝利" : "遊戲結束", 101, 135);
    Cell("title", 15, "時間 " + MatchDuration(V.Frame), 531, 135, true);
    Cell("header", 16, "玩家", 101, 170);
    Cell("header", 16, "摧毀數", 291, 170, true);
    Cell("header", 16, "損失數", 371, 170, true);
    Cell("header", 16, "建造數", 451, 170, true);
    Cell("header", 16, "分數", 531, 170, true);
    int Y = 207;
    for (const int I : ScoreOrder(V))
    {
        const auto& H = V.Houses[I];
        const auto Style = to_string(H.Color);
        Cell(Style, 13, I == 0 ? PlayerName : "電腦 1", 101, Y);
        Cell(Style, 13, to_string(H.Kills), 291, Y, true);
        Cell(Style, 13, to_string(H.Losses), 371, Y, true);
        Cell(Style, 13, to_string(H.Constructed), 451, Y, true);
        Cell(Style, 13, to_string(H.Score), 531, Y, true);
        Y += 33;
    }
    for (const auto& B : S.Buttons)
        MenuKey(B, S);
    if (S.Hit(S.MouseX, S.MouseY)) Text("返回遭遇戰。", 10, 584);
}

const std::vector<FQuad>& FPainter::Paint(const FCatalog& Data, const FView& View, const FScreen& S)
{
    Batch.clear();
    Parts.clear();
    HitFrame = View.Frame;
    HitSeed = S.Options.Seed;
    HitMap = Data.LoadedMapIndex;
    if (S.Page == EPage::Loading)
    {
        FogMap = nullptr;
        Image("briefing." + std::to_string(S.Options.Country), 0, 0);
        Text(Countries[S.Options.Country], 718, 555, true);
        Text("載入中 ...", 20, 309);
        Border("lime", 21, 329, 86, 11);
        Fill("lime", 23, 331, int(82 * std::clamp(S.LoadTime / BriefingSeconds, 0., 1.)), 7);
        Text(PlayerName, 164, 336);
        return Batch;
    }
    if (S.Page == EPage::Battle || S.Page == EPage::Pause)
    {
        UpdateFog(Data, View);
        World(Data, View, S);
        Sidebar(Data, View, S);
        Modal(View, S);
        if (S.CursorIcon >= 0 && S.Page == EPage::Battle && View.Winner < 0 && S.CursorFocused && S.MouseInside)
            Image("cursor." + std::to_string(S.CursorIcon), S.MouseX - S.CursorHotX, S.MouseY - S.CursorHotY);
    }
    else
    {
        FogMap = nullptr;
        if (S.Page == EPage::Results)
            Results(View, S);
        else
            Menu(Data, S);
    }
    return Batch;
}
} // namespace Maho::Skirmish
