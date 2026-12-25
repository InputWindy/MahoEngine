// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Pure C++20 RA2 audio decoders: RIFF `.wav` (PCM 8/16 + IMA-ADPCM 0x0011), Westwood
///        `.aud` (PCM / Westwood delta / IMA-ADPCM code 99 chunks) and the `audio.idx` +
///        `audio.bag` GABA v2 pack index.
///
/// Verified against the shipped corpus:
///   * `language/audio/csof052.wav` = 7,306 bytes, RIFF/WAVE, format tag 17 (IMA ADPCM),
///     1 channel, 22,050 Hz, blockAlign 512, 4 bits, `fmt` 20 bytes with extra 0x03F9 = 1017
///     samples per block and 7,168 data bytes (14 blocks);
///   * `language/audio/audio.idx` = 41,520 bytes, 'GABA', version 2, 1,153 entries,
///     12 + 36 * 1153 = 41,520; `audio.bag` = 17,643,176 bytes, entry flags 12/13 (IMA) or 6/7
///     (PCM);
///   * all 23 `.aud` files are 12-byte header + `0xDEAF` blocks (e.g. `sidenc01/mouseon.aud`
///     = 8,731 bytes, 22,050 Hz, flags 2, codec 99, 17 blocks of 512 compressed -> 2,048
///     uncompressed bytes). The Theme `.wav` files in this install are all-zero placeholders
///     and therefore fail `TryDecodeWav` by design.
#pragma once

