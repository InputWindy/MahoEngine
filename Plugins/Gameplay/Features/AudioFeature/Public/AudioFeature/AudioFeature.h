// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Audio/IAudio.h>
#include <AudioComponent/AudioComponents.h>
#include <GameplayFramework/IGameplayFeature.h>

#include <unordered_map>

namespace Maho
{

/// World-local playback on a host-owned audio device. Initialize the device before attaching
/// any world and leave it running until all worlds detach. Use only on the gameplay driver.
/// Non-spatial voices work in any world. Spatial voices require 2D poses and one listener.
/// The global listener is never changed. Clip registrations last through this attachment.
class FAudioFeature final : public IGameplayFeature
{
public:
    FAudioFeature() = default;
    FAudioFeature(const FAudioFeature&) = delete;
    FAudioFeature& operator=(const FAudioFeature&) = delete;

    std::string_view GetName() const noexcept override { return "Audio"; }
    std::int32_t GetOrder() const noexcept override { return 30; }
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

    void Retire(FEntity Entity) noexcept;
    bool Apply(FEntity Entity, const FAudioSourceComponent& Source, const FAudioListener2D* Listener,
        const FAudioListener2D& DeviceOrigin);

    TServiceLease<IAudioService> Device;
    IECSRegistry* Registry = nullptr;
    std::unordered_map<FAssetGuid, FClip, FAssetGuidHasher> Clips;
    std::unordered_map<FEntity, FPlayback, FEntityHasher> Playback;
    std::uint64_t Denied = 0;
    bool bWorld2D = false;
};

} // namespace Maho
