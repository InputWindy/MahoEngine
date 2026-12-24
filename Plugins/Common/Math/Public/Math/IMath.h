// Adapted from Maho2 (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
/// @file
/// @brief Self-contained C++20 math library for 2D / 2.5D / 3D engines:
///        - Single-precision (D2 relative / GPU / physics) vectors, quaternions, matrices, boxes,
///          planes, frustums, and rays
///        - Double-precision (D1 absolute LWC simulation) vectors and boxes (`FVec2d`, `FVec3d`, `FBox2d`, `FBox3d`)
///        - Pure mathematical multi-dimensional transforms (`FTransform2D`, `FTransform2_5D`, `FTransform3D` / `FTransform`)
///        - Graphics-API-agnostic projection helpers (`EClipDepthRangeType`, `EClipYOrientationType`)
///
/// Conventions (right-handed, column-major):
///   - Default 3D world space: right-handed, `+X` right, `+Y` up, `-Z` forward.
///   - Default 2D world space: `+X` right, `+Y` up (or screen-space as chosen by consumer).
///   - `FMat4` stores columns contiguously (`M[Col * 4 + Row]`), memcpy-ready for GPU buffers.
///   - All box/AABB types default-construct to an EMPTY invalid box (`Min > Max`), so `Encapsulate()`
///     never silently drags bounds toward the origin `(0, 0, 0)`.
///   - Zero third-party or OS/graphics SDK dependencies.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace Maho
{

inline constexpr float  KPi            = 3.14159265358979323846f;
inline constexpr float  KTwoPi         = 6.28318530717958647692f;
inline constexpr float  KDegToRad      = KPi / 180.0f;
inline constexpr float  KRadToDeg      = 180.0f / KPi;
inline constexpr float  KMathEpsilon   = 1e-6f;
inline constexpr float  KMathEpsilonSq = KMathEpsilon * KMathEpsilon;

inline constexpr double KPiDouble          = 3.14159265358979323846264338327950288;
inline constexpr double KDegToRadDouble    = KPiDouble / 180.0;
inline constexpr double KRadToDegDouble    = 180.0 / KPiDouble;
inline constexpr double KMathEpsilonDouble = 1e-12;

/// @brief Clip-space depth convention for projection matrices.
enum class EClipDepthRangeType : std::uint8_t
{
    ZeroToOne        = 0, ///< [0, 1] (Vulkan / D3D12 / Metal)
    NegOneToOne      = 1, ///< [-1, 1] (OpenGL)
    ReverseZeroToOne = 2, ///< [1, 0] Reverse-Z (near -> 1, far -> 0)
};

/// @brief Clip-space Y orientation for projection matrices.
enum class EClipYOrientationType : std::uint8_t
{
    YUp   = 0, ///< Standard mathematical Y-up NDC (D3D12 / Metal / OpenGL)
    YDown = 1, ///< Inverted Y-down NDC (Vulkan)
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Single-precision vectors (D2 relative / GPU / local space)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

struct FVec2
{
    float X = 0.0f;
    float Y = 0.0f;

    constexpr FVec2() noexcept = default;
    constexpr FVec2(float InX, float InY) noexcept : X(InX), Y(InY) {}

    [[nodiscard]] constexpr FVec2 operator+(const FVec2& Rhs) const noexcept { return { X + Rhs.X, Y + Rhs.Y }; }
    [[nodiscard]] constexpr FVec2 operator-(const FVec2& Rhs) const noexcept { return { X - Rhs.X, Y - Rhs.Y }; }
    [[nodiscard]] constexpr FVec2 operator-() const noexcept { return { -X, -Y }; }
    [[nodiscard]] constexpr FVec2 operator*(float Scalar) const noexcept { return { X * Scalar, Y * Scalar }; }
    [[nodiscard]] constexpr FVec2 operator/(float Scalar) const noexcept { return { X / Scalar, Y / Scalar }; }

    constexpr FVec2& operator+=(const FVec2& Rhs) noexcept { X += Rhs.X; Y += Rhs.Y; return *this; }
    constexpr FVec2& operator-=(const FVec2& Rhs) noexcept { X -= Rhs.X; Y -= Rhs.Y; return *this; }
    constexpr FVec2& operator*=(float Scalar) noexcept { X *= Scalar; Y *= Scalar; return *this; }
    constexpr FVec2& operator/=(float Scalar) noexcept { X /= Scalar; Y /= Scalar; return *this; }

    [[nodiscard]] constexpr bool operator==(const FVec2&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FVec2&) const noexcept = default;

    [[nodiscard]] constexpr float Dot(const FVec2& Rhs) const noexcept { return X * Rhs.X + Y * Rhs.Y; }
    [[nodiscard]] constexpr float Cross(const FVec2& Rhs) const noexcept { return X * Rhs.Y - Y * Rhs.X; }
    [[nodiscard]] constexpr float LengthSq() const noexcept { return X * X + Y * Y; }
    [[nodiscard]] float Length() const noexcept { return std::sqrt(LengthSq()); }
    [[nodiscard]] bool IsFinite() const noexcept { return std::isfinite(X) && std::isfinite(Y); }

    [[nodiscard]] FVec2 Normalized() const noexcept
    {
        const float Len = Length();
        if (!(Len > KMathEpsilon))
        {
            return {};
        }
        const float Inv = 1.0f / Len;
        return { X * Inv, Y * Inv };
    }

    [[nodiscard]] static constexpr FVec2 Lerp(const FVec2& A, const FVec2& B, float T) noexcept
    {
        return { A.X + (B.X - A.X) * T, A.Y + (B.Y - A.Y) * T };
    }
};

struct FVec3
{
    float X = 0.0f;
    float Y = 0.0f;
    float Z = 0.0f;

    constexpr FVec3() noexcept = default;
    constexpr FVec3(float InX, float InY, float InZ) noexcept : X(InX), Y(InY), Z(InZ) {}
    constexpr FVec3(const FVec2& XY, float InZ) noexcept : X(XY.X), Y(XY.Y), Z(InZ) {}

    [[nodiscard]] constexpr FVec2 XY() const noexcept { return { X, Y }; }
    [[nodiscard]] constexpr FVec2 XZ() const noexcept { return { X, Z }; }

    [[nodiscard]] constexpr FVec3 operator+(const FVec3& Rhs) const noexcept { return { X + Rhs.X, Y + Rhs.Y, Z + Rhs.Z }; }
    [[nodiscard]] constexpr FVec3 operator-(const FVec3& Rhs) const noexcept { return { X - Rhs.X, Y - Rhs.Y, Z - Rhs.Z }; }
    [[nodiscard]] constexpr FVec3 operator-() const noexcept { return { -X, -Y, -Z }; }
    [[nodiscard]] constexpr FVec3 operator*(float Scalar) const noexcept { return { X * Scalar, Y * Scalar, Z * Scalar }; }
    [[nodiscard]] constexpr FVec3 operator/(float Scalar) const noexcept { return { X / Scalar, Y / Scalar, Z / Scalar }; }

    constexpr FVec3& operator+=(const FVec3& Rhs) noexcept { X += Rhs.X; Y += Rhs.Y; Z += Rhs.Z; return *this; }
    constexpr FVec3& operator-=(const FVec3& Rhs) noexcept { X -= Rhs.X; Y -= Rhs.Y; Z -= Rhs.Z; return *this; }
    constexpr FVec3& operator*=(float Scalar) noexcept { X *= Scalar; Y *= Scalar; Z *= Scalar; return *this; }
    constexpr FVec3& operator/=(float Scalar) noexcept { X /= Scalar; Y /= Scalar; Z /= Scalar; return *this; }

    [[nodiscard]] constexpr bool operator==(const FVec3&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FVec3&) const noexcept = default;

    [[nodiscard]] constexpr float Dot(const FVec3& Rhs) const noexcept { return X * Rhs.X + Y * Rhs.Y + Z * Rhs.Z; }
    [[nodiscard]] constexpr FVec3 Cross(const FVec3& Rhs) const noexcept
    {
        return { Y * Rhs.Z - Z * Rhs.Y, Z * Rhs.X - X * Rhs.Z, X * Rhs.Y - Y * Rhs.X };
    }
    [[nodiscard]] constexpr float LengthSq() const noexcept { return X * X + Y * Y + Z * Z; }
    [[nodiscard]] float Length() const noexcept { return std::sqrt(LengthSq()); }
    [[nodiscard]] bool IsFinite() const noexcept { return std::isfinite(X) && std::isfinite(Y) && std::isfinite(Z); }

    [[nodiscard]] FVec3 Normalized() const noexcept
    {
        const float Len = Length();
        if (!(Len > KMathEpsilon))
        {
            return {};
        }
        const float Inv = 1.0f / Len;
        return { X * Inv, Y * Inv, Z * Inv };
    }

    [[nodiscard]] static constexpr FVec3 Lerp(const FVec3& A, const FVec3& B, float T) noexcept
    {
        return { A.X + (B.X - A.X) * T, A.Y + (B.Y - A.Y) * T, A.Z + (B.Z - A.Z) * T };
    }
};

struct FVec4
{
    float X = 0.0f;
    float Y = 0.0f;
    float Z = 0.0f;
    float W = 0.0f;

    constexpr FVec4() noexcept = default;
    constexpr FVec4(float InX, float InY, float InZ, float InW) noexcept : X(InX), Y(InY), Z(InZ), W(InW) {}
    constexpr FVec4(const FVec3& V, float InW = 1.0f) noexcept : X(V.X), Y(V.Y), Z(V.Z), W(InW) {}

    [[nodiscard]] constexpr FVec3 XYZ() const noexcept { return { X, Y, Z }; }

    [[nodiscard]] constexpr FVec4 operator+(const FVec4& Rhs) const noexcept { return { X + Rhs.X, Y + Rhs.Y, Z + Rhs.Z, W + Rhs.W }; }
    [[nodiscard]] constexpr FVec4 operator-(const FVec4& Rhs) const noexcept { return { X - Rhs.X, Y - Rhs.Y, Z - Rhs.Z, W - Rhs.W }; }
    [[nodiscard]] constexpr FVec4 operator-() const noexcept { return { -X, -Y, -Z, -W }; }
    [[nodiscard]] constexpr FVec4 operator*(float Scalar) const noexcept { return { X * Scalar, Y * Scalar, Z * Scalar, W * Scalar }; }
    [[nodiscard]] constexpr float Dot(const FVec4& Rhs) const noexcept { return X * Rhs.X + Y * Rhs.Y + Z * Rhs.Z + W * Rhs.W; }
    [[nodiscard]] bool IsFinite() const noexcept
    {
        return std::isfinite(X) && std::isfinite(Y) && std::isfinite(Z) && std::isfinite(W);
    }
    [[nodiscard]] constexpr bool operator==(const FVec4&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FVec4&) const noexcept = default;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Double-precision vectors & boxes (D1 absolute LWC simulation domain, metres)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

struct FVec2d
{
    double X = 0.0;
    double Y = 0.0;

    constexpr FVec2d() noexcept = default;
    constexpr FVec2d(double InX, double InY) noexcept : X(InX), Y(InY) {}

    [[nodiscard]] constexpr FVec2d operator+(const FVec2d& Rhs) const noexcept { return { X + Rhs.X, Y + Rhs.Y }; }
    [[nodiscard]] constexpr FVec2d operator-(const FVec2d& Rhs) const noexcept { return { X - Rhs.X, Y - Rhs.Y }; }
    [[nodiscard]] constexpr FVec2d operator-() const noexcept { return { -X, -Y }; }
    [[nodiscard]] constexpr FVec2d operator*(double Scalar) const noexcept { return { X * Scalar, Y * Scalar }; }
    [[nodiscard]] constexpr FVec2d operator/(double Scalar) const noexcept { return { X / Scalar, Y / Scalar }; }

    constexpr FVec2d& operator+=(const FVec2d& Rhs) noexcept { X += Rhs.X; Y += Rhs.Y; return *this; }
    constexpr FVec2d& operator-=(const FVec2d& Rhs) noexcept { X -= Rhs.X; Y -= Rhs.Y; return *this; }
    constexpr FVec2d& operator*=(double Scalar) noexcept { X *= Scalar; Y *= Scalar; return *this; }
    constexpr FVec2d& operator/=(double Scalar) noexcept { X /= Scalar; Y /= Scalar; return *this; }

    [[nodiscard]] constexpr bool operator==(const FVec2d&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FVec2d&) const noexcept = default;

    [[nodiscard]] constexpr double Dot(const FVec2d& Rhs) const noexcept { return X * Rhs.X + Y * Rhs.Y; }
    [[nodiscard]] constexpr double Cross(const FVec2d& Rhs) const noexcept { return X * Rhs.Y - Y * Rhs.X; }
    [[nodiscard]] constexpr double LengthSq() const noexcept { return X * X + Y * Y; }
    [[nodiscard]] double Length() const noexcept { return std::sqrt(LengthSq()); }
    [[nodiscard]] bool IsFinite() const noexcept { return std::isfinite(X) && std::isfinite(Y); }

    [[nodiscard]] FVec2d Normalized() const noexcept
    {
        const double Len = Length();
        if (!(Len > KMathEpsilonDouble))
        {
            return {};
        }
        const double Inv = 1.0 / Len;
        return { X * Inv, Y * Inv };
    }

    [[nodiscard]] constexpr FVec2 ToFloat() const noexcept
    {
        return { static_cast<float>(X), static_cast<float>(Y) };
    }

    [[nodiscard]] static constexpr FVec2d FromFloat(const FVec2& V) noexcept
    {
        return { static_cast<double>(V.X), static_cast<double>(V.Y) };
    }
};

struct FVec3d
{
    double X = 0.0;
    double Y = 0.0;
    double Z = 0.0;

    constexpr FVec3d() noexcept = default;
    constexpr FVec3d(double InX, double InY, double InZ) noexcept : X(InX), Y(InY), Z(InZ) {}
    constexpr FVec3d(const FVec2d& XY, double InZ) noexcept : X(XY.X), Y(XY.Y), Z(InZ) {}

    [[nodiscard]] constexpr FVec2d XY() const noexcept { return { X, Y }; }
    [[nodiscard]] constexpr FVec2d XZ() const noexcept { return { X, Z }; }

    [[nodiscard]] constexpr FVec3d operator+(const FVec3d& Rhs) const noexcept { return { X + Rhs.X, Y + Rhs.Y, Z + Rhs.Z }; }
    [[nodiscard]] constexpr FVec3d operator-(const FVec3d& Rhs) const noexcept { return { X - Rhs.X, Y - Rhs.Y, Z - Rhs.Z }; }
    [[nodiscard]] constexpr FVec3d operator-() const noexcept { return { -X, -Y, -Z }; }
    [[nodiscard]] constexpr FVec3d operator*(double Scalar) const noexcept { return { X * Scalar, Y * Scalar, Z * Scalar }; }
    [[nodiscard]] constexpr FVec3d operator/(double Scalar) const noexcept { return { X / Scalar, Y / Scalar, Z / Scalar }; }

    constexpr FVec3d& operator+=(const FVec3d& Rhs) noexcept { X += Rhs.X; Y += Rhs.Y; Z += Rhs.Z; return *this; }
    constexpr FVec3d& operator-=(const FVec3d& Rhs) noexcept { X -= Rhs.X; Y -= Rhs.Y; Z -= Rhs.Z; return *this; }
    constexpr FVec3d& operator*=(double Scalar) noexcept { X *= Scalar; Y *= Scalar; Z *= Scalar; return *this; }
    constexpr FVec3d& operator/=(double Scalar) noexcept { X /= Scalar; Y /= Scalar; Z /= Scalar; return *this; }

    [[nodiscard]] constexpr bool operator==(const FVec3d&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FVec3d&) const noexcept = default;

    [[nodiscard]] constexpr double Dot(const FVec3d& Rhs) const noexcept { return X * Rhs.X + Y * Rhs.Y + Z * Rhs.Z; }
    [[nodiscard]] constexpr FVec3d Cross(const FVec3d& Rhs) const noexcept
    {
        return { Y * Rhs.Z - Z * Rhs.Y, Z * Rhs.X - X * Rhs.Z, X * Rhs.Y - Y * Rhs.X };
    }
    [[nodiscard]] constexpr double LengthSq() const noexcept { return X * X + Y * Y + Z * Z; }
    [[nodiscard]] double Length() const noexcept { return std::sqrt(LengthSq()); }
    [[nodiscard]] bool IsFinite() const noexcept { return std::isfinite(X) && std::isfinite(Y) && std::isfinite(Z); }

    [[nodiscard]] FVec3d Normalized() const noexcept
    {
        const double Len = Length();
        if (!(Len > KMathEpsilonDouble))
        {
            return {};
        }
        const double Inv = 1.0 / Len;
        return { X * Inv, Y * Inv, Z * Inv };
    }

    /// @brief Explicit narrowing to relative f32 (only call after subtracting WorldOrigin).
    [[nodiscard]] constexpr FVec3 ToFloat() const noexcept
    {
        return { static_cast<float>(X), static_cast<float>(Y), static_cast<float>(Z) };
    }

    [[nodiscard]] static constexpr FVec3d FromFloat(const FVec3& V) noexcept
    {
        return { static_cast<double>(V.X), static_cast<double>(V.Y), static_cast<double>(V.Z) };
    }
};

struct FBox2d
{
    FVec2d Min{ std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity() };
    FVec2d Max{ -std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity() };

    constexpr FBox2d() noexcept = default;
    constexpr FBox2d(const FVec2d& InMin, const FVec2d& InMax) noexcept : Min(InMin), Max(InMax) {}

    [[nodiscard]] static constexpr FBox2d Empty() noexcept { return {}; }
    [[nodiscard]] static constexpr FBox2d FromCenterExtent(const FVec2d& Center, const FVec2d& HalfExtents) noexcept
    {
        const double Ex = (HalfExtents.X >= 0.0) ? HalfExtents.X : -HalfExtents.X;
        const double Ey = (HalfExtents.Y >= 0.0) ? HalfExtents.Y : -HalfExtents.Y;
        return { { Center.X - Ex, Center.Y - Ey }, { Center.X + Ex, Center.Y + Ey } };
    }

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Min.IsFinite() && Max.IsFinite() && Min.X <= Max.X && Min.Y <= Max.Y;
    }

    [[nodiscard]] bool IsEmpty() const noexcept { return !IsValid(); }

    [[nodiscard]] constexpr FVec2d Center() const noexcept { return { (Min.X + Max.X) * 0.5, (Min.Y + Max.Y) * 0.5 }; }
    [[nodiscard]] constexpr FVec2d Extent() const noexcept { return { Max.X - Min.X, Max.Y - Min.Y }; }

    [[nodiscard]] constexpr bool Contains(const FVec2d& P) const noexcept
    {
        return P.X >= Min.X && P.X <= Max.X && P.Y >= Min.Y && P.Y <= Max.Y;
    }

    [[nodiscard]] constexpr bool Intersects(const FBox2d& Rhs) const noexcept
    {
        return Min.X <= Rhs.Max.X && Max.X >= Rhs.Min.X && Min.Y <= Rhs.Max.Y && Max.Y >= Rhs.Min.Y;
    }

    [[nodiscard]] constexpr bool OverlapsStrictly(const FBox2d& Rhs) const noexcept
    {
        return Min.X < Rhs.Max.X && Max.X > Rhs.Min.X && Min.Y < Rhs.Max.Y && Max.Y > Rhs.Min.Y;
    }

    [[nodiscard]] constexpr double DistanceSqTo(const FVec2d& P) const noexcept
    {
        const double Dx = (P.X < Min.X) ? (Min.X - P.X) : ((P.X > Max.X) ? (P.X - Max.X) : 0.0);
        const double Dy = (P.Y < Min.Y) ? (Min.Y - P.Y) : ((P.Y > Max.Y) ? (P.Y - Max.Y) : 0.0);
        return Dx * Dx + Dy * Dy;
    }

    [[nodiscard]] double DistanceTo(const FVec2d& P) const noexcept { return std::sqrt(DistanceSqTo(P)); }

    void Encapsulate(const FVec2d& Point) noexcept
    {
        if (!Point.IsFinite()) { return; }
        Min.X = std::min(Min.X, Point.X);
        Min.Y = std::min(Min.Y, Point.Y);
        Max.X = std::max(Max.X, Point.X);
        Max.Y = std::max(Max.Y, Point.Y);
    }

    void Encapsulate(const FBox2d& Rhs) noexcept
    {
        if (!Rhs.IsValid()) { return; }
        Min.X = std::min(Min.X, Rhs.Min.X);
        Min.Y = std::min(Min.Y, Rhs.Min.Y);
        Max.X = std::max(Max.X, Rhs.Max.X);
        Max.Y = std::max(Max.Y, Rhs.Max.Y);
    }

    [[nodiscard]] constexpr bool operator==(const FBox2d&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FBox2d&) const noexcept = default;
};

struct FBox3d
{
    FVec3d Min{
        std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::infinity()
    };
    FVec3d Max{
        -std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity()
    };

    constexpr FBox3d() noexcept = default;
    constexpr FBox3d(const FVec3d& InMin, const FVec3d& InMax) noexcept : Min(InMin), Max(InMax) {}

    [[nodiscard]] static constexpr FBox3d Empty() noexcept { return {}; }
    [[nodiscard]] static constexpr FBox3d FromCenterExtent(const FVec3d& Center, const FVec3d& HalfExtents) noexcept
    {
        const double Ex = (HalfExtents.X >= 0.0) ? HalfExtents.X : -HalfExtents.X;
        const double Ey = (HalfExtents.Y >= 0.0) ? HalfExtents.Y : -HalfExtents.Y;
        const double Ez = (HalfExtents.Z >= 0.0) ? HalfExtents.Z : -HalfExtents.Z;
        return { { Center.X - Ex, Center.Y - Ey, Center.Z - Ez },
                 { Center.X + Ex, Center.Y + Ey, Center.Z + Ez } };
    }

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Min.IsFinite() && Max.IsFinite() && Min.X <= Max.X && Min.Y <= Max.Y && Min.Z <= Max.Z;
    }

    [[nodiscard]] bool IsEmpty() const noexcept { return !IsValid(); }

    [[nodiscard]] constexpr FVec3d Center() const noexcept
    {
        return { (Min.X + Max.X) * 0.5, (Min.Y + Max.Y) * 0.5, (Min.Z + Max.Z) * 0.5 };
    }

    [[nodiscard]] constexpr FVec3d Extent() const noexcept
    {
        return { Max.X - Min.X, Max.Y - Min.Y, Max.Z - Min.Z };
    }

    [[nodiscard]] constexpr bool Contains(const FVec3d& P) const noexcept
    {
        return P.X >= Min.X && P.X <= Max.X && P.Y >= Min.Y && P.Y <= Max.Y && P.Z >= Min.Z && P.Z <= Max.Z;
    }

    [[nodiscard]] constexpr bool Intersects(const FBox3d& Rhs) const noexcept
    {
        return Min.X <= Rhs.Max.X && Max.X >= Rhs.Min.X
            && Min.Y <= Rhs.Max.Y && Max.Y >= Rhs.Min.Y
            && Min.Z <= Rhs.Max.Z && Max.Z >= Rhs.Min.Z;
    }

    [[nodiscard]] constexpr bool OverlapsStrictly(const FBox3d& Rhs) const noexcept
    {
        return Min.X < Rhs.Max.X && Max.X > Rhs.Min.X
            && Min.Y < Rhs.Max.Y && Max.Y > Rhs.Min.Y
            && Min.Z < Rhs.Max.Z && Max.Z > Rhs.Min.Z;
    }

    [[nodiscard]] constexpr double DistanceSqTo(const FVec3d& P) const noexcept
    {
        const double Dx = (P.X < Min.X) ? (Min.X - P.X) : ((P.X > Max.X) ? (P.X - Max.X) : 0.0);
        const double Dy = (P.Y < Min.Y) ? (Min.Y - P.Y) : ((P.Y > Max.Y) ? (P.Y - Max.Y) : 0.0);
        const double Dz = (P.Z < Min.Z) ? (Min.Z - P.Z) : ((P.Z > Max.Z) ? (P.Z - Max.Z) : 0.0);
        return Dx * Dx + Dy * Dy + Dz * Dz;
    }

    [[nodiscard]] double DistanceTo(const FVec3d& P) const noexcept { return std::sqrt(DistanceSqTo(P)); }

    void Encapsulate(const FVec3d& Point) noexcept
    {
        if (!Point.IsFinite()) { return; }
        Min.X = std::min(Min.X, Point.X);
        Min.Y = std::min(Min.Y, Point.Y);
        Min.Z = std::min(Min.Z, Point.Z);
        Max.X = std::max(Max.X, Point.X);
        Max.Y = std::max(Max.Y, Point.Y);
        Max.Z = std::max(Max.Z, Point.Z);
    }

    void Encapsulate(const FBox3d& Rhs) noexcept
    {
        if (!Rhs.IsValid()) { return; }
        Min.X = std::min(Min.X, Rhs.Min.X);
        Min.Y = std::min(Min.Y, Rhs.Min.Y);
        Min.Z = std::min(Min.Z, Rhs.Min.Z);
        Max.X = std::max(Max.X, Rhs.Max.X);
        Max.Y = std::max(Max.Y, Rhs.Max.Y);
        Max.Z = std::max(Max.Z, Rhs.Max.Z);
    }

    [[nodiscard]] constexpr bool operator==(const FBox3d&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FBox3d&) const noexcept = default;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Single-precision AABBs, Planes, Frustums, and Rays (D2 relative spatial queries / broadphase)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

struct FAabb2
{
    FVec2 Min{ std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity() };
    FVec2 Max{ -std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity() };

    constexpr FAabb2() noexcept = default;
    constexpr FAabb2(const FVec2& InMin, const FVec2& InMax) noexcept : Min(InMin), Max(InMax) {}

    [[nodiscard]] static constexpr FAabb2 Empty() noexcept { return {}; }
    [[nodiscard]] static constexpr FAabb2 FromCenterExtent(const FVec2& Center, const FVec2& HalfExtents) noexcept
    {
        const float Ex = (HalfExtents.X >= 0.0f) ? HalfExtents.X : -HalfExtents.X;
        const float Ey = (HalfExtents.Y >= 0.0f) ? HalfExtents.Y : -HalfExtents.Y;
        return { { Center.X - Ex, Center.Y - Ey }, { Center.X + Ex, Center.Y + Ey } };
    }

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Min.IsFinite() && Max.IsFinite() && Min.X <= Max.X && Min.Y <= Max.Y;
    }

    [[nodiscard]] bool IsEmpty() const noexcept { return !IsValid(); }

    [[nodiscard]] constexpr FVec2 Center() const noexcept { return { (Min.X + Max.X) * 0.5f, (Min.Y + Max.Y) * 0.5f }; }
    [[nodiscard]] constexpr FVec2 Extent() const noexcept { return { Max.X - Min.X, Max.Y - Min.Y }; }
    [[nodiscard]] constexpr float Perimeter() const noexcept { return 2.0f * ((Max.X - Min.X) + (Max.Y - Min.Y)); }

    [[nodiscard]] constexpr bool Contains(const FAabb2& Inner) const noexcept
    {
        return Inner.Min.X >= Min.X && Inner.Max.X <= Max.X
            && Inner.Min.Y >= Min.Y && Inner.Max.Y <= Max.Y;
    }

    [[nodiscard]] constexpr bool ContainsPoint(const FVec2& P) const noexcept
    {
        return P.X >= Min.X && P.X <= Max.X && P.Y >= Min.Y && P.Y <= Max.Y;
    }

    [[nodiscard]] constexpr bool Intersects(const FAabb2& Rhs) const noexcept
    {
        return Min.X <= Rhs.Max.X && Max.X >= Rhs.Min.X
            && Min.Y <= Rhs.Max.Y && Max.Y >= Rhs.Min.Y;
    }

    [[nodiscard]] constexpr FAabb2 Expanded(float Margin) const noexcept
    {
        return { { Min.X - Margin, Min.Y - Margin }, { Max.X + Margin, Max.Y + Margin } };
    }

    void Encapsulate(const FVec2& Point) noexcept
    {
        if (!Point.IsFinite()) { return; }
        Min.X = std::min(Min.X, Point.X);
        Min.Y = std::min(Min.Y, Point.Y);
        Max.X = std::max(Max.X, Point.X);
        Max.Y = std::max(Max.Y, Point.Y);
    }

    void Encapsulate(const FAabb2& Rhs) noexcept
    {
        if (!Rhs.IsValid()) { return; }
        Min.X = std::min(Min.X, Rhs.Min.X);
        Min.Y = std::min(Min.Y, Rhs.Min.Y);
        Max.X = std::max(Max.X, Rhs.Max.X);
        Max.Y = std::max(Max.Y, Rhs.Max.Y);
    }

    [[nodiscard]] static constexpr FAabb2 Union(const FAabb2& A, const FAabb2& B) noexcept
    {
        return {
            { (A.Min.X < B.Min.X) ? A.Min.X : B.Min.X, (A.Min.Y < B.Min.Y) ? A.Min.Y : B.Min.Y },
            { (A.Max.X > B.Max.X) ? A.Max.X : B.Max.X, (A.Max.Y > B.Max.Y) ? A.Max.Y : B.Max.Y }
        };
    }

    [[nodiscard]] constexpr bool operator==(const FAabb2&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAabb2&) const noexcept = default;
};

struct FAabb3
{
    FVec3 Min{
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity()
    };
    FVec3 Max{
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity()
    };

    constexpr FAabb3() noexcept = default;
    constexpr FAabb3(const FVec3& InMin, const FVec3& InMax) noexcept : Min(InMin), Max(InMax) {}

    [[nodiscard]] static constexpr FAabb3 Empty() noexcept { return {}; }
    [[nodiscard]] static constexpr FAabb3 FromCenterExtent(const FVec3& Center, const FVec3& HalfExtents) noexcept
    {
        const float Ex = (HalfExtents.X >= 0.0f) ? HalfExtents.X : -HalfExtents.X;
        const float Ey = (HalfExtents.Y >= 0.0f) ? HalfExtents.Y : -HalfExtents.Y;
        const float Ez = (HalfExtents.Z >= 0.0f) ? HalfExtents.Z : -HalfExtents.Z;
        return { { Center.X - Ex, Center.Y - Ey, Center.Z - Ez },
                 { Center.X + Ex, Center.Y + Ey, Center.Z + Ez } };
    }

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Min.IsFinite() && Max.IsFinite() && Min.X <= Max.X && Min.Y <= Max.Y && Min.Z <= Max.Z;
    }

    [[nodiscard]] bool IsEmpty() const noexcept { return !IsValid(); }

    [[nodiscard]] constexpr FVec3 Center() const noexcept
    {
        return { (Min.X + Max.X) * 0.5f, (Min.Y + Max.Y) * 0.5f, (Min.Z + Max.Z) * 0.5f };
    }

    [[nodiscard]] constexpr FVec3 Extent() const noexcept
    {
        return { Max.X - Min.X, Max.Y - Min.Y, Max.Z - Min.Z };
    }

    [[nodiscard]] constexpr FVec3 HalfExtent() const noexcept
    {
        return { (Max.X - Min.X) * 0.5f, (Max.Y - Min.Y) * 0.5f, (Max.Z - Min.Z) * 0.5f };
    }

    [[nodiscard]] constexpr float HalfSurfaceArea() const noexcept
    {
        const float Dx = Max.X - Min.X;
        const float Dy = Max.Y - Min.Y;
        const float Dz = Max.Z - Min.Z;
        return Dx * Dy + Dy * Dz + Dz * Dx;
    }

    [[nodiscard]] constexpr bool Contains(const FAabb3& Inner) const noexcept
    {
        return Inner.Min.X >= Min.X && Inner.Max.X <= Max.X
            && Inner.Min.Y >= Min.Y && Inner.Max.Y <= Max.Y
            && Inner.Min.Z >= Min.Z && Inner.Max.Z <= Max.Z;
    }

    [[nodiscard]] constexpr bool ContainsPoint(const FVec3& P) const noexcept
    {
        return P.X >= Min.X && P.X <= Max.X
            && P.Y >= Min.Y && P.Y <= Max.Y
            && P.Z >= Min.Z && P.Z <= Max.Z;
    }

    [[nodiscard]] constexpr bool Intersects(const FAabb3& Rhs) const noexcept
    {
        return Min.X <= Rhs.Max.X && Max.X >= Rhs.Min.X
            && Min.Y <= Rhs.Max.Y && Max.Y >= Rhs.Min.Y
            && Min.Z <= Rhs.Max.Z && Max.Z >= Rhs.Min.Z;
    }

    [[nodiscard]] constexpr FAabb3 Expanded(float Margin) const noexcept
    {
        return {
            { Min.X - Margin, Min.Y - Margin, Min.Z - Margin },
            { Max.X + Margin, Max.Y + Margin, Max.Z + Margin }
        };
    }

    void Encapsulate(const FVec3& Point) noexcept
    {
        if (!Point.IsFinite()) { return; }
        Min.X = std::min(Min.X, Point.X);
        Min.Y = std::min(Min.Y, Point.Y);
        Min.Z = std::min(Min.Z, Point.Z);
        Max.X = std::max(Max.X, Point.X);
        Max.Y = std::max(Max.Y, Point.Y);
        Max.Z = std::max(Max.Z, Point.Z);
    }

    void Encapsulate(const FAabb3& Rhs) noexcept
    {
        if (!Rhs.IsValid()) { return; }
        Min.X = std::min(Min.X, Rhs.Min.X);
        Min.Y = std::min(Min.Y, Rhs.Min.Y);
        Min.Z = std::min(Min.Z, Rhs.Min.Z);
        Max.X = std::max(Max.X, Rhs.Max.X);
        Max.Y = std::max(Max.Y, Rhs.Max.Y);
        Max.Z = std::max(Max.Z, Rhs.Max.Z);
    }

    [[nodiscard]] static constexpr FAabb3 Union(const FAabb3& A, const FAabb3& B) noexcept
    {
        return {
            { (A.Min.X < B.Min.X) ? A.Min.X : B.Min.X,
              (A.Min.Y < B.Min.Y) ? A.Min.Y : B.Min.Y,
              (A.Min.Z < B.Min.Z) ? A.Min.Z : B.Min.Z },
            { (A.Max.X > B.Max.X) ? A.Max.X : B.Max.X,
              (A.Max.Y > B.Max.Y) ? A.Max.Y : B.Max.Y,
              (A.Max.Z > B.Max.Z) ? A.Max.Z : B.Max.Z }
        };
    }

    [[nodiscard]] constexpr bool operator==(const FAabb3&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FAabb3&) const noexcept = default;
};

