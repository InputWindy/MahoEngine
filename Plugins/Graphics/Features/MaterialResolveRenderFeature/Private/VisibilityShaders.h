// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#pragma once

#include <GPUDriven/View.h>
#include <Material/VertexFactories/Usage.h>
#include <MaterialResolveRenderFeature/MaterialResolveRenderFeature.h>

#include <string>

namespace Maho::GPUDriven::VisibilityDetail
{
// Vertex positions are evaluated in the same space as direct drawing.
// The immutable row buffer starts with selection tags and optionally ends
// with a dense material-slot -> silhouette table. No program upload per view.
inline std::string RasterLibrary(const FMaterialSilhouettes& Table)
{
    if (Table.Programs.empty()) return R"glsl(
uint rasterProgram(uint row) { return 0u; }
vec3 rasterWorld(uint v, mat4 model, uint program) {
    return (model * vec4(VFQuantizedPosition(v), 1.0)).xyz;
}
)glsl";
    FMaterialVertexUsage Usage;
    Usage.Include(Table);
    return Table.Glsl({},Usage.Glsl()) + VertexChannels::Position + R"glsl(
uint rasterProgram(uint row) {
    if ((row & 0x40000000u) != 0u) return 0u;
    row &= 0x3fffffffu;
    uint base = Params.ProgramOffset + row*(1u + MAHO_MATERIAL_TEXTURES + 4u*MAHO_MATERIAL_VALUES);
    uint id = RasterData[base];
    if (id==0u) return 0u;
#if MAHO_MATERIAL_TEXTURES
    for (uint i=0u; i<MAHO_MATERIAL_TEXTURES; ++i) mahoTexture[i] = RasterData[base+1u+i];
#endif
#if MAHO_MATERIAL_VALUES
    for (uint i=0u; i<MAHO_MATERIAL_VALUES; ++i) {
        uint o=base+1u+MAHO_MATERIAL_TEXTURES+4u*i;
        mahoValue[i] = uintBitsToFloat(uvec4(RasterData[o],RasterData[o+1u],RasterData[o+2u],RasterData[o+3u]));
    }
#endif
    return id;
}
vec3 rasterWorld(uint v, mat4 model, uint program) {
    vec3 world = (model * vec4(VFQuantizedPosition(v), 1.0)).xyz;
    if (program == 0u) return world;
    vec2 uv=VFQuantizedUV(v);
    mahoPositionInputs(v,uv);
    return materialPosition(program, world, uv, Params.MaterialTime);
}
)glsl";
}

inline constexpr auto GeometrySource = R"glsl(
uvec4 drawAt(uint i) {
    i *= 4u;
    return uvec4(VFVisible[i], VFVisible[i+1u], VFVisible[i+2u], VFVisible[i+3u]);
}
vec4 columnAt(uint i) {
    return uintBitsToFloat(uvec4(VFObjects[i], VFObjects[i+1u], VFObjects[i+2u], VFObjects[i+3u]));
}
mat4 modelAt(uint obj) {
    uint p = obj * 36u;
    return mat4(columnAt(p), columnAt(p+4u), columnAt(p+8u), columnAt(p+12u));
}
uint vertexAt(uvec4 draw, uint corner) {
    return draw.y + VFIndices[draw.z + corner];
}
)glsl";

// A 6-index quad draws one fullscreen-resolve tile. Its instance count
// comes from the classification dispatch, not from a CPU estimate.
inline constexpr std::uint32_t BinWords = 4u * (256u + 1u);
static_assert(BinStorageWords == BinWords + 5u);

struct FPrepare
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_BUFFER(Identity)
        MAHO_WRITE_BUFFER(Bins)
        MAHO_WRITE_BUFFER(RasterCommands)
        MAHO_SHADER_VALUE(std::uint32_t, Draws)
        MAHO_SHADER_VALUE(std::uint32_t, Corners)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    for (uint x = i; x < Params.Corners; x += 2048u) Identity[x] = x;
    for (uint x = i; x < Params.Draws*5u + 8u; x += 2048u) RasterCommands[x] = 0u;
    if (i < 1033u) Bins[i] = i == 1028u ? 6u : 0u;
}
)glsl";
};