#include "RA2AssetTypes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ClassicRTS::RA2::Assets
{

inline constexpr std::uint32_t KAudioBagMagicVersion = 2u;
inline constexpr std::uint32_t KAudioAudChunkMarker   = 0x0000DEAFu;

namespace RA2AudioInternal
{
inline void SetError(std::string* OutError, const char* Message)
{
    if (OutError != nullptr)
    {
        *OutError = Message;
    }
}

inline std::uint16_t ReadU16(const std::uint8_t* Data) noexcept
{
    return static_cast<std::uint16_t>(Data[0] | (static_cast<std::uint16_t>(Data[1]) << 8u));
}

inline std::int16_t ReadI16(const std::uint8_t* Data) noexcept
{
    return static_cast<std::int16_t>(ReadU16(Data));
}

inline std::uint32_t ReadU32(const std::uint8_t* Data) noexcept
{
    return static_cast<std::uint32_t>(Data[0])
        | (static_cast<std::uint32_t>(Data[1]) << 8u)
        | (static_cast<std::uint32_t>(Data[2]) << 16u)
        | (static_cast<std::uint32_t>(Data[3]) << 24u);
}

inline bool EqualsIgnoreCaseAscii(std::string_view A, std::string_view B) noexcept
{
    if (A.size() != B.size())
    {
        return false;
    }
    for (std::size_t Index = 0; Index < A.size(); ++Index)
    {
        auto Lower = [](char C) noexcept
        {
            return (C >= 'A' && C <= 'Z') ? static_cast<char>(C - 'A' + 'a') : C;
        };
        if (Lower(A[Index]) != Lower(B[Index]))
        {
            return false;
        }
    }
    return true;
}

/// IMA-ADPCM step table (89 entries).
inline constexpr std::array<std::int32_t, 89> KImaStepTable = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55,
    60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411,
    1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
    20350, 22385, 24623, 27086, 29794, 32767
};

inline constexpr std::array<std::int32_t, 8> KImaIndexTable = { -1, -1, -1, -1, 2, 4, 6, 8 };

inline std::int16_t Clamp16(std::int32_t Value) noexcept
{
    return static_cast<std::int16_t>(Value < -32768 ? -32768 : (Value > 32767 ? 32767 : Value));
}

inline void ResetImaState(std::int32_t& Index, std::int32_t& Predictor) noexcept
{
    Index = 0;
    Predictor = 0;
}

/// @brief MS-WAV IMA nibble step (bitwise formulation matching the stock WAV decoder).
inline std::int16_t ImaNibbleMs(std::uint8_t Nibble, std::int32_t& Index, std::int32_t& Predictor) noexcept
{
    const std::int32_t Step = KImaStepTable[static_cast<std::size_t>(Index)];
    std::int32_t Delta = Step >> 3;
    if ((Nibble & 4u) != 0u)
    {
        Delta += Step;
    }
    if ((Nibble & 2u) != 0u)
    {
        Delta += Step >> 1;
    }
    if ((Nibble & 1u) != 0u)
    {
        Delta += Step >> 2;
    }
    if ((Nibble & 8u) != 0u)
    {
        Delta = -Delta;
    }
    Predictor = Clamp16(Predictor + Delta);
    Index += KImaIndexTable[Nibble & 7u];
    Index = std::max(0, std::min(88, Index));
    return static_cast<std::int16_t>(Predictor);
}

/// @brief Westwood AUD IMA nibble step (`(step * magnitude) / 4 + step / 8`).
inline std::int16_t ImaNibbleWestwood(std::uint8_t Nibble, std::int32_t& Index, std::int32_t& Predictor) noexcept
{
    const std::int32_t Step = KImaStepTable[static_cast<std::size_t>(Index)];
    const std::int32_t Magnitude = static_cast<std::int32_t>(Nibble & 7u);
    std::int32_t Delta = (Step * Magnitude) / 4 + Step / 8;
    if ((Nibble & 8u) != 0u)
    {
        Delta = -Delta;
    }
    Predictor = Clamp16(Predictor + Delta);
    Index += KImaIndexTable[Nibble & 7u];
    Index = std::max(0, std::min(88, Index));
    return static_cast<std::int16_t>(Predictor);
}

/// @brief Decodes a standard WAV IMA-ADPCM block stream (4-byte per-channel headers, 4-byte
///        channel groups in the payload).
inline bool DecodeImaWavBlocks(const std::uint8_t* Data, std::size_t Size, std::uint32_t Channels,
    std::uint32_t BlockAlign, std::vector<std::int16_t>& Out, std::string* OutError)
{
    if (Channels == 0u || Channels > 2u || BlockAlign < 4u * Channels)
    {
        SetError(OutError, "Invalid IMA ADPCM block layout");
        return false;
    }
    if (Size == 0u)
    {
        return true;
    }

    const std::size_t HeaderSize = 4u * Channels;
    for (std::size_t Pos = 0; Pos < Size; Pos += BlockAlign)
    {
        const std::size_t BlockSize = std::min<std::size_t>(BlockAlign, Size - Pos);
        if (BlockSize < HeaderSize)
        {
            SetError(OutError, "Truncated IMA ADPCM block");
            return false;
        }
        const std::uint8_t* Block = Data + Pos;

        std::array<std::int32_t, 2> Index{ 0, 0 };
        std::array<std::int32_t, 2> Predictor{ 0, 0 };
        std::array<std::vector<std::int16_t>, 2> ChannelSamples;
        for (std::uint32_t Channel = 0; Channel < Channels; ++Channel)
        {
            Predictor[Channel] = ReadI16(Block + Channel * 4u);
            Index[Channel] = Block[Channel * 4u + 2u];
            if (Index[Channel] > 88)
            {
                SetError(OutError, "Invalid IMA ADPCM index");
                return false;
            }
            ChannelSamples[Channel].push_back(static_cast<std::int16_t>(Predictor[Channel]));
        }

        const std::size_t PayloadSize = BlockSize - HeaderSize;
        const std::size_t GroupSize = 4u * Channels;
        std::size_t Offset = 0u;
        while (Offset + GroupSize <= PayloadSize)
        {
            for (std::uint32_t Channel = 0; Channel < Channels; ++Channel)
            {
                for (std::size_t Byte = 0; Byte < 4u; ++Byte)
                {
                    const std::uint8_t Value = Block[HeaderSize + Offset + Channel * 4u + Byte];
                    ChannelSamples[Channel].push_back(ImaNibbleMs(static_cast<std::uint8_t>(Value & 0x0Fu), Index[Channel], Predictor[Channel]));
                    ChannelSamples[Channel].push_back(ImaNibbleMs(static_cast<std::uint8_t>(Value >> 4u), Index[Channel], Predictor[Channel]));
                }
            }
            Offset += GroupSize;
        }

        if (Channels == 1u)
        {
            // A trailing partial group (mono only) is still byte-aligned nibble data.
            for (; Offset < PayloadSize; ++Offset)
            {
                const std::uint8_t Value = Block[HeaderSize + Offset];
                ChannelSamples[0].push_back(ImaNibbleMs(static_cast<std::uint8_t>(Value & 0x0Fu), Index[0], Predictor[0]));
                ChannelSamples[0].push_back(ImaNibbleMs(static_cast<std::uint8_t>(Value >> 4u), Index[0], Predictor[0]));
            }
            Out.insert(Out.end(), ChannelSamples[0].begin(), ChannelSamples[0].end());
        }
        else
        {
            const std::size_t Frames = std::max(ChannelSamples[0].size(), ChannelSamples[1].size());
            for (std::size_t Frame = 0; Frame < Frames; ++Frame)
            {
                for (std::uint32_t Channel = 0; Channel < Channels; ++Channel)
                {
                    if (Frame < ChannelSamples[Channel].size())
                    {
                        Out.push_back(ChannelSamples[Channel][Frame]);
                    }
                }
            }
        }
    }
    return true;
}

/// @brief Converts `Count` 8-bit unsigned PCM bytes to 16-bit samples.
inline void AppendPcm8Unsigned(const std::uint8_t* Data, std::size_t Count, std::vector<std::int16_t>& Out)
{
    Out.reserve(Out.size() + Count);
    for (std::size_t Index = 0; Index < Count; ++Index)
    {
        Out.push_back(static_cast<std::int16_t>((static_cast<std::int32_t>(Data[Index]) - 128) * 256));
    }
}

inline void AppendPcm16Signed(const std::uint8_t* Data, std::size_t ByteCount, std::vector<std::int16_t>& Out)
{
    const std::size_t Count = ByteCount / 2u;
    Out.reserve(Out.size() + Count);
    for (std::size_t Index = 0; Index < Count; ++Index)
    {
        Out.push_back(ReadI16(Data + Index * 2u));
    }
}
} // namespace RA2AudioInternal

