// Copyright (c) 2026 Maho Engine contributors.
#include <AudioFeature/AudioFeature.h>
#include <SceneComponent/SceneComponents.h>

#include <cmath>
#include <utility>
#include <vector>

namespace Maho
{
template <ESpaceDimType> class TSceneFeature;

std::span<const FGameplayPrerequisite> FAudioFeature::GetPrerequisites() const noexcept
{
    static const FGameplayPrerequisite Inputs[] = {{TypeToken<TSceneFeature<ESpaceDimType::Space2D>>(), false}};
    return Inputs;
}

namespace
{
template <typename T>
bool ValidSettings(const T& S) noexcept
{
    return S.Volume >= 0 && S.Volume <= 4 && S.Pitch >= 0.1f && S.Pitch <= 4
        && S.Pan >= -1 && S.Pan <= 1
        && (!S.bSpatial2D || (S.MinDistance >= 0.01f && S.MinDistance + 0.01f <= S.MaxDistance
            && S.MaxDistance <= 100000));
}

template <typename T>
FAudioPlayParams PlayParams(const T& Source, EAudioBus Bus, bool Loop, float X, float Y) noexcept
{
    FAudioPlayParams Params{};
    Params.Bus = Bus;
    Params.Volume = Source.Volume;
    Params.Pitch = Source.Pitch;
    Params.Pan = Source.Pan;
    Params.bLoop = Loop;
    Params.bSpatial2D = Source.bSpatial2D;
    Params.WorldX = X;
    Params.WorldY = Y;
    Params.MinDistance = Source.MinDistance;
    Params.MaxDistance = Source.MaxDistance;
    Params.Priority = Source.Priority;
    return Params;
}

bool SameRequest(const FAudioSourceComponent& A, const FAudioSourceComponent& B) noexcept
{
    return A.Clip == B.Clip && A.Request == B.Request && A.bLoop == B.bLoop
        && A.bSpatial2D == B.bSpatial2D && A.Priority == B.Priority
        && (!A.bSpatial2D || (A.MinDistance == B.MinDistance && A.MaxDistance == B.MaxDistance));
}
} // namespace

bool FAudioFeature::OnAttach(const FGameplayContext& Context)
{
    if (Registry || !Context.Registry || !Context.Services) { return false; }
    auto Audio = Context.Services->Acquire<IAudioService>();
    const bool Is2D = Context.Dimension == ESpaceDimType::Space2D;
    if (!Audio || !Audio->IsInitialized()
        || !Context.Registry->RegisterComponent<FAudioSourceComponent>()
        || !Context.Registry->RegisterComponent<FAudioListenerComponent>()
        || (Is2D && !Context.Registry->RegisterComponent<FWorldTransform2DComponent>()))
    {
        return false;
    }
    Registry = Context.Registry;
    Device = std::move(Audio);
    bWorld2D = Is2D;
    Denied = 0;
    return true;
}

void FAudioFeature::OnDetach(const FGameplayContext& Context) noexcept
{
    if (!Registry || Context.Registry != Registry) { return; }
    for (const auto& Entry : Playback)
    {
        if (Entry.second.Voice.IsValid()) { (void)Device->StopVoice(Entry.second.Voice); }
    }
    Playback.clear();
    for (const auto& Entry : Clips) { (void)Device->DestroyClip(Entry.second.Handle); }
    Clips.clear();
    BusPaused.fill(false);
    Sources = {};
    HadListener = false;
    Device.Reset();
    Registry = nullptr;
}

bool FAudioFeature::RegisterPcm16(FAssetGuid Key, std::span<const std::int16_t> Samples,
    std::uint32_t SampleRate, std::uint16_t Channels, EAudioBus Bus)
{
    if (!Device || !Key.IsValid() || Bus >= EAudioBus::Count || Clips.contains(Key)) { return false; }
    return AdoptClip(Key, Device->CreateClipFromPcm16(Samples, SampleRate, Channels), Bus);
}

bool FAudioFeature::RegisterClip(const IAssetObject& Asset, EAudioBus Bus)
{
    const auto Key = Asset.GetGuid();
    if (!Device || !Key.IsValid() || Bus >= EAudioBus::Count || Clips.contains(Key)) { return false; }
    return AdoptClip(Key, Device->CreateClipFromAsset(Asset), Bus);
}

bool FAudioFeature::AdoptClip(FAssetGuid Key, FAudioClipHandle Handle, EAudioBus Bus) noexcept
{
    if (!Handle.IsValid()) { return false; }
    // No Play can target a new registration until its pause is installed.
    if (!IsBusPaused(Bus) || Device->SetClipsPaused({&Handle, 1}, true))
    {
        try { if (Clips.emplace(Key, FClip{Handle, Bus}).second) { return true; } }
        catch (...) {}
    }
    (void)Device->DestroyClip(Handle);
    return false;
}

bool FAudioFeature::IsBusPaused(EAudioBus Bus) const noexcept
{
    return Bus < EAudioBus::Count && (BusPaused[static_cast<std::size_t>(EAudioBus::Master)]
        || BusPaused[static_cast<std::size_t>(Bus)]);
}

bool FAudioFeature::SetBusPaused(EAudioBus Bus, bool bPaused) noexcept
{
    if (!Device || !Device->IsInitialized() || Bus >= EAudioBus::Count) { return false; }
    auto& Requested = BusPaused[static_cast<std::size_t>(Bus)];
    if (Requested == bPaused) { return true; }
    std::vector<FAudioClipHandle> Batch;
    try
    {
        for (const auto& Entry : Clips)
        {
            const auto& Clip = Entry.second;
            if (Bus != EAudioBus::Master && Clip.Bus != Bus) { continue; }
            // A second pause still covers this clip after an individual release.
            const bool OtherPause = Bus == EAudioBus::Master
                ? Clip.Bus != Bus && BusPaused[static_cast<std::size_t>(Clip.Bus)]
                : IsBusPaused(EAudioBus::Master);
            if (!OtherPause) { Batch.push_back(Clip.Handle); }
        }
    }
    catch (...) { return false; }
    if (!Device->SetClipsPaused(Batch, bPaused)) { return false; }
    Requested = bPaused;
    return true;
}

bool FAudioFeature::UnregisterClip(FAssetGuid Key) noexcept
{
    const auto It = Clips.find(Key);
    if (It == Clips.end()) { return false; }
    Sources = {};
    for (auto Voice = Playback.begin(); Voice != Playback.end(); )
    {
        if (Voice->second.Source.Clip == Key)
        {
            const auto Entity = Voice++->first;
            Retire(Entity);
        }
        else { ++Voice; }
    }
    if (!Device->DestroyClip(It->second.Handle)) { return false; }
    Clips.erase(It);
    return true;
}

EAudioOneShotResult FAudioFeature::PlayOneShot(const FAudioOneShot& Action)
{
    using EResult = EAudioOneShotResult;
    if (!Device || !Device->IsInitialized()) { return EResult::Unavailable; }
    if (!ValidSettings(Action) || (Action.bSpatial2D && !bWorld2D)) { return EResult::InvalidParameters; }
    const auto It = Clips.find(Action.Clip);
    if (It == Clips.end()) { return EResult::UnknownClip; }
    float X = 0;
    float Y = 0;
    if (Action.bSpatial2D)
    {
        const auto Listener = Device->GetListener2D();
        X = Listener.WorldX + Action.OffsetX;
        Y = Listener.WorldY + Action.OffsetY;
        if (!std::isfinite(X) || !std::isfinite(Y)) { return EResult::InvalidParameters; }
    }
    if (Device->Play(It->second.Handle, PlayParams(Action, It->second.Bus, false, X, Y)).IsValid())
    {
        return EResult::Accepted;
    }
    ++Denied;
    return EResult::Denied;
}

bool FAudioFeature::IsPlaying(FEntity Entity) const noexcept
{
    const auto It = Playback.find(Entity);
    return It != Playback.end() && It->second.Voice.IsValid() && Device->IsVoicePlaying(It->second.Voice);
}

void FAudioFeature::Retire(FEntity Entity) noexcept
{
    const auto It = Playback.find(Entity);
    if (It == Playback.end()) { return; }
    if (It->second.Voice.IsValid()) { (void)Device->StopVoice(It->second.Voice); }
    Playback.erase(It);
}

bool FAudioFeature::Apply(FEntity Entity, const FAudioSourceComponent& Source,
    const FAudioListener2D* Listener, const FAudioListener2D& DeviceOrigin)
{
    if (!ValidSettings(Source)) { return false; }
    float X = 0;
    float Y = 0;
    if (Source.bSpatial2D)
    {
        if (!Listener || !bWorld2D) { return false; }
        const auto* Pose = Registry->GetComponentConst<FWorldTransform2DComponent>(Entity);
        if (!Pose) { return false; }
        // Translate into the shared mixer's listener space without moving other worlds' voices.
        X = Pose->RelativePosition.X - Listener->WorldX + DeviceOrigin.WorldX;
        Y = Pose->RelativePosition.Y - Listener->WorldY + DeviceOrigin.WorldY;
        if (!std::isfinite(X) || !std::isfinite(Y)) { return false; }
    }

    auto It = Playback.find(Entity);
    if (It == Playback.end())
    {
        const auto Clip = Clips.find(Source.Clip);
        if (Clip == Clips.end() || !Device->IsClipValid(Clip->second.Handle)) { return false; }
        auto& Record = Playback[Entity];
        const auto Params = PlayParams(Source, Clip->second.Bus, Source.bLoop, X, Y);
        Record = {Source, Device->Play(Clip->second.Handle, Params), X, Y};
        if (!Record.Voice.IsValid()) { ++Denied; }
        return true;
    }

    auto& Record = It->second;
    const auto Handle = Record.Voice;
    if (!Handle.IsValid()) { return true; }
    const auto& Last = Record.Source;
    if (Source.Volume == Last.Volume && Source.Pitch == Last.Pitch && Source.Pan == Last.Pan
        && Record.X == X && Record.Y == Y) { return true; }
    if ((Source.Volume != Last.Volume && !Device->SetVoiceVolume(Handle, Source.Volume))
        || (Source.Pitch != Last.Pitch && !Device->SetVoicePitch(Handle, Source.Pitch))
        || (Source.Pan != Last.Pan && !Device->SetVoicePan(Handle, Source.Pan))
        || ((Record.X != X || Record.Y != Y) && !Device->SetVoicePosition2D(Handle, X, Y)))
    {
        // The mixer may finish or steal the voice between two driver calls.
        if (Device->IsVoicePlaying(Handle)) { return false; }
        Record.Voice = {};
    }
    Record.Source = Source;
    Record.X = X;
    Record.Y = Y;
    return true;
}

void FAudioFeature::OnTick(const FGameplayTickContext& Context)
{
    if (!Registry || Context.Registry != Registry || !Device->IsInitialized()
        || !(bWorld2D
            ? Context.Synchronize<FAudioSourceComponent, FAudioListenerComponent, FWorldTransform2DComponent>()
            : Context.Synchronize<FAudioSourceComponent, FAudioListenerComponent>()))
    {
        Context.Fail();
        return;
    }

    // Only binding and spatial parameters are cached. The device advances
    // independently, and IsPlaying always reads its live voice state.
    const auto DeviceOrigin = bWorld2D ? Device->GetListener2D() : FAudioListener2D{};
    if ((!HadListener || (LastDeviceOrigin.WorldX == DeviceOrigin.WorldX && LastDeviceOrigin.WorldY == DeviceOrigin.WorldY))
        && !Sources.Changed<FAudioSourceComponent, FAudioListenerComponent>(*Registry)
        && (!bWorld2D || !Sources.Changed<FWorldTransform2DComponent>(*Registry)))
    {
        Sources.Commit(*Registry);
        return;
    }
    // Compare tick-boundary state before allocating voices. Same-tick replay is explicit
    // via Request, so unrelated lifecycle event volume cannot change playback semantics.
    for (auto It = Playback.begin(); It != Playback.end(); )
    {
        const auto Entity = It->first;
        const auto* Source = Registry->GetComponentConst<FAudioSourceComponent>(Entity);
        const bool Stop = !Source || !Source->bPlay || !SameRequest(It->second.Source, *Source)
            || !Registry->IsPartitionGroupActive(Registry->GetEntityPartitionGroup(Entity));
        ++It;
        if (Stop) { Retire(Entity); }
    }

    FAudioListener2D Listener{};
    bool HasListener = false;
    bool Ok = true;
    const auto& Reg = std::as_const(*Registry);
    Reg.Query().ForEach([&](FEntity E, const FAudioListenerComponent& L)
    {
        if (!L.bEnabled) { return; }
        const auto* Pose = bWorld2D ? Reg.GetComponentConst<FWorldTransform2DComponent>(E) : nullptr;
        if (!Pose || HasListener || !Pose->RelativePosition.IsFinite()) { Ok = false; return; }
        Listener = {Pose->RelativePosition.X, Pose->RelativePosition.Y};
        HasListener = true;
    });
    if (!Ok) { Context.Fail(); return; }
    Reg.Query().ForEach([&](FEntity E, const FAudioSourceComponent& S)
    {
        if (Ok && S.bPlay) { Ok = Apply(E, S, HasListener ? &Listener : nullptr, DeviceOrigin); }
    });
    if (!Ok) { Context.Fail(); return; }
    HadListener = HasListener;
    LastDeviceOrigin = DeviceOrigin;
    Sources.Commit(*Registry);
}

} // namespace Maho
