// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/View.h>
#include <tuple>

namespace Maho::GPUDriven
{
// Separate dispatches provide the global dependency between clearing all
// counters and appending the first visible item of each batch.
static_assert(static_cast<unsigned>(Gameplay::ERenderParticipation::ReceiveShadow) == 8u
    && static_cast<unsigned>(Gameplay::ERenderParticipation::VertexDisplacement) == 32u);
struct FClearCounts
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_BUFFER(Counts)
        MAHO_SHADER_VALUE(std::uint32_t, BatchCount)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i < Params.BatchCount) Counts[i] = 0u;
}
)glsl";
};

MAHO_BEGIN_SHADER_PARAMETERS(FCullData)
        MAHO_READ_BUFFER(Candidates)
        MAHO_READ_BUFFER(Windows)
        MAHO_READ_BUFFER(MaterialRows)
        MAHO_READ_WRITE_BUFFER(Counts)
        MAHO_WRITE_BUFFER(Visible)
        MAHO_WRITE_BUFFER(Commands)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
        MAHO_SHADER_VALUE(std::uint32_t, ViewMask)
        MAHO_SHADER_VALUE(std::uint32_t, NumCandidates)
        MAHO_SHADER_VALUE(FShaderFloat2, Pixels)
        MAHO_SHADER_VALUE(std::uint32_t, BlendMask)
        MAHO_SHADER_VALUE(float, LodScale)
        MAHO_SHADER_VALUE(std::uint32_t, ProgramMap)
        MAHO_SHADER_VALUE(std::uint32_t, Participation)
MAHO_END_SHADER_PARAMETERS()

MAHO_BEGIN_SHADER_PARAMETERS(FNoFilter)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FSelectionMask)
    MAHO_READ_BUFFER(Selected)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FJointSelection)
    MAHO_READ_BUFFER(Selected)
    MAHO_READ_BUFFER(Clusters)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FHistory)
    MAHO_SAMPLED_TEXTURE_2D(Previous, NearestClamp)
MAHO_END_SHADER_PARAMETERS()
MAHO_BEGIN_SHADER_PARAMETERS(FRetest)
    MAHO_SAMPLED_TEXTURE_2D(Previous, NearestClamp)
    MAHO_SAMPLED_TEXTURE_2D(Current, NearestClamp)
MAHO_END_SHADER_PARAMETERS()