/// @brief Decodes a RIFF/WAVE file (PCM 8/16-bit and IMA-ADPCM 0x0011) into PCM16.
[[nodiscard]] inline bool TryDecodeWav(std::span<const std::uint8_t> Bytes, FPcm16Clip& Out,
    std::string* OutError = nullptr)
{
    using namespace RA2AudioInternal;

    Out = FPcm16Clip{};
    const std::uint8_t* Data = Bytes.data();
    const std::size_t Size   = Bytes.size();
    if (Data == nullptr || Size < 12u || std::memcmp(Data, "RIFF", 4u) != 0 || std::memcmp(Data + 8u, "WAVE", 4u) != 0)
    {
        SetError(OutError, "Not a RIFF/WAVE file");
        return false;
    }

    const std::uint8_t* Format = nullptr;
    std::size_t FormatSize = 0u;
    const std::uint8_t* AudioData = nullptr;
    std::size_t AudioSize = 0u;

    std::size_t Cursor = 12u;
    while (Cursor + 8u <= Size)
    {
        const std::uint8_t* ChunkId = Data + Cursor;
        const std::uint32_t ChunkSize = ReadU32(Data + Cursor + 4u);
        const std::size_t BodyStart = Cursor + 8u;
        if (static_cast<std::uint64_t>(BodyStart) + ChunkSize > Size)
        {
            SetError(OutError, "Truncated RIFF chunk");
            return false;
        }
        if (std::memcmp(ChunkId, "fmt ", 4u) == 0)
        {
            Format = Data + BodyStart;
            FormatSize = ChunkSize;
        }
        else if (std::memcmp(ChunkId, "data", 4u) == 0)
        {
            AudioData = Data + BodyStart;
            AudioSize = ChunkSize;
        }
        Cursor = BodyStart + ChunkSize + (ChunkSize & 1u);
    }
    if (Format == nullptr || FormatSize < 16u || AudioData == nullptr)
    {
        SetError(OutError, "Missing fmt/data chunk");
        return false;
    }

    std::uint16_t FormatTag = ReadU16(Format + 0u);
    const std::uint16_t Channels = ReadU16(Format + 2u);
    const std::uint32_t SampleRate = ReadU32(Format + 4u);
    const std::uint16_t BlockAlign = ReadU16(Format + 12u);
    const std::uint16_t BitsPerSample = ReadU16(Format + 14u);
    if (FormatTag == 0xFFFEu && FormatSize >= 40u)
    {
        FormatTag = ReadU16(Format + 24u); // WAVEFORMATEXTENSIBLE SubFormat first word
    }
    if (Channels == 0u || Channels > 2u || SampleRate == 0u)
    {
        SetError(OutError, "Invalid WAV format");
        return false;
    }

    Out.SampleRate = SampleRate;
    Out.Channels = Channels;

    if (FormatTag == 1u)
    {
        if (BitsPerSample == 8u)
        {
            AppendPcm8Unsigned(AudioData, AudioSize, Out.Samples);
        }
        else if (BitsPerSample == 16u)
        {
            if ((AudioSize % (2u * Channels)) != 0u)
            {
                SetError(OutError, "Incomplete 16-bit PCM frame");
                return false;
            }
            AppendPcm16Signed(AudioData, AudioSize, Out.Samples);
        }
        else
        {
            SetError(OutError, "Unsupported PCM bit depth");
            return false;
        }
    }
    else if (FormatTag == 0x0011u)
    {
        if (BitsPerSample != 4u || BlockAlign == 0u)
        {
            SetError(OutError, "Invalid IMA-ADPCM format");
            return false;
        }
        if (!DecodeImaWavBlocks(AudioData, AudioSize, Channels, BlockAlign, Out.Samples, OutError))
        {
            Out = FPcm16Clip{};
            return false;
        }
    }
    else
    {
        SetError(OutError, "Unsupported WAV format tag");
        return false;
    }

    if (Out.Samples.empty())
    {
        SetError(OutError, "Decoded WAV has no samples");
        return false;
    }
    return true;
}

