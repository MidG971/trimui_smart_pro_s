<!-- SPDX-License-Identifier: (GPL-2.0-only OR MIT) -->
<!-- Copyright (C) 2026 Midgy BALON -->

# Allwinner A523 / Trimui Smart Pro S — Mainline Linux

Mainline Linux bring-up for the **Trimui Smart Pro S** retro-gaming handheld
(board `A523-PRO2-AXP717C`, model TG5050), based on the Allwinner **A523**
(`sun55iw3p1`) — built on the upstream `sun55i-a523.dtsi` and modeled on the
`sun55i-t527-avaota-a1` board (same SoC family).

📖 **Full documentation lives in the [Wiki](https://github.com/MidG971/trimui_smart_pro_s/wiki)** —
[Roadmap](https://github.com/MidG971/trimui_smart_pro_s/wiki/Roadmap) ·
[Status](https://github.com/MidG971/trimui_smart_pro_s/wiki/Status) ·
[Hardware Overview](https://github.com/MidG971/trimui_smart_pro_s/wiki/Hardware-Overview) ·
[Bring-Up Runbook](https://github.com/MidG971/trimui_smart_pro_s/wiki/Bring-Up-Runbook) ·
[Building](https://github.com/MidG971/trimui_smart_pro_s/wiki/Building)

> ## ⚠️ Experimental — use at your own risk
> This is an **active bring-up effort**, not production firmware. It **boots mainline Linux on real
> hardware** with **WiFi + Bluetooth, storage, PMIC/battery, USB2 host, the GPU, the full input/audio/
> peripheral stack, and the display fully working** (games render) — though it is **not yet
> upstream-clean**, and the device tree may still change. Flashing or FEL-booting
> custom firmware **can permanently brick your
> device**, corrupt data, or damage hardware. **No warranty, no liability — you use
> this entirely at your own risk.** Back up your stock firmware first. Booting from
> microSD leaves the eMMC untouched (pull the card to return to stock), and the vendor
> `trimui_tg5050.awing` factory-restore is the brick lifeline.

## Where things stand

**2026-12-28 — the device runs a custom v7.4.0-rc4-based build ("opp14") from eMMC, with the display
fully working and games rendering.** Full component chart in the
[wiki Status](https://github.com/MidG971/trimui_smart_pro_s/wiki/Status).

**Working on hardware:**

- **Display** — fb0, 720×1280 panel streaming ~56–63 Hz, games render
- **Both CPU clusters** — DVFS scaling, verified at 1800/2160 MHz under torture
- **Thermals** — 5 THS zones + temperature-controlled `pwm-fan`; torture matrix 6/6 clean

  (max ~50.7 °C @ 24 °C ambient, no throttle — `mainline-coldboot/torture/TEMPS-VS-LOAD.md`)

- **Charge LED** — fixed (`axp20x-chgarger-led`, patches `0060`+`0064`)
- **Warm reboot** — fixed (opp17: PMIC power-cycle via SOFT_PWROFF, patches `0047`+`0066`)
- **WiFi + Bluetooth** (AIC8800), storage (SD + eMMC), PMIC/battery gauge, USB2 host, Mali-G57 GPU,

  gamepad (rumble), analog audio + mic, RGB ring, vibrator, RTC, zram

**Open bugs:**

- **USB plug/unplug randomly cold-resets the SoC** (PWROK glitch on VBUS edge, PMIC alive — board-level; avoid plug/unplug while running)
- **USB plug/unplug = full PMIC cold reset** — AXP717 root-cause in progress (REG `0x21` PWROFF-status

  latch; REG `0x23` DCDC UVP/OVP poweroff enable is the prime suspect; type-C CC regs `0xe1–0xe7`
  in-tree via `0065`)

**Next (opp15):**

- Re-apply upstream patches `0061–0063` (pinctrl v5 A523 hunks, dt-bindings, leow149 AXP717 ccc), rebuild, reflash
- THS switch-over to Kalashnikov's upstream A523 series on merge (drop local `0021–0023`)
- U-Boot `bootdelay=10` saved; games-SD `boot.fit` is the proven recovery image (`mainline-coldboot/uboot-recovery-cmds.txt`)

<details>
<summary><b>History — how it got here (2026-08 → 2026-11, superseded details)</b></summary>

**🎉 Mainline Linux boots on the device — all the way to an interactive shell.** The full
chain works on real silicon: **BROM → SPL → BL31 → U-Boot → distro-boot → Linux (v7.2-rc3)
→ busybox shell** (over a UART on PB9/PB10). Working today: 8× Cortex-A55 **SMP**, **DRAM**
(1 GiB), **microSD + eMMC** (the kernel `sunxi-mmc` new-timings path), the **AXP2202/AXP717
PMIC** + regulators, the **battery fuel gauge** (charge %, voltage, charge current/status, and
USB-power detection straight from the AXP717 hardware E-gauge), **USB2** host, the **Mali-G57
GPU** (Panfrost), the RTC, and — the latest — **on-board WiFi** (AIC8800D80 → `wlan0`), with the
device reachable **headless over Tailscale**.

**Kernel base — tracking the latest rc.** The port is maintained against mainline's newest release
candidate, and the device now boots **v7.4-rc1** (current), with **v7.3-rc7** and **v7.2-rc3** kept as fallbacks via
`extlinux`. Of the patches we had tracked for upstreaming, two genuinely merged and are dropped on 7.3
— the **pinctrl voltage-withstand** fix and the **AXP20x power-off/restart**. The **A523 CPU-CCU
(cpufreq)**, **THS thermal**, and **audio codec** series were *posted* upstream but are **not in
mainline yet**, so we still carry them. The AIC8800 Wi-Fi driver needs a small per-rc cfg80211 fixup:
the 7.3 cookie-by-value change (`kernel/aic8800/aic8800-warpme-v7.3.patch`) and, for 7.4, the
key-callback `bool pairwise` -> `enum nl80211_key_type` change (`kernel/aic8800/aic8800-warpme-v7.4.patch`).

**v7.4-rc1 on hardware (validated 2026-11-02):** boots clean (no oops), Wi-Fi/Tailscale, **Bluetooth**, the **gamepad**, eMMC/SD, and **thermals** (5 zones +
temperature-controlled `pwm-fan`, via the re-applied THS patches `0021-0023` + `dts/staging/trimui-thermal.dtsi`)
all work on the device, carried forward from the equally-validated v7.3-rc7 by a conflict-free rebase.
The **display** pipeline binds (panel/TCON/DSI/mixer; `card1-DSI-1 connected`, `/dev/fb0`) and the DDIC
runs cool, but does **not** yet show a usable image: the DE never completes a frame to the TCON in
command/8080 mode (see `docs/DISPLAY-PORT-STATUS.md` + `docs/A523-DE33-RT-HANDOFF-QUESTION.md`).
Currently **off** pending a patch rebase: **cpufreq** (CPU-CCU)
and **audio** (codec). See `CONTRIBUTING.md` on reproducibility — on-device results override build-only claims.

**What cracked the months-long boot blocker** — all three were SPL-stage config bugs, all
found the moment a UART gave us eyes, and *none* were what we'd theorized:

1. **DRAM parameters** — the hand-decoded LPDDR4 timings failed training; the values proven

   on the Radxa Cubie A5E (same SoC + LPDDR4) train correctly and auto-size to 1 GiB.

2. **FIT sector** — the SPL read U-Boot from the wrong raw sector (a broken `spl_size`-based

   calc); pinned to the configured sector.

3. **FIT offset** — a stray `+8 KiB` `DATA_PART_OFFSET` overshot the FIT header.

The long-suspected "A523 U-Boot MMC driver" was **never** the problem — boot simply never
reached U-Boot. A real **`sun55i_a523` BL31** (from Jernej Škrabec's `a523-v4` TF-A branch)

+ mainline U-Boot do the rest. The U-Boot side is the

[`trimui-2026.10`](https://github.com/MidG971/u-boot/tree/trimui-2026.10) branch of our fork.

**WiFi + headless networking (latest).** On-board **WiFi is up on hardware** — the AIC8800D80 SDIO
chip enumerates on `mmc1`, firmware loads (from `/lib/firmware/aic8800_sdio/`), and **`wlan0` scans
and associates** (WPA2, 5 GHz VHT). The wall was the power-on sequence: the vendor `sunxi-rfkill`
drives **three** chip enables (`power_en` PL7 + `chip_en` PM5 + `wlan_regon` PM1) and mainline was
driving only `wlan_regon`, so the chip stayed silent to CMD5. Adding the other two + capping SDIO to
25 MHz (the A523 sunxi-mmc high-speed read sample-phase is uncalibrated → data reads CRC-fail) brings
it fully alive. The device now runs **headless** — a Debian rootfs auto-connects WiFi and brings up
**Tailscale** on boot (a `fake-hwclock` fixes the no-persistent-RTC clock that otherwise breaks TLS),
so it's reachable over the network without the UART. *(Fix committed: `29f4eee`.)*

**Warm reboot — REGRESSED, currently broken (2026-12-28).** The old fix (an `mfd: axp20x` restart
handler via PMIC power-cycle, patch `kernel/patches/0036`) worked on the v7.2/v7.3 builds, but on the
current v7.4-based build `reboot` hangs in the PSCI/ATF restart path (data abort, level-2
translation fault) before the handler fires — **cold boots only** until the ATF / stock-`bl31.bin`
path is fixed. See the 2026-12-28 block above.

**Inputs, audio & the side-board peripherals (latest).** A cluster of subsystems came up on hardware,
most unblocked by one discovery: **PK15 is the side-board +5 V master enable** — a single load-switch gate
feeding the two gamepad MCUs, the WS2812 RGB ring and the fan (never "board-blocked", just un-gated).
HW-confirmed working: the **side keys** (an LRADC `HOLD_KEY_EN` driver fix), the **power button** (AXP2202
PEK), the **vibrator** (PH12 + PWM), **analog audio** on headphones *and* the built-in speaker (a codec-ramp + reference-LDO fix), the **RGB LED ring** (17× WS2812), the **fan**, and **Bluetooth incl. A2DP audio** to a
headset. The two **gamepad MCUs** now stream (9600-baud serial, `uart5`/`uart7`); a uinput parser is in
progress.

**Display — SOLVED (2026-12-28).** The panel is fully working on hardware: fb0, 720×1280
streaming ~56–63 Hz, games render (the earlier colour / panel-heat issues are resolved). What
remains is clean upstreaming, not function.

</details>

> **Upstream status (read this first).** The A523 display support here is **ours — it is not in
> mainline.** It builds on mainline's generic `sun4i` DRM drivers (`sun4i_tcon.c`,
> `sun6i_mipi_dsi.c`, `sun8i_mixer.c`) and the **H616 DE33** rework (Jernej Škrabec) — none of which
> contain any `sun55i-a523` display node or compatible. Our patches **`0001`–`0008`** *add* the A523
> variants (DSI host, combo-PHY + its binding, SoC display DTS nodes, TCON-LCD, DE33 mixer config,
> PWM0, panel driver) together with the board DT — so patch `0008` appends `sun55i-a523-de33-mixer-0`
> *alongside* the upstream H616 one. **There is therefore no upstream "A523 display patchset" to
> link; these patches + the drop-in drivers (`kernel/drivers/`) are the source.** And the fixes that
> *actually light the panel* — RCQ arm-at-target, the TCON CPU-interface (8080) trigger, the DSI1
> clock-gate bit 17, and the 62 MHz clocking — currently live in the **build tree, not yet as clean
> patches**. So "working" means **on this hardware, with these out-of-tree fixes — not upstream-clean.**

Working on silicon: the from-scratch
**combo-PHY DISPLL locks** (`pll_enable ret=0`), the **TCON pixel clock** runs at the correct
**93 MHz**, and the **DSI** comes up in video mode with the **panel attached + initialised**. Two
bugs were cracked to get there:

- **Combo-PHY was writing into a dead block** — its DT node was missing the APB register clock

  (`CLK_BUS_MIPI_DSI1`), so every register read/wrote to an unclocked block (all-zero read-back).
  With that plus a register-bit (ENLDOR) misdefine, wrong analog trim, and wrong PLL dividers all
  corrected, the DISPLL locks. *(HW-verified; committed.)*

- **The DSI was driving the wrong TCON** — `tcon_tv0` (the TCON-TV, no channel-0) binds before the

  LCD TCON and grabs **CRTC 0**, but `sun6i_mipi_dsi` hardcodes the encoder to `possible_crtcs =
  BIT(0)`. So `sun4i_dclk_create()` never ran on the LCD TCON and its pixel clock was NULL.
  Disabling `tcon_tv0` (no HDMI on this handheld) + pinning `tcon-ch0` to 372 MHz fixes it — dclk
  is now exactly 93 MHz. *(HW-verified; committed.)*

**The pipeline now runs end-to-end — the panel displays a full-screen image on silicon.** An
A523-specific **continuous-TCON vblank rework** got the CRTC vblank firing and every atomic commit
completing (no more `flip_done` timeouts), and three further fixes lit the panel:

- the **RCQ (Register Config Queue) arm timing** — the A523 DE-v35x latches its DE33 registers via

  RCQ, which must be kicked in the *active* region; direct-MMIO writes only ever hit a shadow that
  never latched;

- the **TCON CPU-interface (8080) trigger** that drives the DSI a frame at a time; and
- the killer, the **DSI1 clock gate** in the TCON-top — this panel is on **DSI1** (gate bit 17), not

  DSI0, so with only bit 16 set the DSI FIFO stayed empty.

With those, the panel shows a full-screen image; follow-up work fixed the **thermals + uniformity**
by coupling the TCON / DSI / DISPLL clocks down to the stock **62 MHz** (an 11 %-fast 69 MHz was
over-driving the panel), and bypassing a stale device-output CSC cleared the gross channel corruption.
But the **colour is still not right**: a residual **YUV↔RGB** conversion in the DE/DSI output path
remains to be sorted out.

**What's left on the display is colour, heat, and upstreaming — not first pixels:** the
**YUV↔RGB colour** conversion; the **panel-IC heat** — the DDIC overheats within a couple of minutes
and shows a thermal "fractal" artifact (the real robustness blocker, tied to the DSI HS-clock duty and
independent of the commit path); and reshaping the stack into clean, upstream-acceptable patches,
coordinating with the in-flight mainline DE33 work rather than duplicating it. A 2026-10-09 hardware
test showed the A523 DE also latches via **direct AHB** (like H616), so the upstream form can **drop
the BSP-derived RCQ engine** entirely — simplifying that last step.

The full boot journey + the SPL fixes are in
[`docs/BOOT-AND-FEL-NOTES.md`](docs/BOOT-AND-FEL-NOTES.md); the captured first boot to a shell
is [`docs/FIRST-MAINLINE-BOOT-2026-08-05.txt`](docs/FIRST-MAINLINE-BOOT-2026-08-05.txt). KNULLI
(a vendor-BSP CFW) also boots this board as a reference chain.

👉 Per-subsystem detail in the **[Status page](https://github.com/MidG971/trimui_smart_pro_s/wiki/Status)**;
the plan in the **[Roadmap](https://github.com/MidG971/trimui_smart_pro_s/wiki/Roadmap)**
(deep mainline bring-up → daily-driver optimization → forward-maintained).

## Help wanted 🙏

More hands are very welcome — especially anyone with the device who can capture
hardware facts or test patches.

- 📣 **Reddit:** [Help wanted — Trimui Smart Pro S mainline kernel](https://www.reddit.com/r/trimui/comments/1ug6411/help_wanted_trimui_smart_pro_s_mainline_kernel/)
- 🛠️ **How to contribute:** [`CONTRIBUTING.md`](CONTRIBUTING.md) ·

  [Code of Conduct](CODE_OF_CONDUCT.md) · [security policy](SECURITY.md)

## Build

```bash
./compile.sh                                   # board DTB only (syntax-level)
./kernel/build-trimui-kernel.sh <kernel-src>   # full kernel: patches + drivers + dtbs (v7.3-rc7)
```

Details and validation gates: [Building](https://github.com/MidG971/trimui_smart_pro_s/wiki/Building).

## Repository layout

- [`dts/`](dts/) — the board device tree (`sun55i-a523-trimui-smart-pro-s.dts`) +

  panel; [`dts/staging/`](dts/staging/) holds drafts gated on upstream work.

- [`kernel/`](kernel/) — out-of-tree drivers, the `0001`–`0011` patch series, and

  DT bindings for the not-yet-upstream display/PWM/audio stack.

- [`uboot/`](uboot/) — mainline U-Boot defconfig + the DRAM params decoded from

  this board's vendor boot0. **Binaries are intentionally not committed** — the full
  patched build tree is the [`trimui-2026.10`](https://github.com/MidG971/u-boot/tree/trimui-2026.10)
  branch of our [U-Boot fork](https://github.com/MidG971/u-boot).

- [`docs/`](docs/) — technical deep-dives (display, GPU, codec, pinmap, doc index).
- [`PORTING-NOTES.md`](PORTING-NOTES.md) / [`FIRMWARE-FINDINGS.md`](FIRMWARE-FINDINGS.md) /

  [`recon.sh`](recon.sh) — the hardware truth table, firmware-mined facts, and the
  read-only on-device collector.

## License

Copyright (C) 2026 Midgy BALON. Dual-licensed **`GPL-2.0-only OR MIT`** (your
choice), matching the kernel convention for device trees. Each file carries an
SPDX tag; full texts in [`LICENSES/`](LICENSES/), provenance in [`NOTICE`](NOTICE).
The proprietary vendor firmware and the decompiled vendor device tree are **not**
included here.

[![Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20me-ff5e5b?style=for-the-badge&logo=ko-fi&logoColor=white)](https://ko-fi.com/L0A528NNQ5)

## Star History

<a href="https://www.star-history.com/#MidG971/trimui_smart_pro_s&Date">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/svg?repos=MidG971/trimui_smart_pro_s&type=Date&theme=dark" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/svg?repos=MidG971/trimui_smart_pro_s&type=Date" />
   <img alt="Star History Chart" src="https://api.star-history.com/svg?repos=MidG971/trimui_smart_pro_s&type=Date" />
 </picture>
</a>
