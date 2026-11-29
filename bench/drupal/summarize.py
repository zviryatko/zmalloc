import sys,statistics as st,collections as C
rps=C.defaultdict(list); m=C.defaultdict(lambda: C.defaultdict(list)); p99=C.defaultdict(list)
for l in open(sys.argv[1]):
    f=l.split()
    if len(f)<4 or not f[0].isdigit(): continue
    kv=dict(x.split('=',1) for x in f[3:]); c,u=f[1],f[2]
    if u in('warm','idle'): m[c][u].append(int(kv['pss_kb']))
    else:
        rps[c].append(float(kv['rps'])); p99[c].append(int(kv['p99']))
        if u.startswith('/taxonomy'): m[c]['end'].append(int(kv['pss_kb']))
base=None
print(f"{'config':16}{'req/s':>8}{'vs':>6}{'p99':>5}  PSS MB(4 workers): warm   end  idle")
for c in rps:
    r=st.median([st.mean(rps[c][i:i+3]) for i in range(0,len(rps[c]),3)]); base=base or r
    g=lambda k: st.median(m[c][k][1:] or m[c][k])/1024 if m[c][k] else float('nan')   # drop round 1 (cold)
    print(f"{c:16}{r:8.1f}{100*r/base:5.0f}%{st.median(p99[c]):5}{'':20}{g('warm'):6.1f}{g('end'):6.1f}{g('idle'):6.1f}")
