# Upstream A523 THS (thermal) patch series — Kalashnikov/iuncuim — status summary 2026-12-28

## Series
- Author: Mikhail Kalashnikov (iuncuim), "Allwinner A523: add support for THS thermal sensors"
- Latest seen: v5 (lore 20260704171411, July 2026) with R-b from Chen-Yu Tsai + Philipp Zabel; repo addendum 60 (2026-12-04) notes a v7 in the 7.4-rc5 timeframe.
- Content: THS0/THS1 controllers on sun55i-a523 (sun8i_thermal driver extensions + sun55i-a523.dtsi nodes + thermal zones).
- Merge status as of 2026-12-28: NOT confirmed merged (checked lore/web + repo history). Keep local patches 0021-0023 until merge lands.

## Our local equivalent (working, HW-verified on opp9-opp11)
- 0021-0023: sun8i_thermal A523 THS + DDR THS support, nvmem calib @ sid 0x38.
- dts: thermal-sensor@2009400 / @200a000, thermal-zones cpul/cpub/gpu/npu/ddr, trips 60/72/85C -> pwm-fan states, fan floor curve.
- Verified: 5 zones live, idle ~35C, torture max 50.7C at fan=0/oc2160 (ambient 24C), no throttle (see mainline-coldboot/torture/TEMPS-VS-LOAD.md).

## Switch-over plan (when upstream merges)
- Drop 0021-0023, use upstream sun55i-a523.dtsi THS nodes.
- Map our zones/fan onto upstream cpu0/cpu4 zones using dts/staging/trimui-thermal-upstream.dtsi (already in repo).

## Related pending upstream items (mail digest 2026-12-28)
- pmazzini pinctrl sunxi IRQ-bank numbering v5 (RESEND Dec 24) — A523/A527 PA-interrupt regression fix.
- leow149 axp20x_battery: read AXP717 charge current from its own register (Dec 26) — battery/charge-LED accuracy.
- daniel sun6i-dma DMA-mask (Dec 26) — not urgent, DMA works.
- A523 mailbox + XuanTie E906 remoteproc v4 (Dec 21).
