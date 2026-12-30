#include "Effects.h"
#include "UI/Screen.h"
#include <Audio/IAudio.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace Maho::Skirmish
{
namespace
{
using FClock = std::chrono::steady_clock;
using namespace std::chrono_literals;

void Require(bool Ok, const char* Message)
{
    if (!Ok) throw std::runtime_error(Message);
}
enum EUnitCue { Select, Move, Attack, Die, Create, Fire, Alternate, CueCount };

int Priority(std::string_view Event)
{
    if (Event == "YouAreVictorious" || Event == "YouHaveLost") return 4;
    if (Event.ends_with("Activated") || Event.ends_with("Launched") || Event.ends_with("Created")) return 3;
    if (Event.ends_with("Attack") || Event.ends_with("Ready") || Event.ends_with("Captured") ||
        Event == "UnitPromoted" || Event == "CannotDeployHere" || Event == "StructureSold" || Event == "OnHold" ||
        Event == "Canceled" || Event == "LowPower" || Event == "InsufficientFunds" || Event == "ConstructionComplete")
        return 2;
    return 1;
}
} // namespace

struct FSoundBank::FImpl
{
    struct FClip
    {
        FAudioClipHandle Clip{};
        std::optional<FClock::time_point> LastPlay;
    };
    struct FAlias
    {
        std::vector<std::string> Choices;
        std::optional<FClock::time_point> LastPlay;
        std::size_t Next{};
    };
    struct FMessage
    {
        std::string Id;
        int Priority{};
        FClock::time_point Expires;
    };
    TServiceLease<IAudioService> Device = GetAudioService();
    std::map<std::string, FClip, std::less<>> Clips;
    std::map<std::string, FAlias, std::less<>> Aliases;
    std::map<std::string, std::array<std::string, 2>, std::less<>> Broadcasts;
    std::map<std::string, std::array<std::string, CueCount>, std::less<>> UnitSounds;
    std::map<std::string, FClock::time_point, std::less<>> LastRadio;
    std::vector<FMessage> Queue;
    FAudioVoiceHandle Voice{};
    bool OwnsSession{}, Muted{}, Allied{};
    int EffectsVolume{-1}, SpeechVolume{-1};

    // The host reads only the published snapshot. It never touches the live ECS.
    const FView* Match{};
    int Frame{-1}, Winner{-1};
    std::vector<int> Selected;
    std::map<int, FActor> Previous;
    std::map<int, FOrders> Orders;
    std::array<FHouse, 2> Houses;

    ~FImpl()
    {
        if (OwnsSession) Device->Shutdown();
    }

    void Load(const std::filesystem::path& Folder)
    {
        static_assert(std::endian::native == std::endian::little);
        std::ifstream Index(Folder / "sound.tsv");
        std::ifstream Pcm(Folder / "sound.pcm16", std::ios::binary);
        Require(Index && Pcm, "Cannot open Effects/sound.tsv or sound.pcm16");
        std::vector<std::int16_t> Samples;
        for (std::string Tag; Index >> Tag;)
        {
            std::string Id;
            Require(bool(Index >> Id) && Id.size() <= 96, "Invalid audio identifier");
            if (Tag == "clip")
            {
                std::uint32_t Rate{}, Count{};
                Require(bool(Index >> Rate >> Count) && Rate >= 8000 && Rate <= 48000 && Count && Count <= 12 * Rate &&
                            !Clips.contains(Id),
                        "Invalid audio format or duplicate clip");
                Samples.resize(Count);
                Require(bool(Pcm.read(reinterpret_cast<char*>(Samples.data()), std::streamsize(Count) * 2)),
                        "Truncated PCM bank");
                const auto Clip = Device->CreateClipFromPcm16(Samples, Rate, 1, Id);
                Require(Clip.IsValid(), "Audio service rejected PCM clip");
                Clips.emplace(Id, FClip{Clip, {}});
            }
            else if (Tag == "alias")
            {
                int Count{};
                Require(bool(Index >> Count) && Count > 0 && Count <= 64 && !Aliases.contains(Id),
                        "Invalid audio alias");
                auto& A = Aliases[Id];
                A.Choices.resize(Count);
                for (auto& Key : A.Choices)
                    Require(bool(Index >> Key) && Clips.contains(Key), "Missing unit sound");
            }
            else if (Tag == "radio")
            {
                for (auto& Key : Broadcasts[Id])
                    Require(bool(Index >> Key) && Clips.contains(Key), "Missing announcer clip");
            }
            else if (Tag == "unit")
            {
                for (auto& Key : UnitSounds[Id])
                    Require(bool(Index >> Key) && (Key == "-" || Aliases.contains(Key) || Clips.contains(Key)),
                            "Invalid unit sound mapping");
            }
            else
                throw std::runtime_error("Unknown sound index row");
        }
        Require(Index.eof() && !Index.bad() && Pcm.peek() == std::char_traits<char>::eof() && !Pcm.bad() &&
                    !Clips.empty() && !Aliases.empty() && !Broadcasts.empty() && !UnitSounds.empty(),
                "Incomplete or oversized sound bank");
    }

    void ClearRadio()
    {
        if (Voice.IsValid()) Device->StopVoice(Voice);
        Voice = {};
        Queue.clear();
        LastRadio.clear();
    }

    void Pump(FClock::time_point Now)
    {
        std::erase_if(Queue, [&](const auto& Entry) { return Entry.Expires < Now; });
        if (Queue.empty() || Muted || (Voice.IsValid() && Device->IsVoicePlaying(Voice))) return;
        Voice = Device->Play(Clips.at(Queue.front().Id).Clip, {.Bus = EAudioBus::Voice, .Volume = .5f});
        Queue.erase(Queue.begin());
    }

    void Radio(std::string_view Event)
    {
        if (Muted || !SpeechVolume) return;
        const auto It = Broadcasts.find(Event);
        if (It == Broadcasts.end()) return;
        const auto& Id = It->second[Allied ? 1 : 0];
        const auto Now = FClock::now();
        const int Rank = Priority(Event);
        if (Rank == 4) ClearRadio();
        const auto Delay = Event == "UnitReady" || Event == "UnitLost" ? 2600ms
                         : Event.ends_with("Attack") || Event == "InsufficientFunds" ? 7500ms : 900ms;
        if (auto Last = LastRadio.find(Id); Last != LastRadio.end() && Now - Last->second < Delay) return;
        if (std::any_of(Queue.begin(), Queue.end(), [&](const auto& Entry) { return Entry.Id == Id; })) return;
        LastRadio[Id] = Now;
        const auto Before = std::find_if(Queue.begin(), Queue.end(), [&](const auto& M) { return M.Priority < Rank; });
        Queue.insert(Before, FMessage{Id, Rank, Now + std::chrono::seconds(Rank + 1)});
        if (Queue.size() > 3) Queue.pop_back();
        Pump(Now);
    }

    void Play(std::string_view Key)
    {
        if (Muted || !EffectsVolume || Key.empty()) return;
        const auto Now = FClock::now();
        if (auto It = Aliases.find(Key); It != Aliases.end())
        {
            auto& A = It->second;
            if (A.LastPlay && Now - *A.LastPlay < 250ms) return;
            A.LastPlay = Now;
            Key = A.Choices[A.Next++ % A.Choices.size()];
        }
        auto Found = Clips.find(Key);
        if (Found == Clips.end()) return;
        auto& Effect = Found->second;
        if (Effect.LastPlay && Now - *Effect.LastPlay < 145ms) return;
        const bool UI = Key.front() == 'u';
        const auto Playing =
            Device->Play(Effect.Clip, {.Bus = UI ? EAudioBus::UI : EAudioBus::SFX, .Volume = UI ? .4f : .18f});
        if (Playing.IsValid()) Effect.LastPlay = Now;
    }

    void Unit(const FRule& Rule, EUnitCue Cue, std::string_view Fallback)
    {
        const auto It = UnitSounds.find(Rule.Id);
        if (It != UnitSounds.end() && It->second[Cue] != "-")
            Play(It->second[Cue]);
        else
            Play(Fallback);
    }

    void Levels(bool Silent, int FX, int Speech)
    {
        if (Muted != Silent)
        {
            Muted = Silent;
            if (Muted)
            {
                ClearRadio();
                Device->StopAll();
            }
            Device->SetBusMuted(EAudioBus::Master, Muted);
        }
        if (EffectsVolume != FX)
        {
            EffectsVolume = FX;
            const float Gain = float(std::clamp(FX, 0, 10)) / 7.f;
            Device->SetBusVolume(EAudioBus::UI, Gain);
            Device->SetBusVolume(EAudioBus::SFX, Gain);
        }
        if (SpeechVolume != Speech)
        {
            SpeechVolume = Speech;
            if (!Speech) ClearRadio();
            Device->SetBusVolume(EAudioBus::Voice, float(std::clamp(Speech, 0, 10)) / 10.f);
        }
    }

    void Production(const FCatalog& Data, const FView& View)
    {
        const auto& H = View.Houses[0];
        const auto& Old = Houses[0];
        if (H.Income > Old.Income) Play("borerefa");
        if (Old.Powered() && !H.Powered()) Radio("LowPower");
        if (H.Tech.size() > Old.Tech.size()) Radio("NewConstructionOptions");
        if (H.Tech.contains("RADAR") && !Old.Tech.contains("RADAR")) Play("uradaron");
        for (std::size_t I = 0; I < H.Queues.size(); ++I)
        {
            const auto& Before = Old.Queues[I];
            const auto& Q = H.Queues[I];
            if (Q.empty())
            {
                if (!Before.empty() && Before.front().Paused) Radio("Canceled");
                continue;
            }
            const auto& Job = Q.front();
            if (Before.empty()) Radio(Data.Rules[Job.Type].Building ? "Building" : "Training");
            if (Job.Paused && (Before.empty() || !Before.front().Paused)) Radio("OnHold");
            if (Job.Short) Radio("InsufficientFunds");
            if (Job.Step == 54 && (Before.empty() || Before.front().Step < 54))
            {
                Play("ubonus");
                Radio("ConstructionComplete");
            }
        }
        for (std::size_t Team = 0; Team < Houses.size(); ++Team)
            for (const auto& [Name, Charge] : View.Houses[Team].Charge)
            {
                const auto It = Houses[Team].Charge.find(Name);
                const auto* Rule = Data.Special(Name);
                if (!Rule || It == Houses[Team].Charge.end()) continue;
                const int OldCharge = It->second;
                if (Name == "MultiSpecial" && OldCharge < Rule->Recharge - 32 && Charge >= Rule->Recharge - 32)
                    Play("NuclearSiloReady");
                if (OldCharge < Rule->Recharge && Charge >= Rule->Recharge && !Team)
                {
                    Radio(Name == "MultiSpecial" ? "NuclearMissileReady" :
                          Name == "LightningStormSpecial" ? "LightningStormReady" :
                          Name == "IronCurtainSpecial" ? "IronCurtainReady" :
                          Name == "ChronoSphereSpecial" ? "ChronosphereReady" : "ReinforcementsReady");
                    Play("ubonus");
                }
                if (OldCharge == Rule->Recharge && Charge < OldCharge &&
                    std::any_of(View.Actors.begin(), View.Actors.end(), [&](const FActor& A) {
                        const auto& T = Data.Rules[A.Type];
                        return A.Team == int(Team) && A.LastUsed > Frame &&
                               (T.SuperWeapon == Name || T.SuperWeapon2 == Name);
                    }))
                {
                    if (Name == "MultiSpecial") { Radio("NuclearMissileLaunched"); Play("NukeSiren"); }
                    else if (Name == "LightningStormSpecial") { Radio("LightningStormCreated"); Play("WeatherIntro"); }
                    else if (Name == "IronCurtainSpecial") { Radio("IronCurtainActivated"); Play("IronCurtainDeflect"); }
                    else if (Name == "ChronoSphereSpecial") { Radio("ChronosphereActivated"); Play("ChronosphereMove"); }
                    else Play("ParachuteDrop");
                }
            }
    }

    void Battle(const FCatalog& Data, const FScreen& Screen, const FView& View)
    {
        Production(Data, View);
        const FActor* Leader = Screen.Selected.empty() ? nullptr : Actor(View, Screen.Selected.front());
        if (Leader && !Leader->Team && !Data.Rules[Leader->Type].Building)
        {
            const auto Entry = View.PlayerOrders.find(Leader->Serial);
            const auto Old = Orders.find(Leader->Serial);
            if (Entry != View.PlayerOrders.end() && (Old == Orders.end() || Entry->second.X != Old->second.X ||
                Entry->second.Y != Old->second.Y || Entry->second.Target != Old->second.Target))
                Unit(Data.Rules[Leader->Type], Entry->second.Target ? Attack : Move, "ucommand");
        }
        // Embarked units disappear from the visible roster. Board and unload
        // must not be reported as casualties or newly trained troops.
        std::set<int> Aboard, WasAboard;
        for (const auto& A : View.Actors)
        {
            Aboard.insert(A.Passengers.begin(), A.Passengers.end());
            if (A.Parasite) Aboard.insert(A.Parasite);
        }
        for (const auto& Entry : Previous)
        {
            WasAboard.insert(Entry.second.Passengers.begin(), Entry.second.Passengers.end());
            if (Entry.second.Parasite) WasAboard.insert(Entry.second.Parasite);
        }
        for (const auto& A : View.Actors)
        {
            const auto& R = Data.Rules[A.Type];
            const auto Before = Previous.find(A.Serial);
            if (Before == Previous.end())
            {
                if (!A.Team && !R.Building && !R.Payload && !A.Riding && !WasAboard.contains(A.Serial))
                {
                    Radio("UnitReady");
                    Unit(R, Create, R.Foot ? "igiat1a" : "uselbuil");
                }
                continue;
            }
            const auto& B = Before->second;
            if (!A.Team)
            {
                if (B.Team) Radio(B.Team < 0 ? "TechBuildingCaptured" : "BuildingCaptured");
                if (A.Primary && !B.Primary) Radio("PrimaryBuildingSelected");
                if (A.Repair && !B.Repair) Radio("Repairing");
                if (A.Cargo && !B.Cargo) Play("vorehara");
                if (A.Passengers.size() != B.Passengers.size())
                    Play(A.Passengers.size() > B.Passengers.size() ? "EnterTransport" : "ExitTransport");
                if (A.Stance && !B.Stance) Play(R.Id == "DESO" ? "DesolatorDeploy" : "GIDeploy");
                const int Step = R.Cost * Data.VeteranRatio;
                if (Step > 0 && A.Type == B.Type &&
                    std::min(2, int(A.Experience / Step)) > std::min(2, int(B.Experience / Step)))
                    Radio("UnitPromoted");
            }
            if (A.Cooldown > B.Cooldown && View.Visible(Data, A))
            {
                // A support relay enters cooldown without firing. A charge
                // can have a different voice from the primary attack.
                const bool HasLink = std::any_of(View.Effects.begin(), View.Effects.end(), [&](const auto& E) {
                    return E.Source == A.Serial && E.Age >= 0 && E.Age < View.Frame - Frame &&
                           (E.Name == "beam" || E.Name == "charge" || E.Name == "mend" || E.Name == "support" ||
                            E.Name == "report");
                });
                if (!HasLink)
                    Unit(R, A.Stance ? Alternate : Fire, R.Foot ? "igiat1b" : R.Id == "MTNK" ? "vgriatta" : "vrhiatta");
            }
            Previous.erase(Before);
        }
        for (const auto& [Id, A] : Previous)
        {
            const auto& R = Data.Rules[A.Type];
            if (A.Selling > 0)
            {
                if (!A.Team) { Radio("StructureSold"); Play("ubonus"); }
                continue;
            }
            if (A.Riding || R.Engineer || R.Payload || Aboard.contains(Id)) continue;
            if (std::any_of(View.Effects.begin(), View.Effects.end(), [&](const FEffect& E) {
                    return E.Source == Id && E.Sound == "ubonus" && (R.Agent || E.Name == "income");
                })) continue;
            if (!A.Team && !R.Building) Radio("UnitLost");
            if (View.Visible(Data, A))
                Unit(R, Die, R.Building ? "bgendiea" : R.Foot ? "gexpifva" : "gexp05a");
        }
        for (const auto& Effect : View.Effects)
        {
            if (Effect.Age < 0 || Effect.Age >= View.Frame - Frame) continue;
            const auto* C = Data.Cell(int(std::round(Effect.X)), int(std::round(Effect.Y)));
            if (!C || !View.Known(Data, *C)) continue;
            if ((!Effect.Sound.empty() &&
                 (Effect.Name.empty() || Effect.Name == "beam" || Effect.Name == "charge" || Effect.Name == "mend" ||
                  Effect.Name == "income" || Effect.Name == "report")) ||
                (Effect.Name == "hit" && (Effect.Sound == "SpyAttack" || Effect.Sound == "ubonus")))
                Play(Effect.Sound);
            else if (Effect.Name == "alarm")
            {
                for (const auto& A : View.Actors)
                {
                    if (A.Team || std::hypot(A.X - Effect.X, A.Y - Effect.Y) > .6) continue;
                    if (Data.Rules[A.Type].Miner) Radio("OreMinerUnderAttack");
                    else if (Data.Rules[A.Type].Building) Radio("OurBaseIsUnderAttack");
                }
            }
            else if (Effect.Name == "nukefall") Play("NukeLaunch");
            else if (Effect.Name == "nukeanim") Play("NukeExplosion");
            else if (Effect.Name.starts_with("wclbolt")) Play("WeatherStrike");
            else if (Effect.Name == "explolrg") Play("gexp06a");
            else if (Effect.Name == "blast" && Effect.Sound.empty()) Play("gexp05a");
        }
        if (Winner < 0 && View.Winner >= 0)
        {
            Radio(View.Winner == 0 ? "YouAreVictorious" : "YouHaveLost");
            Play(View.Winner == 0 ? "ubonus" : "bgendiea");
        }
    }

    void Update(const FCatalog& Data, const FScreen& Screen, const FView& View)
    {
        if (Clips.empty()) return;
        Levels(Screen.Muted, Screen.EffectsVolume, Screen.SpeechVolume);
        Allied = FactionIndex(Screen.Options.Country) == 1;
        const bool Active = Screen.Page == EPage::Battle || Screen.Page == EPage::Pause ||
                            (Screen.Page == EPage::Files && Screen.ReturnTo == EPage::Pause);
        if (!Active)
        {
            if (Match) ClearRadio();
            Match = nullptr;
            Frame = -1;
            return;
        }
        const bool NewGame = Match != &View || Frame > View.Frame;
        if (NewGame) ClearRadio();
        if (!NewGame && Screen.Selected != Selected && Screen.Selected.size() == 1)
        {
            if (auto* A = Actor(View, Screen.Selected.front()); A && !A->Team && !Data.Rules[A->Type].Building)
                Unit(Data.Rules[A->Type], Select, Data.Rules[A->Type].Foot ? "igiat1a" : "ucommand");
        }
        Selected = Screen.Selected;
        if (NewGame || Frame != View.Frame)
        {
            if (!NewGame && !Muted) Battle(Data, Screen, View);
            Previous.clear();
            for (const auto& A : View.Actors) Previous.emplace(A.Serial, A);
            Houses = View.Houses;
            Orders = View.PlayerOrders;
            Match = &View;
            Frame = View.Frame;
            Winner = View.Winner;
        }
        Pump(FClock::now());
    }

    void Verify()
    {
        Levels(false, 7, 10);
        std::vector<float> Stereo(4096 * 2);
        for (const auto& Item : Clips)
        {
            const auto& Id = Item.first;
            Play(Id);
            bool Audible = false;
            for (int I = 0; I < 144 && !Audible; ++I)
            {
                Require(Device->MixFrames(Stereo, 4096) == 4096, "Offline audio mix failed");
                Audible = std::any_of(Stereo.begin(), Stereo.end(), [](float V) { return std::abs(V) > 0.0001f; });
            }
            Device->StopAll();
            if (!Audible) throw std::runtime_error("Silent audio clip: " + Id);
        }
        for (auto& [Id, Entry] : Clips) Entry.LastPlay.reset();
        const auto Count = Device->GetStats().VoicesPlayedTotal;
        Play("GISelect");
        Play("GISelect");
        Require(Device->GetStats().VoicesPlayedTotal == Count + 1, "Alias throttle failed");
        Device->StopAll();
        Radio("UnitReady");
        Radio("UnitReady");
        Radio("Building");
        Radio("LowPower");
        Radio("NuclearMissileLaunched");
        Require(Voice.IsValid() && Queue.size() == 3 && Queue.front().Priority == 3, "Announcer priorities failed");
        Pump(FClock::now() + 5s);
        Require(Queue.empty(), "Expired announcements survived");
        Radio("YouAreVictorious");
        Require(Voice.IsValid() && LastRadio.size() == 1 && Queue.empty(), "Victory interruption failed");
        Levels(true, 2, 3);
        Require(!Voice.IsValid() && Device->IsBusMuted(EAudioBus::Master) &&
                    std::abs(Device->GetBusVolume(EAudioBus::Voice) - .3f) < .001f,
                "Audio mute or speech volume failed");
        Levels(false, 7, 10);
        std::printf("PASS Maho Audio: %zu PCM clips, %zu aliases, %zu announcer events, priorities, mute and levels.\n",
                    Clips.size(), Aliases.size(), Broadcasts.size());
    }
};

FSoundBank::FSoundBank(const std::filesystem::path& Content, bool bHeadless) : Impl(std::make_unique<FImpl>())
{
    auto& Device = Impl->Device;
    Require(Device && !Device->IsInitialized(), "Expected a dedicated Maho Audio service");
    Impl->OwnsSession = Device->Initialize({.bHeadless = bHeadless, .bAllowNullFallback = true});
    if (bHeadless && !Impl->OwnsSession) throw std::runtime_error("Headless audio session unavailable");
    if (!Impl->OwnsSession || (!bHeadless && !Device->GetStats().bDeviceActive))
    {
        std::fputs("Maho Audio has no active output. Continuing without sound.\n", stderr);
        return;
    }
    Impl->Load(Content / "Effects");
    if (bHeadless) Impl->Verify();
}

FSoundBank::~FSoundBank() = default;

void FSoundBank::Play(std::string_view ID)
{
    if (Impl->Broadcasts.contains(ID)) Impl->Radio(ID);
    else Impl->Play(ID);
}

void FSoundBank::Update(const FCatalog& Data, const FScreen& Screen, const FView& View)
{
    Impl->Update(Data, Screen, View);
}
} // namespace Maho::Skirmish
