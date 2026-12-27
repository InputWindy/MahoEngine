// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/VertexFactories/Standard.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace Maho
{
// Wire records for read-only uint[] storage buffers. All vector components
// occupy consecutive 32-bit words, including float3. Offsets below are record
// indices unless explicitly documented as bytes.
struct FPulledVertex
{
    FShaderFloat3 Position{};
    FShaderFloat3 Normal{0, 1, 0};
    FShaderFloat4 Tangent{1, 0, 0, 1};
    FShaderFloat2 UV0{};
};

// A deformation pass writes both positions in the corresponding object
// spaces. VFObjects applies each frame's transform exactly once.
struct FDeformedVertex
{
    FPulledVertex Current{};
    FShaderFloat3 PreviousPosition{};
    float Padding = 0;
};

// One visible instance of one section. Objects and their transform history
// are shared across sections. The draw supplies the resolved material row
// independently of FVertexObjectData::MaterialIndex.
struct FPulledDraw
{
    std::uint32_t ObjectIndex = 0;
    std::uint32_t VertexOffset = 0;
    std::uint32_t IndexOffset = 0;
    std::uint32_t MaterialIndex = 0;
};

struct FPulledMeshletDraw
{
    std::uint32_t ObjectIndex = 0;
    std::uint32_t VertexOffset = 0;
    std::uint32_t MeshletIndex = 0;
    std::uint32_t MaterialIndex = 0;
};

// Matches the cooked meshlet record. When concatenating meshes, rebase
// both offsets to the start of their respective buffers. The producer can
// read the bounding sphere and counts for culling and draw generation.
struct FPulledMeshlet
{
    std::uint32_t VertexOffset = 0;   // First uint in VFMeshletVertices.
    std::uint32_t TriangleOffset = 0; // First byte in VFMeshletTriangles.
    std::uint32_t VertexCount = 0;
    std::uint32_t TriangleCount = 0;
    FShaderFloat3 Center{};
    float Radius = 0;
};

static_assert(sizeof(FVertexObjectData) == 36 * sizeof(std::uint32_t)
    && offsetof(FVertexObjectData, World) == 0 && offsetof(FVertexObjectData, PreviousWorld) == 64);
static_assert(std::is_trivially_copyable_v<FPulledVertex> && sizeof(FPulledVertex) == 48
    && offsetof(FPulledVertex, Normal) == 12 && offsetof(FPulledVertex, Tangent) == 24
    && offsetof(FPulledVertex, UV0) == 40);
static_assert(std::is_trivially_copyable_v<FDeformedVertex> && sizeof(FDeformedVertex) == 64
    && offsetof(FDeformedVertex, PreviousPosition) == 48);
static_assert(sizeof(FPulledDraw) == 16 && sizeof(FPulledMeshletDraw) == 16 && sizeof(FPulledMeshlet) == 32);

namespace VertexPullingDetail
{
inline constexpr std::string_view Common = R"glsl(
uvec4 VFLoadDraw(uint instanceId) {
    uint i = instanceId * 4u;
    return uvec4(VFVisible[i], VFVisible[i+1u], VFVisible[i+2u], VFVisible[i+3u]);
}

vec4 VFObjectColumn(uint i) {
    return uintBitsToFloat(uvec4(VFObjects[i], VFObjects[i+1u], VFObjects[i+2u], VFObjects[i+3u]));
}

mat4 VFObjectMatrix(uint i) {
    return mat4(VFObjectColumn(i), VFObjectColumn(i+4u), VFObjectColumn(i+8u), VFObjectColumn(i+12u));
}

vec3 VFVertexTriple(uint i) {
    return uintBitsToFloat(uvec3(VFVertices[i], VFVertices[i+1u], VFVertices[i+2u]));
}

FVertexFactoryOutput VFPullVertex(uvec4 item, uint i, vec3 position, vec3 previousPosition) {
    vec3 normal = VFVertexTriple(i+3u);
    vec4 tangent = uintBitsToFloat(uvec4(VFVertices[i+6u], VFVertices[i+7u],
                                         VFVertices[i+8u], VFVertices[i+9u]));
    vec2 uv = uintBitsToFloat(uvec2(VFVertices[i+10u], VFVertices[i+11u]));
    uint obj = item.x * 36u;
    return VFTransformVertex(position, previousPosition, normal, tangent, uv,
                             VFObjectMatrix(obj), VFObjectMatrix(obj+16u), item.w);
}
)glsl";

inline constexpr std::string_view Rigid = R"glsl(
FVertexFactoryOutput VFPullRigid(uvec4 item, uint index) {
    uint i = (item.y + index) * 12u;
    vec3 p = VFVertexTriple(i);
    return VFPullVertex(item, i, p, p);
}
)glsl";
} // namespace VertexPullingDetail

