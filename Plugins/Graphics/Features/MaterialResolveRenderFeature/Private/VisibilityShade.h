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
        MAHO_WRITE_BUFFER(Arguments)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(std::uint32_t, Programs)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i < 12u) Bins[i] = 0u;
    if (i < Params.Capacity) {
        for (uint j=0u; j<8u; ++j) Bins[12u+i*8u+j] = 0u;
        // Unregistered physical slots remain valid zero-work dispatches.
        uint arg = Params.Programs*5u+i*4u;
        Arguments[arg] = 0u;
        Arguments[arg+1u] = 1u;
        Arguments[arg+2u] = 1u;
        Arguments[arg+3u] = 0u;
    }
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
        if (id != 0u) rows[j] = VisibleRows[(id-1u)*4u+3u] & 0x3fffffffu;
    }
    if (all(equal(rows, rows.xxxx))) {
        if (rows.x >= Params.Capacity) return;
        uint base = 12u + rows.x*8u;
        atomicAdd(Bins[base], 4u);
        atomicAdd(Bins[base+5u], 1u);
    } else {
        for (int j=0; j<4; ++j) {
            if (rows[j] >= Params.Capacity) continue;
            uint base = 12u + rows[j]*8u;
            atomicAdd(Bins[base], 1u);
            atomicAdd(Bins[base+6u], 1u);
        }
    }
}
)glsl";
};

