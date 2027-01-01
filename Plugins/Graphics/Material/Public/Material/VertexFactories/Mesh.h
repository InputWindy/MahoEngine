// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Material/VertexFactories/Standard.h>
#include <Material/VertexFactories/Channels.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace Maho
{
namespace MeshVertexDetail
{
// Match the interleaved FStaticMeshVertex prefix shared by FSkinnedMeshVertex.
// Mesh LOD indices are 32-bit. A section draws a subrange of the same buffer.
inline constexpr std::array<FRHIVertexBinding, 1> Streams{{{0, 48, false}}};
inline constexpr std::array<FVertexInput, 4> Inputs{{
    {"VFPosition", 0, 0, ERHIVertexFormat::Float3, 0},
    {"VFNormal",   1, 0, ERHIVertexFormat::Float3, 12},
    {"VFTangent",  2, 0, ERHIVertexFormat::Float4, 24},
    {"VFUV0",      3, 0, ERHIVertexFormat::Float2, 40}
}};

// One FVertexObjectData in the uniform buffer, including previous-world
// transform in the previous view's relative coordinate system.
static_assert(sizeof(FVertexObjectData) == 144 && offsetof(FVertexObjectData, World) == 0
    && offsetof(FVertexObjectData, PreviousWorld) == 64 && offsetof(FVertexObjectData, MaterialIndex) == 128);
inline constexpr std::string_view ObjectSource = R"glsl(
mat4 VFObjectMatrix(uint first) {
    return mat4(uintBitsToFloat(VFObject[first]),      uintBitsToFloat(VFObject[first + 1u]),
                uintBitsToFloat(VFObject[first + 2u]), uintBitsToFloat(VFObject[first + 3u]));
}
)glsl";
} // namespace MeshVertexDetail

MAHO_BEGIN_SHADER_PARAMETERS(FLocalVertexParameters)
    MAHO_VERTEX_BUFFER(0, Vertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_UNIFORM_BUFFER(VFObject, 9)
MAHO_END_SHADER_PARAMETERS()

// Static, dynamic and aggregated meshes can all use this layout. Resource
// revisions and the selected section are resolved before submitting the draw.
struct FLocalVertexFactory final : TStandardVertexFactory<FLocalVertexFactory, FLocalVertexParameters>
{
    static constexpr std::string_view Name = "Local";
    static constexpr auto Streams = MeshVertexDetail::Streams;
    static constexpr auto Inputs = MeshVertexDetail::Inputs;
    static constexpr std::array<std::string_view, 2> Source{MeshVertexDetail::ObjectSource, R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint vertexId, uint instanceId) {
    return VFTransformVertex(VFPosition, VFPosition, VFNormal, VFTangent, VFUV0,
                             VFObjectMatrix(0u), VFObjectMatrix(4u), VFObject[8].x);
}
)glsl"};
};

MAHO_BEGIN_SHADER_PARAMETERS(FInstancedVertexParameters)
    MAHO_VERTEX_BUFFER(0, Vertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_READ_BUFFER(VFInstances)
MAHO_END_SHADER_PARAMETERS()

// Dense FVertexObjectData array, shared by ISM and foliage. Compose batch and
// local transforms and resolve each instance's section material before upload.
// instanceId includes FirstInstance. The producer checks the entire range
// against the stream and the shader's 32-bit word offsets before drawing.
struct FInstancedVertexFactory final : TStandardVertexFactory<FInstancedVertexFactory, FInstancedVertexParameters>
{
    static constexpr std::string_view Name = "Instanced";
    static constexpr auto Streams = MeshVertexDetail::Streams;
    static constexpr auto Inputs = MeshVertexDetail::Inputs;
    static constexpr std::string_view Source = R"glsl(
vec4 VFInstanceColumn(uint i) {
    return uintBitsToFloat(uvec4(VFInstances[i], VFInstances[i + 1u],
                                 VFInstances[i + 2u], VFInstances[i + 3u]));
}
mat4 VFInstanceMatrix(uint first) {
    return mat4(VFInstanceColumn(first),      VFInstanceColumn(first + 4u),
                VFInstanceColumn(first + 8u), VFInstanceColumn(first + 12u));
}
FVertexFactoryOutput GetVertexFactoryOutput(uint vertexId, uint instanceId) {
    uint first = instanceId * 36u;
    return VFTransformVertex(VFPosition, VFPosition, VFNormal, VFTangent, VFUV0,
                             VFInstanceMatrix(first), VFInstanceMatrix(first + 16u), VFInstances[first + 32u]);
}
)glsl";
};

