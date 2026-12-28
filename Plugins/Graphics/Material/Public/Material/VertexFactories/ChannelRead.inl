// Copyright (c) 2026 Maho Engine contributors.
// Include inside a GLSL literal, after defining VF_CHANNEL_BUFFER,
// VFChannelStart() and VFChannelPresent(). See FVertexChannelDirectory.
R"glsl(
#define VF_CHANNEL_DIRECTORY
// Resolve a vertex to (layout, physical row) once for all semantics.
// Layout zero is reserved for unpainted ranges and needs no storage read.
uvec2 VFChannelRow(uint vertex) {
    if (!VFChannelPresent()) return uvec2(0);
    uint base = VFChannelStart();
    uint ranges = VF_CHANNEL_BUFFER[base];
    uint table = base + 2u;
    if (ranges == 0u) return uvec2(0);
    // A dense draw needs no search. For sparse ranges, each iteration
    // performs one fetch, with both lanes of the update selected together.
    uint lo = 0u, hi = ranges;
    if (ranges > 1u) {
        if (vertex < VF_CHANNEL_BUFFER[table] || vertex >= VF_CHANNEL_BUFFER[table + ranges*4u - 3u])
            return uvec2(0);
        while (hi - lo > 1u) {
            uint m = (lo + hi) >> 1u;
            bool before = vertex < VF_CHANNEL_BUFFER[table + m*4u];
            lo = before ? lo : m;
            hi = before ? m : hi;
        }
    }
    uint r = table + lo * 4u;
    uint first = VF_CHANNEL_BUFFER[r];
    if (vertex < first || vertex >= VF_CHANNEL_BUFFER[r+1u]) return uvec2(0);
    uint layoutStart = table + ranges*4u + VF_CHANNEL_BUFFER[r + 3u];
    uint data = base + VF_CHANNEL_BUFFER[base + 1u] + VF_CHANNEL_BUFFER[r + 2u];
    return uvec2(layoutStart, data + (vertex - first) * VF_CHANNEL_BUFFER[layoutStart]);
}
vec4 VFReadChannel(uvec2 row, uint key, vec4 missing) {
    if (row.x == 0u) return missing;
    uint count = VF_CHANNEL_BUFFER[row.x + 1u];
    uint field = row.x + 2u;
    // Layouts always have at least one field. Compare one/two literal keys
    // directly. Larger layouts share the exact same decoding tail.
    if (count <= 2u) {
        if (VF_CHANNEL_BUFFER[field] != key) {
            if (count != 2u) return missing;
            field += 2u;
            if (VF_CHANNEL_BUFFER[field] != key) return missing;
        }
    } else {
        uint lo = 0u, hi = count;
        while (hi - lo > 1u) {
            uint m = (lo + hi) >> 1u;
            bool before = key < VF_CHANNEL_BUFFER[field + m*2u];
            lo = before ? lo : m;
            hi = before ? m : hi;
        }
        field += lo*2u;
        if (VF_CHANNEL_BUFFER[field] != key) return missing;
    }
    uint code = VF_CHANNEL_BUFFER[field + 1u], formatId = code & 7u;
    uint index = row.y + (code >> 3u);
    uint x = VF_CHANNEL_BUFFER[index];
    if (formatId == 0u) return vec4(unpackHalf2x16(x),0,0);
    if (formatId == 2u) return unpackUnorm4x8(x);
    uint y = VF_CHANNEL_BUFFER[index + 1u];
    if (formatId == 1u) return vec4(uintBitsToFloat(uvec2(x,y)),0,0);
    if (formatId == 3u) return vec4(unpackHalf2x16(x), unpackHalf2x16(y));
    return uintBitsToFloat(uvec4(x,y,VF_CHANNEL_BUFFER[index+2u],VF_CHANNEL_BUFFER[index+3u]));
}
vec2 VFReadUV(uvec2 row, uint channel, vec2 uv0) {
    if (channel == 0u) return uv0;
    return channel < 0x40000000u ? VFReadChannel(row, channel, vec4(0)).xy : vec2(0);
}
vec4 VFReadColor(uvec2 row, uint channel) {
    return channel < 0x40000000u ? VFReadChannel(row, channel | 0x40000000u, vec4(1)) : vec4(1);
}
vec4 VFReadData(uvec2 row, uint channel) {
    return channel < 0x40000000u ? VFReadChannel(row, channel | 0x80000000u, vec4(0)) : vec4(0);
}
#undef VF_CHANNEL_BUFFER
)glsl"