// All three factories use non-indexed draws with firstVertex = 0. Pass
// vertexId = corner within the draw, instanceId = absolute VFVisible index
// (including firstInstance). Compute callers supply the same IDs explicitly.
// Before publishing a draw, the CPU or culling shader must ensure all referenced
// records exist, all address arithmetic fits uint32 and material rows are live.
// Submit only the actual corner count, never a padded maximum.
MAHO_BEGIN_SHADER_PARAMETERS(FGPUSceneVertexParameters)
    MAHO_READ_BUFFER(VFObjects)  // FVertexObjectData[]
    MAHO_READ_BUFFER(VFVisible)  // FPulledDraw[]
    MAHO_READ_BUFFER(VFVertices) // FPulledVertex[]
    MAHO_READ_BUFFER(VFIndices)  // uint32[], relative to the draw's VertexOffset
MAHO_END_SHADER_PARAMETERS()

struct FGPUSceneVertexFactory final : TStandardVertexFactory<FGPUSceneVertexFactory, FGPUSceneVertexParameters>
{
    static constexpr std::string_view Name = "GPUScene";
    static constexpr bool SupportsCompute = true;
    static constexpr std::array<std::string_view, 3> Source{
        VertexPullingDetail::Common, VertexPullingDetail::Rigid, R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint vertexId, uint instanceId) {
    uvec4 item = VFLoadDraw(instanceId);
    return VFPullRigid(item, VFIndices[item.z + vertexId]);
}
)glsl"};
};

// One visible item covers exactly 3 * TriangleCount corners. Triangle bytes
// are little-endian (byte 0 in the low 8 bits), padded to a full uint at the
// end of the stream. Each byte must be < VertexCount (at most 256 vertices).
MAHO_BEGIN_SHADER_PARAMETERS(FMeshletVertexParameters)
    MAHO_READ_BUFFER(VFObjects)          // FVertexObjectData[]
    MAHO_READ_BUFFER(VFVisible)          // FPulledMeshletDraw[]
    MAHO_READ_BUFFER(VFVertices)         // FPulledVertex[]
    MAHO_READ_BUFFER(VFMeshlets)         // FPulledMeshlet[]
    MAHO_READ_BUFFER(VFMeshletVertices)  // uint32[], relative to the draw's VertexOffset
    MAHO_READ_BUFFER(VFMeshletTriangles) // packed local uint8 indices
MAHO_END_SHADER_PARAMETERS()

struct FMeshletVertexFactory final : TStandardVertexFactory<FMeshletVertexFactory, FMeshletVertexParameters>
{
    static constexpr std::string_view Name = "Meshlet";
    static constexpr bool SupportsCompute = true;
    static constexpr std::array<std::string_view, 3> Source{
        VertexPullingDetail::Common, VertexPullingDetail::Rigid, R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint vertexId, uint instanceId) {
    uvec4 item = VFLoadDraw(instanceId);
    uint desc = item.z * 8u;
    uint corner = VFMeshlets[desc+1u] + vertexId;
    uint word = VFMeshletTriangles[corner >> 2u];
    uint localIndex = (word >> ((corner & 3u) * 8u)) & 255u;
    return VFPullRigid(item, VFMeshletVertices[VFMeshlets[desc] + localIndex]);
}
)glsl"};
};

MAHO_BEGIN_SHADER_PARAMETERS(FDeformedVertexParameters)
    MAHO_READ_BUFFER(VFObjects)  // FVertexObjectData[]
    MAHO_READ_BUFFER(VFVisible)  // FPulledDraw[]
    MAHO_READ_BUFFER(VFVertices) // FDeformedVertex[]
    MAHO_READ_BUFFER(VFIndices)  // uint32[], relative to the draw's VertexOffset
MAHO_END_SHADER_PARAMETERS()

struct FDeformedVertexFactory final : TStandardVertexFactory<FDeformedVertexFactory, FDeformedVertexParameters>
{
    static constexpr std::string_view Name = "Deformed";
    static constexpr bool SupportsCompute = true;
    static constexpr std::array<std::string_view, 2> Source{
        VertexPullingDetail::Common, R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint vertexId, uint instanceId) {
    uvec4 item = VFLoadDraw(instanceId);
    uint i = (item.y + VFIndices[item.z + vertexId]) * 16u;
    return VFPullVertex(item, i, VFVertexTriple(i), VFVertexTriple(i+12u));
}
)glsl"};
};
} // namespace Maho