MAHO_BEGIN_SHADER_PARAMETERS(FSkinVertexParameters)
    MAHO_VERTEX_BUFFER(0, Vertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_UNIFORM_BUFFER(VFObject, 9)
    MAHO_READ_BUFFER(VFBones)
    MAHO_READ_BUFFER(VFPreviousBones)
MAHO_END_SHADER_PARAMETERS()

// Both palettes contain column-major FShaderMatrix4 values, including the
// inverse bind transform, indexed by skeleton bone. Active influences must
// address both palettes, have positive total weight and produce a nonsingular
// blend. Preserve all four uint16 indices in two words.
struct FSkinVertexFactory final : TStandardVertexFactory<FSkinVertexFactory, FSkinVertexParameters>
{
    static constexpr std::string_view Name = "Skin";
    static constexpr std::array<FRHIVertexBinding, 1> Streams{{{0, 64, false}}};
    static constexpr std::array<FVertexInput, 7> Inputs{{
        MeshVertexDetail::Inputs[0], MeshVertexDetail::Inputs[1],
        MeshVertexDetail::Inputs[2], MeshVertexDetail::Inputs[3],
        {"VFBonePair01",  4, 0, ERHIVertexFormat::UInt32, 48},
        {"VFBonePair23",  5, 0, ERHIVertexFormat::UInt32, 52},
        {"VFBoneWeights", 6, 0, ERHIVertexFormat::UNorm16x4, 56}
    }};
    static constexpr std::string_view SkinBegin = R"glsl(
vec4 VFBoneColumn(uint i) {
    return uintBitsToFloat(uvec4(VFBones[i], VFBones[i + 1u], VFBones[i + 2u], VFBones[i + 3u]));
}
FVertexFactoryOutput GetVertexFactoryOutput(uint vertexId, uint instanceId) {
    uvec4 joints = uvec4(VFBonePair01 & 65535u, VFBonePair01 >> 16u,
                         VFBonePair23 & 65535u, VFBonePair23 >> 16u);
    vec4 weights = VFBoneWeights / dot(VFBoneWeights, vec4(1.0));
    mat4 skin = mat4(0.0);
)glsl";
    static constexpr std::string_view Influences = R"glsl(
    for (int k = 0; k < 4; ++k) {
        if (weights[k] == 0.0) continue;
        uint i = joints[k] * 16u;
        skin += weights[k] * mat4(VFBoneColumn(i), VFBoneColumn(i + 4u),
                                  VFBoneColumn(i + 8u), VFBoneColumn(i + 12u));
)glsl";
    static constexpr std::array<std::string_view, 6> Source{MeshVertexDetail::ObjectSource, R"glsl(
vec4 VFPreviousBoneColumn(uint i) {
    return uintBitsToFloat(uvec4(VFPreviousBones[i], VFPreviousBones[i + 1u],
                                 VFPreviousBones[i + 2u], VFPreviousBones[i + 3u]));
}
)glsl", SkinBegin, "mat4 previousSkin = mat4(0.0);\n", Influences, R"glsl(
        previousSkin += weights[k] * mat4(VFPreviousBoneColumn(i), VFPreviousBoneColumn(i + 4u),
                                          VFPreviousBoneColumn(i + 8u), VFPreviousBoneColumn(i + 12u));
    }
    FVertexFactoryOutput result = VFTransformVertex(VFPosition, VFPosition, VFNormal, VFTangent,
        VFUV0, VFObjectMatrix(0u) * skin, VFObjectMatrix(4u) * previousSkin, VFObject[8].x);
    return result;
}
)glsl"};
};

// Keep the base stream and palettes independent of optional channels.
// Padding[0] is zero if the draw does not supply a directory.
namespace MeshVertexDetail
{
inline constexpr char SkinChannels[] = R"glsl(
#define VF_CHANNEL_BUFFER VFChannels
uint VFChannelStart() { return 0u; }
bool VFChannelPresent() { return VFObject[8].y != 0u; }
)glsl"
#include <Material/VertexFactories/ChannelRead.inl>
;
} // namespace MeshVertexDetail

