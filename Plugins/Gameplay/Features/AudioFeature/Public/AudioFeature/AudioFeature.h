// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Audio/IAudio.h>
#include <AudioComponent/AudioComponents.h>
#include <GameplayFramework/IGameplayFeature.h>
#include <GameplayFramework/ComponentObservation.h>

#include <array>
#include <unordered_map>

namespace Maho
{

/// An immediate action. Spatial offsets are relative to the listener at emission.
/// The clip registration determines the bus. The device owns the resulting voice.
struct FAudioOneShot
{
    FAssetGuid Clip{};
    float Volume = 1.0f;
    float Pitch = 1.0f;
    float Pan = 0.0f;
    std::uint8_t Priority = 128;
    bool bSpatial2D = false;
    float OffsetX = 0;
    float OffsetY = 0;
    float MinDistance = 8.0f;
    float MaxDistance = 64.0f;
};

enum class EAudioOneShotResult : std::uint8_t
{
    Accepted,
    Unavailable,
    UnknownClip,
    InvalidParameters,
    Denied
};

/// World-local playback on a host-owned audio device. Initialize the device before attaching
/// any world and leave it running until all worlds detach. Use only on the gameplay driver.
/// Non-spatial voices work in any world. Spatial ECS sources require 2D poses
/// and one listener. One-shots take a listener-relative offset directly.
/// The global listener is never changed. Clip registrations last through this attachment.
class FAudioFeature final : public IGameplayFeature
{
public:
    FAudioFeature() = default;
    FAudioFeature(const FAudioFeature&) = delete;
    FAudioFeature& operator=(const FAudioFeature&) = delete;

    std::string_view GetName() const noexcept override { return "Audio"; }
    std::int32_t GetOrder() const noexcept override { return 30; }
    std::span<const FGameplayPrerequisite> GetPrerequisites() const noexcept override;
    const void* GetExclusiveKey() const noexcept override { return TypeToken<FAudioFeature>(); }

    bool OnAttach(const FGameplayContext& Context) override;
    void OnTick(const FGameplayTickContext& Context) override;
    void OnDetach(const FGameplayContext& Context) noexcept override;

    /// Registration copies decoded data into the backend. An invalid or duplicate key is rejected.
    // Invalid input and failed registration return false. Backend exceptions propagate to the driver.
    [[nodiscard]] bool RegisterPcm16(FAssetGuid Key, std::span<const std::int16_t> Samples,
        std::uint32_t SampleRate, std::uint16_t Channels, EAudioBus Bus = EAudioBus::SFX);
    [[nodiscard]] bool RegisterClip(const IAssetObject& Asset, EAudioBus Bus = EAudioBus::SFX);
    [[nodiscard]] bool UnregisterClip(FAssetGuid Key) noexcept;

    /// Driver only. Pause this world's registrations, including new actions
    /// and clips registered later. Master is an independent world-wide pause.
    /// Returns false without changing the request if the batch cannot be applied.
    [[nodiscard]] bool SetBusPaused(EAudioBus Bus, bool bPaused) noexcept;
    /// Effective pause in this world, including Master. Does not query the device mute.
    [[nodiscard]] bool IsBusPaused(EAudioBus Bus) const noexcept;

    /// Each driver call makes at most one ordered attempt, even for identical actions.
    /// Accepted voices can finish or be stolen. A later tick failure cannot undo playback.
    /// Backend exceptions propagate. Never automatically retry an ambiguous attempt.
    [[nodiscard]] EAudioOneShotResult PlayOneShot(const FAudioOneShot& Action);

    [[nodiscard]] bool IsPlaying(FEntity Entity) const noexcept;
    /// Backend voice limits may deny playback. Denied or completed requests never replay implicitly.
    [[nodiscard]] std::uint64_t GetDeniedPlayCount() const noexcept { return Denied; }

private:
    struct FClip
    {
        FAudioClipHandle Handle{};
        EAudioBus Bus{};
    };
    struct FPlayback
    {
        FAudioSourceComponent Source{};
        FAudioVoiceHandle Voice{};
        float X = 0;
        float Y = 0;
    };

    bool AdoptClip(FAssetGuid Key, FAudioClipHandle Handle, EAudioBus Bus) noexcept;
    void Retire(FEntity Entity) noexcept;
    bool Apply(FEntity Entity, const FAudioSourceComponent& Source, const FAudioListener2D* Listener,
        const FAudioListener2D& DeviceOrigin);

    TServiceLease<IAudioService> Device;
    IECSRegistry* Registry = nullptr;
    std::unordered_map<FAssetGuid, FClip, FAssetGuidHasher> Clips;
    std::array<bool, static_cast<std::size_t>(EAudioBus::Count)> BusPaused{};
    std::unordered_map<FEntity, FPlayback, FEntityHasher> Playback;
    std::uint64_t Denied = 0;
    FComponentObservation Sources;
    FAudioListener2D LastDeviceOrigin{};
    bool HadListener = false;
    bool bWorld2D = false;
};

} // namespace Maho
