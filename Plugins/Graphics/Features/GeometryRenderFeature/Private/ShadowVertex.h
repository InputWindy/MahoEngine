// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <GPUDriven/ShadowScene.h>
#include <Math/IMath.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>

namespace Maho::GPUDriven::Private
{
// CPU equivalent of the current-position depth factories. Borrow immutable
// inputs for one caster build. The caller resolves sections, LODs and masks.
class FShadowVertices
{
public:
    FShadowVertices(const FScene& Source, std::span<const FShadowHeights> Tables)
        : Scene(Source)
    {
        if (Tables.size() == 1) Single = Tables.data();
        else if (!Tables.empty())
        {
            Heights.reserve(Tables.size());
            for (const auto& Table : Tables)
            {
                const auto [It, New] = Heights.emplace(Table.Heightmap, &Table);
                if (!New) It->second = nullptr; // duplicate ID, ambiguous for every matching tile
            }
        }
    }

    [[nodiscard]] bool Select(const FCandidate& C) noexcept
    {
        Available = 0;
        if (C.Batch >= Scene.Batches.size() || C.Draw.ObjectIndex >= Scene.Objects.size()) return false;
        Batch = &Scene.Batches[C.Batch];
        if (!Batch->Count || Batch->First >= Scene.Candidates.size()
            || Batch->Count > Scene.Candidates.size() - Batch->First
            || (Batch->Geometry != EGeometry::Rigid && Batch->ObjectIndex != C.Draw.ObjectIndex)) return false;
        const auto& Matrix = Scene.Objects[C.Draw.ObjectIndex].World;
        if (!ValidMatrix(Matrix)) return false;
        std::ranges::copy(Matrix, World.M);
        Base = C.Draw.VertexOffset;
        if (Base > INT32_MAX) return false;
        switch (Batch->Geometry)
        {
        case EGeometry::Skin:
            if (Base >= Scene.SkinVertices.size() || Batch->Bones.empty()) return false;
            if (LastPalette != Batch)
            {
                if (!std::ranges::all_of(Batch->Bones, ValidMatrix)) return false;
                LastPalette = Batch;
            }
            Available = Scene.SkinVertices.size() - Base;
            break;
        case EGeometry::Landscape:
            if (Base || !SelectHeight(Matrix)) return false;
            break;
        case EGeometry::Spline:
            if (!SelectSpline()) return false;
            [[fallthrough]];
        case EGeometry::Rigid:
            if (Base >= Scene.Vertices.size() || Scene.VertexDomains.size() != Scene.Vertices.size()) return false;
            Available = Scene.Vertices.size() - Base;
            break;
        default: return false;
        }
        return true;
    }

    // Mesh indices are LOD-local, validated by IBackend. The pooled scene
    // retains the base and remaining capacity, not each source LOD's length.
    [[nodiscard]] std::size_t Count() const noexcept { return Available; }

    [[nodiscard]] bool Read(std::uint32_t LocalIndex, FShaderFloat3& WorldPosition, FQuantizedUV& UV,
                            bool NeedsUV = true) const noexcept
    {
        if (LocalIndex >= Available) return false;
        const auto I = Base + LocalIndex;
        FQuantizedUV Texcoord{};
        FVec3 P;
        if (Batch->Geometry == EGeometry::Skin)
        {
            const auto& V = Scene.SkinVertices[I];
            using QuantizedVertexDetail::EncodeHalf;
            if (NeedsUV && (!EncodeHalf(V.UV0[0], Texcoord.X) || !EncodeHalf(V.UV0[1], Texcoord.Y))) return false;
            if (!Skin(V, P)) return false;
        }
        else
        {
            if (Batch->Geometry == EGeometry::Landscape)
            {
                if (!Land(LocalIndex, P, Texcoord, NeedsUV)) return false;
            }
            else
            {
                const auto Domain = Scene.VertexDomains[I];
                if (Domain >= Scene.QuantizationBounds.size()) return false;
                const auto& Box = Scene.QuantizationBounds[Domain];
                FQuantizedPosition Position;
                const auto& V = Scene.Vertices[I];
                using QuantizedVertexDetail::EncodeHalf;
                if (!QuantizePosition(V.Position, Box, Position)) return false;
                if (NeedsUV && (!EncodeHalf(V.UV0[0], Texcoord.X) || !EncodeHalf(V.UV0[1], Texcoord.Y))) return false;
                const auto Point = DecodeQuantizedPosition(Position, Box);
                P = Vector(Point);
                if (Batch->Geometry == EGeometry::Spline && !Bend(Point, P)) return false;
            }
            P = (World * FVec4{P, 1.f}).XYZ();
        }
        if (!P.IsFinite()) return false;
        WorldPosition = {P.X, P.Y, P.Z};
        UV = Texcoord;
        return true;
    }

