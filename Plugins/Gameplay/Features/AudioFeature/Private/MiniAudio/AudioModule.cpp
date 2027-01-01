// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief `MahoAudio` default runtime audio plugin (`IAudioService`).
///
/// Design & Isolation (R0-1 / R0-3 / R1-9 / R1-10):
///   - `miniaudio.h` (MIT-0) is compiled exclusively inside this private TU as the cross-platform
///     OS audio device output backend (WASAPI / CoreAudio / PulseAudio / ALSA / AAudio).
///   - Built-in multi-bus software mixer (`Master`, `BGM`, `Voice`, `SFX`, `UI`) handles linear
///     resampling, volume/pitch/pan, 2D spatial attenuation, priority-based voice stealing, and
///     deterministic headless rendering (`MixFrames`).
///   - A live device always has a retirement task admitted on its Runtime server before it
///     opens. Stop only seals admission and wakes the task. Poll never takes a device or mixer lock.
#include <Asset/AssetFormat.h>
#include <Audio/IAudio.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Runtime/Async/ThreadedServer.h>

#if defined(_MSC_VER)
#   pragma warning(push, 0)
#elif defined(__clang__) || defined(__GNUC__)
#   pragma GCC diagnostic push
#   pragma GCC diagnostic ignored "-Weverything"
#endif

#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>

#if defined(_MSC_VER)
#   pragma warning(pop)
#elif defined(__clang__) || defined(__GNUC__)
#   pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{

constexpr std::size_t KBusCount = static_cast<std::size_t>(Maho::EAudioBus::Count);

constexpr std::uint64_t NextGeneration(std::uint64_t Last) noexcept
{
    return Last == UINT64_MAX ? 0 : Last + 1;
}

static_assert(NextGeneration(UINT32_MAX) == (UINT64_C(1) << 32));
static_assert(NextGeneration(UINT64_MAX - 1) == UINT64_MAX && NextGeneration(UINT64_MAX) == 0);

[[nodiscard]] constexpr std::size_t ToBusIndex(Maho::EAudioBus Bus) noexcept
{
    const std::size_t Idx = static_cast<std::size_t>(Bus);
    return (Idx < KBusCount) ? Idx : static_cast<std::size_t>(Maho::EAudioBus::SFX);
}

[[nodiscard]] float ClampFinite(float Value, float MinVal, float MaxVal, float Fallback) noexcept
{
    if (!std::isfinite(Value)) { return Fallback; }
    return std::clamp(Value, MinVal, MaxVal);
}

void LogAudio(Maho::FServiceRegistry* Services, Maho::ELogLevel Level, std::string_view Message) noexcept
{
#if MAHO_WITH_LOGGING
    if (Services == nullptr) { return; }
    try
    {
        if (auto Log = Services->Acquire<Maho::ILog>())
        {
            Log->LogRaw(Level, "Audio", Message);
        }
    }
    catch (...) {}
#else
    (void)Services;
    (void)Level;
    (void)Message;
#endif
}

struct FAudioClipRecord
{
    std::uint64_t      Generation = 0u;
    bool               bAlive     = false;
    bool               bPaused    = false;
    std::uint32_t      SampleRate = 48000u;
    std::uint16_t      Channels   = 1u;
    std::uint64_t      FrameCount = 0u;
    std::string        DebugName;
    std::vector<float> Samples; ///< Interleaved float32 PCM (`FrameCount * Channels`)
};

struct FAudioVoiceRecord
{
    std::uint64_t          Generation    = 0u;
    bool                   bActive       = false;
    bool                   bPaused       = false;
    Maho::FAudioClipHandle Clip{};
    Maho::EAudioBus        Bus           = Maho::EAudioBus::SFX;
    float                  Volume        = 1.0f;
    float                  Pitch         = 1.0f;
    float                  Pan           = 0.0f;
    bool                   bLoop         = false;
    bool                   bSpatial2D    = false;
    float                  WorldX        = 0.0f;
    float                  WorldY        = 0.0f;
    float                  MinDistance   = 8.0f;
    float                  MaxDistance   = 64.0f;
    std::uint8_t           Priority      = 128u;
    double                 FrameCursor   = 0.0;
};

class FAudioServiceImpl final : public Maho::IAudioService
{
public:
    void SetServiceRegistry(Maho::FServiceRegistry* InServices) noexcept
    {
        Services = InServices;
    }

    void MarkStopping() noexcept
    {
        if (!bStopping.exchange(true)) { bStopping.notify_one(); }
    }

    [[nodiscard]] bool IsDrained() const noexcept
    {
        // The opener announces itself before checking the stop flag. Once
        // stopped, no later opener can post a task after this observes idle.
        return !bOpening.load() && Retirement.IsIdle();
    }