struct FRay2
{
    FVec2 Origin{};
    FVec2 Direction{ 1.0f, 0.0f };
    float TMin = 0.0f;
    float TMax = 1e30f;
};

struct FRay3
{
    FVec3 Origin{};
    FVec3 Direction{ 0.0f, 0.0f, -1.0f };
    float TMin = 0.0f;
    float TMax = 1e30f;
};

/// @brief Plane in `Normal.Dot(P) + D >= 0` (inward-pointing normal) form.
struct FPlane
{
    FVec3 Normal{ 0.0f, 1.0f, 0.0f };
    float D = 0.0f;

    constexpr FPlane() noexcept = default;
    constexpr FPlane(const FVec3& InNormal, float InD) noexcept : Normal(InNormal), D(InD) {}

    [[nodiscard]] static FPlane FromPointNormal(const FVec3& Point, const FVec3& InNormal) noexcept
    {
        const FVec3 Unit = InNormal.Normalized();
        return { Unit, -Unit.Dot(Point) };
    }

    [[nodiscard]] static FPlane Normalized(const FVec4& Coeffs) noexcept
    {
        const float Len = Coeffs.XYZ().Length();
        if (!(Len > KMathEpsilon))
        {
            return {};
        }
        const float Inv = 1.0f / Len;
        return { { Coeffs.X * Inv, Coeffs.Y * Inv, Coeffs.Z * Inv }, Coeffs.W * Inv };
    }

