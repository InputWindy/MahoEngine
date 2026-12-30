#include "UI/Controller.h"
#include <algorithm>
#include <cmath>
#include <fstream>

namespace Maho::Skirmish
{
namespace
{
bool OnRadar(const FView& V, const FScreen& S)
{
    return S.MouseX >= 645 && S.MouseX < 787 && S.MouseY >= 49 && S.MouseY < 158 &&
           V.Houses[0].Powered() && V.Houses[0].Tech.contains("RADAR");
}

int DragCursor(const FCatalog& Data, const FScreen& S)
{
    const auto& B = Data.Bounds;
    const int Mask = int(S.CameraY <= B.Y) | (S.CameraX + FieldWidth >= B.X + B.Width ? 2 : 0) |
                     (S.CameraY + FieldHeight >= B.Y + B.Height ? 4 : 0) | (S.CameraX <= B.X ? 8 : 0);
    static constexpr int Ids[] = {61, 62, 64, 63, 66, 61, 65, 61, 68, 69, 61, 61, 67, 61, 61, 61};
    return Ids[Mask];
}

const FCell* Anchor(const FCatalog& Data, const FActor& A)
{
    return Data.Cell(int(std::round(A.X)), int(std::round(A.Y)));
}

bool BuildingAt(const FCatalog& Data, const FView& V, const FCell& C, bool WallsOnly = false)
{
    for (const auto& A : V.Actors)
    {
        const auto& R = Data.Rules[A.Type];
        if (!R.Building || (WallsOnly && !R.Wall) || A.HP <= 0 || A.Riding) continue;
        const int X = C.X - int(std::round(A.X)) + (R.Width - 1) / 2;
        const int Y = C.Y - int(std::round(A.Y)) + (R.Height - 1) / 2;
        if (X >= 0 && Y >= 0 && X < R.Width && Y < R.Height) return true;
    }
    return false;
}

bool Obstructed(const FCatalog& Data, const FView& V, const FActor& A, const FActor& B, const FWeapon& W)
{
    if ((!W.SubjectToWalls && !W.SubjectToCliffs) || Data.Rules[A.Type].Air || Data.Rules[B.Type].Air)
        return false;
    const auto* Start = Anchor(Data, A);
    const auto* End = Anchor(Data, B);
    if (!Start || !End) return false;
    const int Count = std::max(std::abs(End->X - Start->X), std::abs(End->Y - Start->Y));
    if (Count <= 1) return false;
    // combat.js shotObstacle truncates each increment in world coordinates.
    const int X = int(std::round(A.X * 256)), Y = int(std::round(A.Y * 256));
    const int DX = (int(std::round(B.X * 256)) - X) / Count, DY = (int(std::round(B.Y * 256)) - Y) / Count;
    auto* Last = Start;
    for (int I = 1; I < Count; ++I)
    {
        const auto* C = Data.Cell((X + I * DX + 128) / 256, (Y + I * DY + 128) / 256);
        if (!C) continue;
        if (W.SubjectToCliffs && C->H - Last->H >= 4 && C->H > Start->H) return true;
        if (W.SubjectToWalls && Start->H <= End->H && C != End && BuildingAt(Data, V, *C, true)) return true;
        Last = C;
    }
    return false;
}

// Hover has no access to live ECS handles. Choose the weapon from this
// frame's visible actor data, including a garrison's occupying house.
const FWeapon* PointerWeapon(const FCatalog& Data, const FView& V, const FActor& A, const FActor* B,
                             const FCell& Ground)
{
    const auto& R = Data.Rules[A.Type];
    static const FRule Point;
    const auto& T = B ? Data.Rules[B->Type] : Point;
    const int Credit = R.Cost * Data.VeteranRatio;
    const bool Elite = Credit > 0 && A.Experience >= 2 * Credit;
    std::string_view First = Elite && !R.ElitePrimary.empty() ? R.ElitePrimary : R.Primary;
    std::string_view Second = Elite && !R.EliteSecondary.empty() ? R.EliteSecondary : R.Secondary;
    if (R.CanBeOccupied)
    {
        if (A.Passengers.empty() || T.Air) return nullptr;
        return Data.Weapon(A.Team >= 0 && A.Team < int(V.Houses.size()) &&
                                   FactionIndex(V.Houses[A.Team].Country) != 1 && !R.Secondary.empty()
                               ? R.Secondary
                               : R.Primary);
    }
    if (!R.Weapons.empty())
    {
        First = TurretWeapon(R, A, Elite);
        if (First == "RepairBullet") return nullptr;
        Second = {};
    }
    else if (R.Overpowerable)
    {
        First = A.Overpowered ? R.Secondary : R.Primary;
        Second = {};
    }
    else
    {
        if (T.Underwater && Second == "ASWLauncher") return Data.Weapon(Second);
        if (A.Stance) std::swap(First, Second);
    }
    for (const auto Id : {First, Second})
    {
        if (Id.empty() || Id == "VirtualScanner" || Id == "ASWLauncher" || Id == "PrismSupport" ||
            Id == "AssaultBolt" || Id == "PsiWave" || Id == "RadEruptionWeapon")
            continue;
        const auto* W = Data.Weapon(Id);
        if (!W || (T.Wall && !W->Wall) || (T.Air ? !W->AA : !W->AG) ||
            (B && W->Versus(T.Armor) <= 0) || (!B && (W->Temporal || Id.starts_with("IvanBomber"))))
            continue;
        if (W->MindControl && (!B || T.ImmuneToPsionics || T.Building || T.Air)) continue;
        if (W->Parasite && (!B || T.Building || T.Air || B->Shield > 0 || B->Parasite || !T.Parasiteable ||
                            (Id.starts_with("SquidGrab") && (!T.Boat || T.Organic)) || (Id == "DroneJump" && T.Boat)))
            continue;
        if (Id.starts_with("SubTorpedo") && !T.Boat)
        {
            const auto* C = B ? Anchor(Data, *B) : &Ground;
            if (!C || !C->Water) continue;
        }
        if ((Id == "BadTeeth" || Id == "GoodTeeth") && !T.Foot) continue;
        return W;
    }
    return nullptr;
}

bool DeploymentAllowed(const FCatalog& Data, const FView& V, const FActor& A)
{
    const auto& R = Data.Rules[A.Type];
    if (A.Build || A.Selling || A.Egress.Plant) return false;
    if (R.DeployTank || R.Id.ends_with("MCV"))
    {
        if (R.DeployTank && A.Parasite) return false;
        const auto* To = Data.Find(R.Building ? R.UndeploysInto : R.DeploysInto);
        const auto* C = Anchor(Data, A);
        return To && C && (!To->Building || CanPlace(Data, V, A.Team, int(To - Data.Rules.data()), C->X, C->Y, A.Serial));
    }
    return !R.DeployFire || R.Secondary != "PsiWave" || !A.Cooldown;
}

int SpecialCursor(const FCatalog& Data, const FHouse& House, std::string_view Id)
{
    const auto* Power = Data.Special(Id);
    const auto It = House.Charge.find(Id);
    if (!Power || It == House.Charge.end() || House.Suspended.contains(Id) || It->second < Power->Recharge ||
        (Power->Powered && !House.Powered()))
        return 60;
    if (Id == "MultiSpecial") return 53;
    if (Id == "LightningStormSpecial") return 50;
    if (Id == "IronCurtainSpecial") return 57;
    if (Id == "ChronoSphereSpecial" || Id == "ChronoWarpSpecial") return 58;
    if (Id == "ParaDropSpecial" || Id == "AmericanParaDropSpecial") return 47;
    return 0;
}
} // namespace

int RadarTarget(const FCatalog& Data, const FView& View, const FScreen& S)
{
    const auto& B = Data.Bounds;
    if (!OnRadar(View, S) || B.Width <= 0 || B.Height <= 0) return 0;
    // Back-to-front hit testing must match the blip rectangles painted last.
    for (auto It = View.Actors.rbegin(); It != View.Actors.rend(); ++It)
    {
        const auto* C = Anchor(Data, *It);
        if (!C || !C->Inside || View.RadarTeam(Data, *It) == -2) continue;
        const int DX = S.MouseX - 645 - ((C->Px - B.X) * 142 + B.Width / 2) / B.Width;
        const int DY = S.MouseY - 49 - ((C->Py - B.Y) * 109 + B.Height / 2) / B.Height;
        const bool Large = Data.Rules[It->Type].Building;
        if (DX >= 0 && DY >= 0 && DX < (Large ? 4 : 2) && DY < (Large ? 3 : 2)) return It->Serial;
    }
    return 0;
}

void FController::ReadControls()
{
    if (SaveDirectory().empty()) return;
    std::ifstream In(SaveDirectory().parent_path() / "controls.cfg");
    FControls C;
    if (In >> C.CameraSpeed >> C.EffectsVolume >> C.SpeechVolume >> C.Lines >> C.Hints >> C.AlwaysBars >>
        C.Classic >> C.Muted && C.CameraSpeed >= 1 && C.CameraSpeed <= 6 && C.EffectsVolume >= 0 &&
        C.EffectsVolume <= 10 && C.SpeechVolume >= 0 && C.SpeechVolume <= 10)
    {
        // Older controls.cfg files end after the eight preferences.
        std::string Tag, Saved;
        if (In >> Tag >> Saved && Tag == "keys") C.Keys.Restore(Saved);
        static_cast<FControls&>(S) = C;
    }
}

void FController::WriteControls() const
{
    if (SaveDirectory().empty()) return;
    const auto Folder = SaveDirectory().parent_path();
    std::error_code Error;
    std::filesystem::create_directories(Folder, Error);
    if (Error) return;
    std::ofstream Out(Folder / "controls.cfg");
    Out << S.CameraSpeed << ' ' << S.EffectsVolume << ' ' << S.SpeechVolume << ' ' << S.Lines << ' ' << S.Hints
        << ' ' << S.AlwaysBars << ' ' << S.Classic << ' ' << S.Muted << '\n';
    Out << "keys ";
    for (int I = 0; I < FBindings::Count; ++I) Out << S.Keys.Key(I);
    Out << '\n';
}

void FController::AdvanceUI(double Seconds)
{
    S.UISeconds += std::max(0.0, Seconds);
    if (S.Page == EPage::Loading)
    {
        S.LoadTime += std::max(0.0, Seconds);
        if (S.LoadTime + 1e-8 >= BriefingSeconds)
        {
            S.Page = EPage::Battle;
            S.MouseInside = false;
            S.MouseX = 700;
            S.MouseY = 305;
            Layout();
            UpdatePlot();
        }
    }
    const int Id = PointerIcon();
    if (Id != S.CursorId)
    {
        S.CursorId = Id;
        S.CursorStart = S.UISeconds;
    }
    S.CursorIcon = -1;
    S.CursorHotX = S.CursorHotY = 0;
    if (Id < 0 || Id >= int(Data.Pointers.size())) return;
    const auto& Art = Data.Pointers[Id];
    S.CursorHotX = Art.HotX;
    S.CursorHotY = Art.HotY;
    const int Base = OnRadar(View(), S) && Art.Radar >= 0 ? Art.Radar : Art.Frame;
    const double Elapsed = std::max(0.0, S.UISeconds - S.CursorStart);
    const int Step = Art.Period && Art.Count > 1 ? int((Elapsed * 1000 + 1e-8) / (16 * Art.Period)) % Art.Count : 0;
    S.CursorIcon = Base + Step;
}

void FController::Scatter()
{
    ResetMode();
    for (int Id : S.Selected)
    {
        const auto* A = Actor(View(), Id);
        if (!A) continue;
        const auto& R = Data.Rules[A->Type];
        if (R.Building) continue;
        std::vector<const FCell*> Candidates;
        for (int I = -4; I <= 4; ++I)
            for (int J = -4; J <= 4; ++J)
            {
                if (!(I || J) || I * I + J * J > 16) continue;
                const auto* C = Data.Cell(int(std::round(A->X)) + I, int(std::round(A->Y)) + J);
                if (Traversable(R, C)) Candidates.push_back(C);
            }
        if (Candidates.empty()) continue;
        const auto* Dest = Candidates[(unsigned(Id) * 2654435761u + unsigned(View().Frame)) % Candidates.size()];
        Session->Send({EAction::Move, 0, Id, 0, Dest->X, Dest->Y});
    }
}

bool FController::CanForceAttack(const FRule& R)
{
    return !R.Payload && (!R.Primary.empty() || !R.Weapons.empty()) && R.Primary != "DefuseKit" &&
           R.Primary != "MakeupKit" && R.Primary != "none";
}

void FController::GroupOrder(const FCell& Destination, const FActor* Target, EAction Mode, bool Queue)
{
    using A = EAction;
    for (int Id : S.Selected)
    {
        const auto* Unit = Actor(View(), Id);
        if (!Unit || Unit->Team != 0 || Unit == Target) continue;
        const auto& R = Data.Rules[Unit->Type];
        A Action;
        int Serial = Target ? Target->Serial : 0;
        if (Mode == A::ForceAttack)
        {
            if (!CanForceAttack(R)) continue;
            Action = Queue ? A::QueueForceAttack : A::ForceAttack;
        }
        else if (R.Building)
        {
            // An armed factory can attack an enemy directly. Ground orders set
            // its rally point. Neither action joins a mobile unit's waypoint list.
            if (Target && Target->Team != Unit->Team && R.Range > 0)
                Action = A::Attack;
            else if (!R.Factory.empty() && !R.Id.ends_with("CNST"))
            {
                Action = A::Rally;
                Serial = 0;
            }
            else
                continue;
        }
        else if (Target)
            Action = Queue ? A::QueueAttack : A::Attack;
        else if (Mode == A::AttackMove)
            Action = Queue ? A::QueueAttackMove : A::AttackMove;
        else
            Action = Queue ? A::QueueMove : A::Move;
        Session->Send({Action, 0, Id, 0, Destination.X, Destination.Y, Serial});
    }
    S.PingX = Destination.X;
    S.PingY = Destination.Y;
    S.HostilePing = Mode != A::Move || (Target && Target->Team != 0);
    S.PingUntil = View().Frame + 22;
    Play("ucommand");
    ResetMode();
}

int FController::PointerIcon() const
{
    using K = HAL::EKey;
    using M = HAL::EMouseButton;
    const auto& V = View();
    if (S.Page != EPage::Battle || V.Winner >= 0 || !S.MouseInside || !S.CursorFocused) return -1;
    if (S.Panning || S.Drag)
        return S.Panning && PanButton == M::Right && S.DownX < FieldWidth && S.DownY < FieldHeight
                   ? DragCursor(Data, S)
                   : 0;
    if (!S.Pressed && PanButton == M::Unknown)
        if (const auto Edge = EdgePan(Data, S); Edge.Id) return Edge.Id;
    const bool Mini = OnRadar(V, S);
    if (S.Placing >= 0 || (!Mini && (S.MouseX >= FieldWidth || S.MouseY >= FieldHeight))) return 0;

    const bool Draft = S.Route.Active();
    std::vector<const FActor*> Units;
    for (int Id : Draft ? S.Route.Members : S.Selected)
        if (const auto* A = Actor(V, Id); A && !A->Team && !A->Riding) Units.push_back(A);
    const auto Any = [&](auto Predicate) {
        return std::any_of(Units.begin(), Units.end(), [&](const FActor* A) {
            return Predicate(*A, Data.Rules[A->Type]);
        });
    };
    const auto& Bounds = Data.Bounds;
    const auto* Cell = Mini ? Data.Ground(Bounds.X + (S.MouseX - 645) * Bounds.Width / 142,
                                          Bounds.Y + (S.MouseY - 49) * Bounds.Height / 109)
                            : Data.Cell(S.CellX, S.CellY);
    const FActor* Target = nullptr;
    if (!Mini) Target = Pick();
    else if (!Units.empty() && S.Targeting.empty()) Target = Actor(V, RadarTarget(Data, V, S));
    if (Target && (Mini || !Cell)) Cell = Anchor(Data, *Target);
    if (!Cell || (!Cell->Inside && !Target))
    {
        if (S.Repairing) return 35;
        if (S.Selling) return 32;
        return !Units.empty() || !S.Targeting.empty() ? 19 : 0;
    }
    const bool Own = Target && !Target->Team;
    const auto* T = Target ? &Data.Rules[Target->Type] : nullptr;
    if (!S.Targeting.empty()) return SpecialCursor(Data, V.Houses[0], S.Targeting);
    if (S.Marking) return 78;
    if (S.Repairing)
        return Own && T->Building && T->Repairable && (T->UndeploysInto.empty() || T->Id.ends_with("CNST")) &&
                       !Target->Selling && !Target->Build && Target->HP < T->Strength
                   ? 34
                   : 35;
    if (S.Selling) return Own && CanSell(Data, V, *Target) ? (T->Building ? 30 : 31) : 32;
    if (Mini && Units.empty()) return 0;
    const auto Either = [&](K L, K R) { return HeldKeys[unsigned(L)] || HeldKeys[unsigned(R)]; };
    const bool Ctrl = Either(K::LeftControl, K::RightControl);
    const bool Alt = Either(K::LeftAlt, K::RightAlt);
    const bool Shift = Either(K::LeftShift, K::RightShift);
    if (Ctrl && Alt)
    {
        const bool Guard = (Own || !Target) && Any([&](const FActor& A, const FRule& R) {
            if (R.Building || R.Payload || R.AirportBound) return false;
            return Target ? Target != &A && !Target->Selling : CanForceAttack(R) && !R.Miner;
        });
        return Guard ? 22 : 19;
    }
    if (Units.empty()) return Own && T->Selectable ? 17 : 0;
    if (Draft && (S.Route.Loop >= 0 || (!S.Route.Points.empty() && S.Route.Points.back().Terminal) ||
                  std::find(Units.begin(), Units.end(), Target) != Units.end()))
        return 60;

    FActor Terrain;
    Terrain.Team = -1;
    Terrain.X = float(Cell->X);
    Terrain.Y = float(Cell->Y);
    const bool Dark = !Target && !V.VisibleTerrain(Data, Terrain);
    const auto Attack = [&]() {
        for (const auto* A : Units)
        {
            const auto& R = Data.Rules[A->Type];
            if (Target == A || !CanForceAttack(R)) continue;
            const auto* W = PointerWeapon(Data, V, *A, Target, *Cell);
            if (!W) continue;
            if (Target && W->Id.starts_with("IvanBomber")) return 38;
            if (Units.size() == 1 && Target)
            {
                const double Distance = std::hypot(double(A->X) - Target->X, double(A->Y) - Target->Y);
                const float Range = W->Spawner && W->Range < 0 ? float(R.SensorsSight ? R.SensorsSight : R.Sight)
                                                               : W->Range;
                if (Distance <= Range + T->Radius && Distance >= W->MinimumRange &&
                    !Obstructed(Data, V, *A, *Target, *W))
                    return 20;
            }
            return 21;
        }
        return 19;
    };
    if (Ctrl && !Shift)
    {
        const int Id = Attack();
        return Dark && Id != 19 ? 18 : Id;
    }
    const bool Assault = (Ctrl && Shift) || S.Assault;
    if (Assault && Any([](const FActor&, const FRule& R) {
            return R.Building || R.Kind == 'A' || !R.HasPrimaryEntry || R.PreventAttackMove;
        }))
        return 19;

    if (!Alt && Target && !Assault)
    {
        if (Own)
        {
            if (!Draft && !Shift && Units.size() == 1 && Units.front() == Target && !T->Id.ends_with("CNST") &&
                (T->DeployTank || T->Id.ends_with("MCV") || !Target->Passengers.empty() || T->Deployable ||
                 (T->DeployFire && T->Secondary == "PsiWave") || T->Id == "E1" || T->Id == "PLA" || T->Id == "DESO"))
                return DeploymentAllowed(Data, V, *Target) ? 27 : 28;
            for (const auto* A : Units)
            {
                const auto& R = Data.Rules[A->Type];
                if (!CanInteract(Data, *A, *Target)) continue;
                if (CanReleaseByWave(Data, *A, *Target) || (R.Secondary == "AssaultBolt" && T->Overpowerable))
                    return 21;
                if (CanMend(Data, *A, *Target) ||
                    (R.Engineer && T->Building && !HospitalPatient(Data, *A, *Target)))
                    return 33;
                return 25;
            }
            if (T->Building && !T->Wall && Any([&](const FActor& A, const FRule& R) {
                    return &A != Target && R.Engineer;
                }))
                return 35;
            if (Draft || (!Shift && T->Passengers && Any([&](const FActor& A, const FRule& R) {
                    return &A != Target && R.Foot;
                })))
                return 26;
            return T->Selectable ? 17 : 0;
        }
        if (T->CanBeOccupied && Any([&](const FActor& A, const FRule& R) {
                return R.Occupier && CanInteract(Data, A, *Target);
            }))
            return 25;
        const bool Agent = Any([](const FActor&, const FRule& R) { return R.Agent; });
        const bool Engineer = Any([](const FActor&, const FRule& R) { return R.Engineer; });
        if (Agent && ((T->Building && T->Spyable) || T->Foot)) return 25;
        if (Engineer && T->Building && !T->Wall && !Target->Selling)
        {
            if (T->CanBeOccupied && Target->Team < 0) return Target->HP < T->Strength ? 33 : 35;
            if (!T->CanBeOccupied && T->Capturable) return 25;
        }
        if (T->Building && Any([](const FActor&, const FRule& R) { return R.C4 || R.Secondary == "FakeC4"; }))
            return 52;
        const int Id = Attack();
        return Id == 19 && (Agent || Engineer) ? 26 : Id;
    }
    if (!Assault && !Any([](const FActor&, const FRule& R) { return !R.Building; }))
        return Any([](const FActor&, const FRule& R) {
            return !R.Factory.empty() && !R.Id.ends_with("CNST");
        }) ? 18 : 0;
    const auto* Dest = Alt && Target ? Anchor(Data, *Target) : Cell;
    if (!Dest) return 19;
    if (Alt || (Ctrl && Shift) || !Target)
    {
        if (Dark && !Alt)
        {
            if (!Data.Rules[Units.front()->Type].MoveToShroud) return 19;
        }
        else
        {
            const bool Blocked = BuildingAt(Data, V, *Dest);
            if (!Any([&](const FActor&, const FRule& R) {
                    return !R.Building && Traversable(R, Dest) && (R.Air || !Blocked);
                }))
                return 19;
        }
    }
    if (Assault) return 71;
    if (!Dark && V.Minerals.contains(Key(Dest->X, Dest->Y)) &&
        Any([](const FActor&, const FRule& R) { return R.Miner; }))
        return 21;
    return 18;
}
} // namespace Maho::Skirmish