    bool Initialize(const Maho::FAudioDeviceDesc& Desc) override
    {
        if (bStopping.load()) { return false; }
        std::lock_guard DeviceLock(DeviceMutex);
        bOpening.store(true);
        struct FEndOpen
        {
            std::atomic<bool>& Opening;
            ~FEndOpen() { Opening.store(false); }
        } EndOpen{bOpening};
        if (bStopping.load()) { return false; }

        CloseDevice();
        const bool UseDevice = !Desc.bHeadless && ArmRetirement();
        if (bStopping.load() || (!UseDevice && !Desc.bHeadless && !Desc.bAllowNullFallback))
        {
            return false;
        }

        const std::uint32_t OutRate     = (Desc.SampleRate >= 8000u && Desc.SampleRate <= 192000u) ? Desc.SampleRate : 48000u;
        const std::uint16_t OutChannels = (Desc.Channels == 1u || Desc.Channels == 2u) ? Desc.Channels : 2u;
        const std::uint32_t MaxV        = std::clamp(Desc.MaxVoices, 1u, 512u);

        {
            std::lock_guard<std::mutex> Lock(Mutex);
            SampleRate        = OutRate;
            Channels          = OutChannels;
            MaxVoices         = MaxV;
            bHeadless         = !UseDevice;
            bDeviceActive     = false;
            BackendName       = Desc.bHeadless ? "Null" : "NullFallback";
            TotalMixedFrames  = 0u;
            VoicesPlayedTotal = 0u;
            VoicesStolenTotal = 0u;
            Listener          = {};
            BusVolumes.fill(1.0f);
            BusMuted.fill(false);

            Clips.clear();
            Voices.clear();
            Voices.resize(MaxVoices);
        }

        if (UseDevice && !bStopping.load())
        {
            ma_device_config Config = ma_device_config_init(ma_device_type_playback);
            Config.playback.format   = ma_format_f32;
            Config.playback.channels = OutChannels;
            Config.sampleRate        = OutRate;
            Config.dataCallback      = &FAudioServiceImpl::OnAudioCallback;
            Config.pUserData         = this;

            const ma_result InitRes = ma_device_init(nullptr, &Config, &Device);
            if (InitRes == MA_SUCCESS)
            {
                bHasMaDevice = true;
                if (bStopping.load()) { return false; } // Retirement owns the initialized device.
                const ma_result StartRes = ma_device_start(&Device);
                if (StartRes == MA_SUCCESS)
                {
                    std::lock_guard<std::mutex> Lock(Mutex);
                    bDeviceActive = true;
                    bHeadless     = false;
                    BackendName   = ma_get_backend_name(Device.pContext->backend);
                }
                else
                {
                    ma_device_uninit(&Device);
                    bHasMaDevice = false;
                    if (!Desc.bAllowNullFallback)
                    {
                        LogAudio(Services, Maho::ELogLevel::Error,
                            "miniaudio device failed to start and null fallback is disabled");
                        return false;
                    }
                    LogAudio(Services, Maho::ELogLevel::Warn,
                        "miniaudio device start failed; falling back to headless null mixer");
                    std::lock_guard<std::mutex> Lock(Mutex);
                    bHeadless   = true;
                    BackendName = "NullFallback";
                }
            }
            else
            {
                if (!Desc.bAllowNullFallback)
                {
                    LogAudio(Services, Maho::ELogLevel::Error,
                        "miniaudio device failed to initialize and null fallback is disabled");
                    return false;
                }
                LogAudio(Services, Maho::ELogLevel::Warn,
                    "No hardware audio device available; falling back to headless null mixer");
                std::lock_guard<std::mutex> Lock(Mutex);
                bHeadless   = true;
                BackendName = "NullFallback";
            }
        }

        bInitialized.store(true, std::memory_order_release);
        return !bStopping.load();
    }

    void Shutdown() noexcept override
    {
        if (bStopping.load()) { return; }
        std::lock_guard DeviceLock(DeviceMutex);
        if (!bStopping.load()) { CloseDevice(); }
    }

private:
    // Called only under DeviceMutex. No device or callback may exist unless
    // this task is already admitted. Async may close posts immediately after
    // RequestStop. A bare Core host can still use the synchronous null mixer.
    bool ArmRetirement() noexcept
    {
        if (Retirement.IsRunning()) { return true; }
        try
        {
            // ThreadedServer resolves the process runtime. A separate Core registry
            // must never charge this module's work to an unrelated engine instance.
            auto Local = Services->Acquire<Maho::IAsyncRuntime>();
            if (!Local) { return false; }
            auto Global = Maho::GetService<Maho::IAsyncRuntime>();
            if (!Global || &*Local != &*Global || !Retirement.Initialize()) { return false; }
            if (Retirement.TryPost([this]() noexcept {
                bStopping.wait(false);
                std::lock_guard DeviceLock(DeviceMutex);
                CloseDevice();
            })) { return true; }
        }
        catch (...) {} // Thread creation / task allocation failed before device open.
        Retirement.Shutdown();
        return false;
    }

