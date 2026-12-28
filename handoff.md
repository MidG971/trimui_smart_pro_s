<!-- SPDX-License-Identifier: (GPL-2.0-only OR MIT) -->
# Trimui Smart Pro S — Mainline Display Bring-up Handoff

> Convention: do not document replies to or from other parties (comments, mails, threads) in this file — technical findings only.

Status as of 2026-08-28. Written for an external developer picking up the
MIPI-DSI display bring-up. Everything else on the board (boot, storage,
network, WiFi/BT, audio, input, battery, gamepad) is already working on
mainline; **the display is the last major subsystem**, and it is ~90% done —
this document explains exactly where it stands and what is left.

---

## 1. Hardware

| Item | Detail |
|---|---|
| Device | Trimui Smart Pro S (model TG5050), landscape handheld |
| SoC | Allwinner **A523** (sun55iw3p1), quad Cortex-A55, Mali-G57 (Panfrost) |
| Display engine | **DE33 / "v35x"** (relative of DE2/DE3), driven by a Register Command Queue (RCQ) DMA |
| TCON | TCON-LCD1 (sun4i-family), feeds the DSI |
| DSI host | sun6i instruction-based MIPI-DSI (same IP as A64/A100), 4-lane + combo D-PHY |
| Panel | Sitronix **ST7703** (er68576 module), **720×1280 portrait**, non-burst video mode |

## 2. Software / kernel

- **Base:** Linux **7.2-rc3** (current upstream -rc is 7.2-rc7 — a trivial bump saved for the mainline-submission step).
- The A523 SoC support, the DE33 RCQ backend, the DSI host/PHY, the panel driver, and a set of DT + driver changes are carried as an out-of-tree working set on top of mainline.
- The DE33 RCQ backend (`drivers/gpu/drm/sun4i/sun55i_de.c`) is derived from the community **the community port/orangepi-4a-mainline** port (same SoC, HDMI); it already carries the full RCQ-arm machinery (arm-lock, quiesce, hold-lists, FINISHED-W1C completion + retry, beam-gate).

### Test / debug setup

- Kernel is cross-built on a build host; the device runs a small Debian arm64 bring-up rootfs and is reached over the network (SSH).
- `sun8i_mixer` is **blacklisted at boot** (`modprobe.blacklist=sun8i_mixer`) and loaded by hand so the display pipeline is brought up under control:

  `modprobe sun8i_mixer use_rcq=Y tcon_curline_phys=0x55020fc`

- **`poke_wr`** — a debug sysfs param on `sun4i_tcon` for arbitrary 32-bit MMIO access (STRICT_DEVMEM-proof):
  - read:  `echo "0x05502040" > /sys/module/sun4i_tcon/parameters/poke_wr`  → value in `dmesg` (`POKE-MMIO`)
  - write: `echo "0x05502040 0x81000020" > .../poke_wr`
- `sun8i_mixer` params expose RCQ state: `use_rcq`, `arm_now`, `arm_busy`, `rcq_status`.
- `sun4i_tcon` param `dsi_video_mode` (default `Y`) selects TCON HV free-run vs CPU-IF (`N`).

### The stock "oracle"

The device's original vendor firmware (Allwinner **Longan BSP, kernel 5.15**) lives on the eMMC. Booting it (SD removed) gives `adb` + `devmem` access to the **known-good register state** while the panel is lit. These captures are the ground truth for every fix below:

- `docs/STOCK-DSI-REGISTERS.md` — DSI host + combo-PHY + TCON0 + DE33-top
- `docs/STOCK-TCONTOP-DSIFEED.txt` — tcon-top + TCON0 CPU-IF trigger + DSI feed
- The Allwinner display BSP (`disp2`, `lowlevel_v35x`) is the authoritative source for DE33/TCON/DSI register *semantics* (`de_top.h` `enum de_irq_flag`, `de_lcd.h` `enum __lcd_irq_id_t`, `de_fmt.c`, etc.).

## 3. The pipeline

```
 DRM ─► DE33 mixer (0x5000000) ─► tcon-top (0x5500000) ─► TCON0/LCD1 (0x5502000) ─► DSI host (0x5508000) ─► D-PHY (0x5509000) ─► ST7703 panel
        └ RCQ DMA applies a DRAM                          └ HV free-run OR             └ sun6i DSI, 4-lane,
          shadow of OVL/BLD/FMT                             CPU-IF (8080) trigger        non-burst video mode
          on each frame
```

- **DE33 top** (0x5008000): `GLB_CTL` @0x5008100, `GLB_STS` @0x5008104, `RCQ_CTL` @0x5008110, `OUT_SIZE` @0x5008108, the DE→TCON / channel muxes @0x5008010/24/28.
- Datapath blocks live in the mixer region: **OVL** (layer) @0x51c1000 (phys chan 6), **BLD** (blender) @0x5281000, **FMT** (formatter) @0x5285000. They are applied **only** via the RCQ (direct MMIO writes go to a shadow that does not latch).

## 4. Bring-up journey — blockers solved, in order

### 4a. DSI didn't transmit — SOLVED

`curr_line` was frozen at line 1. Root causes (found via the stock oracle):

1. panel declared `MIPI_DSI_MODE_VIDEO_BURST`; stock runs **non-burst sync-mode** video.
2. wrong panel timing.
3. combo-PHY analog + HS-clock-continuous bit.

Fix: drop `MODE_VIDEO_BURST`; timing `htotal=844, vtotal=1309, hsync=4, vsync=4`; PHY `ANA0=0x77`, `ANA4=0x84363538`, `TX_CTL` HS-clk-cont **bit28**; TCON DSI-video path (`0x03c=1` "normal FIFO", the sync-timing regs). **Result:** DSI transmits valid video, `curr_line` sweeps 0–1309, panel powers up.

### 4b. Framebuffer outside the DE DMA aperture — SOLVED

Every DE datapath register verified correct against the BSP, yet black. **Root cause:** the A523 DE DMA reaches only low DRAM (**~0x43000000–0x4b000000**); the drm_gem_dma scanout buffer landed in high buddy pages (`0x5x–0x6x000000`), outside the aperture → the DE fetched **zeros** → black.
(Stock's layer-fb pointer is "high" too, but stock runs the **IOMMU** which translates it to a reachable page; without the IOMMU our pointer is raw physical and must be low.)

**Fix (the community port patch 0044 recipe):** a `linux,cma-default` reserved-memory CMA pinned in-aperture:
```dts
reserved-memory {
    cma_low: linux,cma {
        compatible = "shared-dma-pool";
        reusable;
        size = <0x0 0x04000000>;                 /* 64 MiB */
        alloc-ranges = <0x0 0x43000000 0x0 0x05000000>;
        linux,cma-default;                        /* ← the key */
    };
};
&mixer0 { memory-region = <&cma_low>; };
```
**Result on HW:** fb `dma_addr = 0x44200000` (in-aperture), the DE fetches real pixels.
**Gotcha for others:** a per-device `memory-region` on the display-engine did **not** work (the write-combine scanout alloc bypassed it), nor did the cmdline `cma=SIZE@BASE`. Only `linux,cma-default` routed the scanout.

### 4c. DE datapath never latched — DE IRQ enables — SOLVED

FB in-aperture + white + DSI transmitting, still black. The RCQ arm never completed (`arm_now=0`); BLD/FMT stayed unlatched.
**Root cause:** the driver wrote `GLB_CTL(0x5008100) = RT_EN (bit0)` only — it never set the DE interrupt enables. BSP `enum de_irq_flag` (GLB_CTL): `FRAME_END=bit4`, `RCQ_FINISH=bit6`, `RCQ_ACCEPT=bit7`. On this hardware the **RCQ_FINISH status** (GLB_STS `0x5008104` **bit2**) only latches when its enable is set, so the driver's polled FINISHED check never tripped → the arm was skipped forever.

**Fix:** `GLB_CTL = RT_EN | FRAME_END | RCQ_FINISH | RCQ_ACCEPT` (**0xD1**), in both GLB_CTL writers (`sun55i_de.c` enable path + `sun8i_mixer.c` DE33 init). No DE IRQ is *requested* anywhere (the driver polls), so no interrupt storm.
**Result on HW:** `arm_now=4`, `rcq_status` shows `RCQ_FINISH`, and the whole datapath latches (OVL `0xff000401`, BLD `0x101`, FMT/BLD/GLOBAL size `0x04ff02cf`). This `.ko` is installed on the device.

### 4d. TCON→DSI pixel FEED — THE CURRENT BLOCKER

Datapath fully latched, fb white + in-aperture, DSI scanning its own timing — still black. The **DSI transmit FIFO** (`0x55082f4`) is **empty** (`0xf0000000`) vs stock's non-zero (`0xf0280000`). **The TCON is not pushing pixels into the DSI**, so the DSI transmits blanks.

Key insight from the stock capture: stock feeds the DSI via the TCON **CPU-IF trigger** and does **not** use the TCON vblank (`GINT0` interrupt-enables = 0; the completion signal is the DE `RCQ_FINISH`, which 4c gives us). Our driver runs the TCON in **HV free-run**, which generates timing but never feeds the FIFO.

**Mechanism proven:** poking stock's CPU-IF feed values onto a running mainline made the FIFO **fill** (`0xf0000000` → `0xf0f10000`). So the feed works with the right values — our `mode_set_cpu` (the CPU-IF path, `dsi_video_mode=N`) simply emits the **wrong** values:

| reg | offset | STOCK (works) | OURS (mode_set_cpu) | note |
|---|---|---|---|---|
| dclk | `0x5502044` | **`0xF0000001`** | `0x80000004` | **div=1 + 4 dclk_en** vs our div=4, 1 en — *the crux (clock)* |
| 3d_fifo | `0x550203c` | `0x00000000` | `0x00000001` | we set it; stock leaves it 0 |
| TCON0_CTL | `0x5502040` | `0x81000020` | `0x81000000` | bit5 |
| CPU_IF | `0x5502060` | `0x10010005` | `0x10010005` | ✅ match |
| TRI0 | `0x5502160` | `0x005402CF` | `0x01f902cf` | block_space differs (size 0x2cf=720 ok) |
| TRI1 | `0x5502164` | `0x024904FF` | `0x006104ff` | high field `0x249` vs `0x061` (num 0x4ff=1280 ok) |
| TRI2 | `0x5502168` | `0x013B000A` | `0x11d3000a` | start_delay `0x13b` vs `0x11d3` |
| tcon-top | `0x550000c/1c/20` | `0x22 / 0x20 / 0x20000` | `0 / 0x01 / 0x10000` | DE→TCON→DSI routing |
| GINT0 | `0x5502004` | `0x00008A02` (en=0) | `0xc8000001` | stock enables **no** TCON IRQ |

**The crux is the dclk clock.** Poking the divider *register* is not enough — the actual clock *rate* stays free-run's, so the pixel clock is mismatched and the feed is erratic (fills one run, empty the next). It must be set correctly in the driver (`clk_set_rate` + the divider constraints + the 4 dclk_en bits).

## 5. Current state

**Working:** boot, network, WiFi/BT/audio/input/battery/gamepad. DSI panel powers up and transmits. DE33 pipeline fully configured **and latched** (arm completes). FB in-aperture and reached by the DE.

**Not working:** the final TCON→DSI pixel feed. In HV free-run the FIFO never fills; stock's CPU-IF feed values fill it when poked, but our `mode_set_cpu` emits wrong values (above), and the erratic dclk clock makes the poke approach unstable.

**In progress:** rewriting `sun4i_tcon.c :: sun4i_tcon0_mode_set_cpu()` to emit stock's CPU-IF configuration properly — the dclk clock (div=1 / 4 dclk_en), `3d_fifo=0`, `TCON0_CTL` bit5, the TRI trigger values, and the tcon-top routing — so that `dsi_video_mode=N` yields datapath-latch **and** feed in one stable modeset.

## 6. Where to look

| File | Role |
|---|---|
| `drivers/gpu/drm/sun4i/sun4i_tcon.c` | TCON timing; `sun4i_tcon0_mode_set_dsi_video` (free-run) + `sun4i_tcon0_mode_set_cpu` (CPU-IF) — **the current work is here** |
| `drivers/gpu/drm/sun4i/sun55i_de.c` | DE33 RCQ backend (datapath, arm, GLB_CTL DE-IRQ fix) |
| `drivers/gpu/drm/sun4i/sun8i_mixer.c/.h` | mixer init + register defs (DE33 GLB_CTL, RCQ status bits) |
| `drivers/gpu/drm/sun4i/sun6i_mipi_dsi.c` | DSI host |
| `drivers/gpu/drm/panel/panel-trimui-smart-pro-s.c` | ST7703 panel (non-burst, timing) |
| `drivers/phy/allwinner/phy-sun55i-dsi-combo.c` | combo D-PHY |
| board DTS `sun55i-a523-trimui-smart-pro-s.dts` | `cma_low`, mixer memory-region |
| `docs/STOCK-DSI-REGISTERS.md`, `docs/STOCK-TCONTOP-DSIFEED.txt` | stock oracle captures |
| Allwinner BSP `.../disp/de/lowlevel_v35x/` | vendor register semantics (de_top.h, de_lcd.h, de_dsi.c, de_fmt.c) |

## 7. Test procedure for the feed fix

1. Build `sun8i-mixer.ko` (+ the tcon changes) on the build host.
2. Cold-boot mainline (warm-reboot is broken — see note), install the module.
3. `echo N > /sys/module/sun4i_tcon/parameters/dsi_video_mode` (CPU-IF), then `modprobe sun8i_mixer use_rcq=Y tcon_curline_phys=0x55020fc`.
4. Verify: `TCON0` regs match the STOCK column; `arm_now > 0`; **DSI FIFO `0x55082f4` non-zero and changing**; fill `/dev/fb0` white → panel lights.

Notes: warm reboot is not yet working (A523 has no PSCI reset; the sunxi watchdog restart is in-tree at priority 200 and the config is built-in — the remaining issue is likely SPL/DRAM re-init on warm reset, diagnosable over serial). Cold-boot is reliable.

## Addendum (2026-08-28, later) — feed fix attempt 1

First `mode_set_cpu` dclk fix (div=1, drop /4, set 4 gate bits, 3d_fifo=0) built + tested on HW:

- The **4 dclk gate bits [31:28]** now set correctly, but the **divider came out 0 not 1** (the clk framework's

  rate math) — needs a direct register write to force `div=1` (`0xF0000001`).

- **`arm_now=0` in pure CPU-IF mode**: the beam-gated RCQ arm needs the TCON curr_line advancing; it does in free-run

  (`arm_now=4`) but stalls in CPU-IF. So the pure-CPU-IF path must also solve the arm/beam-gate.

- **The combined two-phase path works best**: free-run bring-up (datapath latches) → then poke the CPU-IF feed values

  → gives datapath-latch AND FIFO-fill together (a brief picture was seen). Recommended direction: either implement
  the two-phase modeset, or fix the CPU-IF arm stall + force the dclk divider.

## Addendum 2 (2026-08-28) — feed can be sustained, but three intertwined issues remain

Extensive on-HW poking established the full recipe and its remaining problems:

- **The feed CAN be sustained.** Combined path: free-run bring-up (datapath latches) → poke the CPU-IF feed values

  **with the AUTO bit (CPU_IF bit17 = 0x10030005)** → the DSI FIFO stays full (0x55082f4 ≈ 0xf1950000, sustained
  across seconds). Without AUTO the trigger fires once and the FIFO drains. So AUTO gives a continuous trigger.

- **Problem A — the RCQ arm is flaky.** The free-run datapath latch (`arm_now`) is non-deterministic: sometimes 4

  (latched, BLD/FMT applied), sometimes 0 (not). When 0 the DE outputs black and the sustained FIFO just carries
  black → black panel. Likely a race in the RCQ arm because the TCON vblank never fires (arm relies on the hrtimer
  backstop + beam-gate on the TCON curr_line 0x55020fc). Needs a deterministic arm path.

- **Problem B — dclk rate.** Poking `dclk=0xF0000001` (div=1) on the free-run parent gives ~265 MHz (4× the 66 MHz

  pixel clock). `0xF0000004` (div=4, +4 gate bits) keeps 66 MHz. The 4 gate bits [31:28] ARE needed (mainline sets
  only bit31); the divider must stay so the *output* is the pixel clock. Getting this right in the driver (not a
  poke) is required — the clk framework gave div=0 on the first driver attempt.

- **Problem C — AUTO trigger is free-running, not DE-synced.** Stock's CPU_IF is `0x10010005` (no AUTO); its trigger

  is driven per-frame by the DE. Our AUTO trigger free-runs and is not synchronized to the DE frame output, which may
  produce torn/unsynced frames even when the FIFO is full.
**Bottom line:** the mechanism is fully understood; it now needs *driver-side* integration — a deterministic RCQ arm,
the dclk with 4 gate bits at the pixel-clock rate, and ideally a DE-synced CPU-IF trigger (or a validated AUTO one).
This is real driver work across sun4i_tcon.c + sun55i_de.c, iterating with cold-boot tests, not runtime pokes.

## Addendum 3 (2026-08-28, post-lunch) — pipeline proven end-to-end; last piece = feed/transmit rate balance

On a **clean cold-boot** with dclk `0xF0000001` (stock exact), the pipeline moves white pixels **end to end**:

- `arm_now=4` reliably (the earlier flakiness was a degraded 3.4 h poked state, not a code bug).
- DE reads white (OVL LADDR `0x44200000`, fb0=white); TCON scans (curr_line cycles); DSI scans (curr_line cycles);

  FIFO fluctuates/drains (`0xd7`/`0xcd`/`0x4c`) — the DSI is transmitting.

- **Yet the panel is black.** The DSI FIFO **backs up** with stock's DE-driven `CPU_IF=0x10010005` (climbs `0x77`→`0xdf`

  vs stock steady `~0x28`): the DSI drains slower than the TCON feeds → a **rate mismatch** between the TCON dclk feed
  and the DSI HS transmit (D-PHY PLL). The dclk *register* matches stock but the *parent clock rates* likely differ.
**Next:** capture stock's TCON dclk parent + DSI PLL/D-PHY HS rate (CCU / clk_summary on stock), match our DSI HS
bit-rate to the feed so the FIFO balances (~0x28); and verify the panel display-on state. Driver-side CPU-IF recipe:
dclk `0xF0000001`, `3d_fifo=0`, `TCON0_CTL=0x81000020`, `CPU_IF=0x10010005` (no AUTO), TRI `0x005402CF/0x024904FF/
0x013B000A`, tcon-top `0x0c=0x22 / 0x1c=0x20 / 0x20=0x20000`.

## Addendum 4 (2026-08-28) — ROOT CAUSE: DE33 fetches layer from detop 0x5008018 = 0x6d5f4000 (out of aperture)

