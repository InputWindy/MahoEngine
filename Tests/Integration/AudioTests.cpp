// Copyright (c) 2026 Maho Engine contributors.
// Integration tests for `Maho::Audio` (`IAudioService` — multi-bus software mixer, 2D spatial
// attenuation, priority voice stealing, pause/resume/bus-mute, `.masset` AudioClip ingestion,
// and real miniaudio/null-fallback device bring-up).
#include <Asset/AssetFormat.h>
#include <Audio/IAudio.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <Runtime/Async/ThreadedServer.h>

#include <array>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace
{

using namespace Maho;

#define CHECK(Expr)                                                                            \
    do                                                                                         \
    {                                                                                          \
        if (!(Expr))                                                                           \
        {                                                                                      \
            std::fprintf(stderr, "AudioTests FAILED at line %d: %s\n", __LINE__, #Expr);       \
            return false;                                                                      \
        }                                                                                      \
    } while (false)

class FMockAudioClipAsset final : public IAssetObject
{
public:
    FMockAudioClipAsset(std::uint32_t SampleRate, std::uint16_t Channels,
        std::span<const std::int16_t> Pcm16)
    {
        Header.AssetType   = EAssetType::AudioClip;
        Header.VirtualPath = "/Audio/TestBeep.masset";
        Header.Guid        = { 0x11223344ull, 0x55667788ull };

        FAudioClipMeta Meta{};
        Meta.SampleRate      = SampleRate;
        Meta.Channels        = Channels;
        Meta.Format          = EAssetAudioFormat::PCM16;
        Meta.TotalFrames     = Pcm16.size() / Channels;
        Meta.PageFrames      = static_cast<std::uint32_t>(Meta.TotalFrames);
        Meta.PageCount       = 1u;
        Meta.DurationSeconds = float(Meta.TotalFrames) / float(SampleRate);

        FAssetChunkData MetaChunk{};
        MetaChunk.Kind       = EAssetChunkKind::Metadata;
        MetaChunk.LevelIndex = 0u;
        SerializeAudioMeta(Meta, MetaChunk.Bytes);

        FAssetChunkData PcmChunk{};
        PcmChunk.Kind       = EAssetChunkKind::AudioPcm;
        PcmChunk.LevelIndex = 0u;
        PcmChunk.Bytes.resize(Pcm16.size() * sizeof(std::int16_t));
        std::memcpy(PcmChunk.Bytes.data(), Pcm16.data(), PcmChunk.Bytes.size());

        Chunks.push_back(std::move(MetaChunk));
        Chunks.push_back(std::move(PcmChunk));
    }

    FAssetGuid    GetGuid() const noexcept override { return Header.Guid; }
    EAssetType    GetAssetType() const noexcept override { return Header.AssetType; }
    std::uint64_t GetMemoryFootprintBytes() const noexcept override { return 1024u; }
    const FAssetHeader& GetHeader() const noexcept override { return Header; }

    const FAssetChunkData* FindChunk(EAssetChunkKind Kind, std::uint16_t LevelIndex) const noexcept override
    {
        for (const FAssetChunkData& C : Chunks)
        {
            if (C.Kind == Kind && C.LevelIndex == LevelIndex) { return &C; }
        }
        return nullptr;
    }

    std::span<const FAssetChunkData> GetResidentChunks() const noexcept override { return Chunks; }

private:
    FAssetHeader                 Header{};
    std::vector<FAssetChunkData> Chunks;
};

[[nodiscard]] float ComputeRms(std::span<const float> Samples) noexcept
{
    if (Samples.empty()) { return 0.0f; }
    double Sum = 0.0;
    for (float S : Samples) { Sum += double(S) * double(S); }
    return static_cast<float>(std::sqrt(Sum / double(Samples.size())));
}

bool TestHeadlessMixerAndFeatures()
{
    auto Audio = GetAudioService();
    CHECK(Audio);

    FAudioDeviceDesc Desc{};
    Desc.SampleRate = 48000u;
    Desc.Channels   = 2u;
    Desc.MaxVoices  = 4u;
    Desc.bHeadless  = true;
    CHECK(Audio->Initialize(Desc));
    CHECK(Audio->IsInitialized());

    // 1. Constant 0.5 mono float clip (256 frames)
    std::vector<float> DcSamples(256u, 0.5f);
    const FAudioClipHandle DcClip = Audio->CreateClipFromFloat32(DcSamples, 48000u, 1u, "DC");
    CHECK(DcClip.IsValid() && Audio->IsClipValid(DcClip));

    // Play non-looping clip, mix 128 frames -> non-zero output; mix 256 more -> voice finishes cleanly.
    FAudioPlayParams P{};
    P.Bus    = EAudioBus::SFX;
    P.Volume = 1.0f;
    const FAudioVoiceHandle V1 = Audio->Play(DcClip, P);
    CHECK(V1.IsValid() && Audio->IsVoicePlaying(V1));

    std::vector<float> Out(256u * 2u, 0.0f);
    CHECK(Audio->MixFrames(Out, 128u) == 128u);
    CHECK(ComputeRms(std::span<const float>(Out.data(), 128u * 2u)) > 0.25f);
    CHECK(Audio->IsVoicePlaying(V1));

    CHECK(Audio->MixFrames(Out, 200u) == 200u);
    CHECK(!Audio->IsVoicePlaying(V1));

    // 2. Bus muting silences output while voice remains alive when looping.
    P.bLoop = true;
    const FAudioVoiceHandle VLoop = Audio->Play(DcClip, P);
    CHECK(VLoop.IsValid());
    Audio->SetBusMuted(EAudioBus::SFX, true);
    CHECK(Audio->IsBusMuted(EAudioBus::SFX));
    CHECK(Audio->MixFrames(Out, 64u) == 64u);
    CHECK(ComputeRms(std::span<const float>(Out.data(), 64u * 2u)) < 1e-5f);
    Audio->SetBusMuted(EAudioBus::SFX, false);

    // Pause / resume
    CHECK(Audio->SetVoicePaused(VLoop, true));
    CHECK(!Audio->IsVoicePlaying(VLoop));
    CHECK(Audio->SetVoicePaused(VLoop, false));
    CHECK(Audio->IsVoicePlaying(VLoop));
    CHECK(Audio->StopVoice(VLoop));
    CHECK(!Audio->IsVoicePlaying(VLoop));

    // 3. 2D spatial attenuation: near louder than far, beyond MaxDistance silent.
    Audio->SetListener2D({ 0.0f, 0.0f });
    FAudioPlayParams Sp{};
    Sp.Bus         = EAudioBus::SFX;
    Sp.bLoop       = true;
    Sp.bSpatial2D  = true;
    Sp.MinDistance = 4.0f;
    Sp.MaxDistance = 20.0f;
    Sp.WorldX      = 2.0f;
    Sp.WorldY      = 0.0f;
    const FAudioVoiceHandle VSp = Audio->Play(DcClip, Sp);
    CHECK(VSp.IsValid());

    CHECK(Audio->MixFrames(Out, 64u) == 64u);
    const float NearRms = ComputeRms(std::span<const float>(Out.data(), 64u * 2u));

    CHECK(Audio->SetVoicePosition2D(VSp, 14.0f, 0.0f));
    CHECK(Audio->MixFrames(Out, 64u) == 64u);
    const float MidRms = ComputeRms(std::span<const float>(Out.data(), 64u * 2u));

    CHECK(Audio->SetVoicePosition2D(VSp, 30.0f, 0.0f));
    CHECK(Audio->MixFrames(Out, 64u) == 64u);
    const float FarRms = ComputeRms(std::span<const float>(Out.data(), 64u * 2u));

    CHECK(NearRms > MidRms && MidRms > 0.05f && FarRms < 1e-5f);
    Audio->StopAll();

    // 4. Priority-based voice stealing (MaxVoices = 4).
    FAudioPlayParams LowP{};
    LowP.bLoop    = true;
    LowP.Priority = 50u;
    std::array<FAudioVoiceHandle, 4> LowVoices{};
    for (auto& Low : LowVoices)
    {
        Low = Audio->Play(DcClip, LowP);
        CHECK(Low.IsValid());
    }
    FAudioPlayParams HighP{};
    HighP.bLoop    = true;
    HighP.Priority = 200u;
    auto ClipAlias = DcClip;
    ClipAlias.Generation ^= UINT64_C(1) << 32;
    CHECK(!Audio->Play(ClipAlias, HighP).IsValid() && !Audio->DestroyClip(ClipAlias));
    CHECK(Audio->GetStats().VoicesStolenTotal == 0u && Audio->IsVoicePlaying(LowVoices.front()));
    const FAudioVoiceHandle VHigh = Audio->Play(DcClip, HighP);
    CHECK(VHigh.IsValid());
    CHECK(!Audio->StopVoice(LowVoices.front()) && Audio->IsVoicePlaying(LowVoices[1]));
    CHECK(Audio->IsVoicePlaying(VHigh));
    CHECK(Audio->GetStats().VoicesStolenTotal == 1u);

    // 5. `.masset` AudioClip ingestion (PCM16).
    std::vector<std::int16_t> BeepPcm(128u, 16000);
    FMockAudioClipAsset MockAsset(48000u, 1u, BeepPcm);
    const FAudioClipHandle AssetClip = Audio->CreateClipFromAsset(MockAsset);
    CHECK(AssetClip.IsValid());
    Audio->StopAll();
    const FAudioVoiceHandle VAsset = Audio->Play(AssetClip);
    CHECK(VAsset.IsValid());
    CHECK(Audio->MixFrames(Out, 64u) == 64u);
    CHECK(ComputeRms(std::span<const float>(Out.data(), 64u * 2u)) > 0.2f);

    CHECK(Audio->DestroyClip(AssetClip));
    CHECK(!Audio->IsClipValid(AssetClip));
    CHECK(!Audio->IsVoicePlaying(VAsset));

    Audio->Shutdown();
    CHECK(!Audio->IsInitialized());
    return true;
}

bool TestConcurrentRestartAndMix()
{
    auto Audio = GetAudioService();
    CHECK(Audio);
    FAudioDeviceDesc Desc{};
    Desc.bHeadless = true;
    const std::array<float, 128> Silence{};
    CHECK(Audio->Initialize(Desc));
    const auto OldClip = Audio->CreateClipFromFloat32(Silence, 48000, 1);
    const auto OldVoice = Audio->Play(OldClip);
    CHECK(OldClip.IsValid() && OldVoice.IsValid());
    CHECK(Audio->Initialize(Desc));
    const auto Clip = Audio->CreateClipFromFloat32(Silence, 48000, 1);
    const auto Voice = Audio->Play(Clip);
    CHECK(Clip.IsValid() && Voice.IsValid());
    CHECK(!Audio->IsClipValid(OldClip) && !Audio->IsVoicePlaying(OldVoice));
    CHECK(OldClip != Clip && OldVoice != Voice);
    CHECK(!Audio->DestroyClip(OldClip) && !Audio->Play(OldClip).IsValid() && !Audio->StopVoice(OldVoice));
    auto VoiceAlias = Voice;
    VoiceAlias.Generation ^= UINT64_C(1) << 32;
    CHECK(!Audio->IsVoicePlaying(VoiceAlias) && !Audio->SetVoiceVolume(VoiceAlias, 0));
    CHECK(!Audio->StopVoice(VoiceAlias) && Audio->IsVoicePlaying(Voice) && Audio->IsClipValid(Clip));

    constexpr int Rounds = 256;
    std::barrier Sync(2);
    FThreadedServer Other("AudioTest");
    CHECK(Other.Initialize());
    bool OK = true;
    CHECK(Other.TryPost([&] {
        std::array<float, 256> Output{};
        for (int I = 0; I < Rounds; ++I)
        {
            Sync.arrive_and_wait();
            if (I % 3 == 0) { Audio->Shutdown(); }
            else if (I % 3 == 1) { OK &= Audio->Initialize(Desc); }
            else
            {
                const auto Frames = Audio->MixFrames(Output, 128);
                OK &= Frames == 0 || Frames == 128;
            }
        }
    }));
    bool Opened = true;
    for (int I = 0; I < Rounds; ++I)
    {
        Sync.arrive_and_wait();
        Opened &= Audio->Initialize(Desc);
    }
    Other.Flush();
    CHECK(OK && Opened);

    CHECK(Audio->Initialize(Desc));
    const auto Loop = Audio->CreateClipFromFloat32(Silence, 48000, 1);
    FAudioPlayParams Params{};
    Params.bLoop = true;
    for (int I = 0; I < 8; ++I) { CHECK(Audio->Play(Loop, Params).IsValid()); }
    std::array<float, 512> Buffer{};
    constexpr int Blocks = 512;
    const auto Start = std::chrono::steady_clock::now();
    for (int I = 0; I < Blocks; ++I) { CHECK(Audio->MixFrames(Buffer, 256) == 256); }
    const auto Time = std::chrono::steady_clock::now() - Start;
    CHECK(Audio->GetStats().TotalMixedFrames == Blocks * 256);
    std::printf("Audio 8 voices, %d frames, %.3f ms\n", Blocks * 256,
        std::chrono::duration<double, std::milli>(Time).count());
    Audio->Shutdown();
    return true;
}

bool TestLiveDeviceOrNullFallback()
{
    auto Audio = GetAudioService();
    CHECK(Audio);

    // Request real miniaudio playback with graceful null fallback for CI hosts without speakers.
    FAudioDeviceDesc Desc{};
    Desc.SampleRate         = 48000u;
    Desc.Channels           = 2u;
    Desc.MaxVoices          = 16u;
    Desc.bHeadless          = false;
    Desc.bAllowNullFallback = true;
    CHECK(Audio->Initialize(Desc));
    const FAudioStats Stats = Audio->GetStats();
    CHECK(!Stats.BackendName.empty());
    CHECK(Stats.bDeviceActive != Stats.bHeadless);
    std::printf("Audio auto teardown backend %s\n", Stats.BackendName.c_str());
    // Leave the activated device to the normal FEngineBase module shutdown path.
    return true;
}

class FAudioTestApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override
    {
        if (!TestHeadlessMixerAndFeatures()) { return 1; }
        if (!TestConcurrentRestartAndMix()) { return 2; }
        if (!TestLiveDeviceOrNullFallback()) { return 3; }
        std::printf("MahoAudioTests: ALL PASSED\n");
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FAudioTestApp)
