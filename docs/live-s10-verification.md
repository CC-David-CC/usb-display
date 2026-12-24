# Live verification on the Samsung Galaxy S10+ (SM-G975U1)

Date: 2026-12-24. Continues `docs/tile-stride-root-cause.md`. This session
moved verification from the (absent) S25 Ultra to the attached S10+ and
hardened the receiver for arbitrary phones.

## 1. Device and transport

- Device: Samsung Galaxy S10+ (SM-G975U1), Android 12 (API 31), serial
  R38M401E3AL, production build (ro.debuggable=0, no root).
- Native panel: 1440x3040 portrait; landscape activity surface 3040x1440.
  The phone initially carried a `wm size` override (1080x2280); it was
  reset to native during this session (`wm size reset`).
- Wireless ADB bridge: `adb tcpip 5555` over USB, then
  `adb connect 192.168.1.163:5555`. Both transports (`R38M401E3AL` USB and
  `192.168.1.163:5555` Wi-Fi) show `device`; `adb reverse tcp:37373
  tcp:37373` registered on both.
- Caveat: `setprop persist.adb.tcp.port 5555` is refused on this production
  build, and an `adb usb` toggle restarts adbd and drops the TCP listener.
  After any adbd restart the bridge must be re-established with
  `adb -s <usb-serial> tcpip 5555` + `adb connect <ip>:5555`.

## 2. Receiver robustness changes (this session)

- **Auto-reconnect supervisor** (`ReceiverActivity.receiveLoop`): the single
  connection attempt became `receiveOnce()` under a forever-retry loop
  (2 s backoff). Field-proven during this session: an adbd restart (caused
  by an experimental `adb usb` toggle) severed the tunnel and the receiver
  reconnected and resynced by itself (`GLMETRIC applied=2`, exactly two full
  frames, byte count 35,942,912 = 2 x 17,971,456). The reconnect log lines
  were lost to a logcat ring-buffer/stream gap; the applied-generation
  counter is the proof.
- **Device-independent native geometry**: startup and
  `onConfigurationChanged` now log the panel's real size from
  `Display.getRealSize` (observed: `3040x1440`, orientation landscape).
  The receiver renders whatever surface size the system provides; nothing
  assumes a specific phone.
- **GL surface lifecycle logs**: `GLCommittedRenderer.onSurfaceCreated/
  onSurfaceChanged` log now, so a lost or resized surface is diagnosable
  from logcat instead of showing black silently.
- `onConfigurationChanged` pokes the GL renderer (`requestRender`) so a
  resize cannot strand a stale surface.

## 3. On-device verification results (stride fix holds)

- Full-frame resync hashes match the sender exactly (e.g. tx=72
  `5a58fd4356db414c` on both sides; earlier tx=1 `0e4c3db74001d978`).
- Incremental tile transactions: 26/26 sweep transactions and 7/7 first-drag
  transactions hash-identical sender REHASH vs receiver HASH; zero
  mismatches. Reconstruction is pixel-exact on the physical device.
- Static suppression: zero bytes while idle (1673 empty captures in one
  window; GLMETRIC committed_rate=0.000).
- Final-frame correctness: after the demo window left the virtual display,
  the phone kept the correct final image through indefinite network
  silence (screenshot `results/live-g975-after-exit.png`).
- Step-and-settle centroid probe (window moved to six positions, 1.5 s
  settle, screencap, pure-red quadrant centroid vs commanded position):
  steps 1, 2, 5, 6 track the commanded positions exactly (inter-step
  deltas equal commanded deltas; a constant +11/+83 fb-px mapping offset
  is present in all captures and is a capture/scale artifact, not motion
  error). Steps 3 and 4 were contaminated by the wedge below (the wedge
  occludes part of the window in those captures).

## 4. RESOLVED BY ROUTING AROUND: fixed black wedge on the GL backend (S10+ only)

User confirmed the wedge IS on the physical glass (not a capture artifact). `LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS` was ruled out as the trigger (disabling it kept the wedge and added a left letterbox band). Production default switched to a window-layer canvas presenter (section 4b); the GL backend remains available via `--es backend gl` for the Phase 4 benchmark but is defective on this phone until the SurfaceView/BLAST composite quirk is understood.

Every screencap of the GL backend on this phone contains a screen-fixed
black triangle ("wedge"): apex at screen center, base at the right edge,
byte-identical geometry across all captures, sizes, and window positions
(per-row black-boundary probes of initial/step3/step4/sweep-mid/drag-end/
gl2/gl-native captures). Evidence:

