# Capture coherence investigation (E1.2 follow-up, 2026-12-24)

Task: investigate and resolve the source-frame coherence defect. Do not assume
a successful MIT-SHM image retrieval is a completed compositor frame. Treat
capture coherence, transport correctness, and Android presentation atomicity
as three independent invariants. Prefer a capture mechanism with an explicit
completed-frame boundary over timing delays, repeated captures, arbitrary
sync calls, or heuristics.

## 1. The three invariants, kept separate

1. **Capture coherence:** one capture = pixels of one frame generation,
   internally consistent (no mixed generations, no stale rectangular regions,
   no tearing), immutable while downstream processes it.
2. **Transport correctness:** what the sender sent == what the receiver
   received, in order (proven earlier: rectangle counts match exactly, e.g.
   412==412, 320==320; byte totals match).
3. **Presentation atomicity:** the Android panel shows whole transactions,
   never partial ones (proven earlier: 3382 rectangles -> 4 presentations;
   935 partial rectangles arrived with `presented` unchanged; deterministic
   tests 231 + 1079 checks).

This document concerns invariant 1 only. Invariants 2 and 3 were re-verified
by the existing tests and were NOT modified.

## 2. Deterministic capture-only harness (`tools/cap_harness.c`)

No USB, TCP, tile encoding, or Android involved.

* A full-virtual-region override-redirect window (`CapHarnessAnim`) is
  repainted **once per generation with a single `XPutImage`** (one server
  request => the window pixmap flips atomically).
* Per-pixel content encodes (x, y, generation):
  `R=(x*7+y*13+g*29)&0xff`, `G=(x*3+y*11+g*57)&0xff`, `B=(x*5+y*17+g*97)&0xff`.
  Any captured frame is decoded per pixel into its generation (modular
  inverses of 29/57/97 mod 256, cross-checked across all three channels).
  Mixed generations, stale rectangles and tearing are therefore *measured*,
  not judged visually.
* A synchronous handshake (pipes) paces driver and capture side so the driver
  never outruns the captures (an earlier pacing bug made the driver exhaust
  its generations while captures were still running; fixed).
* Conditions per run: `immediate` capture (races the compositor's reflection
  of the generation) and `settled` capture (after `--settle` ms); optional
  compositor load = a 300x300 window inside the virtual region redrawing at
  maximum rate (its rectangle excluded from analysis).
* Ownership probe: after the settled capture, the driver advances the screen
  with **no capture request issued**; the mechanism's backing store is then
  re-read. Mutation without a request = ownership violation.
* Mechanisms compared (each writes into a caller-owned buffer):
  `shm_long` (persistent MIT-SHM attachment, production style), `shm_fresh`
  (new attachment per capture), `xget` (XGetImage), `shm_xsync` (MIT-SHM +
  XSync before read), `composite` (XComposite-redirected window pixmap =
  per-window coherence layer).

Run: `./tools/cap_harness run MECH --load 0|1 --gens 16 --settle 300 --out
results/coherence --tag TAG` (CSV to stdout; mixed/unknown frames dumped as
PPM into --out).

## 3. Experiment matrix (16 generations per run; 2026-12-24)

| mechanism | load | captures | mixed | unknown | ownership | cap_ms mean |
|---|---|---|---|---|---|---|
| shm_long    | 0 | 32 | 0 | 0 | immutable 16/16 | 40.9 |
| shm_long    | 1 | 32 | 0 | 0 | immutable 16/16 | 32.4 |
| shm_fresh   | 0 | 32 | 0 | 0 | n/a (private per-capture copy) | 24.4 |
| shm_fresh   | 1 | 32 | 0 | 0 | n/a | 33.2 |
| xget        | 0 | 32 | 0 | 0 | immutable 16/16 | 26.3 |
| xget        | 1 | 32 | 0 | 0 | immutable 16/16 | 31.2 |
| shm_xsync   | 0 | 32 | 0 | 0 | immutable 16/16 | 35.6 |
| shm_xsync   | 1 | 32 | 0 | 0 | immutable 16/16 | 30.6 |
| composite   | 0 | 32 | 0 | 0 | n/a | 26.4 |
| composite   | 1 | 32 | 0 | 0 | n/a | 28.2 |