MAHO_BEGIN_SHADER_PARAMETERS(FSkinSurfaceVertexParameters)
    MAHO_INCLUDE_SHADER_PARAMETERS(FSkinVertexParameters, Base)
    MAHO_READ_BUFFER(VFChannels)
MAHO_END_SHADER_PARAMETERS()

struct FSkinSurfaceVertexFactory final
    : TStandardVertexFactory<FSkinSurfaceVertexFactory, FSkinSurfaceVertexParameters>
{
    static constexpr std::string_view Name = "Skin.Surface";
    static constexpr auto Streams = FSkinVertexFactory::Streams;
    static constexpr auto Inputs = FSkinVertexFactory::Inputs;
    static constexpr auto Source = []
    {
        std::array<std::string_view, FSkinVertexFactory::Source.size()+1> Parts{};
        Parts[0] = MeshVertexDetail::SkinChannels;
        std::copy(FSkinVertexFactory::Source.begin(), FSkinVertexFactory::Source.end(), Parts.begin()+1);
        return Parts;
    }();
};

// Depth needs only the current bone palette. The source stride and bone
// indices are identical to the surface pass; no normal or tangent binding.
MAHO_BEGIN_SHADER_PARAMETERS(FSkinDepthParameters)
    MAHO_VERTEX_BUFFER(0, Vertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_UNIFORM_BUFFER(VFObject, 9)
    MAHO_READ_BUFFER(VFBones)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FSkinClipParameters)
    MAHO_INCLUDE_SHADER_PARAMETERS(FSkinDepthParameters, Base)
    MAHO_READ_BUFFER(VFChannels)
MAHO_END_SHADER_PARAMETERS()

template<bool Clip, bool BaseUV = Clip>
struct TSkinDepthFactory final : TStandardVertexFactory<TSkinDepthFactory<Clip,BaseUV>,
    std::conditional_t<Clip, FSkinClipParameters, FSkinDepthParameters>>
{
    static_assert(Clip || !BaseUV);
    static constexpr std::string_view Name = BaseUV ? "Skin.PositionUV" : Clip ? "Skin.PositionChannels" : "Skin.Position";
    static constexpr auto Streams = FSkinVertexFactory::Streams;
    static constexpr auto Inputs = [] {
        const auto& A = FSkinVertexFactory::Inputs;
        if constexpr (BaseUV) return std::array{A[0], A[3], A[4], A[5], A[6]};
        else return std::array{A[0], A[4], A[5], A[6]};
    }();
    static constexpr std::array<std::string_view, 7> Source{
        MeshVertexDetail::ObjectSource, VertexFactoryDetail::Depth, Clip ? MeshVertexDetail::SkinChannels : "",
        FSkinVertexFactory::SkinBegin, FSkinVertexFactory::Influences,
        R"glsl(
    }
    vec3 p = (VFObjectMatrix(0u) * skin * vec4(VFPosition, 1)).xyz;
)glsl", BaseUV ? "return VFDepthOutput(p, VFUV0); }\n" : "return VFDepthOutput(p, vec2(0)); }\n"};
};

// A local Hermite segment with normalized-parameter tangents. Pack the source
// mesh's forward extent as Min and 1 / (Max - Min). The cross-section is
// centered on the other two local axes. The producer must choose a reference
// transverse to the curve and keep the swept surface regular over the draw.
struct FSplineVertexSegment
{
    FShaderFloat3 Start{};
    float StartRollRad = 0;
    FShaderFloat3 End{1, 0, 0};
    float EndRollRad = 0;
    FShaderFloat3 StartTangent{1, 0, 0};
    float Min = 0;
    FShaderFloat3 EndTangent{1, 0, 0};
    float InverseLength = 1;
    FShaderFloat3 ReferenceUp{0, 0, 1};
    std::uint32_t ForwardAxis = 0; // X = 0, Y = 1, Z = 2
};

struct FSplineVertexData
{
    FSplineVertexSegment Current{};
    FSplineVertexSegment Previous{};
};

static_assert(sizeof(FSplineVertexSegment) == 80 && offsetof(FSplineVertexSegment, End) == 16
    && offsetof(FSplineVertexSegment, StartTangent) == 32 && offsetof(FSplineVertexSegment, EndTangent) == 48
    && offsetof(FSplineVertexSegment, ReferenceUp) == 64 && offsetof(FSplineVertexSegment, ForwardAxis) == 76);