- Not in host captures of the virtual display (`x11_capture` + probe:
  right-region black ~364 sampled px vs 84,443 for the terminal window).
- Not on the canvas backend (same wire data, same phone, same session:
  clean capture; only the X cursor sliver present).
- Not on the S25 Ultra captures from earlier sessions.
- Persists at native 3040x1440 and under the 1080x2280 override; present
  across receiver process restarts.
- `dumpsys SurfaceFlinger` shows the SurfaceView (BLAST) layer composited
  with `geomBufferTransform=7` and a portrait `geomContentCrop=[0,0,1080,
  2280]` on a 2280x1080 buffer (crop larger than buffer), plus a
  "Background for SurfaceView" layer beneath it. The wedge is consistent
  with the SurfaceView layer being mis-clipped under this transform,
  exposing the black background layer in a triangular region.

Status: unresolved. Whether the wedge is on the physical glass or only in
the screencap capture path is not yet established (the user's eyes are the
fastest oracle). It does NOT affect reconstruction or transport: all
hashes are exact. It DOES affect any visual acceptance on this phone while
the GL backend is used. Candidate directions (not implemented): TextureView
window-layer composition, portrait-buffer rendering with system rotation,
or defaulting to the canvas backend until the SurfaceView transform quirk
is understood.

## 5. Session incidents (documented, not investigated further)

- `wm size reset` on the phone triggered a display reconfiguration that
  left the GL surface black until the receiver was restarted; a subsequent
  `adb usb` toggle restarted adbd, dropped the wireless transport, and hung
  adb clients (recovered by re-running `adb tcpip` over USB and reconnecting).
- A test-harness `wait` deadlock (waiting on the forever-pausing demo
  process) was resolved by terminating the exact demo PID.

## 4b. Resolution: window-layer canvas presenter (new production default)

- `CanvasPresenter.java` (new): Choreographer VSYNC callback on the UI thread
  takes `CommittedFrame.takeAndSnapshotInts()` (new method: copies pending
  dirty regions from the reconstruction into a full-frame int[] at their own
  coordinates, under the lock) and region-copies them into ONE presentation
  Bitmap (`Bitmap.setPixels` per rectangle), then invalidates the view.
  Incremental copies only; no slots; no elapsed-time rules; no dropped
  publications (pending accumulator is persistent); presentation bitmap and
  int[] are UI-thread-only, reconstruction reads are locked.
- `ReceiverActivity`: backend selection is now `gl` / `legacy` / default
  (canvas presenter). The canvas and GL sinks share the CommittedFrame path;
  the old slot canvas (`PersistentFramebuffer`) remains selectable as
  `--es backend legacy` for the Phase 4 benchmark baseline.
- Crash found and fixed during bring-up: the 2 s metrics runnable assumed
  `framebuffer == null` meant GL and dereferenced a null `glRenderer` on the
  canvas default (NPE, app died 2.5 s after launch). Metrics branches are
  now `glRenderer != null` / `presenter != null` / legacy.
- On-device verification (default canvas backend, native 3040x1440):
  full-frame resync presented (presents=1, 4,492,800 px); motion sweep
  13/13 incremental tile transactions hash-identical sender REHASH vs
  receiver HASH; window present mid-sweep (saturated quadrant pixel counts
  ~26k); captures clean edge-to-edge with no wedge; app survives and the
  reconnect supervisor re-attaches after transport loss.
- Note: one screencap taken seconds after launch was fully black while the
  app was alive and had presented; a WAKEUP keyevent produced a correct
  frame. Consistent with a screen-blanking race at that moment, not a
  backend defect; FLAG_KEEP_SCREEN_ON is set.

## 6. Remaining work

- Establish wedge reality (glass vs capture) and fix presentation
  composition robustly (Phase 3 follow-up).
- Phase 4 acceptance benchmarks: canvas vs GL on identical workloads
  (capture rate, transaction rate, presentation rate, throughput, CPU,
  GPU upload bytes, latency distributions, final-frame correctness).
- H4 presented-generation hash via GPU readback on device.
- Prove wireless-only display streaming: unplug the USB cable while the
  receiver streams (the display path uses the phone-local adbd reverse
  tunnel and is transport-independent; ADB commands are already wireless).
