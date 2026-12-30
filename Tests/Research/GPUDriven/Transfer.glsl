#version 460
// T36/T40: a flat point carrying three RGBA16F outputs and one integer pair.
// Compile both stages with the same TRANSFER. These bindings are test-only.
#if !defined(TRANSFER) || TRANSFER < 0 || TRANSFER > 3
#error Choose 0 (FP32), 1 (compact), 2 (toward zero) or 3 (late conversion)
#endif

uvec2 packPoint(vec4 v) {
#if TRANSFER == 2
    // Only pre-quantize finite values in binary16 range. Subnormals lie
    // on a fixed grid. Restore the sign bit even when a value becomes zero.
    vec4 a = abs(v);
    uvec4 bits = floatBitsToUint(v);
    vec4 normal = uintBitsToFloat(bits & uvec4(0xffffe000u));
    const float minNormal = 1.0 / 16384.0;
    const float steps = 16777216.0;
    vec4 tiny = floor(min(a, minNormal) * steps) / steps;
    tiny = uintBitsToFloat(floatBitsToUint(tiny) | (bits & uvec4(0x80000000u)));
    vec4 rounded = mix(normal, tiny, lessThan(a, vec4(minNormal)));
    v = mix(v, rounded, lessThanEqual(a, vec4(65504.0)));
#endif
    return uvec2(packHalf2x16(v.xy), packHalf2x16(v.zw));
}
vec4 unpackPoint(uvec2 v) {
    return vec4(unpackHalf2x16(v.x), unpackHalf2x16(v.y));
}

#ifdef POINT_VERTEX
#define LINK out
layout(location=0) in vec4 Position;
layout(location=1) in vec4 Evaluated[3];
layout(location=4) in uvec2 Surface;
#else
#define LINK in
layout(location=0) out vec4 Targets[3];
layout(location=3) out uvec2 SurfaceOut;
#endif
#if TRANSFER == 1 || TRANSFER == 2
layout(location=0) flat LINK uvec2 Values[3];
#else
layout(location=0) flat LINK vec4 Values[3];
#endif
layout(location=3) flat LINK uvec2 Encoded;

void main() {
#ifdef POINT_VERTEX
    gl_Position = Position;
    gl_PointSize = 1.0;
    Encoded = Surface;
    for (int i = 0; i < 3; ++i) {
#if TRANSFER == 1 || TRANSFER == 2
        Values[i] = packPoint(Evaluated[i]);
#else
        Values[i] = Evaluated[i];
#endif
    }
#else
    SurfaceOut = Encoded;
    for (int i = 0; i < 3; ++i) {
#if TRANSFER == 1 || TRANSFER == 2
        Targets[i] = unpackPoint(Values[i]);
#elif TRANSFER == 3
        Targets[i] = unpackPoint(packPoint(Values[i]));
#else
        Targets[i] = Values[i];
#endif
    }
#endif
}