    [[nodiscard]] constexpr float SignedDistance(const FVec3& Point) const noexcept
    {
        return Normal.Dot(Point) + D;
    }

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Normal.IsFinite() && std::isfinite(D) && (Normal.LengthSq() > KMathEpsilonSq);
    }
};

struct FMat4;

/// @brief 6-plane viewing frustum (`Left, Right, Bottom, Top, Near, Far`, inward-pointing normals).
struct FFrustum
{
    std::array<FPlane, 6> Planes{};

    [[nodiscard]] bool ContainsPoint(const FVec3& Point) const noexcept
    {
        if (!Point.IsFinite()) { return false; }
        for (const FPlane& P : Planes)
        {
            if (P.SignedDistance(Point) < 0.0f) { return false; }
        }
        return true;
    }

    [[nodiscard]] bool IntersectsSphere(const FVec3& Center, float Radius) const noexcept
    {
        if (!Center.IsFinite() || !std::isfinite(Radius) || Radius < 0.0f) { return false; }
        for (const FPlane& P : Planes)
        {
            if (P.SignedDistance(Center) < -Radius) { return false; }
        }
        return true;
    }

    [[nodiscard]] bool IntersectsAabb(const FAabb3& Box) const noexcept
    {
        if (!Box.IsValid()) { return false; }
        for (const FPlane& P : Planes)
        {
            // Positive vertex (p-vertex): corner furthest along plane normal.
            const FVec3 Positive{
                (P.Normal.X >= 0.0f) ? Box.Max.X : Box.Min.X,
                (P.Normal.Y >= 0.0f) ? Box.Max.Y : Box.Min.Y,
                (P.Normal.Z >= 0.0f) ? Box.Max.Z : Box.Min.Z
            };
            if (P.SignedDistance(Positive) < 0.0f)
            {
                return false;
            }
        }
        return true;
    }