// ── Westwood AUD ───────────────────────────────────────────────────────────────────────────────

/// @brief Decodes a Westwood `.aud` sample (12-byte header + 8-byte `0xDEAF` chunk headers).
///
/// Codec 0 = PCM, 1 = Westwood delta (8-bit), 99 = IMA-ADPCM (the format every shipped RA2
/// `.aud` uses). IMA state (predictor/index) persists across chunks, exactly like the original.
[[nodiscard]] inline bool TryDecodeAud(std::span<const std::uint8_t> Bytes, FPcm16Clip& Out,
    std::string* OutError = nullptr)
{
    using namespace RA2AudioInternal;

    Out = FPcm16Clip{};
    const std::uint8_t* Data = Bytes.data();
    const std::size_t Size   = Bytes.size();
    if (Data == nullptr || Size < 12u)
    {
        SetError(OutError, "Truncated AUD header");
        return false;
    }

    const std::uint16_t SampleRate = ReadU16(Data + 0u);
    const std::uint32_t DataSize   = ReadU32(Data + 2u);
    const std::uint32_t OutputSize = ReadU32(Data + 6u);
    const std::uint8_t Flags       = Data[10];
    const std::uint8_t Codec       = Data[11];

    if (SampleRate == 0u || DataSize == 0u || (Flags & 0xFCu) != 0u
        || static_cast<std::uint64_t>(12u) + DataSize > Size
        || static_cast<std::uint64_t>(OutputSize) > static_cast<std::uint64_t>(DataSize) * 8ull + 4096ull)
    {
        SetError(OutError, "Invalid AUD header");
        return false;
    }
    if (Codec != 0u && Codec != 1u && Codec != 99u)
    {
        SetError(OutError, "Unsupported AUD codec");
        return false;
    }
    if (Codec == 1u && (Flags & 0x02u) != 0u)
    {
        SetError(OutError, "Westwood delta requires 8-bit samples");
        return false;
    }

    const std::uint32_t Channels = ((Flags & 0x01u) != 0u) ? 2u : 1u;
    const bool b16Bit = (Flags & 0x02u) != 0u;
    Out.SampleRate = SampleRate;
    Out.Channels = static_cast<std::uint16_t>(Channels);

    const std::uint8_t* Payload = Data + 12u;
    const std::size_t PayloadSize = DataSize;

    if (Codec == 0u)
    {
        if (b16Bit)
        {
            AppendPcm16Signed(Payload, PayloadSize, Out.Samples);
        }
        else
        {
            AppendPcm8Unsigned(Payload, PayloadSize, Out.Samples);
        }
        return !Out.Samples.empty();
    }

    // Codecs 1 and 99: chunks of [u16 compressedSize][u16 uncompressedSize][u32 0xDEAF][payload].
    if (Codec == 1u)
    {
        std::size_t Cursor = 0u;
        std::int32_t Accumulator = 0;
        while (Cursor + 8u <= PayloadSize)
        {
            const std::uint32_t CompressedSize = ReadU16(Payload + Cursor + 0u);
            const std::uint32_t UncompressedSize = ReadU16(Payload + Cursor + 2u);
            const std::uint32_t Marker = ReadU32(Payload + Cursor + 4u);
            if (Marker != KAudioAudChunkMarker || CompressedSize == 0u || Cursor + 8u + CompressedSize > PayloadSize)
            {
                break;
            }
            const std::uint8_t* Chunk = Payload + Cursor + 8u;
            if (CompressedSize == UncompressedSize)
            {
                AppendPcm8Unsigned(Chunk, CompressedSize, Out.Samples);
            }
            else
            {
                std::uint32_t Produced = 0u;
                for (std::uint32_t Index = 0; Index < CompressedSize && Produced < UncompressedSize; ++Index)
                {
                    const std::int8_t Delta = static_cast<std::int8_t>(Chunk[Index]);
                    Accumulator = (Accumulator + static_cast<std::int32_t>(Delta)) & 0xFF;
                    Out.Samples.push_back(static_cast<std::int16_t>((Accumulator - 128) * 256));
                    ++Produced;
                }
            }
            Cursor += 8u + CompressedSize;
        }
        return !Out.Samples.empty();
    }

    // Codec 99: IMA-ADPCM nibble stream with persistent state across chunks.
    std::size_t Cursor = 0u;
    bool bSawChunk = false;
    std::array<std::int32_t, 2> Index{ 0, 0 };
    std::array<std::int32_t, 2> Predictor{ 0, 0 };
    std::uint32_t SampleCounter = 0u;
    const std::uint32_t TargetSamples = b16Bit ? (OutputSize / 2u) : OutputSize;
    while (Cursor + 8u <= PayloadSize && (TargetSamples == 0u || Out.Samples.size() < TargetSamples))
    {
        const std::uint32_t CompressedSize = ReadU16(Payload + Cursor + 0u);
        const std::uint32_t UncompressedSize = ReadU16(Payload + Cursor + 2u);
        const std::uint32_t Marker = ReadU32(Payload + Cursor + 4u);
        if (Marker != KAudioAudChunkMarker || CompressedSize == 0u || Cursor + 8u + CompressedSize > PayloadSize)
        {
            break;
        }
        bSawChunk = true;
        const std::uint8_t* Chunk = Payload + Cursor + 8u;
        if (CompressedSize == UncompressedSize)
        {
            // Stored without compression by the encoder.
            if (b16Bit)
            {
                AppendPcm16Signed(Chunk, CompressedSize, Out.Samples);
            }
            else
            {
                AppendPcm8Unsigned(Chunk, CompressedSize, Out.Samples);
            }
        }
        else
        {
            for (std::uint32_t Byte = 0; Byte < CompressedSize; ++Byte)
            {
                const std::uint8_t Value = Chunk[Byte];
                for (const std::uint8_t Nibble : { static_cast<std::uint8_t>(Value & 0x0Fu), static_cast<std::uint8_t>(Value >> 4u) })
                {
                    const std::uint32_t Channel = (Channels == 2u) ? (SampleCounter & 1u) : 0u;
                    const std::int16_t Sample = ImaNibbleWestwood(Nibble, Index[Channel], Predictor[Channel]);
                    if (b16Bit)
                    {
                        Out.Samples.push_back(Sample);
                    }
                    else
                    {
                        Out.Samples.push_back(static_cast<std::int16_t>(Sample));
                    }
                    ++SampleCounter;
                }
            }
        }
        Cursor += 8u + CompressedSize;
    }
    if (!bSawChunk)
    {
        SetError(OutError, "No valid AUD chunk");
        Out = FPcm16Clip{};
        return false;
    }
    // The header's uncompressed size is authoritative. A final partial chunk can decode one
    // sample short (e.g. 391 compressed bytes -> 782 nibbles for a 783-sample declaration), so
    // the tail is zero-padded exactly as the original output buffer is.
    if (TargetSamples != 0u)
    {
        if (Out.Samples.size() < TargetSamples)
        {
            Out.Samples.resize(TargetSamples, 0);
        }
        else if (Out.Samples.size() > TargetSamples)
        {
            Out.Samples.resize(TargetSamples);
        }
    }
    return !Out.Samples.empty();
}