struct FRoute
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FGPUSceneVertexParameters, Pool)
        MAHO_READ_BUFFER(RasterData)
        MAHO_READ_BUFFER(Commands)
        MAHO_READ_BUFFER(Counts)
        MAHO_READ_WRITE_BUFFER(RasterCommands)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
        MAHO_SHADER_VALUE(FShaderFloat2, Extent)
        MAHO_SHADER_VALUE(std::uint32_t, SoftwareExtent)
        MAHO_SHADER_VALUE(std::uint32_t, First)
        MAHO_SHADER_VALUE(std::uint32_t, Count)
        MAHO_SHADER_VALUE(std::uint32_t, Batch)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(float, MaterialTime)
        MAHO_SHADER_VALUE(std::uint32_t, ProgramOffset)
        MAHO_TEXTURE_READS(Displacement)
    MAHO_END_SHADER_PARAMETERS()

    // Jobs too large for the fixed-point window, near/far clipping or the
    // packed ID remain on the hardware rasterizer. Never truncate a job.
    using FSourceInputs = FMaterialSilhouettes;
    static bool UsesBindless(const FSourceInputs& Table) noexcept { return Table.Inputs().Textures != 0; }
    static std::string BuildSource(const FSourceInputs& Table)
    {
        return std::string(R"glsl(#version 460
#include <Maho/Parameters.glsl>
)glsl") + GeometrySource + QuantizedVertex::Position + QuantizedVertex::UV + RasterLibrary(Table) + R"glsl(
bool software(uint i, uint corners) {
    if (Params.SoftwareExtent == 0u || i >= 0xFFFFFFu || corners > 3u * 256u) return false;
    uvec4 row = drawAt(i);
    uint j = rasterProgram(row.w);
    mat4 model = modelAt(row.x);
    vec2 lo = Params.Extent, hi = vec2(0);
    for (uint c = 0u; c < corners; ++c) {
        vec3 v = rasterWorld(vertexAt(row,c), model, j);
        vec4 p = Params.ViewProjection * vec4(v, 1.0);
        if (!(p.w > 1.e-6 && p.z > 0.0 && p.z <= p.w && all(lessThanEqual(abs(p.xy), vec2(p.w))))) return false;
        vec2 q = (p.xy / p.w + 1.0) * 0.5 * Params.Extent;
        lo = min(lo, q);
        hi = max(hi, q);
        if (any(greaterThan(ceil(hi) - floor(lo), vec2(Params.SoftwareExtent)))) return false;
    }
    return true;
}
void main() {
    uint local = gl_GlobalInvocationID.x;
    if (local >= Params.Count) return;
    uint i = Params.First + local;
    uint base = 5u * i;
    uint n = local < Counts[Params.Batch] ? Commands[base] : 0u;
    RasterCommands[base] = n;
    bool sw = n > 0u && software(i, n);
    RasterCommands[base+1u] = sw ? 0u : 1u;
    if (n > 0u && Params.SoftwareExtent != 0u) {
        // Dual-ended cluster batch. Each admitted row is unique and has
        // exactly one route, so the two cursors can meet but never cross.
        uint header = 5u * Params.Capacity;
        uint localSlot = atomicAdd(RasterCommands[header + (sw ? 0u : 1u)], 1u);
        if (localSlot < Params.Capacity) {
            uint slot = sw ? localSlot : Params.Capacity - 1u - localSlot;
            RasterCommands[header + 8u + slot] = i;
        } else atomicAdd(RasterCommands[header + 2u], 1u);
    }
    RasterCommands[base+2u] = 0u;
    RasterCommands[base+3u] = 0u;
    RasterCommands[base+4u] = i;
}
)glsl";
    }
};

struct FClusterArguments
{
    static constexpr FShaderGroupSize GroupSize{1, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_WRITE_BUFFER(RasterCommands)
        MAHO_WRITE_BUFFER(Arguments)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(std::uint32_t, MaxDraws)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint base = Params.Capacity * 5u;
    uint hardware = min(Params.Capacity, RasterCommands[base+1u]);
    uint sw = min(Params.Capacity - hardware, RasterCommands[base]);
    RasterCommands[base+3u] = uint(sw != RasterCommands[base] || hardware != RasterCommands[base+1u]);
    RasterCommands[base+4u] = sw;
    RasterCommands[base+5u] = hardware;
    Arguments[0] = (sw + 63u) / 64u;
    Arguments[1] = Arguments[2] = 1u;
    Arguments[3] = hardware;
    Arguments[4] = (hardware + 63u) / 64u;
    Arguments[5] = Arguments[6] = 1u;
    Arguments[7] = sw;
    uint n = 1u + (Params.Capacity - 1u) / Params.MaxDraws;
    for (uint i=0u; i<n; ++i) {
        uint take = min(Params.MaxDraws, hardware);
        Arguments[8u+i] = take;
        hardware -= take;
    }
}
)glsl";
};