    /// @brief Extracts 6 inward-pointing planes from a column-major `ViewProjection` matrix.
    [[nodiscard]] static FFrustum FromViewProjection(const FMat4& ViewProj,
        EClipDepthRangeType DepthRange = EClipDepthRangeType::ReverseZeroToOne) noexcept;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Quaternion & 4x4 Matrix
// ══════════════════════════════════════════════════════════════════════════════════════════════════

struct FQuat
{
    float X = 0.0f;
    float Y = 0.0f;
    float Z = 0.0f;
    float W = 1.0f;

    [[nodiscard]] static constexpr FQuat Identity() noexcept { return {}; }

    [[nodiscard]] static FQuat FromAxisAngle(FVec3 Axis, float AngleRad) noexcept
    {
        const FVec3 Unit = Axis.Normalized();
        if (!(Unit.LengthSq() > KMathEpsilonSq) || !std::isfinite(AngleRad))
        {
            return {};
        }
        const float Half = 0.5f * AngleRad;
        const float S    = std::sin(Half);
        const float C    = std::cos(Half);
        return { Unit.X * S, Unit.Y * S, Unit.Z * S, C };
    }

    [[nodiscard]] static FQuat FromEulerXYZ(FVec3 EulerRad) noexcept
    {
        const FQuat Qx = FromAxisAngle({ 1.0f, 0.0f, 0.0f }, EulerRad.X);
        const FQuat Qy = FromAxisAngle({ 0.0f, 1.0f, 0.0f }, EulerRad.Y);
        const FQuat Qz = FromAxisAngle({ 0.0f, 0.0f, 1.0f }, EulerRad.Z);
        return (Qz * Qy) * Qx;
    }