/// @brief Auto-detects a loose audio file: RIFF/WAVE or Westwood AUD.
[[nodiscard]] inline bool TryDecodeAudio(std::span<const std::uint8_t> Bytes, FPcm16Clip& Out,
    std::string* OutError = nullptr)
{
    if (Bytes.size() >= 4u && std::memcmp(Bytes.data(), "RIFF", 4u) == 0)
    {
        return TryDecodeWav(Bytes, Out, OutError);
    }
    return TryDecodeAud(Bytes, Out, OutError);
}

// ── audio.idx / audio.bag (GABA v2) ────────────────────────────────────────────────────────────

struct FRA2AudioBagEntry
{
    std::string Name;
    std::uint32_t Offset = 0;
    std::uint32_t Size = 0;
    std::uint32_t SampleRate = 0;
    std::uint32_t Flags = 0;
    std::uint32_t BlockSize = 0;
};

/// @brief Decodes one bag entry's payload according to its flags (12/13 = IMA, 6/7 = PCM16).
[[nodiscard]] inline bool TryDecodeAudioBagEntry(const std::uint8_t* Payload, std::size_t PayloadSize,
    std::uint32_t Flags, std::uint32_t SampleRate, std::uint32_t BlockSize, FPcm16Clip& Out,
    std::string* OutError = nullptr)
{
    using namespace RA2AudioInternal;

    Out = FPcm16Clip{};
    if (Payload == nullptr || SampleRate == 0u)
    {
        SetError(OutError, "Invalid bag audio entry");
        return false;
    }
    const std::uint32_t Channels = ((Flags & 0x01u) != 0u) ? 2u : 1u;
    Out.SampleRate = SampleRate;
    Out.Channels = static_cast<std::uint16_t>(Channels);

    if (Flags == 12u || Flags == 13u)
    {
        if (BlockSize < 4u * Channels || !DecodeImaWavBlocks(Payload, PayloadSize, Channels, BlockSize, Out.Samples, OutError))
        {
            Out = FPcm16Clip{};
            return false;
        }
    }
    else if (Flags == 6u || Flags == 7u)
    {
        AppendPcm16Signed(Payload, PayloadSize, Out.Samples);
    }
    else
    {
        SetError(OutError, "Unsupported bag audio codec");
        return false;
    }
    if (Out.Samples.empty())
    {
        SetError(OutError, "Decoded bag entry has no samples");
        return false;
    }
    return true;
}