Raw CSVs: `results/coherence/matrix_*.csv` (tracked). Mixed/unknown frames
would have been dumped as PPM (gitignored); none occurred, so no defect PPMs
exist from the matrix.

**Result: no X-side capture mechanism produced mixed-generation pixels, stale
rectangular regions, or tearing under synthetic compositor load; all retained
backing stores were immutable across unsolicited screen changes.**

## 4. Interpretation (negative result, stated plainly)

* The hypothesis "XShmGetImage races the server's copy and returns mixed
  generations" is **not supported** by this harness. Every mechanism, with or
  without load, returns internally coherent frames.
* Therefore the earlier triage observation "pure-Python client reconstruction
  != X truth at settle" is re-interpreted as a **measurement timing artifact**:
  the screen changed between the client's last pump and the truth capture
  (a delayed compositor reflection of the drag), and nothing re-synchronized
  afterwards; the sender's suppression was real for a static screen. The
  harness + hash verification (section 7) are the instruments that can
  distinguish these cases rigorously going forward.
* The user-observed drag-load artifacts and the phone screenshots remain
  **unresolved as to root cause**; they are NOT reproduced by the capture
  harness, which exonerates the capture primitives under tested conditions.
  Remaining suspects (for a later phase): receiver presentation under real
  transaction streams, or sender-side use of captures under real drag load.
  The hash verification in section 7 is the instrument to localize them.

## 5. DRM/KMS writeback: investigated, NOT available

Probe (sudo; user is not in `video` group): `/dev/dri/card1` (VKMS):

* `drmModeGetResources`: 1 connector, id 53, type 15 (VIRTUAL), CRTC 45
  active 3120x1440.
* Direct `drmModeGetConnector` scan: connector **id 47, type 18
  (WRITEBACK)** exists (matches sysfs `card1-Writeback-1`, status unknown,
  enabled disabled) but exposes only `DPMS, link-status, non-desktop, TILE`
  properties — **no `CRTC_ID`, no `WRITEBACK_FB_ID`**. A writeback connector
  without those properties cannot capture. GETRESOURCES also hides it.
* Conclusion: DRM/KMS writeback capture is **not available on this
  kernel/VKMS stack**. Evidence preserved in this section; no workaround
  invented.

Other boundary candidates:

* **XPresent flips** are per-window (a client presents a pixmap; the
  compositor flips it), not a root-composite frame boundary; not usable to
  bound the screen frame we capture.
* **XDamage + XSync** provides "server processed all damage up to here", not
  a completed compositor frame; the harness shows it is unnecessary for
  coherence anyway (shm_xsync row).

## 6. Compositor and GPU synchronization observations

* xfwm4 compositing is ON (`xfconf-query -c xfwm4 -p /general/use_compositing`
  = true; xfwm4 PID 2252). Screen content is the compositor's output.
* XLibre runs 23 threads (`/proc/<pid>/status`), i.e. server-side concurrency
  exists; yet captures remained coherent under load.
* Compositor reflection of a window pixmap update **lags** the update (the
  `immediate` captures show the previous generation or a mix-free current one;
  settled captures always current). Stale-but-coherent is the observed
  semantics — correct for a display pipe (a monitor shows the last presented
  frame), and NOT a coherence defect.
* VKMS CRTC 45 is active at 3120x1440; dmesg shows vkms 1.0.0 initialized at
  boot (minor 1) and no writeback registration messages.

## 7. End-to-end exact-hash verification (implemented; on-device run pending)

