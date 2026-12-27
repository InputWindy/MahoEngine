// Adapted from Maho2 VirtualShadowMap (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <VirtualShadowMap/VirtualShadowMap.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <tuple>

namespace Maho::VirtualShadow::Detail
{
constexpr std::uint32_t Resolution = RootPages * PageSize;
constexpr std::uint32_t MaskBit = 1, ClipmapBit = 2, CubeBit = 4, SpotBit = 8;
constexpr std::array<FShaderFloat3, 6> Faces{{
    {1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1}}};

inline bool Finite(const auto& Values)
{
    return std::ranges::all_of(Values, [](auto V) { return std::isfinite(V); });
}

inline bool Positive(float Value)
{
    return std::isfinite(Value) && Value > 0;
}

using FAxis = std::array<double,3>;

inline double Dot(const FAxis& A, const FShaderFloat3& B)
{
    return A[0]*B[0] + A[1]*B[1] + A[2]*B[2];
}

inline FAxis Cross(const FAxis& A, const FAxis& B)
{
    return {A[1]*B[2]-A[2]*B[1], A[2]*B[0]-A[0]*B[2], A[0]*B[1]-A[1]*B[0]};
}

inline bool Normalize(FAxis& A)
{
    const auto Len = std::hypot(A[0], A[1], A[2]);
    if (!(Len > 1.e-9) || !std::isfinite(Len)) return false;
    for (auto& C : A) C /= Len;
    return true;
}

struct FLightBasis
{
    FAxis X{}, Y{}, Z{};
    bool Set(const FShaderFloat3& D)
    {
        Z = {D[0], D[1], D[2]};
        if (!Normalize(Z)) return false;
        X = Cross(std::abs(Z[2]) > .999 ? FAxis{1,0,0} : FAxis{0,0,1}, Z);
        if (!Normalize(X)) return false;
        Y = Cross(Z,X);
        return true;
    }
};

// Clipmap positions snap in light space, using double for quantization.
// A one-page scroll translates table addresses but preserves physical keys.
inline bool Directional(const FDirectional& Light, std::uint32_t I, FShadowProjection& P)
{
    FLightBasis B;
    if (!B.Set(Light.Direction) || !Finite(Light.Origin) || !Positive(Light.NearRadius)
        || !Positive(Light.DepthScale) || !std::isfinite(Light.LodBias)) return false;
    const double Radius = std::ldexp(double(Light.NearRadius), static_cast<int>(I));
    const double Span = 4 * Radius;
    const double X = std::floor(Dot(B.X, Light.Origin)*RootPages/Span + .5);
    const double Y = std::floor(Dot(B.Y, Light.Origin)*RootPages/Span + .5);
    if (std::abs(X) >= (1 << 22) || std::abs(Y) >= (1 << 22)) return false;
    const double ZScale = -.5 / (Radius * Light.DepthScale);
    auto& M = P.WorldToShadowUv;
    for (unsigned K=0; K<3; ++K)
    {
        M[K*4+0] = float(B.X[K]/Span);
        M[K*4+1] = float(B.Y[K]/Span);
        M[K*4+2] = float(B.Z[K]*ZScale);
    }
    M[12] = float(.5 - X/RootPages);
    M[13] = float(.5 - Y/RootPages);
    M[14] = float(.5 - Dot(B.Z,Light.Origin)*ZScale);
    M[15] = 1;
    auto& V = P.ShadowViewToClip;
    V[0] = V[5] = float(2./Span);
    V[10] = float(ZScale);
    V[14] = .5f;
    V[15] = 1;
    P.Meta = {I*TableStride, 0, Resolution, ClipmapBit};
    P.Params[0] = Light.LodBias;
    P.Params[2] = float(I);
    P.LightParams = {Light.Origin[0],Light.Origin[1],Light.Origin[2],Light.NearRadius};
    return Finite(M) && Finite(V) && V[0] > 0 && V[10] < 0;
}

inline bool Local(const FLocal& L, std::uint32_t Face, std::uint32_t I, FShadowProjection& P)
{
    const bool Point = L.Type == ELocal::Point;
    FLightBasis B;
    if ((!Point && L.Type != ELocal::Spot) || !Positive(L.Radius) || !Finite(L.Position)
        || !std::isfinite(L.LodBias) || (!Point && !(L.CosOuter > 0 && L.CosOuter < 1))
        || !B.Set(Point ? Faces[Face] : L.Direction)) return false;
    const double Cos = L.CosOuter;
    const double Focal = Point ? 1. : Cos/std::sqrt(1.-Cos*Cos);
    const double Near = .002 * L.Radius, Far = 1.05 * L.Radius;
    const double A = -Near / (Far - Near), D = Near * Far / (Far - Near);
    auto& V = P.ShadowViewToClip;
    V[0] = V[5] = float(Focal);
    V[10] = float(A);
    V[11] = 1;
    V[14] = float(D);
    auto& M = P.WorldToShadowUv;
    for (unsigned K=0; K<3; ++K)
    {
        M[K*4+0] = float(.5 * (B.X[K]*Focal + B.Z[K]));
        M[K*4+1] = float(.5 * (B.Y[K]*Focal + B.Z[K]));
        M[K*4+2] = float(B.Z[K]*A);
        M[K*4+3] = float(B.Z[K]);
    }
    const double Z = Dot(B.Z,L.Position);
    M[12] = float(-.5 * (Dot(B.X,L.Position)*Focal + Z));
    M[13] = float(-.5 * (Dot(B.Y,L.Position)*Focal + Z));
    M[14] = float(D - A*Z);
    M[15] = float(-Z);
    P.Meta = {I*TableStride,0,Resolution,Point ? CubeBit : SpotBit};
    P.Params[0] = L.LodBias;
    P.LightParams = {L.Position[0], L.Position[1], L.Position[2], L.Radius};
    return Finite(V) && Finite(M) && V[14] > 0;
}

struct FSnapshot
{
    std::vector<FShadowProjection> Lights;
    std::vector<std::uint32_t> LocalIndices;
    std::vector<FPage> Pages;
    std::vector<std::uint32_t> Physical;
};

inline bool BuildProjections(const FRequest& R, FSnapshot& Snapshot)
{
    const auto N = R.Sun ? R.Sun->Levels : 0u;
    if ((R.Sun && !N) || N > 17 || R.LocalLights.size() > 41 || R.Dilation > 1
        || !Positive(R.PixelScale) || !std::isfinite(R.GlobalLodBias)) return false;
    auto& Lights = Snapshot.Lights;
    for (unsigned I = 0; I < N; ++I)
        if (!Directional(*R.Sun,I,Lights.emplace_back())) return false;
    for (const auto& L : R.LocalLights)
    {
        const auto Count = L.Type == ELocal::Point ? 6u : 1u;
        if (Lights.size() + Count > 41) return false;
        Snapshot.LocalIndices.push_back(static_cast<unsigned>(Lights.size()) + 1u);
        for (unsigned F = 0; F < Count; ++F)
        {
            const auto Index = static_cast<unsigned>(Lights.size());
            if (!Local(L,F,Index,Lights.emplace_back())) return false;
        }
    }
    for (auto& P : Lights)
    {
        P.Meta[3] |= R.ReceiverMasks ? MaskBit : 0u;
        P.Params[1] = R.GlobalLodBias;
        if (!std::isfinite(P.Params[0] + P.Params[1]) || std::abs(P.Params[0] + P.Params[1]) > 64) return false;
    }
    return !Lights.empty();
}

inline FShaderFloat4 Project(const FShaderMatrix4& M, const FShaderFloat3& P)
{
    FShaderFloat4 Out{};
    for (unsigned I=0; I<4; ++I)
        Out[I] = M[I]*P[0] + M[4+I]*P[1] + M[8+I]*P[2] + M[12+I];
    return Out;
}

inline float Distance(const FShaderFloat3& World, const FShaderFloat4& Origin)
{
    return std::hypot(World[0]-Origin[0],World[1]-Origin[1],World[2]-Origin[2]);
}

inline std::uint32_t Offset(std::uint32_t Mip)
{
    std::uint32_t Start = 0;
    for (std::uint32_t I = 0; I < Mip; ++I) Start += (RootPages>>I)*(RootPages>>I);
    return Start;
}

inline bool Intersects(const FShaderMatrix4& Page, const FBounds& B)
{
    // Reject only when all eight corners lie outside the same clip plane.
    std::uint32_t Outside = 63u;
    for (unsigned K=0; K<8; ++K)
    {
        const auto P = Project(Page,{(K&1 ? B.Max : B.Min)[0], (K&2 ? B.Max : B.Min)[1],
                                    (K&4 ? B.Max : B.Min)[2]});
        if (!Finite(P)) return true;
        Outside &= unsigned(P[0]<-P[3]) | (unsigned(P[0]>P[3])<<1)
                 | (unsigned(P[1]<-P[3])<<2) | (unsigned(P[1]>P[3])<<3)
                 | (unsigned(P[2]<0)<<4) | (unsigned(P[2]>P[3])<<5);
        if (!Outside) return true;
    }
    return false;
}

inline FShaderMatrix4 PageMatrix(FShaderMatrix4 M, unsigned Dim, unsigned X, unsigned Y)
{
    for (unsigned K=0; K<16; K+=4)
    {
        M[K+0] = 2.f * float(Dim) * M[K+0] - float(2u*X + 1u)*M[K+3];
        M[K+1] = 2.f * float(Dim) * M[K+1] - float(2u*Y + 1u)*M[K+3];
    }
    return M;
}
} // namespace Maho::VirtualShadow::Detail
