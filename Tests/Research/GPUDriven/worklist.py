"""CPU model of the private compact task invariants, including tiny/odd extents and sparse rows."""
from collections import Counter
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
    sampling()
