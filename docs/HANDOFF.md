# usb-display — complete handoff document

Date: 2026-12-24. Host: surface16-1. Repo: https://github.com/CC-David-CC/usb-display
(tip `f358da2`, branch `main`, pushed). This document is intended to be handed
to a second engineer who may know how to help better. It records the goal, the
architecture, everything proven, everything broken, every measurement, every
trap, and the open questions.

> **UPDATE 2026-12-24 (S10+ session): production backend is now the
> window-layer canvas presenter** (wedge on the GL/SurfaceView backend on
> this phone; see docs/live-s10-verification.md). **Residual open defect:**
> during continuous motion the incremental present path transiently mixes
> generations (visible tearing; presented hashes absent from the sender
> log), while everything converges exactly at rest and static suppression
> holds. See docs/phase4-benchmark.md for the matrix, the H4 evidence, and
> the isolation plan.

> **UPDATE 2026-12-24 (later session): the drag-load defect is ROOT-CAUSED.**
> Section 7's localization to "host capture path under XLibre repaint load"
> is **superseded**. The capture-coherence investigation found no
> mixed-generation captures, and the E1.1 hash-drag test then proved the
> corruption is a **sender-side wire-format bug**: dirty tiles were
> transmitted as contiguous raster spans instead of packed tile rows
> (strided-framebuffer bug; full frames were unaffected, which is why every
> full-frame test passed). Fixed via `tile_gather_pixels()`; verified
> byte-exact client reconstruction for incremental transactions.
> See **`docs/tile-stride-root-cause.md`** for the full evidence chain
> (sliver-hash verification, per-tile fresh/stale maps, post-fix test
> results) and the production restart state (sender PID 39449 on port
> 37373, fixed binary).

**No APK is included in this handoff, deliberately.** The current receiver
build exhibits the drag-load artifact described in section 7 and is not
trustworthy as a "working receiver". The receiver source is in `android/` and
rebuilds with `android/build.sh` if ever needed.

---

## 1. Mission and status

Goal: use a Samsung Galaxy S25 Ultra (SM-S938U1) as a genuine extended Linux
desktop monitor over USB on Ubuntu 26.04 / XFCE / X11 (XLibre), at
3120x1440 landscape, display-only (no input forwarding), lossless, tear-free.

Status as of this writing:

* The extended desktop **works and is pixel-exact at quiet moments**
  (4,492,800/4,492,800 pixels exact, verified several times).
* Static desktop: **zero transmission** (dirty-tile suppression works).
* ~~**Open defect:** moving windows onto the virtual display produces
  rectangular/striped corruption on the panel, sometimes persisting while the
  desktop is static.~~ **ROOT-CAUSED AND FIXED 2026-12-24** (see the update
  block above and `docs/tile-stride-root-cause.md`): a sender-side tile
  stride wire bug (contiguous spans instead of packed tile rows), *not* the
  host capture path -- section 7's localization is superseded. Section 7's
  claim that "Transport, receiver assembly, and presentation are proven
  lossless and atomic" still held for the *transport/receiver* logic, but
  the wire payload assembly on the sender was wrong for strided rectangles;
  that is now fixed and regression-tested. Physical-phone re-verification of
  tile streaming is pending.
* Phase 2 optimizations (compression, adaptive tiling, etc.) were **not**
  started, by instruction.

## 2. Hard constraints (from the owner; all respected)

* No kernel changes, no module load/unload (`vkms`), no XLibre restart, no
  VKMS unload, no display-geometry changes — **while X is running**.
* Known XLibre hotplug crash: loading/unloading `vkms` under a running X
  server segfaults XLibre (it killed a user session once). Invariant: VKMS is
  loaded at boot only, via `/etc/modules-load.d/usb-display.conf`, ordered
  before LightDM (verified after the one approved reboot).
* An unrelated machine reboot at 02:41 (same day) is documented separately as
  an **unresolved incident**; it was not investigated by instruction.
* No input forwarding, no compression, no adaptive tiling, no video encoding,
  no AOA in these phases.
* Test hygiene: never `pkill`/process-name matching; hold exact subprocess
  handles/PIDs; absolute resolved paths; subprocess argument arrays; explicit
  timeouts; try/finally cleanup of only test-started processes.