The panel is black because the DE33 fetches the layer framebuffer from the **detop** register `0x5008018`, which holds
`0x6d5f4000` — the vendor **bootloader splash** address, **outside the DE's physical fetch aperture** (`0x43000000–
0x4b000000`, no IOMMU). Everything else is proven correct:

- Driver allocates the fb **in-aperture** (`gem->dma_addr = 0x44200000`, cma_low) and the RCQ **correctly applies it**

  to the OVL layer block: `RCQ-RB: hw_laddr=44200000 shadow=44200000 hw_attctl=ff000401 use_rcq=1`.

- **But** the driver programs the layer in the `0x5100000` mixer-engine region (`0x51c1010`), which **stock leaves

  all-zero** — this DE33 uses the detop `0x5008000` region for the real layer/output. The driver never writes the
  detop layer address (`0x5008018`), so it keeps the bootloader's `0x6d5f4000`. `0x6d5f4000` is **not** in the driver
  source (grep clean).

- `0x5008018` is RCQ-reloaded, so a runtime poke doesn't stick (verified).

**Fix (driver):** route `gem->dma_addr` into the detop layer-address (`0x5008018`) via the correct RCQ fb-address
block (or a direct detop write), and reconcile the detop map against the stock capture (`docs/STOCK-DSI-REGISTERS.md`,
`0x5008000` block) + BSP `lowlevel_v35x` + the community port `sun55i_de.c`. Also check size `0x5008108` (ours `0x04ff02cf` vs
stock `0x02CF04FF`) and `0x5008010` (ours `0x3211` vs stock `0x32F1`). The `0x5100000` OVL writes may be vestigial here.

## Addendum 5 (2026-08-28) — RETRACT Addendum 4; honest blocker restated

**Addendum 4's "DE33 fetches layer from detop 0x5008018 (out of aperture)" is WRONG and retracted.**
`0x5008018 = 0x6d5f4000` is the RCQ/reserved-mem buffer pointer — **identical on stock and mainline**, so it is not
the layer fb and not a bug. The `PORT2CHN_MUX` lead is also retracted: the driver's `0x80` already routes our single
UI layer (nibble[1]=8 = logic-chn-1 → phys-chn-6); the extra nibbles in stock's value are for unused channels. On-device
mux poke (0x80→0xa980) changed nothing, and that test was invalid anyway (DSI FIFO was empty in the driver's default
HV mode).
**Honest blocker (unchanged):** the DE33 composites a **black** frame although (a) the layer fb is correctly set at OVL
`0x51c1010 = 0x44200000` (in-aperture, cma_low, RCQ-applied — RCQ-RB `hw_laddr=44200000 hw_attctl=ff000401`), (b) the
RCQ works, (c) with the CPU-IF feed recipe the DSI transmits stock-identically. No flip_done/vblank errors logged.
**Where to look next (needs driver-level work, not pokes):** the RCQ reloads *only the framebuffer-address blocks*
(sun55i_de.c comment). The layer ATTR / blender-route / FMT-output config is applied once at commit — verify the DE's
*active* compositing state actually took (dump the RCQ block payload in DRAM the DE applies, vs the MMIO shadow), and
how/whether the layer-ATTR + blender blocks get (re)loaded after `sun55i_de_bus_reset()`. This driver is the community port's
(orangepi-4a-mainline sun55i_de.c) — engaging them / linux-sunxi is a strong path; the DE33 compositing bring-up is
their domain.

## Addendum 6 (2026-08-28) — DSI transmit REPRODUCIBLE; black narrowed to DE layer DMA fetch (not transparency/coherency/address)

### DSI transmit is now a reliable recipe (the earlier feed flakiness solved)

On a CLEAN cold boot: `modprobe sun8i_mixer` → `arm_now=4` reliably → apply the CPU-IF feed by MMIO poke (all plain
MMIO, latch immediately):

- tcon-top: `0x550000c=0x22`, `0x550001c=0x20`, `0x5500020=0x20000`
- TCON0: `0x5502000=0x80000000`(GCTL), `0x550203c=0`(3d_fifo), `0x5502040=0x81000020`(CTL/8080),

  `0x5502044=0xF0000001`(dclk), BASIC `0x5502048=0x02CF04FF/0x550204c=0x034B005B/0x5502050=0x0A3A000C/0x5502054=0x00030003`,
  `0x5502004=0x00008A02`(GINT0)

- ★ **the two pieces I'd been missing:** TRI trigger-timing `0x5502160=0x005402CF / 0x5502164=0x024904FF /

  0x5502168=0x013B000A`, and CPU_IF **with AUTO** `0x5502060=0x10030005` (0x10010005 no-AUTO does NOT fill the FIFO).
Result: DSI FIFO (`0x55082f4`) fluctuates 0x35..0xfd = **DSI transmitting**; DSI+PHY byte-identical to stock.

### Theories RULED OUT this session (with on-device evidence)

- **Transparent layer — NO.** Set blender BG = RED in the driver (`de_bg_color=0xffff0000`, active `0x5281088=0x00ff0000`).

  With DSI transmitting + white fb, panel is **BLACK, not red**. A transparent layer would show the red BG. So the layer
  is **OPAQUE** (it covers the BG) but its content is **black**.

- **Coherency — NO.** Wrote white via both `dd`(write()) and `mmap`+`msync` (coherent) → still black.
- **Address mismatch — NO.** DRM state: exactly one framebuffer (fb-42, fbcon = `/dev/fb0`), `dma_addr=0x44200000`,

  size 3686400 = the DE layer address `0x51c1010` exactly. Same buffer.

- **attctl ALPHA_MODE detail:** driver computes `attctl=0xff000403` (global-alpha bit set — confirmed by an added DBG

  print), but the hardware register reads `0xff000401` (bit1 dropped). So the DE33's alpha-mode field is not at bit1
  where the driver assumes (reserved) — but the red-BG test proves the layer is opaque regardless, so this is a detail,
  not the bug. BSP `sunxi_display2.h`: alpha_mode 0=pixel/1=global/2=mixed (matches driver intent).

### ★ NARROWED ROOT CAUSE: the DE composites the layer OPAQUE but its DMA fetch returns BLACK

The buffer at `0x44200000` holds white (written via two coherent paths, confirmed same buffer), the DE's layer addr =
`0x44200000`, the layer is opaque and composited — yet the output is black. => the DE33 **layer DMA fetch is not
delivering the framebuffer content** (reads black/zero). MBUS clock is on (`0x5008008=1`). Next suspects: a missing
layer fetch-enable / OVL_PARA win-size / fetch DMA underrun, or the fetch reading the wrong stride/format.
### In-flight test (awaiting cold boot): driver fills the committed plane's `gem->vaddr` white (coherent) + reads back

the first pixel at commit. WHITE on panel => fetch works (the `/dev/fb0` write path was the culprit); BLACK => the DE
DMA fetch is genuinely broken.
### NOTE: the deployed sun8i-mixer.ko carries DIAGNOSTIC edits to REVERT before any commit: `de_bg_color=0xffff0000`

(red), the one-shot `DBG linear attctl` print, and the `DBG FILL` gem-buffer memset+readback.

## Addendum 7 (2026-08-28) — PROVEN: the DE layer DMA fetch returns black (buffer verified white by the driver itself)

Definitive test: added a driver hook that fills the committed plane's buffer white via its own coherent `gem->vaddr`
and reads back the first pixel at commit. On a clean boot it logged:
`DBG FILL dma=0x0000000044200000 first=ffffffff` — i.e. the DRIVER wrote white to `0x44200000` and read white back.
That IS the DE's layer address (`0x51c1010=0x44200000`). With the DSI transmitting (feed recipe) and `arm_now=4`, the
panel is **BLACK** (re-confirmed twice, incl. an independent mmap+msync white fill). So:
★★★ The DE33 **layer DMA fetch does not deliver the framebuffer content** — buffer holds white, DE reads black.
Full fetch geometry verified CORRECT and live: ATTCTL `0xff000401`(en/opaque/fmt4), MBSIZE `0x04ff02cf`,
MBCOOR `0`, PITCH `0xb40`, TOP_LADDR `0x44200000`, OVL_PARA HADDR `0`, **WIN_SIZE `0x04ff02cf`**, DS `0`.
DE detop: RESET=1, CLK=1, MBUS_CLK=1 (all un-gated). GLB_STS `0x5008104=0x111`.
### Last test in this session (result = the next thing to record): disabled the UI layer (poke BLD PIPE_EN

`0x5281000=0`, stuck) so the blender emits its RED background (`0x5281088=0x00ff0000`), DSI transmitting.

- If panel shows **RED** → the whole output path (blender→FMT→tcon-top→TCON→DSI→panel) works; the bug is isolated to

  the **layer DMA fetch/MBUS read of cma_low**.

- If **BLACK** → a stage *after* the blender (FMT/output) is zeroing everything.

### Where to look next (fetch is the prime suspect): the DE MBUS master's access to the cma_low reserved region

(`0x44000000-0x47ffffff`) — verify dma-ranges (dma_addr==phys for the mixer), MBUS access-control/QoS for the DE
master port, and whether the v35x layer-fetch DMA (distinct from the RCQ DMA) has its own reach limit or an enable the
driver misses. Also re-check the FMT block (`0x5285000`) for a CSC/limit that could clip. Everything else is proven.
### DIAGNOSTIC edits still in the deployed sun8i-mixer.ko to REVERT before commit: `de_bg_color=0xffff0000`(red),

the `DBG linear attctl` print, and the `DBG FILL` gem-buffer memset+readback.

## Addendum 8 (2026-08-29) — disable-pipe + BG=white poke = still BLACK → fetch-vs-output-stage now AMBIGUOUS

Resumed on a clean cold boot (module + feed recipe, DSI transmitting, `DBG FILL first=ffffffff` = buffer white).
Test: poked BLD `PIPE_EN 0x5281000=0` (layer off) then BG `0x5281088=0x00ffffff` (white). Both pokes HELD
(stable across reads; `arm_now` steady at 4 = RCQ not re-arming). **Panel still BLACK.**
Two readings, and a plain poke can't decide between them:
  (a) **pokes ARE live** (arm stable, values held) → the blender is emitting solid white yet nothing reaches the
      panel ⇒ the **OUTPUT STAGE (FMT `0x5285000` / DE→tcon-top→TCON) zeros everything** — and Addendum 7's
      "layer DMA fetch" conclusion would be only part of the story (the output stage kills even the background).
  (b) **pokes are NOT live** (the DE composites from an RCQ-latched state, MMIO ≠ active) → the layer stayed
      enabled/opaque and every poke test here was moot; Addendum 7 (fetch returns black) still holds.
★ DECIDER (next session, driver-side = reliable, not pokes): in `sun55i_de_layer_update` set BLD `PIPE_EN=0` AND
`de_bg_color=0x00ffffff` (white) via `de_blk_write` so the RCQ applies them. Rebuild → cold-boot → feed →
look: **WHITE = output path works** (so the real bug is the layer DMA fetch, Addendum 7) ; **BLACK = the
output/FMT stage is dead** (new direction — audit FMT `0x5285000` CSC/limit/enable vs stock, and the DE→TCON
data path). Note the FIFO stays fed in both cases (it carries whatever the DE emits, black or not).
### Reminder: deployed sun8i-mixer.ko still has the diagnostic edits to REVERT before commit (red BG, DBG

attctl print, DBG FILL memset+readback).

## Addendum 9 (2026-08-30) — ★ CORRECTION: the OUTPUT STAGE is dead, not the layer fetch

Reliable driver-side decider (RCQ-applied, not pokes): forced BLD `PIPE_EN=0` + `de_bg_color=0xffffffff` (white) in
the driver, rebuilt, clean cold boot, feed applied. Verified live: `0x5281000=0` (pipe off), `0x5281088=0x00ffffff`
(white BG), `arm_now=4`, DSI transmitting. The blender is emitting a SOLID WHITE frame through the RCQ — **panel BLACK.**
⇒ The DE **output is black regardless of what the blender composites** (layer OR background). So the layer DMA fetch
(Addendum 7) was a **red herring** — the output would be black even with a perfect fetch. The break is downstream of
the blender: the **FMT output formatter (`0x5285000`)** or the blender→FMT→DE-out→tcon-top handoff. The DSI FIFO stays
fed (it carries the DE's black pixels), so data flows — it's just black. Addendum 7's "fetch" conclusion is RETRACTED
as the root cause; it may still be a real secondary bug but it is not why the screen is black.
### NEXT: audit the FMT block `0x5285000` (LIMIT_Y/C0/C1, SIZE, out_ctl/csc/enable) live vs the driver's intent and vs

stock (docs/STOCK-DSI-REGISTERS.md DE dump); also the blender CK/out_ctl (`SUN55I_BLD_CK_OUT_CTL`) and whether the DE
real-time output to tcon-top is actually enabled. Everything up to the blender output is now the suspect surface.

## Addendum 10 (2026-08-30) — ★★ LEADING HYPOTHESIS: wrong datapath region (DE33 scans 0x5008000, driver drives 0x5100000)

FMT is fine (live: CTL=0/RGB, SIZE 0x04ff02cf, LIMIT 0x0fff0000 full, 8-bit/444) — so Addendum 9's "FMT" suspect is
cleared. The real pattern, consistent with the whole session:

- Our `0x5100000` mixer-engine datapath (OVL 0x51c1000 / BLD 0x5281000 / FMT 0x5285000) is **verified correct**, RCQ

  applies it (arm_now=4), yet a driver-forced **solid-white blender never reaches the panel** (Addendum 9).

- **Stock's `0x5100000` region is ALL ZERO while displaying** (docs/STOCK-DSI-REGISTERS.md). Stock's entire display

  config lives at **`0x5008000`** (fb addr 0x5008018, blend 0x5008060, alpha 0x5008080/88, size 0x5008108, mux 0x5008028).

- OUR live `0x5008000`: blend/alpha MATCH stock, but **fb addr 0x5008018=0x6d5f4000 is the stale bootloader splash

  addr (OUT of the DE fetch aperture; should be our 0x44200000), size 0x5008108=0x04ff02cf vs stock 0x02CF04FF,
  mux 0x5008028=0x80 vs stock 0xA9810.**
⇒ **The DE33 almost certainly scans out from the `0x5008000` datapath, NOT the `0x5100000` mixer-engine the driver
programs.** That single fact explains: why nothing we ever poked/committed on 0x5100000 changed the output; why a
solid-white blender is still black; why the buffer-fill "fetch" test (Addendum 7) was black (the DE fetches
0x5008018=0x6d5f4000, not our 0x44200000). 0x5008018 does NOT stick to a poke → a **separate DE33 RCQ/reload**
(bootloader-seeded, unmanaged by our driver) likely keeps rewriting the 0x5008000 datapath.

### ⚠ FLIP-FLOP HISTORY (do not re-litigate blindly): Addendum 4 first proposed "DE33 fetches from detop 0x5008018";

Addendum 5 RETRACTED it (claimed 0x5008018 = RCQ buffer, "same on both"). That retraction was likely WRONG — the
value is the same on both because it's the shared **bootloader splash fb**, and stock actively uses it (via IOMMU
IOVA) while we leave it stale. Addendum 10 resurrects Addendum 4 with the added evidence that the ENTIRE 0x5100000
datapath (not just the addr) is inert for output, and that 0x5008000 carries stock-matching blend/alpha.

### ★ NEXT (the crux — needs BSP/architecture, not pokes): from `/root/trimui-display/aw-bsp-drivers` (de_rtmx.c /

de_top.c / de_ovl for v35x/de352) determine how the BSP drives the `0x5008000` datapath — is there a mixer-engine↔de33
**output-source select**, a **second (de33) RCQ** whose head/blocks target 0x5008000, and where the layer fb addr /
size / mux actually get written. The fix is to make our driver program the `0x5008000` datapath (fb=0x44200000 in-ap,
size=0x02CF04FF, mux=0xA9810, …) the way stock does — OR to flip the output select so `0x5100000` drives the panel.
Confirm cheaply by booting stock (eMMC) and re-reading `0x5100000` (expect all-zero) + full `0x5008000`.
### Diagnostic edits still in the .ko to revert: forced pipe-off, white de_bg_color, DBG attctl print, DBG FILL.

## Addendum 11 (2026-08-30) — BSP DIVE results (lowlevel_v35x): regions CONFIRMED correct; Addenda 9&10 corrected; clean next test

Source: `/root/trimui-display/aw-bsp-drivers/.../disp2/disp/de/lowlevel_v35x/de35x/` (de_top.[ch], de_rtmx.c, de_bld.[ch], de_bld_type.h).
### Register map — our driver's regions are RIGHT (Addendum 10 "wrong region" RETRACTED):

- `DE_TOP_REG_OFFSET=0x8000`, **`DE_TOP_REG_SIZE=0x0220`** → DE_TOP = 0x5008000..0x5008220. So 0x5008018/28/108 are DE_TOP

  control regs, NOT layer/blender data (kills "0x5008018=fb addr" from Addenda 4&10; Addendum 5 was right it's DE_TOP).

- `DE_CHN_OFFSET(chn)=0x100000+0x20000*chn`; chn6 = 0x51C0000, `CHN_OVL_OFFSET=0x1000` → OVL 0x51C1000 ✓ (our OVL_BASE).
- `DE_DISP_OFFSET(disp)=0x280000+0x20000*disp`; disp0 blender(+0x1000)=0x5281000 ✓, FMT(+0x5000)=0x5285000 ✓.
- DE_TOP regs: DE2TCON_MUX=0x8010, DE_VER_CTL=0x8014, **CHN_MUX(VCH2CORE=UCH2CORE)=0x8024**, PORT2CHN_MUX(disp)=0x8028+disp*4,

  BUF_DEPTH=0x8050(=0x6000 ✓), RTMX_GLB_CTL=0x8100, GLB_STS=0x8104, **RTMX_OUT_SIZE=0x8108**, AUTO_CLK=0x810C, RCQ_CTL=0x8110.
  So our 0x5008108=RTMX_OUT_SIZE (ours 0x04ff02cf portrait vs stock 0x02CF04FF landscape = just orientation).
### Blender semantics (de_bld_type.h `bld_en_ctl_reg`): bit0-5 = pipeN_fcolor_en, bit8-13 = pipeN_en. Our PIPE_EN=0x101

= pipe0_en(bit8) + pipe0_fcolor_en(bit0) — MATCHES the BSP (`de_bld_set_pipe_ctl`: dwval=0x1 | enable<<(i+8)). So our
blender pipe-enable is correct. ⇒ **Addendum 9's `PIPE_EN=0` decider is INVALID** (it turned OFF pipe0 entirely; the
"black" there proves nothing). DISP post-proc all OFF (gamma/dither/deband/drc/ksc=0), FMT correct, de2tcon disp0→tcon1.
### ★ CLEAN NEXT TEST (the real decider — do first next session): use the per-pipe FILL COLOR

(`de_bld_set_pipe_fcolor`: pipe0_fcolor_en=1 + `pipe0 fcolor` reg = **0x5281004** = white 0x00ffffff), pipe0_en=1, via
the DRIVER (RCQ). Blender then emits solid white with **NO layer fetch**. WHITE on panel ⇒ output path
(blender→FMT→DISP→tcon-top→TCON→DSI) works and the bug is the LAYER FETCH/coverage (revives Addendum 7); BLACK ⇒
the DISP→TCON output is genuinely dead. Either way it's unambiguous (BSP-supported path, unlike the pipe-off test).
### Secondary BSP diffs to try if fill-color=white works (i.e. fetch is the bug): (1) CHN_MUX 0x5008024 — BSP

`de_top_reset_chn2core_mux` writes 0xffffffff (disconnect ALL) then connects the active chn; OURS reads 0x0 (leaves
unused channels connected to disp0) — set it BSP-style. (2) port2uchn: BSP nibble[port]=phy_chn+2; confirm our
logic-chn/port + BLD_ROUT chain feeds pipe0 from phys6. (3) recheck uch2core field for phys6→disp0.
### On-device #2 (deferred, next session): boot stock eMMC, re-read 0x5100000 (per Addendum 10 it was "all zero" — but

the BSP says 0x5100000 IS the channels, so that capture likely read a control sub-region; re-verify).

## Addendum 12 (2026-08-30) — BSP blender/OVL model resolved; fill-color test reinterpreted; disable-layer test staged

Offline BSP dive (lowlevel_v35x/de35x de_bld.c/de_ovl.c/de_rtmx.c), device offline:
### Blender model:

- `pipe.en` bits: bit0-5 = pipeN_**fcolor**_en, bit8-13 = pipeN_en. `de_bld_set_pipe_ctl` always sets bit0 (`dwval=0x1`).
- **pipe0's fcolor = the per-pipe BACKGROUND behind the channel** — `de_rtmx_mgr_apply` does

  `de_bld_set_pipe_fcolor(disp,0, bg_color|0xFF000000)`. The layer composites OVER it via SRCOVER (0x03010301,
  which our driver matches). ⇒ my fill-color test (pipe0 fcolor=white, layer enabled → BLACK) just means the
  **opaque layer covers the white fill** — consistent with Addendum 7 (opaque layer fetching black), NOT proof the
  output stage is dead. (Corrects the tentative Addendum-9 reading.)
### OVL layer apply (`de_ovl_u_apply_lay`): layer enabled via ctl EN bit `0x1`; ctl = EN | (alpha_mode<<1) |

  (mode==BUFFER?0:0x10) | (fmt<<8) | (premul<<16) | (alpha<<24). Our live attctl `0xff000401` = EN|fmt4|alpha0xff,
  alpha_mode=0(pixel), buffer mode = **matches the BSP formula exactly**. There is **NO channel-level layer_en_cnt
  register** (it's a SW count) — so nothing missing there; the layer IS correctly enabled.
### Fetch mystery stands: layer enabled + addr `0x51c1010=0x44200000` correct + buffer verified white (DBG FILL

  readback ffffffff) + **no dma-ranges in the display DT path** (DE DMA addr == physical) — yet the DE reads black.
### ★ STAGED (built, ready to deploy when device online): disable-layer test — `sun8i-mixer.ko` md5 **0195413a...**

  forces OVL `ATTCTL=0` (layer off) so pipe0 emits its white fcolor **unobstructed**, no fetch. Deploy → cold-boot →
  feed → look: **WHITE = the whole output path works ⇒ bug is the layer DMA FETCH (Addendum 7 confirmed)**;
  **BLACK = the DISP→TCON output stage is genuinely dead**. This is the clean output-vs-fetch decider.
### Diagnostic edits in the staged .ko to REVERT before commit: forced layer-off, pipe0 white fcolor, red de_bg_color,

  DBG FILL memset+readback, DBG attctl print.

## Addendum 13 (2026-08-30) — disable-layer test: BLACK; the DE composites black regardless of config

Clean cold boot, disable-layer module (arm=4). The driver's `ATTCTL=0` edit was a no-op (de_blk_write dirties only on
CHANGE, fresh shadow=0 → 0-write ignored → register kept the bootloader's enabled 0xff000401). Forced it by POKE:
`0x51c1000=0` HELD (stable across reads, arm_now=4 steady = RCQ not re-arming, so the poke IS the active value). With
the layer disabled + pipe0 fcolor=white (verified applied `0x5281004=0xffffffff`) + bg=red + DSI transmitting → **panel
BLACK** (neither white fill nor red bg shows).
### ★ THE PATTERN (every reliable+poke test, this session): white fb, white pipe fcolor, red/white bg, layer enabled,

layer disabled — ALL produce BLACK. The RCQ DOES apply config (fcolor landed in the register), yet the DE's composited
output is BLACK regardless. The DSI transmits it byte-identical to stock (D-PHY status 0x15c55555) — black pixels. So
the DE33 **compositing/output emits black independent of the blender/layer/fcolor/bg content**.
### Remaining hypotheses (register-level analysis exhausted): (a) a DISP/blender/RTMX **output enable** the driver

misses (RT_EN is set in RTMX_GLB_CTL=0xd1, but a per-DISP or blender-output enable may be absent); (b) the RTMX→DISP
datapath isn't actually flowing composited pixels (routing/handshake) even though the muxes read plausibly; (c) the
RCQ applies the register BLOCKS but the DE's compositing reads a different/zeroed active state for some blocks (partial
decoupling — but the fcolor DID apply, arguing against full decoupling).
### ★ RECOMMENDATION: this is the the community port/orangepi-4a `sun55i_de.c` RCQ driver's domain (DE33 compositing bring-up).

The register regions/routing/formats are all verified BSP-correct; the failure is in getting the composited frame to
emit non-black. Strong point to engage the community port / linux-sunxi with this handoff. Reliable in-house next step if
continuing: fix the disable-layer edit to write a DIRTYING EN=0 value (attctl & ~EN) to confirm output-stage-dead via
the RCQ (not poke); and add a driver dump of the RCQ DRAM block payloads vs MMIO to test hypothesis (c).
### Diagnostic edits in the deployed .ko to revert before commit: forced ATTCTL (no-op 0), pipe0 white fcolor, red

de_bg_color, DBG FILL, DBG attctl print.

## Addendum 14 (2026-08-31) — ★★★ CONCRETE ROOT-CAUSE LEAD: OVL_LAY0 ATTCTL never applies (LADDR in same block does)

Added a driver debug at the layer ATTCTL write. On a clean cold boot (arm=4), with the disable-layer edit
(`de_blk_write(lay, ATTCTL, attctl & ~EN)` = 0xff000402):

- `DBG attctl wrote=ff000402 shadow=ff000402 stagedirty=1` — the write REACHED the shadow AND marked the block dirty.
- The stage_dirty→arms_left=2 transfer EXISTS (sun55i_de.c ~1420-1427) → head->dirty=1 → block should be applied.
- **`use_rcq=N` (AHB mode)** — the CPU word-by-word apply (`if (!use_rcq && de->mmio)` ~1653: `for w<size/4 writel`),

  which the code comment says "reaches all registers" (unlike the A523 RCQ DMA that "does not apply the BLD blocks").

- YET hardware ATTCTL (0x51c1000) stays **0xff000401** (EN=1, the stale/bootloader value; NOT our 0xff000402), while

  **LADDR (0x51c1010, offset 0x10 of the SAME OVL_LAY0 block) DOES apply = 0x44200000 (our value)** and MBSIZE (0x04)
  too. So within one dirty block, offsets 0x04/0x10 apply but **offset 0x00 (ATTCTL) does not**, and its EN bit is
  forced on.
### ⇒ The driver cannot change the layer's ATTCTL (enable/fmt/alpha). This is the strongest candidate yet for WHY the

DE composites black regardless of config: the layer's compositing/enable state is stuck at a stale value; only the
fb-address gets updated. Every "black" result (Addenda 7-13) is consistent with this.
### FIX LEADS (the community port RCQ/apply backend — sun55i_de.c): (1) the per-flip fb-address reload (flip_min, line 339

"reloads ONLY the framebuffer-address blocks") may re-write/re-enable ATTCTL from a stale copy, or an arm/commit
ORDER issue means the full-reload arms fire before the plane commit stages ATTCTL and arms_left drains before a
re-apply — instrument the actual writel to 0x51c1000 in the AHB apply loop and the arm timing. (2) Test `use_rcq=1`
vs `0` (the earlier RCQ-RB showed use_rcq=1; now N). (3) Check whether OVL_LAY0's head reg_offset/size or a separate
fb-address head overlaps and clobbers offset 0x00. This is now a localized apply-path bug, not a mystery.
### Deployed .ko (md5 29593fae) has the debug + all prior diag edits — revert before any commit.

## Addendum 15 (2026-08-31) — REVISION: ATTCTL applies but is re-enabled; CORE = DE scanout reads black from cma_low

Corrects Addendum 14. The AHB-apply debug (in the arm loop) proved the ATTCTL DOES get written: `DBG AHB OVL_LAY0
dirty=1 sh_attctl=ff000402 hw_before=ff000401 -> ff000402` across successive applies. But a **competing DIRECT hw
writer** sets it back to 0xff000401 (enabled) in a gap where the only logged event is a shadow-only commit — it is NOT
a de_blk_write (all OVL_LAY0 ATTCTL writes are lines 1248/1338/1363 = 0 / attctl&~EN / 0; none write 0xff000403), NOT
the RCQ DMA (use_rcq=N so the RCQ path/rcq_kicked branch is skipped), NOT the AHB apply. Net: the layer ends up
**ENABLED (0xff000401)** — which is correct for normal display — so the ATTCTL fight is a SIDE ISSUE, not the black.
### ★★★ CORE (unchanged, now sharper): in AHB mode the **layer-fetch is the DE's ONLY DRAM read** (no RCQ DMA). The

enabled layer at 0x51c1010=0x44200000 fetches **BLACK**, while the driver's own DBG FILL memset+readback of gem->vaddr
(same buffer) reads **WHITE**. Same physical address, CPU sees white, DE-MBUS sees black. No dma-ranges (DE addr==phys),
DETOP_MBUS_CLK on (0x5008008=1), buffer white. => the DE33 **scanout/layer DMA is not delivering the framebuffer** —
either the DE MBUS master can't read the cma_low reserved region (0x44000000-0x47ffffff), or the scanout fetch isn't
issuing. Note: the RCQ head sits at 0x6d5f4000 (general RAM) — the aperture picture (0x43-0x4b) may be wrong/irrelevant.
### RECOMMENDATION: this is a DE33 scanout-DMA/MBUS issue in the community port's sun55i_de.c backend + possibly A523 MBUS

master config — beyond register poking. handoff.md (Add 1-15) is a complete record. Concrete open leads for them:
(1) DE-MBUS master access to cma_low vs general RAM (try fb in general RAM / a different reserved region; verify the
A523 MBUS master enable/priority for the DE scanout port); (2) the direct competing ATTCTL writer (find it if the
scanout is fixed and the layer must be toggled). Deployed .ko md5 d36d867c has debug+diag edits to revert.

## Addendum 16 (2026-08-31) — SWING RESULT: fb-region/aperture DEFINITIVELY ruled out

Tested the MBUS-access/region theory by trying to relocate the framebuffer out of cma_low. Findings:

1. **fb follows the mixer's memory-region, NOT the default CMA.** Adding a separate high `cma-high`

   node with `linux,cma-default` did NOT move the fb — it stayed at 0x44100000 (DBG FILL dma). The
   scanout dumb buffer AND the RCQ pool both allocate from the **mixer node's memory-region (cma_low)**;
   the old comment "scanout draws from the default CMA" is wrong. They are tied; can't split via cma-default.

2. **Moving cma_low high (0x60000000) hard-fails the DE bind** (sun55i_de.c:638 guard, DE_DMA_MAX=0x4b000000,

   returns -ERANGE). The guard comment records it EMPIRICALLY: the A523 DE MBUS wedges above ~0x4b000000
   (silent boot hang). So the fb **cannot** be placed high — not merely untested.

3. Net: the fb at 0x44100000 is **already inside** the DE's reachable window (<0x4b000000), CPU-verified

   white (DBG FILL readback), yet the scanout composites BLACK. => **region/placement is NOT the cause.**
### Remaining open probe (cheap, no rebuild): in AHB mode (use_rcq=N) the scanout is the DE's ONLY MBUS

DRAM read, so nothing independently proves the DE MBUS reads DRAM at all. Toggle `use_rcq=1` so the RCQ
DMA must read the (low, in-reach) pool over MBUS: poke a reg to a wrong value, force a commit+arm, re-read
— if it snaps back to our value the DE-MBUS reads DRAM fine (=> scanout-black is scanout/compositing-specific,
not MBUS), if it stays wrong the DE-MBUS read path itself is dead. Either way it isolates MBUS vs scanout.
DTS reverted to clean single cma_low (bak restored); clean bringup.dtb redeployed (next cold-boot).

## Addendum 17 (2026-08-31) — LAST DATA POINT: DE-MBUS read path WORKS (RCQ proven)

use_rcq=1 probe: baseline layer addr 0x51c1010=0x44100000 → poked to 0x0 (confirmed) → forced commit
(fb0 blank/unblank; arm_now 5→10, RCQ DMA ran) → re-read = **0x44100000**. The RCQ DMA read the (low,
in-reach) command pool from DRAM over MBUS and re-applied the layer address register. => **the DE MBUS
DRAM-read path is functional.** So the scanout's black is NOT "DE can't read DRAM".
### FINAL ISOLATION (Add 15+16+17): DE inits (arm=5), panel attaches, DSI transmits stock-identical,

RCQ/AHB apply reaches every register, DE-MBUS reads DRAM (RCQ proven), fb is in-reach (0x44100000 <
0x4b000000, the empirical DE reach) and CPU-verified WHITE (DBG FILL readback) — **yet the scanout
composites BLACK.** Defect is in the DE33 scanout LAYER-FETCH-CONFIG (format/stride/offset/fetch-enable)
or the COMPOSITING/blend path, NOT memory placement, MBUS, region, coherency, address, or FMT-passthrough.
=> ENGAGE the community port (sun55i_de.c author). Distilled report: docs/DISPLAY-UTSLAYER-REPORT.md.

## Addendum 18 (2026-11-25) — offline session: intel sweep + BSP enable-path trace; device DOWN (UART soldering), paused

### External intel status (checked 2026-11-25 ~13:35 UTC)

- the community port/Juan Manuel: **patches still not delivered** (last contact: email 11-10, GitHub issue MidG971/trimui_smart_pro_s#2 on 11-14 "I can pass you my patches"). His public intel from issue #2: panel runs **DSI video mode**; tcon-top `0x0c=0x22` (TCON clk from PHY PLL); IOMMU bypass in U-Boot; pck600 VI/VO power-domain finding (adapted already). orangepi-4a-mainline last code commit = v0.5 (10-14); only other repo = mesa-panvk-g57.
- Jernej DE33 **v4 series merged to drm-misc-next 2026-11-23** (wens; commits f240bdee… edb16093…). His promised third series (full H616 display pipeline incl. TCON) **not posted yet** — re-check daily.
- GitHub-wide sweep: **no other public mainline A523/T527 DSI display code** (ours is the only one). LarzVader A523 tablets = postmarketOS WIP, no display driver. Armbian PR #11040 (juanesf A523/T527 port) confirms the same low-CMA DE aperture issue on OPi4A (`cma=256M@0-4G` workaround) — validates our cma_low. HDMI only there.

### Local dumps inventory (all present, see docs/)

- `docs/STOCK-DE-DISPLAY-FULLDUMP-2026-10-22.txt` = full working oracle (vendor v1.0.2, panel lit): DE-top 0x5008000-0x821c, mixer-glb, all OVL chn headers, VI0 full + VSU, BLD 64w, FMT, DCSC, TCON-top, TCON-LCD1 96w, DSI 192w (incl 0x2e0/0x2f0), combo-PHY 80w, CCU display-clock regs (0x2001600, 0x2001b00-0xbfc). Missing: stock PLL regs 0x2001000-0x0ff, clk_summary text, SMMU 0x2010000 block.
- Vendor BSP source local at `/home/dio/.trimui-session/bsp` (lowlevel_v35x + disp/).
- `docs/upstream-de33-jernej-v2/` = Jernej DE33 v2 lore mbox + live-detop-2026-09-06 ours-vs-stock table.

### ★ NEW (BSP trace, full detail in docs/BSP-ENABLE-PATH-TRACE.md)

Vendor per-frame loop: TCON **TRI/CNTR IRQ** → `disp_lcd_event_proc` → `disp_al_lcd_tri_start` →
`dsi_tri_start` (HSTX jump table) + `tcon0_tri_start` = **CPU_IF `trigger_start` pulsed EVERY FRAME**
(stock CPU_IF=0x10010005, AUTO clear = manual trigger). Each pulse pulls one DE→TCON→DSI frame;
DE FRAME_END/RCQ_FINISH are the completion. **Our driver never re-pulses the trigger** (one-shot or
HV free-run) — prime suspect for parked DSI FSM (inst 1), stuck video_curr_line, FRAME_END never.
Other BSP facts: DE-top map 0x8000 reset/0x8004 clk/0x8008 mbus/0x8010 de2tcon/0x8024 chn2core/0x8028
port2chn/0x804c async=0 (ver≥2)/0x8050 bufdepth 0x6000/0x8100 GLB_CTL/0x8108 outsize/0x810c autoclk/
0x8110 RCQ kick (0x8114/18 head, 0x811c len); GLB_STS states FRAME_END=bit0, RCQ_FINISH=bit2,
RCQ_ACCEPT=bit3, busy=bit4; 0x800c/0x80e8 are sun60iw2-only no-ops on w3. Size macro (w-1)|((h-1)<<16)
= ours = the community port v0.5 (stock 0x02CF04FF is its 1280x720 landscape pipeline — NOT a bug in ours).
Stock composites primary plane via **VI0/phys chn0** (port2chn=0xA9810, BLD ROUTE=0x00FFFFF0, chn2core=0);
we use UI chn6 (0x80). Stock DSI basic_ctl1=0x15 (ours 0x17, extra bit1). tcon0_open video: tcon_en=1,
dclk_en=0xf, VBLK irq.
### Next probes when device is back (UART done)

1. CPU-IF mode + **per-frame trigger_start pulse from the TCON TRI/vblank IRQ handler**; watch GLB_STS

   bit0 (FRAME_END), DSI 0x2e0/0x2f0, FIFO 0x55082f4 → expect frame clock-out.

2. Optionally align to stock: VI chn0 primary plane; DSI basic_ctl1 0x15.
3. Capture missing stock blocks: CCU PLL 0x2001000-0x0ff, clk_summary, SMMU 0x2010000; our-side live

   full dump while black. Read-only first, warn before visual tests, base64 ≤8 MB chunks, build on
   compiler-rock3b /root/rebase-7.4-rc1 (see DISPLAY-FRAME-CLOCKOUT-PLAN.md checklist).
### Watch-list: the community port patches (email + issue #2 + orangepi-4a-mainline new branches), linux-sunxi

## Addendum 19 (2026-11-25/26, post-UART) — logs committed, stock 69 MHz mode found, panel driver updated

- UART soldered; captured `serial_output_trimui251145.log` (3 boots: stock eMMC ×2, then mainline 7.2.0-rc3-dirty from 32GB SD/MMC1). Split + redacted + committed to GH repo main: `6785c30` (mainline SD boot), `5d4acef` (stock eMMC boots; IPs redacted, no serial/MAC). Raw combined log stays local (repo gitignores *.log).
- ★ Stock boot log shows panel er68576 advertises TWO modes and vendor picks **clk 69000 kHz h[720 752 756 844] v[1280 1296 1300 1309]** (60.0 Hz) — NOT the 62 MHz/776×1332 mode we hardcoded (that's the panel's *other* mode, from the vendor DT). fb 3686400 B = 720×1280×4.
- `panel-trimui-smart-pro-s.c` defaults changed to the stock 69 MHz mode (mode_clock=69000, hfp32 hsw4 hbp88, vfp16 vsw4 vbp9; old mode still via module params). Built OK on compiler-rock3b v7.4-rc1: panel-trimui-smart-pro-s.ko 2026-11-25 23:17. (Build quirk fixed en route: CONFIG_REGMAP_SPMI=m double-export broke modpost → set =n; needed `touch drm.c drm_panel.c` to force consistent modpost.)
- Fan-no-chirp / LEDs-off on the SD boot = stale Aug 7.2.0-rc3 image on the SD (`sd-bringup/Image` is Aug 16): pwm_fan.ko vermagic mismatch (boot log line: "section size must match"), no leds-axp20x in 7.2, no pck600 VI/VO fix. Not a HW fault — boot the 7.4-rc1 image instead.
- Device currently on UART console (old SD image, no network). Next: bring up WiFi/Tailscale on device (see /root/WIFI-SETUP.txt) → deploy 7.4-rc1 Image+dtb+modules → probe matrix: dsi_video_mode=N a523_stock_trigger=1 cpu_trigger_start=1 cpu_if_auto=0; watch GLB_STS bit0 (FRAME_END), DSI 0x2e0/0x2f0, FIFO 0x55082f4, panel visually (warn first).

## Addendum 20 (2026-11-26) — ★ the community port DELIVERED the TrimUI patches (private, do NOT publish before his end-of-month release)

- Email 2026-11-26 01:11 +01:00 "Smart Pro S kernel patches (DSI panel through KMS), 7.2 base" with attachment

  download — user to save it locally). Against v7.2.15. Keep his From:/Signed-off-by/copyright. Do NOT push to the
  public repo until he posts the link in the community port/orangepi-4a-mainline#11 after his release.

- ★★ HIS ANSWER to the frame-clock-out question: **the DE was fine; the bug is on the TCON side.** With mainline

  values, the A523 TCON-LCD in DSI/trigger mode never finishes a frame: TRI_FINISH never fires, DSI FIFO stays
  empty (== our symptom exactly). **Patch 0035 = the fix: DCLK /1, block space 84, start delay 315.**
  **Patch 0055 also required: full TCON timings in DSI mode.** These match our stock oracle exactly:
  dclk `0xF0000001` (div=1 + 4 gate bits), TRI0 `0x005402CF` (block_space 0x54=84), TRI2 `0x013B000A` (start_delay 0x13b=315).

- 2026-11-26: SD-card path works: 50G USB card /dev/sdb (GPT, p1=256MB ext4 BRINGUP w/ SPL@128K eGON + files,

  p2=ROOTFS), updated via host (new Image md5 c145b6dc…). BUT the freshly rebuilt 7.4-rc1 Image (27MB vs 55MB
  known-good 5ad3f987…) HANGS at kernel 1.2s on boot → revert to backup_bootfiles_2026-11-16/Image-7.4 (55MB,
  md5 5ad3f987d8785eb458b4ac55e0aaf365) on the card. Modules are config-stable (sun4i-tcon.ko md5 492a2db8…
  identical Nov-06 vs Nov-25 builds). mods.tgz (7.4-matched aic8800 + display modules incl. NEW 69 MHz panel)
  already copied to the card root.

- Panel: stock picks 69000 kHz h[720 752 756 844] v[1280 1296 1300 1309] (committed logs). panel driver defaults

  changed to that mode (built into panel-trimui-smart-pro-s.ko in mods.tgz).

## Addendum 21 (2026-11-26 ~00:30) — the community port fixes PORTED into 7.4-rc1 tree, modules rebuilding

- Read his A-display/B-de-timing patches in full. Our tree already had equivalents of 0011 (DCLK 0xf<<28),

  0013 (tcon-top DSI gate via sun8i_tcon_top_set_displl), 0035+0055 (a523_stock_trigger config table:
  DCLK=(0xf<<28)|1 div field written explicitly as 1, block_space 84, start_delay 315, clk_delay 2,
  BASIC1-3 via dsi_video path), 0036 (de2tcon_mux param), 0018 (panel 69 MHz 844x1309), 0037 horiz
  (hsa=2 hbp=254 hfp=84 hardcoded for trimui panel). MISSING were 0033 (init in command mode) and the
  0037 vblk 4-lane pad; ported into sun6i_mipi_dsi.{c,h} as variant flags init_in_command_mode +
  exact_line_blanking (set on sun55i_a523_mipi_dsi_variant), plus vblk = 4 - frame%4 on 4 lanes.
  Defaults flipped: a523_stock_trigger=true, de2tcon_mux=0x32f1 (stock). Files on compiler-rock3b:
  drivers/gpu/drm/sun4i/{sun6i_mipi_dsi.c,sun6i_mipi_dsi.h,sun4i_tcon.c,sun55i_de.c}.

- BUILD HOST QUIRKS rediscovered: (a) tree ships .cmd_shipped and stale Nov-06 .o files — scp/touch of .c

  does NOT trigger rebuild; had to `rm` the .o/.ko/.cmd for sun4i modules. (b) .config had been clobbered
  (no SUN4I at all) — restored from IKCONFIG extracted out of the known-good Image-7.4
  (backup_bootfiles_2026-11-16/Image-7.4): all display drivers =m, CONFIG_MODVERSIONS off → modules only
  need vermagic 7.4.0-rc1-dirty to load. CONFIG_REGMAP_SPMI=y (built-in) is fine; =m was the modpost breaker.

- Rebuild running (make -j32 modules, /tmp/b6.log). Next: verify vermagic, stage .ko into /tmp/pkg74mod,

  repackage /tmp/pkg74/mods.tgz, revert card Image to 5ad3f987..., SD swap → boot 7.4-rc1 → UART login →
  insmod aic8800 → WiFi → tailscale/SSH → HW-test panel (a523_stock_trigger default Y now).

## Addendum 22 (2026-11-26 ~01:45) — modules rebuilt + card updated, ready for SD swap

- Full rebuild done on compiler-rock3b (had to run `make -k Image modules` to regenerate Module.symvers after

  .config restore; unrelated mlx4/wlcore .cmd files were corrupt, removed). New display .ko all vermagic
  7.4.0-rc1-dirty, strings confirm a523_stock_trigger default Y in sun4i-tcon.ko.

- mods.tgz repacked locally (/tmp/pkg74/mods.tgz, md5 9e7e828c…) with fresh sun4i-tcon / sun6i_mipi_dsi /

  sun8i-mixer / sun8i_tcon_top / sun4i-drm / panel / phy + aic8800 set.

- SD card (50G, /dev/sdb in laptop): /mnt/bringup/Image REVERTED to known-good 5ad3f987d8785eb458b4ac55e0aaf365

  (55MB; the c145b6dc 27MB rebuild hangs at 1.2s), mods.tgz updated, extlinux DEFAULT=trimui-rootfs
  (KERNEL /Image, FDT bringup.dtb, INITRD initramfs-rootfs.cpio.gz, console=ttyS0,115200, switch_root to eMMC Debian).
  Card unmounted, CARD-READY. → user puts card in handheld, power on, watch UART /dev/ttyUSB0 @115200.

- On boot: login root/trimui over UART, mount /dev/mmcblk1p1 (BRINGUP), tar xzf mods.tgz into

  /lib/modules/7.4.0-rc1-dirty/, insmod aic8800_bsp → aic8800_fdrv, wpa_supplicant (WelcomeVillageByCA /
  Passione), dhclient, tailscale up → SSH. Then display HW test (a523_stock_trigger now default Y).

## Addendum 23 (2026-11-26 ~02:00) — 7.4-rc1 booted from card, WiFi half-up, full module set packaged

- Device booted the 50G card (in-device it is mmcblk0: p1=BRINGUP=/boot, p2=ROOTFS=/; games SD=mmcblk2,

  eMMC not enabled in bringup dtb). Kernel 7.4.0-rc1-dirty #7 Nov 16 (known-good 5ad3f987) on card rootfs.
  /boot/mods.tgz was the new one (9e7e828c). UART login root/trimui works over picocom on /dev/ttyUSB0.

- aic8800_bsp.ko loads OK; aic8800_fdrv needs cfg80211+mac80211 (=m in Image config, not on card).

  Packaged FULL dep closure into mods.tgz (md5 ff8eee69, 21 .ko: aic8800×3 + cfg80211/mac80211/rfkill/
  libarc4/crc-ccitt + drm/drm_panel/drm_kms_helper/drm_dma_helper/drm_client_lib + sun4i×5/panel/phy).
  Local copy /tmp/pkg74/mods.tgz. → card to laptop, cp to BRINGUP p1, back to device, reboot, extract,
  insmod rfkill libarc4 crc-ccitt cfg80211 mac80211 aic8800_bsp aic8800_fdrv, wpa_supplicant, dhclient,
  tailscale up → SSH. Then display modules + panel HW test.

## Addendum 24 (2026-11-26 ~02:30, pausing for the night) — 7.4 on-device status, display pipeline ALIVE, card issue

- PORTED the community port 0034/0052/0053 into sun6i_mipi_dsi.c on rock3b (reset pulse before deassert — fixes the

  -110 DCS timeouts; video_start_wait_ms=100 between HSC/HSD; panel_enable_after_video after HSD).
  Rebuilt sun6i_mipi_dsi.ko; deployed over SSH (device had WiFi 192.168.1.93, laptop key added).

- DT fix: tcon1 node had NO "pixel" clock → tcon->pixel_clk was NULL → a523_stock_trigger branch never ran

  (fell into dsi_video HV path; CPU_IF=0). Patched bringup dtb directly (dtc decompile/recompile of
  backup_bootfiles_2026-11-16 bringup.dtb + `clocks += <0x05 0x93>; clock-names += "pixel"`), deployed to
  device /boot. Local copy /tmp/w74/bringup-new.dtb (md5 on device 2ee791c9…). Source dtsi also patched
  (trimui-de-reconcile.dtsi) but the bringup DTS is NOT in the kernel tree — the card dtb is patched by hand.

- RESULT on device (7.4.0-rc1-dirty, before reboot): connector card0-DSI-1 = CONNECTED, mode 720x1280,

  fb0 console switched on, panel attached, mode 69000 kHz htotal 844 vtotal 1309, DCLK /1 = 69 MHz.
  BUT DCS init still timed out (-110) pre-0034, and DSI video engine line=0 fifo=0 (CPU_IF=0 → HV path).
  pwm-sun20i.ko + pwm_bl.ko loaded → /sys/class/backlight/backlight appeared; panel deferred until then
  (cldo1 regulator never registers — only cldo2/cldo4 do; panel probe still succeeded after backlight up).

- REBOOT ISSUE: sysrq reboot while card had pending writes → next boots: `mmc0: error -22 "no support for

  card's volts"` — card latched into 1.8V/UHS state, host drops UHS (1-bit) → rejects. Card removed → U-Boot
  falls back to eMMC = VENDOR TrimUI OS (got 192.168.1.120). Card boots fine in U-Boot (raw read), only
  Linux mmc0 fails. Card health check PENDING (not in laptop yet at pause).