// Use the farthest reverse depth in the entire projected rectangle. A mip
// covers 2^(level+1) pixels per axis. Pick a footprint of at most 2x2 texels
// and include every touched texel. A clear sample always keeps the candidate.
inline constexpr auto CullSource = R"glsl(
#include <Maho/Parameters.glsl>
#if PHASE > 0
bool hidden(sampler2D pyramid, vec2 lo, vec2 hi, float nearest) {
    vec2 a = clamp(floor((0.5*lo+0.5)*Params.Pixels - 0.01),vec2(0),Params.Pixels-1.0);
    vec2 b = clamp(floor((0.5*hi+0.5)*Params.Pixels + 0.01),vec2(0),Params.Pixels-1.0);
    // Maho2 GDMipLevelForRect, with a half-resolution first mip. Try the
    // finest possible 2x2 footprint. Misalignment can add a third texel on
    // either axis. In that case step up before sampling the four corners.
    int level = clamp(findMSB(int(max(b.x-a.x,b.y-a.y)))-1,0,textureQueryLevels(pyramid)-1);
    ivec2 p = ivec2(a) >> (level+1), q = ivec2(b) >> (level+1);
    if (any(greaterThan(q-p,ivec2(1)))) {
        ++level;
        p >>= 1;
        q >>= 1;
    }
    float z = min(min(texelFetch(pyramid,p,level).r,texelFetch(pyramid,q,level).r),
                  min(texelFetch(pyramid,ivec2(p.x,q.y),level).r,texelFetch(pyramid,ivec2(q.x,p.y),level).r));
    return z > nearest + 1e-5;
}
#if SPHERES
#if MASKS == 2
#define ClusterBounds Clusters
#else
#define ClusterBounds Selected
#endif
// Maho2 GDProjectSphereAxis, expressed with a common denominator
// (z-r)*(z+r). Work in NDC using the combined matrix's row norms.
// A clipped sphere or ill-conditioned projection never narrows the box.
void narrowToSphere(uint key, inout vec2 lo, inout vec2 hi) {
    if (key == 0u) return;
    uint at = uint(ClusterBounds.length()) - key*4u;
    vec3 center = uintBitsToFloat(uvec3(ClusterBounds[at], ClusterBounds[at+1u], ClusterBounds[at+2u]));
    float r = uintBitsToFloat(ClusterBounds[at+3u]);
    mat4 vp = Params.ViewProjection, rows = transpose(vp);
    vec4 c = vp * vec4(center, 1.0);
    vec4 error = abs(vp[0]*center.x) + abs(vp[1]*center.y) + abs(vp[2]*center.z) + abs(vp[3]);
    float pad = 8e-6 * (1.0 + max(max(error.x,error.y), max(error.z,error.w)));
    float axis = length(rows[3].xyz);
    float gap = c.w - r*axis;
    if (!(gap > 4.0*pad && c.w-c.z > r*length(rows[3].xyz-rows[2].xyz)+4.0*pad)) return;
    vec2 focal = vec2(length(rows[0].xyz), length(rows[1].xyz));
    vec2 a, b;
    if (axis == 0.0) {
        a = c.xy - focal*r;
        b = c.xy + focal*r;
    } else {
        float z = c.w / axis;
        float d = (z-r)*(z+r);
        vec2 x = c.xy / focal;
        vec2 t = sqrt(x*x + d);
        vec2 scale = focal / (axis*d);
        a = (x*z - r*t) * scale;
        b = (x*z + r*t) * scale;
    }
    vec2 margin = (1.0 + max(abs(a),abs(b)) + focal*r/gap) * (pad/gap + 8e-6);
    a -= margin;
    b += margin;
    if (any(isnan(a)) || any(isnan(b)) || any(isinf(a)) || any(isinf(b))) return;
    a = max(a,lo);
    b = min(b,hi);
    if (all(lessThanEqual(a,b))) { lo = a; hi = b; }
}
#endif
#endif
vec4 load4(uint i) {
    return uintBitsToFloat(uvec4(Candidates[i], Candidates[i+1u], Candidates[i+2u], Candidates[i+3u]));
}
bool visibleLevel(vec4 center, vec4 halfSize, uint base) {
    vec4 c = Params.ViewProjection * vec4(center.xyz, 1.0);
    vec4 dx = Params.ViewProjection[0] * halfSize.x;
    vec4 dy = Params.ViewProjection[1] * halfSize.y;
    vec4 dz = Params.ViewProjection[2] * halfSize.z;
    vec2 lo = vec2(3.402823466e38), hi = -lo;
    uint outside = 63u;
    bool crossesEye = false;
    float nearest = 0.0;
    for (uint i = 0u; i < 8u; ++i) {
        vec4 p = c + (((i & 1u) == 0u) ? dx : -dx)
                   + (((i & 2u) == 0u) ? dy : -dy)
                   + (((i & 4u) == 0u) ? dz : -dz);
        outside &= (p.x < -p.w ? 1u : 0u) | (p.x > p.w ? 2u : 0u)
                 | (p.y < -p.w ? 4u : 0u) | (p.y > p.w ? 8u : 0u)
                 | (p.z < 0.0 ? 16u : 0u) | (p.z > p.w ? 32u : 0u);
        if (p.w <= 0.0) crossesEye = true;
        else {
            nearest = max(nearest, p.z / p.w);
            vec2 q = p.xy / p.w;
            lo = min(lo, q);
            hi = max(hi, q);
        }
    }
    if (outside != 0u) return false;
    // Do not accidentally discard an object intersecting the near plane.
    // Its projected size is unbounded if it reaches the eye.
    vec2 projected = (hi - lo) * 0.5;
    float size = crossesEye ? 3.402823466e38 : min(max(projected.x, projected.y) * Params.LodScale, 3.402823466e38);
    if (!(size > center.w && size <= halfSize.w)) return false;
#if PHASE > 0
#if SPHERES
    if (!crossesEye) narrowToSphere(ClusterBounds[base/16u]-1u, lo, hi);
#endif
    bool deferred = !crossesEye && hidden(Previous, lo, hi, nearest);
#if PHASE == 1
    return !deferred;
#else
    return deferred && !hidden(Current, lo, hi, nearest);
#endif
#else
    return true;
#endif
}
void main() {
    uint lane = gl_GlobalInvocationID.x;
    if (lane >= Params.NumCandidates) return;
    // For sorted transparency Windows holds draw-order candidate IDs.
    // Reserve one indirect slot per draw. Rejected draws execute zero
    // instances and never access a stale firstInstance or material row.
    bool ordered = Params.BlendMask == 4u;
    uint i = lane;
    if (ordered) {
        i = Windows[lane];
        uint start = lane * 5u;
        for (uint k=0u;k<5u;++k) Commands[start+k] = 0u;
        // An external order provider may emit an invalid ID. Fail closed
        // before indexing masks or multiplying by the 16-word stride.
        // NumCandidates is the sorted subset, not the scene capacity.
        if (i >= uint(Candidates.length()) / 16u) return;
    }
#if MASKS > 0
    if (Selected[i] == 0u) return;
#endif
#if MASKS > 1
    if (Clusters[i] == 0u) return;
#endif
    uint base = 16u * i;
    if ((Candidates[base + 13u] & Params.ViewMask) == 0u) return;
    uint intent = Candidates[base+15u];
    if ((intent & Params.Participation) == 0u) return;
    // Blend has been consumed by this pass. Reuse its two high bits for
    // object-local exceptions; the original 30-bit material id is intact.
    uint material = MaterialRows[Candidates[base + 11u]];
    if ((Params.BlendMask & (1u << (material >> 30u))) == 0u) return;
    if (!visibleLevel(load4(base), load4(base + 4u), base)) return;
    uint batch = Candidates[base + 14u];
    uint dst = lane;
    if (ordered) atomicAdd(Counts[0], 1u);
    else dst = Windows[batch] + atomicAdd(Counts[batch], 1u);
    uint row = 4u * dst;
    Visible[row] = Candidates[base + 8u];
    Visible[row + 1u] = Candidates[base + 9u];
    Visible[row + 2u] = Candidates[base + 10u];
    Visible[row + 3u] = (material & 0x3fffffffu)
        | ((intent & 8u) == 0u ? 0x80000000u : 0u)
        | ((intent & 32u) == 0u ? 0x40000000u : 0u);
    uint arg = 5u * dst;
    Commands[arg] = Candidates[base + 12u];
    Commands[arg + 1u] = 1u;
    Commands[arg + 2u] = Candidates[base + 10u];
    Commands[arg + 3u] = Candidates[base + 9u];
    Commands[arg + 4u] = dst;
    if (Params.ProgramMap != 0u) {
        uint counter = Windows[Params.ProgramMap + i];
        if (counter != 0xffffffffu) {
            uint p = 5u * (Windows[counter] + atomicAdd(Counts[counter],1u));
            Commands[p] = Candidates[base+12u];
            Commands[p+1u] = 1u;
            Commands[p+2u] = Candidates[base+10u];
            Commands[p+3u] = Candidates[base+9u];
            Commands[p+4u] = dst;
        }
    }
}
)glsl";

