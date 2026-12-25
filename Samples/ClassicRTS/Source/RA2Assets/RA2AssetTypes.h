// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Shared value types for the ClassicRTS RA2 native asset pipeline.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ClassicRTS::RA2::Assets
{

/// @brief Straight (non-premultiplied) 8-bit RGB colour.
struct FRgb8
{
    std::uint8_t R = 0;
    std::uint8_t G = 0;
    std::uint8_t B = 0;

    [[nodiscard]] constexpr bool operator==(const FRgb8&) const noexcept = default;
};

/// @brief An 8-bit indexed + RGBA decoded image.
///
/// `OffsetX`/`OffsetY` are the anchor of the image's top-left pixel in the parent canvas
/// coordinate space (for example the SHP frame crop origin or a TMP cell's extra-pixel
/// origin). The presentation layer can blit at `Target + Offset`.
struct FRgbaImage
{
    std::uint32_t Width   = 0;
    std::uint32_t Height  = 0;
    std::int32_t  OffsetX = 0;
    std::int32_t  OffsetY = 0;
    /// Row-major RGBA8, exactly `Width * Height * 4` bytes when valid.
    std::vector<std::uint8_t> Pixels;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Width != 0u && Height != 0u
            && Pixels.size() == static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height) * 4u;
    }

    [[nodiscard]] bool IsEmpty() const noexcept { return Pixels.empty() || Width == 0u || Height == 0u; }

    void Reset() noexcept
    {
        Width   = 0;
        Height  = 0;
        OffsetX = 0;
        OffsetY = 0;
        Pixels.clear();
    }

    /// @brief Allocates a fully transparent image. Invalid (zero) dimensions clear the image.
    void Allocate(std::uint32_t InWidth, std::uint32_t InHeight, std::int32_t InOffsetX = 0, std::int32_t InOffsetY = 0)
    {
        Width   = InWidth;
        Height  = InHeight;
        OffsetX = InOffsetX;
        OffsetY = InOffsetY;
        if (InWidth == 0u || InHeight == 0u)
        {
            Width  = 0;
            Height = 0;
            Pixels.clear();
            return;
        }
        Pixels.assign(static_cast<std::size_t>(InWidth) * static_cast<std::size_t>(InHeight) * 4u, 0u);
    }

    [[nodiscard]] std::uint8_t* Pixel(std::uint32_t X, std::uint32_t Y) noexcept
    {
        if (X >= Width || Y >= Height)
        {
            return nullptr;
        }
        return Pixels.data() + (static_cast<std::size_t>(Y) * Width + X) * 4u;
    }

    [[nodiscard]] const std::uint8_t* Pixel(std::uint32_t X, std::uint32_t Y) const noexcept
    {
        if (X >= Width || Y >= Height)
        {
            return nullptr;
        }
        return Pixels.data() + (static_cast<std::size_t>(Y) * Width + X) * 4u;
    }

    /// @brief Writes an opaque pixel (bounds checked, alpha ignored when out of range).
    void SetPixel(std::uint32_t X, std::uint32_t Y, FRgb8 Color, std::uint8_t Alpha = 255u) noexcept
    {
        std::uint8_t* Dst = Pixel(X, Y);
        if (Dst == nullptr)
        {
            return;
        }
        Dst[0] = Color.R;
        Dst[1] = Color.G;
        Dst[2] = Color.B;
        Dst[3] = Alpha;
    }
};

/// @brief Interleaved signed 16-bit PCM clip, ready for `Maho::IAudioService::CreateClipFromPcm16`.
struct FPcm16Clip
{
    std::uint32_t SampleRate = 0;
    std::uint16_t Channels   = 0;
    std::vector<std::int16_t> Samples;

    [[nodiscard]] bool IsValid() const noexcept
    {
        return SampleRate != 0u && Channels != 0u && !Samples.empty()
            && (Samples.size() % Channels) == 0u;
    }

    [[nodiscard]] std::size_t GetFrameCount() const noexcept
    {
        return (Channels == 0u) ? 0u : Samples.size() / Channels;
    }

    [[nodiscard]] double GetDurationSeconds() const noexcept
    {
        return (SampleRate == 0u) ? 0.0 : static_cast<double>(GetFrameCount()) / static_cast<double>(SampleRate);
    }
};

/// @brief 256-entry palette. Index 0 is the transparent sentinel for SHP/TMP/PCX art; its stored
///        RGB value is preserved (RA2 ships a distinctive blue) and never forced to black.
struct FPalette256
{
    std::array<FRgb8, 256> Colors{};

    [[nodiscard]] const FRgb8& operator[](std::uint8_t Index) const noexcept { return Colors[Index]; }
    [[nodiscard]] FRgb8& operator[](std::uint8_t Index) noexcept { return Colors[Index]; }
};

} // namespace ClassicRTS::RA2::Assets
