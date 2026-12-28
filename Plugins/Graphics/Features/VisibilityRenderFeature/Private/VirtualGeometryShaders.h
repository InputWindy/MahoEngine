// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include "VirtualGeometry.h"

namespace Maho::GPUDriven::VirtualDetail
{
// A forest is validated once at publication. Every node has exactly one
// predecessor and each cluster occurs once. Queue capacities follow from
// those cardinalities, without a fixed-size append-and-drop limit.
struct FReset
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_BUFFER(Work)
        MAHO_WRITE_BUFFER(Hits)
        MAHO_READ_BUFFER(InitialMask)
        MAHO_WRITE_BUFFER(Mask)
        MAHO_SHADER_VALUE(std::uint32_t, NumPages)
        MAHO_SHADER_VALUE(std::uint32_t, NumCandidates)
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i < 4u) Work[i] = 0u;
    if (i < max(Params.NumPages, 1u)) Hits[i] = 0u;
    if (i < Params.NumCandidates) Mask[i] = InitialMask[i];
}
)glsl";
};

// Conservative homogeneous clip tests, also for orthographic and off-axis
// projections. Projected size uses the same convention as the section path.
inline constexpr auto KClip = R"glsl(#version 460
#include <Maho/Parameters.glsl>
float projectBox(vec3 center, vec3 extent, bool rejectOutside) {
    mat4 vp = Params.ViewProjection;
    vec4 c = vp * vec4(center, 1.0);
    vec4 x = vp[0] * extent.x, y = vp[1] * extent.y, z = vp[2] * extent.z;
    vec2 lo = vec2(3.402823466e38), hi = -lo;
    bool eye = false;
    uint outside = 63u;
    for (uint i = 0u; i < 8u; ++i) {
        vec4 p = c + (((i & 1u) == 0u) ? x : -x)
                   + (((i & 2u) == 0u) ? y : -y)
                   + (((i & 4u) == 0u) ? z : -z);
        outside &= (p.x < -p.w ? 1u : 0u) | (p.x > p.w ? 2u : 0u)
                 | (p.y < -p.w ? 4u : 0u) | (p.y > p.w ? 8u : 0u)
                 | (p.z < 0.0 ? 16u : 0u) | (p.z > p.w ? 32u : 0u);
        if (p.w <= 0.0) eye = true;
        else {
            vec2 q = p.xy / p.w;
            lo = min(lo, q);
            hi = max(hi, q);
        }
    }
    if (rejectOutside && outside != 0u) return -1.0;
    vec2 r = (hi - lo) * 0.5;
    return eye ? 3.402823466e38 : max(r.x, r.y);
}
float projectBox(vec3 center, vec3 extent) {
    return projectBox(center, extent, true);
}
float lodSize(float raw, float scale) {
    // Preserve the sentinel for an object crossing the eye.
    return raw >= 3.402823466e38 ? 3.402823466e38 : min(raw * scale, 3.402823466e38);
}
)glsl";

inline constexpr auto KNodeBox = R"glsl(
vec3 nodePoint(uint start) {
    return uintBitsToFloat(uvec3(Nodes[start], Nodes[start+1u], Nodes[start+2u]));
}
)glsl";

struct FInstances
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Instances)
        MAHO_READ_BUFFER(Nodes)
        MAHO_READ_WRITE_BUFFER(Work)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
        MAHO_SHADER_VALUE(std::uint32_t, NumInstances)
        MAHO_SHADER_VALUE(std::uint32_t, ViewMask)
        MAHO_SHADER_VALUE(float, LodScale)
        MAHO_SHADER_VALUE(std::uint32_t, Participation)
    MAHO_END_SHADER_PARAMETERS()

    inline static const std::string Source = std::string(KClip) + KNodeBox + R"glsl(