    void CloseDevice() noexcept
    {
        bInitialized.store(false, std::memory_order_release);
        // Never join an OS callback with the mixer locked.
        if (bHasMaDevice)
        {
            ma_device_stop(&Device);
            ma_device_uninit(&Device);
            bHasMaDevice = false;
        }

        std::lock_guard<std::mutex> Lock(Mutex);
        bDeviceActive = false;
        Clips.clear();
        Voices.clear();
        BackendName = "Uninitialized";
    }

public:
    [[nodiscard]] bool IsInitialized() const noexcept override
    {
        return bInitialized.load(std::memory_order_acquire) && !bStopping.load();
    }

    [[nodiscard]] Maho::FAudioClipHandle CreateClipFromPcm16(
        std::span<const std::int16_t> InterleavedSamples,
        std::uint32_t InSampleRate,
        std::uint16_t InChannels,
        std::string_view DebugName) override
    {
        if (!IsInitialized()) { return Maho::KInvalidAudioClip; }
        if (InterleavedSamples.empty() || InSampleRate == 0u || (InChannels != 1u && InChannels != 2u))
        {
            return Maho::KInvalidAudioClip;
        }
        if ((InterleavedSamples.size() % InChannels) != 0u)
        {
            return Maho::KInvalidAudioClip;
        }

        std::vector<float> FloatPcm(InterleavedSamples.size());
        constexpr float KScale = 1.0f / 32768.0f;
        for (std::size_t I = 0; I < InterleavedSamples.size(); ++I)
        {
            FloatPcm[I] = static_cast<float>(InterleavedSamples[I]) * KScale;
        }

        return InsertClip(std::move(FloatPcm), InSampleRate, InChannels, DebugName);
    }

    [[nodiscard]] Maho::FAudioClipHandle CreateClipFromFloat32(
        std::span<const float> InterleavedSamples,
        std::uint32_t InSampleRate,
        std::uint16_t InChannels,
        std::string_view DebugName) override
    {
        if (!IsInitialized()) { return Maho::KInvalidAudioClip; }
        if (InterleavedSamples.empty() || InSampleRate == 0u || (InChannels != 1u && InChannels != 2u))
        {
            return Maho::KInvalidAudioClip;
        }
        if ((InterleavedSamples.size() % InChannels) != 0u)
        {
            return Maho::KInvalidAudioClip;
        }

        std::vector<float> FloatPcm(InterleavedSamples.begin(), InterleavedSamples.end());
        return InsertClip(std::move(FloatPcm), InSampleRate, InChannels, DebugName);
    }

    [[nodiscard]] Maho::FAudioClipHandle CreateClipFromAsset(const Maho::IAssetObject& Asset) override
    {
        if (!IsInitialized()) { return Maho::KInvalidAudioClip; }
        if (Asset.GetAssetType() != Maho::EAssetType::AudioClip)
        {
            return Maho::KInvalidAudioClip;
        }

        const Maho::FAssetChunkData* MetaChunk = Asset.FindChunk(Maho::EAssetChunkKind::Metadata, 0u);
        if (MetaChunk == nullptr || MetaChunk->Bytes.empty())
        {
            return Maho::KInvalidAudioClip;
        }

        Maho::FAudioClipMeta Meta{};
        if (!Maho::DeserializeAudioMeta(MetaChunk->Bytes, Meta))
        {
            return Maho::KInvalidAudioClip;
        }
        if (Meta.SampleRate == 0u || (Meta.Channels != 1u && Meta.Channels != 2u) || Meta.PageCount == 0u)
        {
            return Maho::KInvalidAudioClip;
        }

        std::vector<float> Samples;
        Samples.reserve(static_cast<std::size_t>(Meta.TotalFrames) * Meta.Channels);

        for (std::uint32_t Page = 0u; Page < Meta.PageCount; ++Page)
        {
            const Maho::FAssetChunkData* PageChunk = Asset.FindChunk(
                Maho::EAssetChunkKind::AudioPcm, static_cast<std::uint16_t>(Page));
            if (PageChunk == nullptr || PageChunk->Bytes.empty())
            {
                return Maho::KInvalidAudioClip;
            }

            if (Meta.Format == Maho::EAssetAudioFormat::PCM16)
            {
                if ((PageChunk->Bytes.size() % sizeof(std::int16_t)) != 0u)
                {
                    return Maho::KInvalidAudioClip;
                }
                const std::size_t SampleCount = PageChunk->Bytes.size() / sizeof(std::int16_t);
                const std::size_t OldSize     = Samples.size();
                Samples.resize(OldSize + SampleCount);
                constexpr float KScale = 1.0f / 32768.0f;
                for (std::size_t I = 0; I < SampleCount; ++I)
                {
                    std::int16_t S16 = 0;
                    std::memcpy(&S16, PageChunk->Bytes.data() + I * sizeof(std::int16_t), sizeof(std::int16_t));
                    Samples[OldSize + I] = static_cast<float>(S16) * KScale;
                }
            }
            else if (Meta.Format == Maho::EAssetAudioFormat::PCMFloat32)
            {
                if ((PageChunk->Bytes.size() % sizeof(float)) != 0u)
                {
                    return Maho::KInvalidAudioClip;
                }
                const std::size_t SampleCount = PageChunk->Bytes.size() / sizeof(float);
                const std::size_t OldSize     = Samples.size();
                Samples.resize(OldSize + SampleCount);
                std::memcpy(Samples.data() + OldSize, PageChunk->Bytes.data(), PageChunk->Bytes.size());
            }
            else
            {
                return Maho::KInvalidAudioClip;
            }
        }

        return InsertClip(std::move(Samples), Meta.SampleRate, Meta.Channels,
            Asset.GetHeader().VirtualPath);
    }