    [[nodiscard]] bool IsFinite() const noexcept
    {
        return std::isfinite(X) && std::isfinite(Y) && std::isfinite(Z) && std::isfinite(W);
    }

    [[nodiscard]] constexpr float LengthSq() const noexcept { return X * X + Y * Y + Z * Z + W * W; }

    [[nodiscard]] FQuat Normalized() const noexcept
    {
        const float Len = std::sqrt(LengthSq());
        if (!(Len > KMathEpsilon))
        {
            return {};
        }
        const float Inv = 1.0f / Len;
        return { X * Inv, Y * Inv, Z * Inv, W * Inv };
    }

    [[nodiscard]] constexpr FQuat Conjugate() const noexcept { return { -X, -Y, -Z, W }; }

    [[nodiscard]] FQuat Inverse() const noexcept
    {
        const float LenSq = LengthSq();
        if (!(LenSq > KMathEpsilonSq))
        {
            return {};
        }
        const float Inv = 1.0f / LenSq;
        return { -X * Inv, -Y * Inv, -Z * Inv, W * Inv };
    }

    [[nodiscard]] constexpr float Dot(const FQuat& Rhs) const noexcept
    {
        return X * Rhs.X + Y * Rhs.Y + Z * Rhs.Z + W * Rhs.W;
    }

    [[nodiscard]] constexpr FQuat operator*(const FQuat& Rhs) const noexcept
    {
        return {
            W * Rhs.X + X * Rhs.W + Y * Rhs.Z - Z * Rhs.Y,
            W * Rhs.Y - X * Rhs.Z + Y * Rhs.W + Z * Rhs.X,
            W * Rhs.Z + X * Rhs.Y - Y * Rhs.X + Z * Rhs.W,
            W * Rhs.W - X * Rhs.X - Y * Rhs.Y - Z * Rhs.Z
        };
    }

    [[nodiscard]] static FQuat Slerp(const FQuat& A, const FQuat& B, float T) noexcept
    {
        const FQuat Qa = A.Normalized();
        FQuat       Qb = B.Normalized();
        float       CosTheta = Qa.Dot(Qb);
        if (CosTheta < 0.0f)
        {
            Qb = { -Qb.X, -Qb.Y, -Qb.Z, -Qb.W };
            CosTheta = -CosTheta;
        }
        if (CosTheta > 0.9995f)
        {
            return FQuat{
                Qa.X + (Qb.X - Qa.X) * T,
                Qa.Y + (Qb.Y - Qa.Y) * T,
                Qa.Z + (Qb.Z - Qa.Z) * T,
                Qa.W + (Qb.W - Qa.W) * T
            }.Normalized();
        }
        CosTheta = std::clamp(CosTheta, -1.0f, 1.0f);
        const float Theta    = std::acos(CosTheta);
        const float SinTheta = std::sin(Theta);
        const float Wa       = std::sin((1.0f - T) * Theta) / SinTheta;
        const float Wb       = std::sin(T * Theta) / SinTheta;
        return FQuat{
            Qa.X * Wa + Qb.X * Wb,
            Qa.Y * Wa + Qb.Y * Wb,
            Qa.Z * Wa + Qb.Z * Wb,
            Qa.W * Wa + Qb.W * Wb
        }.Normalized();
    }

    [[nodiscard]] FVec3 RotateVector(FVec3 V) const noexcept
    {
        const FVec3 U{ X, Y, Z };
        const FVec3 T = U.Cross(V) * 2.0f;
        return V + T * W + U.Cross(T);
    }

    [[nodiscard]] FVec3d RotateVector(FVec3d V) const noexcept
    {
        const FVec3d U{ static_cast<double>(X), static_cast<double>(Y), static_cast<double>(Z) };
        const FVec3d T = U.Cross(V) * 2.0;
        return V + T * static_cast<double>(W) + U.Cross(T);
    }

