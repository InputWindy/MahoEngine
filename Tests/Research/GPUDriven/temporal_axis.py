"""Offline horizon AO reference and counterexamples. No GPU or scene needed."""
from collections import Counter
from itertools import product
import math


# Only the signs of accepted view jitter matter. Zero selects a fallback.
PHASES = ((-1, -1), (1, 1), (1, -1), (-1, 1))
ALL = Counter(product(range(8), range(4)))
VALID = (True, True, True)  # history, graph, projection


def directions(x, y, phase, checks=VALID, phases=4):
    u, v = phase
    if phases == 1 or not all(checks) or not u:
        return range(8)
    parity = (x ^ y ^ (u < 0)) & 1
    if phases == 2 or not v:
        return range(parity, 8, 2)
    axis = parity + 2 * ((y ^ (x >> 1) ^ (v < 0)) & 1)
    return (axis, axis + 4)


def coverage(frames):
    # Count indices, not distinct texels. Small projected radii can round
    # several taps to the same address, and noise rotates each pixel's basis.
    return Counter((i, r) for frame in frames for i in frame for r in range(4))


def check_coverage():
    for x, y in product(range(8), repeat=2):
        frames = [directions(x, y, phase) for phase in PHASES]
        assert all(len(frame) == 2 and frame[1] == frame[0] + 4 for frame in frames)
        assert coverage(frames) == ALL
        assert coverage([directions(x, y, (1, 0)), directions(x, y, (-1, 0))]) == ALL
        assert coverage([directions(x, y, (0, 1))]) == ALL
        for phase in PHASES:
            assert coverage([directions(x, y, phase, phases=1)]) == ALL
            assert directions(x, y, phase, phases=2) == directions(x, y, (phase[0], 0))
            for checks in product((False, True), repeat=3):
                if checks != VALID:
                    assert coverage([directions(x, y, phase, checks)]) == ALL
            if x % 2 == y % 2 == 0:
                block = [directions(x+a, y+b, phase) for a, b in product(range(2), repeat=2)]
                assert coverage(block) == ALL
    print("64 pixels, 4 signs, 16 aligned 2x2 blocks, reset and axis fallbacks OK")


def resolve(indices, deltas, strength=2.0):
    """CPU reference after unprojection, unit AO radius and normal (0,0,1).

    Missing taps represent rejected depths/coordinates. Integration uses
    explicit radial order and averages over the actual number of directions.
    """
    blocked = mx = my = 0.0
    for i in indices:
        peak = tx = ty = 0.0
        for r in range(4):
            x, y, z = deltas.get((i, r), (0., 0., 0.))
            d2 = x*x + y*y + z*z
            if not 1.e-12 < d2 < 1.0:
                continue
            length = math.sqrt(d2)
            score = max(0., z / length - .08) * (1. - d2)
            if score > peak:
                peak, tx, ty = score, x / length, y / length
        blocked += peak
        mx += tx * peak
        my += ty * peak
    if not blocked:
        return 1., (0., 0., 1.)
    visibility = 2. ** (-strength * blocked / len(indices))
    scale = (visibility - 1.) / blocked
    bent = (mx * scale, my * scale, max(visibility, .001) * 2./3.)
    magnitude = math.hypot(*bent)
    return visibility, tuple(t / magnitude for t in bent)


def check_reference():
    full = range(8)
    phases = [directions(0, 0, p) for p in PHASES]
    rejected = {(0, 0): (0., 0., 1.e-7), (0, 1): (0., 0., -.5), (0, 2): (0., 0., 1.)}
    assert resolve(full, rejected) == (1., (0., 0., 1.))
    # At distance 0.5 with normal dot 0.8, each horizon contributes 0.54.
    uniform = {(i, 0): (.3 * math.cos(i*math.pi/4), .3 * math.sin(i*math.pi/4), .4)
               for i in full}
    for indices in [full, *phases, directions(0, 0, (1, 0))]:
        visible, bent = resolve(indices, uniform)
        assert math.isclose(visible, 2. ** (-2. * .54))
        assert math.dist(bent, (0., 0., 1.)) < 1.e-12
    single = {(0, 0): (.3, 0., .4)}
    reference, bent = resolve(full, single)
    assert math.isclose(reference, 2. ** (-2. * .54 / 8))
    assert bent[0] < 0 and bent[2] > 0 and math.isclose(math.hypot(*bent), 1.)
    # The first equal peak wins, including its moment.
    assert resolve(full, {**single, (0, 3): (-.3, 0., .4)}) == (reference, bent)
    samples = [resolve(frame, single)[0] for frame in phases]
    mean = sum(samples) / 4
    assert math.isclose(math.prod(samples)**.25, reference)
    assert mean > reference
    print(f"Single blocker: full={reference:.6f}, mean of four visibilities={mean:.6f}")


def check_counterexamples():
    repeated = [directions(0, 0, PHASES[0])] * 4
    moving = [directions(0, y, p) for y, p in enumerate(PHASES)]
    unaligned = [directions(1+a, b, PHASES[0]) for a, b in product(range(2), repeat=2)]
    # A tracked surface moving one pixel vertically per frame sees axes 3,3,2,2.
    # This index example ignores the additional per-pixel rotation and TAA.
    assert [frame[0] for frame in moving] == [3, 3, 2, 2]
    assert [len(coverage(group)) for group in (repeated, moving, unaligned)] == [8, 16, 16]
    print("Distinct indices / 32: repeated sign 8, vertical motion 16, odd-x block 16")


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Enable Python assertions")
    check_coverage()
    check_reference()
    check_counterexamples()
