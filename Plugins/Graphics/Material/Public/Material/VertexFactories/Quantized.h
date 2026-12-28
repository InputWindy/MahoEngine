// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <Material/VertexFactories/Mesh.h>
#include <Material/VertexFactories/Pulling.h>
#include <Material/VertexFactories/QuantizedCodec.h>

namespace Maho
{
// One storage binding. All offsets are uint32 words from the start of VFVertices.
// The header is followed by planar positions, normals, UVs, an optional
// prefix of FPackedVertexChannels, optional float4 tangents and a decode
// box per domain. Pad in each 8-byte position
// carries the domain, independent of draw packing, LOD and page relocation.
struct FQuantizedVertexLayout
{
    std::uint32_t Normals = 0, UVs = 0, Tangents = 0, Bounds = 0;
    static constexpr std::uint32_t Positions = 4;
    [[nodiscard]] constexpr std::uint32_t Channels() const noexcept { return UVs + (UVs - Normals); }

    [[nodiscard]] static constexpr bool Make(std::uint64_t Capacity, std::uint64_t Domains,
        bool WithTangents, FQuantizedVertexLayout& Out, std::uint64_t& Bytes, std::uint64_t ChannelCount = 0) noexcept
    {
        if (!Capacity || Capacity > UINT32_MAX || !Domains || Domains > 65536 || ChannelCount > Capacity)
            return false;
        const auto N = Positions + Capacity * 2;
        const auto U = N + Capacity;
        const auto T = U + Capacity + ChannelCount * 2;
        const auto B = T + (WithTangents ? Capacity * 4 : 0);
        const auto Words = B + Domains * 6;
        if (Words > UINT32_MAX) return false;
        Out = {static_cast<std::uint32_t>(N), static_cast<std::uint32_t>(U),
               WithTangents ? static_cast<std::uint32_t>(T) : 0u, static_cast<std::uint32_t>(B)};
        Bytes = Words * sizeof(std::uint32_t);
        return true;
    }
    bool operator==(const FQuantizedVertexLayout&) const = default;
};
static_assert(sizeof(FQuantizedVertexLayout) == 16 && sizeof(FQuantizedBounds) == 24
    && offsetof(FQuantizedBounds, Extent) == 12 && offsetof(FQuantizedPosition, Pad) == 6);

// Use these fragments also in non-material raster and resolve passes.
// Pass absolute vertex IDs. The indexed path already includes baseVertex.
namespace QuantizedVertex
{
inline constexpr char Position[] = R"glsl(
vec3 VFQuantizedPosition(uint vertex) {
    uint p = 4u + vertex * 2u;
    uint zd = VFVertices[p+1u];
    uint b = VFVertices[3] + (zd >> 16u) * 6u;
    vec3 base = uintBitsToFloat(uvec3(VFVertices[b], VFVertices[b+1u], VFVertices[b+2u]));
    vec3 extent = uintBitsToFloat(uvec3(VFVertices[b+3u], VFVertices[b+4u], VFVertices[b+5u]));
    vec3 unit = vec3(unpackUnorm2x16(VFVertices[p]), unpackUnorm2x16(zd).x);
    precise vec3 result = base + unit * extent;
    return result;
}
)glsl";
inline constexpr char UV[] = R"glsl(
vec2 VFQuantizedUV(uint vertex) {
    return unpackHalf2x16(VFVertices[VFVertices[1] + vertex]);
}
)glsl";
inline constexpr char Basis[] = R"glsl(
FVertexFactoryOutput VFQuantizedChannels(uint vertex, FVertexFactoryOutput result) {
    uint start = VFVertices[1] + (VFVertices[1] - VFVertices[0]);
    uint end = VFVertices[2] == 0u ? VFVertices[3] : VFVertices[2];
    if (vertex < ((end - start) >> 1u)) {
        uint i = start + 2u * vertex;
        result.UV1 = unpackHalf2x16(VFVertices[i]);
        result.Color = unpackUnorm4x8(VFVertices[i+1u]);
    }
    return result;
}
vec3 VFQuantizedNormal(uint vertex) {
    vec2 q = unpackSnorm2x16(VFVertices[VFVertices[0] + vertex]);
    vec3 n = vec3(q, 1.0 - abs(q.x) - abs(q.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * mix(vec2(-1.0), vec2(1.0), greaterThanEqual(q, vec2(0.0)));
    return normalize(n);
}
vec4 VFQuantizedTangent(uint vertex, vec3 n) {
    uint t = VFVertices[2];
    if (t == 0u) {
        vec3 axis = abs(n.z) > 0.9 ? vec3(0,1,0) : vec3(0,0,1);
        return vec4(normalize(cross(axis,n)), 1);
    }
    t += vertex * 4u;
    return uintBitsToFloat(uvec4(VFVertices[t], VFVertices[t+1u], VFVertices[t+2u], VFVertices[t+3u]));
}
)glsl";
inline constexpr char Object[] = R"glsl(
vec4 VFQuantizedColumn(uint i) {
    return uintBitsToFloat(uvec4(VFObjects[i], VFObjects[i+1u], VFObjects[i+2u], VFObjects[i+3u]));
}
mat4 VFQuantizedMatrix(uint i) {
    return mat4(VFQuantizedColumn(i), VFQuantizedColumn(i+4u),
                VFQuantizedColumn(i+8u), VFQuantizedColumn(i+12u));
}
)glsl";
inline constexpr char Rigid[] = R"glsl(
FVertexFactoryOutput VFQuantizedSample(uint vertex, vec3 p, vec3 previous, uint object, uint material) {
    vec3 n = VFQuantizedNormal(vertex);
    return VFQuantizedChannels(vertex, VFTransformVertex(p, previous, n, VFQuantizedTangent(vertex,n),
        VFQuantizedUV(vertex), VFQuantizedMatrix(object), VFQuantizedMatrix(object+16u), material));
}
FVertexFactoryOutput VFQuantizedRigid(uint vertex, uint object, uint material) {
    vec3 p = VFQuantizedPosition(vertex);
    return VFQuantizedSample(vertex,p,p,object,material);
}
)glsl";
} // namespace QuantizedVertex