struct FClusterGather
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER(RasterCommands)
        MAHO_WRITE_BUFFER(Hardware)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_INDIRECT_BUFFER(Arguments)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    uint base = 5u * Params.Capacity;
    if (i >= RasterCommands[base + 5u]) return;
    uint row = RasterCommands[base + 7u + Params.Capacity - i];
    for (uint j=0u; j<5u; ++j) Hardware[5u*i+j] = RasterCommands[5u*row+j];
}
)glsl";
};

struct FHardware
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FGPUSceneVertexParameters, Pool)
        MAHO_READ_BUFFER(RasterData)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
        MAHO_INDEX_BUFFER(Identity)
        MAHO_INDIRECT_BUFFER(Commands)
        MAHO_INDIRECT_BUFFER(Counts)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
        MAHO_SHADER_VALUE(float, MaterialTime)
        MAHO_SHADER_VALUE(std::uint32_t, ProgramOffset)
        MAHO_SHADER_VALUE(std::uint32_t, SingleDisplacementSlot)
        MAHO_TEXTURE_READS(Displacement)
    MAHO_END_SHADER_PARAMETERS()
    using FSourceInputs = FMaterialSilhouettes;
    static bool UsesBindless(const FSourceInputs& Table) noexcept { return Table.Inputs().Textures != 0; }
    static std::string BuildVertex(const FSourceInputs& Table)
    {
        return std::string(R"glsl(#version 460
#include <Maho/Parameters.glsl>
layout(location=0) flat out uvec2 Key;
)glsl") + GeometrySource + QuantizedVertex::Position + QuantizedVertex::UV + RasterLibrary(Table) + R"glsl(
void main() {
    uint i = uint(gl_InstanceIndex);
    uint corner = uint(gl_VertexIndex);
    uvec4 row = drawAt(i);
    Key = uvec2(i + 1u, corner / 3u);
    // A single displaced slot leaves all other vertices independent of
    // the selection table. Keep the full program and object-intent checks
    // for matching slots and for attachments with multiple displacements.
    uint program = 0u;
    if (Params.SingleDisplacementSlot == 0xffffffffu ||
        (row.w & 0x3fffffffu) == Params.SingleDisplacementSlot)
        program = rasterProgram(row.w);
    vec3 world = rasterWorld(vertexAt(row,corner),modelAt(row.x),program);
    gl_Position = Params.ViewProjection * vec4(world,1.0);
}
)glsl";
    }
    static std::string_view BuildFragment(const FSourceInputs&)
    {
        return R"glsl(#version 460
#include <Maho/Parameters.glsl>
layout(location=0) flat in uvec2 Key;
layout(location=0) out uvec2 Id;
void main() { Id = Key; }
)glsl";
    }
};

// Maho2's fixed-point software visibility word. Reverse Z keeps the nearest
// fragment with a single atomic, including a deterministic tie break. The
// producer never issues a software draw with a key outside the 24:8 range.
struct FResetSoftware
{
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_BUFFER_U64(PackedDepth)
        MAHO_SHADER_VALUE(std::uint32_t, Width)
        MAHO_SHADER_VALUE(std::uint32_t, Height)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_atomic_int64 : require
#include <Maho/Parameters.glsl>
void main() {
    uvec2 p = gl_GlobalInvocationID.xy;
    if (p.x < Params.Width && p.y < Params.Height)
        PackedDepth[p.y * Params.Width + p.x] = uint64_t(0);
}
)glsl";
};

