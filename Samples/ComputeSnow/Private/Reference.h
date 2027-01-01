#pragma once

#include <ComputeSnow/Snow.h>

#include <algorithm>
#include <cmath>

namespace Maho::ComputeSnow::Reference
{
// The grid starts with 1/8 m of uncompressed snow. This step adds 1/8 m.
// Node (4,3) receives half pressure from each source. At (3,3) and
// (5,3), only the footprint contributes, with pressure 3/8.
// Expected depths are 1/8 m in the centre and 2/11 m at the neighbours.
// The clipped footprint at (0,0) has pressure 3/16. Another flake
// hits (7,5) at exactly the end of its segment. All other nodes stay
// at 1/4 m. Values below are independent of the simulation kernels.
inline constexpr std::uint32_t Width = 9, Height = 7;
inline constexpr float Pitch = .125f;
inline constexpr double Tolerance = 2.e-6;

inline FTracks Tracks()
{
    return {1,.125f,{{1,.5f,.375f,.25f,.125f,.5f},{2,-.0625f,0,.125f,.125f,.25f}}};
}

inline FParticles Particles()
{
    return {1,{
        {1,.5f,.375f,.25f,0,.125f,.5f},           // Downward crossing.
        {2,.5f,.375f,.125f,0,.125f,1.f},         // Already touching.
        {3,.5f,.375f,0,.5f,.125f,1.f},           // Upward.
        {4,3.f,4.f,.25f,0,.125f,1.f},            // Outside grid.
        {5,.875f,.625f,.5f,.125f,.125f,.25f},    // End exactly at surface.
        {6,.25f,.25f,.5f,.25f,.125f,1.f}         // Did not reach surface.
    }};
}

inline double Compression(std::uint32_t X, std::uint32_t Y)
{
    if (X == 4 && Y == 3) return .5 + .5;
    if ((X == 3 || X == 5) && Y == 3) return 3./8.;
    if (X == 0 && Y == 0) return 3./16.;
    if (X == 7 && Y == 5) return .25;
    return 0.;
}

inline double Depth(std::uint32_t X, std::uint32_t Y)
{
    return .25/(1.+Compression(X,Y));
}

// Check the tangent-plane equations and unit length without reconstructing
// the normal using the implementation's normalization code.
inline bool TangentPlane(std::uint32_t X, std::uint32_t Y, const FVertex& P)
{
    const auto L = X == 0 ? X : X-1, R = std::min(X+1,Width-1);
    const auto B = Y == 0 ? Y : Y-1, T = std::min(Y+1,Height-1);
    const double U = (R-L)*double(Pitch)*P.NX + (Depth(R,Y)-Depth(L,Y))*P.NZ;
    const double V = (T-B)*double(Pitch)*P.NY + (Depth(X,T)-Depth(X,B))*P.NZ;
    const double Norm2 = P.NX*P.NX + P.NY*P.NY + P.NZ*P.NZ;
    return std::abs(U) < Tolerance && std::abs(V) < Tolerance && P.NZ > 0
        && std::abs(Norm2-1.) < Tolerance;
}
}