static_assert(std::is_trivially_copyable_v<FSplineVertexData> && sizeof(FSplineVertexData) == 160);

MAHO_BEGIN_SHADER_PARAMETERS(FSplineVertexParameters)
    MAHO_VERTEX_BUFFER(0, Vertices)
    MAHO_INDEX_BUFFER(Indices)
    MAHO_UNIFORM_BUFFER(VFObject, 9)
    MAHO_UNIFORM_BUFFER(VFSpline, 10)
MAHO_END_SHADER_PARAMETERS()

namespace MeshVertexDetail
{
inline constexpr std::string_view SplineSource = R"glsl(
vec3 VFSplinePosition(vec3 position, uint i, out mat3 jacobian) {
    vec4 start = uintBitsToFloat(VFSpline[i]);
    vec4 end = uintBitsToFloat(VFSpline[i + 1u]);
    vec4 d0 = uintBitsToFloat(VFSpline[i + 2u]);
    vec4 d1 = uintBitsToFloat(VFSpline[i + 3u]);
    vec3 up = uintBitsToFloat(VFSpline[i + 4u].xyz);
    uint x = VFSpline[i + 4u].w;
    uint y = (x + 1u) % 3u;
    uint z = (x + 2u) % 3u;
    float t = (position[x] - d0.w) * d1.w;

    vec3 delta = end.xyz - start.xyz;
    vec3 a = d0.xyz + d1.xyz - 2.0 * delta;
    vec3 b = 3.0 * delta - 2.0 * d0.xyz - d1.xyz;
    vec3 center = start.xyz + t * (d0.xyz + t * (b + t * a));
    vec3 velocity = d0.xyz + t * (2.0 * b + 3.0 * t * a);
    vec3 acceleration = 2.0 * b + 6.0 * t * a;

    float speed = length(velocity);
    vec3 forward = velocity / speed;
    vec3 df = (acceleration - forward * dot(forward, acceleration)) / speed;
    vec3 side = cross(up, forward);
    float sideLength = length(side);
    side /= sideLength;
    vec3 ds = cross(up, df);
    ds = (ds - side * dot(side, ds)) / sideLength;
    vec3 vertical = cross(forward, side);
    vec3 dv = cross(df, side) + cross(forward, ds);

    float roll = mix(start.w, end.w, t);
    float dr = end.w - start.w;
    float c = cos(roll), s = sin(roll);
    vec3 yr = c * side + s * vertical;
    vec3 zr = c * vertical - s * side;
    vec3 dy = c * ds + s * dv + dr * zr;
    vec3 dz = c * dv - s * ds - dr * yr;
    jacobian[x] = (velocity + position[y] * dy + position[z] * dz) * d1.w;
    jacobian[y] = yr;
    jacobian[z] = zr;
    return center + position[y] * yr + position[z] * zr;
}
)glsl";
} // namespace MeshVertexDetail

struct FSplineVertexFactory final : TStandardVertexFactory<FSplineVertexFactory, FSplineVertexParameters>
{
    static constexpr std::string_view Name = "Spline";
    static constexpr auto Streams = MeshVertexDetail::Streams;
    static constexpr auto Inputs = MeshVertexDetail::Inputs;
    static constexpr std::array<std::string_view, 3> Source{MeshVertexDetail::ObjectSource,
        MeshVertexDetail::SplineSource, R"glsl(
FVertexFactoryOutput GetVertexFactoryOutput(uint vertexId, uint instanceId) {
    mat3 jacobian, unused;
    vec3 current = VFSplinePosition(VFPosition, 0u, jacobian);
    vec3 previous = VFSplinePosition(VFPosition, 5u, unused);
    // The differential includes curvature and changing roll away from the
    // centerline. Use it for both the inverse-transpose normal and tangent.
    mat4 frame = mat4(jacobian);
    frame[3] = vec4(current, 1.0);
    return VFTransformVertex(vec3(0.0), previous, VFNormal, VFTangent, VFUV0,
                             VFObjectMatrix(0u) * frame, VFObjectMatrix(4u), VFObject[8].x);
}
)glsl"};
};
} // namespace Maho