- TODO tomorrow: (1) card in laptop → fsck sdb1/sdb2, re-flash p1 via sd-bringup/flash-coexist.sh with

  Image 5ad3f987 + bringup-new.dtb + new mods.tgz (regenerate: /tmp/pkg74/mods.tgz + pwm-sun20i.ko +
  pwm_bl.ko + sun6i_mipi_dsi.ko(new)); (2) COLD boot (card out, power on, insert? or insert then power on —
  try insert-then-power-on first; if mmc0 -22 again, boot vendor eMMC and hot-insert card in its shell);
  (3) on 7.4: extract mods, insmod all (order: drm drm_kms_helper drm_client_lib drm_panel drm_dma_helper
  crc-ccitt cfg80211 mac80211 rfkill libarc4 pwm-sun20i pwm_bl phy sun8i_tcon_top sun6i_mipi_dsi sun4i-tcon
  sun8i-mixer panel sun4i-drm aic8800_bsp aic8800_fdrv), wifi up, then CHECK dmesg for
  "A523 stock-trigger diagnostic" + DSI line/fifo advancing + TRI_FINISH; ask user what the panel shows.
  our port is verified.

## Addendum 25 (2026-11-26 10:20) — card re-flashed with full module set incl. pwm-fan

- Card healthy (fsck clean both parts; mods.tgz had been truncated by the crashed reboot — replaced).
- pwm-fan built as MODULE on rock3b (7.4: CONFIG_SENSORS_PWM_FAN=m, hwmon; pwm-fan.ko vermagic

  7.4.0-rc1-dirty, no deps) — no Image rebuild, so no hang risk. dtb has pwm-fan node.

- Card p1 now: Image=5ad3f987 (known-good), bringup.dtb=2ee791c9 (pixel-clock patched),

  mods.tgz=bd0697a8 (24 .ko: prev 21 + new sun6i_mipi_dsi(0034/0052/0053) + pwm-sun20i + pwm_bl +
  pwm-fan). Local: /tmp/pkg74/mods.tgz, /tmp/w74/bringup-new.dtb.

- NOTE: no fan CHIRP expected even with pwm-fan (cooling-level 0 at probe); the module gives

  /sys/class/hwmon fan control + thermal hookup. LEDs stay dark on Debian 7.4 (vendor userspace lights them).

## Addendum 26 (2026-11-26 ~11:40) — full pipeline binds on 7.4, frames still not flowing

- dtb fixes (hand-patched bringup dtb, local /tmp/w74/bringup-new5.dtb md5 666562ba): tcon1 += "pixel" clock

  (CLK_TCON_LCD1), tcon-top compatible += "allwinner,sun55i-a523-tcon-top", reserved-memory linux,cma
  (64MB, alloc-ranges 0x43000000..0x48000000, linux,cma-default; root cells MUST be 2/2), memory-region on
  BOTH display-engine and mixer, assigned-clock-rates CLK_TCON_LCD1 = 414 MHz (0x18cba80).

- sun4i-tcon.ko patched: a523 trigger path now sets dclk = crtc_clock*1000*(bpp/lanes) = 414 MHz (the community port

  0035), DCLK div field 1. mods.tgz on device regenerated (md5 493658d5).

- RESULT: all bind clean (display-engine+mixer assigned linux,cma, tcon-top LCD1 DISPLL=1 CLK_SRC=0x22

  DSI_GATE=0x30000, tcon+dsi bound, drm Initialized, connector card0-DSI-1 connected+enabled 720x1280,
  fbcon 90x80 switched, no oops). DCLK final=414MHz bd=1. CPU_IF=0x10010005, GINT0=0xc8000401,
  CPU_TRI3 int_mode=1 counter_m=4 counter_n=55238.

- STILL BROKEN: TCON irq124 count=0, DSI irq127=0, DSI VID line=0 fifo=0, dbg0xfc=0x20000000 (no FRAME_END),

  "vblank wait timed out"; DCS init still -110 even with 0034 reset pulse. So TRI_FINISH never fires ->
  no frames to panel. Panel visual state unknown (ask user).

- Device: tailscale 100.80.96.57 (midgy971@, auth persisted), LAN 10.200.1.167 (flaky wifi), UART picocom ok.

  Boot cycle: card cold boot works; warm sysrq reboot OK if synced first (else mmc0 -22 card latch).

- Next hypotheses: (a) DCS -110 blocks panel out of sleep -> but shouldn't stop TRI_FINISH; (b) CPU-IF needs

  the DE armed BEFORE trigger (RCQ kicks happen on hrtimer ~65ms — maybe arm ordering/gate); (c) the community port
  0061/0077/0078 (vblank=TRI_FINISH only, cur_line=FRAME_DONE, arm DE on TRI_FINISH) not fully ported;
  (d) compare CPU_IF/TRI regs against stock oracle STOCK-DE-DISPLAY-FULLDUMP-2026-10-22.txt.

## Addendum 27 (2026-11-27, session: DSI -110 root-cause hunt + trigger pacing)

### Live-proven facts (poke via /dev/mem, tools now persistent at /usr/local/bin/poke{,2,3} on device)

- Tools: poke (peek/poke mem), poke2 (DCS w/r with ECC + LPTX/LPRX drive), poke3 (peek/poke + i2c). Built static on compiler-rock3b from /root/poke*.c. Stored on device /usr/local/bin (NOT /tmp — tmpfs dies on reboot).
- DSI host block 0x5508000: **toggling CTL reg 0x000 off(0)→on(0x01010001) clears a stuck INST_ST** (BASIC_CTL0 0x010 bit0). The CCU reset pulse (0034 port) does NOT clear it. -> patched into encoder_enable.
- LP DCS transfer takes **~17 ms** to drain; mainline wait was 5 ms -> every transfer "-110" though it completed. -> timeout raised to 200 ms + paced re-kick (sun6i_dsi_wait_completion_paced, 10x20ms rounds, kicks via dsi->kick_cb).
- DSI FSM is **paced by the TCON CPU-IF frame trigger**: with no frame in flight LP commands starve (INST_ST never clears); with trigger kicks they complete. -> trigger_on_cb (sun4i_tcon_cpu_if_trigger_on) brings TCON GCTL/CTL+CPU_IF up before drm_panel_prepare; kick_cb (sun4i_tcon_cpu_if_kick) pulses CPU_IF TRI_EN|TRIGGER_START only (no DSI retrigger — that aborts in-flight LP cmd).
- phy-sun55i-dsi-combo: CFG_ANA0 was 0x44, stock oracle 0x05509000+0x4c = **0x77** (lptx_setr/setc=7) -> fixed to 0x77. PLL point table 372M (0x27f04583/0x006f1481/0x80032800) confirmed replayed (regs match), PLL lock bit26 set (dbg0 0x07700007).
- Panel: reset=PD22 (gpio118, main pio 0x2000000), power0=cldo4 (AXP717 @i2c-0:0x34, reg **0x9e bit7** — i2c-dev slave busy, kernel owns it), power1=vcc-1v8-io. Backlight works (brightness 50/255). Failed prepare disables supplies + asserts reset (chicken-egg for live probing).
- Fan: pwm-fan hwmon = **/sys/class/hwmon/hwmon2 name "pwmfan"** (not "pwm-fan" — earlier chirp grep failed on that). Chirp: echo 255 > hwmon2/pwm1; sleep; echo 0.
- LEDs: leds-sun50i-a100.ko + led-class-multicolor.ko now on card, load OK but NO /sys/class/leds — driver didn't bind (check deferred/probe; led-controller@2008000 node okay in dts, dmas=<0x19 0x2a>).
- One boot (module d10bc4bf, insmod sun4i-tcon.ko cpu_trigger_start=1 cpu_tri_int=0) got **irq124 (TCON) at 65 Hz** (VBLANK_INT bit15 fired) — frame loop CAN run. Later boots (watchdog-at-modeset / trigger_on variants) got irq124≈0-1.

### Register state (live == stock oracle STOCK-DE-DISPLAY-FULLDUMP-2026-10-22.txt)

- TCON 0x5502000: GCTL=80000000, GINT0 en bits 31/30/27, CTL=81000020, DCLK=0xF0000001 (div1+dclk_en 0xf), BASIC0=02CF04FF, BASIC1=034B005B, BASIC2=0A3A000C, BASIC3=00030003, CPU_IF=10010005(+TRIGGER_START bit1 when kicking), TRI0=005402CF, TRI1=000004FF, TRI2=013B000A, TRI3=0 (stock) — ALL match stock.
- DSI 0x5508000: CTL=01010001, CTL0=00030001, CTL1=00000015, 0x048=63F07602 (HSD jump), 0x060=0A, 0x090=1308703E, 0x098=0000FFFF — match stock. 0x2e0 (vid line)=0 when stuck.
- PHY 0x5509000: GCTL=31, ANA1=80000000, ANA2=0f000012, ANA3=ff040000, ANA4=844635ee, ANA0=77 (fixed), PLL=372M point, COMBO0=0x0b, COMBO2=0x14. match stock.
- Blender 0x5281000: our CTL block @0x80: rout=0x00000001 vs stock **0x00FFFFF0**; outsize @0x8c ours 0x04FF02CF vs stock **0x02CF04FF** (field order swapped: stock=(w-1)<<16|(h-1)). BLD+0x90=03010301 both. -> the community port 0073 not yet ported (port2chn full mux 0x9810, LOGIC_CHN 2/3, ROUT(0,2)).
- DE2TCON detop mux (regmap 5100000.mixer-detop +0x10) = 0x32f1 ✓ (0036 ported).

### Current blocker

Panel init DCS still mostly -110 during prepare (sporadic ret-1 successes now); TRI_FINISH/vblank irq124 ~0 Hz so no frames (screen = backlight only). Next: port 0073 blender layout + check why watchdog loop (cpu_trigger_start=1, TRI3=0, watchdog at enable) doesn't fire irq124 anymore (worked in d10bc4bf boot); possibly trigger_on-at-prepare wedged it. Also 0061/0077/0078 B-group not ported.

### Build/deploy loop (working)