    bool DestroyClip(Maho::FAudioClipHandle Clip) noexcept override
    {
        if (!IsInitialized() || !Clip.IsValid()) { return false; }
        // Free the allocation after releasing the callback lock. clear()
        // would pin the largest PCM block in every retired slot.
        FAudioClipRecord Retired;
        std::lock_guard<std::mutex> Lock(Mutex);
        if (!IsInitialized() || Clip.Index >= Clips.size()) { return false; }
        FAudioClipRecord& Rec = Clips[Clip.Index];
        if (!Rec.bAlive || Rec.Generation != Clip.Generation) { return false; }

        // Stop any active voices referencing this clip.
        for (FAudioVoiceRecord& V : Voices)
        {
            if (V.bActive && V.Clip == Clip)
            {
                V.bActive = false;
                V.bPaused = false;
                V.Clip    = Maho::KInvalidAudioClip;
            }
        }

        std::swap(Rec, Retired);
        return true;
    }

    [[nodiscard]] bool IsClipValid(Maho::FAudioClipHandle Clip) const noexcept override
    {
        if (!IsInitialized() || !Clip.IsValid()) { return false; }
        std::lock_guard<std::mutex> Lock(Mutex);
        if (!IsInitialized() || Clip.Index >= Clips.size()) { return false; }
        return Clips[Clip.Index].bAlive && Clips[Clip.Index].Generation == Clip.Generation;
    }