* Production artifacts preserved: sender port 37373, ADB reverse mapping
  `tcp:37373 -> tcp:37373`, the user's desktop/XFCE session (never touch the
  user's xfce4-terminal, PID 2993 in this session).

## 3. Environment facts

| Item | Value |
|---|---|
| Host | surface16-1, Ubuntu 26.04 LTS, kernel 7.2.11-surface-1 |
| Desktop / X | XFCE, X11 via **XLibre** (not X.Org) |
| Physical display | eDP-1 3240x2160 at +0+0 |
| Virtual display | VKMS `Virtual-1-1` 3120x1440 at +3240+0 (root 6360x2160) |
| Provider association | `xrandr --setprovideroutputsource <VKMS-sink> <Intel-source>` (discovered identifiers; done once per boot) |
| Phone | SM-S938U1, panel 3120x1440; USB 2.10, negotiated **480 Mbps** (host sysfs port 1-1.1.3) |
| adb | use `/home/dflanag3/.local/opt/android-sdk/platform-tools/adb` (v37.0.3). The `~/.local/bin/adb` wrapper (v34.0.5) is flaky — do not use |
| ADB reverse | `tcp:37373 tcp:37373`; **lost whenever the phone re-enumerates** (observed twice); receiver has no auto-reconnect |
| Phone screencap raw | 16-byte header (`width u32, height u32, 1, 1` LE) + tightly packed RGBA8888 |
| Pointer | X cursor is composited into captures host-side (XFIXES); park pointer at (100,100) on the physical display for quiet-window captures |

## 4. Architecture and code map

Pipeline: `X11 root (Virtual-1-1 region) -> MIT-SHM capture -> BGRA8888 ->
exact 64x64 tile diff vs reference R -> protocol v2 transactions -> TCP
(ADB reverse) -> Android receiver: assemble -> persistent reconstruction ->
atomic VSYNC presentation -> panel`.

| File | Role |
|---|---|
| `tools/framebuffer.c/h` | MIT-SHM capture (synchronous `XShmGetImage`), BGRA8888 conversion (fast path), XFIXES pointer compositing, optional capture verification (`--verify-capture`, opt-in) |
| `tools/tiles.c/h` | Exact 64x64 tile diff vs reference, edge-clamped boundary tiles (49x23 grid = 1127 tiles max/transaction), no merging |
| `tools/protocol.h` | Protocol v2: 128-byte big-endian header; `RECT_UPDATE`(1)/`TX_END`(2); transaction semantics |
| `tools/frame_sender.c` | Capture loop, tile/full-frame transaction framing, reference R commit-per-rect + invalidate-on-disconnect, client-liveness POLLIN, metrics JSON/progress lines; flags `--mode tiles\|full`, `--fps`, `--port`, `--verify-capture N`, `--resync-seconds S` (both opt-in, see 7.3) |
| `tools/preflight.c` | Fail-closed preflight: VKMS loaded, Virtual-1-1 exists, provider association present; never loads modules |
| `tools/x11_capture.c` | Independent oracle capture (`capture X Y W H out.ppm`), separate process/SHM |
| `tools/x11_pattern.c` | Deterministic full-virtual-region pattern (gradient + 120px checker); oracle for integration tests |
| `tools/x11_move_demo.c` | Deterministic 400x300 four-quadrant window fixture for drag tests (`show [X Y]` / `move X Y` / `geometry`); window dies with the process |
| `tools/x11_window.c` | Find/move/close a window by title (utility) |
| `tools/test_tiles.c` | 48 deterministic tile checks |
| `android/.../FrameMessage.java` | Pure-Java v2 header parse + validation (no Android deps) |
| `android/.../TransactionAssembler.java` | Pure-Java transaction state machine: monotonic tx ids, contiguous indices, count verification, first-message-must-be-full-frame, fatal-on-error |
| `android/.../PersistentFramebuffer.java` | Network-thread-owned `int[]` reconstruction (direct decode, no per-rect allocations); on completion copies wholesale into one of 3 presentation slots; single-lock ownership |
| `android/.../PresentationSlots.java` | Pure-Java slot policy: FREE/READY/DRAWING/RENDERING; two-generation release **plus** time-bounded reuse (150 ms) to cover RenderThread upload backlog; `allocateTarget` may return -1 (counted dropped publication) |
| `android/.../ReceiverActivity.java` | Network receive loop (reusable buffers), cached-Choreographer VSYNC presentation (coalesced), immersive + cutout-mode ALWAYS + `screenOrientation=landscape`, 2 s metrics windows |
| `android/test/*.java`, `android/run-tests.sh` | Host-runnable JVM tests (no Android SDK) |
| `android/build.sh` | aapt/javac/d8/apksigner build (android-34, debug keystore) |
| `scripts/e1_integration_test.py` | 5-phase direct-client integration harness (v2), sender-only-server on 37384 |
| `scripts/e11_pixel_check.py` | Phone screencap vs independent X capture; tries RGBA and BGRA; optional PNG save |
| `scripts/e11_move_test.py` | Drag fixture onto/off virtual display; settled pixel checks; receiver error audit |
| `scripts/e11_drag_triage.py` | Three-way triage: second sender (37384) + pure-Python client + phone; optional `TRIAGE_SENDER_EXTRA` args |
| `docs/*.md` | Phase docs incl. `e1.1-atomic-transactions.md`, `lifecycle-safety.md`, `live-test-baseline.md`, and this file |