void main() {
    uint i = gl_GlobalInvocationID.x;
    uint row = i * 9u;
    if (i >= Params.NumInstances || (Instances[row+1u] & Params.ViewMask) == 0u
        || (Instances[row+8u] & Params.Participation) == 0u) return;
    uint root = Instances[row];
    uint at = root * 16u;
    if (projectBox(nodePoint(at), nodePoint(at+4u) + uintBitsToFloat(Nodes[at+13u])) < 0.0) return;
    uint metric = Nodes[at+14u];
    if (metric!=0u) {
        vec3 center = uintBitsToFloat(uvec3(Instances[row+2u], Instances[row+3u], Instances[row+4u]));
        vec3 extent = uintBitsToFloat(uvec3(Instances[row+5u], Instances[row+6u], Instances[row+7u]));
        Work[metric] = floatBitsToUint(lodSize(projectBox(center, extent, false), Params.LodScale));
    }
    uint slot = atomicAdd(Work[0], 1u);
    Work[4u + slot] = root;
}
)glsl";
};

// Args is a distinct resource. RDG can therefore declare the following
// dispatch as an indirect read while the queue itself remains writable.
struct FArguments
{
    static constexpr FShaderGroupSize GroupSize{1, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_WRITE_BUFFER(Work)
        MAHO_WRITE_BUFFER(Args)
        MAHO_SHADER_VALUE(std::uint32_t, Selector)
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint queue = Params.Selector;
    uint count = Work[queue];
    if (queue < 2u) Work[queue ^ 1u] = 0u;
    Args[0] = (count + 63u) / 64u;
    Args[1] = 1u;
    Args[2] = 1u;
}
)glsl";
};

struct FNodes
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Nodes)
        MAHO_READ_WRITE_BUFFER(Work)
        MAHO_READ_WRITE_BUFFER(Hits)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
        MAHO_SHADER_VALUE(std::uint32_t, NumNodes)
        MAHO_SHADER_VALUE(std::uint32_t, Selector)
        MAHO_SHADER_VALUE(float, LodScale)
        MAHO_INDIRECT_BUFFER(Args)
    MAHO_END_SHADER_PARAMETERS()

    inline static const std::string Source = std::string(KClip) + KNodeBox + R"glsl(
void main() {
    uint i = gl_GlobalInvocationID.x;
    uint src = Params.Selector, dst = src ^ 1u;
    if (i >= Work[src]) return;
    uint at = Work[4u + src * Params.NumNodes + i] * 16u;
    uint metric = Nodes[at+14u];
    if (metric!=0u && uintBitsToFloat(Work[metric])<=uintBitsToFloat(Nodes[at+15u])) return;
    vec3 center = nodePoint(at), extent = nodePoint(at+4u);
    float margin = uintBitsToFloat(Nodes[at+13u]);
    float size = projectBox(center, extent + margin);
    if (size < 0.0) return;
    uint children = Nodes[at + 9u], clusters = Nodes[at + 11u];
    // On replacement boundaries only, compare the authored LOD box to
    // the threshold. Conservative visibility padding must not shift it.
    if (margin > 0.0 && children != 0u && clusters != 0u)
        size = projectBox(center, extent, false);
    size = lodSize(size, Params.LodScale);
    if (children != 0u && (clusters == 0u || size > uintBitsToFloat(Nodes[at + 3u]))) {
        uint page = Nodes[at + 7u];
        if (page != 0xffffffffu) atomicAdd(Hits[page], 1u);
        if (Nodes[at + 12u] != 0u) {
            uint start = 4u + dst * Params.NumNodes + atomicAdd(Work[dst], children);
            for (uint n = 0u; n < children; ++n)
                Work[start+n] = Nodes[at+8u] + n;
            return;
        }
    }
    // The parent remains visible until its entire refinement is available.
    uint start = 4u + 2u * Params.NumNodes + atomicAdd(Work[2], clusters);
    for (uint n = 0u; n < clusters; ++n) Work[start+n] = Nodes[at+10u] + n;
}
)glsl";
};

struct FClusters
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Clusters)
        MAHO_READ_BUFFER(Work)
        MAHO_READ_WRITE_BUFFER(Mask)
        MAHO_READ_WRITE_BUFFER(Hits)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
        MAHO_SHADER_VALUE(FShaderFloat4, Eye)
        MAHO_SHADER_VALUE(std::uint32_t, ViewMask)
        MAHO_SHADER_VALUE(std::uint32_t, NumNodes)
        MAHO_SHADER_VALUE(std::uint32_t, Participation)
        MAHO_INDIRECT_BUFFER(Args)
    MAHO_END_SHADER_PARAMETERS()

    inline static const std::string Source = std::string(KClip) + R"glsl(