struct FSoftware
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_INCLUDE_SHADER_PARAMETERS(FGPUSceneVertexParameters, Pool)
        MAHO_READ_BUFFER(RasterData)
        MAHO_READ_BUFFER(RasterCommands)
        MAHO_READ_WRITE_BUFFER_U64(PackedDepth)
        MAHO_SHADER_VALUE(FShaderMatrix4, ViewProjection)
        MAHO_SHADER_VALUE(FShaderFloat2, Extent)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_INDIRECT_BUFFER(Arguments)
        MAHO_SHADER_VALUE(float, MaterialTime)
        MAHO_SHADER_VALUE(std::uint32_t, ProgramOffset)
        MAHO_TEXTURE_READS(Displacement)
    MAHO_END_SHADER_PARAMETERS()
    using FSourceInputs = FMaterialSilhouettes;
    static bool UsesBindless(const FSourceInputs& Table) noexcept { return Table.Inputs().Textures != 0; }
    static std::string BuildSource(const FSourceInputs& Table)
    {
        return std::string(R"glsl(#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_atomic_int64 : require
#include <Maho/Parameters.glsl>
)glsl") + GeometrySource + QuantizedVertex::Position + QuantizedVertex::UV + RasterLibrary(Table) + R"glsl(
// Screen coordinates are Y-down in Maho's positive-height viewport.
// For an admitted 64x64 rectangle every local edge product fits int32.
int orient(ivec2 a, ivec2 b) { return a.x * b.y - a.y * b.x; }
int bias(ivec2 edge) { return edge.y < 0 || (edge.y == 0 && edge.x > 0) ? 0 : 1; }
void raster(ivec3 v, uint key, mat4 model, uint j) {
    vec4 c0 = Params.ViewProjection * vec4(rasterWorld(uint(v.x), model, j), 1.0);
    vec4 c1 = Params.ViewProjection * vec4(rasterWorld(uint(v.y), model, j), 1.0);
    vec4 c2 = Params.ViewProjection * vec4(rasterWorld(uint(v.z), model, j), 1.0);
    vec3 w = 1.0 / vec3(c0.w, c1.w, c2.w);
    vec3 depth = vec3(c0.z, c1.z, c2.z) * w;
    vec2 scale = Params.Extent * 128.0;
    ivec2 a = ivec2(roundEven((c0.xy * w.x + 1.0) * scale));
    ivec2 b = ivec2(roundEven((c1.xy * w.y + 1.0) * scale));
    ivec2 c = ivec2(roundEven((c2.xy * w.z + 1.0) * scale));
    int area = orient(b-a, c-a);
    if (area == 0) return;
    int direction = sign(area);
    ivec2 lo = max(ivec2(0), (min(min(a,b),c) + 127) / 256);
    ivec2 hi = min(ivec2(Params.Extent)-1, (max(max(a,b),c) - 128) / 256);
    ivec2 e0 = (c-b)*direction, e1 = (a-c)*direction, e2 = (b-a)*direction;
    ivec3 cut = ivec3(bias(e0),bias(e1),bias(e2));
    ivec2 center = lo * 256 + 128;
    ivec3 start = ivec3(orient(e0,center-b),orient(e1,center-c),orient(e2,center-a));
    ivec3 stepX = -256 * ivec3(e0.y,e1.y,e2.y);
    ivec3 stepY =  256 * ivec3(e0.x,e1.x,e2.x);
    for (int y=lo.y; y<=hi.y; ++y) {
        ivec3 e = start;
        for (int x=lo.x; x<=hi.x; ++x) {
            if (all(greaterThanEqual(e, cut))) {
                vec3 lambda = vec3(e) / float(abs(area));
                float z = clamp(dot(depth, lambda), 0.0, 1.0);
                uint64_t record = (uint64_t(floatBitsToUint(z)) << 32) | uint64_t(key);
                atomicMax(PackedDepth[uint(y)*uint(Params.Extent.x) + uint(x)], record);
            }
            e += stepX;
        }
        start += stepY;
    }
}
void main() {
    uint local = gl_GlobalInvocationID.x;
    uint base = 5u * Params.Capacity;
    if (local >= RasterCommands[base + 4u]) return;
    uint i = RasterCommands[base + 8u + local];
    uint corners = RasterCommands[i*5u];
    if (corners == 0u || RasterCommands[i*5u+1u] != 0u) return;
    uvec4 row = drawAt(i);
    mat4 model = modelAt(row.x);
    uint j = rasterProgram(row.w);
    for (uint k=0u; k<corners; k+=3u) {
        ivec3 v = ivec3(vertexAt(row,k),vertexAt(row,k+1u),vertexAt(row,k+2u));
        raster(v, ((i+1u) << 8u) | (k/3u), model, j);
    }
}
)glsl";
    }
};

