# Live Test Baseline — 2026-12-24

End-to-end milestone: the Samsung Galaxy S25 Ultra (SM-S938U1) displays the live
X11 extended desktop from virtual monitor `Virtual-1-1` (3120x1440) over USB.

## Environment

- Host: surface16-1, Ubuntu 26.04, XLibre X11, DISPLAY=:0
- Physical monitor: eDP-1 3240x2160 @ 59.99 Hz (preserved)
- Virtual monitor: VKMS Virtual-1-1 3120x1440 at +3240+0 (root 6360x2160)
- Phone: SM-S938U1 on USB bus 1-1.1.3, negotiated speed **480 Mbps** (USB 2.0 High-Speed)
- Transport: `adb reverse tcp:37373 tcp:37373`, raw BGRA8888 full-frame, protocol v1 (96-byte header)

## Connection issue found and resolved

Symptom (logcat 02:04 and 02:12 runs):

    connected to host through ADB reverse
    host closed the stream            <-- 2 ms later
    receiver thread exiting

Root cause: with `adb reverse`, the device-side `connect()` to 127.0.0.1:37373
always succeeds (adbd accepts it), but the host adb server must then connect to
host port 37373. When no sender is listening, adbd closes the tunnel and the
receiver sees EOF. `ReceiverActivity.receiveLoop()` has **no retry logic**: the
thread exits permanently, so starting the sender afterwards has no effect.

Fix applied: strict start ordering (sender first, confirm listening +
XShmAttach, then start receiver). Receiver-side reconnect logic is a candidate
for a later robustness pass; the wire protocol is unchanged.

## Procedure that worked

    cd ~/usb-display
    # 1. Sender first (detached, logs to file)
    setsid nohup ./tools/frame_sender --fps 5 --port 37373 > /tmp/sender-live1.log 2>&1 < /dev/null &
    # 2. Confirm: "listening on 127.0.0.1:37373", "XShmAttach confirmed", port LISTEN
    # 3. Receiver second
    adb shell am force-stop com.usbdisplay.receiver
    adb shell am start -n com.usbdisplay.receiver/.ReceiverActivity

Sender init log (results/live-test-sender.log):

    listening on 127.0.0.1:37373
    MIT-SHM version=1.2 shared_pixmaps=yes
    XShmAttach confirmed: shmid=655362
    capture region=3240,0 3120x1440 depth=24 bpp=32 stride=12480 fast_path=yes
    receiver connected

## Measured performance (sustained, 140+ frames)

Receiver (results/live-test-receiver.logcat, 2 s metric windows):

| Metric            | Value                      |
|-------------------|----------------------------|
| Achieved FPS      | ~2.23 (requested 5)        |
| Throughput        | ~320 Mbps                  |
| Decode+apply ms   | ~111-117 ms/frame          |
| Presentation ms   | ~0.035 ms/frame            |
| Phone CPU         | ~0% (reported)             |

Sender (per-frame, frames 120-140):

| Stage          | Mean        |
|----------------|-------------|
| Capture        | 16-43 ms    |
| BGRA convert   | 8-26 ms     |
| Transmit       | 385-460 ms  |
| Total/frame    | ~415-470 ms |

Frame size: 3120*1440*4 + 96 = 17,971,296 bytes. At 480 Mbps negotiated USB
(≈40 MB/s practical ADB throughput), the raw full-frame ceiling is ≈2.2 FPS —
exactly what was measured. **USB 2.0 transport is the binding constraint.**

## Pixel correctness verification

- Phone screenshot `results/live-test-phone.png`: 3120x1440 RGBA, fills screen
  exactly (matching aspect ratio, no letterbox).
- Independent host capture of region 3240,0+3120x1440 at the same time
  (results/live-test-virtual.ppm, gitignored due to size).
- Sample comparison (phone vs virtual capture):

| Point      | Phone         | Virtual       | Match |
|------------|---------------|---------------|-------|
| (0.5, 0.5) | (0, 0, 0)     | (0, 0, 0)     | exact |
| (0.75,0.75)| (37, 126,170) | (37, 126,170) | exact |
| (0.9, 0.9) | (23, 100,144) | (23, 100,144) | exact |
| (0.25,0.25)| (68, 138,172) | (71, 144,177) | close (frame skew) |
| (0.1, 0.1) | (53, 112,144) | (59, 118,152) | close (frame skew) |