vec3 clusterPoint(uint i) {
    return uintBitsToFloat(uvec3(Clusters[i], Clusters[i+1u], Clusters[i+2u]));
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= Work[2]) return;
    uint at = Work[4u + 2u * Params.NumNodes + i] * 20u;
    if ((Clusters[at+7u] & Params.ViewMask) == 0u || (Clusters[at+19u] & Params.Participation) == 0u) return;
    vec3 center = clusterPoint(at), extent = clusterPoint(at+4u);
    float margin = uintBitsToFloat(Clusters[at+16u]);
    if (projectBox(center, extent + margin) < 0.0) return;
    // Every member of a replacement group uses the same object projection.
    // Its coarse and fine ranges meet at one exclusive/inclusive boundary.
    // Visibility was already decided with the decoded cluster's padded box.
    uint metric = Clusters[at+12u];
    float size = metric==0u ? 0.0 : uintBitsToFloat(Work[metric]);
    if (size <= uintBitsToFloat(Clusters[at+13u])) return;
    uint page = Clusters[at+15u];
    if (page != 0xffffffffu) atomicAdd(Hits[page], 1u);
    if (Clusters[at+3u] == 0xffffffffu || size > uintBitsToFloat(Clusters[at+14u])) return;
    float cutoff = uintBitsToFloat(Clusters[at+11u]);
    if (margin == 0.0 && cutoff >= 0.0) {
        vec3 normal = clusterPoint(at+8u);
        mat4 rows = transpose(Params.ViewProjection);
        if (all(equal(rows[3].xyz,vec3(0)))) {
            // Parallel rays preserve projected X/Y. Orient the common
            // axis toward far depth in the active depth convention, even for mirrored
            // captures. A singular or nearly edge-on basis cannot reject.
            vec3 ray = cross(rows[0].xyz,rows[1].xyz);
            float len = length(ray), depth = dot(ray,rows[2].xyz);
            float direction = Params.Eye.w < 0.0 ? sign(depth) : -sign(depth);
            if (len > 1e-6*length(rows[0].xyz)*length(rows[1].xyz)
                && abs(depth) > 1e-6*len*length(rows[2].xyz)
                && direction*dot(ray,normal) > (cutoff+1e-5)*len) return;
        } else {
            vec3 ray = center - Params.Eye.xyz;
            if (dot(ray, normal) > cutoff * length(ray) + length(extent)) return;
        }
    }
    if (Params.Eye.w > 0.0 && Clusters[at+18u] != 0u) {
        // The one-based slot counts from the end. Only selected clusters
        // are consumed in the subsequent cull so other slots need no clear.
        uint dst = uint(Mask.length()) - 4u * Clusters[at+18u];
        Mask[dst] = Clusters[at];
        Mask[dst+1u] = Clusters[at+1u];
        Mask[dst+2u] = Clusters[at+2u];
        Mask[dst+3u] = Clusters[at+17u];
    }
    // Nonzero means selected. The optional sphere index travels in
    // this same selection word, not in the immutable scene record.
    Mask[Clusters[at+3u]] = Params.Eye.w > 0.0 ? 1u + Clusters[at+18u] : 1u;
}
)glsl";
};

struct FFeedback
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(Hits)
        MAHO_READ_BUFFER(Work)
        MAHO_WRITE_BUFFER(Feedback)
        MAHO_SHADER_VALUE(std::uint32_t, RevisionLo)
        MAHO_SHADER_VALUE(std::uint32_t, RevisionHi)
        MAHO_SHADER_VALUE(std::uint32_t, NumPages)
    MAHO_END_SHADER_PARAMETERS()

    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i == 0u) {
        Feedback[0] = Params.RevisionLo;
        Feedback[1] = Params.RevisionHi;
        Feedback[2] = Params.NumPages;
        Feedback[3] = Work[2];
    }
    if (i < Params.NumPages) Feedback[4u+i] = Hits[i];
}
)glsl";
};
} // namespace Maho::GPUDriven::VirtualDetail
