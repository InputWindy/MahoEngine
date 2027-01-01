// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Asset/AssetTypes.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::ComputeBake
{
struct FDataCodec
{
    std::string_view TypeTag;
    std::size_t MaxBytes{};
    // Check the wire format, checksum, requested version and semantic bounds.
    // Called on cached source and on fresh output, without retaining the span.
    std::function<bool(std::span<const std::byte>)> Accept;
    // Called only on a miss. Capture the immutable input or a completed result.
    std::function<bool(std::vector<std::byte>&, std::string&)> Encode;
    // Optional producer protocol discriminator for the local source cache.
    // Never a replacement for Accept's validation of the domain payload.
    std::uint64_t ProducerRevision{};
};

struct FDataProduct
{
    FAssetGuid Guid;
    std::filesystem::path Source, Asset;
    bool ReusedSource{}, ReusedPackage{}, RejectedPackage{};
};

// Synchronous. Concurrent writes to the same destination fail before invoking
// either callback. Callbacks own immutable inputs and must not modify output
// paths. Source and Content belong to the tool. Keep the optional trusted DDC
// outside both. On failure Product and the last runtime asset stay unchanged.
[[nodiscard]] bool CookData(const FDataCodec& Codec, std::string_view Name,
                            const std::filesystem::path& Root, const std::filesystem::path& Cache,
                            FDataProduct& Product, std::string& Error);
}