struct FEmitDepth
{
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_BUFFER_U64(PackedDepth)
        MAHO_SHADER_VALUE(std::uint32_t, Width)
        MAHO_RENDER_TARGET_BINDING_SLOTS()
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto VertexSource = R"glsl(#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_atomic_int64 : require
#include <Maho/Parameters.glsl>
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(2.0 * p - 1.0, 0.0, 1.0);
}
)glsl";
    static constexpr auto FragmentSource = R"glsl(#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_atomic_int64 : require
#include <Maho/Parameters.glsl>
layout(location=0) out uvec2 Id;
void main() {
    uvec2 p = uvec2(gl_FragCoord.xy);
    uint64_t record = PackedDepth[p.x + p.y*Params.Width];
    if (record == uint64_t(0)) discard;
    gl_FragDepth = uintBitsToFloat(uint(record >> 32));
    Id = uvec2(uint(record) >> 8u, uint(record) & 255u);
}
)glsl";
};

struct FClassify
{
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_UINT_TEXTURE_2D(Identifiers, NearestClamp)
        MAHO_READ_BUFFER(VisibleRows)
        MAHO_READ_BUFFER(Objects)
        MAHO_READ_BUFFER(RasterCommands)
        MAHO_READ_WRITE_BUFFER(Bins)
        MAHO_WRITE_BUFFER(TileBins)
        MAHO_SHADER_VALUE(FShaderFloat4, CameraNear)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
// At most 64 valid pixels in an 8 x 8 tile. The low seven bits count
// all fragments, the next seven count software fragments. Neither field
// can carry into the other, including an entirely software-rasterized tile.
shared uint histogram[256];
shared uint total;
void main() {
    uint lane = gl_LocalInvocationIndex;
    for (uint i = lane; i < 256u; i += 64u) histogram[i] = 0u;
    if (lane == 0u) total = 0u;
    barrier();
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (all(lessThan(p, textureSize(Identifiers, 0)))) {
        uint id = texelFetch(Identifiers, p, 0).x;
        if (id != 0u) {
            uint i = id - 1u;
            uint row = VisibleRows[i*4u+3u] & 0x3fffffffu;
            uint first = VisibleRows[i*4u] * 36u + 12u;
            vec3 pos = uintBitsToFloat(uvec3(Objects[first], Objects[first+1u], Objects[first+2u]));
            float d = length(pos - Params.CameraNear.xyz);
            uint depth = uint(clamp(floor(log2(max(d / Params.CameraNear.w, 1.0))), 0.0, 7.0));
            uint bin = depth * 32u + (row & 31u);
            uint sampleCounts = RasterCommands[5u*i+1u] == 0u ? 129u : 1u;
            atomicAdd(histogram[bin], sampleCounts);
            atomicAdd(total, sampleCounts);
        }
    }
    barrier();
    if (total == 0u) return;
    uint tile = gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x;
    uint count = gl_NumWorkGroups.x * gl_NumWorkGroups.y;
    if (lane == 0u) {
        atomicAdd(Bins[1026u], total & 127u);
        if (total >= 128u) atomicAdd(Bins[1027u], total >> 7u);
        TileBins[atomicAdd(Bins[1029u], 1u)] = tile;
    }
    // A distinct pair needs at least one pixel. TileBins reserves exactly
    // count + 2*pixelCount words, including partially covered edge tiles.
    for (uint i = lane; i < 256u; i += 64u) {
        uint packedCounts = histogram[i];
        if (packedCounts == 0u) continue;
        uint pixels = packedCounts & 127u, software = packedCounts >> 7u;
        uint routes = (pixels > software ? 1u : 0u) | (software > 0u ? 2u : 0u);
        if (atomicAdd(Bins[i*4u], pixels) == 0u) atomicAdd(Bins[1024u], 1u);
        atomicOr(Bins[i*4u + 1u], routes);
        uint dst = count + 2u * atomicAdd(Bins[1025u], 1u);
        TileBins[dst] = tile;
        TileBins[dst+1u] = i;
    }
}
)glsl";
};
} // namespace Maho::GPUDriven::VisibilityDetail
