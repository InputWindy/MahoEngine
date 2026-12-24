// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Private LZ4 block compression/decompression helper for `.masset` chunk payloads.
#pragma once

#include <Asset/AssetTypes.h>

#include <lz4.h>
#include <lz4hc.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

namespace Maho::AssetDetail
{

[[nodiscard]] inline bool CompressChunkBytes(std::span<const std::byte> Raw,
    EAssetCompressionType Requested,
    EAssetCompressionType& OutActual,
    std::vector<std::byte>& OutStored)
{
    OutStored.clear();
    OutActual = EAssetCompressionType::None;

    if (Raw.empty())
    {
        return true;
    }

    if (Requested == EAssetCompressionType::LZ4
        && Raw.size() <= static_cast<std::size_t>(LZ4_MAX_INPUT_SIZE))
    {
        const int SrcSize = static_cast<int>(Raw.size());
        const int MaxDst  = LZ4_compressBound(SrcSize);
        if (MaxDst > 0)
        {
            std::vector<std::byte> Tmp(static_cast<std::size_t>(MaxDst));
            const int Written = LZ4_compress_default(
                reinterpret_cast<const char*>(Raw.data()),
                reinterpret_cast<char*>(Tmp.data()),
                SrcSize,
                MaxDst);
            if (Written > 0 && static_cast<std::size_t>(Written) < Raw.size())
            {
                Tmp.resize(static_cast<std::size_t>(Written));
                OutStored = std::move(Tmp);
                OutActual = EAssetCompressionType::LZ4;
                return true;
            }
        }
    }

    // Fallback to raw storage when uncompressed or incompressible.
    OutStored.assign(Raw.begin(), Raw.end());
    OutActual = EAssetCompressionType::None;
    return true;
}

[[nodiscard]] inline bool DecompressChunkBytes(std::span<const std::byte> Stored,
    EAssetCompressionType Compression,
    std::uint64_t ExpectedUncompressedSize,
    std::uint64_t ExpectedHash64,
    std::vector<std::byte>& OutRaw,
    std::string& OutError)
{
    OutRaw.clear();
    if (ExpectedUncompressedSize > static_cast<std::uint64_t>(512u * 1024u * 1024u))
    {
        OutError = "chunk uncompressed size exceeds 512 MiB safety limit";
        return false;
    }

    if (Compression == EAssetCompressionType::None)
    {
        if (Stored.size() != ExpectedUncompressedSize)
        {
            OutError = "uncompressed chunk size mismatch";
            return false;
        }
        OutRaw.assign(Stored.begin(), Stored.end());
    }
    else if (Compression == EAssetCompressionType::LZ4)
    {
        if (ExpectedUncompressedSize == 0u)
        {
            OutRaw.clear();
        }
        else
        {
            if (Stored.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())
                || ExpectedUncompressedSize > static_cast<std::uint64_t>(std::numeric_limits<int>::max()))
            {
                OutError = "LZ4 chunk size exceeds int32 range";
                return false;
            }
            OutRaw.resize(static_cast<std::size_t>(ExpectedUncompressedSize));
            const int Decoded = LZ4_decompress_safe(
                reinterpret_cast<const char*>(Stored.data()),
                reinterpret_cast<char*>(OutRaw.data()),
                static_cast<int>(Stored.size()),
                static_cast<int>(ExpectedUncompressedSize));
            if (Decoded < 0 || static_cast<std::uint64_t>(Decoded) != ExpectedUncompressedSize)
            {
                OutRaw.clear();
                OutError = "LZ4_decompress_safe failed";
                return false;
            }
        }
    }
    else
    {
        OutError = "unsupported chunk compression type";
        return false;
    }

    if (ExpectedHash64 != 0u)
    {
        const std::uint64_t ActualHash = ComputeAssetHash64(OutRaw.data(), OutRaw.size());
        if (ActualHash != ExpectedHash64)
        {
            OutRaw.clear();
            OutError = "chunk content hash mismatch";
            return false;
        }
    }
    return true;
}

} // namespace Maho::AssetDetail