### Protocol v2 header (128 bytes, big-endian)

| Offset | Field | Offset | Field |
|---|---|---|---|
| 0 | magic 0x55444931 | 64 | capture_ns |
| 4 | version = 2 | 72 | convert_ns |
| 8 | header_size = 128 | 80 | rectangle_count |
| 12 | format = 1 (BGRA8888) | 84 | rectangle_index |
| 16 | message_type (1/2) | 88/92 | x, y (i32) |
| 24 | flags (bit0 = FULL_FRAME) | 96/100 | width, height |
| 32 | transaction_id | 104/108 | frame_width/height |
| 40 | sequence | 112 | payload_bytes |
| 48/56 | capture_realtime_ns / capture_monotonic_ns | 120 | reserved |

Transaction rules: one capture's changes = N rectangles + exactly one TX_END;
full-frame sync = 1-rect FULL_FRAME transaction (E0 `--mode full` = every
capture such a transaction); unchanged capture transmits nothing; receiver
presents only on verified TX_END; disconnect discards partial state; every new
connection begins with a full frame; tx ids strictly increase per connection;
protocol violation is fatal for that connection (host closes, receiver
reconnects, full resync).

## 5. What is proven working (with numbers)

* **Pixel exactness at quiet moments:** 4,492,800/4,492,800 pixels exact
  (phone vs independent X capture), observed at 12:04, 12:12, 14:09 and in
  earlier phases. Channel order: phone raw = RGBA.
* **Static suppression:** 3-5 s static windows transmit **0 bytes** (no
  rectangles, no TX_END); e.g. 90 captures/5 s with 0 changed tiles.
* **Atomicity (live):** burst of 3 full-screen transactions: 3382 rectangles
  delivered -> exactly 4 presentations; 935 partial-transaction rectangles
  arrived while `presented` stayed unchanged; `dropped=0`; zero protocol
  errors. Deterministic tests prove partially-received transactions can never
  become visible.
* **Transport lossless:** triage runs: sender sent 412 rectangles / client
  applied 412; sender sent 320 / client applied 320; sender and receiver byte
  totals match.
* **Burst throughput:** peak 133.7 Mbps over ADB reverse on the 480 Mbps link;
  full-screen transaction on phone: decode+reconstruct ~90 ms, present-prep
  ~9.3 ms, present latency 0.9-15.4 ms.
* **Capture rate:** ~18 passes/s achieved at requested 30 FPS (capture
  16-57 ms variance; tile compare ~7.5 ms mean). X capture cost dominates.
* **E0 vs E1:** E0 transmits ~18 MB/capture continuously (~320 Mbps static);
  E1/E1.1 transmit 0 bytes static. v1 scroll workload: +2001 tile rectangles,
  +32.98 MB over ~10.75 s (~24.6 Mbps avg, 107.7 Mbps peak) vs ~420 MB for the
  E0 equivalent.
* **Tests:** TransactionAssemblerTest 231 checks; PresentationSlotsTest 1079
  checks; test_tiles 48 checks; integration harness 5 phases; all passing.

