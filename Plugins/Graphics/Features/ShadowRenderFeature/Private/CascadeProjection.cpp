// Copyright (c) 2026 Maho Engine contributors.
#include <ShadowRenderFeature/CascadeProjection.h>
#include "CascadeProjection.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace Maho::Shadow
{
namespace
{
struct FSlice
{
    FVec3d Center, X, Y;

    double RadiusSquared(FVec3d Origin) const noexcept
    {
        const auto D = Center - Origin;
        return std::max({(D + X + Y).LengthSq(), (D + X - Y).LengthSq(),
                         (D - X + Y).LengthSq(), (D - X - Y).LengthSq()});
    }
};

// Intersect the four side planes with a plane at a known view distance.
// This avoids dividing by the homogeneous W of an infinite far plane.
struct FView
{
    FVec3d Origin, Step, X, Y;
    double Near = 0, W = 0, WStep = 0;

    bool Set(const FCascadeProjectionInput& Input, FVec3d Eye) noexcept
    {
        const auto& M = Input.ViewProjection;
        if (!std::ranges::all_of(M, [](float V) { return std::isfinite(V); })) return false;
        const FVec3d A{M[0], M[4], M[8]}, B{M[1], M[5], M[9]};
        const FVec3d Z{M[2], M[6], M[10]}, H{M[3], M[7], M[11]};
        constexpr double Tolerance = 32 * std::numeric_limits<float>::epsilon();
        FVec3d Forward;
        WStep = H.Length();
        if (WStep > 0)
        {
            // The perspective eye must be the common apex of the side
            // planes. Cancel only round-off in the projected camera.
            const auto AtEye = [Eye, Scale = std::max(Eye.Length(), 1.)](FVec3d Row, double Offset)
            {
                return std::abs(Row.Dot(Eye) + Offset) <= Tolerance * (Scale * Row.Length() + std::abs(Offset));
            };
            if (!AtEye(A, M[12]) || !AtEye(B, M[13]) || !AtEye(H, M[15])) return false;
            Forward = H / WStep;
            if (Z.Cross(Forward).Length() > Tolerance * Z.Length()) return false;
            const double Slope = Z.Dot(Forward) / WStep;
            if (Input.ReverseZ ? Slope > Tolerance : Slope < 1. - Tolerance) return false;
        }
        else
        {
            W = M[15];
            if (!(W > 0) || !(Z.LengthSq() > 0)) return false;
            Forward = Z / (Input.ReverseZ ? -Z.Length() : Z.Length());
        }

        // X and Y are the world offsets for one unit of clip X or Y at
        // fixed view depth. Reconstruct corners relative to the eye to
        // keep the fitted radius stable under translation.
        const double Det = A.Dot(B.Cross(Forward));
        if (std::abs(Det) <= Tolerance * A.Length() * B.Length()) return false;
        X = B.Cross(Forward) / Det;
        Y = Forward.Cross(A) / Det;
        if (WStep == 0)
            Origin = -X * (A.Dot(Eye) + M[12]) - Y * (B.Dot(Eye) + M[13]);
        Step = Forward - X * A.Dot(Forward) - Y * B.Dot(Forward);

        const double NearZ = Input.ReverseZ ? 1. : 0.;
        Near = (NearZ * W - Z.Dot(Eye) - M[14]) / (Z.Dot(Forward) - NearZ * WStep);
        return std::isfinite(Near) && W + WStep * Near > 0;
    }

    FSlice At(double Distance) const noexcept
    {
        const double ClipW = W + WStep * Distance;
        return {Origin + Step * Distance, X * ClipW, Y * ClipW};
    }
};
} // namespace

bool BuildCascadeProjections(const FCascadeProjectionInput& Input, std::span<FShaderMatrix4> Out) noexcept
{
    const FVec3d Eye{Input.Camera[0], Input.Camera[1], Input.Camera[2]};
    const FVec3d Direction{Input.Direction[0], Input.Direction[1], Input.Direction[2]};
    const double Extension = Input.CasterExtension;
    FView View;
    if (Out.empty() || Out.size() > 4 || Out.size() != Input.Distances.size()
        || !Input.TileResolution || Input.TileResolution > INT32_MAX / FCascadeGrid::Compact(Out.size()).Columns
        || !std::isfinite(Extension) || Extension < 0 || !Eye.IsFinite()
        || !Direction.IsFinite() || !(Direction.Length() > 1.e-9) || !View.Set(Input, Eye)) return false;

    const auto Z = Direction.Normalized();
    const auto Up = std::abs(Z.Z) > .999 ? FVec3d{1, 0, 0} : FVec3d{0, 0, 1};
    const auto X = Up.Cross(Z).Normalized();
    const auto Y = Z.Cross(X);
    // SampleDirectionalShadow admits |ndc.xy| <= .97. Reserve .02 for
    // rounding and bias, plus half a texel for snapping the tile center.
    const double Tile = Input.TileResolution;
    const double Coverage = .95 - (Tile > 1 ? 1. / Tile : 0.);
    std::array<FShaderMatrix4, 4> Result{};
    auto First = View.At(View.Near);
    double Previous = View.Near;
    for (std::size_t I = 0; I < Out.size(); ++I)
    {
        const double Distance = Input.Distances[I];
        if (!std::isfinite(Distance) || !(Distance > 0 && Distance > Previous)) return false;
        const auto Last = View.At(Distance);
        const auto Center = (First.Center + Last.Center) * .5;
        const double Radius = std::sqrt(std::max(First.RadiusSquared(Center), Last.RadiusSquared(Center)));
        const auto Position = Eye + Center;
        const double Bound = Position.Length() + Radius + Extension;
        // Reject coordinates whose float conversion or clip transform
        // could consume the coverage margin. Rebase such scenes first.
        if (!std::isfinite(Bound) || Bound > std::numeric_limits<float>::max() / 4.
            || !(Radius > 8 * std::numeric_limits<float>::epsilon() * Bound / .02)
            || Radius < std::numeric_limits<float>::min()) return false;

        const double Scale = Coverage / Radius;
        const auto Snap = [Scale, Tile](double Coordinate)
        {
            const double Clip = Coordinate * Scale;
            return Tile > 1 ? std::round(Clip * Tile * .5) * (2. / Tile) : Clip;
        };
        const double HalfDepth = 1.02 * Radius;
        const double DepthScale = 1. / (2. * HalfDepth + Extension);
        auto& M = Result[I];
        M = {float(X.X * Scale), float(Y.X * Scale), float(Z.X * DepthScale), 0,
             float(X.Y * Scale), float(Y.Y * Scale), float(Z.Y * DepthScale), 0,
             float(X.Z * Scale), float(Y.Z * Scale), float(Z.Z * DepthScale), 0,
             float(-Snap(X.Dot(Position))), float(-Snap(Y.Dot(Position))),
             float((HalfDepth + Extension - Z.Dot(Position)) * DepthScale), 1};
        if (!IsValidCascadeProjection(M)) return false;
        First = Last;
        Previous = Distance;
    }
    std::copy_n(Result.begin(), Out.size(), Out.begin());
    return true;
}
} // namespace Maho::Shadow
