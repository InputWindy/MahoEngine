#include "UI/Controller.h"

#include <Core/HAL/Paths.h>
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>

namespace Maho::Skirmish
{
namespace
{
namespace FS = std::filesystem;
// Increment the format when an input's meaning, command numbering or tick ordering changes.
constexpr std::string_view Format = "MahoSkirmish-12";
constexpr std::size_t MaxBytes = 64u * 1024u * 1024u;
constexpr int MaxFrame = 16'000'000;

void Check(bool Condition, const char* Reason)
{
    if (!Condition) throw std::runtime_error(Reason);
}

// FNV-1a detects corrupted files and divergent simulation output. No object padding,
// memory addresses, library-specific hashes, or platform-dependent clock values.
std::uint64_t Checksum(std::string_view Bytes)
{
    std::uint64_t Value = 14695981039346656037ull;
    for (unsigned char C : Bytes)
        Value = (Value ^ C) * 1099511628211ull;
    return Value;
}

std::uint64_t StateCheck(const FView& View)
{
    std::ostringstream Out;
    Out.imbue(std::locale::classic());
    const auto Line = [&](const auto&... V) { ((Out << V << ' '), ...); Out << '\n'; };
    Line(View.Frame, View.Winner, View.Revealed, View.Message, View.MessageUntil);
    for (int Id : View.Gaps) Line("gap", Id);
    for (const auto& H : View.Houses)
    {
        Line("house", H.Country, H.Color, H.Home, H.StartX, H.StartY, H.Cash, H.Capacity, H.Drain, H.Income, H.Kills,
             H.Docks, H.CrateVision, H.FactorySequence, H.DefeatFrame);
        Line("score", H.Losses, H.Constructed, H.KillPoints, H.OrePoints, H.Score, H.Purifiers);
        Line("computer", H.Computer, H.UnderAttack, H.Liquidating, H.Recovering, H.AlternatePower,
             H.RepairThrough, H.LastBaseHit, H.LiquidationPoll, std::bit_cast<std::uint64_t>(H.BuildTime));
        Line("espionage", H.OutageUntil, H.TrainedInfantry, H.TrainedVehicles,
             H.Espionage[0], H.Espionage[1], H.Espionage[2]);
        for (const auto& Id : H.Tech) Line("tech", Id);
        for (const auto& [Name, Value] : H.Charge) Line("charge", Name, Value, H.Suspended.contains(Name));
        for (std::size_t I = 0; I < H.Queues.size(); ++I)
        {
            Line("lane", I, H.Facilities[I]);
            for (const auto& Job : H.Queues[I])
                Line(Job.Type, Job.Step, Job.Paid, Job.Left, Job.Paused, Job.Short, Job.Period, Job.Sequence);
        }
    }
    for (const auto& A : View.Actors)
    {
        Line("actor", A.Serial, A.Team, A.Type, A.HP, A.Build, A.Direction, A.Cargo, A.Cooldown, A.Shield,
             std::bit_cast<std::uint32_t>(A.X), std::bit_cast<std::uint32_t>(A.Y), A.Repair, A.CargoValue, A.Ammo,
             A.Moving, A.LastSightCell, A.Selling, A.LastUsed, A.Gun, A.Span, A.Consumed,
             std::bit_cast<std::uint64_t>(A.Experience),
             std::bit_cast<std::uint32_t>(A.SpeedBonus), std::bit_cast<std::uint32_t>(A.ArmorBonus),
             std::bit_cast<std::uint32_t>(A.PowerBonus), A.Rally, A.Primary, A.CivicImage, A.Riding, A.Taken,
             A.IFVMode, A.NextSoldier, A.Stance, A.DeployAt, A.Clearance, A.ClearUntil,
             A.LastSightRange, A.BurstStep, A.BurstTarget, A.BurstWeapon);
        Line("cloak", A.DisguiseType, A.DisguiseTeam, A.StillSince, A.ExposedUntil, A.FlashUntil);
        Line("support", A.BoostTarget, A.BoostUntil, A.FiringUntil, A.Overpowered, A.Prism.Active, A.Prism.Relay,
             A.Prism.Target, A.Prism.Providers, A.Prism.Left, std::bit_cast<std::uint32_t>(A.Prism.X),
             std::bit_cast<std::uint32_t>(A.Prism.Y));
        Line("parasite", A.Parasite, A.BiteAt, A.ServiceUntil);
        Line("unloading", A.Unloading);
        Line("plant", A.SpawnFrame, A.PlantRally, A.LiftAt, A.WaitingGift, A.Bay.Vehicle, A.Bay.Phase,
             A.Bay.Next, A.Bay.Opened, A.Bay.Ready);
        const auto& E = A.Egress;
        if (E.Plant)
            Line("egress", E.Plant, E.Heading, E.Retry, E.Apron, E.Speed, E.Index, E.Budget, E.Redirect,
                 E.Started, E.AtRally, E.Track, E.HasStep, std::bit_cast<std::uint32_t>(E.StepX),
                 std::bit_cast<std::uint32_t>(E.StepY));
        if (auto Path = View.DeparturePaths.find(A.Serial); Path != View.DeparturePaths.end())
            for (int Cell : Path->second) Line("egress-cell", Cell);
        for (int Id : A.Passengers) Line("passenger", Id);
    }
    for (const auto& A : View.Attached)
        Line("attached", A.Serial, A.Riding, A.Type, A.Team, A.HP, A.Cooldown,
             std::bit_cast<std::uint32_t>(A.X), std::bit_cast<std::uint32_t>(A.Y), std::bit_cast<std::uint64_t>(A.Experience));
    for (const auto& W : View.Waves)
        Line("wave", W.Start, W.Source, W.Target, W.Weapon, W.Released, W.Draining,
             std::bit_cast<std::uint64_t>(W.Head), std::bit_cast<std::uint64_t>(W.Tail),
             std::bit_cast<std::uint32_t>(W.X), std::bit_cast<std::uint32_t>(W.Y),
             std::bit_cast<std::uint32_t>(W.EndX), std::bit_cast<std::uint32_t>(W.EndY));
    for (const auto& [Id, O] : View.PlayerOrders)
        Line("order", Id, O.Target, O.X, O.Y, O.Wait, O.Moving, O.Assault, O.Guard, O.Capture, O.Interact,
             O.Force, O.Escort, O.Infiltrate);
    for (const auto& [Id, Route] : View.Waypoints)
        for (std::size_t I = 0; I < Route.size(); ++I)
            Line("waypoint", Id, Route[I], int(View.Repeating.at(Id).at(I)));
    for (const auto& [Cell, Count] : View.Minerals) Line("ore", Cell, Count);
    for (int Cell : View.SpentGems) Line("spent", Cell);
    for (const auto& [Cell, End] : View.Crates) Line("crate", Cell, End);
    for (int Frame : View.DepositFrames) Line("source", Frame);
    for (const auto& Ruin : View.Ruins) Line("ruin", Ruin.Id, Ruin.X, Ruin.Y, Ruin.CivicImage);
    for (const auto& Field : View.Radiation)
        Line("radiation", std::bit_cast<std::uint32_t>(Field.X), std::bit_cast<std::uint32_t>(Field.Y),
             std::bit_cast<std::uint32_t>(Field.Radius), Field.Team, Field.Level, Field.Born, Field.End);
    for (auto Visible : View.Explored) Out.put(static_cast<char>(Visible));
    Check(bool(Out), "state checksum failed");
    return Checksum(Out.str());
}

struct FHeader
{
    std::size_t Bytes{};
    std::uint64_t Expected{};
};

bool ReadHeader(std::ifstream& File, FHeader& Header)
{
    if (!File) return false;
    File.seekg(0, std::ios::end);
    const auto Total = std::streamoff(File.tellg());
    if (Total <= 0 || Total > std::streamoff(MaxBytes + 96)) return false;
    File.seekg(0);
    File.imbue(std::locale::classic());
    std::string Magic;
    if (!(File >> std::setw(32) >> Magic >> Header.Bytes >> Header.Expected) || File.get() != '\n') return false;
    return Magic == Format && Header.Bytes > 0 && Header.Bytes <= MaxBytes &&
           Total == std::streamoff(File.tellg()) + std::streamoff(Header.Bytes);
}

void WriteSlot(const FS::path& Path, const std::string& Payload)
{
    Check(!Payload.empty() && Payload.size() <= MaxBytes, "invalid save size");
    FS::create_directories(Path.parent_path());
    auto Temporary = Path;
    Temporary += ".tmp";
    std::ofstream Out(Temporary, std::ios::binary | std::ios::trunc);
    Check(bool(Out), "cannot open temporary save");
    Out.imbue(std::locale::classic());
    Out << Format << ' ' << Payload.size() << ' ' << Checksum(Payload) << '\n' << Payload;
    Out.close();
    std::error_code Error;
    if (Out) FS::rename(Temporary, Path, Error);
    if (!Out || Error)
    {
        std::error_code Ignored;
        FS::remove(Temporary, Ignored);
        throw std::runtime_error("cannot commit save");
    }
}

std::string ReadSlot(const FS::path& Path)
{
    std::ifstream In(Path, std::ios::binary);
    FHeader Header;
    Check(ReadHeader(In, Header), "missing or incompatible save");
    std::string Payload(Header.Bytes, '\0');
    Check(bool(In.read(Payload.data(), std::streamsize(Header.Bytes))) && Checksum(Payload) == Header.Expected,
          "damaged save data");
    return Payload;
}

void WriteIds(std::ostream& Out, const std::vector<int>& Ids)
{
    Out << Ids.size();
    for (int Id : Ids) Out << ' ' << Id;
    Out << '\n';
}

void ReadIds(std::istream& In, std::vector<int>& Ids)
{
    std::size_t N{};
    Check(bool(In >> N) && N <= 100'000, "invalid selection size");
    Ids.resize(N);
    for (auto& Id : Ids) Check(bool(In >> Id) && Id > 0, "invalid unit serial");
}

void Replay(std::istream& In, FSession& Game, const FCatalog& Data, int Frame)
{
    std::size_t Count{};
    Check(bool(In >> Count) && Count <= MaxBytes / 12, "invalid command count");
    const auto Advance = [&](int Until) {
        while (Game.View().Frame < Until)
        {
            Check(Game.View().Winner < 0, "replay ended early");
            Game.Step();
        }
    };
    for (std::size_t I = 0; I < Count; ++I)
    {
        int At{}, Action{};
        FCommand C;
        Check(bool(In >> At >> Action >> C.Subject >> C.Type >> C.X >> C.Y >> C.Target >> std::quoted(C.Special) >>
                   C.Quantity >> C.Planned >> C.RouteStart >> C.Loop),
              "incomplete command");
        Check(At >= Game.View().Frame && At <= Frame && Action >= 0 && Action <= int(EAction::Surrender) &&
                  Action != int(EAction::Assault) && C.Subject >= 0 && C.Target >= -1 &&
                  C.Type >= 0 && std::size_t(C.Type) < Data.Rules.size() && C.X >= 0 && C.X < 512 &&
                  C.Y >= 0 && C.Y < 512 && C.Special.size() <= 96,
              "invalid command");
        C.Action = EAction(Action);
        Check(C.Planned ? (C.Action == EAction::QueueMove || C.Action == EAction::QueueAttack ||
                           C.Action == EAction::QueueAttackMove || C.Action == EAction::QueueForceAttack)
                        : !C.RouteStart && !C.Loop,
              "invalid route flags");
        Check(C.Quantity == 1 || (C.Quantity == 5 && (C.Action == EAction::Order || C.Action == EAction::Hold)),
              "invalid production quantity");
        Check(C.Action == EAction::Strike ? Data.Special(C.Special) != nullptr : C.Special.empty(),
              "invalid special command");
        Advance(At);
        Check(Game.View().Winner < 0, "command after victory");
        Game.Send(std::move(C));
    }
    In >> std::ws;
    Check(In.eof(), "unexpected data after commands");
    // Commands stamped at the save frame stay pending until the first live tick.
    Advance(Frame);
}
} // namespace

std::filesystem::path& FController::SaveDirectory()
{
    static thread_local auto Directory = [] {
        std::error_code Error;
        auto Root = HAL::GetApplicationDirectory(HAL::EApplicationDirectory::Data, "org.maho.classicrts", Error);
        if (Error || !Root.is_absolute()) return FS::path{};
        return Root / "Saves";
    }();
    return Directory;
}

std::filesystem::path FController::SavePath(int Slot)
{
    if (Slot < 1 || Slot > 8 || SaveDirectory().empty()) return {};
    // Old replays refer to different entity serials and must remain usable in their original build.
    return SaveDirectory() / (std::string(Format) + "-slot-" + std::to_string(Slot) + ".sav");
}

bool FController::HasSave(int Slot)
try
{
    const auto Path = SavePath(Slot);
    if (Path.empty()) return false;
    std::ifstream File(Path, std::ios::binary);
    FHeader Header;
    return ReadHeader(File, Header);
}
catch (const std::exception&)
{
    return false;
}

bool FController::Save(int Slot)
try
{
    const auto Path = SavePath(Slot);
    if (Path.empty() || !Session || View().Frame > MaxFrame) return false;
    const auto& O = Session->Settings();
    std::ostringstream Out;
    Out.imbue(std::locale::classic());
    Out << Checksum(Source) << ' ' << View().Frame << ' ' << StateCheck(View()) << '\n'
        << O.MapIndex << ' ' << Data.Maps.at(O.MapIndex).Code << ' ' << O.Country << ' ' << O.Enemy << ' '
        << O.Cash << ' ' << O.Units << ' ' << O.Level << ' ' << O.Super << ' ' << O.Fast << ' ' << O.Redeploy
        << ' ' << O.Crates << ' ' << O.Seed << '\n'
        << S.CameraX << ' ' << S.CameraY << ' ' << S.Speed << ' ' << S.Tab << ' ' << S.Scroll << ' '
        << S.Following << '\n';
    for (const auto& B : S.Bookmarks) Out << B.Set << ' ' << B.X << ' ' << B.Y << '\n';
    Out << S.Reports.size() << '\n';
    for (const auto& Event : S.Reports) Out << Event.X << ' ' << Event.Y << ' ' << Event.Frame << '\n';
    WriteIds(Out, S.Markers);
    WriteIds(Out, S.Selected);
    for (const auto& Group : Groups) WriteIds(Out, Group);
    Out << Session->Orders().size() << '\n';
    for (const auto& [Frame, C] : Session->Orders())
        Out << Frame << ' ' << int(C.Action) << ' ' << C.Subject << ' ' << C.Type << ' ' << C.X << ' ' << C.Y
            << ' ' << C.Target << ' ' << std::quoted(C.Special) << ' ' << C.Quantity << ' ' << C.Planned
            << ' ' << C.RouteStart << ' ' << C.Loop << '\n';
    Check(bool(Out), "could not encode save");
    WriteSlot(Path, Out.str());
    return true;
}
catch (const std::exception& Error)
{
    std::fprintf(stderr, "Save slot %d failed: %s\n", Slot, Error.what());
    return false;
}

bool FController::Load(int Slot)
try
{
    const auto Path = SavePath(Slot);
    if (Path.empty()) return false;
    std::istringstream In(ReadSlot(Path));
    In.imbue(std::locale::classic());
    std::uint64_t ScriptCheck{}, Expected{};
    int Frame{};
    std::string Code;
    FScreen Next;
    auto& O = Next.Options;
    Check(bool(In >> ScriptCheck >> Frame >> Expected) && ScriptCheck == Checksum(Source) &&
              Frame >= 0 && Frame <= MaxFrame,
          "incompatible script or frame");
    Check(bool(In >> O.MapIndex >> std::setw(64) >> Code >> O.Country >> O.Enemy >> O.Cash >> O.Units >>
               O.Level >> O.Super >> O.Fast >> O.Redeploy >> O.Crates >> O.Seed) &&
              O.MapIndex >= 0 && std::size_t(O.MapIndex) < Data.Maps.size() && Data.Maps[O.MapIndex].Code == Code &&
              O.Country >= 0 && O.Country < 9 && O.Enemy >= 0 && O.Enemy < 9 &&
              O.Cash >= 0 && O.Cash <= 10000 && O.Units >= 0 && O.Units <= 10 && O.Level >= 1 && O.Level <= 3,
          "invalid map or settings");
    Check(bool(In >> Next.CameraX >> Next.CameraY >> Next.Speed >> Next.Tab >> Next.Scroll >> Next.Following) &&
              Next.Speed >= 0 && Next.Speed <= 6 && Next.Tab >= 0 && Next.Tab <= 3 &&
              Next.Scroll >= 0 && std::size_t(Next.Scroll) <= Data.Rules.size(),
          "invalid camera or sidebar");
    for (auto& B : Next.Bookmarks)
        Check(bool(In >> B.Set >> B.X >> B.Y) && B.X >= -65536 && B.X <= 65536 && B.Y >= -65536 && B.Y <= 65536,
              "invalid bookmark");
    std::size_t Alarms{};
    Check(bool(In >> Alarms) && Alarms <= 8, "invalid alarm count");
    Next.Reports.resize(Alarms);
    for (auto& Event : Next.Reports)
        Check(bool(In >> Event.X >> Event.Y >> Event.Frame) && Event.Frame >= 0 && Event.Frame <= Frame,
              "invalid alarm");
    ReadIds(In, Next.Markers);
    Check(Next.Markers.size() <= 8, "invalid marker count");
    ReadIds(In, Next.Selected);
    decltype(Groups) NextGroups;
    for (auto& Group : NextGroups) ReadIds(In, Group);

    // Validate on an independent world. Even the currently visible map and
    // current pending commands survive an incompatible or damaged replay.
    FCatalog Land = Data;
    if (Land.LoadedMapIndex != O.MapIndex) Land.LoadMap(O.MapIndex);
    for (const auto& Event : Next.Reports)
        Check(Land.Cell(Event.X, Event.Y) != nullptr, "off-map alarm");
    for (int Marker : Next.Markers)
        Check(Land.Cell(Marker % 512, Marker / 512) != nullptr, "off-map marker");
    FController Candidate(Land, Source);
    Candidate.Session = std::make_unique<FSession>(Land, O, Source);
    Replay(In, *Candidate.Session, Land, Frame);
    Check(StateCheck(Candidate.View()) == Expected, "replay result does not match save");
    // Preferences belong to the user and must survive loading an older battle.
    static_cast<FControls&>(Next) = S;
    // Active drafts and the footer layout belong to the running UI only.
    Next.Page = EPage::Battle;
    Next.MouseX = 700;
    Next.MouseY = 305;
    Candidate.S = std::move(Next);
    Candidate.Groups = std::move(NextGroups);
    Candidate.Pan(0, 0);
    Candidate.Layout();

    CancelPointer();
    Navigation = {};
    LastPick = 0;
    LastPickTime = -1;
    HeldKeys.reset();
    Session = std::move(Candidate.Session);
    if (Data.LoadedMapIndex != Land.LoadedMapIndex) Data = std::move(Land);
    S = std::move(Candidate.S);
    Groups = std::move(Candidate.Groups);
    return true;
}
catch (const std::exception& Error)
{
    std::fprintf(stderr, "Load slot %d failed: %s\n", Slot, Error.what());
    return false;
}
} // namespace Maho::Skirmish
