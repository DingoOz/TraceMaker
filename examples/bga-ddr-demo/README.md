# 6-Layer BGA-100 + DDR3L-64 + USB-C + QSPI Reference Demo

A complete, self-contained 6-layer KiCad reference board (`68 × 46 mm`, 54 nets, 101 connections) designed to exercise TraceMaker's end-to-end feature set in a single run (~30 s) with **100% completion and 0 `kicad-cli pcb drc` errors**:

- **`U1` (BGA-100, 0.8 mm pitch) + `U2` (DDR3L FBGA-64, 0.8 mm pitch):** multi-layer BGA escape across `F.Cu`, `In2.Cu`, `In3.Cu`, and `B.Cu` with solid `In1.Cu` (`GND`) and `In4.Cu` (`+3V3`) reference planes.
- **xSignals (`--xsignals --xsignal-group DDR_DQ=DQ[0-7] --xsignal-skew-mm 1.0`):** 8 DDR data lanes routed through `R1–R8` (22 Ω series termination) matched end-to-end (tracks + via stackup heights + passive bodies) to **0.25 mm** skew.
- **Corridor Route Guides (`--route-guides`):** 4-net QSPI Flash bus (`U1 → U3`) steered along a `Dwgs.User` corridor (`guide:QSPI*:width=4.5mm:layer=F.Cu`).
- **Pre-Route Pin Swapping (`--swap-pins U1:B1,C1,D1,E1,F1,G1,H1,J1 --auto-swap-passives`):** untangles the scrambled 8-pin GPIO bank (`U1 → J2`) and flipped series resistors (`R3`, `R6`) into a 100% planar, 0-via bus and persists swapped pad nets losslessly into the `.kicad_pcb`.
- **Differential Pairs & Return-Path Audit (`--diff-pairs --return-paths "DQ*,DDR_*,USB_*"`):** routes `DDR_DQS0_P/N`, `DDR_CLK_P/N`, and `USB_D_P/N` (across series `R9`/`R10`) and audits return paths across all 34 high-speed and continuation nets.
- **Neck-Down Max-Length (`--max-neck-mm 1.5`):** ensures BGA escape necks stay within 1.5 mm and widen back to full net-class width.

## Run It

```bash
./run.sh
```

Or invoke `tracemaker` directly:

```bash
tracemaker route bga_ddr_demo.kicad_pcb -o bga_ddr_demo_routed.kicad_pcb \
  --work 5000000 --variants 4 --threads 4 \
  --no-tracks-on In1.Cu,In4.Cu \
  --diff-pairs \
  --xsignals --xsignal-group "DDR_DQ=DQ[0-7]" --xsignal-skew-mm 1.0 \
  --route-guides \
  --swap-pins "U1:B1,C1,D1,E1,F1,G1,H1,J1" --auto-swap-passives --swap-report swaps.json \
  --max-neck-mm 1.5 \
  --return-paths "DQ*,DDR_*,USB_*"

kicad-cli pcb drc --refill-zones --format json --severity-all -o drc.json bga_ddr_demo_routed.kicad_pcb
```
