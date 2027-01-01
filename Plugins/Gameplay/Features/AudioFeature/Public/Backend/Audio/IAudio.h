// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Public interface contract for the `Audio` runtime mixing & playback plugin (`IAudioService`).
///
/// Architectural Guarantees (R0-1 / R0-3 / R1-1 / R1-2 / R1-4 / R1-9 / R1-10):
///   - Zero third-party or OS SDK includes in this public header; the default implementation
///     (`MahoAudio`) isolates `miniaudio` strictly inside its private translation unit.
///   - Multi-bus software mixer (`Master` / `BGM` / `Voice` / `SFX` / `UI`) with linear resampling,
///     per-voice volume/pitch/pan/looping/2D spatial attenuation, bus gain/mute, and concurrency
///     limits.
///   - Seamless `.masset` `AudioClip` ingestion (`CreateClipFromAsset`) plus direct PCM16 / Float32
///     clip creation (`CreateClipFromPcm16` / `CreateClipFromFloat32`).
///   - Supports both live hardware playback (`bHeadless = false`, auto-falling back to null mixer
///     when no audio output device exists) and deterministic headless rendering (`bHeadless = true`
///     + `MixFrames()` for CI/automated verification and offline capture).
///   - Build-time replaceable (`Maho::Audio` interface target; logical module `"Audio"`).
#pragma once

#include <Asset/IAsset.h>
#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace Maho
{

/// @brief Logical mixing buses routed into `Master`.
enum class EAudioBus : std::uint8_t
{
    Master = 0,
    BGM    = 1,
    Voice  = 2,
    SFX    = 3,
    UI     = 4,
    Count  = 5,
};

/// @brief Generation-checked handle to a resident PCM audio clip.
/// Clip and voice generations belong to the loaded service and survive device restarts.
/// Exhaustion refuses creation without replacing a live clip or stealing a voice.
struct FAudioClipHandle
{
    std::uint32_t Index      = 0u;
    std::uint64_t Generation = 0u;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0u; }
    [[nodiscard]] constexpr bool operator==(const FAudioClipHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAudioClipHandle&) const noexcept = default;
};

/// @brief Generation-checked handle to one active or paused playback voice.
struct FAudioVoiceHandle
{
    std::uint32_t Index      = 0u;
    std::uint64_t Generation = 0u;

    [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0u; }
    [[nodiscard]] constexpr bool operator==(const FAudioVoiceHandle&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAudioVoiceHandle&) const noexcept = default;
};

inline constexpr FAudioClipHandle  KInvalidAudioClip{};
inline constexpr FAudioVoiceHandle KInvalidAudioVoice{};

/// @brief Device & software mixer startup configuration.
struct FAudioDeviceDesc
{
    std::uint32_t SampleRate       = 48000u; ///< Output mix sample rate (Hz)
    std::uint16_t Channels         = 2u;     ///< Output channel count (`1` = mono, `2` = stereo)
    std::uint32_t MaxVoices        = 64u;    ///< Hard voice polyphony limit
    bool          bHeadless        = false;  ///< If true, skips opening an OS audio output device
    bool          bAllowNullFallback = true; ///< If OS device open fails, falls back to null mixer instead of failing
};

/// @brief Per-voice playback parameters.
struct FAudioPlayParams
{
    EAudioBus Bus          = EAudioBus::SFX;
    float     Volume       = 1.0f;  ///< Linear gain `[0, 4]`
    float     Pitch        = 1.0f;  ///< Playback speed ratio `[0.1, 4.0]`
    float     Pan          = 0.0f;  ///< Stereo pan `[-1 (left), +1 (right)]` when non-spatial
    bool      bLoop        = false;
    bool      bSpatial2D   = false; ///< Enables 2D distance attenuation & stereo pan relative to listener
    float     WorldX       = 0.0f;
    float     WorldY       = 0.0f;
    float     MinDistance  = 8.0f;  ///< Full volume inside this 2D world radius
    float     MaxDistance  = 64.0f; ///< Attenuates to silence at/beyond this radius
    std::uint8_t Priority  = 128u;  ///< Higher priority voices steal lower priority slots when full
};

/// @brief 2D audio listener transform (typically bound to the RTS camera focus).
struct FAudioListener2D
{
    float WorldX = 0.0f;
    float WorldY = 0.0f;
};

/// @brief Read-only audio runtime diagnostics.
struct FAudioStats
{
    std::uint32_t SampleRate          = 0u;
    std::uint16_t Channels            = 0u;
    std::uint32_t ClipCount           = 0u;
    std::uint32_t ActiveVoiceCount    = 0u; ///< Occupied slots, including paused voices.
    std::uint32_t MaxVoices           = 0u;
    std::uint64_t TotalMixedFrames    = 0u;
    std::uint64_t VoicesPlayedTotal   = 0u;
    std::uint64_t VoicesStolenTotal   = 0u;
    bool          bDeviceActive       = false;
    bool          bHeadless           = true;
    std::string   BackendName;
    std::uint64_t ResidentPcmBytes    = 0u; ///< PCM storage capacity held by the mixer, excluding metadata.
};