// Phase 0 has no history reads. Phase 1 defers occluded draws. Phase 2
// tests only those same draws against this graph's pyramid, with LOAD.
template<unsigned Variant>
struct TCullSections
{
    static constexpr bool Spheres = Variant >= 9;
    static constexpr unsigned Phase = Spheres ? 1 + (Variant - 9) / 2 : Variant / 3;
    static constexpr unsigned Masks = Spheres ? 1 + (Variant - 9) % 2 : Variant % 3;
    using FMask = std::tuple_element_t<Masks, std::tuple<FNoFilter,FSelectionMask,FJointSelection>>;
    using FDepth = std::tuple_element_t<Phase, std::tuple<FNoFilter,FHistory,FRetest>>;
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FCullData, Inputs)
        MAHO_INCLUDE_SHADER_PARAMETERS(FMask, Gates)
        MAHO_INCLUDE_SHADER_PARAMETERS(FDepth, Depth)
    MAHO_END_SHADER_PARAMETERS()
    inline static const std::string Source = "#version 460\n#define PHASE " + std::to_string(Phase)
        + "\n#define MASKS " + std::to_string(Masks)
        + "\n#define SPHERES " + std::to_string(Spheres) + CullSource;
};

struct FCullPasses
{
    template<std::size_t... I>
    static auto Variants(std::index_sequence<I...>) -> std::tuple<TCompiledShader<TCullSections<I>>...>;
    decltype(Variants(std::make_index_sequence<13>{})) Programs;