    bool SetClipsPaused(std::span<const Maho::FAudioClipHandle> Batch, bool bPaused) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        if (!IsInitialized()) { return false; }
        for (const auto Handle : Batch)
        {
            if (Handle.Index >= Clips.size() || !Clips[Handle.Index].bAlive
                || Clips[Handle.Index].Generation != Handle.Generation) { return false; }
        }
        for (const auto Handle : Batch) { Clips[Handle.Index].bPaused = bPaused; }
        return true;
    }

    [[nodiscard]] Maho::FAudioVoiceHandle Play(Maho::FAudioClipHandle Clip,
        const Maho::FAudioPlayParams& Params) override
    {
        if (!IsInitialized() || !Clip.IsValid())
        {
            return Maho::KInvalidAudioVoice;
        }

        std::lock_guard<std::mutex> Lock(Mutex);
        if (!IsInitialized() || Clip.Index >= Clips.size() || !Clips[Clip.Index].bAlive
            || Clips[Clip.Index].Generation != Clip.Generation)
        {
            return Maho::KInvalidAudioVoice;
        }

        // Find a free voice slot, or steal the lowest-priority oldest voice.
        const auto Generation = NextGeneration(VoiceGeneration);
        if (!Generation) { return Maho::KInvalidAudioVoice; }
        std::size_t SlotIndex = Voices.size();
        for (std::size_t I = 0; I < Voices.size(); ++I)
        {
            if (!Voices[I].bActive)
            {
                SlotIndex = I;
                break;
            }
        }

        if (SlotIndex == Voices.size())
        {
            std::size_t BestSteal = Voices.size();
            for (std::size_t I = 0; I < Voices.size(); ++I)
            {
                if (Voices[I].Priority <= Params.Priority)
                {
                    if (BestSteal == Voices.size()
                        || Voices[I].Priority < Voices[BestSteal].Priority
                        || (Voices[I].Priority == Voices[BestSteal].Priority
                            && Voices[I].Generation < Voices[BestSteal].Generation))
                    {
                        BestSteal = I;
                    }
                }
            }
            if (BestSteal == Voices.size())
            {
                return Maho::KInvalidAudioVoice;
            }
            SlotIndex = BestSteal;
            ++VoicesStolenTotal;
        }

        FAudioVoiceRecord& V = Voices[SlotIndex];
        VoiceGeneration = Generation;
        V.Generation  = Generation;
        V.bActive     = true;
        V.bPaused     = false;
        V.Clip        = Clip;
        V.Bus         = Params.Bus;
        V.Volume      = ClampFinite(Params.Volume, 0.0f, 4.0f, 1.0f);
        V.Pitch       = ClampFinite(Params.Pitch, 0.1f, 4.0f, 1.0f);
        V.Pan         = ClampFinite(Params.Pan, -1.0f, 1.0f, 0.0f);
        V.bLoop       = Params.bLoop;
        V.bSpatial2D  = Params.bSpatial2D;
        V.WorldX      = std::isfinite(Params.WorldX) ? Params.WorldX : 0.0f;
        V.WorldY      = std::isfinite(Params.WorldY) ? Params.WorldY : 0.0f;
        V.MinDistance = ClampFinite(Params.MinDistance, 0.01f, 100000.0f, 8.0f);
        V.MaxDistance = (std::max)(V.MinDistance + 0.01f,
            ClampFinite(Params.MaxDistance, 0.02f, 100000.0f, 64.0f));
        V.Priority    = Params.Priority;
        V.FrameCursor = 0.0;
        ++VoicesPlayedTotal;

        return Maho::FAudioVoiceHandle{ static_cast<std::uint32_t>(SlotIndex), V.Generation };
    }

    bool StopVoice(Maho::FAudioVoiceHandle Voice) noexcept override
    {
        if (!IsInitialized() || !Voice.IsValid()) { return false; }
        std::lock_guard<std::mutex> Lock(Mutex);
        FAudioVoiceRecord* V = FindActiveVoiceLocked(Voice);
        if (V == nullptr) { return false; }
        V->bActive = false;
        V->bPaused = false;
        V->Clip    = Maho::KInvalidAudioClip;
        return true;
    }

    void StopBus(Maho::EAudioBus Bus) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        if (bStopping.load()) { return; }
        for (FAudioVoiceRecord& V : Voices)
        {
            if (V.bActive && (Bus == Maho::EAudioBus::Master || V.Bus == Bus))
            {
                V.bActive = false;
                V.bPaused = false;
                V.Clip    = Maho::KInvalidAudioClip;
            }
        }
    }

    void StopAll() noexcept override
    {
        StopBus(Maho::EAudioBus::Master);
    }

    bool SetVoicePaused(Maho::FAudioVoiceHandle Voice, bool bPaused) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        FAudioVoiceRecord* V = FindActiveVoiceLocked(Voice);
        if (V == nullptr) { return false; }
        V->bPaused = bPaused;
        return true;
    }

    bool SetVoiceVolume(Maho::FAudioVoiceHandle Voice, float Volume) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        FAudioVoiceRecord* V = FindActiveVoiceLocked(Voice);
        if (V == nullptr) { return false; }
        V->Volume = ClampFinite(Volume, 0.0f, 4.0f, V->Volume);
        return true;
    }

    bool SetVoicePitch(Maho::FAudioVoiceHandle Voice, float Pitch) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        FAudioVoiceRecord* V = FindActiveVoiceLocked(Voice);
        if (V == nullptr) { return false; }
        V->Pitch = ClampFinite(Pitch, 0.1f, 4.0f, V->Pitch);
        return true;
    }

    bool SetVoicePan(Maho::FAudioVoiceHandle Voice, float Pan) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        FAudioVoiceRecord* V = FindActiveVoiceLocked(Voice);
        if (V == nullptr) { return false; }
        V->Pan = ClampFinite(Pan, -1.0f, 1.0f, V->Pan);
        return true;
    }

    bool SetVoicePosition2D(Maho::FAudioVoiceHandle Voice, float WorldX, float WorldY) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        FAudioVoiceRecord* V = FindActiveVoiceLocked(Voice);
        if (V == nullptr) { return false; }
        if (std::isfinite(WorldX)) { V->WorldX = WorldX; }
        if (std::isfinite(WorldY)) { V->WorldY = WorldY; }
        return true;
    }

    [[nodiscard]] bool IsVoicePlaying(Maho::FAudioVoiceHandle Voice) const noexcept override
    {
        if (!IsInitialized() || !Voice.IsValid()) { return false; }
        std::lock_guard<std::mutex> Lock(Mutex);
        if (!IsInitialized() || Voice.Index >= Voices.size()) { return false; }
        const FAudioVoiceRecord& V = Voices[Voice.Index];
        return V.bActive && !V.bPaused && V.Generation == Voice.Generation && !Clips[V.Clip.Index].bPaused;
    }

    void SetBusVolume(Maho::EAudioBus Bus, float Volume) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        if (bStopping.load()) { return; }
        BusVolumes[ToBusIndex(Bus)] = ClampFinite(Volume, 0.0f, 4.0f, 1.0f);
    }

    [[nodiscard]] float GetBusVolume(Maho::EAudioBus Bus) const noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return BusVolumes[ToBusIndex(Bus)];
    }

    void SetBusMuted(Maho::EAudioBus Bus, bool bMuted) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        if (bStopping.load()) { return; }
        BusMuted[ToBusIndex(Bus)] = bMuted;
    }

    [[nodiscard]] bool IsBusMuted(Maho::EAudioBus Bus) const noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return BusMuted[ToBusIndex(Bus)];
    }

    void SetListener2D(const Maho::FAudioListener2D& InListener) noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        if (bStopping.load()) { return; }
        if (std::isfinite(InListener.WorldX)) { Listener.WorldX = InListener.WorldX; }
        if (std::isfinite(InListener.WorldY)) { Listener.WorldY = InListener.WorldY; }
    }

    [[nodiscard]] Maho::FAudioListener2D GetListener2D() const noexcept override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        return Listener;
    }

    std::uint32_t MixFrames(std::span<float> OutInterleavedFloat,
        std::uint32_t FrameCount) noexcept override
    {
        if (!IsInitialized() || FrameCount == 0u) { return 0u; }

        std::lock_guard<std::mutex> Lock(Mutex);
        if (!IsInitialized() || Channels == 0u || FrameCount > OutInterleavedFloat.size() / Channels)
        {
            return 0u;
        }

        MixFramesLocked(OutInterleavedFloat.data(), FrameCount);
        return FrameCount;
    }

    [[nodiscard]] Maho::FAudioStats GetStats() const override
    {
        std::lock_guard<std::mutex> Lock(Mutex);
        Maho::FAudioStats Out{};
        Out.SampleRate        = SampleRate;
        Out.Channels          = Channels;
        Out.MaxVoices         = MaxVoices;
        Out.TotalMixedFrames  = TotalMixedFrames;
        Out.VoicesPlayedTotal = VoicesPlayedTotal;
        Out.VoicesStolenTotal = VoicesStolenTotal;
        Out.bDeviceActive     = bDeviceActive;
        Out.bHeadless         = bHeadless;
        Out.BackendName       = BackendName;
        for (const FAudioClipRecord& C : Clips)
        {
            Out.ResidentPcmBytes += C.Samples.capacity() * sizeof(float);
            if (C.bAlive) { ++Out.ClipCount; }
        }
        for (const FAudioVoiceRecord& V : Voices)
        {
            if (V.bActive) { ++Out.ActiveVoiceCount; }
        }
        return Out;
    }

