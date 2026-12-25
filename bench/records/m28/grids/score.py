import pcbnew, sys, statistics, math, json
RF=['/Modem and SIM/LTE_ANT','/GNSS/GNSS_ANT','/Host and flash/HOST_RF','/Host and flash/RF_MATCH1','/Host and flash/RF_MATCH2','/Host and flash/BLE_UFL']
rows=[]
for f in sys.argv[1:]:
    b=pcbnew.LoadBoard(f)
    if b is None: continue
    tot=0
    for n in RF:
        pads=[p.GetPosition() for p in b.GetPads() if p.GetNetname()==n]
        xs=[pcbnew.ToMM(p.x) for p in pads]; ys=[pcbnew.ToMM(p.y) for p in pads]
        tot+=(max(xs)-min(xs))+(max(ys)-min(ys))
    upads={}
    for p in b.GetPads():
        r=p.GetParentFootprint().GetReference()
        if r.startswith('U'): upads.setdefault(p.GetNetname(),[]).append(p.GetPosition())
    ds=[]
    for fp in b.GetFootprints():
        r=fp.GetReference()
        if not (r.startswith('C') and r[1:].isdigit()): continue
        nets=[p.GetNetname() for p in fp.Pads() if p.GetNetname()]
        if 'GND' not in nets: continue
        best=None
        for p in fp.Pads():
            n=p.GetNetname()
            if n in ('','GND') or n not in upads: continue
            for q in upads[n]:
                d=math.hypot(pcbnew.ToMM(p.GetPosition().x-q.x),pcbnew.ToMM(p.GetPosition().y-q.y))
                best=d if best is None else min(best,d)
        if best is not None: ds.append(best)
    rows.append((f.split('/')[-1], round(tot,1), round(statistics.median(ds),2), round(max(ds),2), len(ds)))
for r in rows: print(*r)
