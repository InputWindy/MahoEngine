"""Offline T37 Disc-cycle counterexample. Measures a synthetic raw visibility
estimate before any history filter. No scene, shader execution or GPU needed.
"""
from itertools import product
from math import sqrt
from statistics import mean


def ray(index):
    return (0x34712560 >> (4 * (index & 7))) & 7


def visibility(indices):
    # A centered blocker masks the two inner radii regardless of rotation.
    # Model binary ray hits only, without depth marching or layer correction.
    radii = [sqrt(((i >> 1) + .5) / 4) for i in indices]
    return sum(radius > .7 for radius in radii) / len(radii)


def main():
    if not __debug__:
        raise SystemExit("Enable Python assertions")
    reference = visibility(range(8))
    assert reference == .5
    cases = 0
    for seed, start, sector in product(range(4), range(16), range(8)):
        scramble = seed << 30
        samples, errors = [], []
        for step in range(8):
            frame = (start + step) & 15
            parity = ((scramble >> 31) ^ frame ^ sector) & 1
            sun_b = [ray(2 * slot + parity - sector) for slot in range(4)]
            group = (((scramble >> 31) ^ frame) & 1) | (
                (((scramble >> 30) ^ (frame >> 1)) & 1) << 1)
            pair = [ray(group), ray(group ^ 4)]
            assert pair[0] ^ pair[1] == 1 and set(pair) < set(sun_b)
            assert visibility(sun_b) == reference
            samples.extend(pair)
            errors.append(visibility(pair) - reference)
            cases += 1
        assert sorted(samples[:8]) == sorted(samples[8:]) == list(range(8))
        # A correct mean and zero lag-four difference can hide severe flicker.
        assert mean(errors) == 0
        assert errors[:4] == errors[4:] and errors[:2] != errors[2:4]
        rms = sqrt(mean(e * e for e in errors))
        peak_step = max(abs(a - b) for a, b in zip(errors, errors[1:]))
        assert rms == .5 and peak_step == 1
    print(f"T37 Disc-cycle: {cases} phase checks, synthetic period 4, "
          f"mean error 0, RMS {rms}, peak visibility step {peak_step}")


if __name__ == "__main__":
    main()
