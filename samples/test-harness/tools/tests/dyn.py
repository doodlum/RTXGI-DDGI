import re, sys
# usage: dyn.py <log>... : per log, the ranges over the windows ending at frames 400..1000
def rng(v, f='%.2f'):
    if not v: return '-'
    a,b=min(v),max(v); return (f%a) if a==b else (f%a+' to '+f%b)
for path in sys.argv[1:]:
    rows=[]
    for line in open(path, errors='replace'):
        m=re.match(r'^Frame (\d+): ([\d.]+) ms/frame', line)
        if not m or not (400 <= int(m.group(1)) <= 1000): continue
        g=lambda p: (lambda x: float(x.group(1)) if x else None)(re.search(p, line))
        rows.append(dict(ms=float(m.group(2)), snaps=g(r'window: (\d+) snapshots'), cells=g(r'snapshots, (\d+) cells rebuilt'), slow=g(r'cells rebuilt, slowest ([\d.]+) ms'),
            kib=g(r'(\d+) KiB copied'), apply=g(r'slowest apply ([\d.]+) ms'), ftm=g(r'frame thread mean ([\d.e-]+)'), ftx=g(r'frame thread mean [\d.e-]+ max ([\d.]+)'),
            inst=g(r'(\d+) instances \('), top=g(r'top level ([\d.e-]+) ms'), tris=g(r'(\d+) tris in'), ncell=g(r'tris in (\d+) cells')))
    c=lambda k: [r[k] for r in rows if r[k] is not None]
    extra=[l.strip()[:160] for l in open(path, errors='replace') if re.search(r'new probe traces|OMITTED|NOT, arena|world change', l)]
    print(path.split('/')[-2], '| windows', len(rows), '| snaps', rng(c('snaps'),'%d'), '| cells rebuilt', rng(c('cells'),'%d'), '| slowest snap', rng(c('slow'),'%.0f'),
          '| MB', rng([k/1024 for k in c('kib')],'%.0f'), '| apply', rng(c('apply')), '| ft mean', rng(c('ftm'),'%.3f'), '| ft max', rng(c('ftx')), '| frame', rng(c('ms'),'%.1f'),
          '| inst', rng(c('inst'),'%d'), '| top', rng(c('top'),'%.3f'), '| tris', rng(c('tris'),'%d'), '| cells', rng(c('ncell'),'%d'))
    for e in extra[:6]: print('    ', e)
