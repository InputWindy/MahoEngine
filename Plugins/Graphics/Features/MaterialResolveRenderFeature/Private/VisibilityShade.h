// Adapted from Maho2 GPUDriven (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.

#pragma once

#include "VisibilityShaders.h"

namespace Maho::GPUDriven::VisibilityDetail
{
// Maho2 VgClosedLoop shade binning. Index by the material table row, not
// its folded display bucket. Compact pixels retain their integer addresses.
// All passes operate on the merged hardware + software visibility texture.
struct FShadeReset
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_WRITE_BUFFER(Bins)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i < 12u) Bins[i] = 0u;
    if (i < Params.Capacity)
        for (uint j=0u; j<8u; ++j) Bins[12u+i*8u+j] = 0u;
}
)glsl";
};

struct FShadeCount
{
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_UINT_TEXTURE_2D(Identifiers, NearestClamp)
        MAHO_READ_BUFFER(VisibleRows)
        MAHO_READ_WRITE_BUFFER(Bins)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    ivec2 first = ivec2(gl_GlobalInvocationID.xy) * 2;
    ivec2 size = textureSize(Identifiers, 0);
    uvec4 rows = uvec4(Params.Capacity);
    for (int j=0; j<4; ++j) {
        ivec2 p = first + ivec2(j & 1, j >> 1);
        if (any(greaterThanEqual(p, size))) continue;
        uint id = texelFetch(Identifiers, p, 0).x;
        if (id != 0u) rows[j] = VisibleRows[(id-1u)*4u+3u];
    }
    if (all(equal(rows, rows.xxxx))) {
        if (rows.x >= Params.Capacity) return;
        uint base = 12u + rows.x*8u;
        atomicAdd(Bins[base], 4u);
        atomicAdd(Bins[base+5u], 1u);
        atomicAdd(Bins[6], 1u);
        atomicAdd(Bins[4], 4u);
    } else {
        uint loose = 0u;
        for (int j=0; j<4; ++j) {
            if (rows[j] >= Params.Capacity) continue;
            uint base = 12u + rows[j]*8u;
            atomicAdd(Bins[base], 1u);
            atomicAdd(Bins[base+6u], 1u);
            ++loose;
        }
        atomicAdd(Bins[7], loose);
        atomicAdd(Bins[4], loose);
    }
}
)glsl";
};

struct FShadeReserve
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_WRITE_BUFFER(Bins)
        MAHO_WRITE_BUFFER(Arguments)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(std::uint32_t, MaxX)
    MAHO_END_SHADER_PARAMETERS()
    // A single workgroup scans consecutive chunks, preserving exclusive
    // ranges even across runs of holes in a sparse material table.
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
shared uint prefix[64];
void main() {
    uint lane = gl_LocalInvocationIndex, start = 0u;
    for (uint first=0u; first<Params.Capacity; first+=64u) {
        uint i = first + lane, base = 12u + i*8u;
        uint n = (i < Params.Capacity) ? Bins[base] : 0u;
        prefix[lane] = n;
        barrier();
        for (uint d=1u; d<64u; d*=2u) {
            uint add = lane >= d ? prefix[lane-d] : 0u;
            barrier();
            prefix[lane] += add;
            barrier();
        }
        if (i < Params.Capacity) {
            uint end = start + prefix[lane];
            Bins[base+2u] = end-n;
            Bins[base+3u] = end;
            Bins[base+4u] = end-n;
            if (n > 0u) atomicAdd(Bins[1], 1u);
            uint arg = 5u+i*4u;
            uint groups = (n+63u)/64u;
            uint rows = groups > 0u ? 1u + (groups-1u)/Params.MaxX : 1u;
            Arguments[arg] = (groups+rows-1u)/rows;
            Arguments[arg+1u] = rows;
            Arguments[arg+2u] = 1u;
            Arguments[arg+3u] = 0u;
        }
        start += prefix[63];
        barrier();
    }
    if (lane == 0u) Bins[0] = start;
}
)glsl";
};

struct FShadeScatter
{
    static constexpr FShaderGroupSize GroupSize{8, 8, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_SAMPLED_UINT_TEXTURE_2D(Identifiers, NearestClamp)
        MAHO_READ_BUFFER(VisibleRows)
        MAHO_READ_WRITE_BUFFER(Bins)
        MAHO_WRITE_BUFFER(Pixels)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    ivec2 size = textureSize(Identifiers, 0);
    if (any(greaterThanEqual(p, size))) return;
    uint id = texelFetch(Identifiers, p, 0).x;
    if (id == 0u) return;
    uint row = VisibleRows[(id-1u)*4u+3u];
    if (row >= Params.Capacity) return;
    uint base = 12u + row * 8u;
    uint dst = atomicAdd(Bins[base+4u], 1u);
    if (dst >= Bins[base+3u]) return;
    Pixels[dst] = uint(p.y)*uint(size.x) + uint(p.x);
    atomicAdd(Bins[base+1u], 1u);
    atomicAdd(Bins[3], 1u);
}
)glsl";
};

struct FShadeValidate
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_WRITE_BUFFER(Bins)
        MAHO_READ_WRITE_BUFFER(Arguments)
        MAHO_READ_BUFFER(TileStats)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(std::uint32_t, MaxX)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
shared uint failed;
shared uint mismatches;
shared uint occupied;
void main() {
    uint lane = gl_LocalInvocationIndex;
    if (lane == 0u) {
        failed = 0u;
        mismatches = 0u;
        occupied = 0u;
    }
    barrier();
    for (uint i=lane; i<Params.Capacity; i+=64u) {
        uint base = 12u + i*8u;
        uint n = Bins[base], start = Bins[base+2u], end = Bins[base+3u];
        uint prev = i == 0u ? 0u : Bins[base-5u];
        if (n != Bins[base+1u] || start != prev || end != start+n || Bins[base+4u] != end
            || n != 4u*Bins[base+5u]+Bins[base+6u]) atomicAdd(failed, 1u);
        uint groups = (n+63u)/64u;
        uint rows = groups > 0u ? 1u + (groups-1u)/Params.MaxX : 1u;
        uint arg = 5u+i*4u;
        if (Arguments[arg] != (groups+rows-1u)/rows || Arguments[arg+1u] != rows
            || Arguments[arg+2u] != 1u) atomicAdd(mismatches, 1u);
        if (n != 0u) atomicAdd(occupied, 1u);
    }
    barrier();
    if (lane == 0u) {
        uint n = Bins[0];
        if (Bins[1] != occupied || n != Bins[3] || n != Bins[4] || n != TileStats[1026]
            || n != Bins[6]*4u + Bins[7] || n != Bins[7u + 8u*Params.Capacity]) ++failed;
        Bins[2] = failed;
        Bins[5] = mismatches;
        uint rows = occupied > 0u ? 1u + (occupied-1u)/Params.MaxX : 1u;
        Bins[8] = (occupied+rows-1u)/rows;
        Bins[9] = rows;
        Bins[10] = 1u;
        Bins[11] = 0u;
        Arguments[0] = 6u;
        Arguments[1] = (failed | mismatches) == 0u ? n : 0u;
        Arguments[2] = 0u;
        Arguments[3] = 0u;
        Arguments[4] = 0u;
    }
}
)glsl";
};
} // namespace Maho::GPUDriven::VisibilityDetail