/// @brief Parsed `audio.idx` plus the matching `audio.bag` bytes.
///
/// `audio.idx` (`language/audio/audio.idx`, 41,520 bytes) is GABA v2: 12-byte header followed
/// by `count` 36-byte records `{ char name[16]; u32 offset, size, rate, flags, blockSize }`.
class FRA2AudioBag
{
public:
    /// @brief Parses the GABA v2 index and keeps a private copy of the bag bytes.
    [[nodiscard]] bool TryParse(std::span<const std::uint8_t> IndexBytes, std::span<const std::uint8_t> InBagBytes,
        std::string* OutError = nullptr)
    {
        using namespace RA2AudioInternal;

        *this = FRA2AudioBag{};
        if (IndexBytes.size() < 12u || std::memcmp(IndexBytes.data(), "GABA", 4u) != 0)
        {
            SetError(OutError, "Invalid audio index magic");
            return false;
        }
        const std::uint32_t Version = ReadU32(IndexBytes.data() + 4u);
        const std::uint32_t Count = ReadU32(IndexBytes.data() + 8u);
        if (Version != KAudioBagMagicVersion || Count > 100000u
            || IndexBytes.size() != 12u + static_cast<std::size_t>(Count) * 36u)
        {
            SetError(OutError, "Unsupported audio index version or size");
            return false;
        }

        BagBytes = std::vector<std::uint8_t>(InBagBytes.begin(), InBagBytes.end());
        Entries.clear();
        Entries.reserve(Count);
        Lookup.clear();
        Lookup.reserve(static_cast<std::size_t>(Count) * 2u);

        for (std::uint32_t Index = 0; Index < Count; ++Index)
        {
            const std::uint8_t* Record = IndexBytes.data() + 12u + static_cast<std::size_t>(Index) * 36u;
            FRA2AudioBagEntry Entry;
            for (std::size_t Char = 0; Char < 16u && Record[Char] != 0u; ++Char)
            {
                Entry.Name.push_back(static_cast<char>(Record[Char]));
            }
            Entry.Offset    = ReadU32(Record + 16u);
            Entry.Size      = ReadU32(Record + 20u);
            Entry.SampleRate = ReadU32(Record + 24u);
            Entry.Flags     = ReadU32(Record + 28u);
            Entry.BlockSize = ReadU32(Record + 32u);

            if (Entry.Name.empty() || static_cast<std::uint64_t>(Entry.Offset) + Entry.Size > BagBytes.size()
                || Entry.SampleRate < 8000u || Entry.SampleRate > 192000u)
            {
                SetError(OutError, "Invalid audio bag entry");
                *this = FRA2AudioBag{};
                return false;
            }
            const std::string Key = ToLowerAscii(Entry.Name);
            if (Lookup.find(Key) != Lookup.end())
            {
                SetError(OutError, "Duplicate audio bag entry");
                *this = FRA2AudioBag{};
                return false;
            }
            Lookup.emplace(Key, Entries.size());
            Entries.push_back(std::move(Entry));
        }
        return true;
    }

