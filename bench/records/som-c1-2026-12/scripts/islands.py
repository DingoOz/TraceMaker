"""pcbnew: list the islands of each GND zone's fill on BOARD: bbox, area and the pads/vias each touches."""
import sys, pcbnew
b = pcbnew.LoadBoard(sys.argv[1])
mm = pcbnew.ToMM
for z in b.Zones():
    if z.GetIsRuleArea() or z.GetNetname() != 'GND':
        continue
    for layer in z.GetLayerSet().Seq():
        polys = z.GetFilledPolysList(layer)
        n = polys.OutlineCount()
        print(z.GetZoneName(), b.GetLayerName(layer), n, 'islands')
        for i in range(n):
            o = polys.Outline(i); bb = o.BBox()
            area = abs(o.Area()) / 1e12
            hits = []
            for fp in b.GetFootprints():
                for p in fp.Pads():
                    if p.GetNetname() == 'GND' and p.IsOnLayer(layer) and polys.Contains(p.GetPosition(), i):
                        hits.append(f'{fp.GetReference()}.{p.GetNumber()}')
            vias = sum(1 for t in b.GetTracks() if t.GetClass() == 'PCB_VIA' and t.GetNetname() == 'GND' and polys.Contains(t.GetPosition(), i))
            if n > 1:
                print(f'  #{i} bbox ({mm(bb.GetLeft()):.2f},{mm(bb.GetTop()):.2f})-({mm(bb.GetRight()):.2f},{mm(bb.GetBottom()):.2f}) area {area:.3f} mm2 vias {vias} pads {hits[:8]}')