edit /tmp/w74/*.c -> scp to compiler-rock3b /root/rebase-7.4-rc1/... -> rm .o/.ko/.cmd/.mod* -> make -j16 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules -> scp .ko to root@100.80.96.57:/lib/modules/7.4.0-rc1-dirty/ -> tar czf /boot/mods.tgz . -> sync -> echo b > /proc/sysrq-trigger. Load order: drm drm_kms_helper drm_client_lib drm_panel drm_dma_helper crc-ccitt pwm-sun20i pwm_bl pwm-fan led-class-multicolor leds-sun50i-a100 phy-sun55i-dsi-combo sun8i_tcon_top sun6i_mipi_dsi sun4i-tcon sun8i-mixer panel-trimui-smart-pro-s sun4i-drm (+wifi rfkill libarc4 cfg80211 mac80211 aic8800_bsp aic8800_btlpm aic8800_fdrv, wpa_supplicant, dhclient, tailscale up).
Current module md5s on device: sun6i_mipi_dsi.ko 9a394a94, sun4i-tcon.ko b32ca14b, phy 469f360d, panel 4396bda0; mods.tgz regen each deploy. dtb 8b33cca5.

## Addendum 28 (2026-11-27 late session: full reg diff vs stock oracle — pipeline matches, still no TRI_FINISH)

### New modules built+deployed this session

- sun4i-tcon.ko **8be519812586257bc4f8f4d5342b0c39** — TRIGGER_START now PULSED 0→1 in both `sun4i_tcon0_cpu_if_arm` and `sun4i_tcon_cpu_if_kick` (bit1 doesn't self-clear on A523; repeated 1-write is a no-op edge).
- sun6i_mipi_dsi.ko **221ee002970343a465ee5eec262252af** — added full DSI-DUMP/TCON-DUMP pr_info block at end of encoder_enable (regs while pipeline up).
- Loaded via `/root/load-gpu.sh` (persistent on device) with `a523_prepare_trigger=1`, `cpu_trigger_start=1 cpu_tri_int=0`. Device boots, connector `card0-DSI-1` connected 720x1280, fb0 registered, but vblank wait timed out, irq468 (hwirq 124, 5502000.lcd-controller) = **1 total, no frame loop**. Panel prepare: probe reads mostly -110 (one sporadic `cmd 0x05 ret 1`), LP write `ff 87 56 01` fails -110.

### Live register dump vs stock oracle (docs/STOCK-DE-DISPLAY-FULLDUMP-2026-10-22.txt) — TCON 0x5502000

MATCH stock exactly: GCTL 0x80000000, CTL 0x81000020, DCLK 0xF0000001, BASIC0 0x02CF04FF, BASIC1 0x034B005B, BASIC2 0x0A3A000C, BASIC3 0x00030003, TRI0 0x005402CF, TRI1 lo 0x04FF, TRI2 0x013B000A, TRI3 0x00000000 (cpu_tri_int=0 == stock).
DIFF: CPU_IF ours 0x10010007 vs stock 0x10010005 (bit1 TRIGGER_START stuck — pulse leaves it set, no self-clear); GINT0 ours 0x08008001/0xc8008001 vs stock **0x00008A02** (bits 1,9,11,15 = VBLANK_INT(1)? + TRI_FINISH_INT bit11 + ...); IO_TRI ours 0xE0000000 vs stock 0x00000000; 0x1f0 SAFE_PERIOD ours 0 (stock dump didn't cover).

### DSI host 0x5508000 live vs stock — MATCH on every programmed reg

000=01010001, 010=00030001, 014=00000015, 018=00090004, 01c=051D0500, 020=1F, 024-03c, 040=30000002, 044=00310031, 048=63F07602 (JUMP_SEL), 04c=00560001, 054=00310031, 060=0A, 07c=10000009, 080=00010008, 090=1308703E, 098/09C, 0b0-0ec (all blanking/sync packets), 120-138 INST_FUNC, 140=03000002 — ALL == stock.
ONLY DIFF: **0x004 GINT0 ours 0x00020000 vs stock 0x00020004 → stock enables DSI IRQ id 2 = SUN6I_DSI_IRQ_VIDEO_VBLK (BIT(2))**. We never enable it (only flag bit18). 2e0/2f0/2f4 = 0 (no frame running; stock 0x1e6/0x00300000/0xF0380000 mid-frame).

### Interpretation / next steps

1. Registers are now stock-identical except DSI GINT0 bit2 (VIDEO_VBLK irq enable) and TCON GINT0 bits. The frame loop still doesn't start → the trigger source is likely the **DSI VIDEO_VBLK IRQ** (stock paces tri_start from it; our vblk_pace=0 and irq not enabled). Try: enable DSI GINT0 bit2 (VIDEO_VBLK) + route DSI irq 467, set vblk_pace=1 so frame_cb arms on VBLK; or simply write 0x004=0x00020004 at enable. Watch irq467 + irq468.
2. Port 0073 blender (port2chn mux 0x9810, LOGIC_CHN 2/3, ROUT(0,2)); our blender CTL@0x80 rout=0x00000001 vs stock 0x00FFFFF0, outsize@0x8c ours 0x04FF02CF vs stock 0x02CF04FF (field order (w-1)<<16|(h-1)). DE arm-on-TRI_FINISH (0077/0078) still not ported; RCQ-RB kicked=1 rcqsts=0x10 every 72 ms.
3. Panel init -110 persists even with trigger_on at prepare + paced kick; with command-mode init (0033 ported) the first LP write still starves. Once frames flow (step 1), init may succeed.

Raw dmesg with the DSI-DUMP/TCON-DUMP lines saved at `bringup/dmesg-2026-11-27-dump-addendum28.log` (from device /root via tailscale). Module md5s on device now: sun6i_mipi_dsi.ko 221ee002, sun4i-tcon.ko 8be51981, phy 469f360d, panel 4396bda0; dtb 8b33cca5. Device load script persistent at /root/load-gpu.sh (a523_prepare_trigger=1, cpu_trigger_start=1 cpu_tri_int=0).

### TODO (later): fan not spinning like before

- Not only the chirp but also continuous low-speed spinning (stock behaviour) is missing. hwmon is /sys/class/hwmon/hwmon2 name "pwmfan": chirp = `echo 255 > pwm1; sleep 0.4; echo 0 > pwm1`; low speed = small pwm1 value. Regression vs earlier session — config/how-to is tracked on the GH issue (MidG971/trimui_smart_pro_s). Revisit after display is up.

### TODO (parallel with display work): LEDs

- leds-sun50i-a100.ko + led-class-multicolor.ko load OK but no /sys/class/leds entries — driver not binding (suspect deferred probe, dmas phandle 0x19?). Work this in parallel with the display bring-up, not after.

## Addendum 29 (2026-11-27, device down: fan + LEDs prep done, staged for next boot)

### Source of record found on GH (not issues): `docs/THERMAL-FAN-LED-BRINGUP.md` + `dts/trimui-thermal.dtsi` + `userspace/led-indicator.{sh,service}`

- Fan design: pwm-fan `cooling-levels = <96 128 160 192 224 255>` (6 states, **state 0 = 96 ≈ 37% always-on floor** — the "quietly spinning = device on" signal), thermal zones cpul/cpub with active fan trips 60/72/85 °C mapping to states 1/3/5, step_wise governor (built-in). Boot chirp one-shot (`fan-chirp/fan-boot-chirp.service`) kicks 100% for ~3 s because 96 is at/under stiction from dead stop. THS driver = our tree's sun8i_thermal.c (0021-0023 already applied, CONFIG_SUN8I_THERMAL=m), calibration cell = SID efuse 0x38 len 0x14.
- Root cause of current regression: bringup.dts had **no thermal zones, no THS nodes, and cooling-levels[0]=0** (off) — fan uncontrolled/off. pwm-fan probe sets initial_pwm = cooling_levels[max_state].
- LEDs: sun50i-a100-ledc (LEDS_SUN50I_A100=m) exposes /sys/class/leds/rgb:indicator-{0..16}; needs the DMA controller bound (`dma-controller@3002000`, compatible fallback `allwinner,sun50i-a100-dma` matched by sun6i-dma.c, CONFIG_DMA_SUN6I=m) — without sun6i-dma.ko loaded the LEDC probe defers forever (dmas phandle 0x19). That was our missing-LEDs cause. HW note: only left half of the ring lights (mid-chain break, not driver).

### Staged in /tmp/w74/deploy-fan-leds/ (push when device is back up)

- `bringup-new7.dtb` **md5 3ed47b7ac9d5a60497564d07196fed55** — bringup.dts + sid label + ths_calibration@38 cell + ths@2009400/ths_ddr@200a000 nodes (CLK_BUS_THS=0x7e, CLK_GPADC1=0x7b, CLK_GPADC0=0x7a, RST_BUS_THS=0x30, ccu phandle 0x05) + thermal-zones (cpul/cpub/gpu/npu/ddr) + `pwm_fan` 6-level curve `<0x60 0x80 0xa0 0xc0 0xe0 0xff>`. Verified by decompile.
- `sun6i-dma.ko` md5 7b78b8a9, `sun8i_thermal.ko` md5 7abc0c04 (from compiler tree).
- `load-gpu.sh` updated: sun6i-dma before pwm/leds, sun8i_thermal after pwm-fan.
- `led-indicator.sh/.service`, `fan-boot-chirp.sh/.service` (copied into repo `userspace/` + `fan-chirp/`).
- Deploy when up: scp dtb → /boot, scp .ko → /lib/modules/7.4.0-rc1-dirty/, regen mods.tgz, install scripts to /usr/local/bin + /etc/systemd/system + enable, sync, sysrq reboot. Expect: fan spins ~37% at idle + 3 s chirp at boot; LEDs rgb:indicator-0..16 green low; thermal zones readable.

## Addendum 30 (2026-11-27 ~21:00: fan + LEDs SOLVED, wifi auto at boot, charging pause)

- SD reinserted; stock BOOT0 log had shown `card no is 2` (eMMC only) — after inserting the 50G SD, SPL logs `boot from MMC1` and our kernel boots.
- Deployed bundle from /tmp/w74/deploy-fan-leds/: bringup-new7.dtb (md5 3ed47b7a…) installed as /boot/sun55i-a523-trimui-smart-pro-s-bringup.dtb (old 8b33cca5 backed up at /root/fanled/bringup.dtb.bak); sun6i-dma.ko 7b78b8a9 + sun8i_thermal.ko 7abc0c04 into /lib/modules/7.4.0-rc1-dirty/ + mods.tgz regen; load-gpu.sh updated (sun6i-dma before leds, sun8i_thermal after pwm-fan); led-indicator + fan-boot-chirp services installed to /usr/local/bin + /etc/systemd/system, all enabled.
- VERIFIED LIVE: `sun50i-a100-ledc 2008000.led-controller: Registered 17 LEDs` → /sys/class/leds/rgb:indicator-{0..16}, led-indicator.sh lights them green (bright=64, multi=0 255 0). sun8i_thermal bound: 5 zones (cpub/cpul/gpu/npu/ddr) all read ~41 °C. pwm-fan hwmon2 "pwmfan": probe kicked to max then step_wise governor dropped to **pwm1=96, cooling cur_state=0** = the 37% always-on floor spinning. Fan chirp service will kick 3 s at boot.
- WiFi now automatic at boot: /usr/local/bin/wifi-up.sh + /etc/systemd/system/wifi-up.service (enabled, multi-user.target) — insmods aic8800 stack, wpa_supplicant, dhclient, tailscale up. Verified: SSH 100.80.96.57 reachable without manual steps after reboot.
- Pausing ~30 min for charging; then resume display (VIDEO_VBLK irq / 0073 blender / 0077-0078 arm-on-TRI_FINISH).

## Addendum 31 (2026-11-27 ~21:15: boot automation for modules/fan/leds)

- Root cause of "leds off, fan off" after reboot: modules were only loaded by manually-run /root/load-gpu.sh. Fixed: new **gpu-modules.service** (enabled, multi-user.target) runs /root/load-gpu.sh (now idempotent: insmod ... || true, exit 0; re-insmods dsi/tcon with params). **led-indicator.service** and **fan-boot-chirp.service** now have `After=gpu-modules.service` so they run once pwm-fan/ledc exist. wifi-up.service also enabled (auto tailscale).
- Verified live: gpu-modules/wifi-up/led-indicator all `active`; hwmon2 pwmfan pwm1=96 (37% floor spin, cooling cur_state=0); 17 LEDs present, brightness 64 green. Fan chirp kicks 100% for ~3 s at boot to beat stiction.
- Boot chain: gpu-modules.service → fan-boot-chirp.service + led-indicator.service; wifi-up.service independent. Device charging ~30 min, then resume display.

## Addendum 32 (2026-11-27 ~21:20: LAN access)

- User at home: device reachable directly on LAN as **root@192.168.1.93** (wlan0 DHCP, gw 192.168.1.254; laptop 192.168.1.21 same subnet). Verified `ssh root@192.168.1.93` works. Tailscale 100.80.96.57 still up as fallback. IP is DHCP — if it changes, read it from serial or `tailscale status`/arp.

## Addendum 33 (2026-11-27 ~21:20: REAL root cause of dead LEDs/fan = missing sideboard-5V enable)

- The WS2812 ring AND the fan share the side-board +5V rail gated by GPIO **PK15** (`regulator-5v-en`, vendor dts line ~106, HW-verified note: without it LED ring dark + fan still). Our bringup.dts lacked the node → both dead despite drivers/IRQ/pwm all working (LEDC IRQ 60 fired, PH19 muxed, pwm1=96).
- Fix: added `regulator-5v-en` (gpio = <&pio 10 15 GPIO_ACTIVE_HIGH>, always-on, boot-on) to bringup.dts → **bringup-new8.dtb md5 0a5a3da4dc652390316d449b158cfa3e**, installed as /boot/sun55i-a523-trimui-smart-pro-s-bringup.dtb, rebooted. Now regulator.19 sideboard-5v-en state=enabled; 17 LEDs at brightness 64; fan pwm1=96 cur_state=0. (Physical confirmation by user pending.)
- Also fixed wifi-up.sh exit code (append exit 0) — service now `active`; LAN ssh root@192.168.1.93 auto at boot.
- dtb history: 8b33cca5 (old) → 3ed47b7a (thermal+fan curve) → 0a5a3da4 (adds 5v-en). Backup of 8b33cca5 at /root/fanled/bringup.dtb.bak on device.

- New upstream: `[PATCH v2 0/3] mmc: sunxi: preparation for A523 UHS support` (2026-11-26) — A523 SD UHS-I coming later (clock phases, delay chain, PF bank supply). SD on mmc1 currently default speed; revisit when it lands.
- A523 THS v6 series (7.3-rc2 base) in flight upstream — we already use interim 0021-0023; zones verified ~41 °C.
- No new upstream news on DE33/TCON/DSI — the community port port remains the path for the display.

## Addendum 35 (2026-11-27 ~22:00: BATTERY CHARGING FIXED)

- Symptom: USB online=1 but status "Not charging", V flat, cap stuck. Root cause via regmap debugfs + poke3f (I2C_SLAVE_FORCE build of poke3, on device /usr/local/bin/poke3f): AXP717 REG 0x08 PMU fault had battery under-temp bit set (0x01) because TS pin (REG 0x50=0x02, thermistor enabled) reads cold → charge blocked. REG 0x19 bit1 (charge enable) was already OK.
- Fix: set REG 0x50 bit4 (TS_PIN_DISABLE) → charging started immediately: status=Charging, I≈1.95A, V 3.694→3.703 rising, fault cleared.
- Permanent fix in DT: added `x-powers,no-thermistor;` to battery-power node → bringup-new9.dtb md5 **09bba96b9bc7a50bcdc081b4c55a21a9**, installed as active FDT. Driver then sets TS_PIN_DISABLE at probe.
- Note: mainline axp20x_battery has the same workaround path (ts_disable via x-powers,no-thermistor) for "incorrectly programmed efuse" TS faults.

## Addendum 36 (2026-11-27 ~23:00: display session — 0073/0077/0078 ported, still no frame loop)

- LAN ssh root@192.168.1.93 (auto at boot via wifi-up.service). Battery charging fixed (Addendum 35), committed+pushed as 41160cd.
- FIXED load-gpu.sh bug: the param-less `for m in ...` loop contained sun6i_mipi_dsi/sun4i-tcon, so the parameterized insmods were no-ops → vblk_pace/a523_prepare_trigger/cpu_trigger_start were NEVER actually set before. Rewrote script: loop excludes them, explicit insmod with params after. Verified params read Y/Y/Y now.
- Ported the community port 0073 into sun55i_de.c: OVL_UI_LOGIC_CHN 1→2, full port2chn mux 0x9810 written (live log: port2chn_mux=00009810). sun8i-mixer.ko 1b1fd3d6 → then 61b92994 with 0078.
- Ported 0077 essential: tcon irq handler passes UINT_MAX (FRAME_DONE) to vblank_quirk when tcon->pixel_cpu_trigger (line counter is in bits 27:16 on this TCON, bits 11:0 always 0).
- Ported 0078 essential: sun55i_de vblank_quirk arms immediately on FRAME_DONE (sets de->trigger_mode, no beam gate); do_arm beam gate skipped in trigger_mode. New field in sun55i_de.h.
- Removed TRI_FIFO_FLUSH from cpu_if_kick (was aborting in-flight LP commands).
- Added 1 Hz watchdog debug (WD: GINT0/CPU_IF/dbg_fc) in sun4i_tcon.c retrig timer (vblk_pace branch).
- Module md5s now: sun8i-mixer 61b92994, sun4i-tcon cc5d406e, sun6i_mipi_dsi 221ee002.
- RESULT: still irq471 (TCON) = 1, irq470 (DSI) = 0, line counter (0xfc bits 27:16) moves during prepare then freezes (~line 60), CPU_IF bit1 stuck, GINT0=c8000001 (TRI_FINISH_ENABLE set, flag never fires). Panel prepare still -110 on LP write ff 87 56 01 (some reads ret 1). All TCON/DSI programmed regs == stock oracle.
- HYPOTHESIS: TCON starts a frame on trigger pulse but never completes (no TRI_FINISH) — DE feed or DSI HSD drain missing; DSI INST 0x2f0 parks at instru=1 after failed LP init. Next: make LP init succeed (command-mode init is in; maybe need HSD restart after abort) or check DE RCQ delivery per frame.

## Addendum 37 (2026-11-28 ~00:30-02:00: display — poke-address bug, stock diff, DSI FSM wedge, panel init port)

- **POKE ADDRESS LESSON**: TCON is at 0x05502000, DSI 0x05508000, mixer-top (RCQ/GLB) at **0x05008100** (NOT 0x05100000 — that is the engine block). Wrong addresses land in RAM (0x40000000-0x7fffffff) and return ASCII kernel strings. regmap debugfs (`/sys/kernel/debug/regmap/...`) is always correct. mixer detop=0x05008000, top=0x05008100, display=0x05280000, engine=0x05100000.
- **Full live-vs-stock diff** (923 addrs from STOCK-DE-DISPLAY-FULLDUMP, only 55 differ): DE/TCON/DSI/PHY config all match stock EXCEPT: port2chn live 0x9810 vs stock 0xa9810 (the community port 0073 deliberately 0x9810 — keep his); BLD ROUTE live 0x2 vs stock 0xfffff0; DE size regs live 0x04ff02cf (portrait-correct, v10 fix already in) vs stock 0x02cf04ff (stock fb is landscape 1280x720 pitch 5120); tcon-top 0x1c live 1 vs stock 0x20, 0x20 live 0x30000 vs stock 0x20000; PHY TX_CTL live was bit26, stock bit28 (HS_CLK_CONT=bit28 — now set via module param hs_clk_cont_bit=28); DSI GINT0 0x004 live 0x20000 vs stock 0x20004. TRI1 high bits (stock 0x038904ff) are read-only. DISPLL 0x27f04583/0x006f1481/0x80032800 match (0031 ported OK).
- **Live experiments**: manual TRIGGER_START pulse (CPU_IF 0x10410006→...07) advances TCON line counter ~211 lines then freezes (562→574→…→wrap→223); TRI_FINISH (GINT0 bit11) NEVER fires; with CPU_TRI3 int_mode=1 (0x10000000) TRI_COUNTER (bit10) fires + irq471 increments, still no TRI_FINISH. AUTO bit17 creeps a few lines then freezes. RCQ_STATUS (0x05008104) stuck 0x110 (bit8+BUSY) until manual W1C 0x10d + RCQ_CTL kick → became 0x008 (ACCEPTED), FINISHED (bit2) never. DSI video engine dead: 0x2e0=0, 0x2f0 instru parked, irq470=0.
- **DSI LP command path**: only the FIRST transfer after entering command mode completes; subsequent ones time out (200ms, INST_ST never clears). Alternating success pattern. Fixes applied to /tmp/w74/sun6i_mipi_dsi.c (built md5 e6480eab, deployed): (a) sun6i_dsi_dcs_write_short now WAITS for completion (was returning immediately → next cmd's abort wedged FSM); (b) inst_abort/inst_commit now use raw regmap_write (regmap_update_bits elides no-change writes when INST_ST reads 1). Result: init gets 3-4 commands through (was 1) but still flaky (-110 on 4th+). a523_prepare_trigger toggled 0/1 — no decisive change.
- **Panel driver**: ported the community port **0057** (vendor er68576 init table — starts 0x36 0x14, NO ff 87 56 01 MCS unlock; ends 0x11 wait 50ms + 0x29 wait 120ms) + hand-ported **0058** semantics (powered/configured/asleep flags; unprepare = display-off+sleep-in only, no reset/supply cut; prepare wakes with sleep-out+display-on if configured). panel-trimui-smart-pro-s.ko md5 a24d1317 deployed. **PRIVACY: 0057/0058 are the community port private — do NOT commit to public GH repo until his release; keep in /tmp/w74 only.**
- **load-gpu.sh current** (on device, packed into /boot/mods.tgz): loop without phy/dsi/tcon; then `insmod phy-sun55i-dsi-combo.ko hs_clk_cont_bit=28 ana0_override=0x77 ana4_override=0x84363538`; `insmod sun6i_mipi_dsi.ko a523_prepare_trigger=1`; `insmod sun4i-tcon.ko cpu_trigger_start=1 cpu_tri_int=0 vblk_pace=0 retrig_period_ms=16`; then sun8i-mixer, panel, sun4i-drm.
- **KEY DOC FINDINGS** (docs/a523-display-pistes-v8/v9/v10): stock CPU_TRI3=0, stock GINT0=0x00008A02 (flags VBLK+TRIF+FSYNC set, enables 0) — stock completes frames with TRI3=0 and TRI_FINISH+FSYNC firing, polled. Our CPU_IF bit1 TRIGGER_START never self-clears = trigger request never CONSUMED (acceptance condition unmet) — single root event seen as bit1-stuck + rd_flag-never + no counter IRQ. v10: DE size macro transpose was a real bug, already fixed in our build (live DE size 0x04ff02cf portrait-correct). v10 T3: vendor RCQ kick is per-frame from IRQ path, GLB_CTL 0xd1 matches ours.
- **Current blocker chain**: panel LP init flaky → DDIC may stay in sleep → DSI video FSM parked → TCON trigger never accepted (bit1 stuck) → no TRI_FINISH → vblank wait timed out → backlight only. the community port's tree works cold with same regs, so remaining gap is behavioral in our DSI/TCON driver code (accumulated experiment patches), not register values.

## Addendum 38 (2026-11-28 ~later: shutdown/reboot quirk)

- **Observed**: over ssh, `shutdown && exit` powers the device down, but it **reboots a few seconds later** — had to turn it off manually. **Correction: the device was NOT attached to the USB charger** (user), so plain VBUS plug-in boot is ruled out as the confirmed cause. Remaining hypotheses: (a) VBUS from another source (laptop USB cable still connected?), (b) AXP717 wakeup source other than VBUS — RTC alarm or PEK — check wakeup enables (AXP regs ~0x2x, /sys/class/wakeup/*/event_count, /proc/interrupts axp lines) and the boot reason after it happens again, (c) gamepad MCU asserting power-on, (d) u-boot auto-booting again if the kernel exits without a clean PMU poweroff (cmdline has panic=10 — a panic would reboot after 10 s, check dmesg for panic on next occurrence).
- To power off for real: hold the power button; if it still reboots, capture `dmesg | tail` after the unexpected reboot to see the wake reason.
- Note for sessions: `ssh root@192.168.1.93 'echo b > /proc/sysrq-trigger'` reboots are fine (that's intended).

## Addendum 39 (2026-11-28 ~11:00: DISPLAY FRAME LOOP SOLVED AT COLD BOOT 🎉)

- **Working cold boot**: panel init `accum_err=0`, DSI INST 0x2f0=0x00300002 (instru 3 = HSD looping, stock-like), DSI video line counter advancing (DSI-VID line=3,342,1017,...), TCON curline advancing, GINT0=0x08008201 (FSYNC bit9 + VBLANK_INT bit15 firing), irq471 at ~63 Hz, **0 vblank-wait timeouts, 0 flip_done timeouts**. fbcon up on fb0.
- **The three fixes that unlocked it** (all in /tmp/w74 → compiler tree → device):
  1. panel-trimui-smart-pro-s.c: the community port 0057 vendor er68576 init table + 0058 keep-configured semantics + **per-command retry loop (6 attempts) in trimui_panel_replay** — the A523 DSI LP FSM completes a transfer only ~50% of the time, and retries (without abort) get the whole 25-command table through (accum_err=0). PRIVACY: 0057/0058 stay local until the community port's release.
  2. sun6i_mipi_dsi.c: (a) dcs_write_short now WAITS for completion; (b) inst_abort/inst_commit use raw regmap_write (update_bits elides no-change writes when INST_ST reads 1); (c) NO inst_abort on timeout anywhere (the abort permanently wedges the A523 FSM); (d) paced wait extended to 50×20 ms; (e) **after panel enable, re-init the DSI engine cleanly (CTL toggle + inst_init + bank1) before DSI_START_HSD** — this was the key cold-boot fix: the init's LP traffic wedges the FSM and HSD never runs without the re-init. Modules: sun6i_mipi_dsi.ko 65abed34, panel-trimui-smart-pro-s.ko 5104ca5e.
  3. load-gpu.sh: phy-sun55i-dsi-combo.ko with hs_clk_cont_bit=28 (stock TX_CTL bit28, not 26), ana0_override=0x77, ana4_override=0x84363538; a523_prepare_trigger=1; sun4i-tcon cpu_trigger_start=1 cpu_tri_int=0 vblk_pace=0 retrig_period_ms=16.
- Blank/unblank also works as a runtime recovery (re-runs encoder enable; with panel configured, prepare is skipped → clean HSD start).
- Note: this boot came up on Tailscale only (LAN ssh timed out, 192.168.1.93 unreachable) — wifi-up flakiness worth a look.
- Remaining display polish: TRI_FINISH (bit11) still not observed (vblank counted via VBLANK_INT bit15 instead — works); 0061/0074-0076/full-0078 port still pending (frame pacing/tearing); DSI 2e0 stays 0 (video line reg unused in this mode); visual confirmation of actual pixels on the glass pending user check.

## Addendum 40 (2026-11-28 ~11:30: DE size transpose fix — the "no pixels" root cause)

- User confirmed: only backlight, no content, even with the frame loop at 63 Hz. Root cause: **SUN55I_DE_OUT_SIZE was transposed**. v10's claim "BSP = (h-1)<<16|(w-1)" was BACKWARDS: TCON0_BASIC0 has X in bits[27:16] (header-confirmed), and the stock oracle shows the working 720x1280 pipeline uses 0x02cf04ff everywhere (DE-top 0x5008108, BLD out 0x528108c, TCON BASIC0 0x55020048). Our macro produced 0x04ff02cf = 1280x720 into a 720x1280 TCON → no pixels decoded.
- Fix: SUN55I_DE_OUT_SIZE(w,h) = ((w-1)<<16)|(h-1). sun8i-mixer.ko 865a2762 deployed; after reboot all size regs read 0x02cf04ff == stock, 0 vblank/flip timeouts, frame loop at 63 Hz, init replay accum_err=-110 on one command this boot (retry loop mostly works; FSM survived — video engine still started, DSI-VID line advancing).
- Modules now on device: sun8i-mixer 865a2762 (size fix + 0073/0078), sun6i_mipi_dsi 65abed34 (wait/no-abort/raw-edges/re-init-before-HSD), panel 5104ca5e (vendor table + retries).
- Pending: visual confirmation of pixels on the glass (user checking).

## Addendum 41 (2026-11-28 ~12:40: display — big progress, one blocker left)

- **Fixed this session** (all deployed on device, modules in /boot/mods.tgz):
  - **Panel reset polarity**: bringup.dts panel reset-gpios flag was 0x00 (ACTIVE_HIGH); PD22 drives an active-low DDIC reset → panel was held in reset after prepare. Changed to 0x01 (GPIO_ACTIVE_LOW) → bringup-new10.dtb md5 a1933c68, active at /boot. gpio-118 now "out hi ACTIVE LOW" (released).
  - **DE size transpose**: SUN55I_DE_OUT_SIZE was (h-1)<<16|(w-1); correct A523 encoding is (w-1)<<16|(h-1) (same as TCON BASIC0 X-high). Now all size regs = 0x02cf04ff == stock. sun8i-mixer.ko 865a2762.
  - **Panel init**: vendor er68576 table (0057) + 0058 semantics + 20-attempt retry loop with 50 ms spacing in trimui_panel_replay; debug probes gated behind probe_en=0 default. Cold-boot init now accum_err=0 reliably and fast (~1 s). panel .ko 7db28955.
  - **DSI driver** (sun6i_mipi_dsi.ko 65abed34): dcs_write_short waits for completion; inst_abort/commit use raw regmap_write (update_bits elides when INST_ST reads 1); NO inst_abort on timeout anywhere (abort permanently wedges the A523 FSM); paced wait 50×20 ms; after panel enable, full engine re-init (CTL toggle + inst_init + bank1) before DSI_START_HSD.
  - **TCON** (sun4i-tcon.ko b17b0fa8): removed the per-arm DSI inst re-pulse (it wedged the FSM); vblank IRQ handler now re-arms the CPU-IF trigger on VBLANK_INT too (TRI_FINISH never fires on this panel; VBLANK_INT bit15 fires at ~63 Hz).
  - load-gpu.sh: phy hs_clk_cont_bit=28 ana0_override=0x77 ana4_override=0x84363538 (PHY regs now match stock oracle exactly); a523_prepare_trigger=1; tcon cpu_trigger_start=1 cpu_tri_int=0 vblk_pace=0 retrig_period_ms=0 retrig_disable=0.
- **Proven working at cold boot**: panel init clean, DE layer latched (0x051c1000 ATTCTL=ff000403, mbsize 02cf04ff, pitch b40, laddr 44100000), DSI video engine runs right after enable (DSI-VID line advancing, fifo=61440 FULL, INST 0x2f0=0x00300002 instru-3 looping), TCON curline advancing, GINT0=0x08008201, 0 vblank/flip timeouts, fbcon 90x80 on fb0.
- **REMAINING BLOCKER**: the DSI instruction FSM parks ~1 s after boot (2f0→0, 2e0→0, fifo→0) and nothing revives it short of reboot; TCON keeps scanning (trigger re-armed via vblank IRQ + watchdog) but the DSI never transmits again → glass stays at backlight-only. Panel PHY/supplies/reset/DE/TCON/DSI regs all match the stock oracle, so this is behavioral: sustaining the DSI video FSM loop across the idle transition (vblank disabled at ~t=20 when DRM goes idle).
- **Next step**: find why the FSM stops after the first enable (likely the vblank-disable at idle stops the per-frame DSI kick; vendor re-kicks dsi per frame from the counter IRQ). Options: keep a per-frame DSI engine kick from the vblank IRQ that does NOT wedge (maybe full re-init each frame is too heavy — try re-writing JUMP_SEL + INST_ST pulse only), or run the FSM in AUTO/continuous mode (CPU_IF bit17) so it free-runs without per-frame kicks.
- Privacy: 0057/0058-derived code stays local (not committed to public repo) until the community port's release. Our own fixes (size macro, reset polarity, DSI wait/no-abort) are commitable.

## Addendum 48 (2026-11-28 ~23:30: phys0 driver rewrite deployed, then pause)

- **phys0 rewrite DONE** (per stock pipe: fb → phys0 overlay fmt code 0 → blender → port2chn → TCON 8080 CPU-IF → DSI):
  - `/tmp/w74/sun55i_de.c`: `SUN55I_DE_OVL_UI_PHYS_CHN 6→0`, `LOGIC_CHN 2→0`, `OVL_BASE 0x1c1000→0x101000`, `VSU_BASE →0x104000`, `TFBD_BASE →0x105400`, `AFBD_BASE →0x105000`, `CCSC_BASE →0x100800`, `CDC_BASE →0x108000`; UCH2CORE mux hardcoded 0 (stock 0x05008024=0); port2chn = `(0<<0)|(1<<4)|((PHYS_CHN+2)<<8)|(9<<12)|(0xa<<16)` = **0x000a9210** (port2 ← phys0); BLD ROUT = `ROUT(0,LOGIC_CHN)|0x00fffff0` = **0x00fffff0** (stock).
  - `/tmp/w74/sun8i_mixer.c:476`: primary plane `sun8i_ui_layer_init_one(..., 0, 0, 1, ...)` → layer->channel=0, matches PHYS_CHN check at sun55i_de.c:1472.
  - Built clean on compiler-rock3b, `sun8i-mixer.ko` (389792 B, 2026-11-28 22:02) deployed to device, rebooted via mods.tgz + sysrq.
- **Boot verified**: `sun55i_de: enable 720x1280 size=02cf04ff port2chn_mux=000a9210`; RCQ-RB `hw_laddr=44100000 hw_attctl=ff000403 kicked=1 use_rcq=1` (×2); DSI FSM live: 2f0=0x00300002, 2e0=0xe7, 2f4=0xf0000000; fb0/blank auto-flipped to 4 again (known issue), flipped back to 0, fb filled white (3686400 B dd ok).
- **Panel visual result NOT confirmed**: device went unreachable (Tailscale 100.80.96.57 + LAN 192.168.1.93 both down ~3 min after the white fill; possibly the shutdown→auto-reboot quirk or wifi drop). User was watching the glass at the time — ask them what the panel showed (black / grey+scanlines / white / fbcon).
- **NEXT SESSION PLAN**:
  1. Power on, check serial console; get ssh back (Tailscale or LAN 192.168.1.93); `dmesg | grep sun55i_de` to confirm phys0 boot; user watches panel during cold boot (first 40 s: black→?).
  2. If still grey+scanlines: diff phys0 block regs (0x05101000 OVL, attctl 0x0510100c) vs stock oracle docs/STOCK-DSI-REGISTERS.md; check whether UI ch0 has a VSU at 0x05104000 in stock (our driver always programs VSU — may be absent on phys0 → datapath OVL→BLD direct); verify UCH2CORE/PORT2CHN via poke peek 0x05008024/0x05008028.
  4. Open items: fb0/blank auto-flip to 4 at t≈42 s; fan lowest-speed spin + LED at boot (GH issue docs); shutdown→auto-reboot quirk (only when not on USB charger).
- load-gpu.sh on device: `insmod $M/panel-trimui-smart-pro-s.ko probe_en=1 init_hs=0 mode_clock=62000`.
- Deploy procedure: scp .c → compiler /root/rebase-7.4-rc1/drivers/gpu/drm/sun4i/, rm .o/.cmd/.ko, `make -j16 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules`, scp sun8i-mixer.ko → device /lib/modules/7.4.0-rc1-dirty/, tar czf /boot/mods.tgz, sysrq-b reboot. Never rebuild Image.

## Addendum 49 (2026-11-28 ~23:50: full review of the community port's 0001-0078 patch set; plan for next session)

Source: /home/dio/Downloads/the community port-private/extracted/trimui-smart-pro-s-patches-7.2/ (todos/ = 0001-0078). His sun55i_de backend itself is public at github.com/the community port/orangepi-4a-mainline (patches/, 6.18).

**Key correction found by the review — the mux encodings are chn_id-space, the register bases are hw-channel-space:**

- Stock full dump (docs/STOCK-DE-DISPLAY-FULLDUMP-2026-10-22.txt): active OVL block is **0x05101000** (attctl=0xFF008003, mbsize=0x02CF04FF, pitch=0x1400, 0x05101018=0xFF000000); phys6 block 0x051c1000 is ALL ZERO in stock. DE2TCON 0x05008010=0x000032F1, UCH2CORE 0x05008024=0, PORT2CHN 0x05008028=**0x000A9810**, BLD ROUT 0x05281080=**0x00FFFFF0**.
- So: register bases 0x101000 (hw ch 0) are RIGHT (my phys0 rewrite), but PORT2CHN nibble for port2 must stay **8** (chn_id 6 + 2), not 2. **FIXED in /tmp/w74/sun55i_de.c: port2chn = (0<<0)|(1<<4)|(8<<8)|(9<<12)|(0xa<<16) = 0x000a9810** (the build deployed in Addendum 48 had 0xa9210 — wrong). UCH2CORE=0 and ROUT=0x00fffff0 already match stock. layer->channel=0 vs PHYS_CHN=0 check OK.

**What we already have from ut's display patches (verified in /tmp/w74):** 0011 (DCLK_EN 0xf<<28|div1, sun4i_tcon.c:747), 0035 (dclk /1 explicit, block_space 84, start_delay 315, :753/:867), 0055 (BASIC1-3 + clk_delay 2 in DSI mode, :675-700), 0037 (exact line: hsa=2/hbp=254/hfp=84 + 4-lane vblk pad, sun6i_mipi_dsi.c:765), 0033 init_in_command_mode, 0052 video_start_wait_ms=100, 0053 panel_enable_after_video, 0077/0078 (trigger mode → FRAME_DONE, arm at IRQ without beam gate, sun55i_de.c:2214). NOT yet in: 0061 (count only TRI_FINISH in trigger mode — we count VBLANK_INT, both fire 1/frame so rate is fine), 0074/0075/0076 (arm-target/trailing-blanking/measured-line-period — moot in trigger mode since we arm at TRI_FINISH), 0036 (park disp1 0x32f1 — stock already has 0x32f1, we only rewrite disp0 nibble; low priority), 0013/0067 (tcon-top DSI gate bit17 — we have a523 gate handling already), 0065 (leave DE top muxes alone).

**Most likely root cause of grey+scanlines (ut 0078 commit msg: "cursor drawn half moved and then grey stripes below it"):** arms landing mid-transfer in trigger mode. We already adopted 0077/0078; next step is to verify on device that arms only happen at TRI_FINISH (dbg_arm_now vs arm_gated/arm_forced counters) and that PORT2CHN=0xa9810 (not 0xa9210) is what fixes the routing.

**Fan/LEDs (open items) — ut's DTS facts:** fan = PWM0 ch10 on PB6, 40 us period (25 kHz), PWM_POLARITY_INVERTED, 32 cooling levels, trips on big-cluster + GPU zones (0005); RGB LEDs = 17-LED chain on PH19 LEDC mux 5, led_count=17, output_mode RGB, t0h/t0l/t1h/t1l = 400/850/800/450 ns, LED_RGB_MODE=2, powered by PK18 (led_5v) + PK15 (reg_5v) (0040); PK pins for UART5/7 RX + PWM0 ch7 (0025 — note 0005 says ch10/PB6, 0025 mentions PWM0 ch7 on PK; verify against vendor DT dump in repo docs).

**NEXT SESSION PLAN (in order):**

1. Rebuild sun8i-mixer.ko with the port2chn=0xa9810 fix (files in /tmp/w74), deploy, reboot; user watches cold boot. Check `dmesg | grep "port2chn_mux"` → must print 000a9810.
2. On device: poke peek 0x05008024/0x05008028/0x05281080 → expect 0 / 0xa9810 / 0xfffff0; check OVL block 0x0510100c attctl=ff000403-ish vs stock 0x05101000=0xFF008003; DSI 2f0=0x00300002; fb fill white; ask user what the glass shows.
3. If still grey+scanlines: check arm counters (arm_gated/arm_forced should be 0 in trigger mode), TRI_FINISH counting (0061), and diff every DE33/TCON/DSI reg vs docs/STOCK-DE-DISPLAY-FULLDUMP-2026-10-22.txt systematically (script the diff).
4. Then fan (0005 DT + thermal trips) and LEDs (0040 DT + PK18/PK15 supplies) — build dtb, deploy.

## Addendum 50 (2026-11-28 ~23:40: port2chn=0xa9810 fix built; device down, deploy pending)

- Rebuilt with the corrected port2chn `(0<<0)|(1<<4)|(8<<8)|(9<<12)|(0xa<<16)` = 0x000a9810 in /tmp/w74/sun55i_de.c:1118. `sun8i-mixer.ko` (389792 B, built 2026-11-28 22:23) is on compiler-rock3b at /root/rebase-7.4-rc1/drivers/gpu/drm/sun4i/sun8i-mixer.ko. Build clean.
- Device unreachable at end of session (Tailscale 100.80.96.57 + LAN 192.168.1.93 both down) — **NOT yet deployed**. Next session, with device on: `scp root@compiler-rock3b:/root/rebase-7.4-rc1/drivers/gpu/drm/sun4i/sun8i-mixer.ko root@<dev>:/lib/modules/7.4.0-rc1-dirty/ && ssh root@<dev> 'cd /lib/modules/7.4.0-rc1-dirty && tar czf /boot/mods.tgz . && sync && echo b > /proc/sysrq-trigger'`, wait ~50 s, then `dmesg | grep port2chn_mux` must print **000a9810**.

## Addendum 51 (2026-11-30: ut-patch deep review; what's blocking the panel)

**State of the driver now** (deployed, booting clean): phys6 routing per ut 0073 (OVL_BASE 0x1c1000, VSU 0x1c4000, port2chn=0xa9810, ROUT=0x00fffff2 pipe0->port2, uch2core=0), VSU unity-enabled for 1:1 (ctl=0 gave BLACK on A523 — datapath needs VSU on; ut 0022's bypass was a 4K/T527 case), layer global alpha 0x18=0xFF000000 written, DSI read decode ported from ut 0056.

**Verified live vs stock oracle (docs/STOCK-DE-DISPLAY-FULLDUMP-2026-10-22.txt):** DETOP (0x05008000-2c incl. DE2TCON=0x32f1, PORT2CHN=0xa9810, UCH2CORE=0), BLD (0x05281000/04/08/80/8c/90), TCON-LCD1 (0x05502000-0x168: DCLK 0xf0000001, BASIC0-3, CPU_IF, TRI0/2), DSI host (0x05508000-0x2f8 all match except dynamic 2e0/2f4 + GINT0 0x004), D-PHY (0x05509000-0x140 all match), TCON TOP (0x05500020 bit17). fb white at 0x44100000 == OVL laddr. Panel still grey+scanlines (phys6+VSU) or black (VSU off / phys0).

**What's blocking, per ut's own patches:** the register state is NOT the blocker — everything matches. The remaining suspect is the PANEL's cold-init state: ut boots STOCK u-boot which initializes the panel, and his 0038/0039/0069/0071 are takeover patches for exactly that. His 0058 says it outright: after a full reset+init under a mainline-style driver, this panel "takes the commands (ID/power mode read back fine) but shows no picture, not even the TCON's own test pattern" — only waking from sleep with config kept works. We boot MAINLINE u-boot (panel cold) → our full init runs → panel ends in that no-picture state. Also: DCS reads now return -EIO (0xa5) even with 0056 decode → panel not answering BTA reads, consistent with a bad DDIC state.

## Addendum 52 (2026-11-30, LOCAL ONLY): eMMC stock-u-boot handover plan in progress

- Ported takeover patches into /tmp/w74: panel 0038/0039/0050 (boot_on via reset level, hold supplies, treat as configured), dsi 0069, tcon 0071, tcon-top 0067, phy 0068, DE 0070 (struct members added in sun4i_tcon.h/sun55i_de.h on compiler). Built clean; modules deployed to SD /lib/modules + mods.tgz.
- Also: dts now sets DSI1 mod clk 150 MHz (live 100 MHz, CCU-rounded; vendor 150) — bringup-new11.dtb deployed as the bringup dtb on SD.
- eMMC p1 (vfat boot-resource) now holds: uImage (gzip Image @0x40080000), uRamdisk (initramfs-test @0x42000000, busybox + mods.tgz + auto insmod + white fill), bringup.dtb. Boot cmds in /tmp/w74/UBOOT-HANDOVER-CMDS.txt.
- NEXT: SD out, boot stock u-boot, interrupt autoboot, fatload+bootm, watch panel for logo->white transition.

## Addendum 53 (2026-12-01: stock-u-boot handover boot path SOLVED + ut issue-#11 comment of 2026-12-01)

- Handover boot path verified live: stock u-boot 2018.07 from eMMC lands at an interactive `=>` prompt (autoboot key-abort is patched out in TRIMUI u-boot; a LONG boot_normal env var crashes it with a data abort — use chained SHORT vars h1..h6). Vendor bootm REJECTS legacy uImages ("Unsupported Architecture 0x16") — only Android boot images boot (stock p3 is one). No `mmc` partition table on eMMC: load via `fatload sunxi_flash 0:1` (p1 vfat) and `ext4load sunxi_flash 0:6` (p6 UDISK); 0x48000000/0x49000000 are reserved — use 0x44000000 image / 0x60000000 initrd / 0x61000000 dtb.
- Procedure: `ext4load sunxi_flash 0:6 0x44000000 /kexec/boot.img2` → `fatload sunxi_flash 0:1 0x61000000 bringup.dtb` → `setenv bootargs console=ttyS0,115200 earlycon=uart8250,mmio32,0x02500000 cma=128M nowatchdog panic=0` → `bootm 0x44000000 - 0x61000000`. boot.img2 (on p6 /kexec/, md5 af6a98e5) = Android boot v2 image: raw Image @0x40080000, initramfs-test2.cpio.gz @0x60000000, bringup.dtb @0x61000000 (v2 dtb fields), cmdline has nowatchdog panic=0.
- Results: 7.4.0-rc1-dirty boots fully to userspace with the panel initialized by STOCK u-boot (splash alive). Vendor u-boot enables the WDT → kernel reset ~0.4 s after banner ("boot reason=unknow") unless cmdline has nowatchdog. First attempt: initramfs insmod without deps → "Unknown symbol drm_release (err -2)" for sun4i_drm/sun8i_mixer → no fb0; FIXED in initramfs-test2 (3-pass dep-order insmod of all .ko, panel with probe_en=1 init_hs=0 mode_clock=62000, robust `while true; do sh; done`). Handover code confirmed inside modules (sun8i-mixer.ko: sun55i_de+boot_live; sun4i-tcon.ko: sun4i_tcon_boot_live; sun6i_mipi_dsi.ko: "taking over the link left running by the boot loader"; phy: "taking over the DISPLL"). NEXT: boot boot.img2 → expect clean lsmod, fb0, white panel ~10 s in = handover works.

## Addendum 54 (2026-12-02, handover boot.img8: dep-order fix verified, fb0 still missing)

- Root cause of the "no fb0" in handover boots found: STALE drm modules in mods.tgz + wrong load order. Module.symvers on compiler /root/rebase-7.4-rc1 (vermagic 7.4.0-rc1-dirty, DRM=m, FBDEV_EMULATION=y): drm_client_lib exports drm_fb_helper_*/drm_client_setup and needs drm_kms_helper (drm_fbdev_emulation, drm_gem_fb_get_obj...); drm_dma_helper defines drm_fbdev_dma_driver_fbdev_probe/drm_fb_dma_*/drm_gem_dma_* and needs drm_client_lib. Correct order: drm.ko → drm_kms_helper.ko → drm_client_lib.ko → drm_dma_helper.ko → drm_panel.ko → crc-ccitt → libarc4 → rfkill → sun6i-dma → sun8i_thermal → phy-sun55i-dsi-combo → sun8i_tcon_top → sun6i_mipi_dsi → sun4i-tcon → sun8i-mixer → sun4i-drm → pwm*/led* → panel-trimui (probe_en=1 init_hs=0 mode_clock=62000).
- Fresh mods.tgz rebuilt from rebase-7.4-rc1 core modules + our local patched display .ko (sun8i-mixer, sun4i-tcon, sun6i_mipi_dsi, phy, panel), md5 fea7bdab. initramfs-test8 (init: markers + rc= per insmod + devmem port2chn/tcon + white fill + setsid cttyhack sh on /dev/ttyS0), boot.img8 md5 95680951123838234f94847648a57971, staged via STOCK boot (run boot_stock; bootm 0x44000000; ssh root@192.168.1.120 stock 5.15.147; scp to /dev/mmcblk0p6 /kexec/) — avoids the SD dance.
- Result (boot.img8 via stock u-boot handover, loglevel=7 ignore_loglevel): kernel boots fully, ALL insmod rc=0, zero Unknown-symbol errors. BUT /sys/class/graphics/fb0 still absent → fbdev not created → panel takeover still not producing a frame. Serial shell from initramfs does NOT answer (PID1 has no console; sh on /dev/ttyS0 not reading — markers via /dev/kmsg only). Live dump at marker: port2chn + tcon_ctl=0x81000020 captured but serial garbled.
- Serial tty mangles multi-command bursts: send ONE u-boot command per write and wait for the '=>' prompt to return before the next; bootm without that hangs silently.
- TODO next session: get fb0 (check panel-trimui probe path / connector enable under handover), then white fill → panel solid white = handover works; apply ut's port2chn=0x9810 (vs our 0xa9810) and drop per-frame cpu_if_retrigger (write CPU_IF once); diff live regs vs docs/ut-gist-20261201/A-frontend-drawing.txt.

## Addendum 55 (2026-12-02, remote session at work: boot.img9 staged for tonight's serial handover boot)

- Device reachable only via mainline SD boot + tailscale (100.80.96.57); stock boot has no tailscaled. Push path for big files: tailscale relay stalls on 62 MB scp — instead scp only `hdr9.bin` (2 KB header page) + `initramfs-testN.cpio.gz` (~6.7 MB) and assemble boot.imgN ON the device from the raw `Image` + `bringup.dtb` already in /mnt/udisk/kexec/ (script /tmp/w74/mk9.sh: pad each section to 2048, `cat hdr k r d > boot.imgN`); md5 verified vs local build.
- boot.img9 (md5 cc7de20b2a49516eee48f8367e430a2b) on eMMC p6 /kexec/boot.img9 = Nov-26 Image + initramfs-test9 + bringup.dtb, cmdline `... nowatchdog panic=0 loglevel=7 ignore_loglevel`.
- initramfs-test9 changes: insmod stderr captured to kmsg markers (`inserr:`), rc per module, dmesg tail dumped (`K:`), per-connector drm status, devmem dumps (port2chn 0x05008028, tcon 040/060/160/164/168), white fill only if fb0 exists, shell loop `setsid cttyhack sh` on /dev/ttyS0.
- Module params this boot (all verified to exist in the .ko): sun4i-tcon `cpu_trigger_start=0 cpu_if_auto=1 retrig_disable=1 vblank_update=0 a523_stock_trigger=1` (ut's "CPU_IF once, TCON autonomous" lead), sun8i-mixer `port2chn_mux=0x9810` (ut's correction vs our 0xa9810), sun6i_mipi_dsi `a523_prepare_trigger=1`, panel `init_hs=0 mode_clock=62000` (probe_en does NOT exist in panel .ko — removed).
- Source change: sun55i_de.c default port2chn mux now 0x9810 (dropped the 0xa<<16 nibble) in /tmp/w74/sun55i_de.c AND on compiler /root/rebase-7.4-rc1/drivers/gpu/drm/sun4i/sun55i_de.c:1146.
- Serial boot recipe (home, SD OUT): power on → at `=>` send ONE command per write, wait for `=>` to return:

  `ext4load sunxi_flash 0:6 0x44000000 /kexec/boot.img9` → `fatload sunxi_flash 0:1 0x61000000 bringup.dtb` → `setenv bootargs console=ttyS0,115200 earlycon=uart8250,mmio32,0x02500000 cma=128M nowatchdog panic=0 loglevel=7 ignore_loglevel` → `bootm 0x44000000 - 0x61000000`. Watch for [M] markers; success = `fb0:` line with a size + `white fill done rc=0` + panel solid white.

- Note: mainline SD boot (kernel #7 Nov 16) DOES create fb0 + attaches panel (grey+scanlines visually) — so fb0 creation works on cold-panel mainline; the handover initramfs boot losing fb0 is specific to that path (to investigate via the K: dmesg dump in test9).

- Agent `ut-tree-review`: public ut repo has only Orange Pi 4A HDMI; the er68576 port is the private 7.2 series. Key conclusions: er68576 must NOT be reset+re-inited while VCC-LCD stays on (0058/0051: ACKs commands but no picture); working paths are boot-loader takeover (0038/0039/0067-0071) or sleep-out wake (0x11+120ms+0x29+20ms); stock TrimUI u-boot inits the panel via built-in lcd=er68576 table (0057). Cold-boot-critical values: TCON DCLK /1 field=1, block_space 84, start_delay 315, full BASIC1-3 + clk_delay 2 (0035/0055), DSI GATE_SRC bit17 (0013), LCD_DCLK_EN=0xf (0011), DISPLL 0x27f04583/0x006f1481/0x80032800 @372Mbit (0031), VIDEO_MODE cleared during panel init else DCS -110 (0033), line=htotal*3 HSA=2 (0037), vendor mode 844x1309@62MHz (0018).
- Agent `port-handover`: ut 0067-0071 ported into /tmp/w74 sources (dsi boot_handover takeover block in encoder_enable, tcon_top gate wrap, phy boot_running skip PLL/power_on, tcon boot_live skip reset/clk/flush on first takeover, de boot_live skip RST_BUS_DE). PENDING: boot_live/boot_handover struct fields still need to be added to sun4i_tcon.h/sun55i_de.h copies.
- boot.img10 handover boot (md5 92a41c35): ALL insmod rc=0 incl panel, but NO /sys/class/drm/card0. Verified bringup.dtb (crc 01402d4a) is fully wired: display-engine node okay, mixer/tcon/dsi ports+endpoints, dsi@5508000 panel@0 trimui,smart-pro-s-panel reset PD22 — so missing card0 is NOT a dtb graph issue. Live stock-u-boot state confirmed via devmem: port2chn=0x00009810 (ut was right), tcon060(CPU_IF)=0x10010005, tcon040=0x81000020, tcon160=0x005402CF, tcon164=0x02CB04FF, tcon168=0x013B000A. NEXT: initramfs init should dump FULL `dmesg | grep -iE 'sun4i|drm|display|deferred|probe|panel|dsi|tcon|mixer'` (not tail -60) to see why sun4i-drm never binds display-engine in the initramfs boot (works on SD boot kernel #7).

## Addendum 57 (2026-12-02 late, ROOT CAUSE of missing card0 in handover boots: vendor bootm always passes its OWN dtb)

- Kernel always logs `Machine model: sun55iw3` = vendor dtb, never ours ("Trimui Smart Pro S") — proven via `fdt print / model`. Vendor bootm IGNORES the 3rd bootm arg, `fdt_addr_r` env, `fdt addr`, and `setenv working_fdt` — it always uses its internal working_fdt.
- `printenv`: `fdtcontroladdr=7baa4e28`; boot log shows `change working_fdt 0x7baa4e28 to 0x7ba74e28` (relocated). fatload to 0x7ba74e28 is refused ("would overwrite reserved memory"); fatload to 0x7baa4e28 silently no-ops. So we cannot overwrite working_fdt via fatload.
- Consequence: sun4i-drm never binds (vendor dtb has no matching display-engine graph) → no card0/fb0 in ALL handover initramfs boots. On SD boot mainline u-boot passes our dtb → card0+fb0 work (but grey+scanlines).
- Working boot.img11 recipe (all loads verified): ext4load p6 /kexec/boot.img11 → 0x44000000; fatload p1 bringup.dtb → 0x61000000; setenv bootargs ...nowatchdog...; bootm 0x44000000 - 0x61000000. One command per write, wait for quiescent `=>`.
- NEXT IDEAS for the fdt override: (a) dump vendor working_fdt via `fdt addr`+`fdt print` (or fatwrite to p1) and either patch compatibles in place with `fdt set` at the prompt, or craft our dtb to ALSO contain vendor-compatible nodes; (b) find bootm's fdt selection in uboot-vendor.dis (strings: `working_fdt`@0xc1c26, `change working_fdt 0x%lx to`@0xae2f6, `Android's image name`@0xa8e56, env default `fdt_addr_r=0x4FA00000`); (c) mmc raw read to overwrite working_fdt bypassing the reserved check; (d) check if vendor bootm honors image-embedded dtb when header dtb fields are set differently.
- boot.img11 md5 d1d9df6507be9b5fd574cd51fadd2082 on eMMC p6; modules all rc=0; stock-u-boot live regs: port2chn=0x00009810, CPU_IF=0x10010005, tcon040=0x81000020, tcon160/164/168=0x005402CF/0x02C204FF/0x013B000A.

## Addendum 58 (2026-12-04, fdt-override progress + panel observation)

- Panel observation: STOCK boot splash (SD out, vendor u-boot+kernel) shows a WHITE VERTICAL BAND on the right side — so the band is panel/fb geometry present even in vendor's own display, not caused by our driver.
- Vendor bootm fdt override: bootm ignores bootm fdt arg, fdt_addr_r, fdt addr, fdtcontroladdr content, working_fdt env. Live vendor dtb sits at 0x7ba74e28 this boot (fdt print showed sun55iw3 there before overwrite). Overwriting 0x7ba74e28 via `mmc read <addr> 0x1000 <hex-count>` (LBA 0x1000 = unallocated eMMC gap before p1@0x12000) WORKS (magic d00dfeed verified with md.b) — but bootm then fails with `fdt_initrd: FDT_ERR_NOSPACE` + `/chosen node create failed` when the dtb has little slack. Fix in progress: pad dtb in memory at prompt (fatload bringup.dtb→0x65000000, `mw.l 0x65000004 0x48f9f` totalsize, `mw.b 0x65008fa0 0 40000` zero pad), mmc write to LBA 0x1000, mmc read over 0x7ba74e28 + 0x7baa4e28, bootm. NOTE: mmc count args are HEX (0x68=104 blocks); fatload of the dtc -p padded FILE fails everywhere (BADMAGIC after load) — pad in memory instead.
- Vendor dtb display nodes: /soc@3000000/sunxi-drm "allwinner,sunxi-drm" (okay, has logo/route), de@5000000 "allwinner,display-engine-v350" (ports empty), disp@5000000 "allwinner,sunxi-disp", vo0@5500000 "allwinner,tcon-top0", tcon1@5502000 "allwinner,tcon-lcd", dsi1@5508000 "allwinner,dsi1" + panel@0 "allwinner,virtual-panel", phy@5509000 "allwinner,sunxi-dsi-combo-phy1". All status okay, graph wired via remote-endpoints.

## Addendum 59 (2026-12-04 late, fdt-override recipe nearly solved — pausing)

- SOLVED mechanics for getting OUR dtb into the handover boot: vendor bootm always uses its internal working_fdt (ignores bootm fdt arg / fdt_addr_r / fdt addr / fdtcontroladdr content). Live vendor dtb sits at 0x7ba74e28 (also fdtcontroladdr=0x7baa4e28). Overwrite via RAW mmc (bypasses the reserved-mem refusal of fatload): eMMC = `mmc dev 2` (dev 0 = SD); gap LBA 0x1000 (before p1@0x12000) is safe scratch; counts are HEX.
- Recipe at `=>`: fatload bringup.dtb → 0x65000000; pad IN MEMORY (fatload of a dtc -p padded FILE fails everywhere with BADMAGIC — pad in memory): `mw.l 0x65000004 <totalsize>` + `mw.b 0x65008fa0 0 <pad>`; `mmc write 0x65000000 0x1000 <blocks>`; `mmc read 0x7ba74e28 0x1000 <blocks>` (+ 0x7baa4e28); `fdt addr 0x7ba74e28; fdt print / model` must show "Trimui Smart Pro S"; then ext4load boot.img11, setenv bootargs (nowatchdog!), bootm.
- CONSTRAINT: working_fdt slot at 0x7ba74e28 ends at reserved region 0x7bb7c000 → max ~128 blocks (0x80) ≈ 64KB. dtb 36767B = 72 blocks fits; pad to totalsize 0xff9f (128 blocks = 0x80) for chosen/initrd slack. Larger reads (0x91f) HANG u-boot — do not exceed 0x80 blocks.
- Earlier NOSPACE hang: dtb had too little slack for bootm's /chosen+initrd fixups. With 0xff9f totalsize it should fit. If still NOSPACE, reduce our dtb (drop nodes) to leave more slack.
- boot.img11 (md5 d1d9df65) on p6 /kexec/; LBA 0x1000 currently holds a 256KB-padded dtb (rewrite with 0xff9f version next session).
- Panel: stock splash shows a white vertical band on the right even in vendor boot (addendum 58) — panel/fb geometry, not our driver.
- NEXT SESSION: run the recipe above; watch for `Machine model: Trimui Smart Pro S` + [M] markers: hope for card0/fb0 + `white fill done` + solid white panel (handover success).

- Our port already covers this (kernel/patches 0021/0022/0023 from the community port series, committed): two-segment calc_temp (SENSOR_DATA_CODE 1991, low/high offset+scale), GPU->NPU channel trick, 4-sensor calibrate from SID 0x38-0x4c, DDR THS variant ("allwinner,sun55i-a523-ths-ddr"), NPU guard, optional data-ready IRQ (polling fallback). bringup.dts has both ths nodes.
- Action when upstreaming: diff our 0021-0023 against v7 4/5+5/5 to align naming/cells; no blocker for the display work.

## Addendum 61 (2026-12-05, SD-boot live debugging vs ut gist A — several real bugs found & fixed, panel still black)

- Tooling: static aarch64 `dump` (read/write /dev/mem ranges, `w addr val`) + `modeset` (raw DRM SETCRTC disable/enable) built on compiler-rock3b (x86 host, use aarch64-linux-gnu-gcc), scp'd to device /tmp (wiped on reboot). Note: direct /dev/mem WRITES to blender (0x05281xxx) and D-PHY (0x05509004) pages cause SIGBUS — RCQ-only/analog regs; don't poke them live.
- Root-cause candidates found by diffing live regs vs ut gist A (docs/ut-gist-20261201/A-frontend-drawing.txt, WORKING 7.3.6 dump):
  1. DE33 size regs were FIELD-SWAPPED in sun55i_de.c: SUN55I_DE_OUT_SIZE wrote (w-1)<<16|(h-1)=0x02cf04ff, but vendor BSP v35x (de_bld_type.h bld_size_reg, de_ovl_type.h mbsize/win_size, de_top.c de_top_set_out_size) is width-LOW/height-HIGH = 0x04ff02cf — matches mainline SUN8I_MIXER_SIZE and ut gist A (DE-top 0x108, BLD out_size 0x8c). FIXED. (TCON BASIC0 uses the opposite order — do not mix.)
  2. Blender rout_ctl had `| 0x00fffff0u` garbage → 0xfffff2; vendor de_bld_set_pipe_ctl writes only enabled pipes (ut A = 0x32). FIXED to ROUT(0, UI_LOGIC_CHN)=0x2.
  3. D-PHY TX_CTL 0x004 HS_CLK_CONT was BIT(26); mainline/vendor capture = BIT(28) (ut A 0x10000000). With bit28 the DSI video line counter (0x2e0) STARTS MOVING (was stuck at 1). Also ANA4 0x5c stock = 0x84363538 (was 0x844635ee). FIXED in phy-sun55i-dsi-combo.c (defaults; params hs_clk_cont_bit/ana4_override exist).
  4. CPU_IF 0x060: ut working = 0x10400005 (bit22 read-only/set-by-hw, FIFO_EN|TRI_EN, no FLUSH, no TRIGGER_START pulse). Changed arm/mode_set to write MODE_DSI|BIT(22)|FIFO_EN|TRI_EN and cpu_trigger_start default N. NOTE: a523_trigger diagnostic path now rejects -5 because BIT(22) doesn't read back — falls through to dsi_video path which writes 0x10000005 (fine).
- Modules rebuilt on compiler /root/rebase-7.4-rc1 (M=drivers/gpu/drm/sun4i + drivers/phy/allwinner), vermagic 7.4.0-rc1-dirty matches, deployed to device /lib/modules/7.4.0-rc1-dirty/ (backups .bak*): sun8i-mixer.ko (1ae5c055), phy-sun55i-dsi-combo.ko (d6641379), sun4i-tcon.ko (beb2ac8a).
- Current live state after all fixes: DSI 0x2e0 line streams, TCON 0xfc line moves, vblank IRQ 63Hz, fb0 phys 0x44100000 = red, layer attctl=ff000403 (fmt=4=XRGB8888 ok), pitch 0xb40, laddr ok, VSU passthrough ok (hstep/vstep 0x100000 at 0x88/0x8c), BLD en=0x101 rout=0x2 out_size=0x04ff02cf, DE-top 0x108=0x04ff02cf. BUT panel still BACKLIGHT ONLY (black).
- DCS reads work during prepare (ID e8 85 76 = ER68576) but ALL DCS reads/writes fail -EIO/-110 once video starts — the DSI instruction FSM wedges in video mode, so 0x23 ALLPON can't be sent at runtime. dpms sysfs is 0444 (can't DPMS via sysfs); /tmp/modeset disable triggers phy_power_on=0 but the ioctl hangs (flip wait never completes).
- Remaining diffs vs gist A: TCON-TOP 0x20 (A=0x00020000, ours 0x00030000 extra bit16), TCON FRM seed regs 0x14-0x2c (A has 0x11111111.. patterns), TCON 0x160/0x164 CPU_TRI (A=0x005302cf/0x023704ff), TCON 0x1f0 safe_period (A=0x0bb80003, ours 0), DSI 0x048 INST_JUMP_CFG (A=0x63f07602 vs ours 0x100700f4), DE-TOP 0x100 GLB_CTL (A=1, ours 0xd1), BLD fcolor (A=0, ours 0xff000000), CCU misc. Mixer 0x05100000 reads all-zero.
- NEXT: suspect panel needs display-on AFTER video (variant panel_enable_after_video=true calls drm_panel_enable post-video but our panel has no .enable op — 0x29 only sent in prepare). Try adding .enable sending 0x29 (and maybe .disable 0x28) to panel-trimui-smart-pro-s.c. Also compare TCON FRM/CPU_TRI/safe_period writes vs ut patches; check why a523_trigger path rejects (BIT22 read-back) — maybe drop BIT22 from the verify mask.

## Addendum 62 (2026-12-05 late, PAUSE — resume with serial handover attempt, option a)

- Session result: 4 real display bugs fixed & verified in live regs (addendum 61): DE33 size field order (0x04ff02cf), blender rout 0x2, D-PHY HS_CLK_CONT bit28 + ANA4 0x84363538 (DSI video line now streams), CPU_IF 0x10000005 no pulse. Panel driver now also sends 0x29 in .enable (times out -110 in video mode, prepare's 0x29 is the one that lands). Panel STILL backlight-only on cold SD boot; DCS cmd channel wedges (-110) once video runs, so no runtime 0x23 ALLPON test possible; dpms sysfs is 0444; /tmp/modeset disable hangs on flip wait.
- Modules on device /lib/modules/7.4.0-rc1-dirty/ (backups .bak*): sun8i-mixer.ko 1ae5c055, phy-sun55i-dsi-combo.ko d6641379, sun4i-tcon.ko beb2ac8a, panel-trimui-smart-pro-s.ko 54cfce59. Sources in /tmp/w74/*.c (synced to compiler /root/rebase-7.4-rc1: sun4i dir + drivers/phy/allwinner + drivers/gpu/drm/panel).
- leow149 A133 leads checked: sysctl 0x03000004 bit24 already 0 on A523 (not the SRAM shadow issue); panel rails cldo4 3.3V + vcc-1v8-io 1.8V enabled; bldo4/vcc-dsi unwired but vendor dsi node doesn't use it either.
- Leading hypothesis (addendum 51, ut 0058): cold full init leaves ER68576 in no-picture state; register state matches ut's working gist A, so the blocker is the PANEL cold-init state, not regs. => RESUME WITH OPTION (a): stock-u-boot handover boot via addendum-59 fdt-override recipe (SD out, power-cycle, serial at =>; fatload bringup.dtb→0x65000000, mw.l 0x65000004 0xff9f + mw.b 0x65008fa0 0 7000, mmc write 0x65000000 0x1000 0x80, mmc read 0x7ba74e28 0x1000 0x80 + 0x7baa4e28, fdt print / model must show Trimui Smart Pro S, ext4load sunxi_flash 0:6 0x44000000 /kexec/boot.img11, setenv bootargs console=ttyS0,115200 earlycon=uart8250,mmio32,0x02500000 cma=128M nowatchdog panic=0 loglevel=7 ignore_loglevel, bootm 0x44000000 - 0x61000000). One command per write, wait for quiescent =>. Counts are HEX; max 0x80 blocks.
- IMPORTANT: rebuild boot.img12 with CURRENT fixed modules (mods.tgz from compiler /root/rebase-7.4-rc1 fresh core modules + /tmp/w74 display .ko) before the handover attempt — boot.img11 on eMMC p6 /kexec/ still has the old modules. Assemble on-device via mk*.sh pattern (scp only hdrN.bin + initramfs cpio.gz, cat hdr k r d).
- If handover gives picture: diff regs vs gist A, then rotation=270 (Tisserand sun4i-dsi orientation patch) + white right band (present even in stock). If still black: continue cold-boot diff (remaining gist-A diffs listed in addendum 61).
- Todo list saved in session: (1) handover attempt, (2) rebuild boot.img with current modules, (3) post-picture cleanup, (4) cold-boot fallback, (5) fan/LEDs + shutdown-reboot quirk, (6) no dev mails on GH.

## Addendum 63 (2026-12-06 night, handover boot works mechanically; two memory bugs fixed; panel still backlight-only — DSI video FSM disarmed on takeover path)

- Handover boot (vendor u-boot -> bootm boot.img) now reaches a full DRM stack: `bound mixer/tcon-top/tcon/dsi`, `Attached device smart-pro-s-panel`, `card0-DSI-1 connected/enabled`, `fb0: 720,1280`, `white fill done rc=0`. Two memory bugs were the blockers, both fixed by in-RAM patching at the vendor `=>` prompt (no rebuild needed for the dtb/cmdline part):
  1. `cma=128M` in the image header cmdline (0x44000040) AND env bootargs made the kernel SKIP the dt `linux,cma-default` node (kernel/dma/contiguous.c:511) -> `of_reserved_mem_device_init` -EINVAL (-22) -> sun4i-drm "Couldn't claim our memory region". FIX: strip cma= from header cmdline (28x mw.l at 0x44000040) + setenv bootargs without cma.
  2. dt linux,cma node had size=0x4000000 alloc-ranges=<0 0x43000000 0 0x5000000>; vendor bootm loads the 64MB image at 0x44000000, so the CMA window OVERLAPPED the running kernel/initramfs -> random hard lockup (NMI-stuck CPUs, i2c bus locked, hang at insmod sun8i-mixer). Also DE33 DMA reach is < 0x4b000000 (SUN55I_DE_DMA_MAX in sun55i_de.c), so RCQ pool at 0x70020000 was refused (-34, "add a low memory-region"). FIX: patch dtb cma node in RAM to size=0x3000000 alloc-ranges=<0 0x48000000 0 0x3000000> — 3x mw.l at dtb+0x250/0x264/0x26c (BE words: 0x00000003 / 0x00000048 / 0x00000003). Applied to BOTH the standalone dtb (0x65000000) and the appended dtb inside the image (boot.img12: 0x44000000+0x3da3000=0x47DA3000; boot.img13: 0x44000000+0x40f9000=0x480F9000). Recipes: /tmp/w74/UBOOT-HANDOVER-CMDS-v3.txt (boot.img12 from eMMC), v4 (boot.img13 from SD — NOTE: SD p1 is ext4, files at root; with SD inserted the SPL boots mainline u-boot from MMC1, so handover needs SD OUT + image on eMMC /kexec).
- PANEL STILL BACKLIGHT-ONLY on handover. Root cause found: DSI takes the takeover branch ("taking over the link left running by the boot loader", boot_handover) which returns after drm_panel_prepare/enable WITHOUT re-arming the video instruction loop. Live regs: DSI 0x2e0 (video line counter) = 0 (cold-good=0x16, stock=0x1E6), BASIC_CTL0 0x010 INST_ST=0, INST_JUMP_SEL 0x048=0x100700f4 (LP chain; stock video=0x63F07602). Panel LP DCS traffic disarms the FSM and nothing re-arms it.
- FIX BUILT (not yet handover-tested): sun6i_mipi_dsi.c takeover branch now calls `sun6i_dsi_start(dsi, DSI_START_HSD)` before return. New sun6i_mipi_dsi.ko md5 2d960a3cd6477ca26f73f93206bf8296 -> initramfs-test13.cpio.gz (7f4036be) -> boot.img13 (md5 50524b833e2b7580ed3c2da308bd73f7, 68327424B, /tmp/w74/bootpkg/boot.img13, hdr13 ramdisk_size 0xba3568). Currently sitting on SD p1 root (/boot.img13) — but handover needs it on eMMC /kexec (copy from a root shell on the SD mainline boot, or via stock).
- NOTE: SD full boot (mainline u-boot 2026.07 from MMC1, extlinux) also shows flip_done/commit wait timeouts + a WARNING in drm_fb_helper path — cold path still not picture-perfect.
- NEXT: get boot.img13 onto eMMC p6 /kexec (mount /dev/mmcblk2p6, cp, from SD mainline root shell — root password needed — or stock), SD OUT, power-cycle, vendor => prompt, run recipe loading /kexec/boot.img13 with in-RAM dtb cmdline patches (appended dtb at 0x480F9000), expect 0x2e0 streaming + white panel after "white fill done rc=0".

## Addendum 64 (2026-12-07, img17 handover: DE size fix LIVE (0x02cf04ff matches stock) but panel STILL grey+scanlines; devmem on gated DE-top froze the SoC)

- boot.img17 (md5 48add5d1ac341b7a6e69c038a51dfb3c, 64835584B) pushed to eMMC /kexec via SD-mainline ssh (mount /dev/mmcblk2p6 /mnt/emmc), md5 verified on-device. Recipe /tmp/w74/UBOOT-HANDOVER-CMDS-v8.txt (dtb appended at file 0x3da4800 -> RAM 0x47DA4800, CMA patch 0x47DA4A50/4A64/4A6C). Handover boot OK: takeover branch, mode_set+enable size=02cf04ff (FIX LIVE — SD boot had shown stale 04ff02cf from SD rootfs modules; img17 initramfs has fixed sun8i-mixer.ko e730322b), panel enable err=0, fb0 720x1280, white fill done rc=0, RCQ hw_laddr=48100000, NO flip_done timeouts. PANEL STILL GREY+SCANLINES.
- Live reads (serial shell, busybox devmem) at ~14s: BLD 0x5281080 ROUTE=0x2, 0x528108c=0x02CF04FF (correct); TCON CPU_TRI 0x160=0x005402CF / 0x164=0x000004FF (high half = live block counter, stock 0x038904FF) / 0x168=0x013B000A — all match stock. tcon040=0x81000020, tcon060=0x10000005 (stock 0x10010005 — bit16 diff, TBD). Stock dump: docs/STOCK-DE-DISPLAY-FULLDUMP-2026-10-22.txt (BLD attr 0x5281000=0x101, bg 0x5281004=0xFF000000, size 0x5281008=0x02CF04FF, ROUTE 0x00FFFFF0, out_size 0x528108c, 0x5281090=0x03010301; DE-top 0x5008010=0x32F1, port2chn 0x5008028=0xA9810, RTMX 0x5008100=1/0x5008108=0x02CF04FF; TCON 0x5502044=0xF0000001, 0x5502048=0x02CF04FF, 0x550204c=0x034B005B, 0x5502050=0x0A3A000C, 0x5502054=0x00030003, 0x5502060=0x10010005).
- DANGER: reading gated MMIO via devmem hard-freezes the SoC (stock dump header warns). The loop over DE-top 0x5008000 hung the device (no shell response after). Power-cycle required. Do NOT devmem DE-top/TCON blocks live; only blocks the driver keeps clocked (BLD 0x5281xxx, OVL 0x5101xxx worked).
- ut patch 0073 (port2chn 0x9810, LOGIC_CHN 2, ROUTE pipe0->port2=0x2) confirmed = our code; matches vendor u-boot layout (NOT stock OS 0xA9810/VI0). ut 0037 exact DSI line blanking (HSA=2/HBP=254/HFP=84) present in our sun6i_mipi_dsi.c (exact_line_blanking=true). ut 0055 (BASIC1-3 in DSI mode) present in our dsi_video mode_set.
- OPEN: why grey+scanlines with correct size/routing/blanking. Agent 'utdiff' diffing ut's full A-display/A2/B-de-timing/C-handover patch set vs /tmp/w74 sources for remaining gaps (VSU coeffs, TFBD/CDC/CSC bypass, TCON 0x3c fifo, FRM regs, safe_period, INST_JUMP_SEL 0x63F07602, panel init table A2).

## Addendum 65 (2026-12-07, img18 = ut 0074/0075/0076/0078 arm-timing port; boot hung once after CMA init — transient?)

- Ported ut's B-de-timing arm fixes into /tmp/w74/sun55i_de.c (+sun55i_de.h, sun8i_mixer.c): beam gate now defers in ACTIVE and arms in blanking (was inverted); tcon_curline_phys 0x55030fc->0x55020fc (TCON-LCD1); half-line doubling only for tcon_id>=2 (LCD counter is plain 1..vtotal); arm_target retargeted to trailing blanking (active_end) when it lands past line_active; frame-period EWMA measurement in vblank_quirk (panel runs 62.94 Hz vs mode 56.12); hold_vblank (vbl_ref) while arm_pending + call in sun8i_mixer_commit + put in quirk/quiesce. Built clean: sun8i-mixer.ko md5 c95ced569c29364c16fabd67d65d8de9 -> boot.img18 md5 53b41f30a24413a541037f0b85524fc2 (64835584B, dtb off 0x3da4800 same as img17, recipe v9 = v8 with img18). Pushed to eMMC /kexec, md5 verified.
- Handover boot of img18: recipe ran clean (dtb CMA patch verified 0x47DA4A50=3 / 0x47DA4A64=00000048 00000000 00000003, img loaded 64835584B, cmdline stripped, bootm) but kernel hung right after "Reserved memory: created CMA memory pool" (no output 60s+, bytesAvailable frozen). Same Image (37b07087), same layout as img17 which booted fine -> suspected transient lockup; RETRY after power-cycle.
- utdiff agent report: P0 arm-path items ported above; remaining P1: CPU_IF live 0x10000005 vs stock 0x10010005 (bit16 TRI_FIFO_FLUSH); P2 dts gaps: no iommu-addresses 1:1 mapping of boot fb on mixer+DE (ut 0059/0060/0063 — grey stripes during handover window), de33-clk compatible is h616 (ut 0064-0066: CCU probe writes port2chn 0xa980 and re-routes bootloader layer -> grey flash), assigned-clock-rates on LCD TCON (ut 0072 removes).

## Addendum 66 (2026-12-07, img19-22 display debugging saga)

- img18 (ut 0074/75/76/78 arm port: beam gate defers-in-active/arms-in-blanking, tcon_curline_phys 0x55020fc, dbl only tcon_id>=2, trailing-blanking retarget, frame-EWMA, hold_vblank): booted clean, still grey+scanlines. Boot "hang after CMA" was a red herring (serial read racing; boot proceeds slowly).
- img19: relaxed the A523 stock-trigger diagnostic's mode_flags check (was requiring exactly VIDEO|LPM -> rejected -5, fell back to continuous dsi_video). Trigger path now ACCEPTED ("pixel=62000000 /1, block_space=84 start_delay=315, AUTO=0"). CPU_IF writes now MODE_DSI|TRI_FIFO_FLUSH|FIFO_EN|TRI_EN (stock 0x10010005; BIT22 doesn't read back). Symptom changed: white bar sweeping right->left with scanlines = TCON dclk was 372 MHz (code set crtc_clock*(bpp/lanes)); fixed to 62 MHz pixel rate (ut 0035) -> img20. Bar persisted.
- img20 live: all TCON/DSI/BLD regs matched stock dump EXCEPT CPU_IF (0x10020005 vs 0x10010005, AUTO bit) — init script loads sun4i-tcon.ko with cpu_if_auto=1 retrig_disable=1. DSI 0x2e0 advanced only ~90-200 lines/s (~1.4 lines/frame at 63Hz IRQ) = slow sweep. img21: cpu_tri_int=1 default (TRI3 programmed 0x10D7C604, self-pacing internal counter — vendor always programs TRI3), init now cpu_if_auto=0. Symptom: back to static grey+scanlines.
- KEY: ut's WORKING gist A (docs/ut-gist-20261201/A-frontend-drawing.txt, 7.3.6 on this panel, portrait fb pitch 0xb40) uses DE size 0x04FF02CF = (h-1)<<16|(w-1) at BLD 0x5281008/0x528108c AND DE-top 0x5008108, and blender ROUTE 0x5281080=0x32 (pipe0->port2 | pipe1->port3). Stock OS dump shows 0x02CF04FF + ROUTE 0xFFFFF0 but with LANDSCAPE fb pitch 0x1400 (VI0). We had flipped to stock order with portrait pitch -> mismatch -> scanlines. img22: SUN55I_DE_OUT_SIZE back to (h-1)<<16|(w-1), ROUTE=0x32. sun8i-mixer.ko 6ebb2b76, boot.img22 md5 37ee8653fdfd27807282d9e0dd4f2cd3, recipe v13. TCON BASIC0 stays 0x02CF04FF (opposite order, verified live = stock).
- devmem freeze lesson: never read 0x5008xxx (DE-top) live — hard-freezes SoC. BLD/TCON/DSI/OVL blocks OK.
- USB-serial re-enumerates on power-cycle (ttyUSB0 -> ttyUSB1); restart socat bridge on the new node.

## Addendum 67 (2026-12-07, img22 bootm hit FDT_ERR_BADMAGIC at 0x61000000)

- img22 recipe run: dtb ext4load printed NO "bytes read" (swallowed in garbled bridge start?) and no "MMC write OK" line visible; bootm then failed "fdt_find_or_add_subnode: chosen: FDT_ERR_BADMAGIC" -> fell through to vendor autoboot -> ATF "FDT creation failed! hanging". Kernel never started. Power-cycle and redo, verifying each step (md.l 0x65000000 1 must show d00dfeed before cp.b).

## Addendum 68 (2026-12-07, paused for the afternoon — state after img17..26)

- All handover boots (img17..26) reach: trigger/continuous path, mode_set size=02cf04ff (width-HIGH, confirmed: swapped 0x04ff02cf in img22 gave black), panel enable err=0, fb0 720x1280, white fill rc=0, RCQ hw_laddr=48100000, no flip timeouts. PANEL: grey+scanlines on every variant.
- img19-26 experiments: trigger diagnostic accepted (mode_flags check relaxed to `& VIDEO`); CPU_IF table write (0x10010005 w/ FLUSH) then 0x10400005 target (BIT22, ut gist-A working value — bit22 does NOT read back on our hw; table verify must mask it: `(read&mask) != (value&mask)` fix in img26, diagnostic now accepted cleanly). dclk in trigger path: ut 0035 says CCF dclk = crtc_clock*bpp/lanes = 372 MHz with DCLK field /1 (img23+); 62 MHz (img20) also "worked" but bar persisted. cpu_tri_int=1 (TRI3=0x10D7C604 int_mode=1 self-pacing) since img21; init loads sun4i-tcon.ko with cpu_trigger_start=0 cpu_if_auto=0 cpu_tri_int=1 retrig_disable=1 vblank_update=0 a523_stock_trigger=1.
- Live regs (img21/23/26) match stock dump everywhere except: TCON CPU_IF 0x10000005 vs stock 0x10010005 / ut-gist 0x10400005 (bit22); FRM seed regs 0x5502010-0x3c (ut gist 0x11111111.. patterns, ours 0); safe_period 0x55021f0 (ut 0x0BB80003, ours 0); TCON 0x004 GINT0 0xC8000202 vs ut 0x08008202.
- DSI 0x2e0 line counter advances only ~100-650 lines/s (frames "finish" ~63 Hz but transfer ~1-10 lines/frame) -> panel shows partial frames = grey+scanlines. This pacing is THE remaining blocker. Stock/ut gist: 0x2e0 advances fast (thousands/s).
- DE size order: width-HIGH 0x02CF04FF confirmed correct for our TCON (img22 with 0x04FF02CF = black). ROUTE 0x32 (ut gist) since img22. port2chn 0x9810. BLD attr 0x101/bg/size all match stock live.
- Current images on eMMC /kexec: boot.img26 (md5 d385b62770043ce8eb7d52ffa8bbab0f, tcon 7ecf5941, mixer ba9457e6) = latest; recipe /tmp/w74/UBOOT-HANDOVER-CMDS-v17.txt (dtb patch 0x47DA4A50/4A64/4A6C). Serial bridge: socat on /dev/ttyUSB0 (re-enumerates on power-cycle; restart bridge each boot).
- NEXT IDEAS for tonight: (1) ask ut (GH #11, user reviews) why his gist CPU_IF reads bit22 set and what paces DSI lines in trigger mode; (2) port his exact 7.2 trigger code path; (3) try continuous dsi_video path (img17 style) with all current fixes + ROUTE 0x32; (4) program FRM seeds + safe_period 0x1f0 from gist A; (5) check DE-top RTMX 0x5008100 via driver debug (NOT devmem — freezes SoC) whether RT is enabled.

## Addendum 69 (2026-12-08, img27 — align live regs with stock+ut-gist references)

- Agent review of ut's private 7.2 patches + gist A/B + GH #11 + public 6.18 tree settled the pacing question: NOTHING paces DSI lines in software. With DCLK=/1 at 372 MHz + DCLK_EN=0xf, TRI0/1/2 set, CPU_IF written ONCE (0x10000005, bit22 = read-only WR_FLAG status — never write it), the TCON trigger FSM self-paces and TRI_FINISH fires at 63 Hz, feeding the DSI FIFO (stock 0x2f4 fill=0x38, ours was 0x00 = starved; rd_flag bit22 never asserted on ours). ut GH#11: "write CPU_IF once and drop the per-frame kick" (we already run retrig_disable=1).
- img27 changes vs img26 (sources /tmp/w74 synced to compiler): (1) sun4i_tcon.c a523_trigger table: CPU_IF write 0x10000005 mask ~0 (BIT22 removed everywhere incl. fallback mode_set_cpu + cpu_if_arm), added SAFE_PERIOD 0x1f0 = 0x0BB80003 (NUM3000|MODE3, stock+gist+mainline all have it, we had 0); (2) TRI3 (0x16c): cpu_tri_int=0 now writes 0 explicitly — stock dump AND ut gist both run TRI3=0; our int_mode=1 counter 0x10D7C604 (img21+) was the prime pacing suspect; (3) sun8i_tcon_top.c probe: GATE_SRC 0x20 sets bit17 (DSI1) only = 0x00020000 like stock/gist (was 0x00030000, extra DSI0 bit16); (4) sun55i_de.c: DE2TCON 0x05008010 whole 0x000032F1 (park disp1, ut 0036; was nibble-only RMW); (5) init: cpu_tri_int=0.
- Modules modx13: sun4i-tcon.ko cb5f3804, sun8i-mixer.ko 9d07d8c4, sun8i_tcon_top.ko 1ec6a884, sun6i_mipi_dsi.ko 65a3016d, panel 9df84b0b, phy d664137. boot.img27 = 63113216 B, md5 38766c7f55471f7bceb05be6a1489cb1, on eMMC /kexec (verified). Recipe v18 /tmp/w74/UBOOT-HANDOVER-CMDS-v18.txt, dtb CMA patch @ 0x47C00250/0x47C00264/0x47C0026C (smaller cpio than img26). Kernel Image untouched (37b07087).
- TEST: SD out, power-cycle, serial =>, run v18 recipe. Watch for: CPU_IF live 0x10000005/0x10400005 (bit22 may read set = WR_FLAG ok), TRI3=0, 0x1f0=0x0bb80003, GATE_SRC 0x00020000, DE2TCON 0x32f1, DSI 0x2f4 fifo fill non-zero, 0x2e0 advancing ~73k/s, panel = stable image not grey+scanlines.

## Addendum 69b (2026-12-08, img27 first attempt: mods.tgz packaging bug)

- First boot.img27 (md5 38766c7f...) had mods.tgz with ONLY the 6 display .ko (modx13 was created fresh instead of copied from modx12) -> sun8i-mixer.ko insmod failed "Unknown symbol drm_atomic_helper_*" (drm_kms_helper not in tgz), no DRM, no fb0, shell on ttyS0. FIXED: modx13 rebuilt = modx12 base (22 modules) + fresh compiler .ko overlaid (tcon cb5f3804, mixer 9d07d8c4, tcon_top 1ec6a884, dsi 65a3016d, sun4i-drm 525c8e5a, panel 9df84b0b, phy d664137). boot.img27 rebuilt = 64835584 B, md5 f0922e2e084bd440ce352d9108f061f7, dtb patch addr back to 0x47DA4A50/4A64/4A6C (same as v17). Recipe v19 = v17 with boot.img27. PENDING: push to eMMC (needs SD-in mainline boot for SSH), then SD-out power-cycle + v19.

## Addendum 70 (2026-12-08, img27 handover live forensics + img28)

- img27 handover boot (recipe v19, md5 f0922e2e): all static regs now MATCH stock/ut-gist A: TRI3=0, 0x1f0=0x0bb80003, CPU_IF=0x10000005, GATE_SRC=0x00020000, DE2TCON=0x000032f1, port2chn=0x9810, OVL phys6 0x51C1000=0xff000403 fb=0x48100000 pitch=0xb40, VSU 0x51C4000=1 out=0x02cf04ff, BLD attr=0x101 route=0x32, DSI 0x048=0x63f07602 0x014=0x15 0x07c=0x10000009 BLK_* all match. Full TCON+DSI dumps diffed vs gist A: only inert diffs left (FRM seeds, GINT0 enable bits, DSI 0x04 high bits).
- BUT runtime is dead: TRI1 upper block counter stuck 0x4ff, TRI_FINISH (GINT0 bit11) never fires after W1C clear, CPU_IF bit22 (WR_FLAG) never sets, DSI 0x2f4 FIFO fill = 0 (gist A: 0x39), DSI 0x2e0 advances only ~70-450 lines/s (expect ~73k). Live experiments (all negative): 200x RCQ kicks (0x8110=1), single + 120x TRIGGER_START pulses (0x...07/05), CPU_IF FLUSH 0x10010005, AUTO bit17 0x10020005, TRI3 int_mode 0x10D7C604 (gives TRI_COUNTER int only), INST_ST re-pulse. GLB_STS cycles 0x118/0x18/0x220/0x262 but FRAME_END(bit0) never. No IOMMU faults.
- CONCLUSION: the DSI instruction engine is wedged by our takeover path — sun6i_mipi_dsi.c encoder_enable takeover branch called sun6i_dsi_start(HSD) = inst_abort+inst_commit, which our own comments say wedges the FSM permanently on A523. ut 0069 takes the link over WITHOUT any inst re-arm (just refs + phy + panel prepare/enable). img28 removes the HSD re-arm from the takeover branch (dsi .ko 7e5afdc6). boot.img28 md5 1551cfc29e26d570e3505c262c90e2be, recipe v20 (same addrs as v17/v19: dtb patch 0x47da4a50). PENDING push+test.
- Live serial devmem notes: busybox devmem write syntax is `devmem ADDR 32 DECIMAL_VALUE` (hex value rejected, width 4/8 rejected, 32 works). 0x5008xxx reads are safe while DE is clocked (0x8100 froze only when DE-top was gated). TCON/DSI/BLD blocks always safe.

## Addendum 71 (2026-12-08, img28 result + u-boot live forensics + img29)

- img28 (no HSD re-arm on takeover, dsi 7e5afdc6): takeover messages OK but WORSE — DSI FSM parked at inst 0 (0x2f0=2), 0x2e0 frozen at 0, FIFO 0. Manual INST_JUMP_SEL 0x63f07602 + INST_ST pulse from shell did not restart it. So the FSM re-arm IS needed after our TCON modeset, but in img27 (with re-arm) it looped yet starved (FIFO 0, 0x2e0 ~70-450/s, TRI1 stuck 0x4ff).
- Vendor u-boot at => (splash streaming, WORKING): CPU_IF=0x10010005, TRI1 upper counter RUNNING (changes every read), 0x2e0 racing, 0x2f4 fill 0x22-0x3b, GINT0=0x00008a02, safe_period 0x1f0=0x040b0003 (u-boot value; stock/ut 0x0bb80003), DSI 0x04=0x00020004, DE 0x8100=0x01 0x8108=0x04ff02cf, 0x28=0x9810, 0x10=0x32f1, TCON-TOP 0x20=0x20000 0x0c=0x22. Live tests at =>: clearing CPU_IF FLUSH (0x10000005) did NOT stop the trigger; writing DE GLB_CTL=0xd1 did NOT stop it either. So the killer is something else our driver does.
- PRIME SUSPECT now: our a523_trigger path + mode_set_dsi_video call clk_set_rate(dclk,...) TWICE per modeset even on takeover — re-programming the CCF PLL glitches the TCON clock and freezes the trigger FSM (TRI1 stops, FIFO drains). ut 0071/0072 explicitly skip clk_set_rate on takeover. img29: modeset_takeover flag; clk_set_rate skipped in both mode_set_dsi_video and a523_trigger when takeover (DCLK /1 field still written by config table). tcon.ko 920e82e2. boot.img29 md5 fa615da53181c267e047731941ca5e04, recipe v21. PENDING push+test.

## Addendum 72 (2026-12-08, img29 result + img30 combo)

- img29 (clock-skip on takeover, NO HSD re-arm): FSM parked at inst 0 (0x2f0=2), 0x2e0=0, TRI1 stuck 0x4ff, FIFO 0 — same as img28. Manual HSC+HSD re-arm from shell did not restart it (0x2f0=0x200002, still parked). img27 (HSD re-arm via driver) had FSM looping at inst 3 but starved (clock glitch hypothesis).
- img30 = COMBO: takeover keeps clock untouched (modeset_takeover skips clk_set_rate in mode_set_dsi_video + a523_trigger) AND restores the one-shot HSD re-arm in the DSI takeover branch (dsi 9ce900ef, tcon 920e82e2). boot.img30 md5 261ea75b101f328372eb4595678576f4, recipe v22. PENDING push+test.

## Addendum 73 (2026-12-08, img30 found the real clobber: panel-enable LPTX parks the FSM; img31)

- img30 (clock-skip + HSD re-arm before panel enable): FSM still parked — live read shows WHY: BASIC_CTL0 0x010=0x00030000 (INST_ST=0) and INST_JUMP_SEL 0x048=0x000f0004 (LPTX chain). The panel enable's display-on DCS (0x29, logged "display-on after video err=0") ran AFTER our HSD re-arm and parked the engine in LP. img27 looped at inst 3 only because clk_set_rate relocked the PLL after.
- img31: takeover branch now does panel prepare/enable FIRST, then sun6i_dsi_start(HSD) LAST (dsi 19c7f604, tcon 920e82e2 clock-skip kept). boot.img31 md5 deb6730526fb006908fa12d5c3b698fc, recipe v23. PENDING push+test.

## Addendum 74 (2026-12-08 late, PAUSE — img31 result + u-boot micro-tests + img32 instrumented init pending)

- img31 (HSD re-arm AFTER panel enable): FSM now loops at inst 3 (0x2f0=0x00300002, 0x048=0x63F07602, INST_ST=1) BUT TRI1 still stuck 0x000004ff, DSI FIFO 0x2f4=0, 0x2e0 ~55 lines/s. FSM re-arm fixed the DSI side; the TCON trigger (TRI1 counter) still never starts after our kernel's modeset.
- u-boot => micro-tests (vendor state, splash streaming): TRI1 runs. Individual writes do NOT kill it: GINT0=0, CTL=0x81000020, BASIC0, DCLK=0xf0000001, 0x03c=0, CPU_IF no-flush, GLB_CTL=0xd1, GCTL off/on (resumes), TRIG_START pulse. phys6 layer off doesn't stop it (u-boot uses VI0 layer 0x5101000). So no single reg write kills the trigger — it's a driver-sequence effect.
- img32 = img31 modules + INSTRUMENTED init (PROBE TRI1/2e0/2f4/CPU_IF after every insmod + after white fill) to find which module/step kills the trigger. boot.img32 md5 e3626a3e098fee6b38e25d8ffdf2a8, recipe v24. PENDING: push (SD-in boot), SD-out power-cycle, run v24, read PROBE lines.
- Reminder: busybox devmem write = `devmem ADDR 32 DECIMAL`; reads default 32-bit. Serial bridge: socat /dev/ttyUSB0 raw b115200; ONE command per write at =>; autoboot countdown can be stopped with a key. Recipes in /tmp/w74/UBOOT-HANDOVER-CMDS-v*.txt (v24 = v17 with boot.img32, dtb patch 0x47da4a50/4A64/4A6C).

## Addendum 75 (2026-12-08 night, img32/33 instrumented init — trigger dies during KERNEL boot, before /init)

- img32/33 init probes (partial, before img33's init panicked on a quoting bug — busybox sh -n passes locally, fix pending): at first module probes (leds ~3.6s, BEFORE any display module), TRI1=0x000004ff STUCK, 2e0=0, 2f4=0, while CPU_IF still vendor 0x10010005. => the TCON trigger dies during kernel boot (before /init runs), i.e. a built-in driver / late_init effect, NOT our display modules.
- Prime suspect: clk_disable_unused late_initcall gates the u-boot-enabled TCON/DSI/DE clocks because our display stack is modular (no consumers at late_init) -> FSM loses clock and freezes. Kernel Image is fixed (37b07087, never rebuild), so fix must be DT/u-boot/init level.
- PLAN: verify by reading CCU gate bits (0x02001600 DE area, 0x02001b60/64/68 TCONLCD0/1/2, 0x02001b7c BGR, DSI ~0xB70) at u-boot => vs at img31 shell. If gates differ -> keep clocks alive: attach display clocks to a built-in always-on consumer in bringup-pad.dtb (e.g. uart8 node clocks list) or add a dummy always-on clock consumer; alternative = full cold re-init of TCON+DSI at module load (skip takeover, skip panel reset) once clocks are re-enabled.
- img33 (instrumented init, md5 4ee6a782...) panics (init exit 0x200) — do NOT reuse; img31 (md5 deb67305..., recipe v23) is the last good shell image. eMMC has img27..33.

## Addendum 76 (2026-12-08 night, BREAKTHROUGH: clk_ignore_unused fixes the handover panel!)

- ROOT CAUSE FOUND: kernel late_init clk_disable_unused gated the DE bus clock (CCU 0x02001600) because our display stack is modular -> TCON trigger FSM froze during kernel boot, before /init (img32 probes: TRI1=0x4ff stuck at first module load while CPU_IF still vendor 0x10010005). Proven at u-boot =>: mw.l 0x02001600 0 freezes TRI1; ungate does NOT reliably restart it. TCON-LCD1/DSI CCU gates (0xb64/0xb70) do NOT matter (TCON clock comes from PHY PLL via TCON-TOP 0x0c=0x22).
- FIX: add `clk_ignore_unused` to bootargs (recipe v26 = v23 + clk_ignore_unused, booting img31 md5 deb67305...). No driver change needed!
- v26 live result: TRI1 RUNNING (0x148->0x184->...), DSI FIFO 0x2f4 = 0xF0390000 (fill 0x39, matches ut gist A!), 0x2f0=0x00300002 (inst 3 looping), TRI_FINISH fires (GINT0 bit11 re-sets after W1C clear), 0x2e0 advancing, no flip timeouts, connector connected+enabled, fb0 720x1280, DE clk 0x600=0x82000002. Panel visual TBD (user looking).
- Kernel cmdline in recipe: setenv bootargs console=ttyS0,115200 earlycon=uart8250,mmio32,0x02500000 nowatchdog panic=0 loglevel=7 ignore_loglevel clk_ignore_unused

## Addendum 77 (2026-12-08 night, img34: cold re-init path with clk_ignore_unused)

- v26 (img31 + clk_ignore_unused) pipeline fully alive: TRI1 running, FIFO 0x2f4=0xF0390000, TRI_FINISH fires, GLB_STS=0x1D (FRAME_END set), fb white at 0x48100000, OVL laddr=0x48100000, BLD route 0x32, PHY PLL captured point locked. BUT panel = BACKLIGHT ONLY. Panel log: "left on by the boot loader, taking it over" (boot_on=true, reset read 0 at probe) -> init skipped; kernel pinctrl likely pulsed PD22 mid-boot -> DDIC in sleep.
- img34: DSI boot_handover=false (cold path: full DSI reset + command-mode init + HSC/HSD re-arm) + panel force_cold_init=1 (new param, full reset+init always). dsi.ko 498aeb77, panel.ko 4a4245bd. boot.img34 md5 90446cbe157312bf984ac8c7b8983e0d, recipe v27 (v26 with img34, keeps clk_ignore_unused). PENDING push+test.

## Addendum 78 (2026-12-09, img34 post-mortem + img35 built, recipe v28)

- img34 post-mortem (serial log, handover boot with clk_ignore_unused): kernel booted fine ("clk: Not disabling unused clocks"), but /init died instantly: `/init: line 8: probe: not found` then `Kernel panic - Attempted to kill init! exitcode=0x00000200` (exit 2 = busybox sh syntax error, "line 23: unexpected }" seen earlier). Cause: irfs15/init still had the img33 instrumented probe() (called at line 8 before definition + extra lines) — device busybox chokes on it. => device had NO shell/network after img34 boot (explains ssh/tailscale unreachable; tailscale peer "offline, rx 0").
- SECOND BUG found: recipe v27's in-image CMA patch addr 0x47da4a50 was computed for the ORIGINAL img34 (rsz 0x84ecaf, dtb @0x47da4800). The rebuilt local img34 (rsz 0x84f57f) has dtb @ file 0x3da5000 = load 0x47da5000, so 0x47da4a50 landed INSIDE the gzip cpio (words 0xc6ce3a34... = compressed data). Patch addr MUST be recomputed per image: addr = 0x44000000 + pg(0x800) + pg(ksz) + pg(rsz) + 0x250.
- img35 = clean rebuild: irfs15/init restored from init.bak31 (the known-good img31 init, 55 lines, busybox sh -n OK) with ONLY change `force_cold_init=1` added to the panel insmod (line 29). Modules = modx18 (dsi.ko 498aeb77 boot_handover=false cold path, panel.ko 4a4245bd force_cold_init param, tcon.ko 920e82e2 clock-skip). Verified by unpacking initramfs-test35.cpio.gz: init clean, mods.tgz contains the right .ko md5s.
- boot.img35 md5 019e1da32da8ec31c77af9fe7da01fad, size 0x3dd5800 (64837632 B, same as img34), rsz 0x84f5c6, dtb @ file 0x3da5000 -> load 0x47da5000, CMA patch addrs 0x47da5250 / 0x47da5264 / 0x47da526c (eMMC standalone dtb patch stays 0x65000250/264/26c).
- Recipe v28 = v27 with boot.img35 + corrected patch addrs; bootargs keeps clk_ignore_unused. /tmp/w74/UBOOT-HANDOVER-CMDS-v28.txt. PENDING: push img35 via SD-in mainline boot (ssh, scp to /tmp, mount /dev/mmcblk2p6, cp to /kexec/boot.img35, md5 verify), then SD-OUT power-cycle, run v28 at =>.
- Goal of img35: force_cold_init=1 makes the panel driver do a FULL reset+DDIC init (sleep-out 0x11, display-on 0x29 etc.) instead of the "left on by boot loader" takeover skip — hypothesis: kernel pinctrl pulsed PD22 mid-boot and put the DDIC in sleep (backlight-only symptom on v26/img31). Watch: solid white fill (init writes 0xFFFFFFFF to fb) instead of backlight-only; dmesg for panel DCS errors (-110 = video-mode DCS problem).

## Addendum 79 (2026-12-09, img35 cold-path result + img36 = takeover DSI + cold panel)

- img35 (v28, pushed to eMMC /kexec md5 019e1da3 verified, run at => via serial): init CLEAN (no panic, all insmod rc=0). Panel force_cold_init=1 WORKED at DDIC level: "panel off, full init" -> "prepare: init in LP mode" -> "init replay accum_err=0" -> "enable (display-on after video) err=0" (no -110). Console switched to fb 90x80 (fb0 720x1280 exists).
- BUT cold DSI path (dsi.ko 498aeb77 boot_handover=false) leaves the video FSM DEAD: "DSI-FSM-PARK t+000ms line=0 fifo=0000 inst=0 ctl0=00030000", SUN6I-DSI-INST at 36s: 0x2f0=0 (all inst regs zero), flip_done/commit wait timed out every ~10s. Lesson: in the COLD path the HSD re-arm does not happen after panel enable (panel's video-mode display-on parks the FSM at 5.1s, nothing re-arms after). Serial shell (init's cttyhack loop) echoed but did not execute commands - no live re-arm test possible.
- CONCLUSION: need takeover DSI (keeps vendor FSM alive, proven with clk_ignore_unused in v26/img31: TRI1 running, FIFO 0x2f4=0xF0390000, HSD re-arm AFTER panel enable works) COMBINED with panel force_cold_init (wakes DDIC from sleep - the v26 backlight-only root cause).
- img36 = modx19 = modx17 (dsi.ko 19c7f604 takeover, tcon 920e82e2, mixer 9d07d8c4) + panel.ko 4a4245bd (force_cold_init) from modx18; init = clean bak31 + force_cold_init=1. boot.img36 md5 f613935c4c76ae76bcf752b641653b4f, size 0x3dd5800, rsz 0x84f4bf -> SAME layout as img35 (dtb load 0x47da5000), so recipe v29 = v28 with ONLY boot.img35->boot.img36 (CMA patch addrs stay 0x47da5250/5264/526c). /tmp/w74/UBOOT-HANDOVER-CMDS-v29.txt. PENDING push+test.
- Push path: SD-in boot (eMMC boot area still vendor 2018.07; SD raw 0x8000 has mainline SPL 2026.07 -> mainline system w/ ssh tailscale 100.80.96.57), scp img36, mount /dev/mmcblk2p6, cp to /kexec, md5 verify; then SD-out power-cycle, run v29 at =>.
- Watch for: TRI1 running + FIFO filled + NO flip timeouts + panel showing white fill (init dd) instead of backlight-only/frozen splash.

## Addendum 80 (2026-12-09, img36 = PIPELINE FULLY ALIVE + cold panel init, recipe v29)

- img36 (v29, eMMC md5 f613935c4c76ae76bcf752b641653b4f verified, run at => over ttyUSB1): takeover DSI + force_cold_init panel BOTH worked together.
- Log: "taking over the link left running by the boot loader", "phy taking over DISPLL 372000000", "panel off, full init" -> "prepare: init in LP mode" -> "init replay accum_err=0" -> "enable (display-on after video) err=0", "fb0: sun4i-drmdrmfb", connector card0-DSI-1 connected+enabled, unblank rc=0, white fill rc=0, serial shell ~# live.
- Live shell devmem: TRI1 0x03EE04FF -> 0x047604FF (RUNNING), DSI FIFO 0x2f4=0xF0390000 (fill 0x39 = healthy), 0x2f0=0x00300002 (inst 3 loop), 0x048=0x63F07602, ctl0 0x010=0x00030001 (INST_ST=1). dmesg flip_done timeout count = 0, no FSM-PARK. port2chn=0x9810, tcon040=0x81000020, tcon060(CPU_IF)=0x10000005.
- => img36 recipe v29 is the new KNOWN-GOOD handover image. Visual check (white fill?) pending user confirmation.
- modx19 = modx17 + panel.ko 4a4245bd (dsi 19c7f604 takeover, tcon 920e82e2, mixer 9d07d8c4). irfs15/init = bak31 + force_cold_init=1. initramfs-test36.cpio.gz.
- Serial notes: adapter re-enumerates ttyUSB0<->ttyUSB1 on power-cycle; socat bridge must be restarted on the current node; init's cttyhack shell on ttyS0 IS responsive in img36 (commands execute, ~# prompt).

## Addendum 81 (2026-12-09, img36 clean-boot result + root-cause candidates + img37)

- img36 clean boot (v29, 2nd run): FSM alive (TRI1 running, FIFO 0xF0390000, inst 3, 0 flip timeouts) + panel full LP init + display-on err=0, BUT panel = BACKLIGHT ONLY (user confirmed before any manual intervention). Panel rails OK: cldo4 (power0) enabled 3.3V, vcc-1v8-io/cldo1 (power1, phandle 0x17) enabled 1.8V. aldo1/aldo2/cldo2 disabled but NOT panel rails.
- Live findings: DCS READ in LP always fails (RDDPM 0x0a -> ret -5, value stays 0xa5) => LP read/turnaround broken. HS DCS writes (dcs param lpm=0) return 1 but PARK the video FSM afterwards (0x048=0x000F0004 LPTX, inst 0, fifo 0, TRI1 stuck 0x4FF) - manual INST_ST re-arm does NOT restart TRI1 once parked after a re-modeset/PLL reprogram. => any manual dcs write invalidates later visual tests on that boot.
- GPIO check: PD22 (gpio-118) physical LOW (PD_DAT 0x0200007C=0x2), debugfs "out hi ACTIVE LOW". DT flag was 0x01 = GPIO_ACTIVE_LOW but vendor dtb has 0x00 = GPIO_ACTIVE_HIGH (0=ACTIVE_HIGH, 1=ACTIVE_LOW in dt-bindings!) => our dts had reset polarity INVERTED vs vendor (trimui-panel.dtsi extracted from vendor dtb says ACTIVE_HIGH).
- FIXES in img37: (1) bringup-pad.dtb panel reset-gpios flag 0x01 -> 0x00 (patched in binary at 0x75fc + bringup.dts line 1753; size unchanged 196839, md5 1bcd291b...); (2) panel insmod now init_hs=1 (send full init over HS, since LP appears not to land) + force_cold_init=1 + mode_clock=62000. boot.img37 md5 86e0f2893aa21e7c8168b887217400ff, rsz 0x84f4c3, layout same as img36 (CMA patch 0x47da5250/5264/526c). recipe v30 = v29 + boot.img37. ALSO push patched bringup-pad.dtb to eMMC /kexec (standalone copy used via cp.b to 0x61000000 for bootm fdt).
- PENDING: push img37 + bringup-pad.dtb via SD-in boot, SD-out, run v30. Watch: "prepare: init in HS mode", FSM stays alive (no park), panel WHITE.

## Addendum 82 (2026-12-09, ut 0058 = full re-init NEVER works on this DDIC; img39 = takeover + wake)

- Read ut's private patches (now local: /home/dio/Downloads/the community port-private/extracted/trimui-smart-pro-s-patches-7.2/). KEY (0058): "a full reset and init ... the panel takes the commands (ID and power mode read back OK) but shows NO PICTURE, not even the TCON's test pattern. Waking it from sleep-in with its configuration kept works every time." => force_cold_init (full reset+init) is the WRONG approach - it produces exactly our backlight-only symptom even when commands land. img37 (fixed reset flag + init_hs=1 full init) confirmed: still backlight only, display-on -110 in HS after video.
- Also 0039: boot_on = gpiod_get_value(reset)==0 only (sunxi pinctrl doesn't report direction). 0033: panel init must be sent in COMMAND mode (fixes -110 on DCS).
- img38 (init_hs=0 + force_cold_init=1 + fixed dtb) built md5 9a7fc022... but SUPERSEDED before testing.
- img39 = modx20 (modx19 + NEW panel.ko 7776cab8: probe boot_on branch now sets asleep=true so prepare() does the ut-0058 wake path: sleep-out + 120ms + display-on in LP BEFORE video, config kept, NO reset) + init insmod `init_hs=0 mode_clock=62000` (force_cold_init dropped, default 0 => boot_on takeover) + FIXED bringup-pad.dtb (reset-gpios flag 0x00 ACTIVE_HIGH). boot.img39 md5 72e74cf8a23de2d5f40c005a15792e76, rsz 0x84f5f6, CMA patch 0x47da5250/5264/526c unchanged. recipe v32 = v31 + boot.img39. PENDING push+test.
- Expected log on success: "panel left on by the boot loader, taking it over" + prepare wake path (no "full init"), FSM alive, panel WHITE.

## Addendum 83 (2026-12-09, polarity correction: ut uses GPIO_ACTIVE_LOW for PD22; img40 = takeover + 69MHz)

- img39 result: boot_on was FALSE ("panel off, full init") => with flag 0x00 (ACTIVE_HIGH) the pin read HIGH at probe. BUT ut's own dts (todos/0017) uses reset-gpios = <&pio 3 22 GPIO_ACTIVE_LOW> (0x01) — i.e. hardware reset is ACTIVE-LOW, pin HIGH = deasserted = panel running. Vendor compiled dtb shows 0x00 but vendor driver inverts in sw; ut's mainline dts 0x01 is the correct mainline convention and matches what makes boot_on=(value==0) true when the bootloader left the pin HIGH. => our ORIGINAL 0x01 was right; the 0x00 "fix" in img37/38/39 was wrong. Reverted dtb flag to 0x01 (binary at 0x75fc, bringup.dts line 1753; md5 c10f7d9b...).
- ut 0018: use the stock timings: clk 69000 kHz h[720 752 756 844] v[1280 1296 1300 1309] (htotal 844 vtotal 1309). Our insmod had mode_clock=62000 — likely a second cause of black (DDIC configured by bootloader for 69 MHz). img40 insmod: init_hs=0 mode_clock=69000 (force_cold_init dropped).
- img40 = modx20 (panel.ko 7776cab8: boot_on branch sets asleep=true -> prepare does ut-0058 wake 0x11+120ms+0x29 in LP, no reset, config kept) + dtb flag 0x01 + init mode_clock=69000. boot.img40 md5 8986db4c081e23ec11d13d613afedc63, rsz 0x84f5fa, CMA 0x47da5250/5264/526c. recipe v33 = v32 + boot.img40. PENDING push+test. Also push updated bringup-pad.dtb (0x01) to eMMC /kexec.
- Expected: "panel left on by the boot loader, taking it over", prepare wake path (NO "full init"), mode 69000 kHz, FSM alive, panel WHITE.

## Addendum 84 (2026-12-09, PAUSE — img40 pushed, v33 run botched, next-session plan)

- img40 + dtb(flag 0x01) are ON eMMC /kexec (md5 verified: boot.img40 8986db4c081e23ec11d13d613afedc63, bringup-pad.dtb c10f7d9b08266d95fd6460193377835f). recipe v33 = /tmp/w74/UBOOT-HANDOVER-CMDS-v33.txt (v32 + boot.img40; CMA patch 0x47da5250/5264/526c, eMMC dtb patch 0x65000250/264/26c, bootargs keeps clk_ignore_unused).
- img40 contents: modx20 = modx19 (dsi.ko 19c7f604 takeover, tcon 920e82e2, mixer 9d07d8c4) + panel.ko 7776cab8 (probe boot_on branch now sets asleep=true → prepare does ut-0058 wake: sleep-out+120ms+display-on in LP, NO reset, config kept); init insmod line: `ins $M/panel-trimui-smart-pro-s.ko init_hs=0 mode_clock=69000` (no force_cold_init); dtb panel reset-gpios flag 0x01 = GPIO_ACTIVE_LOW (matches ut todos/0017; vendor compiled dtb shows 0x00 but vendor inverts in sw). rsz 0x84f5fa, size 0x3dd5800.
- v33 test run was BOTCHED: chunked sender skipped line 46 (`setenv bootargs ...`) — bootm ran with STOCK env bootargs. Result: serial silent after bootm echo, panel = FROZEN VENDOR SPLASH. Do not conclude anything about img40 from this run.
- NEXT SESSION PLAN: SD still out. Power-cycle → at vendor => run v33 in chunks [0-11],[12-23],[24-35],[36-46] then CONFIRM "setenv bootargs" echo appears in serial output, THEN send bootm (line 47). Watch for: "panel left on by the boot loader, taking it over" (boot_on=true now that flag is ACTIVE_LOW), prepare wake path (no "full init"), "mode 69000 kHz", FSM alive (TRI1 advancing, FIFO 0x2f4=0xF0390000), 0 flip timeouts, panel WHITE (init's dd white fill).
- RECIPE RUNNER GOTCHA: each run_typescript call has a 60s budget; each u-boot cmd = 1 write + several reads ≈ 5-6s → ~9-11 cmds per call max. Always verify the LAST prep line (setenv) was sent before bootm. Serial output is noisy/garbled — detect prompt with /=>\s*$/ on from:'end' maxBytes 2000-3000 waitMs 1200-1500.
- Serial bridge: adapter re-enumerates ttyUSB0<->ttyUSB1 on each power-cycle; kill stale socat, restart `socat - /dev/ttyUSBX,raw,echo=0,b115200,icanon=0` via tools.process.start; current device node was ttyUSB1 last time. ONE command per write at =>.
- Push path for new images: SD-in boot (SD raw 0x8000 has mainline SPL 2026.07 → mainline system, ssh root@100.80.96.57 tailscale — allow ~1-2 min after boot; LAN 10.160.1.x scan as fallback), scp image+dtb to /tmp, `mount /dev/mmcblk2p6 /mnt/emmc && cp /tmp/boot.imgNN /mnt/emmc/kexec/ && cp /tmp/bringup-pad.dtb /mnt/emmc/kexec/ && sync && md5sum ... && umount`, then SD-out power-cycle.
- Build recipe: edit /tmp/w74/bootpkg/irfs15/init (busybox sh -n check!), `cd irfs15 && tar czf mods.tgz -C /tmp/w74/modxNN . && find . | cpio -o -H newc | gzip > ../initramfs-testNN.cpio.gz`; python assemble hdr12.bin (patch ramdisk_size @0x10) + pad(Image)+pad(cpio)+pad(bringup-pad.dtb); CMA patch addr = 0x44000000 + 0x800 + pg(ksz) + pg(rsz) + 0x250 — RECOMPUTE per image (rsz changes shift it!); recipe = sed 's/boot.imgNN/boot.imgMM/' of previous. NEVER rebuild kernel Image (md5 37b07087).
- KEY FACTS (verified): root cause of grey/scanlines = clk_disable_unused gating DE bus clock → fixed by clk_ignore_unused in bootargs. ut 0058: full reset+re-init on this ER68576 DDIC = commands land but NO picture (backlight only) — must take over bootloader-configured panel and only wake from sleep-in. ut 0039: boot_on = gpiod_get_value(reset)==0 (level only). Stock timings: 69000 kHz h[720 752 756 844] v[1280 1296 1300 1309]. Panel rails: cldo4 3.3V (power0) + cldo1/vcc-1v8-io 1.8V (power1) — both must be enabled. LP DCS reads fail (-5/-110) on this host; manual DCS writes park the video FSM — never send debug DCS on a boot you want to judge visually. Panel debug params at /sys/module/panel_trimui_smart_pro_s/parameters/{dcs,dcs_read,dcs_lpm,init_hs,...}.
- ut private patches local copy: /home/dio/Downloads/the community port-private/extracted/trimui-smart-pro-s-patches-7.2/ (README.md has the full analysis; A2-panel-init-table/0057+0058, C-bootloader-handover/0038+0039+0050, 0033 = init in command mode fixes -110).
- eMMC /kexec currently has boot.img27..40 + bringup-pad.dtb (latest, flag 0x01). img31 (md5 deb67305...) = last image that booted to a WORKING shell with alive pipeline (v26 recipe + clk_ignore_unused) but backlight-only panel.

## Addendum 85 (2026-12-09, img40 = PICTURE! white bar + scanlines => clock mismatch; img41 = 62MHz)

- v33 run properly (all 48 lines, setenv verified): boot_on=TRUE ("panel left on by the boot loader, taking it over"), mode 69000 kHz, DSI takeover, display-on err=0, fb0, white fill done, shell live. PANEL SHOWS A PICTURE: perfect white bar on part of the screen, then heavy scanlines + artifacts on the right (user photo).
- Live regs on img40 boot: TRI1 running, DSI 0x2f0=0x00300003 (inst 3 loop), but FIFO 0x2f4=0xF0010000 — fill only 0x01 vs healthy 0x39 (img36) => FIFO STARVING/underrun mid-frame. Cause: mode_clock=69000 makes TCON push 69 Mpps but takeover keeps vendor PHY DISPLL at 372 Mbps/lane = 62 Mpps (372*4/24) => TCON outruns lanes => scanlines after the first part of the frame.
- FIX: img41 = img40 with insmod mode_clock=62000 (matches taken-over 372 PHY; vendor actual scanout is 62 MHz — the "69000" in vendor logs is nominal). boot.img41 md5 7a27af156da3d05854c0111719eba872, rsz 0x84f5f6, CMA 0x47da5250/5264/526c. recipe v34 = v33 + boot.img41. PENDING push+test; expect FULL clean white, FIFO fill ~0x39.
- Do NOT re-program the PHY PLL on takeover (clk_set_rate glitch freezes TRI1) — match TCON to the taken-over PHY instead.

## Addendum 86 (2026-12-10, img40 photo: docs/IMG20261210103421.jpg)

- Photo confirms: full frame is white data but most of the panel shows fine horizontal scanlines (line-to-line jitter), with a perfectly clean solid white vertical bar on the right ~15% of the width + small artifacts at the bottom edge. Consistent with FIFO underrun mid-frame (fill 0x01) from the 69MHz-TCON vs 372Mbps-PHY mismatch. img41 (62 MHz) should clean it up.

## Addendum 87 (2026-12-10, img41 = WORKING PICTURE! mostly clean white, minor right band + bottom dots)

- v34 run clean (single socat bridge — killing stale duplicate socats fixed the garbled-serial hangs): img41 booted, boot_on takeover, mode 62000 kHz (matches 372Mbps PHY), display-on err=0, fb0, white fill, shell live. TRI1 running, DSI FIFO 0x2f4=0xF0220000 (fill 0x22), 0 flip timeouts.
- PANEL: photo docs/IMG20261210121805.jpg — full panel lit, white/grey fill, NO scanlines (vs img40's heavy scanlines). Remaining minor artifacts: vertical band on right ~15% width (slightly different shade) + row of dark dots along bottom edge. Both img40 and img41 photos show the right band => likely per-line length slightly off (ut 0037: DSI line must be exactly htotal*3 bytes; a few bytes drift => right band + bottom dots from accumulated wrap). Our driver hardcodes vendor blanking HSA=2/HBP=254/HFP=84 + exact_line_blanking=true (vblk lane pad), but on TAKEOVER setup_timings may be skipped (regs stay vendor's) — verify live 0x5508000 0x0c0/0xc8/0xd0 vs vendor capture at => next session.
- img41 md5 7a27af156da3d05854c0111719eba872 on eMMC /kexec; recipe v34 = /tmp/w74/UBOOT-HANDOVER-CMDS-v34.txt. img41 = modx20 + init `init_hs=0 mode_clock=62000` + dtb flag 0x01. THIS IS THE NEW KNOWN-GOOD: boot.img41 + v34.
- SERIAL LESSON: only ONE socat bridge may hold the ttyUSB node — kill stale ones (`ps aux | grep socat`) before starting a new one, else commands get garbled and bootm hangs with frozen splash.
- Remaining TODO: fine-tune right band/bottom dots (DSI line length vs TCON), rotation=270 (Tisserand sun4i-dsi orientation patch), fan+LEDs, cold-boot flip timeouts, then GH handoff update. handoff pushes authorized but keep local until user says otherwise.

## Addendum 88 (2026-12-10, live regs vs vendor => : IDENTICAL, artifacts not timing)

- Compared img41 live (shell) vs vendor u-boot => (splash streaming, working): DSI blanking 0x0c0-0x0d4, 0x0b0-0x0b4, BASIC0 0x010, INST 0x048 ALL IDENTICAL (HSA0=06000219 f0b80000 0900fe19 b49a0000, HFP 35005419 757a0000, BLK 12000021 01000031, ctl0=00030001, inst=63f07602). TCON 0x40-0x54 IDENTICAL (ctl=81000020 dclk=f0000001 b0=02cf04ff b1=034b005b b2=0a3a000c b3=00030003). safe_period 0x1f0: ours 0x0bb80003 (stock-kernel value) vs u-boot=> 0x040b0003 (u-boot's own) — both fine. TCON-TOP 0x0c=0x22 0x20=0x20000 same. Only diffs: DSI 0x04 = 0x00030004 (ours) vs 0x00020004 (vendor, bit16) and FIFO fill 0x22 (ours, 62MHz) vs 0x39 (vendor) — both stream with 0 flip timeouts.
- CONCLUSION: register state matches the working vendor splash => right-band + bottom-dots artifacts in IMG20261210121805.jpg are NOT DSI/TCON timing — likely panel-inherent or fbcon/DE-side. Display pipeline is functionally DONE for handover purposes.
- Next TODO order: rotation=270 (Tisserand sun4i-dsi orientation-from-panel-node patch), fan+LEDs on handover boot, cold-boot (SD-out, no vendor pre-init) flip-timeout behavior, GH handoff update.

## Addendum 89 (2026-12-10, fan/LED/rotation status on handover boot img41)

- Fan WORKS on handover boot: hwmon7 "pwmfan" pwm=96 (lowest cooling level 0x60 of cooling-levels <0x60 0x80 ... 0xff>), pwm-fan probed (supplier platform:2000c00.pwm, DT pwms=<&pwm 10 40000 PWM_INVERTED>). Fan spins at min speed; chirp not implemented (GH issue has docs).
- Backlight on: /sys/class/backlight/backlight brightness=50 bl_power=0. sideboard-5v-en (PK15, gpio-335 out hi) + ledarray-en enabled.
- LED ring: 17 leds registered (sun50i-a100-ledc 2008000, PH19 muxed to ledc) but physically DARK despite brightness=100 (user: "only status led is on" — the axp charger LED works). LEDC regs: 0x02008000=0x000A00BC 0x...004=0x02A70214 0x...010=0x000000FF. TODO: find LEDC enable bit / why ring dark on handover (worked on SD boot with bringup-new8.dtb).
- Rotation: NOT an issue on handover — bootloader sets MADCTL (our init seq has 0x36,0x14 but is skipped on takeover; panel keeps bootloader orientation, photos confirm correct). Tisserand orientation patch only matters for cold boot.
- Display handover = FUNCTIONALLY COMPLETE (img41 + v34). Remaining: LED ring fix, cold-boot (no bootloader pre-init) behavior, GH handoff update for ut.

## Addendum 90 (2026-12-10, img42: DE33 OVL fmt 0x04->0x08 fix built; PAUSE)

- Color-bar test on img41 revealed fine vertical stripes (docs/IMG20261210134942.jpg) on non-uniform content — white fills hid it. Root cause: OVL layer fmt field 0x04 (old BSP enum XRGB8888) misreads the 32bpp fb in DE33; vendor's working layer uses fmt **0x08** (VI0 attctl=0xFF008003 at =>). Fixed in sun55i_de.c sun55i_de_fmt: XRGB8888 -> 0x08. sun8i-mixer.ko rebuilt md5 36a4dc1ea0b759b250b3d505f458b5b3.
- img42 = modx21 (modx20 + mixer 36a4dc1e) + same init/dtb as img41. boot.img42 md5 45dca4d4c0988521dbeeac0c771caff3 on eMMC /kexec (verified). recipe v35 = v34 + boot.img42. Boot log confirms hw_attctl=ff000803 (fmt 0x08 applied), FIFO 0x2f4=0xF0390000 (healthy fill 0x39), 0 flip timeouts, white fill OK.
- Visual confirmation of bars on img42 PENDING — user saw "white screen only" when checking (bars were written to fb0 but not visually confirmed; may need re-test next session: boot v35, dd /tmp/f pattern... note /tmp/f is on the DEVICE from previous boot — gone after reboot! Regenerate the bar pattern on the device or push a pattern file).
- To re-test next session: boot v35 -> shell -> rebuild /tmp/line (8 bars x 90px) + /tmp/f (1280 lines) as in addendum transcript -> dd to /dev/fb0 -> photo.
- Handoff pushed to GH up to addendum 89 (commit d1acb97).

## Addendum 91 (2026-12-11, img46 = FULL WORKING DISPLAY, colors verified)

- img44 (panel.ko aa4c66f4): boot_on takeover no longer fires LP wake commands mid-takeover (asleep=false at probe); enable() now sends HS sleep-out(0x11)+display-on(0x29) after video flows (err=0). Panel wakes (was backlight-only). ut's "LP commands don't reach this DDIC" confirmed: the img43 regression was the LP wake at prepare().
- ROOT CAUSE of grey/scanlines/mangled: the RTMX port2chn mux routes the display to the boot loader's VI0 channel (phys chn 0, layer regs at DE base+0x101000 = 0x5101000), NOT the UI channel (phys chn 6, 0x51c1000) the driver staged. VI0 kept bootloader laddr 0x7BB7C000 (splash fb) -> grey/scanlines. Fix in sun55i_de.c: `vi0_takeover` flag; sun55i_de_layer_update() mirrors to VI0 block: attctl=0xFF008003 (fmt 0 + bit15, vendor value), size=(h-1)<<16|(w-1) i.e. 0x04FF02CF for 720x1280 (DE33 layer size is width-LOW, opposite of TCON BASIC0), pitch=fb pitch, laddr at +0x18/+0x1c (VI lay header layout differs from UI block: laddr at +0x18 not +0x10).
- Routing must match vendor: blender ROUTE 0x5281080 = 0x00FFFFF0 (pipe0->chn0) and detop port2chn 0x5008028 = 0x000A9810 (port2chn_mux default + init param changed 0x9810->0xa9810). With 0x32/0x9810 the panel still showed the stale VI0.
- Verified live (img45 pokes, then img46 driver-only): VI0 0x5101000=FF008003, 0x...004=04FF02CF, 0x...00c=0B40, 0x...018=48100000; ROUTE=00FFFFF0; port2chn=A9810. Solid red OK; R/G/B/W band test -> docs/IMG20261211160139.jpg: PERFECT saturated white/blue/green/red bands (panel MADCTL rotates 90deg; fb portrait 720x1280). No scanlines, no grey. One tiny blinking artifact at one panel corner remains (RCQ arm edge) - TODO minor.
- bootdelay=30 saved to eMMC env for test sessions (was 3) - RESTORE to 3 before rollout.
- img46: boot.img46 md5 4f1b4eb8dbde4981e8e7c3ca5a46db4e on eMMC /kexec (verified), recipe v40 /tmp/w74/UBOOT-HANDOVER-CMDS-v40.txt (CMA patch 0x47da5a50/5a64/5a6c). modx22: mixer 69f3ca26, panel aa4c66f4. Handover display = DONE.
- Lesson: ext4load from hot-inserted SD fails ("Bad device mmc 0") -> bootm on garbage -> u-boot data abort hang; always cold-boot with SD in or mmc rescan first.

## Addendum 92 (2026-12-11 evening, PAUSE - boot logs on panel OK, LED ring next)

- console=tty0 added to bootargs (recipe v41/v42): boot logs render on the panel (photo docs/IMG20261211161521.jpg). The white streak artifact was the fbcon cursor -> vt.global_cursor_default=0 (v42). v43 = bootargs reordered with console=ttyS0,115200 LAST so /dev/console stays on serial (shell via serial) while the panel still shows logs.
- bootdelay=30 saved on eMMC u-boot env for testing - RESTORE 3 before rollout.
- Recipes v40-v43 in /tmp/w74/UBOOT-HANDOVER-CMDS-v4*.txt; img46 md5 4f1b4eb8... on eMMC /kexec.
- TODO next: LED ring (17x sun50i-a100-ledc @0x2008000 dark despite brightness=100; regs 0x02008000=0x000A00BC, 0x004=0x02A70214, 0x010=0xFF), cold boot, fan chirp, restore bootdelay=3.

## Addendum 93 (2026-12-11, img47: LED ring fixed at boot; status)

- LED ring WORKING: init now lights all 17 rgb:indicator-* white (multi_intensity 255 255 255, brightness 64) right after insmod leds-sun50i-a100.ko. Root cause of earlier darkness: nothing drove brightness at boot + LEDC_EN only set during a transfer; sysfs writes trigger the transfer and the ring lights (verified live + at boot on img47). PH19 mux live=2 works (sun55i ledc fn), LEDC clocks on via clk_ignore_unused.
- img47 md5 f45e2fa2d741c7b5c3dfce6e23104d78 on eMMC /kexec, recipe v44 (= v43 + img47). Boot: panel logs (console=tty0, cursor off), serial shell (ttyS0 last), LEDs white.

## Addendum 94 (2026-12-11, cold-boot probe: panel cold init OK, DSI host side parks)

- Live cold-init test on img47: rmmod panel + insmod force_cold_init=1 init_hs=1 mode_clock=62000 -> panel FULL reset+HS init ran fine ("prepare: init in HS mode", "init replay accum_err=0", post-init RDDPM(0x0a)=0x08 display-on). So the ER68576 cold init sequence itself works under our driver.
- BUT the DSI host side parks: after the cold path's reset+reconfig, BASIC_CTL1 VIDEO_MODE bit0 gets cleared (0x5508010=0x00030000), FIFO empties (0x55082f4=0), FSM-PARK logged, 3 flip_done timeouts, panel BLACK (backlight only). Manual devmem of VIDEO_MODE doesn't stick (park logic owns it). => cold boot needs the HSD video re-arm after the cold host reconfig (same class of fix as the takeover branch's sun6i_dsi_start(DSI_START_HSD) at encoder_enable), plus DE/TCON cold bring-up. TODO for ut collaboration.
- Recovery confirmed: reboot via v44 -> takeover boot healthy again (display-on err=0, white fill, shell, LEDs).

## Addendum 95 (2026-12-11, cold-boot image img48: panel cold init OK, DSI engine parks on cold path)

- img48 (md5 53b280ca0ee6c6632037a3834fdee22f, recipe v45) = irfs-cold: sun6i_mipi_dsi.ko force_cold=1 (new module param skipping the boot-loader link takeover; variant boot_handover now true by default), panel force_cold_init=1 init_hs=1.
- Result: panel FULL cold init works at boot ("panel off, full init", "init in HS mode", accum_err=0, enable HS display-on err=0). BUT DSI instruction engine parks: CTL0 INST_ST=0, FIFO=0, LINE=0, flip_done timeouts, panel BLACK. CTL1 VIDEO_MODE is set (0x15); TCON_CTL=0x80000000, CPUIF=0x10000005 (vendor 0x10010005 bit16 tried, no help). Manual TRANS_START pokes don't revive the engine - needs the proper HSD chain start after cold reconfig + working TCON CPU-IF feed (the long-standing addendum-2 issue; takeover path avoids it via bootloader's live trigger + HSD re-arm).
- Conclusion: handover/takeover boot (img47 + v44) remains the working configuration; true cold boot blocked on TCON->DSI video feed from cold, same class as the CPU-IF trigger problem.

## Addendum 96 (2026-12-14, cold-boot video pipeline FIXED; panel re-init stays black = ut-slayer 0058)

- FIX (sun6i_mipi_dsi.c encoder_enable, cold path): after `drm_panel_enable()` in the panel_enable_after_video branch, re-arm `sun6i_dsi_start(dsi, DSI_START_HSD)`. The enable's display-on DCS runs after the HSD arm and parks the instruction engine (INST_JUMP_SEL=0x000f0004, INST_ST=0, line=0) — img49 measured exactly that. Takeover branch already did this; cold path didn't. sun6i_mipi_dsi.ko now md5 e0655763893e421737da7e4629175250 (in modx22).
- img50 (md5 b04361da6f48ff9db0b881585706512c, recipe v47) = that fix: 0 FSM-PARK, 0 flip timeouts, live CTL0=0x00030001, JUMP_SEL=0x63F07602, LINE advancing, inst loop 0x00300003 — DSI video engine healthy from cold.
- img51 (md5 56298f6a79c2153f94fc9438d555337b, recipe v48) = img50 + tcon params cpu_if_auto=0 vblank_update=0 (match img47; img49/50's cpu_if_auto=1 set CPU_IF AUTO bit17 and starved the FIFO, fill 0x01-0x5D vs healthy 0x39). Live: CPU_IF=0x10000007, FIFO 0xF0390000 (fill 0x39, == img47), PHY PLL lock ok (0x55090e0 bit26), DE VI0 attctl=0xFF008003 size=0x04FF02CF laddr=0x48100000 (== fb0, white), ROUTE=0x00FFFFF0 port2chn=0xA9810. Cold video pipeline now byte-identical to the working img47 baseline.
- img52 (md5 6d37835b24a769fab4bda85489d9924f, recipe v49) = img51 + panel init_hs=0 (LP cold init, vendor-u-boot style). Same result.
- PANEL GLASS STILL BLACK (backlight only) on img49-52. Runtime DCS reads fail EIO in HS video mode (expected); manual LP DCS 0x11/0x29 via /sys/module/.../dcs report success but panel stays black. This is ut-slayer 0058 (already noted in panel-trimui-smart-pro-s.c): full GPIO reset + re-init leaves this ER68576 black; only wake-from-sleep (takeover) works. Vendor u-boot cold init does work, so a true cold init is possible in principle — our reset+replay path blackens the DDIC (regulator sequence / reset timing / init pacing to investigate separately).
- CONCLUSION: img47 + recipe v44 remains the working handover config (panel colors verified, boot logs on tty0, LED ring white, serial shell). Cold-boot DSI/DE/TCON side is fixed (img51/52 stream video correctly); cold display is blocked only by the panel reset+reinit black (0058), not by the host pipeline.
- Images on eMMC /kexec: img47 f45e2fa2 (WORKING), img48 53b280ca, img49 7ef01552, img50 b04361da, img51 56298f6a, img52 6d37835b. Recipes v44-v49 in /tmp/w74/UBOOT-HANDOVER-CMDS-v4*.txt (CMA patch 0x47da5a50/5a64/5a6c, all same size 64839680).
- Push method: when the SD image is booted, scp laptop->device over tailscale (ssh root@100.80.96.57, no pw) then mount /dev/mmcblk2p6 and cp to /kexec — faster than copying via the SD fs. Writing to /dev/sdb1: verify the mount actually succeeded and md5 on the mounted fs after sync (one failed mount silently wrote to the laptop fs).
- SD slot: vendor u-boot often misses a hot-inserted SD ("MMC Device 0 not found" even after mmc rescan) — power-cycle with the SD inserted.
- bootdelay still 30 on eMMC env — RESTORE 3 before rollout.

## Addendum 97 (2026-12-14, bisect: panel GPIO reset+re-init is the blackener, DSI cold reset is fine)

- img53 (md5 d190ecb7e910a3079bca802f6fc4c907, recipe v50) = DSI host COLD (force_cold=1) + panel wake-only (force_cold_init=0): panel WORKS — u-boot splash then boot logs on panel (some artifacts vs clean takeover), LEDs lit, 0 FSM-PARK. => cold DSI host reset/re-init is NOT the problem.
- img54 (md5 f9bb4e79a8791e3a7838aaeab7e27fa9, recipe v51) = DSI takeover + panel force_cold_init=1 (GPIO reset + full LP re-init): panel BLACK (backlight only), even after direct white/red fb0 fills. Post-init RDDPM read EIO (-5) in this context. => panel reset+re-init blackens the DDIC even with a healthy bootloader DSI link.
- img55 (md5 6614380ea9bc7c923102cd57bbbce5f1, recipe v52) = cold DSI + panel full LP init with a523_prepare_trigger=0 (no video trigger armed before init; init accum_err=0, RDDPM=0x08, enable err=0): still BLACK. => not a video-during-init ordering issue.
- CONCLUSION (matches ut-slayer 0058): under mainline 7.4 the ER68576 never comes back from a GPIO reset + re-init, no matter the DSI/PHY/TCON state or init mode; only wake-from-sleep (sleep-out+display-on with config kept) works. Vendor u-boot does a successful cold init, so the delta lives in the vendor u-boot DSI/PHY/panel bring-up that mainline does not replicate (host regs match the stock oracle, so it is likely a transient sequencing the oracle dump can't show).
- PRACTICAL: handover boot must keep panel wake-only (never assert the panel reset GPIO): img47+v44 (clean) or img53+v50 (cold DSI host, works but with artifacts). True cold boot (mainline u-boot, no bootloader panel init) remains blocked on the panel reset+re-init black — needs the vendor u-boot bring-up diffed transient-by-transient.
- All images on eMMC /kexec: img47 f45e2fa2 (clean working), img53 d190ecb7, img54 f9bb4e79, img55 6614380e (+ img48-52 from addendum 96). Recipes v44-v52 in /tmp/w74/.

## Addendum 98 (2026-12-14/15, wifi+fans+bootdelay DONE on img63; device now network-reachable without SD)

- img63 (md5 0effe091d9c169c4be14ee0ba88d49baa, recipe v60) = img47 takeover + wifi/fan/net init, all payloads loaded from eMMC /kexec at boot (boot image stays 64839680 B, CMA patch 0x47da5a50 unchanged):
  - /kexec/wifi/: aic8800 modules (cfg80211, aic8800_bsp, aic8800_fdrv), firmware aic8800_sdio, wpa_supplicant + libs, wpa_supplicant.conf (2 home networks). Init mounts /dev/mmcblk2p6, insmods, wpa_supplicant -B nl80211, udhcpc with custom -s script (busybox default.script absent) in a retry loop. Result: wlan0 inet 10.200.1.64/8 at boot, no manual steps.
  - /kexec/net/: tailscaled+tailscale (static Go) + tailscaled.state, sshd + host keys + authorized_keys + libs + tun.ko. Init copies libs to /lib, writes root+sshd into /etc/passwd & /etc/group, chown 0:0 /root, starts tailscaled --state=... --port=41641 and sshd (payload sshd_config: PermitRootLogin yes, StrictModes no — initramfs /root is uid 1000). Result: tailscale0 = 100.80.96.57, ssh root@100.80.96.57 (BatchMode, laptop key) works. NOTE: scp subsystem missing -> push files via `cat img | ssh root@100.80.96.57 'cat > /tmp/...'`, no SD needed anymore.
- Fan: init chirps cooling_device0 to state 5 for ~3s then back to 0 (DT floor pwm 96); logged "fan chirp done pwm=96". Fan audibly chirps at boot and settles at floor.
- bootdelay restored to 3 on eMMC u-boot env (setenv bootdelay 3; saveenv; verified printenv bootdelay=3).
- CAUTION learned: boot image must stay <= ~64.8MB — img56 at 74MB (payload inside cpio) hung instantly at "Starting kernel" (image spans into CMA 0x48000000+ / clobbers boot state). Keep payloads on eMMC, not in the image.
- img56 (74MB, wifi-in-cpio) md5 646c38c7 hangs — do not use. Working takeover images: img47 (f45e2fa2, minimal), img63 (0effe091, wifi+fan+net). Recipes v44..v60 in /tmp/w74/.

## Addendum 99 (2026-12-15, shutdown-auto-reboot quirk ROOT-CAUSED & FIXED in img64)

- Symptom: `shutdown && exit` over ssh appeared to shut down then the board rebooted seconds later (not on charger).
- Root cause: on our busybox initramfs PID 1 is a shell loop, so plain `shutdown`/`poweroff` (which only signal init without -f) were NO-OPS. The kernel side is fine: 7.4-rc1 already has the AXP717 SOFT_PWROFF (0x27 bit0) power-off upstream (axp20x_power_off case AXP717_ID + writeable range), verified live: `poweroff -f` -> "reboot: Power down" -> board stays OFF (no u-boot banner for minutes, ssh dead). The earlier "reboot after shutdown" was the no-op shutdown + manual power-cycle confusion; i2c poke of 0x27 is blocked ("Device or resource busy", driver holds it), so no userspace workaround was possible - the wrapper is the fix.
- FIX (img64, md5 99da5aa3adc1714c20b443715709cf5a, recipe v61): init overwrites /bin/poweroff and /bin/shutdown with wrappers that exec `busybox poweroff -f`. NO kernel rebuild (Image still md5 37b07087039fdc03189b51123ba9e309). Verified: `shutdown` over ssh -> clean power off, stays off.
- Note: warm `reboot` remains broken on this board (warm-reset path hangs; known) - poweroff -f is the reliable off; power button boots it back.