    [[nodiscard]] const FRA2AudioBagEntry* Find(std::string_view Name) const noexcept
    {
        const auto It = Lookup.find(ToLowerAscii(Name));
        if (It == Lookup.end())
        {
            return nullptr;
        }
        return &Entries[It->second];
    }

    [[nodiscard]] bool TryDecode(std::string_view Name, FPcm16Clip& Out, std::string* OutError = nullptr) const
    {
        const FRA2AudioBagEntry* Entry = Find(Name);
        if (Entry == nullptr)
        {
            RA2AudioInternal::SetError(OutError, "Audio bag entry not found");
            return false;
        }
        return TryDecodeAudioBagEntry(BagBytes.data() + Entry->Offset, Entry->Size, Entry->Flags,
            Entry->SampleRate, Entry->BlockSize, Out, OutError);
    }

    [[nodiscard]] const std::vector<FRA2AudioBagEntry>& GetEntries() const noexcept { return Entries; }
    [[nodiscard]] const std::vector<std::uint8_t>& GetBagBytes() const noexcept { return BagBytes; }
    [[nodiscard]] std::size_t GetEntryCount() const noexcept { return Entries.size(); }
    [[nodiscard]] bool IsValid() const noexcept { return !Entries.empty(); }

    void Clear() noexcept
    {
        BagBytes.clear();
        Entries.clear();
        Lookup.clear();
    }

private:
    [[nodiscard]] static std::string ToLowerAscii(std::string_view Value)
    {
        std::string Result;
        Result.reserve(Value.size());
        for (const char Character : Value)
        {
            Result.push_back((Character >= 'A' && Character <= 'Z') ? static_cast<char>(Character - 'A' + 'a') : Character);
        }
        return Result;
    }

    std::vector<std::uint8_t> BagBytes;
    std::vector<FRA2AudioBagEntry> Entries;
    std::unordered_map<std::string, std::size_t> Lookup;
};

} // namespace ClassicRTS::RA2::Assets