## 6. Screenshots / evidence inventory (`results/`)

| File | What it shows |
|---|---|
| `virtual-monitor.png` | Virtual-1-1 content captured host-side |
| `live-one-frame-phone.png`, `live-test-phone.png`, `phone-live.png`, `phone-live-2.png` | Early live tests: phone showing extended desktop |
| `post-reboot-phone.png` | After the approved reboot: VKMS-at-boot verification |
| `e1-demo-phone.png`, `e1-final-phone.png`, `e1-scroll-phone.png` | E1 (v1) tile-mode live tests |
| `e11-live-static-phone.png` | E1.1 static check, pixel-exact (12:04) |
| `e11-live-final-phone.png` | E1.1 post-incident restored state, pixel-exact |
| `e12-timeslot-phone.png` | E1.2 time-bounded-slot build, pixel-exact static |
| `e11-triage-client.png`, `e11-triage-phone.png` | Triage evidence: pure-Python client reconstruction vs phone at settle during a drag (both differ from X truth differently — see 7.2) |

(`results/*.ppm`, `*.log`, `*.bin` are gitignored; regenerate with the
scripts in section 9.)

## 7. What is broken / open (the important section)

### 7.1 Primary open defect: drag-load capture divergence

Symptom: moving windows onto the phone display yields rectangular/striped
corruption on the panel; sometimes it persists while the desktop is static
until the receiver is restarted.

Layer-by-layer proof (three-way triage, `scripts/e11_drag_triage.py`):

1. Transport + receiver: sender's sent rectangle count == client's applied
   count (412==412, 320==320); `dropped=0`; no protocol errors; partial
   transactions never presented. **Innocent.**
2. Phone vs X at quiet moments: exact. **Presentation path is innocent when
   fed correct content.**
3. Pure-Python client (no GPU) vs independent X truth at settle after a drag:
   412 and 414 differing rows in two runs, while fresh `x11_capture` captures
   are clean and stable (0-row self-diff in two runs; 27 rows in one). The
   client faithfully applies the sender's stream, therefore **the sender's
   capture content itself diverged from fresh captures under repaint load**.
4. After divergence, the sender's reference R equals its wrong captures
   (suppression), so the corruption persists on the panel until a full-frame
   resync replaces it. This also explains the earlier "10-minute freeze"
   incident (11:55-12:04): a corrupted final presentation persisted because
   the desktop went static.

Attempted mitigations (both opt-in flags, tested, **not adopted**):

* `--verify-capture N`: per frame, up to N additional independent MIT-SHM
  captures; accept only byte-identical pairs (bounded retries). Did **not**
  eliminate the settle divergence (both captures can agree on wrong content).
* `--resync-seconds S`: periodic forced full-frame transaction. Converges
  nothing extra but costs ~36 Mbps on a static screen (1.87 GB in 7 minutes)
  and re-sends whatever the capture currently sees, so it cannot fix a wrong
  capture view. (Also revealed a triage harness bug — `pump()` not
  elapsed-time bounded — since fixed.)

Recovery that works: restart the receiver activity (`am force-stop` +
`am start`) -> full-frame resync -> pixel-exact display. Observed repeatedly.

### 7.2 Secondary observations

* `x11_capture` itself showed 27 differing rows across 1 s at settle in one
  run: the capture layer is not perfectly reliable under load in either
  direction. Pixel checks are only valid in quiet windows; a user dragging
  windows invalidated several measurements this session.
* Counter accounting discrepancy: receiver cumulative rect/byte counters ran
  ahead of sender progress-line snapshots by up to 1126 rectangles / 144,128
  bytes over ~8 minutes of intermittent activity; not reproduced in isolation;
  no verified result affected. Flagged for a metrics audit.
* Mapping the full-screen pattern produced two full-screen transactions ~2 s
  apart (compositor intermediate state). Benign: both verified complete and
  presented atomically.
* ADB reverse mappings are lost on phone re-enumeration (twice today); the
  receiver then shows black until `adb reverse tcp:37373 tcp:37373` + receiver
  restart. Consider adding receiver auto-reconnect in a later phase.