    [[nodiscard]] FMat4 ToMat4() const noexcept;
    [[nodiscard]] constexpr bool operator==(const FQuat&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FQuat&) const noexcept = default;
};

struct FMat4
{
    float M[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };

    [[nodiscard]] static constexpr FMat4 Identity() noexcept { return {}; }
    [[nodiscard]] constexpr float& At(int Col, int Row) noexcept { return M[Col * 4 + Row]; }
    [[nodiscard]] constexpr float At(int Col, int Row) const noexcept { return M[Col * 4 + Row]; }

    [[nodiscard]] constexpr FVec4 Row(int RowIdx) const noexcept
    {
        return { At(0, RowIdx), At(1, RowIdx), At(2, RowIdx), At(3, RowIdx) };
    }

    [[nodiscard]] constexpr FVec4 Col(int ColIdx) const noexcept
    {
        return { At(ColIdx, 0), At(ColIdx, 1), At(ColIdx, 2), At(ColIdx, 3) };
    }

    [[nodiscard]] constexpr FMat4 Transposed() const noexcept
    {
        FMat4 R{};
        for (int C = 0; C < 4; ++C)
        {
            for (int RowIdx = 0; RowIdx < 4; ++RowIdx)
            {
                R.At(C, RowIdx) = At(RowIdx, C);
            }
        }
        return R;
    }

    [[nodiscard]] FMat4 operator*(const FMat4& Rhs) const noexcept
    {
        FMat4 Result{};
        for (int C = 0; C < 4; ++C)
        {
            for (int R = 0; R < 4; ++R)
            {
                float Sum = 0.0f;
                for (int K = 0; K < 4; ++K)
                {
                    Sum += At(K, R) * Rhs.At(C, K);
                }
                Result.At(C, R) = Sum;
            }
        }
        return Result;
    }

    [[nodiscard]] FVec4 operator*(const FVec4& V) const noexcept
    {
        return {
            At(0, 0) * V.X + At(1, 0) * V.Y + At(2, 0) * V.Z + At(3, 0) * V.W,
            At(0, 1) * V.X + At(1, 1) * V.Y + At(2, 1) * V.Z + At(3, 1) * V.W,
            At(0, 2) * V.X + At(1, 2) * V.Y + At(2, 2) * V.Z + At(3, 2) * V.W,
            At(0, 3) * V.X + At(1, 3) * V.Y + At(2, 3) * V.Z + At(3, 3) * V.W
        };
    }

    [[nodiscard]] FVec3 TransformPoint(const FVec3& P) const noexcept
    {
        const FVec4 Out = (*this) * FVec4{ P.X, P.Y, P.Z, 1.0f };
        if (std::abs(Out.W) > KMathEpsilon && Out.W != 1.0f)
        {
            const float InvW = 1.0f / Out.W;
            return { Out.X * InvW, Out.Y * InvW, Out.Z * InvW };
        }
        return Out.XYZ();
    }

    [[nodiscard]] FVec3 TransformVector(const FVec3& V) const noexcept
    {
        return ((*this) * FVec4{ V.X, V.Y, V.Z, 0.0f }).XYZ();
    }

    /// @brief General 4x4 matrix inverse via cofactors; returns Identity if singular or non-finite.
    [[nodiscard]] bool TryInverse(FMat4& Out) const noexcept
    {
        const float* A = M;
        float Inv[16];

        Inv[0] =  A[5] * A[10] * A[15] - A[5] * A[11] * A[14] - A[9] * A[6] * A[15]
                + A[9] * A[7] * A[14] + A[13] * A[6] * A[11] - A[13] * A[7] * A[10];
        Inv[4] = -A[4] * A[10] * A[15] + A[4] * A[11] * A[14] + A[8] * A[6] * A[15]
                - A[8] * A[7] * A[14] - A[12] * A[6] * A[11] + A[12] * A[7] * A[10];
        Inv[8] =  A[4] * A[9] * A[15] - A[4] * A[11] * A[13] - A[8] * A[5] * A[15]
                + A[8] * A[7] * A[13] + A[12] * A[5] * A[11] - A[12] * A[7] * A[9];
        Inv[12] = -A[4] * A[9] * A[14] + A[4] * A[10] * A[13] + A[8] * A[5] * A[14]
                 - A[8] * A[6] * A[13] - A[12] * A[5] * A[10] + A[12] * A[6] * A[9];

        Inv[1] = -A[1] * A[10] * A[15] + A[1] * A[11] * A[14] + A[9] * A[2] * A[15]
                - A[9] * A[3] * A[14] - A[13] * A[2] * A[11] + A[13] * A[3] * A[10];
        Inv[5] =  A[0] * A[10] * A[15] - A[0] * A[11] * A[14] - A[8] * A[2] * A[15]
                + A[8] * A[3] * A[14] + A[12] * A[2] * A[11] - A[12] * A[3] * A[10];
        Inv[9] = -A[0] * A[9] * A[15] + A[0] * A[11] * A[13] + A[8] * A[1] * A[15]
                - A[8] * A[3] * A[13] - A[12] * A[1] * A[11] + A[12] * A[3] * A[9];
        Inv[13] =  A[0] * A[9] * A[14] - A[0] * A[10] * A[13] - A[8] * A[1] * A[14]
                 + A[8] * A[2] * A[13] + A[12] * A[1] * A[10] - A[12] * A[2] * A[9];

        Inv[2] =  A[1] * A[6] * A[15] - A[1] * A[7] * A[14] - A[5] * A[2] * A[15]
                + A[5] * A[3] * A[14] + A[13] * A[2] * A[7] - A[13] * A[3] * A[6];
        Inv[6] = -A[0] * A[6] * A[15] + A[0] * A[7] * A[14] + A[4] * A[2] * A[15]
                - A[4] * A[3] * A[14] - A[12] * A[2] * A[7] + A[12] * A[3] * A[6];
        Inv[10] =  A[0] * A[5] * A[15] - A[0] * A[7] * A[13] - A[4] * A[1] * A[15]
                 + A[4] * A[3] * A[13] + A[12] * A[1] * A[7] - A[12] * A[3] * A[5];
        Inv[14] = -A[0] * A[5] * A[14] + A[0] * A[6] * A[13] + A[4] * A[1] * A[14]
                 - A[4] * A[2] * A[13] - A[12] * A[1] * A[6] + A[12] * A[2] * A[5];

        Inv[3] = -A[1] * A[6] * A[11] + A[1] * A[7] * A[10] + A[5] * A[2] * A[11]
                - A[5] * A[3] * A[10] - A[9] * A[2] * A[7] + A[9] * A[3] * A[6];
        Inv[7] =  A[0] * A[6] * A[11] - A[0] * A[7] * A[10] - A[4] * A[2] * A[11]
                + A[4] * A[3] * A[10] + A[8] * A[2] * A[7] - A[8] * A[3] * A[6];
        Inv[11] = -A[0] * A[5] * A[11] + A[0] * A[7] * A[9] + A[4] * A[1] * A[11]
                 - A[4] * A[3] * A[9] - A[8] * A[1] * A[7] + A[8] * A[3] * A[5];
        Inv[15] =  A[0] * A[5] * A[10] - A[0] * A[6] * A[9] - A[4] * A[1] * A[10]
                 + A[4] * A[2] * A[9] + A[8] * A[1] * A[6] - A[8] * A[2] * A[5];

        const float Det = A[0] * Inv[0] + A[1] * Inv[4] + A[2] * Inv[8] + A[3] * Inv[12];
        if (!std::isfinite(Det) || std::abs(Det) <= 1e-12f)
        {
            Out = Identity();
            return false;
        }
        const float InvDet = 1.0f / Det;
        for (int I = 0; I < 16; ++I)
        {
            const float Val = Inv[I] * InvDet;
            if (!std::isfinite(Val))
            {
                Out = Identity();
                return false;
            }
            Out.M[I] = Val;
        }
        return true;
    }

    [[nodiscard]] FMat4 Inverse() const noexcept
    {
        FMat4 Out{};
        (void)TryInverse(Out);
        return Out;
    }

    [[nodiscard]] static FMat4 Translation(FVec3 T) noexcept
    {
        FMat4 R{};
        R.At(3, 0) = T.X;
        R.At(3, 1) = T.Y;
        R.At(3, 2) = T.Z;
        return R;
    }

    [[nodiscard]] static FMat4 Scale(FVec3 S) noexcept
    {
        FMat4 R{};
        R.At(0, 0) = S.X;
        R.At(1, 1) = S.Y;
        R.At(2, 2) = S.Z;
        return R;
    }