struct FShadeReserve
{
    static constexpr FShaderGroupSize GroupSize{64, 1, 1};
    MAHO_BEGIN_SHADER_PARAMETERS(FParameters)
        MAHO_READ_WRITE_BUFFER(Bins)
        MAHO_READ_WRITE_BUFFER(Arguments)
        MAHO_READ_BUFFER(SelectionRows)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(std::uint32_t, MaxX)
        MAHO_SHADER_VALUE(std::uint32_t, OrderOffset)
        MAHO_SHADER_VALUE(std::uint32_t, Programs)
    MAHO_END_SHADER_PARAMETERS()
    // The scan is over program order. All externally visible row indices
    // remain physical slots, including the individual dispatch records.
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
shared uint prefix[64];
void main() {
    uint lane = gl_LocalInvocationIndex, start = 0u;
    for (uint first=0u; first<Params.Capacity; first+=64u) {
        uint rank = first + lane;
        uint i = rank;
        if (Params.OrderOffset != 0u && rank < Params.Capacity)
            i = SelectionRows[Params.OrderOffset+rank];
        uint base = 12u + i*8u;
        uint n = (rank < Params.Capacity) ? Bins[base] : 0u;
        prefix[lane] = n;
        barrier();
        for (uint d=1u; d<64u; d*=2u) {
            uint add = lane >= d ? prefix[lane-d] : 0u;
            barrier();
            prefix[lane] += add;
            barrier();
        }
        if (rank < Params.Capacity) {
            uint end = start + prefix[lane];
            Bins[base+2u] = end-n;
            Bins[base+3u] = end;
            Bins[base+4u] = end-n;
            // Reduce diagnostics once per occupied row instead of contending
            // on a single device counter for every pixel.
            if (n > 0u) {
                atomicAdd(Bins[1], 1u);
                atomicAdd(Bins[4], n);
                atomicAdd(Bins[6], Bins[base+5u]);
                atomicAdd(Bins[7], Bins[base+6u]);
            }
            uint arg = Params.Programs*5u+i*4u;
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
    ivec2 first = ivec2(gl_GlobalInvocationID.xy) * 2;
    ivec2 size = textureSize(Identifiers, 0);
    uvec4 rows = uvec4(Params.Capacity);
    for (int j=0; j<4; ++j) {
        ivec2 p = first + ivec2(j & 1, j >> 1);
        if (any(greaterThanEqual(p, size))) continue;
        uint id = texelFetch(Identifiers, p, 0).x;
        if (id != 0u) rows[j] = VisibleRows[(id-1u)*4u+3u] & 0x3fffffffu;
    }
    uint width = uint(size.x);
    uint origin = uint(first.y)*width + uint(first.x);
    uvec4 addr = origin + uvec4(0u, 1u, width, width+1u);
    if (all(equal(rows, rows.xxxx))) {
        if (rows.x >= Params.Capacity) return;
        uint base = 12u + rows.x*8u;
        uint dst = atomicAdd(Bins[base+4u], 4u);
        if (dst+3u >= Bins[base+3u]) return;
        for (int j=0; j<4; ++j) Pixels[dst+uint(j)] = addr[j];
        atomicAdd(Bins[base+1u], 4u);
    } else {
        for (int j=0; j<4; ++j) {
            if (rows[j] >= Params.Capacity) continue;
            uint base = 12u + rows[j]*8u;
            uint dst = atomicAdd(Bins[base+4u], 1u);
            if (dst >= Bins[base+3u]) continue;
            Pixels[dst] = addr[j];
            atomicAdd(Bins[base+1u], 1u);
        }
    }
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
        MAHO_READ_BUFFER(SelectionRows)
        MAHO_SHADER_VALUE(std::uint32_t, Capacity)
        MAHO_SHADER_VALUE(std::uint32_t, MaxX)
        MAHO_SHADER_VALUE(std::uint32_t, OrderOffset)
        MAHO_SHADER_VALUE(std::uint32_t, Programs)
    MAHO_END_SHADER_PARAMETERS()
    static constexpr auto Source = R"glsl(#version 460
#include <Maho/Parameters.glsl>
shared uint failed;
shared uint mismatches;
shared uint occupied;
shared uint scattered;
uint slotAt(uint rank) {
    return Params.OrderOffset == 0u ? rank : SelectionRows[Params.OrderOffset+rank];
}
void main() {
    uint lane = gl_LocalInvocationIndex;
    if (lane == 0u) {
        failed = 0u;
        mismatches = 0u;
        occupied = 0u;
        scattered = 0u;
    }
    barrier();
    for (uint rank=lane; rank<Params.Capacity; rank+=64u) {
        uint i = slotAt(rank);
        uint base = 12u + i*8u;
        uint n = Bins[base], start = Bins[base+2u], end = Bins[base+3u];
        uint prev = rank == 0u ? 0u : Bins[15u+slotAt(rank-1u)*8u];
        if (n != Bins[base+1u] || start != prev || end != start+n || Bins[base+4u] != end
            || n != 4u*Bins[base+5u]+Bins[base+6u]) atomicAdd(failed, 1u);
        uint groups = (n+63u)/64u;
        uint rows = groups > 0u ? 1u + (groups-1u)/Params.MaxX : 1u;
        uint arg = Params.Programs*5u+i*4u;
        if (Arguments[arg] != (groups+rows-1u)/rows || Arguments[arg+1u] != rows
            || Arguments[arg+2u] != 1u) atomicAdd(mismatches, 1u);
        if (n != 0u) {
            atomicAdd(occupied, 1u);
            atomicAdd(scattered, Bins[base+1u]);
        }
    }
    barrier();
    if (lane == 0u) {
        uint n = Bins[0];
        Bins[3] = scattered;
        if (Bins[1] != occupied || n != scattered || n != Bins[4] || n != TileStats[1026]
            || n != Bins[6]*4u + Bins[7] || n != Bins[15u + 8u*slotAt(Params.Capacity-1u)]) ++failed;
        Bins[2] = failed;
        Bins[5] = mismatches;
        uint rows = occupied > 0u ? 1u + (occupied-1u)/Params.MaxX : 1u;
        Bins[8] = (occupied+rows-1u)/rows;
        Bins[9] = rows;
        Bins[10] = 1u;
        Bins[11] = 0u;
    }
    barrier();
    // The contiguous range of a program is the union of its variable-size
    // material ranges. Draw just those indices, never a viewport per PSO.
    for (uint program=lane; program<Params.Programs; program+=64u) {
        uint first = 0u, last = Params.Capacity-1u;
        if (Params.OrderOffset != 0u) {
            uint b = Params.OrderOffset+Params.Capacity+program;
            first = SelectionRows[b];
            last = SelectionRows[b+1u]-1u;
        }
        uint start = Bins[14u+slotAt(first)*8u];
        uint end = Bins[15u+slotAt(last)*8u];
        uint a = program*5u;
        Arguments[a] = (failed | mismatches) == 0u ? end-start : 0u;
        Arguments[a+1u] = 1u;
        Arguments[a+2u] = start;
        Arguments[a+3u] = 0u;
        Arguments[a+4u] = 0u;
    }
}
)glsl";
};
} // namespace Maho::GPUDriven::VisibilityDetail
