# 11 PCB Layout Rules to Never Break

**Source:** [11 PCB Layout Rules to NEVER Break](http://www.youtube.com/watch?v=juOTCCq_eig) — *Predictable Designs with John Teel*

Two boards built from the exact same schematic can behave completely differently depending on layout physics, affecting EMI compliance, stability, and wireless range [00:00:00].

---

### 11. Never Use Via-in-Pad Without Knowing the Cost [00:00:42]
* **The Risk:** Molten solder wicks down into open vias during assembly, starving the joint and creating weak or open connections [00:01:04]. Preventing this requires epoxy-filled and copper-capped vias, which significantly increases fabrication cost on every board [00:01:18].
* **What to Do Instead:** Place vias beside the pad and connect them with a short trace [00:01:33]. If dense parts like fine-pitch BGAs make via-in-pad unavoidable, specify filled and capped vias in your fab notes and budget for them early [00:01:33].

### 10. Never Design a Board Without Test Points [00:01:58]
* **The Risk:** Production testing relies on fixtures with spring-loaded pogo pins that need dedicated copper pads [00:02:20]. Omitting them prevents automated verification and makes debugging leadless packages (QFNs, BGAs) with hidden pins much harder [00:02:47].
* **What to Do Instead:** Place small exposed copper pads—essentially free to add—on every power rail, communication bus, and programming or debug line [00:02:33].

### 9. Never Skip a Thermal Path for Hot Components [00:02:56]
* **The Risk:** Voltage regulators and hot ICs that dissipate heat through a bottom exposed pad (power pad) will overheat and trigger thermal shutdown or brownouts if heat cannot escape [00:03:03].
* **What to Do Instead:** Follow the datasheet's exact landing pattern, including the thermal via array linking the power pad to a large copper pour on another layer [00:03:18]. (Power pads are the one case where via-in-pad is generally acceptable, as minor solder wicking only causes small voids [00:03:30].)

### 8. Never Run High-Speed Traces Near the Board Edge [00:04:04]
* **The Risk:** Near the board edge, electric fields around fast traces fringe past the ground plane and radiate like an antenna, leading to failed EMI testing [00:04:18].
* **What to Do Instead:** Keep high-speed signals (clocks, USB, memory buses) back from the edge by at least 4 to 5 times the vertical distance between the trace and its ground plane (typically 1 mm or more), and route them on inner layers whenever possible [00:04:38].

### 7. Never Leave the Board Without Stitching Vias [00:04:59]
* **The Risk:** Without vias tying ground planes together across layers, return currents cannot take the shortest path back to their source, and gaps between planes can leak radiation [00:05:07].
* **What to Do Instead:** Add ground stitching vias throughout the board at no extra cost—especially forming a fence along the board edges, around high-speed routes, and beside RF circuits or antenna feed lines [00:05:21].

### 6. Never Ignore the Switching Regulator Hot Loop [00:05:51]
* **The Risk:** The hot loop—where switching current starts and stops in nanoseconds—acts as a transmitting antenna; a larger loop area sprays more noise across the board [00:06:01].
* **What to Do Instead:** Place the input capacitor as close to the regulator as physically possible, keep the loop on a single layer, and copy the manufacturer's recommended datasheet layout rather than improvising [00:06:23].

### 5. Never Route Differential Pairs Like Ordinary Traces [00:06:39]
* **The Risk:** High-speed differential signals (USB, Ethernet, HDMI) rely on equal-and-opposite routing to cancel noise [00:06:48]. Improper routing causes signal skew, reflections, and hard-to-debug random errors [00:07:19].
* **What to Do Instead:** Use your PCB tool's built-in differential pair routing features to enforce length matching, controlled impedance, an unbroken reference plane underneath, and zero stubs [00:07:05].

### 4. Never Starve a Power Trace or Via [00:07:33]
* **The Risk:** Routing power with default signal trace widths or a single small via (which may only handle around 1 A) causes voltage drop, heating, supply rail sag, and microcontroller resets under heavy load [00:07:41].
* **What to Do Instead:** Use a trace width calculator to size power traces for worst-case current with margin, use copper pours for higher currents, and place multiple vias in parallel whenever power changes layers [00:08:08].

### 3. Never Put Copper Under an Antenna [00:08:23]
* **The Risk:** Ground planes, traces, components, or metal screws and standoffs near an antenna detune it and absorb energy, destroying wireless range and invalidating the compliance certification of pre-certified modules [00:08:32].
* **What to Do Instead:** Strictly enforce the datasheet's antenna keep-out zone across every layer, leaving a completely bare region around the antenna just like reference dev boards do [00:08:47].

### 2. Never Place Decoupling Capacitors Far from the Pin [00:09:36]
* **The Risk:** Decoupling capacitors act as local energy tanks for sudden current spikes, but every millimeter of trace adds inductance that blocks fast current delivery—leading to supply dips, glitches, and random resets [00:09:44].
* **What to Do Instead:** Place each decoupling capacitor right next to its power pin, connect it with a short, wide trace, and drop ground vias directly at the capacitor's pad [00:10:14].

### 1. Never Route Signals Across a Plane Split [00:10:33]
* **The Risk:** High-frequency return current flows in the reference plane directly beneath its signal trace [00:10:48]. Crossing a split forces the return current to detour around the gap, creating a large radiating loop that causes EMI failures and erratic glitches—even though every net passes design rule checks [00:10:55].
* **What to Do Instead:** Plane splits are valid in specific cases (like isolating sensitive analog circuitry), but before ordering boards, inspect every signal trace against its underlying reference plane on every layer and reroute any trace crossing a gap [00:11:25].