* The phone disconnected twice during the session (owner actions); sender
  handled both by stopping transmission and waiting (fail-closed, as
  required).

### 7.3 Bugs found and fixed in this project (kept for the record)

1. **Choreographer threading crash:** `Choreographer.getInstance()` called
   from the network thread -> `IllegalStateException: The current thread must
   have a looper!` -> fatal process crash (live test, 11:51). Fixed by caching
   the instance on the UI thread; `postFrameCallback` is thread-safe. The
   sender's POLLIN disconnect detection handled the crashed receiver cleanly.
2. **Two-slot presentation race (E1.2):** release-on-grab recycled a slot the
   RenderThread might still be uploading -> corrupted presented frames under
   sustained updates. Fixed with 3 slots, two-generation release, plus a
   150 ms time-bounded reuse (`PresentationSlots`). Note: the drag-load
   artifact persisted after this fix, which is how the fault was localized to
   the capture layer (7.1).
3. **XLibre hotplug crash (historical):** vkms load/unload under running X
   segfaults XLibre; killed a user session once. Invariant + boot-time
   module-load configuration documented in `docs/lifecycle-safety.md`.
4. **Triage `pump()` hang:** socket-timeout-based pump never expired under a
   continuous stream (resync firehose); fixed to elapsed-time bound.
5. Test-harness bugs fixed along the way (expected-pixel formula, transaction
   count mismatch, fatal-error reconnect modeling; PPM 3-line header; screencap
   16-byte header; cwd-vs-background-shell traps).

## 8. Operating runbook

```sh
# preconditions (fail closed; never loads modules)
cd ~/usb-display && ./tools/preflight

# start streaming (host)
setsid nohup ./tools/frame_sender --mode tiles --fps 30 --port 37373 \
    > results/production-sender.log 2>&1 < /dev/null &
# verify: "listening on", "XShmAttach confirmed", "capture region=3240,0 ..."

# phone side (after any phone reconnect!)
adb reverse --list            # expect: UsbFfs tcp:37373 tcp:37373
adb reverse tcp:37373 tcp:37373   # if missing
adb shell am force-stop com.usbdisplay.receiver
adb shell am start -n com.usbdisplay.receiver/.ReceiverActivity

# verify (QUIET desktop only)
xdotool mousemove 100 100 && sleep 2
python3 scripts/e11_pixel_check.py            # expect 4492800/4492800 exact

# stop streaming: kill the EXACT sender PID (never process-name matching)
ps -o pid,args -C frame_sender
```

Receiver build (only if ever needed; not part of this handoff):
`cd android && ./build.sh` then `adb install -r android/UsbDisplayReceiver.apk`.

**Never:** load/unload `vkms` while X runs; restart XLibre; change display
geometry; `pkill`/process-name matching; touch the user's xfce4-terminal;
modify the 37373 ADB mapping except to restore it.

## 9. Tests and benchmarks (how to run)

```sh
cd ~/usb-display/tools && make && ./test_tiles          # 48 checks
cd ../android && ./run-tests.sh                          # 231 + 1079 checks
python3 ../scripts/e1_integration_test.py                # 5 phases (needs quiet X)
python3 ../scripts/e11_pixel_check.py --save-png results/x.png
python3 ../scripts/e11_move_test.py                      # drag fixture (needs phone)
python3 ../scripts/e11_drag_triage.py                    # 3-way triage (needs phone)
TRIAGE_SENDER_EXTRA="--verify-capture 2" python3 scripts/e11_drag_triage.py
```

Sender metrics: progress lines `capture=... transactions=... rectangles=...
changed_tiles=... changed_pixels=... bytes=... empty=... compare_ms=...
capture_ms=... transmit_ms=...`; final JSON on clean exit includes rates, CPU,
verify/resync counters. Receiver metrics: `logcat -s UsbDisplay` METRIC lines
every ~2 s (tx/presented/rect rates, throughput, decode/reconstruct/present-
prep, present latency, dropped, totals).

## 10. Repo map and history

Commits (oldest first): `98c629f` Phase 1 baseline -> `7e2e16b` live baseline
recorded -> `b9ed9b0` pointer compositing -> `d389219` fail-closed preflight +
post-reboot verification -> `6669c92` E1.1 atomic transactions -> `33f3484`
E1.2 three-slot presentation -> `f358da2` E1.2 addendum (time-bounded reuse,
verify/resync flags, triage harness, findings). Tip pushed to origin/main.