private:
    static void OnAudioCallback(ma_device* DevicePtr, void* OutputPtr, const void* /*InputPtr*/,
        ma_uint32 FrameCount) noexcept
    {
        auto* Self = static_cast<FAudioServiceImpl*>(DevicePtr->pUserData);
        if (Self == nullptr || OutputPtr == nullptr || FrameCount == 0u) { return; }

        auto* Out = static_cast<float*>(OutputPtr);
        // A callback in flight while the device opens/closes outputs silence.
        if (!Self->IsInitialized()) { return; } // miniaudio pre-silences output
        std::lock_guard<std::mutex> Lock(Self->Mutex);
        if (!Self->IsInitialized()) { return; }
        Self->MixFramesLocked(Out, static_cast<std::uint32_t>(FrameCount));
    }

    [[nodiscard]] Maho::FAudioClipHandle InsertClip(std::vector<float>&& Samples,
        std::uint32_t InSampleRate, std::uint16_t InChannels, std::string_view DebugName)
    {
        const std::uint64_t Frames = static_cast<std::uint64_t>(Samples.size() / InChannels);
        if (Frames == 0u) { return Maho::KInvalidAudioClip; }

        std::string Name(DebugName);
        std::lock_guard<std::mutex> Lock(Mutex);
        if (!IsInitialized()) { return Maho::KInvalidAudioClip; }
        const auto Generation = NextGeneration(ClipGeneration);
        if (!Generation) { return Maho::KInvalidAudioClip; }
        std::size_t Slot = Clips.size();
        for (std::size_t I = 0; I < Clips.size(); ++I)
        {
            if (!Clips[I].bAlive)
            {
                Slot = I;
                break;
            }
        }
        if (Slot == Clips.size())
        {
            if (Slot > UINT32_MAX) { return Maho::KInvalidAudioClip; }
            Clips.emplace_back();
        }

        FAudioClipRecord& Rec = Clips[Slot];
        ClipGeneration = Generation;
        Rec.Generation = Generation;
        Rec.bAlive     = true;
        Rec.SampleRate = InSampleRate;
        Rec.Channels   = InChannels;
        Rec.FrameCount = Frames;
        Rec.DebugName  = std::move(Name);
        Rec.Samples    = std::move(Samples);
        return Maho::FAudioClipHandle{ static_cast<std::uint32_t>(Slot), Rec.Generation };
    }

    [[nodiscard]] FAudioVoiceRecord* FindActiveVoiceLocked(Maho::FAudioVoiceHandle Handle) noexcept
    {
        if (!IsInitialized() || !Handle.IsValid() || Handle.Index >= Voices.size()) { return nullptr; }
        FAudioVoiceRecord& V = Voices[Handle.Index];
        if (!V.bActive || V.Generation != Handle.Generation) { return nullptr; }
        return &V;
    }

    void MixFramesLocked(float* Out, std::uint32_t FrameCount) noexcept
    {
        const std::size_t TotalSamples = static_cast<std::size_t>(FrameCount) * Channels;
        std::fill_n(Out, TotalSamples, 0.0f);

        const std::size_t MasterIdx = ToBusIndex(Maho::EAudioBus::Master);
        const bool  bMasterMuted    = BusMuted[MasterIdx];
        const float MasterGain      = bMasterMuted ? 0.0f : BusVolumes[MasterIdx];

        for (FAudioVoiceRecord& V : Voices)
        {
            if (!V.bActive || V.bPaused) { continue; }
            if (V.Clip.Index >= Clips.size()) { V.bActive = false; continue; }
            const FAudioClipRecord& Clip = Clips[V.Clip.Index];
            if (!Clip.bAlive || Clip.Generation != V.Clip.Generation || Clip.FrameCount == 0u)
            {
                V.bActive = false;
                continue;
            }
            if (Clip.bPaused) { continue; }

            const std::size_t BusIdx = ToBusIndex(V.Bus);
            const bool  bMuted       = bMasterMuted || BusMuted[BusIdx];
            const float BusGain      = (V.Bus == Maho::EAudioBus::Master) ? MasterGain : (MasterGain * BusVolumes[BusIdx]);

            float SpatialAtten = 1.0f;
            float EffectivePan = V.Pan;
            if (V.bSpatial2D)
            {
                const float Dx   = V.WorldX - Listener.WorldX;
                const float Dy   = V.WorldY - Listener.WorldY;
                const float Dist = std::sqrt(Dx * Dx + Dy * Dy);
                if (Dist >= V.MaxDistance)
                {
                    SpatialAtten = 0.0f;
                }
                else if (Dist > V.MinDistance)
                {
                    SpatialAtten = 1.0f - (Dist - V.MinDistance) / (V.MaxDistance - V.MinDistance);
                }
                EffectivePan = std::clamp(Dx / V.MaxDistance, -1.0f, 1.0f);
            }

            const float Gain = bMuted ? 0.0f : (V.Volume * BusGain * SpatialAtten);
            // Constant-power stereo pan law
            const float PanNorm  = (EffectivePan + 1.0f) * 0.5f;
            const float LeftGain = Gain * std::cos(PanNorm * 1.57079632679f);
            const float RightGain = Gain * std::sin(PanNorm * 1.57079632679f);

            const double Step = (static_cast<double>(Clip.SampleRate) / static_cast<double>(SampleRate))
                * static_cast<double>(V.Pitch);

            for (std::uint32_t Frame = 0u; Frame < FrameCount; ++Frame)
            {
                if (Gain > 0.0f)
                {
                    const std::uint64_t F0   = static_cast<std::uint64_t>(V.FrameCursor);
                    const std::uint64_t F1   = (F0 + 1u < Clip.FrameCount)
                        ? (F0 + 1u)
                        : (V.bLoop ? 0u : F0);
                    const float Frac = static_cast<float>(V.FrameCursor - static_cast<double>(F0));

                    float SrcL = 0.0f;
                    float SrcR = 0.0f;
                    if (Clip.Channels == 1u)
                    {
                        const float S0 = Clip.Samples[static_cast<std::size_t>(F0)];
                        const float S1 = Clip.Samples[static_cast<std::size_t>(F1)];
                        SrcL = SrcR = S0 + (S1 - S0) * Frac;
                    }
                    else
                    {
                        const std::size_t Base0 = static_cast<std::size_t>(F0) * 2u;
                        const std::size_t Base1 = static_cast<std::size_t>(F1) * 2u;
                        SrcL = Clip.Samples[Base0] + (Clip.Samples[Base1] - Clip.Samples[Base0]) * Frac;
                        SrcR = Clip.Samples[Base0 + 1u] + (Clip.Samples[Base1 + 1u] - Clip.Samples[Base0 + 1u]) * Frac;
                    }

                    if (Channels == 1u)
                    {
                        Out[Frame] += 0.5f * (SrcL + SrcR) * Gain;
                    }
                    else
                    {
                        const std::size_t OutBase = static_cast<std::size_t>(Frame) * 2u;
                        Out[OutBase]      += SrcL * LeftGain * 1.41421356f;
                        Out[OutBase + 1u] += SrcR * RightGain * 1.41421356f;
                    }
                }

                V.FrameCursor += Step;
                // Retire on the frame that crosses the end, even when it
                // is the final frame in the block. Muted voices advance too.
                if (V.FrameCursor >= static_cast<double>(Clip.FrameCount))
                {
                    if (V.bLoop)
                    {
                        V.FrameCursor = std::fmod(V.FrameCursor, static_cast<double>(Clip.FrameCount));
                    }
                    else
                    {
                        V.bActive = false;
                        V.Clip = Maho::KInvalidAudioClip;
                        break;
                    }
                }
            }
        }

        // Soft limiter to prevent hard digital clipping on dense RTS battle scenes.
        for (std::size_t I = 0; I < TotalSamples; ++I)
        {
            const float X = Out[I];
            if (X > 1.0f || X < -1.0f)
            {
                Out[I] = std::tanh(X);
            }
        }

        TotalMixedFrames += FrameCount;
    }

    Maho::FServiceRegistry*             Services          = nullptr;
    std::atomic<bool>                   bInitialized{ false };
    std::atomic<bool>                   bStopping{ false };
    std::atomic<bool>                   bOpening{ false };
    std::mutex                          DeviceMutex; // never acquired from the module stop callbacks
    // Generations outlive a device restart, even when the same slot is reused.
    std::uint64_t                       ClipGeneration    = 0u;
    std::uint64_t                       VoiceGeneration   = 0u;

    mutable std::mutex                  Mutex;
    std::uint32_t                       SampleRate        = 48000u;
    std::uint16_t                       Channels          = 2u;
    std::uint32_t                       MaxVoices         = 64u;
    bool                                bHeadless         = true;
    bool                                bDeviceActive     = false;
    std::string_view                    BackendName       = "Uninitialized";
    std::uint64_t                       TotalMixedFrames  = 0u;
    std::uint64_t                       VoicesPlayedTotal = 0u;
    std::uint64_t                       VoicesStolenTotal = 0u;

    Maho::FAudioListener2D              Listener{};
    std::array<float, KBusCount>        BusVolumes{ 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
    std::array<bool, KBusCount>         BusMuted{ false, false, false, false, false };
    std::vector<FAudioClipRecord>       Clips;
    std::vector<FAudioVoiceRecord>      Voices;

    ma_device                           Device{};
    bool                                bHasMaDevice      = false;
    Maho::FThreadedServer               Retirement{ "AudioRetire" };
};

class FAudioModule final : public Maho::IModule
{
public:
    bool Startup(Maho::FModuleContext& Context) override
    {
        Service = std::make_unique<FAudioServiceImpl>();
        Service->SetServiceRegistry(&Context.Services);
        if (!Context.Services.Register<Maho::IAudioService>(Service.get()))
        {
            Service.reset();
            return false;
        }
        return true;
    }

    void RequestStop(Maho::FModuleContext&) noexcept override
    {
        if (Service)
        {
            Service->MarkStopping();
        }
    }

    Maho::EModuleStopStatus PollStop(Maho::FModuleContext&) noexcept override
    {
        return !Service || Service->IsDrained()
            ? Maho::EModuleStopStatus::Ready : Maho::EModuleStopStatus::Pending;
    }

    void Shutdown(Maho::FModuleContext& Context) override
    {
        if (Service)
        {
            Context.Services.Unregister<Maho::IAudioService>(Service.get());
            Service.reset();
        }
    }

private:
    std::unique_ptr<FAudioServiceImpl> Service;
};

constexpr const char* KAudioDeps[] = { nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FAudioModule, "Audio", KAudioDeps)