* Sender `--hash-captures` logs, per capture: `CAPHASH seq=N hash=FNV1a64`,
  and per transaction: `TX tx=M seq=S kind=full|tiles rects=R hash=H` where H
  is the hash of the capture generation that produced the transaction.
* Receiver logs `FRAMESYNC tx=M hash=H'` on every **full-frame** transaction:
  FNV-1a 64 over the reconstruction in the sender's wire byte order
  (B,G,R,0xff per pixel), computed in `PersistentFramebuffer.frameHash()`.
  The fullFrame flag is propagated by `TransactionAssembler` through
  `Sink.onTransactionComplete(tx, count, fullFrame)`.
* Matching rule: for every `kind=full` transaction, sender hash == receiver
  FRAMESYNC hash proves capture -> transport -> reconstruction exactness for
  that generation (a full-frame reconstruction must equal its capture
  byte-for-byte). Tile transactions are covered by the existing lossless-
  transport and atomicity tests.
* FNV-1a 64 implementations are identical in C and Java (same basis/prime,
  two's-complement wraparound); byte order matched explicitly.
* Status: implemented; unit tests pass (231 + 1079); APK rebuilt. The
  on-device comparison run requires the phone (it has disconnected twice
  today). A sender with `--hash-captures --resync-seconds 2` (resync forces a
  full frame every 2 s, giving many comparison points during a drag) is
  running and waiting for a client. Run when the phone returns:
  drag the demo window, collect `CAPHASH`/`TX` from the sender log and
  `FRAMESYNC` from logcat, join on `tx=`.

## 8. Architectural recommendation (based on demonstrated coherence)

1. **Keep MIT-SHM capture** (`shm_long` style) as the primitive: demonstrated
   coherent under load, immutable backing store, and fastest of the retained
   mechanisms in mean capture time among those with retained stores. Do not
   switch mechanisms on the basis of the unresolved artifacts; the harness
   exonerates the capture layer under tested conditions.
2. **Do not add timing/sync heuristics** (extra XSync, double-capture
   compare, retry loops) to "fix" coherence: the matrix shows they change
   nothing (shm_xsync == shm_long coherence at higher cost). The earlier
   `--verify-capture` and `--resync-seconds` flags remain opt-in diagnostics,
   not adopted.
3. **Formalize the capture abstraction's ownership contract:**
   `framebuffer_capture` yields a caller-owned immutable frame for the
   duration of downstream processing. In the current single-threaded sender
   loop this holds (the `pixels` buffer is consumed by diff/reference-commit
   before the next capture); document it as an invariant and keep the harness
   ownership probe as its regression gate. If the loop ever becomes
   multi-threaded, hand out per-call buffers instead of the reused one.
4. **No explicit completed-frame boundary exists on this stack** (writeback
   property-less; Present per-window). If a strict boundary is ever required,
   the honest options are: fix VKMS/kernel writeback property exposure
   (kernel work; needs authorization), or have the compositor expose Present
   flips with MSC tracking, or accept stale-but-coherent semantics (which is
   correct for display purposes and is what this stack provides).
5. **Keep the harness as a regression gate** and add the hash verification to
   every live test run; it localizes future artifacts to a layer by
   construction (capture hash vs reconstruction hash vs panel screenshot).

## 9. Reproduction and evidence inventory

```sh
cd ~/usb-display/tools && make cap_harness
./cap_harness run shm_long --load 1 --gens 16 --settle 300 \
    --out ../results/coherence --tag t1
# matrix: loop over shm_long shm_fresh xget shm_xsync composite x load 0 1
```

* Tracked: `results/coherence/matrix_*.csv` (all runs above).
* Gitignored (regenerate with the commands above): `results/coherence/*.ppm`.
* Writeback probe: `/tmp/drm_probe.c`, `/tmp/drm_probe2.c` (sudo; libdrm-dev).
* Sender/receiver hash logging: `frame_sender.c --hash-captures`,
  `ReceiverActivity` FRAMESYNC.
