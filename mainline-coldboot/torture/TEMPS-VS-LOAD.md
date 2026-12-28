# Temps vs load — Trimui Smart Pro S (A523), opp11, 2026-12-28 at work (ambient ~24C)
Stress: stress-ng --cpu 8 matrixprod --vm 2x256M, 600s/cell. T = all 5 thermal zones (cpub/cpul/gpu/npu/ddr), min/avg/max over the run.

| fan level | CPU OC | min C | avg C | max C | delta_max over ambient |
|---|---|---|---|---|---|
| idle (boot) | 408-1416 MHz | ~34 | ~35 | ~35 | +11 |
| 0 (off) | 1800 MHz | 38.1 | 45.4 | 49.6 | +25.6 |
| 0 (off) | 2160 MHz | 44.1 | 47.5 | 50.7 | +26.7 |
| 2 (40%) | 1800 MHz | 41.2 | 45.2 | 48.5 | +24.5 |
| 2 (40%) | 2160 MHz | 41.4 | 44.8 | 47.6 | +23.6 |
| 5 (100%) | 1800 MHz | 39.2 | 43.1 | 46.4 | +22.4 |
| 5 (100%) | 2160 MHz | 39.3 | 42.6 | 45.4 | +21.4 |

Notes: no throttling/panics in any cell; first trip point is 60C. Fan effect modest (~3-5C max). Raw logs: f*-oc*.log in this dir.