/// @brief Runtime Audio service (`Audio` logical module).
///
/// Threading & lifecycle contract:
///   - All public methods are thread-safe (protected internally against concurrent calls and the
///     OS audio render callback thread).
///   - Initialize and user Shutdown serialize device transitions and can block. Callers must
///     hold the service lease throughout. Shutdown invalidates handles. Without Runtime/Async,
///     use headless mode or allow null fallback. A hardware-only request then fails.
///   - Module RequestStop seals new mutations immediately. Already admitted work may finish.
///     The Runtime-owned retirement task closes hardware and drains callbacks before PollStop
///     reports Ready. User Shutdown is then a no-op and Initialize cannot reopen the device.
///   - Existing leases remain safe during stop. IsInitialized reports false, MixFrames returns
///     zero, and GetStats remains a snapshot (device closure may still be in progress).
class IAudioService
{
protected:
    virtual ~IAudioService() = default;

public:
    // ── Device Lifecycle ───────────────────────────────────────────────────────────────────────

    virtual bool Initialize(const FAudioDeviceDesc& Desc = {}) = 0;
    virtual void Shutdown() noexcept = 0;
    [[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

    // ── Clip Management ────────────────────────────────────────────────────────────────────────

    [[nodiscard]] virtual FAudioClipHandle CreateClipFromPcm16(
        std::span<const std::int16_t> InterleavedSamples,
        std::uint32_t SampleRate,
        std::uint16_t Channels,
        std::string_view DebugName = {}) = 0;

    [[nodiscard]] virtual FAudioClipHandle CreateClipFromFloat32(
        std::span<const float> InterleavedSamples,
        std::uint32_t SampleRate,
        std::uint16_t Channels,
        std::string_view DebugName = {}) = 0;

    /// @brief Creates a resident audio clip directly from a decoded `.masset` `AudioClip` asset.
    [[nodiscard]] virtual FAudioClipHandle CreateClipFromAsset(const IAssetObject& Asset) = 0;

    /// Destroying a live clip also stops every voice referencing it, including one-shots.
    /// A stale clip must never affect another registration.
    virtual bool DestroyClip(FAudioClipHandle Clip) noexcept = 0;
    [[nodiscard]] virtual bool IsClipValid(FAudioClipHandle Clip) const noexcept = 0;

    // ── Voice Playback Control ─────────────────────────────────────────────────────────────────

    [[nodiscard]] virtual FAudioVoiceHandle Play(FAudioClipHandle Clip,
        const FAudioPlayParams& Params = {}) = 0;

    virtual bool StopVoice(FAudioVoiceHandle Voice) noexcept = 0;
    virtual void StopBus(EAudioBus Bus) noexcept = 0;
    virtual void StopAll() noexcept = 0;

    virtual bool SetVoicePaused(FAudioVoiceHandle Voice, bool bPaused) noexcept = 0;
    virtual bool SetVoiceVolume(FAudioVoiceHandle Voice, float Volume) noexcept = 0;
    virtual bool SetVoicePitch(FAudioVoiceHandle Voice, float Pitch) noexcept = 0;
    virtual bool SetVoicePan(FAudioVoiceHandle Voice, float Pan) noexcept = 0;
    virtual bool SetVoicePosition2D(FAudioVoiceHandle Voice, float WorldX, float WorldY) noexcept = 0;
    /// False when paused by either voice or clip, stolen, stopped or fully consumed.
    /// A muted bus still advances playback. A non-looping voice releases its slot
    /// on the output frame that advances its cursor to or beyond the clip end.
    [[nodiscard]] virtual bool IsVoicePlaying(FAudioVoiceHandle Voice) const noexcept = 0;

    // ── Bus & Listener Control ─────────────────────────────────────────────────────────────────

    virtual void SetBusVolume(EAudioBus Bus, float Volume) noexcept = 0;
    [[nodiscard]] virtual float GetBusVolume(EAudioBus Bus) const noexcept = 0;

    virtual void SetBusMuted(EAudioBus Bus, bool bMuted) noexcept = 0;
    [[nodiscard]] virtual bool IsBusMuted(EAudioBus Bus) const noexcept = 0;

    virtual void SetListener2D(const FAudioListener2D& Listener) noexcept = 0;
    [[nodiscard]] virtual FAudioListener2D GetListener2D() const noexcept = 0;

    // ── Deterministic Headless / Capture Mixing ────────────────────────────────────────────────

    /// @brief Advances the software mixer by `FrameCount` output frames into `OutInterleavedFloat`.
    ///        Primary entry point for headless testing, deterministic CI verification, and offline mixdown.
    ///        `OutInterleavedFloat.size()` must be at least `FrameCount * Channels`.
    virtual std::uint32_t MixFrames(std::span<float> OutInterleavedFloat,
        std::uint32_t FrameCount) noexcept = 0;

    // ── Diagnostics ────────────────────────────────────────────────────────────────────────────

    [[nodiscard]] virtual FAudioStats GetStats() const = 0;

    /// Freeze or resume all voices of the listed registrations at one mixer boundary.
    /// Applies to future Play calls until changed or destroyed. Voice-local pauses
    /// remain independent. Frozen voices still count against the polyphony limit
    /// and can be stopped or stolen. Invalid handles, an unavailable device or an
    /// unsupported backend reject the entire batch. The span is borrowed for this call.
    [[nodiscard]] virtual bool SetClipsPaused(std::span<const FAudioClipHandle>, bool) noexcept
    {
        return false;
    }
};

/// @brief Acquires a scoped lease to `IAudioService` (empty when `Audio` is not installed or stopping).
[[nodiscard]] inline TServiceLease<IAudioService> GetAudioService(
    const FServiceRegistry& Services = GetServiceRegistry())
{
    return Services.Acquire<IAudioService>();
}

} // namespace Maho
