// Unit tests for Plugins/Common/Math and Gameplay identity and world origin:
// f32/f64 vectors, empty-by-default boxes, quaternions (Slerp/Inverse), FMat4 (Inverse/Transpose/
// TransformPoint), FPlane/FFrustum, NaN-safe projections, pure 2D/2.5D/3D transforms + OBB->AABB,
// FEntityGuid, and FWorldOriginTracker (symmetric snap, per-axis rebase, ring overflow detection).
#include <Math/IMath.h>
#include <Math/SpaceTraits.h>
#include <ECS/EntityGuid.h>
#include <SceneFeature/WorldOriginTracker.h>

#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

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

    // 1. Vectors, FVec4 default zero, Quaternions (Slerp, Inverse)
    {
        const FVec4 Zero4{};
        CHECK(Zero4.X == 0.0f && Zero4.Y == 0.0f && Zero4.Z == 0.0f && Zero4.W == 0.0f);

        const FVec3 A{ 1.0f, 0.0f, 0.0f };
        const FVec3 B{ 0.0f, 1.0f, 0.0f };
        const FVec3 C = A.Cross(B);
        CHECK(Near(C.X, 0.0f) && Near(C.Y, 0.0f) && Near(C.Z, 1.0f));

        const FQuat Q90 = FQuat::FromAxisAngle({ 0.0f, 0.0f, 1.0f }, KPi * 0.5f);
        const FVec3 R   = Q90.RotateVector(A);
        CHECK(Near(R.X, 0.0f) && Near(R.Y, 1.0f) && Near(R.Z, 0.0f));

        const FQuat Inv = Q90.Inverse();
        const FVec3 Back = Inv.RotateVector(R);
        CHECK(Near(Back.X, 1.0f) && Near(Back.Y, 0.0f) && Near(Back.Z, 0.0f));

        const FQuat Half = FQuat::Slerp(FQuat::Identity(), Q90, 0.5f);
        const FVec3 R45  = Half.RotateVector(A);
        CHECK(Near(R45.X, 0.70710678f, 1e-3f) && Near(R45.Y, 0.70710678f, 1e-3f));

        const FVec3d Rd = Q90.RotateVector(FVec3d{ 100000.0, 0.0, 0.0 });
        CHECK(NearD(Rd.X, 0.0, 1e-2) && NearD(Rd.Y, 100000.0, 1e-2));
    }

    // 2. Empty-by-default boxes never drag bounds to (0,0,0)
    {
        FBox3d Box3{};
        CHECK(!Box3.IsValid() && Box3.IsEmpty());
        Box3.Encapsulate(FVec3d{ 500.0, 10.0, -300.0 });
        Box3.Encapsulate(FVec3d{ 510.0, 20.0, -290.0 });
        CHECK(Box3.IsValid());
        CHECK(NearD(Box3.Min.X, 500.0) && NearD(Box3.Max.X, 510.0));
        CHECK(NearD(Box3.Min.Z, -300.0) && NearD(Box3.Max.Z, -290.0));

        FAabb3 Aabb{};
        CHECK(!Aabb.IsValid() && Aabb.IsEmpty());
        Aabb.Encapsulate(FVec3{ 100.0f, 200.0f, 300.0f });
        CHECK(Aabb.IsValid() && Near(Aabb.Min.X, 100.0f) && Near(Aabb.Max.Z, 300.0f));

        FBox2d Box2{};
        CHECK(!Box2.IsValid());
        Box2.Encapsulate(FVec2d{ -40.0, -50.0 });
        CHECK(Box2.IsValid() && NearD(Box2.Max.X, -40.0));
    }

    // 3. FMat4 Inverse, Transpose, TransformPoint, and NaN-safe Projections + FFrustum
    {
        const FMat4 Trs = FMat4::MakeTRS(
            FVec3{ 12.0f, -4.0f, 7.5f },
            FQuat::FromAxisAngle({ 0.0f, 1.0f, 0.0f }, 0.75f),
            FVec3{ 2.0f, 3.0f, 0.5f });
        FMat4 Inv{};
        CHECK(Trs.TryInverse(Inv));
        const FVec3 P{ 1.5f, -2.0f, 4.0f };
        const FVec3 Back = Inv.TransformPoint(Trs.TransformPoint(P));
        CHECK(Near(Back.X, P.X, 1e-3f) && Near(Back.Y, P.Y, 1e-3f) && Near(Back.Z, P.Z, 1e-3f));

        const FMat4 Singular = FMat4::Scale({ 0.0f, 1.0f, 1.0f });
        CHECK(!Singular.TryInverse(Inv));

        const float NanVal = std::numeric_limits<float>::quiet_NaN();
        const FMat4 SafePersp = FMat4::Perspective(NanVal, NanVal, -1.0f, -2.0f);
        CHECK(std::isfinite(SafePersp.At(0, 0)) && std::isfinite(SafePersp.At(2, 2)));
        const FMat4 SafeOrtho = FMat4::Orthographic(5.0f, 5.0f, NanVal, 1.0f, 0.0f, 0.0f);
        CHECK(std::isfinite(SafeOrtho.At(0, 0)) && std::isfinite(SafeOrtho.At(1, 1)));

        const FMat4 View = FMat4::LookAt({ 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 1.0f, 0.0f });
        const FMat4 Proj = FMat4::Perspective(KPi * 0.5f, 1.0f, 1.0f, 100.0f,
            EClipDepthRangeType::ReverseZeroToOne, EClipYOrientationType::YUp);
        const FFrustum Frustum = FFrustum::FromViewProjection(Proj * View, EClipDepthRangeType::ReverseZeroToOne);
        CHECK(Frustum.ContainsPoint({ 0.0f, 0.0f, -10.0f }));
        CHECK(!Frustum.ContainsPoint({ 0.0f, 0.0f, 5.0f }));
        CHECK(!Frustum.ContainsPoint({ 0.0f, 0.0f, -150.0f }));
        CHECK(Frustum.IntersectsAabb(FAabb3{ { -1.0f, -1.0f, -20.0f }, { 1.0f, 1.0f, -18.0f } }));
        CHECK(!Frustum.IntersectsAabb(FAabb3{ { 100.0f, 100.0f, -10.0f }, { 102.0f, 102.0f, -8.0f } }));
    }

    // 4. SpaceTraits<2D / 2.5D / 3D> transform composition + exact OBB->AABB
    {
        FTransform2D P2{};
        P2.Position    = { 10.0, 20.0 };
        P2.RotationRad = KPi * 0.5f;
        P2.Scale       = { 2.0f, 2.0f };

        FTransform2D L2{};
        L2.Position = { 3.0, 0.0 };

        const FTransform2D W2 = TSpaceTraits<ESpaceDimType::Space2D>::ComposeTransform(P2, L2);
        CHECK(NearD(W2.Position.X, 10.0, 1e-4));
        CHECK(NearD(W2.Position.Y, 26.0, 1e-4));

        // 45-degree rotated 2D square of half-extents (1, 1) -> world half-extent sqrt(2)
        FTransform2D Rot45{};
        Rot45.RotationRad = KPi * 0.25f;
        const FAabb3 Box45 = TSpaceTraits<ESpaceDimType::Space2D>::ComputeRelativeWorldAabb(
            Rot45, { 0.0f, 0.0f }, { 1.0f, 1.0f, 0.0f });
        CHECK(Near(Box45.Max.X, 1.4142135f, 1e-3f) && Near(Box45.Max.Y, 1.4142135f, 1e-3f));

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
        P3.Scale    = { 1.0f, 2.0f, 1.0f };
        FTransform3D L3{};
        L3.Position = { 10.0, 5.0, 0.0 };
        const FTransform3D W3 = TSpaceTraits<ESpaceDimType::Space3D>::ComposeTransform(P3, L3);
        CHECK(NearD(W3.Position.X, 100000.0, 1e-3));
        CHECK(NearD(W3.Position.Y, 20.0, 1e-3));
        CHECK(NearD(W3.Position.Z, -50010.0, 1e-3));

        // 3D OBB rotated 90 deg around Y swaps X and Z extents; scaled Y doubles Y extent.
        const FAabb3 Aabb3 = TSpaceTraits<ESpaceDimType::Space3D>::ComputeRelativeWorldAabb(
            P3, { 0.0f, 0.0f, 0.0f }, { 4.0f, 1.0f, 0.5f });
        CHECK(Near(Aabb3.Max.X, 0.5f, 1e-3f) && Near(Aabb3.Max.Y, 2.0f, 1e-3f) && Near(Aabb3.Max.Z, 4.0f, 1e-3f));
    }

    // 5. FEntityGuid Parse/ToString and FWorldOriginTracker (per-axis + ring overflow)
    {
        const FEntityGuid G = FEntityGuid::FromName("Hero.001", 42);
        CHECK(G.IsValid());
        const std::string S = G.ToString();
        CHECK(S.size() == 32);
        FEntityGuid Parsed{};
        CHECK(FEntityGuid::Parse(S, Parsed) && Parsed == G);
        CHECK(!FEntityGuid::Parse("not-a-guid", Parsed));

        FWorldOriginTracker Tracker;
        Tracker.Configure(ELwcPolicyType::TileRebase, ERebaseAxisMaskType::XZ, 16384.0, 512.0, 256.0);

        // Moving X past threshold should snap X only (Z stays 0, Y disabled).
        CHECK(Tracker.Update({ 600.0, 9999.0, 100.0 }));
        CHECK(NearD(Tracker.GetState().Origin.X, 512.0));
        CHECK(NearD(Tracker.GetState().Origin.Y, 0.0));
        CHECK(NearD(Tracker.GetState().Origin.Z, 0.0));

        // Staying at 600 must NOT ping-pong rebase.
        CHECK(!Tracker.Update({ 600.0, 9999.0, 100.0 }));

        // Test ring overflow reporting (> 64 rebases).
        std::uint64_t SlowCursor = 1;
        for (int I = 2; I <= 80; ++I)
        {
            CHECK(Tracker.Update({ static_cast<double>(I) * 1024.0, 0.0, 0.0 }));
        }
        std::vector<FWorldOriginRebaseEvent> Events;
        bool bOverflowed = false;
        const std::size_t ReadCount = Tracker.ReadRebaseEvents(SlowCursor, Events, &bOverflowed);
        CHECK(bOverflowed);
        CHECK(ReadCount == FOriginRebaseEventRing::KCapacity);
        std::uint64_t FirstRead = 0;
        CHECK(Tracker.ReadRebaseEvents(FirstRead, Events, &bOverflowed) == ReadCount);
        CHECK(bOverflowed && FirstRead == SlowCursor && Events.front().Sequence > 1);
        CHECK(Tracker.ReadRebaseEvents(FirstRead, Events, &bOverflowed) == 0 && !bOverflowed);
    }

    std::printf("MahoMathTests: ALL PASSED\n");
    return 0;
}

} // namespace

int main()
{
    return RunTests();
}