    [[nodiscard]] static FMat4 RotationX(float Rad) noexcept
    {
        const float C = std::cos(Rad), S = std::sin(Rad);
        FMat4 R{};
        R.At(1, 1) = C;  R.At(1, 2) = S;
        R.At(2, 1) = -S; R.At(2, 2) = C;
        return R;
    }

    [[nodiscard]] static FMat4 RotationY(float Rad) noexcept
    {
        const float C = std::cos(Rad), S = std::sin(Rad);
        FMat4 R{};
        R.At(0, 0) = C;  R.At(0, 2) = -S;
        R.At(2, 0) = S;  R.At(2, 2) = C;
        return R;
    }

    [[nodiscard]] static FMat4 RotationZ(float Rad) noexcept
    {
        const float C = std::cos(Rad), S = std::sin(Rad);
        FMat4 R{};
        R.At(0, 0) = C;  R.At(0, 1) = S;
        R.At(1, 0) = -S; R.At(1, 1) = C;
        return R;
    }

    [[nodiscard]] static FMat4 ComposeTRS(FVec3 Position, const FMat4& Rotation, FVec3 InScale) noexcept;
    [[nodiscard]] static FMat4 MakeTRS(FVec3 Position, FVec3 EulerRad, FVec3 InScale) noexcept;
    [[nodiscard]] static FMat4 MakeTRS(FVec3 Position, FQuat Rotation, FVec3 InScale) noexcept;

    [[nodiscard]] static FMat4 LookAt(FVec3 Eye, FVec3 Target, FVec3 Up) noexcept
    {
        FVec3 Forward = (Target - Eye).Normalized();
        if (!(Forward.LengthSq() > KMathEpsilonSq))
        {
            Forward = { 0.0f, 0.0f, -1.0f };
        }
        FVec3 Side = Forward.Cross(Up);
        if (!(Side.LengthSq() > KMathEpsilonSq))
        {
            Side = Forward.Cross({ 1.0f, 0.0f, 0.0f });
            if (!(Side.LengthSq() > KMathEpsilonSq))
            {
                Side = Forward.Cross({ 0.0f, 0.0f, 1.0f });
            }
        }
        Side = Side.Normalized();
        const FVec3 UpCorrected = Side.Cross(Forward);

        FMat4 R{};
        R.At(0, 0) = Side.X;        R.At(0, 1) = UpCorrected.X; R.At(0, 2) = -Forward.X;
        R.At(1, 0) = Side.Y;        R.At(1, 1) = UpCorrected.Y; R.At(1, 2) = -Forward.Y;
        R.At(2, 0) = Side.Z;        R.At(2, 1) = UpCorrected.Z; R.At(2, 2) = -Forward.Z;
        R.At(3, 0) = -Side.Dot(Eye);
        R.At(3, 1) = -UpCorrected.Dot(Eye);
        R.At(3, 2) = Forward.Dot(Eye);
        R.At(3, 3) = 1.0f;
        return R;
    }

    /// @brief API-agnostic right-handed perspective projection (NaN/degenerate-safe).
    [[nodiscard]] static FMat4 Perspective(float FovYRadians, float Aspect, float NearZ, float FarZ,
        EClipDepthRangeType DepthRange = EClipDepthRangeType::ReverseZeroToOne,
        EClipYOrientationType YOrientation = EClipYOrientationType::YUp) noexcept
    {
        const float SafeAspect = (std::isfinite(Aspect) && Aspect > 0.0f) ? Aspect : 1.0f;
        const float SafeNear   = (std::isfinite(NearZ) && NearZ > 0.0f) ? NearZ : 0.001f;
        const float SafeFar    = (std::isfinite(FarZ) && FarZ > SafeNear) ? FarZ : (SafeNear + 1.0f);
        const float SafeFov    = std::isfinite(FovYRadians)
            ? std::clamp(FovYRadians, 0.01f, KPi - 0.01f)
            : (KPi * 0.5f);
        const float Focal      = 1.0f / std::tan(0.5f * SafeFov);
        const float YSign      = (YOrientation == EClipYOrientationType::YDown) ? -1.0f : 1.0f;

        FMat4 R{};
        R.At(0, 0) = Focal / SafeAspect;
        R.At(1, 1) = YSign * Focal;
        R.At(2, 3) = -1.0f;
        R.At(3, 3) = 0.0f;

        switch (DepthRange)
        {
        case EClipDepthRangeType::ReverseZeroToOne:
            R.At(2, 2) = SafeNear / (SafeFar - SafeNear);
            R.At(3, 2) = (SafeFar * SafeNear) / (SafeFar - SafeNear);
            break;
        case EClipDepthRangeType::ZeroToOne:
            R.At(2, 2) = SafeFar / (SafeNear - SafeFar);
            R.At(3, 2) = (SafeFar * SafeNear) / (SafeNear - SafeFar);
            break;
        case EClipDepthRangeType::NegOneToOne:
            R.At(2, 2) = (SafeFar + SafeNear) / (SafeNear - SafeFar);
            R.At(3, 2) = (2.0f * SafeFar * SafeNear) / (SafeNear - SafeFar);
            break;
        }
        return R;
    }

    /// @brief API-agnostic right-handed infinite far-plane Reverse-Z perspective projection.
    [[nodiscard]] static FMat4 PerspectiveInfiniteReverseZ(float FovYRadians, float Aspect, float NearZ,
        EClipYOrientationType YOrientation = EClipYOrientationType::YUp) noexcept
    {
        const float SafeAspect = (std::isfinite(Aspect) && Aspect > 0.0f) ? Aspect : 1.0f;
        const float SafeNear   = (std::isfinite(NearZ) && NearZ > 0.0f) ? NearZ : 0.001f;
        const float SafeFov    = std::isfinite(FovYRadians)
            ? std::clamp(FovYRadians, 0.01f, KPi - 0.01f)
            : (KPi * 0.5f);
        const float Focal      = 1.0f / std::tan(0.5f * SafeFov);
        const float YSign      = (YOrientation == EClipYOrientationType::YDown) ? -1.0f : 1.0f;

        FMat4 R{};
        R.At(0, 0) = Focal / SafeAspect;
        R.At(1, 1) = YSign * Focal;
        R.At(2, 2) = 0.0f;
        R.At(2, 3) = -1.0f;
        R.At(3, 2) = SafeNear;
        R.At(3, 3) = 0.0f;
        return R;
    }