    // Retained casters can share these exact inputs across instances.
    // Preserve the order of all active UNorm16 lanes and the actual sum.
    struct FInfluences
    {
        std::array<float,4> Weights{};
        std::array<std::uint16_t,4> Bones{};

        explicit FInfluences(const FSkinnedMeshVertex& V) noexcept
        {
            float Total = 0;
            unsigned N = 0;
            for (unsigned I=0; I<4; ++I)
            {
                const float W = V.BoneWeights[I] / 65535.f;
                Total += W;
                if (!W) continue;
                Weights[N] = W;
                Bones[N++] = V.BoneIndices[I];
            }
            for (unsigned I=0; I<N; ++I) Weights[I] /= Total;
        }

        bool operator<(const FInfluences& B) const noexcept
        {
            return Bones != B.Bones ? Bones < B.Bones : Weights < B.Weights;
        }
    };

    // One product per distinct set of influences within this selected
    // object and palette. Keep all four rows and the original association.
    bool SkinMatrix(const FInfluences& V, FMat4& Result) const noexcept
    {
        if (!V.Weights[0]) return false;
        FMat4 Blend{{}};
        for (unsigned I=0; I<4 && V.Weights[I]; ++I)
        {
            if (V.Bones[I] >= Batch->Bones.size()) return false;
            const auto& Bone = Batch->Bones[V.Bones[I]];
            for (unsigned K=0; K<16; ++K) Blend.M[K] += V.Weights[I] * Bone[K];
        }
        const float Det = Blend.Col(0).XYZ().Dot(Blend.Col(1).XYZ().Cross(Blend.Col(2).XYZ()));
        if (!std::isfinite(Det) || Det == 0) return false;
        Result = World * Blend;
        return true;
    }

private:
    static FVec3 Vector(const FShaderFloat3& V) noexcept { return {V[0], V[1], V[2]}; }

    static bool ValidMatrix(const FShaderMatrix4& M) noexcept
    {
        if (M[3] || M[7] || M[11] || M[15] != 1.f
            || !std::ranges::all_of(M, [](float F) { return std::isfinite(F); })) return false;
        const FVec3 X{M[0],M[1],M[2]}, Y{M[4],M[5],M[6]}, Z{M[8],M[9],M[10]};
        const float Det = X.Dot(Y.Cross(Z));
        return std::isfinite(Det) && Det != 0;
    }

    // TSkinDepthFactory. Ignore inactive indices and renormalize the actual
    // UNorm16 sum. Keep all four rows through the world * skin product.
    bool Skin(const FSkinnedMeshVertex& V, FVec3& P) const noexcept
    {
        FMat4 Transform;
        if (!SkinMatrix(FInfluences(V),Transform)) return false;
        P = (Transform * FVec4{V.Position[0],V.Position[1],V.Position[2],1.f}).XYZ();
        return true;
    }

    bool SelectSpline() noexcept
    {
        const auto& S = Batch->Spline.Current;
        if (S.ForwardAxis > 2 || !(S.InverseLength > 0) || !std::isfinite(S.InverseLength)
            || !std::isfinite(S.Min) || !std::isfinite(S.EndRollRad - S.StartRollRad)) return false;
        const auto Delta = Vector(S.End) - Vector(S.Start);
        const auto D0 = Vector(S.StartTangent), D1 = Vector(S.EndTangent);
        A = D0 + D1 - Delta * 2.f;
        B = Delta * 3.f - D0 * 2.f - D1;
        return A.IsFinite() && B.IsFinite() && Vector(S.ReferenceUp).IsFinite();
    }

