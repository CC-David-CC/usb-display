# Phase 4 benchmark and the residual transient-mixing defect

Date: 2026-12-24. Device: Samsung Galaxy S10+ (SM-G975U1), Android 12,
native 3040x1440 landscape, wireless ADB (192.168.1.163:5555).
Backends: `legacy` (slot canvas baseline), `canvas` (window-layer
CommittedFrame presenter, production default), `gl` (GLSurfaceView,
flag-gated; screen-fixed wedge on this phone, see
live-s10-verification.md section 4). Harness: `scripts/phase4_benchmark.py`
(marker-sliced logcat, byte-sliced sender log, /proc CPU, screencap).

## 1. Matrix (see results/phase4-results.md for the raw table)

| backend | workload | cap/s | tx/s | presented/s | wire MiB/s | present px | host CPU % | final hash |
|---|---|---|---|---|---|---|---|---|
| legacy | static 8 s | 15.7 | 0 | 0 | 0 | 0 | 64.1 | - |
| legacy | sweep ~3 s | 23.3 | 3.3 | 0.7 | 1.11 | 8,985,600 (full-frame copies) | 45.5 | True |
| canvas | static | 15.9 | 0 | 0 | 0 | 0 | 63.6 | - |
| canvas | sweep | 18.8 | 3.2 | 0.6 | 0.87 | 610,304 (dirty rects only) | 40.3 | True |
| gl | static | 15.7 | 0 | 0 | 0 | 0 | 62.3 | - |
| gl | sweep | 23.3 | 3.0 | 0.9 | 1.38 | 4,079,616 (GPU uploads) | 49.2 | True |

Readings:

- **Zero-byte static suppression holds on all three backends** (0 tx,
  0 wire bytes over 8 s).
- Canvas presents 610 KB of pixel copies for the same sweep where legacy
  presents 8.99 MB (three full-frame bitmap copies) and GL uploads 4.08 MB
  incrementally: the canvas presenter's dirty-rect copying is ~15x lighter
  than the legacy slot path, as designed.
- Host sender CPU ~63% of one core while capturing at ~15.7/s on a static
  desktop (MIT-SHM capture + BGRA conversion + tile compare), ~40-49%
  during sweeps. Phone CPU reads 0%/not-listed in dumpsys cpuinfo at these
  workloads (decoding ~100 KB/s of tiles is trivial on this SoC).
- Final-frame hash (last receiver HASH vs sender REHASH) True everywhere.

## 2. H4 verification and the residual defect (OPEN)

H4 instrumentation added this session: `PRESENTHASH gen=.. src=canvas|gl`
hashed in wire byte order (B,G,R,A) over exactly the pixels made visible
(canvas: the presentation buffer; GL: post-draw `glReadPixels` of the back
buffer). Full-frame generations match the sender REHASH exactly (on-device
sanity: gen=1 == tx=188 == 781f2c2808dca9c5).

Incremental generations do NOT always match:

- Benchmark sweep cycles: canvas 0/2 and GL 0/3 presented hashes matched
  their generation's sender REHASH; the mismatching hashes appear nowhere in
  the sender log (not in CAPHASH, TX, or REHASH) - i.e. the presented pixel
  content is a state that never existed on the host.
- Isolated canvas cycle: gens 1,2,6,7 matched; gens 3,4,5,8 did not -
  a race whose window is not visible from log timestamps alone.
- Visual confirmation (results/cv-h4-mid.png, canvas backend mid-sweep):
  the demo window's quadrants are split across two movement positions in a
  single presented frame (green block protruding past the window rect,
  truncated red band). This is the visible residual of the original
  "squares and tearing while moving" complaint.

What is NOT affected: reconstruction (H3 matches H2 per transaction, always),
static/rest convergence (step-and-settle centroid tests and final-frame
hashes exact), static suppression, and the transport itself (stride fix
verified). The defect is confined to what is presented *during* continuous
motion; at settle everything is exact.

Suspects for the isolation experiment (next session):

1. VSYNC take racing network-thread commit ordering (pending accumulator
   and committedGen are lock-protected, but the batch/apply/commit
   interleaving has never been exercised deterministically).
2. txRects apply-then-commit window vs a take that snapshots recon mid-apply
   for a later generation's rectangles.
3. Compositor/screencap artifact vs true present content: disambiguate by
   taking two screencaps at the same instant (clean vs mixed) and by
   hashing presents against a frozen host state.

Isolation plan: deterministic single-step protocol - move the window one
step, freeze 1 s, collect PRESENTHASH/HASH/REHASH triples, repeat 20x; then
a continuous-sweep variant with per-present hashes. A present that mismatches
its generation's REHASH *while the host is frozen* proves the receiver side;
one that only mismatches during motion points at the take/commit race.

## 3. Measurement caveats

- `presented/s` from 0.5 s-spaced cumulative metrics deltas; short windows
  quantize (hence 0.6-0.9/s for ~10-transaction sweeps).
- phone CPU null = package absent from dumpsys cpuinfo at sample time
  (idle-rounded), not an error.
- Capture rate ~15.7/s static is the MIT-SHM capture loop's achieved rate
  (capture ~30-60 ms), not the 30 fps request rate.
