"""CPU model of the private compact task invariants, including tiny/odd extents and sparse rows."""
from collections import Counter
from itertools import product
from random import Random
R=Random(31)
def test(w,h,kind,phase,pattern):
    assert w*h<=1<<23
    rows=[0,1,1,27,255,256,507]
    def sample(x,y):
        if pattern==0:return 0,0
        if pattern==1:return 1,0
        if pattern==2:return 4+(x//4+y//7)%3,(x//3)^y
        if pattern==3:return 1+((x^y)&1),33
        return R.randrange(len(rows)),R.randrange(2)
    screen=[sample(x,y) for y in range(h) for x in range(w)]
    dx,dy=((phase&1,phase>>1) if kind=='phase' else (0,0))
    wanted={i for i,k in enumerate(screen) if k[0]}
    got=set()
    counts=Counter()
    tasks=[]
    for j in range((h+dy+1)//2):
        for i in range((w+dx+1)//2):
            x,y=i*2-dx,j*2-dy
            idx=[(y+b)*w+x+a for b in range(2) for a in range(2) if 0<=x+a<w and 0<=y+b<h]
            ok=(kind!='off' and (kind!='refresh' or (i%2+2*(j%2))!=phase) and
                (kind!='adaptive' or R.randrange(2)) and len(idx)==4 and
                screen[idx[0]][0] and all(screen[t]==screen[idx[0]] for t in idx))
            if ok:
                tasks.append(idx[0]|1<<23)
                counts[rows[screen[idx[0]][0]]]+=513
            else:
                for t in idx:
                    if screen[t][0]:
                        tasks.append(t)
                        counts[rows[screen[t][0]]]+=1
    blocks=sum(1 for t in tasks if t>=1<<23)
    assert len(tasks)+3*blocks==len(wanted)
    assert sum(counts.values())==len(tasks)+512*blocks
    for t in tasks:
        a=t&0x7fffff
        group=[a,a+1,a+w,a+w+1] if t>>23 else [a]
        assert all(p not in got and screen[p]==screen[a] for p in group)
        got.update(group)
    assert got==wanted
    return len(tasks),blocks,len(wanted)
def main():
    tests=[test(w,h,kind,phase,pattern)
        for w,h in ((1,1),(1,2),(2,1),(2,2),(3,7),(7,4),(16,16),(15,17),(17,16),(31,33),(64,29))
        for kind in ('off','wide','refresh','phase','adaptive')
        for phase in range(4) for pattern in range(5)]
    for k in range(257):
        for n in range((256-k)//4+1):
            word=513*n+k
            assert word&511==n+k and word>>9==n
    for m in (3840*2160-1,(1<<23)-1):
        assert (m|1<<23)&0x7fffff==m and (m|1<<23)<1<<24
    result=dict(model='CPU compact coverage',cases=len(tests),tasks=sum(t[0] for t in tests),
                blocks=sum(t[1] for t in tests),covered=sum(t[2] for t in tests))
    assert result['cases']==1100
    print(result)


ROW_MASK = (1 << 30) - 1
MIXED = 1 << 30
UNIFORM = 1 << 31
WIDE = 1 << 23


def encode_rows(keys, table, guide):
    """T33 GUIDE packs exactly one word per aligned 2x2 cell."""
    ids = tuple(draw for draw, _ in keys)
    if not any(ids):
        return 0
    if ids[0] and len(set(ids)) == 1:
        approved = guide and len({tri for _, tri in keys}) == 1
        return UNIFORM | (int(approved) << 30) | (table[ids[0]] & ROW_MASK)
    word = MIXED
    for j, draw in enumerate(ids):
        row = table[draw] & ROW_MASK if draw else 127
        if draw and row >= 127:
            return 1
        word |= row << (7 * j)
    return word


def decode_rows(word, keys, table, cap):
    """COUNT and SCATTER both use the encoded word and the original snapshot."""
    if word & UNIFORM:
        return (word & ROW_MASK,) * 4, bool(word & MIXED)
    if word & MIXED:
        rows = [(word >> k) & 127 for k in (0, 7, 14, 21)]
        return tuple(cap if r == 127 else r for r in rows), False
    if word == 0:
        return (cap,) * 4, False
    assert word == 1
    return tuple(table[d] & ROW_MASK if d else cap for d, _ in keys), False


def packed_cells():
    # These ten keys include a primitive-only difference, two draws sharing
    # row zero, high draw flags, the hole sentinel and both atomic paths.
    table = (0, 0xc0000000, 0x40000000, 0x8000007e, 127, 128, 255, 256, 0xffffffff)
    choices = [(i, 0) for i in range(len(table))] + [(1, 0xffffffff)]
    for keys in product(choices, repeat=4):
        yield keys, table, 257, 4, 2, 2

    # Include the final partial block and a padded lane beyond the viewport.
    # The large capacity tests the codec only, without allocating a table.
    for w, h in ((1, 1), (1, 7), (5, 1), (3, 3), (17, 18), (3840, 2160), (4096, 2048)):
        for x, y in (((w - 1) & ~1, (h - 1) & ~1), (2 * ((w+1)//2), 0)):
            for cap in (1, 126, 127, 128, 255, 256, 257, ROW_MASK + 1):
                for key in choices:
                    keys = tuple(key if x+(j&1) < w and y+(j>>1) < h else (0, 0)
                                 for j in range(4))
                    yield keys, table, cap, w, x, y


def packed_coverage():
    modes = Counter()
    checks = invalid = 0
    for keys, table, cap, width, x, y in packed_cells():
        # Reference tasks use the full visibility keys without any encoding.
        raw = tuple((table[d] & ROW_MASK) if d else cap for d, _ in keys)
        present = sum(d != 0 for d, _ in keys)
        bad = any(d and raw[j] >= cap for j, (d, _) in enumerate(keys))
        origin = y*width + x
        quadrant = (x//2 % 2) + 2*(y//2 % 2)
        for guide in (False, True):
            word = encode_rows(keys, table, guide)
            rows, eligible = decode_rows(word, keys, table, cap)
            assert 0 <= word < 1 << 32 and rows == raw
            uniform_draw = present == 4 and len({k[0] for k in keys}) == 1
            if not present:
                assert word == 0
                modes["empty"] += 1
            elif uniform_draw:
                assert word & UNIFORM
                modes["uniform"] += 1
            elif any(d and raw[j] >= 127 for j, (d, _) in enumerate(keys)):
                assert word == 1
                modes["fallback"] += 1
            else:
                assert word >> 28 == 4
                modes["mixed"] += 1
            for rate in (0, *range(4, 12)):
                scheduled = bool(rate & 8 or (rate & 4 and rate & 3 != quadrant))
                wide = scheduled and eligible
                permitted = rate >= 8 or (4 <= rate < 8 and rate-4 != quadrant)
                expected = permitted and guide and present == 4 and len(set(keys)) == 1
                assert wide == expected
                if wide:
                    emitted = [(rows[0], origin | WIDE)] if rows[0] < cap else []
                else:
                    emitted = [(row, origin + (j&1) + (j>>1)*width)
                               for j, row in enumerate(rows) if row < cap]
                reference = []
                for j, (draw, _) in enumerate(keys):
                    if draw and raw[j] < cap and (not expected or j == 0):
                        address = (y+j//2)*width + x+j%2
                        reference.append((raw[j], address | (WIDE if expected else 0)))
                assert emitted == reference
                covered = sum(4 if index & WIDE else 1 for _, index in emitted)
                assert (covered != present) == bad
                invalid += int(bad)
                checks += 1
    assert all(modes[k] for k in ("empty", "uniform", "mixed", "fallback"))
    assert 0 < invalid < checks
    print(dict(model="T33 packed rows", cells=dict(modes), checks=checks,
               expected_rejections=invalid))


def sampling():
    # Check T30 horizon and penumbra index coverage over two opposite phases.
    for parity in range(2):
        ao, taps = [], []
        for sign in (0, 1):
            offset = parity ^ sign
            ao.append(set(range(offset, 8, 2)))
            taps.append({0, 1} | {t * 2 - 2 + offset for t in range(2, 7)})
        assert ao[0] | ao[1] == set(range(8)) and not ao[0] & ao[1]
        assert taps[0] | taps[1] == set(range(12)) and taps[0] & taps[1] == {0, 1}
    # The sector permutation changes the direction bit, not the radial stratum.
    for sector in range(8):
        groups = []
        for phase in (0, 1):
            parity = (phase ^ sector) & 1
            ids = [(0x34712560 >> (((2 * slot + parity - sector) & 7) * 4)) & 7
                   for slot in range(4)]
            assert all((ids[i] ^ 1) == ids[i+2] for i in (0, 1))
            groups.append(set(ids))
        assert groups[0] | groups[1] == set(range(8))
        assert not groups[0] & groups[1]
    print("Angular, filter and sun index coverage OK")


if __name__ == '__main__':
    if not __debug__:
        raise SystemExit("Run without Python optimization to enable assertions")
    main()
    packed_coverage()
    sampling()