    // Match MeshVertexDetail::SplineSource on the decoded position. Only the
    // rolled side and vertical vectors are needed for the position stream.
    bool Bend(const FShaderFloat3& Point, FVec3& P) const noexcept
    {
        const auto& S = Batch->Spline.Current;
        const auto X = S.ForwardAxis, Y = (X + 1u) % 3u, Z = (X + 2u) % 3u;
        const float T = (Point[X] - S.Min) * S.InverseLength;
        const auto D0 = Vector(S.StartTangent);
        const auto Center = Vector(S.Start) + (D0 + (B + A * T) * T) * T;
        const auto Velocity = D0 + (B * 2.f + A * (3.f * T)) * T;
        const float Speed = Velocity.Length();
        if (!std::isfinite(Speed) || !Speed) return false;
        const auto Forward = Velocity / Speed;
        auto Side = Vector(S.ReferenceUp).Cross(Forward);
        const float Width = Side.Length();
        if (!(Width > KMathEpsilon) || !std::isfinite(Width)) return false;
        Side /= Width;
        const auto Up = Forward.Cross(Side);
        const float Roll = (1.f - T) * S.StartRollRad + T * S.EndRollRad;
        const float C = std::cos(Roll), R = std::sin(Roll);
        P = Center + (Side * C + Up * R) * Point[Y] + (Up * C - Side * R) * Point[Z];
        return true;
    }

    bool SelectHeight(const FShaderMatrix4& Matrix) noexcept
    {
        const auto& T = Batch->Tile;
        if (!Batch->Heightmap.IsValid() || T.Object.World != Matrix || !T.Fits(Batch->Width, Batch->Height))
            return false;
        if (!Height || Height->Heightmap != Batch->Heightmap)
        {
            const auto* Match = Single;
            if (!Match)
            {
                const auto It = Heights.find(Batch->Heightmap);
                if (It != Heights.end()) Match = It->second;
            }
            if (!Match || Match->Heightmap != Batch->Heightmap || std::uint64_t{Match->Width} * Match->Height != Match->Samples.size()) return false;
            Height = Match;
        }
        if (Height->Width != Batch->Width || Height->Height != Batch->Height) return false;
        Available = (std::size_t{T.QuadsX} + 1) * (std::size_t{T.QuadsY} + 1);
        return true;
    }

    // TLandscapeDepthFactory samples the red channel at mip zero. UV0 is
    // relative to the tile, whereas texel coordinates include atlas offsets.
    bool Land(std::uint32_t I, FVec3& P, FQuantizedUV& UV, bool NeedsUV) const noexcept
    {
        using QuantizedVertexDetail::EncodeHalf;
        const auto& T = Batch->Tile;
        const std::uint32_t X = I % (T.QuadsX + 1), Y = I / (T.QuadsX + 1);
        const auto Row = std::size_t{T.OffsetY + Y} * Height->Width;
        const float H = Height->Samples[Row + T.OffsetX + X];
        P = {float(X) * T.Spacing[0], float(Y) * T.Spacing[1], H * T.HeightScale + T.HeightBias};
        if (!NeedsUV) return true;
        return EncodeHalf(float(X) / float(T.QuadsX), UV.X) && EncodeHalf(float(Y) / float(T.QuadsY), UV.Y);
    }

    const FScene& Scene;
    std::unordered_map<FAssetGuid, const FShadowHeights*, FAssetGuidHasher> Heights;
    const FShadowHeights* Single = nullptr;
    const FBatch* Batch = nullptr;
    const FBatch* LastPalette = nullptr;
    const FShadowHeights* Height = nullptr;
    std::size_t Base = 0, Available = 0;
    FMat4 World;
    FVec3 A, B;
};
} // namespace Maho::GPUDriven::Private