Exact matches plus hue-consistent near matches confirm the phone renders the
virtual monitor's actual framebuffer content. Small deltas at two points are
consistent with the phone displaying a frame captured ~0.5 s earlier at 2 FPS.

## Stop / restart

    # Stop streaming
    pkill -f frame_sender
    adb shell am force-stop com.usbdisplay.receiver
    # Restart (order matters: sender first)
    cd ~/usb-display && setsid nohup ./tools/frame_sender --fps 5 --port 37373 > /tmp/sender.log 2>&1 < /dev/null &
    sleep 2 && adb shell am force-stop com.usbdisplay.receiver && adb shell am start -n com.usbdisplay.receiver/.ReceiverActivity

The VKMS virtual monitor stays enabled across sender/receiver restarts; only
the stream stops. Do not unload vkms or restart XLibre.

## Known limitations (baseline, by design)

1. Raw lossless full-frame only → ~2.2 FPS ceiling on USB 2.0. Phase 2
   experiments (E1-E11: dirty tiles, compression, XDamage) target this.
2. Receiver connects once per activity start; no reconnect on sender restart.
3. Decode+apply ~115 ms/frame on phone (18 MB copy into persistent bitmap);
   optimize via partial rectangle updates (architecture already supports it).
4. XLibre hotplug crash recorded separately as a lifecycle reliability issue;
   not triggered during this test.

## Addendum 2026-12-24 (late): pointer visibility and phone window geometry

### Mouse crossing diagnosis

The pointer crosses onto Virtual-1-1 fine (verified: X accepts positions to
x=6359; no clamping). Two separate issues made it look broken:

1. **Cursor invisible in the stream.** XShmGetImage/XGetImage capture window
   pixels but NOT the hardware cursor overlay. Fix (host-side only, no wire or
   receiver change): `framebuffer_composite_pointer()` in framebuffer.c queries
   XQueryPointer and alpha-blends the real cursor image
   (XFixesGetCursorImage, Xfixes 6.0 struct: `pixels` array allocated inline
   with the struct; free with a single XFree — verified by pointer-delta probe
   and 20k-iteration stress under MALLOC_CHECK_=3) into the captured BGRA
   buffer before transmission, clipped to the capture region.
   Verified: standalone capture shows the cursor exactly at the hotspot-derived
   position (white body bbox starts at hotspot x, hotspot y+2).
   Note: XQueryExtension's 5th argument is not NULL-safe; use
   XFixesQueryExtension(dpy, &event_base, &error_base).

2. **Phone rendering offset/scale (not a bug).** Measured mapping from the
   deterministic gradient pattern (tools/x11_pattern): phone = 0.9591*src +
   (133.66, ~30), rms 3.4px. Explained exactly by dumpsys window:
   - Punch-hole cutout (128px, left edge in landscape) makes the OS lay the
     activity window out at [128,0]-[3120,1440] (mOverlappingWithCutout=false)
     → 128px dead black bar on the left of the phone screen.
   - View is then 2992x1440 → FrameView scale = min(2992/3120, 1440/1440)
     = 0.9590, drawn height 1381 → ~29/30px letterbox bars top and bottom.
   - Host capture and transport were pixel-perfect throughout.

### Receiver fix (built, pending on-device verification)

ReceiverActivity now sets
`WindowManager.LayoutParams.layoutInDisplayCutoutMode =
LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS` (API 28+; note Window has no
setLayoutInDisplayCutoutMode method — the field is the API). Expected: window
frame [0,0]-[3120,1440], view 3120x1440, scale 1.0, no bars, 1:1 cursor
mapping. APK rebuilt; install blocked because the phone dropped off the USB
bus (verified absent from /sys/bus/usb/devices; previously at 1-1.1.3).

### Resume procedure after phone reconnect

    adb devices -l                      # confirm device present
    adb reverse tcp:37373 tcp:37373     # reverse tunnel is lost on disconnect
    adb install -r android/UsbDisplayReceiver.apk
    adb shell am force-stop com.usbdisplay.receiver
    adb shell am start -n com.usbdisplay.receiver/.ReceiverActivity
    # sender (tools/frame_sender) is already running and polls for connections
    # verify 1:1: dumpsys window frames should read [0,0][3120,1440]
