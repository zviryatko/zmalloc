# summarize.py OUT : medians over rounds of bench.sh output, one row per config.
# req/s = mean over the URLs of a round, median over rounds; memory drops round 1 (cold).
import sys, statistics as st, collections as C
rps = C.defaultdict(lambda: C.defaultdict(list)); p99 = C.defaultdict(list); flt = C.defaultdict(list)
m = C.defaultdict(lambda: C.defaultdict(list)); last = C.defaultdict(dict)
for l in open(sys.argv[1]):
    f = l.split()
    if len(f) < 4 or not f[0].isdigit(): continue
    kv = dict(x.split('=', 1) for x in f[3:] if '=' in x); r, c, u = int(f[0]), f[1], f[2]
    if u in ('warm', 'idle'):
        m[c][u].append(int(kv['pss_kb']))
        if u == 'idle' and r in last[c]: m[c]['end'].append(last[c][r])
    elif 'rps' in kv and kv['rps']:
        rps[c][r].append(float(kv['rps'])); p99[c].append(int(kv['p99']))
        if 'flt' in kv: flt[c].append(int(kv['flt']))
        last[c][r] = int(kv['pss_kb'])   # after the last URL of the round
base = None
print(f"{'config':16}{'req/s':>8}{'vs':>6}{'p99':>6}{'flt/req':>8}  PSS MB(workers): warm   end  idle")
for c in rps:
    r = st.median([st.mean(v) for v in rps[c].values()]); base = base or r
    g = lambda k: st.median(m[c][k][1:] or m[c][k]) / 1024 if m[c][k] else float('nan')
    print(f"{c:16}{r:8.1f}{100*r/base:5.0f}%{st.median(p99[c]):6.0f}{(st.median(flt[c]) if flt[c] else float('nan')):8.0f}{'':18}{g('warm'):6.1f}{g('end'):6.1f}{g('idle'):6.1f}")
