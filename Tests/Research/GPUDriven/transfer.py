"""Check T40 pre-quantization against adjacent binary16 values, without a GPU."""
from math import copysign, floor, inf, isnan, nan
from struct import Struct

U32, F32, U16, F16 = map(Struct, ("<I", "<f", "<H", "<e"))


def bits(value):
    return U32.unpack(F32.pack(value))[0]


def single(value):
    return F32.unpack(U32.pack(value))[0]


def toward_zero(value):
    # Model the shader before packHalf2x16. The attachment conversion and
    # device-specific treatment of denormals are outside this model.
    a = abs(value)
    if not a <= 65504.0:
        return value
    if a < 2.0 ** -14:
        return copysign(floor(a * 2**24) / 2**24, value)
    return single(bits(value) & 0xffffe000)


def check():
    # Enumerate every finite magnitude. For each adjacent pair, check the
    # two immediate float32 neighbours and the midpoint, with both signs.
    half = [F16.unpack(U16.pack(i))[0] for i in range(0x7c00)]
    count = 0
    for i, low in enumerate(half):
        samples = [low]
        if low < half[-1]:
            high = half[i+1]
            samples.extend((single(bits(low)+1), single(bits(high)-1), (low+high)/2))
        for value in samples:
            for sign in (1, -1):
                out = toward_zero(value * sign)
                assert bits(out) == bits(sign * low)
                assert U16.unpack(F16.pack(out))[0] == (i | (0x8000 if sign < 0 else 0))
                count += 1
    assert count == 253946
    for value in (single(bits(65504.)+1), 1.e10, inf):
        for sign in (1, -1):
            assert toward_zero(value * sign) == value * sign
    assert isnan(toward_zero(nan))
    # Round-to-nearest can select the other neighbour.
    v = 1.0 + 3.0 / 4096
    assert toward_zero(v) == 1.0 and F16.unpack(F16.pack(v))[0] == 1.0 + 1.0 / 1024
    print(f"T40: {count} finite probes, overflow and non-finite bypass OK")


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Enable Python assertions")
    check()
