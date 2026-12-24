// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Single-pass Audio compiler (`dr_wav` / `dr_mp3` / `dr_flac` + `stb_vorbis`):
///        Decodes WAV / MP3 / FLAC / OGG into normalized interleaved PCM16, splits into
///        streaming `AudioPcm` pages (`Meta.AudioPageFrames` frames per page) for low-latency
///        chunked runtime playback, and packs LZ4 chunks into `.masset` v1.
#include "CompilerInternal.h"

#define DR_WAV_IMPLEMENTATION
#include <dr_wav.h>

#define DR_MP3_IMPLEMENTATION
#include <dr_mp3.h>

#define DR_FLAC_IMPLEMENTATION
#include <dr_flac.h>

// Include stb_vorbis implementation directly (single TU) and undefine its short-name macros (`C`, `L`, `R`).
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include <stb_vorbis.c>
#undef C
#undef L
#undef R
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace Maho::AssetCompiler::Detail
{

bool CompileAudioAsset(const std::filesystem::path& SourcePath,
    const std::vector<std::byte>& SourceBytes,
    const FAssetMetaSettings& Meta,
    const std::filesystem::path& RelativeSourcePath,
    const std::filesystem::path& OutputRoot,
    const FCompileOptions& Options,
    std::vector<FCompiledAssetOutput>& OutOutputs,
    std::string& OutError)
{
    std::filesystem::path RelOut = RelativeSourcePath;
    RelOut.replace_extension(".masset");
    const std::filesystem::path AbsOut = OutputRoot / RelOut;
    const std::string VirtualPath = BuildVirtualPath(Options.VirtualRoot, RelOut);
    const std::uint64_t SourceHash = ComputeAssetHash64(SourceBytes.data(), SourceBytes.size());

    std::uint64_t KeyB = HashCombine64(KAssetCompilerVersion, SourceHash);
    KeyB = HashCombine64(KeyB, Meta.AudioPageFrames);
    KeyB = HashCombine64(KeyB, Meta.bForceMono ? 1u : 0u);
    KeyB = HashCombine64(KeyB, static_cast<std::uint64_t>(Meta.Compression));
    KeyB = HashCombine64(KeyB, Meta.Guid.High);
    KeyB = HashCombine64(KeyB, Meta.Guid.Low);
    KeyB = HashString64(KeyB, VirtualPath);

    std::vector<std::byte> FinalImage;
    if (DdcLoad(Options.DdcDirectory, "AudioStepB", KeyB, FinalImage))
    {
        if (!WritePhysicalFile(AbsOut, FinalImage, OutError)) { return false; }
        FCompiledAssetOutput Out{};
        Out.Guid           = Meta.Guid;
        Out.AssetType      = EAssetType::AudioClip;
        Out.VirtualPath    = VirtualPath;
        Out.OutputFilePath = AbsOut;
        Out.OutputBytes    = FinalImage.size();
        Out.bDdcStepAHit   = true;
        Out.bDdcStepBHit   = true;
        OutOutputs.push_back(std::move(Out));
        return true;
    }

    const std::string Ext = ToLowerAscii(PathToUtf8(SourcePath.extension()));
    std::uint32_t SampleRate  = 0;
    std::uint16_t Channels    = 0;
    std::uint64_t TotalFrames = 0;
    std::vector<std::int16_t> Pcm16;

    if (Ext == ".wav")
    {
        unsigned int Ch = 0, Sr = 0;
        drwav_uint64 Frames = 0;
        drwav_int16* Samples = drwav_open_memory_and_read_pcm_frames_s16(
            SourceBytes.data(), SourceBytes.size(), &Ch, &Sr, &Frames, nullptr);
        if (Samples == nullptr || Ch == 0u || Sr == 0u || Frames == 0u)
        {
            OutError = "dr_wav failed to decode: " + PathToUtf8(SourcePath);
            return false;
        }
        SampleRate  = Sr;
        Channels    = static_cast<std::uint16_t>(Ch);
        TotalFrames = static_cast<std::uint64_t>(Frames);
        Pcm16.assign(Samples, Samples + static_cast<std::size_t>(Frames) * Ch);
        drwav_free(Samples, nullptr);
    }
    else if (Ext == ".mp3")
    {
        drmp3_config Config{};
        drmp3_uint64 Frames = 0;
        drmp3_int16* Samples = drmp3_open_memory_and_read_pcm_frames_s16(
            SourceBytes.data(), SourceBytes.size(), &Config, &Frames, nullptr);
        if (Samples == nullptr || Config.channels == 0u || Config.sampleRate == 0u || Frames == 0u)
        {
            OutError = "dr_mp3 failed to decode: " + PathToUtf8(SourcePath);
            return false;
        }
        SampleRate  = Config.sampleRate;
        Channels    = static_cast<std::uint16_t>(Config.channels);
        TotalFrames = static_cast<std::uint64_t>(Frames);
        Pcm16.assign(Samples, Samples + static_cast<std::size_t>(Frames) * Config.channels);
        drmp3_free(Samples, nullptr);
    }
    else if (Ext == ".flac")
    {
        unsigned int Ch = 0, Sr = 0;
        drflac_uint64 Frames = 0;
        drflac_int16* Samples = drflac_open_memory_and_read_pcm_frames_s16(
            SourceBytes.data(), SourceBytes.size(), &Ch, &Sr, &Frames, nullptr);
        if (Samples == nullptr || Ch == 0u || Sr == 0u || Frames == 0u)
        {
            OutError = "dr_flac failed to decode: " + PathToUtf8(SourcePath);
            return false;
        }
        SampleRate  = Sr;
        Channels    = static_cast<std::uint16_t>(Ch);
        TotalFrames = static_cast<std::uint64_t>(Frames);
        Pcm16.assign(Samples, Samples + static_cast<std::size_t>(Frames) * Ch);
        drflac_free(Samples, nullptr);
    }
    else if (Ext == ".ogg")
    {
        int Ch = 0, Sr = 0;
        short* Samples = nullptr;
        const int Frames = stb_vorbis_decode_memory(
            reinterpret_cast<const unsigned char*>(SourceBytes.data()),
            static_cast<int>(SourceBytes.size()),
            &Ch, &Sr, &Samples);
        if (Frames <= 0 || Samples == nullptr || Ch <= 0 || Sr <= 0)
        {
            if (Samples != nullptr) { std::free(Samples); }
            OutError = "stb_vorbis failed to decode: " + PathToUtf8(SourcePath);
            return false;
        }
        SampleRate  = static_cast<std::uint32_t>(Sr);
        Channels    = static_cast<std::uint16_t>(Ch);
        TotalFrames = static_cast<std::uint64_t>(Frames);
        Pcm16.assign(Samples, Samples + static_cast<std::size_t>(Frames) * static_cast<std::size_t>(Ch));
        std::free(Samples);
    }
    else
    {
        OutError = "unsupported audio extension: " + Ext;
        return false;
    }

    // Optional stereo/multi-channel downmix to mono
    if (Meta.bForceMono && Channels > 1u)
    {
        std::vector<std::int16_t> Mono(static_cast<std::size_t>(TotalFrames));
        for (std::uint64_t F = 0; F < TotalFrames; ++F)
        {
            std::int64_t Acc = 0;
            for (std::uint16_t C = 0; C < Channels; ++C)
            {
                Acc += Pcm16[static_cast<std::size_t>(F) * Channels + C];
            }
            Mono[static_cast<std::size_t>(F)] = static_cast<std::int16_t>(Acc / Channels);
        }
        Pcm16    = std::move(Mono);
        Channels = 1u;
    }

    const std::uint32_t PageFrames = std::max(256u, Meta.AudioPageFrames);
    const std::uint32_t PageCount  = static_cast<std::uint32_t>((TotalFrames + PageFrames - 1u) / PageFrames);

    FAudioClipMeta AudioMeta{};
    AudioMeta.SampleRate      = SampleRate;
    AudioMeta.Channels        = Channels;
    AudioMeta.Format          = EAssetAudioFormat::PCM16;
    AudioMeta.TotalFrames     = TotalFrames;
    AudioMeta.PageFrames      = PageFrames;
    AudioMeta.PageCount       = PageCount;
    AudioMeta.DurationSeconds = (SampleRate > 0u)
        ? static_cast<float>(static_cast<double>(TotalFrames) / static_cast<double>(SampleRate))
        : 0.0f;

    std::vector<std::byte> MetaBytes;
    SerializeAudioMeta(AudioMeta, MetaBytes);

    std::vector<FAssetChunkWriteInput> Chunks;
    Chunks.reserve(1u + PageCount);
    Chunks.push_back(MakeChunkInput(EAssetChunkKind::Metadata, 0u, MetaBytes, Meta.Compression));

    for (std::uint32_t Page = 0; Page < PageCount; ++Page)
    {
        const std::uint64_t StartFrame = static_cast<std::uint64_t>(Page) * PageFrames;
        const std::uint64_t FrameCount = std::min<std::uint64_t>(PageFrames, TotalFrames - StartFrame);
        const std::size_t   SampleStart = static_cast<std::size_t>(StartFrame) * Channels;
        const std::size_t   ByteCount   = static_cast<std::size_t>(FrameCount) * Channels * sizeof(std::int16_t);
        const std::span<const std::byte> RawSpan(
            reinterpret_cast<const std::byte*>(Pcm16.data() + SampleStart), ByteCount);
        Chunks.push_back(MakeChunkInput(EAssetChunkKind::AudioPcm,
            static_cast<std::uint16_t>(Page), RawSpan, Meta.Compression));
    }

    FAssetHeader Header{};
    Header.AssetType      = EAssetType::AudioClip;
    Header.TargetPlatform = EAssetTargetPlatform::Neutral;
    Header.SchemaVersion  = 1u;
    Header.Guid           = Meta.Guid;
    Header.SourceHash64   = SourceHash;
    Header.VirtualPath    = VirtualPath;
    Header.TypeTag        = "PCM16";
    Header.Dependencies   = Meta.ExtraDependencies;

    if (!BuildAssetFileImage(Header, Chunks, FinalImage))
    {
        OutError = "BuildAssetFileImage failed for AudioClip";
        return false;
    }

    DdcStore(Options.DdcDirectory, "AudioStepB", KeyB, FinalImage);
    if (!WritePhysicalFile(AbsOut, FinalImage, OutError)) { return false; }

    FCompiledAssetOutput Out{};
    Out.Guid           = Meta.Guid;
    Out.AssetType      = EAssetType::AudioClip;
    Out.VirtualPath    = VirtualPath;
    Out.OutputFilePath = AbsOut;
    Out.OutputBytes    = FinalImage.size();
    OutOutputs.push_back(std::move(Out));
    return true;
}

} // namespace Maho::AssetCompiler::Detail