The APK binary is committed at the tip per the owner's earlier request, but
**excluded from this handoff** (see header): the current build carries the
drag-load artifact. Receiver source + build script remain in the repo.

## 11. Environment traps (learned the hard way)

* `cd X && cmd &` backgrounds the whole chain; foreground commands then run
  from the original cwd. Use absolute paths or separate commands.
* `pkill -f` matches the calling shell's own command line (self-kill). Never.
* PPM headers are 3 lines (`P6\nW H\n255\n`); do not add an extra readline.
* Phone screencap raw = 16-byte LE header + RGBA8888; `-p` PNG is colortype 6.
* `x11_capture`/`x11_pattern`/sender need DISPLAY and X authority from the
  user session; run them from the user's shell context.
* xfce4-terminal is single-instance: new windows delegate to the user's
  existing PID; never kill that PID.
* `xdotool` here has no `windowquit`; `windowkill` kills the whole X client.
* No PIL/ImageMagick/ffmpeg/socat/numpy on this host; pure-Python PNG/PPM
  handling is used throughout the scripts.
* The exec sandbox rejects some `rm -f`-style commands.

## 12. Open questions for the next engineer

1. **XLibre capture path:** why can a synchronous `XShmGetImage` deliver
   content that diverges from fresh captures under repaint load, and why does
   the divergence persist in a long-lived client's view (suppression)? Is the
   server's copy asynchronous/unsynchronized against rendering in XLibre?
   Known bug or design? (Authorization needed for any X-side change.)
2. Would `XGetImage` (non-SHM), XDamage-quiescence-gated capture, or
   compositor-backed capture be a better primitive here? Each trades latency
   vs robustness differently.
3. Is the phone-side GPU/DPU upload behavior with ~20 full-screen texture
   uploads/s relevant to any residual artifacts (the receiver-side slot time
   bound mitigates the receiver side; upload-backlog depth beyond 150 ms is
   unmeasured)?
4. Should the receiver gain auto-reconnect (mapping loss + socket death today
   both leave a black phone until manual restart)?
5. Is a slow periodic full-frame resync (e.g. 30-60 s, ~2.4-4.8 Mbps)
   acceptable as a self-healing backstop despite the capture-divergence
   defect? (It re-sends current capture content, so it bounds staleness but
   cannot fix a wrong capture.)
6. Metrics audit item: receiver-vs-sender counter discrepancy (7.2).

End of handoff.

---

## 13. Capture coherence investigation (later same day; see docs/capture-coherence.md)

A deterministic, capture-only harness (`tools/cap_harness.c`) was built to
test capture coherence independently of transport and Android: a
full-virtual-region window repainted once per generation with a single
atomic `XPutImage`, per-pixel generation-encoded content, immediate +
settled captures, optional compositor load, and an ownership-immutability
probe. Experiment matrix (5 mechanisms x load on/off x 16 generations):
**every mechanism returned internally coherent frames (0 mixed, 0 unknown)
with immutable retained backing stores.** The "XShmGetImage races the server"
hypothesis is therefore not supported; the earlier triage divergence is
re-interpreted as a measurement timing artifact. The user-observed drag-load
artifacts remain unresolved as to root cause and are NOT reproduced by the
harness.

DRM/KMS writeback was investigated and is **not available** on this stack:
the VKMS writeback connector (card1 id 47, type 18) exists but exposes no
`CRTC_ID`/`WRITEBACK_FB_ID` properties. No explicit completed-frame boundary
exists on this stack (XPresent flips are per-window); the recommendation is
to keep MIT-SHM capture with its caller-owned immutable-buffer contract, add
no timing/sync heuristics, and use the harness + a new end-to-end exact-hash
verification (sender `--hash-captures` CAPHASH/TX lines vs receiver
FRAMESYNC reconstruction hashes on full-frame transactions) as the invariant
gates. The hash verification is implemented and unit-tested; its on-device
comparison run is pending the phone's return (it disconnected twice today).
A sender with `--hash-captures --resync-seconds 2` is running and waiting
for a client.
