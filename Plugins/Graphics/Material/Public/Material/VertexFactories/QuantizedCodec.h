// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>

namespace Maho
{
struct FStaticMeshVertex;

// One object-space domain shared by all vertices that must meet at a seam.
// The fourth position lane is available to the producer for a domain index.
struct FQuantizedBounds
{
    std::array<float, 3> Min{}, Extent{};
};
struct FQuantizedPosition
{
    std::uint16_t X = 0, Y = 0, Z = 0, Pad = 0;
};
struct FQuantizedNormal
{
    std::int16_t X = 0, Y = 0;
};
struct FQuantizedUV
{
    std::uint16_t X = 0, Y = 0;
};
// Optional second UV and linear vertex tint. This is also the GPU upload
// layout: unpackHalf2x16 followed by unpackUnorm4x8. Empty input is neutral.
struct FPackedVertexChannels
{
    FQuantizedUV UV1{};
    std::uint32_t Color = 0xffffffffu;
};
static_assert(sizeof(FPackedVertexChannels) == 8 && offsetof(FPackedVertexChannels, Color) == 4);
static_assert(sizeof(FQuantizedPosition) == 8 && offsetof(FQuantizedPosition, Pad) == 6);
static_assert(sizeof(FQuantizedNormal) == 4 && sizeof(FQuantizedUV) == 4);
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

namespace QuantizedVertexDetail
{
// Binary32 to binary16, round to nearest with ties to even. Reject any UV
// that would encode as infinity or NaN. Preserve the sign of rounded zero.
[[nodiscard]] inline bool EncodeHalf(float Value, std::uint16_t& Out) noexcept
{
    const auto Bits = std::bit_cast<std::uint32_t>(Value);
    const auto Magnitude = Bits & 0x7fffffffu;
    if (Magnitude >= 0x477ff000u) return false; // 65520 is halfway to overflow
    const auto Sign = (Bits >> 16) & 0x8000u;
    const auto Exponent = Magnitude >> 23;
    if (Exponent < 102u)
    {
        Out = static_cast<std::uint16_t>(Sign);
        return true;
    }
    // A half subnormal is an integer multiple of 2^-24. Shift the
    // implicit leading bit too. A carry may produce the first normal.
    const bool Subnormal = Exponent < 113u;
    const auto Shift = Subnormal ? 126u - Exponent : 13u;
    const auto Base = Subnormal ? 0u : (Exponent - 112u) << 10;
    const auto Fraction = (Bits & 0x7fffffu) | (Subnormal ? 0x800000u : 0u);
    const auto Bias = (1u << (Shift - 1u)) - 1u + ((Fraction >> Shift) & 1u);
    Out = static_cast<std::uint16_t>(Sign | (Base + ((Fraction + Bias) >> Shift)));
    return true;
}

[[nodiscard]] inline float DecodeHalf(std::uint16_t Value) noexcept
{
    const auto Sign = std::uint32_t{Value & 0x8000u} << 16;
    const auto Exponent = (Value >> 10) & 31u;
    const auto Fraction = Value & 1023u;
    if (!Exponent)
    {
        const float Unit = static_cast<float>(Fraction) * 0x1p-24f;
        return Sign ? -Unit : Unit;
    }
    const auto Biased = Exponent == 31u ? 255u : Exponent + 112u;
    return std::bit_cast<float>(Sign | (Biased << 23) | (Fraction << 13));
}

[[nodiscard]] inline bool EncodePosition(float Value, float Min, float Extent, std::uint16_t& Out) noexcept
{
    if (!std::isfinite(Value) || !std::isfinite(Min) || !std::isfinite(Extent)
        || Value < Min || Extent < 0) return false;
    if (Extent == 0)
    {
        Out = 0;
        return Value == Min;
    }
    // A producer typically computes Extent = Max - Min in binary32. Allow
    // that one rounding at the high endpoint, without clamping bad domains.
    constexpr double Limit = std::numeric_limits<float>::max();
    const double Delta = static_cast<double>(Value) - Min;
    if (static_cast<double>(Min) + Extent > Limit || Delta > Limit || static_cast<float>(Delta) > Extent)
        return false;
    Out = Delta >= Extent ? std::uint16_t{65535} : static_cast<std::uint16_t>(Delta * 65535.0 / Extent + 0.5);
    return true;
}

[[nodiscard]] inline bool EncodeNormal(const float (&Normal)[3], FQuantizedNormal& Out) noexcept
{
    // Euclidean normalization cancels in the octahedral projection. Compute
    // L1 in double so even a sum of three large finite floats stays finite.
    const double X = Normal[0], Y = Normal[1], Z = Normal[2];
    const double Length = std::abs(X) + std::abs(Y) + std::abs(Z);
    if (!(Length > 0) || !std::isfinite(Length)) return false;
    const auto Snap = [](double V) { return static_cast<std::int16_t>(V * 32767.0 + (V < 0 ? -.5 : .5)); };
    if (Z < 0)
    {
        Out.X = Snap((1 - std::abs(Y) / Length) * (X < 0 ? -1 : 1));
        Out.Y = Snap((1 - std::abs(X) / Length) * (Y < 0 ? -1 : 1));
    }
    else Out = {Snap(X / Length), Snap(Y / Length)};
    return true;
}
} // namespace QuantizedVertexDetail

// Culling and deformation validation use the same grid as the vertex stream.
// Pad is zero on success. A rejected position leaves Out unchanged.
[[nodiscard]] inline bool QuantizePosition(std::span<const float, 3> Values,
    const FQuantizedBounds& Bounds, FQuantizedPosition& Out) noexcept
{
    using QuantizedVertexDetail::EncodePosition;
    FQuantizedPosition P;
    if (!EncodePosition(Values[0], Bounds.Min[0], Bounds.Extent[0], P.X)
        || !EncodePosition(Values[1], Bounds.Min[1], Bounds.Extent[1], P.Y)
        || !EncodePosition(Values[2], Bounds.Min[2], Bounds.Extent[2], P.Z)) return false;
    Out = P;
    return true;
}

[[nodiscard]] inline bool QuantizeNormal(const float (&Normal)[3], FQuantizedNormal& Out) noexcept
{
    return QuantizedVertexDetail::EncodeNormal(Normal, Out);
}

// Include Asset/AssetFormat.h at the call site. Deferred instantiation keeps
// the Material interface independent of Asset. Tangents are a separate stream.
// On success Pad is zero. Failure leaves all three output records unchanged.
template<class Vertex> requires std::is_same_v<Vertex, FStaticMeshVertex>
[[nodiscard]] inline bool QuantizeVertex(const Vertex& V, const FQuantizedBounds& Bounds,
    FQuantizedPosition& Position, FQuantizedNormal& Normal, FQuantizedUV& UV) noexcept
{
    using namespace QuantizedVertexDetail;
    FQuantizedPosition P;
    FQuantizedNormal N;
    FQuantizedUV T;
    if (!QuantizePosition(V.Position, Bounds, P)
        || !EncodeNormal(V.Normal, N)
        || !EncodeHalf(V.UV0[0], T.X) || !EncodeHalf(V.UV0[1], T.Y)) return false;
    Position = P;
    Normal = N;
    UV = T;
    return true;
}

[[nodiscard]] inline std::array<float, 3> DecodeQuantizedPosition(
    FQuantizedPosition Position, const FQuantizedBounds& Bounds) noexcept
{
    constexpr float Inv = 1.f / 65535.f;
    return {Bounds.Min[0] + (Position.X * Inv) * Bounds.Extent[0],
            Bounds.Min[1] + (Position.Y * Inv) * Bounds.Extent[1],
            Bounds.Min[2] + (Position.Z * Inv) * Bounds.Extent[2]};
}

[[nodiscard]] inline std::array<float, 3> DecodeQuantizedNormal(FQuantizedNormal Normal) noexcept
{
    constexpr float Inv = 1.f / 32767.f;
    float X = Normal.X * Inv, Y = Normal.Y * Inv;
    const float Z = 1.f - std::abs(X) - std::abs(Y);
    if (Z < 0)
    {
        const float FoldX = (1.f - std::abs(Y)) * (X < 0 ? -1.f : 1.f);
        Y = (1.f - std::abs(X)) * (Y < 0 ? -1.f : 1.f);
        X = FoldX;
    }
    const float Scale = 1.f / std::sqrt(X*X + Y*Y + Z*Z);
    return {X*Scale, Y*Scale, Z*Scale};
}

[[nodiscard]] inline bool PackVertexChannels(const std::array<float, 2>& UV1,
    const std::array<float, 4>& Color, FPackedVertexChannels& Out) noexcept
{
    FPackedVertexChannels Temp{};
    if (!QuantizedVertexDetail::EncodeHalf(UV1[0], Temp.UV1.X)
        || !QuantizedVertexDetail::EncodeHalf(UV1[1], Temp.UV1.Y)) return false;
    Temp.Color = 0;
    for (unsigned C = 0; C < 4; ++C)
    {
        if (!(Color[C] >= 0.f && Color[C] <= 1.f)) return false;
        Temp.Color |= static_cast<std::uint32_t>(Color[C] * 255.f + .5f) << (8 * C);
    }
    Out = Temp;
    return true;
}

[[nodiscard]] inline std::array<float, 2> DecodeQuantizedUV(FQuantizedUV UV) noexcept
{
    return {QuantizedVertexDetail::DecodeHalf(UV.X), QuantizedVertexDetail::DecodeHalf(UV.Y)};
}
} // namespace Maho
