// Unit tests for Plugins/Common/Math: f32/f64 vectors, boxes, quaternions, API-agnostic projections,
// multi-dimensional transforms (2D / 2.5D / 3D), and TSpaceTraits<Dim>.
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>

#include <cmath>
#include <cstdio>

namespace
{

bool Near(float A, float B, float Eps = 1e-4f) noexcept
{
    return std::abs(A - B) <= Eps;
}

bool NearD(double A, double B, double Eps = 1e-9) noexcept
{
    return std::abs(A - B) <= Eps;
}

#define CHECK(Expr)                                                                        \
    do                                                                                     \
    {                                                                                      \
        if (!(Expr))                                                                       \
        {                                                                                  \
            std::fprintf(stderr, "MathTests FAILED at line %d: %s\n", __LINE__, #Expr);    \
            return 1;                                                                      \
        }                                                                                  \
    } while (false)

int RunTests()
{
    using namespace Maho;

    // 1. Vectors & Quaternions
    {
        const FVec3 A{ 1.0f, 0.0f, 0.0f };
        const FVec3 B{ 0.0f, 1.0f, 0.0f };
        const FVec3 C = A.Cross(B);
        CHECK(Near(C.X, 0.0f) && Near(C.Y, 0.0f) && Near(C.Z, 1.0f));

        const FQuat Q90 = FQuat::FromAxisAngle({ 0.0f, 0.0f, 1.0f }, KPi * 0.5f);
        const FVec3 R   = Q90.RotateVector(A);
        CHECK(Near(R.X, 0.0f) && Near(R.Y, 1.0f) && Near(R.Z, 0.0f));

        const FVec3d Rd = Q90.RotateVector(FVec3d{ 100000.0, 0.0, 0.0 });
        CHECK(NearD(Rd.X, 0.0, 1e-2) && NearD(Rd.Y, 100000.0, 1e-2));
    }

    // 2. Double precision LWC coordinates at 200 km scale
    {
        const FVec3d Origin{ 200000.0, 0.0, -150000.0 };
        const FVec3d Pos{ 200012.345, 3.25, -149987.655 };
        const FVec3  Rel = (Pos - Origin).ToFloat();
        const FVec3d Roundtrip = Origin + FVec3d::FromFloat(Rel);
        CHECK(NearD(Roundtrip.X, Pos.X, 1e-3));
        CHECK(NearD(Roundtrip.Y, Pos.Y, 1e-3));
        CHECK(NearD(Roundtrip.Z, Pos.Z, 1e-3));
    }

    // 3. API-agnostic Perspective & Orthographic depth conventions
    {
        const FMat4 RevZ = FMat4::Perspective(KPi * 0.5f, 1.0f, 0.1f, 100.0f,
            EClipDepthRangeType::ReverseZeroToOne, EClipYOrientationType::YDown);
        const FVec4 NearClip = RevZ * FVec4{ 0.0f, 0.0f, -0.1f, 1.0f };
        const FVec4 FarClip  = RevZ * FVec4{ 0.0f, 0.0f, -100.0f, 1.0f };
        CHECK(Near(NearClip.Z / NearClip.W, 1.0f, 1e-3f));
        CHECK(Near(FarClip.Z / FarClip.W, 0.0f, 1e-3f));
        CHECK(RevZ.At(1, 1) < 0.0f);

        const FMat4 StdZ = FMat4::Perspective(KPi * 0.5f, 1.0f, 0.1f, 100.0f,
            EClipDepthRangeType::ZeroToOne, EClipYOrientationType::YUp);
        const FVec4 NearStd = StdZ * FVec4{ 0.0f, 0.0f, -0.1f, 1.0f };
        const FVec4 FarStd  = StdZ * FVec4{ 0.0f, 0.0f, -100.0f, 1.0f };
        CHECK(Near(NearStd.Z / NearStd.W, 0.0f, 1e-3f));
        CHECK(Near(FarStd.Z / FarStd.W, 1.0f, 1e-3f));
        CHECK(StdZ.At(1, 1) > 0.0f);

        const FMat4 Ortho = FMat4::Orthographic(-10.0f, 10.0f, -5.0f, 5.0f, 0.0f, 100.0f,
            EClipDepthRangeType::ZeroToOne, EClipYOrientationType::YUp);
        const FVec4 Corner = Ortho * FVec4{ 10.0f, 5.0f, 0.0f, 1.0f };
        CHECK(Near(Corner.X, 1.0f) && Near(Corner.Y, 1.0f) && Near(Corner.Z, 0.0f));
    }

    // 4. SpaceTraits<2D / 2.5D / 3D> transform composition
    {
        FTransform2D P2{};
        P2.Position    = { 10.0, 20.0 };
        P2.RotationRad = KPi * 0.5f;
        P2.Scale       = { 2.0f, 2.0f };
        P2.SortingLayer = 3;
        P2.OrderInLayer = 5;

        FTransform2D L2{};
        L2.Position     = { 3.0, 0.0 };
        L2.OrderInLayer = 2;

        const FTransform2D W2 = TSpaceTraits<ESpaceDimType::Space2D>::ComposeTransform(P2, L2);
        CHECK(NearD(W2.Position.X, 10.0, 1e-4));
        CHECK(NearD(W2.Position.Y, 26.0, 1e-4));
        CHECK(W2.SortingLayer == 3 && W2.OrderInLayer == 7);

        FTransform2_5D P25{};
        P25.PlanarPosition = { 5.0, 5.0 };
        P25.Elevation      = 3.0;
        P25.FloorLayer     = 1;

        FTransform2_5D L25{};
        L25.PlanarPosition = { 2.0, -1.0 };
        L25.Elevation      = 1.5;
        L25.FloorLayer     = 1;

        const FTransform2_5D W25 = TSpaceTraits<ESpaceDimType::Space2_5D>::ComposeTransform(P25, L25);
        CHECK(NearD(W25.PlanarPosition.X, 7.0) && NearD(W25.PlanarPosition.Y, 4.0));
        CHECK(NearD(W25.Elevation, 4.5) && W25.FloorLayer == 2);

        FTransform3D P3{};
        P3.Position = { 100000.0, 10.0, -50000.0 };
        P3.Rotation = FQuat::FromAxisAngle({ 0.0f, 1.0f, 0.0f }, KPi * 0.5f);
        FTransform3D L3{};
        L3.Position = { 0.0, 2.0, 5.0 };

        const FTransform3D W3 = TSpaceTraits<ESpaceDimType::Space3D>::ComposeTransform(P3, L3);
        CHECK(NearD(W3.Position.X, 100005.0, 1e-3));
        CHECK(NearD(W3.Position.Y, 12.0, 1e-3));
        CHECK(NearD(W3.Position.Z, -50000.0, 1e-3));
    }

    // 5. Strict vs inclusive box overlap
    {
        const FBox3d Left{ { 0.0, 0.0, 0.0 }, { 10.0, 10.0, 10.0 } };
        const FBox3d Touching{ { 10.0, 0.0, 0.0 }, { 20.0, 10.0, 10.0 } };
        CHECK(Left.Intersects(Touching));
        CHECK(!Left.OverlapsStrictly(Touching));
    }

    return 0;
}

} // namespace

int main()
{
    return RunTests();
}
