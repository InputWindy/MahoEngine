// Copyright (c) 2026 Maho Engine contributors.
#include "ShadowVertex.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>

namespace
{
using namespace Maho;
using namespace Maho::GPUDriven;
using Maho::GPUDriven::Private::FShadowVertices;

constexpr auto Invalid = std::numeric_limits<float>::quiet_NaN();
constexpr FShaderFloat2 MeshUV{.333251953125f, -.75f}; // half(1/3), half(-3/4)
constexpr float Snapped = 65536.f / 65535.f;           // midpoint of the [0,2] UNorm16 domain

void Check(bool Ok, std::source_location Where = std::source_location::current())
{
    if (!Ok) throw std::runtime_error("ShadowVertexTests.cpp line " + std::to_string(Where.line()));
}

void Expect(const FShadowVertices& Source, std::uint32_t I, FShaderFloat3 Expected, FShaderFloat2 ExpectedUV,
            std::source_location Where = std::source_location::current())
{
    FShaderFloat3 Position{};
    FQuantizedUV UV{};
    Check(Source.Read(I, Position, UV), Where);
    for (unsigned K = 0; K < 3; ++K) Check(std::abs(Position[K] - Expected[K]) <= 4.e-6f, Where);
    Check(DecodeQuantizedUV(UV) == ExpectedUV, Where);
}

void Reject(const FShadowVertices& Source, std::uint32_t I,
            std::source_location Where = std::source_location::current())
{
    constexpr FShaderFloat3 Sentinel{71,72,73};
    auto Position = Sentinel;
    FQuantizedUV UV{123,456};
    Check(!Source.Read(I, Position, UV), Where);
    Check(Position == Sentinel && UV.X == 123 && UV.Y == 456, Where);
}

// World(x,y,z) = (10 - 3y + z, -8 + 2x, 2 - z). Include a mirrored
// transform and shear to catch both transposition and double transforms.
FScene SceneWith(EGeometry Kind)
{
    FScene S;
    S.Objects.resize(2);
    S.Objects[1].World = {0,2,0,0, -3,0,0,0, 1,0,-1,0, 10,-8,2,1};
    auto& B = S.Batches.emplace_back();
    B.Geometry = Kind;
    B.Count = 1;
    B.ObjectIndex = 1;
    auto& C = S.Candidates.emplace_back();
    C.Draw.ObjectIndex = 1;
    C.Draw.VertexOffset = Kind == EGeometry::Landscape ? 0u : 1u;
    C.IndexCount = 3;
    S.Indices = {0,0,0};
    if (Kind == EGeometry::Rigid || Kind == EGeometry::Spline)
    {
        S.QuantizationBounds.push_back({{0,2,3}, {2,0,0}});
        S.Vertices.resize(3);
        S.VertexDomains = {99,0,99};
        auto& V = S.Vertices[1];
        V.Position[0] = 1;
        V.Position[1] = 2;
        V.Position[2] = 3;
        V.UV0[0] = 1.f / 3;
        V.UV0[1] = -.75f;
    }
    return S;
}

void CheckRigid()
{
    auto S = SceneWith(EGeometry::Rigid);
    const auto C = S.Candidates[0];
    {
        FShadowVertices Reader(S, {});
        Check(Reader.Count() == 0);
        Reject(Reader, 0);
        Check(Reader.Select(C) && Reader.Count() == 2);
        Reject(Reader, 1); // invalid domain
        Reject(Reader, 2);
        Reject(Reader, UINT32_MAX);
        Expect(Reader, 0, {7, -8 + 2 * Snapped, -1}, MeshUV);
        auto Other = C;
        Other.Draw.ObjectIndex = 0;
        Check(Reader.Select(Other));
        Expect(Reader, 0, {Snapped,2,3}, MeshUV);
        Other.Batch = UINT32_MAX;
        Check(!Reader.Select(Other) && !Reader.Count());
        Reject(Reader, 0);
        Check(Reader.Select(C));
        Expect(Reader, 0, {7, -8 + 2 * Snapped, -1}, MeshUV);
    }
    S.Objects[1].World[3] = .5f;
    Check(!FShadowVertices(S, {}).Select(C));
    S.Objects[1].World[3] = 0;
    S.Objects[1].World[1] = 0;
    Check(!FShadowVertices(S, {}).Select(C));
}

void CheckSkin()
{
    auto S = SceneWith(EGeometry::Skin);
    auto& B = S.Batches[0];
    B.Bones.assign(3, FVertexObjectData::Identity);
    B.Bones[0][12] = 8;
    B.Bones[1][13] = -4;
    B.Bones[1][14] = 4;
    B.Bones[2][0] = -1;
    // Only slots 1 and 3 contribute. Weights 15:45 give a local point of
    // (3,-1,6). Previous bones must never influence current shadow depth.
    B.PreviousBones.assign(3, FVertexObjectData::Identity);
    FSkinnedMeshVertex V;
    V.Position[0] = 1;
    V.Position[1] = 2;
    V.Position[2] = 3;
    V.UV0[0] = 1.f / 3;
    V.UV0[1] = -.75f;
    V.BoneWeights[0] = 0;
    V.BoneWeights[1] = 15;
    V.BoneWeights[3] = 45;
    V.BoneIndices[0] = V.BoneIndices[2] = UINT16_MAX;
    V.BoneIndices[3] = 1;
    S.SkinVertices.assign(6, V);
    S.SkinVertices[2].BoneWeights[1] = S.SkinVertices[2].BoneWeights[3] = 0;
    S.SkinVertices[3].BoneWeights[2] = 1;
    S.SkinVertices[4].BoneWeights[3] = 15;
    S.SkinVertices[4].BoneIndices[3] = 2; // equal-weight reflection collapses X
    S.SkinVertices[5].UV0[1] = 65520.f;
    const auto C = S.Candidates[0];
    {
        FShadowVertices Reader(S, {});
        Check(Reader.Select(C) && Reader.Count() == 5);
        for (unsigned I = 1; I <= 4; ++I) Reject(Reader, I);
        FShaderFloat3 P;
        FQuantizedUV Ignored;
        Check(Reader.Read(4, P, Ignored, false) && std::abs(P[0] - 19) < 4.e-6f);
        Expect(Reader, 0, {19,-2,-4}, MeshUV);
        auto Wrong = C;
        Wrong.Draw.ObjectIndex = 0;
        Check(!Reader.Select(Wrong) && !Reader.Count());
        Check(Reader.Select(C));
        Expect(Reader, 0, {19,-2,-4}, MeshUV);
    }
    B.Bones[0][12] = Invalid;
    Check(!FShadowVertices(S, {}).Select(C));
    B.Bones.clear();
    Check(!FShadowVertices(S, {}).Select(C));
}

void CheckSpline()
{
    auto S = SceneWith(EGeometry::Spline);
    auto& Curve = S.Batches[0].Spline.Current;
    Curve.ForwardAxis = 1;
    Curve.InverseLength = .25f;
    Curve.Start = {0,0,1};
    Curve.End = {4,0,1};
    Curve.StartTangent = {4,4,0};
    Curve.EndTangent = {4,-4,0};
    Curve.EndRollRad = KPi;
    // At t=1/2 the Hermite centre is (2,1,1), tangent +X. A quarter
    // turn rotates the local Z and X offsets onto +Z and -Y.
    const auto C = S.Candidates[0];
    {
        FShadowVertices Reader(S, {});
        Check(Reader.Select(C));
        Expect(Reader, 0, {11 + 3 * Snapped,-4,-2}, MeshUV);
    }
    Curve.ReferenceUp = {1,0,0};
    {
        FShadowVertices Reader(S, {});
        Check(Reader.Select(C));
        Reject(Reader, 0);
    }
    Curve.ReferenceUp = {0,0,1};
    Curve.Start = Curve.End;
    Curve.StartTangent = Curve.EndTangent = {};
    {
        FShadowVertices Reader(S, {});
        Check(Reader.Select(C));
        Reject(Reader, 0);
    }
    Curve.ForwardAxis = 3;
    Check(!FShadowVertices(S, {}).Select(C));
}

void CheckLandscape()
{
    auto S = SceneWith(EGeometry::Landscape);
    auto& B = S.Batches[0];
    B.Heightmap = {5,9};
    B.Width = 6;
    B.Height = 5;
    B.Tile = {S.Objects[1], 3, 2, 1, 1, {.5f,2.5f}, -4, 3};
    std::array<float, 30> Atlas{};
    Atlas[14] = Invalid;
    Atlas[15] = .25f;
    Atlas[22] = 1.5f;
    const FShadowHeights H{B.Heightmap,6,5,Atlas};
    const auto C = S.Candidates[0];
    {
        FShadowVertices Reader(S, {&H,1});
        Check(Reader.Select(C) && Reader.Count() == 12);
        Expect(Reader, 0, {13,-8,-1}, {0,0});
        Reject(Reader, 5);
        Expect(Reader, 6, {4.5f,-6,0}, {.66650390625f,.5f});
        Expect(Reader, 11, {-8,-5,5}, {1,1});
        Reject(Reader, 12);
        auto Wrong = C;
        Wrong.Draw.VertexOffset = 1;
        Check(!Reader.Select(Wrong));
        Check(Reader.Select(C));
        Expect(Reader, 6, {4.5f,-6,0}, {.66650390625f,.5f});
    }
    const std::array Duplicate{H,H};
    const FShadowHeights Short{B.Heightmap,6,5,H.Samples.first(29)};
    const FShadowHeights WrongExtent{B.Heightmap,5,6,Atlas};
    Check(!FShadowVertices(S, {}).Select(C));
    Check(!FShadowVertices(S, Duplicate).Select(C));
    Check(!FShadowVertices(S, {&Short,1}).Select(C));
    Check(!FShadowVertices(S, {&WrongExtent,1}).Select(C));
    B.Tile.OffsetY = 3;
    Check(!FShadowVertices(S, {&H,1}).Select(C));
}
} // namespace

void CheckShadowVertices()
{
    CheckRigid();
    CheckSkin();
    CheckSpline();
    CheckLandscape();
}