// PositionUV is for alpha-tested depth. Unused output fields in the two
// depth factories are constants. Neither source contains any basis fetch.
enum class EQuantizedFetch { Surface, Position, PositionUV };

MAHO_BEGIN_SHADER_PARAMETERS(FQuantizedVertexParameters)
    MAHO_READ_BUFFER(VFVertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_READ_BUFFER(VFObjects)
MAHO_END_SHADER_PARAMETERS()

template<EQuantizedFetch Fetch = EQuantizedFetch::Surface>
struct TQuantizedVertexFactory final : TStandardVertexFactory<TQuantizedVertexFactory<Fetch>, FQuantizedVertexParameters>
{
    static constexpr bool Color = Fetch == EQuantizedFetch::Surface;
    static constexpr bool Clip = Fetch == EQuantizedFetch::PositionUV;
    static constexpr std::string_view Name = Color ? "Quantized" : Clip ? "Quantized.PositionUV" : "Quantized.Position";
    static constexpr std::array<std::string_view, 6> Source{
        QuantizedVertex::Position, QuantizedVertex::Object,
        Color || Clip ? QuantizedVertex::UV : "", Color ? QuantizedVertex::Basis : "",
        Color ? QuantizedVertex::Rigid : VertexFactoryDetail::Depth,
        Color ? R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint vertex, uint instance) {
    uint i = instance * 36u;
    return VFQuantizedRigid(vertex, i, VFObjects[i+32u]);
}
)glsl" : Clip ? R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint vertex, uint instance) {
    vec3 p = (VFQuantizedMatrix(instance*36u) * vec4(VFQuantizedPosition(vertex),1.0)).xyz;
    return VFDepthOutput(p, VFQuantizedUV(vertex));
}
)glsl" : R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint vertex, uint instance) {
    vec3 p = (VFQuantizedMatrix(instance*36u) * vec4(VFQuantizedPosition(vertex),1.0)).xyz;
    return VFDepthOutput(p, vec2(0));
}
)glsl"};
};

MAHO_BEGIN_SHADER_PARAMETERS(FQuantizedSplineParameters)
    MAHO_READ_BUFFER(VFVertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_UNIFORM_BUFFER(VFObject, 9)
    MAHO_UNIFORM_BUFFER(VFSpline, 10)
MAHO_END_SHADER_PARAMETERS()

template<EQuantizedFetch Fetch = EQuantizedFetch::Surface>
struct TQuantizedSplineFactory final : TStandardVertexFactory<TQuantizedSplineFactory<Fetch>, FQuantizedSplineParameters>
{
    static constexpr bool Color = Fetch == EQuantizedFetch::Surface;
    static constexpr bool Clip = Fetch == EQuantizedFetch::PositionUV;
    static constexpr std::string_view Name = Color ? "QuantizedSpline"
        : Clip ? "QuantizedSpline.PositionUV" : "QuantizedSpline.Position";
    static constexpr std::array<std::string_view, 7> Source{
        QuantizedVertex::Position, MeshVertexDetail::ObjectSource, MeshVertexDetail::SplineSource,
        Color || Clip ? QuantizedVertex::UV : "", Color ? QuantizedVertex::Basis : VertexFactoryDetail::Depth,
        R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint vertex, uint instance) {
    mat3 jacobian;
    vec3 p = VFQuantizedPosition(vertex);
    vec3 current = VFSplinePosition(p, 0u, jacobian);
)glsl",
        Color ? R"glsl(
    mat3 unused;
    vec3 previous = VFSplinePosition(p, 5u, unused);
    mat4 frame = mat4(jacobian);
    frame[3] = vec4(current, 1.0);
    vec3 n = VFQuantizedNormal(vertex);
    return VFQuantizedChannels(vertex, VFTransformVertex(vec3(0.0), previous, n, VFQuantizedTangent(vertex,n),
        VFQuantizedUV(vertex), VFObjectMatrix(0u) * frame, VFObjectMatrix(4u), VFObject[8].x));
}
)glsl" : Clip ? R"glsl(
    return VFDepthOutput((VFObjectMatrix(0u)*vec4(current,1)).xyz, VFQuantizedUV(vertex));
}
)glsl" : R"glsl(
    return VFDepthOutput((VFObjectMatrix(0u)*vec4(current,1)).xyz, vec2(0));
}
)glsl"};
};

// Non-indexed pulls for GPUScene consumers. The four binding roles match
// FGPUSceneVertexParameters, while VFVertices uses FQuantizedVertexLayout.
struct FQuantizedGPUSceneFactory final : TStandardVertexFactory<FQuantizedGPUSceneFactory, FGPUSceneVertexParameters>
{
    static constexpr std::string_view Name = "QuantizedGPUScene";
    static constexpr bool SupportsCompute = true;
    static constexpr bool SupportsFragment = true;
    static constexpr std::array<std::string_view, 6> Source{QuantizedVertex::Position, QuantizedVertex::UV,
        QuantizedVertex::Basis, QuantizedVertex::Object, QuantizedVertex::Rigid, R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint corner, uint instance) {
    uint i = instance * 4u;
    uint vertex = VFVisible[i+1u] + VFIndices[VFVisible[i+2u] + corner];
    return VFQuantizedRigid(vertex, VFVisible[i] * 36u, VFVisible[i+3u]);
}
)glsl"};
};
} // namespace Maho