    bool Initialize(const IShaderCompiler& Compiler, std::string& Error, bool BVH, bool Nano, bool History)
    {
        const auto Build = [&]<unsigned I>(TCompiledShader<TCullSections<I>>& Shader)
        {
            using T = TCullSections<I>;
            if constexpr (T::Phase != 0) if (!History) return true;
            if constexpr (T::Spheres) if (!Nano) return true;
            if constexpr (T::Masks == 2) if (!BVH || !Nano) return true;
            if constexpr (T::Masks == 1) if (!BVH && !Nano) return true;
            Shader = Compiler.Compile<TCullSections<I>>(Error);
            return bool(Shader);
        };
        return std::apply([&](auto&... Shaders) { return (Build(Shaders) && ...); }, Programs);
    }

    bool Record(const FRenderFrameContext& Ctx, const FCullData& Data, const FOutput& Out,
                FRDGTextureHandle Prior, FRDGTextureHandle Current, ERDGPassFlags Flags) const
    {
        const auto A = Out.HierarchyMask, B = Out.VirtualGeometry.Mask;
        const auto Phase = Current.IsValid() ? 2u : Prior.IsValid() ? 1u : 0u;
        const auto Variant = Phase && B.IsValid() && Out.VirtualGeometry.HasOcclusionSpheres
            ? 9u + (Phase - 1u) * 2u + unsigned(A.IsValid())
            : Phase * 3u + unsigned(A.IsValid()) + unsigned(B.IsValid());
        const auto Emit = [&]<unsigned I>(const TCompiledShader<TCullSections<I>>& Shader)
        {
            if (I != Variant || !Shader) return false;
            typename TCullSections<I>::FParameters P{};
            P.Inputs = Data;
            using T = TCullSections<I>;
            if constexpr (T::Masks) P.Gates.Selected = A.IsValid() ? A : B;
            if constexpr (T::Masks == 2) P.Gates.Clusters = B;
            if constexpr (T::Phase) P.Depth.Previous = Prior;
            if constexpr (T::Phase == 2) P.Depth.Current = Current;
            return Ctx.Builder.AddPass(T::Phase == 2 ? "GPUDriven.Phase2Cull" : "GPUDriven.Cull",
                Ctx.Pipelines.GetOrCreateComputePipeline(Shader), P, Dispatch2D({Data.NumCandidates,1}), Flags);
        };
        return std::apply([&](const auto&... Shaders) { return (Emit(Shaders) || ...); }, Programs);
    }
};
} // namespace Maho::GPUDriven
