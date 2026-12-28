// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/Backend.h>

#include <algorithm>
#include <bit>
#include <cmath>

namespace Maho::GPUDriven
{
// Encode changed blocks of the immutable prefix, sparse windows once per page
// installation. No device, attachment, graph or flight-slot state here.
struct FQuantizedStreams
{
    std::vector<FQuantizedPosition> Positions;
    std::vector<FQuantizedNormal> Normals;
    std::vector<FQuantizedUV> UVs;
    std::vector<FShaderFloat4> Tangents;
    // File-backed pages may carry vertex paint and secondary coordinates.
    // The ordinary prefix is already packed in FScene and diffed directly.
    std::vector<FPackedVertexChannels> Channels;

    [[nodiscard]] bool Encode(std::span<const FStaticMeshVertex> Vertices,
        const FQuantizedBounds& Box, std::uint16_t Domain, bool WithTangents)
    {
        return Pack(Vertices, WithTangents, [&](std::size_t, std::uint16_t& Id)
        {
            Id = Domain;
            return &Box;
        });
    }

    [[nodiscard]] bool Encode(std::span<const FStaticMeshVertex> Vertices,
        std::span<const std::uint16_t> Domains, std::span<const FQuantizedBounds> Bounds, bool WithTangents)
    {
        if (Domains.size() != Vertices.size()) return false;
        return Pack(Vertices, WithTangents, [&](std::size_t I, std::uint16_t& Id)
        {
            Id = Domains[I];
            return Id < Bounds.size() ? &Bounds[Id] : nullptr;
        });
    }

    static bool ValidBasis(const FStaticMeshVertex& V) noexcept
    {
        FQuantizedNormal N;
        return QuantizeNormal(V.Normal, N) && ValidBasis(V, N);
    }

private:
    static bool ValidBasis(const FStaticMeshVertex& V, FQuantizedNormal Normal) noexcept
    {
        if (!std::ranges::all_of(V.Tangent, [](float X) { return std::isfinite(X); })
            || V.Tangent[3] == 0) return false;
        // A nearly parallel source tangent can collapse after snapping
        // the normal. Do not publish a singular tangent frame.
        const auto N = DecodeQuantizedNormal(Normal);
        const auto& T = V.Tangent;
        const float X = N[1]*T[2] - N[2]*T[1], Y = N[2]*T[0] - N[0]*T[2], Z = N[0]*T[1] - N[1]*T[0];
        const float Area = X*X + Y*Y + Z*Z;
        return Area > 0 && std::isfinite(Area);
    }

    template<class Lookup>
    bool Pack(std::span<const FStaticMeshVertex> Vertices, bool WithTangents, Lookup Domain)
    {
        static_assert(std::endian::native == std::endian::little);
        Positions.resize(Vertices.size());
        Normals.resize(Vertices.size());
        UVs.resize(Vertices.size());
        Tangents.resize(WithTangents ? Vertices.size() : 0);
        for (std::size_t I = 0; I < Vertices.size(); ++I)
        {
            const auto& V = Vertices[I];
            std::uint16_t Id;
            const auto* Box = Domain(I, Id);
            if (!Box || !QuantizeVertex(V, *Box, Positions[I], Normals[I], UVs[I])) return false;
            Positions[I].Pad = Id;
            if (!WithTangents) continue;
            if (!ValidBasis(V, Normals[I])) return false;
            const auto& T = V.Tangent;
            std::copy_n(T, 4, Tangents[I].begin());
        }
        return true;
    }
};
} // namespace Maho::GPUDriven