    /// @brief API-agnostic right-handed orthographic projection (NaN/degenerate-safe).
    [[nodiscard]] static FMat4 Orthographic(float Left, float Right, float Bottom, float Top,
        float NearZ, float FarZ,
        EClipDepthRangeType DepthRange = EClipDepthRangeType::ZeroToOne,
        EClipYOrientationType YOrientation = EClipYOrientationType::YUp) noexcept
    {
        const bool  bValidX = std::isfinite(Left) && std::isfinite(Right) && (std::abs(Right - Left) > KMathEpsilon);
        const bool  bValidY = std::isfinite(Bottom) && std::isfinite(Top) && (std::abs(Top - Bottom) > KMathEpsilon);
        const bool  bValidZ = std::isfinite(NearZ) && std::isfinite(FarZ) && (std::abs(FarZ - NearZ) > KMathEpsilon);
        const float SafeL   = bValidX ? Left : -1.0f;
        const float SafeR   = bValidX ? Right : 1.0f;
        const float SafeB   = bValidY ? Bottom : -1.0f;
        const float SafeT   = bValidY ? Top : 1.0f;
        const float SafeN   = bValidZ ? NearZ : 0.0f;
        const float SafeF   = bValidZ ? FarZ : 1.0f;

        const float InvRL = 1.0f / (SafeR - SafeL);
        const float InvTB = 1.0f / (SafeT - SafeB);
        const float InvFN = 1.0f / (SafeF - SafeN);
        const float YSign = (YOrientation == EClipYOrientationType::YDown) ? -1.0f : 1.0f;

        FMat4 R{};
        R.At(0, 0) = 2.0f * InvRL;
        R.At(1, 1) = YSign * 2.0f * InvTB;
        R.At(3, 0) = -(SafeR + SafeL) * InvRL;
        R.At(3, 1) = -YSign * (SafeT + SafeB) * InvTB;
        R.At(3, 3) = 1.0f;

        switch (DepthRange)
        {
        case EClipDepthRangeType::ZeroToOne:
            R.At(2, 2) = -InvFN;
            R.At(3, 2) = -SafeN * InvFN;
            break;
        case EClipDepthRangeType::ReverseZeroToOne:
            R.At(2, 2) = InvFN;
            R.At(3, 2) = SafeF * InvFN;
            break;
        case EClipDepthRangeType::NegOneToOne:
            R.At(2, 2) = -2.0f * InvFN;
            R.At(3, 2) = -(SafeF + SafeN) * InvFN;
            break;
        }
        return R;
    }
};

inline FFrustum FFrustum::FromViewProjection(const FMat4& ViewProj, EClipDepthRangeType DepthRange) noexcept
{
    const FVec4 R0 = ViewProj.Row(0);
    const FVec4 R1 = ViewProj.Row(1);
    const FVec4 R2 = ViewProj.Row(2);
    const FVec4 R3 = ViewProj.Row(3);

    FFrustum Out{};
    Out.Planes[0] = FPlane::Normalized(R3 + R0); // Left:   x + w >= 0
    Out.Planes[1] = FPlane::Normalized(R3 - R0); // Right:  w - x >= 0
    Out.Planes[2] = FPlane::Normalized(R3 + R1); // Bottom: y + w >= 0
    Out.Planes[3] = FPlane::Normalized(R3 - R1); // Top:    w - y >= 0
    switch (DepthRange)
    {
    case EClipDepthRangeType::ZeroToOne:
        Out.Planes[4] = FPlane::Normalized(R2);      // Near: z >= 0
        Out.Planes[5] = FPlane::Normalized(R3 - R2); // Far:  w - z >= 0
        break;
    case EClipDepthRangeType::ReverseZeroToOne:
        Out.Planes[4] = FPlane::Normalized(R3 - R2); // Near: w - z >= 0 (z <= w -> near maps to 1)
        Out.Planes[5] = FPlane::Normalized(R2);      // Far:  z >= 0 (far maps to 0)
        break;
    case EClipDepthRangeType::NegOneToOne:
        Out.Planes[4] = FPlane::Normalized(R3 + R2); // Near: z + w >= 0
        Out.Planes[5] = FPlane::Normalized(R3 - R2); // Far:  w - z >= 0
        break;
    }
    return Out;
}

inline FMat4 FMat4::ComposeTRS(FVec3 Position, const FMat4& Rotation, FVec3 InScale) noexcept
{
    FMat4 R = Rotation;
    for (int RowIdx = 0; RowIdx < 3; ++RowIdx)
    {
        R.At(0, RowIdx) *= InScale.X;
        R.At(1, RowIdx) *= InScale.Y;
        R.At(2, RowIdx) *= InScale.Z;
    }
    R.At(3, 0) = Position.X;
    R.At(3, 1) = Position.Y;
    R.At(3, 2) = Position.Z;
    R.At(3, 3) = 1.0f;
    return R;
}

inline FMat4 FMat4::MakeTRS(FVec3 Position, FVec3 EulerRad, FVec3 InScale) noexcept
{
    const FMat4 Rotation = RotationZ(EulerRad.Z) * RotationY(EulerRad.Y) * RotationX(EulerRad.X);
    return ComposeTRS(Position, Rotation, InScale);
}

inline FMat4 FMat4::MakeTRS(FVec3 Position, FQuat Rotation, FVec3 InScale) noexcept
{
    return ComposeTRS(Position, Rotation.ToMat4(), InScale);
}

inline FMat4 FQuat::ToMat4() const noexcept
{
    const float Xx = X * X, Yy = Y * Y, Zz = Z * Z;
    const float Xy = X * Y, Xz = X * Z, Yz = Y * Z;
    const float Wx = W * X, Wy = W * Y, Wz = W * Z;

    FMat4 R{};
    R.At(0, 0) = 1.0f - 2.0f * (Yy + Zz);
    R.At(0, 1) = 2.0f * (Xy + Wz);
    R.At(0, 2) = 2.0f * (Xz - Wy);
    R.At(1, 0) = 2.0f * (Xy - Wz);
    R.At(1, 1) = 1.0f - 2.0f * (Xx + Zz);
    R.At(1, 2) = 2.0f * (Yz + Wx);
    R.At(2, 0) = 2.0f * (Xz + Wy);
    R.At(2, 1) = 2.0f * (Yz - Wx);
    R.At(2, 2) = 1.0f - 2.0f * (Xx + Yy);
    return R;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Multi-dimensional Pure Mathematical Transforms (2D / 2.5D / 3D)
// Note: Render sorting policy (SortingLayer/OrderInLayer) lives in dedicated components, not math.
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Pure 2D LWC-safe transform (D1 double position + rotation radians + 2D scale).
struct FTransform2D
{
    FVec2d Position{};
    float  RotationRad = 0.0f;
    FVec2  Scale       = { 1.0f, 1.0f };

    [[nodiscard]] FMat4 ToRelativeMatrix(const FVec2d& Origin = {}) const noexcept
    {
        const FVec2 Rel = (Position - Origin).ToFloat();
        return FMat4::MakeTRS(FVec3{ Rel.X, Rel.Y, 0.0f }, FVec3{ 0.0f, 0.0f, RotationRad }, FVec3{ Scale.X, Scale.Y, 1.0f });
    }

    [[nodiscard]] constexpr bool operator==(const FTransform2D&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FTransform2D&) const noexcept = default;
};

/// @brief Pure 2.5D transform: 2D logical plane (X, Y) + real elevation + discrete floor index.
struct FTransform2_5D
{
    FVec2d       PlanarPosition{};
    double       Elevation  = 0.0; ///< Physical height above floor (jump, stairs, shadows)
    float        YawRad     = 0.0f;
    FVec3        Scale      = { 1.0f, 1.0f, 1.0f };
    std::int32_t FloorLayer = 0;   ///< Discrete floor/level index (multi-story dungeons, rooftops)

    [[nodiscard]] constexpr FVec3d ToAbsolute3d() const noexcept
    {
        return { PlanarPosition.X, PlanarPosition.Y, Elevation };
    }

    [[nodiscard]] FMat4 ToRelativeMatrix(const FVec3d& Origin = {}) const noexcept
    {
        const FVec3 Rel = (ToAbsolute3d() - Origin).ToFloat();
        return FMat4::MakeTRS(Rel, FVec3{ 0.0f, 0.0f, YawRad }, Scale);
    }

    [[nodiscard]] constexpr bool operator==(const FTransform2_5D&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FTransform2_5D&) const noexcept = default;
};

/// @brief 3D LWC-safe transform (D1 double position + quaternion rotation + scale).
struct FTransform3D
{
    FVec3d Position{};
    FQuat  Rotation = FQuat::Identity();
    FVec3  Scale    = { 1.0f, 1.0f, 1.0f };

    [[nodiscard]] FMat4 ToRelativeMatrix(const FVec3d& Origin = {}) const noexcept
    {
        const FVec3 Rel = (Position - Origin).ToFloat();
        return FMat4::MakeTRS(Rel, Rotation, Scale);
    }

    [[nodiscard]] constexpr bool operator==(const FTransform3D&) const noexcept = default;
    [[nodiscard]] constexpr bool operator!=(const FTransform3D&) const noexcept = default;
};

/// @brief Compact relative-space 3D transform (Maho2 compatibility, Euler radians).
struct FTransform
{
    FVec3 Position      = { 0.0f, 0.0f, 0.0f };
    FVec3 RotationEuler = { 0.0f, 0.0f, 0.0f };
    FVec3 Scale         = { 1.0f, 1.0f, 1.0f };

    [[nodiscard]] FMat4 ToMatrix() const noexcept
    {
        return FMat4::MakeTRS(Position, RotationEuler, Scale);
    }
};

// ── Layout & POD guarantees ──────────────────────────────────────────────────────────────────────

static_assert(std::is_trivially_copyable_v<FVec2> && std::is_trivially_copyable_v<FVec3>
        && std::is_trivially_copyable_v<FVec4>,
    "IMath f32 vectors must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FVec2d> && sizeof(FVec2d) == 16,
    "FVec2d must stay a 16-byte POD");
static_assert(std::is_trivially_copyable_v<FVec3d> && sizeof(FVec3d) == 24,
    "FVec3d must stay a 24-byte POD");
static_assert(std::is_trivially_copyable_v<FBox2d> && sizeof(FBox2d) == 32,
    "FBox2d must stay a 32-byte POD");
static_assert(std::is_trivially_copyable_v<FBox3d> && sizeof(FBox3d) == 48,
    "FBox3d must stay a 48-byte POD");
static_assert(std::is_trivially_copyable_v<FAabb2> && std::is_trivially_copyable_v<FAabb3>,
    "IMath AABBs must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FPlane> && std::is_trivially_copyable_v<FFrustum>,
    "FPlane and FFrustum must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FQuat> && std::is_trivially_copyable_v<FMat4>
        && sizeof(FMat4) == 64,
    "FQuat and FMat4 must stay trivially copyable and tightly packed");
static_assert(std::is_trivially_copyable_v<FTransform2D> && std::is_trivially_copyable_v<FTransform2_5D>
        && std::is_trivially_copyable_v<FTransform3D> && std::is_trivially_copyable_v<FTransform>,
    "All Maho transform types must stay trivially copyable ECS components");

} // namespace Maho
