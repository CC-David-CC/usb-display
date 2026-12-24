# Root cause: tile wire stride bug (the drag-load corruption)

Date: 2026-12-24. Host: surface16-1. Continues from `c5160d3`.
Supersedes the "host capture path under repaint load" localization in
`docs/HANDOFF.md` section 7 and is consistent with the negative result in
`docs/capture-coherence.md` (MIT-SHM capture primitives are coherent).

## 1. Executive summary

The rectangular/striped corruption seen on the phone whenever a window moved
onto the virtual display was **not** a capture defect, a transport defect, or
an Android presentation defect. It was a **sender-side wire-format bug**:
`frame_sender` transmitted each dirty tile as a *contiguous raster span* of
`width*height*4` bytes starting at the tile's top-left corner, instead of the
*tightly packed tile rows* the wire protocol (and both Android backends)
require. A 64x64 tile inside the 3120-wide framebuffer is strided, not
contiguous, so the wire carried ~1.31 full framebuffer rows of pixels that
bled across the tile geometry.

Full-frame transactions were always correct (the whole framebuffer *is*
contiguous), which is why the initial live full-frame test, the static
suppression tests, and every full-frame-only integration phase passed while
every incremental tile transaction on the phone was corrupted.

Fixed by gathering each tile through the new `tile_gather_pixels()` helper
before sending. Verified end-to-end: client reconstruction now equals the
sender reference byte-for-byte for incremental tile transactions
(previously 3 of 4 compared transactions mismatched).

## 2. Symptom and history

- Phase E0 (raw full-frame over ADB): worked; phone displayed the live
  extended desktop correctly.
- Phase E1 (exact 64x64 dirty tiles): "visible squares, tearing, and
  partially updated desktop regions" when moving a window onto the phone
  display; corruption could persist while the desktop was static.
- Capture-coherence investigation (commit `034150b`): MIT-SHM, XGetImage,
  XComposite overlay, DRM writeback compared; no mixed-generation captures
  reproduced; writeback unavailable (no CRTC_ID/WRITEBACK_FB_ID props).
- E1.1 hash-drag test (`scripts/e11_hash_drag_test.py`, built this phase):
  real window drag, sender on 127.0.0.1:37384 with `--hash-captures
  --dump-dir`, pure-Python mirror of the Android transaction assembler,
  periodic resync disabled. First run exposed the defect below.

## 3. Detection path (evidence)

First instrumented run (buggy binary), dump dir `results/coherence/dump/`
(gitignored; reproducible from the pre-fix commit):

1. **Wire looked perfect, reconstruction did not.** 280 tile rects received
   for tx<=4, 0 wire-hash mismatches, 0 apply failures, yet reconstruction
   PPM comparisons: 4 compared, **3 mismatches** (tx 2, 3, 4). Example tx=2:
   client staging hash `d90c5fea58da2038` vs sender REHASH
   `67a8494d7b1781d4`. The sender's own reference was built by a *row-wise*
   `memcpy` loop independent of the wire path, so REHASH is a non-circular
   oracle: capture == reference, but what went out on the wire reconstructed
   to something else.
2. **RECT2 ruled out in-loop buffer mutation.** Post-loop per-rect re-hash
   found 0 changed regions: the source framebuffer was stable during the
   send loop. (Note: RECT2 hashed the same contiguous span that was sent,
   so it could only ever confirm "the wrong bytes were stable".)
3. **Dump forensics.** cap1 vs cap2 differ in 167,712 px, bbox
   (160,200)-(583,595) (the moved demo window). client_T2 vs ref_T2 differ
   in 162,624 px; **every** differing pixel equals cap1 exactly (stale), and
   all lie inside tx2 rectangle coverage. The client buffer was a pixelwise
   blend of cap1 and cap2.
4. **Per-tile map of the defect.** Interior tile (256,256) 64x64:

   ```
   rows 0-1  (128 px): client == cap2   ("fresh")
   rows 2-63 (3968 px): client == cap1  ("stale")
   ```

   Exactly 2 fresh rows per interior tile -- the signature of a contiguous
   16,384-byte write landing at the tile origin: 16,384 bytes = 4,096 pixels
   = 1.31 rows of a 3120-wide framebuffer. The apply covered only ~2 raster
   rows; the tile's remaining rows were never written.
5. **Smoking gun: sliver hash verification.** Recomputing FNV-1a-64 over the
   hypothesized payloads from the cap2 dump:

   | tile | logged phash | contiguous-span hash | packed-tile hash |
   |------|--------------|----------------------|------------------|
   | i=0  (128,192) | `e142c1d764665cff` | **MATCH** | no |
   | i=9  (192,256) | `d4ca09a17f571e11` | **MATCH** | no |
   | i=10 (256,256) | `c1f6221480dc8411` | **MATCH** | no |
   | i=15 (576,256) | `46ac104b28b9f5dd` | **MATCH** | no |
   | i=55 (576,576) | `5ca2bd8bd3921bb9` | **MATCH** | no |

   The sender logged and transmitted the contiguous span, byte-identical to
   `cap2[raster from tile origin .. +4096 px]`, for every sampled tile.

## 4. Root cause

`tools/frame_sender.c`, tile path (pre-fix):

```c
size_t offset = ((size_t)rect->y * framebuffer.width + rect->x) * 4;
size_t rect_bytes = (size_t)rect->width * rect->height * 4;
send_result = send_rect_update(..., rect->x, rect->y,
                               rect->width, rect->height,
                               framebuffer.pixels + offset,   /* strided! */
                               rect_bytes);
```

`protocol.h` defines a rectangle payload as the rectangle's pixels in
tightly packed row-major order. A rectangle is only contiguous in memory
when its width equals the framebuffer width (true for full-frame
transactions; false for every 64x64 tile). The sender passed the raw
strided origin as if it were packed.

Why the phone showed "squares/tearing": the Android receivers
(`CommittedFrame.applyToReconstruction`, `PersistentFramebuffer.applyRectangle`)
are **correct** -- they scatter the packed payload row-by-row into the
persistent framebuffer. Given a contiguous-span payload, tile row `r`
received span bytes `[r*256, (r+1)*256)`, i.e. source columns
`x + 64r .. x + 64r + 63` of one capture row: every tile displayed a
horizontally shifted strip of the capture row. Moving windows produced
exactly the reported rectangular corruption.

## 5. Why existing tests missed it

1. `scripts/e1_integration_test.py` validated only **full-frame**
   transactions against independent screen truth (phases 1-5). Full frames
   are contiguous, so they were correct even with the bug. No phase compared
   an incremental tile transaction against an independent oracle.
2. The wire/apply hash checks were **tautological**: the sender's RECT phash
   was computed over the same contiguous span it sent; the client compared
   received payload hashes against that log and verified its staging against
   the payload. Everything agreed -- with the wrong bytes.
3. Deterministic tests (`tools/test_tiles.c`) covered `tile_diff_count`
   (row-wise, correct) and protocol encode/decode, but never the sender's
   payload assembly from a strided framebuffer.
4. RECT2's "no change" result looked like exoneration but measured the same
   wrong span before and after the loop.

**Lesson:** a verification chain that hashes the same buffer on both sides
proves consistency, not correctness. The non-circular oracle here was the
sender's row-wise reference update (REHASH) plus the PPM dumps.

## 6. The fix

- `tools/tiles.h` / `tools/tiles.c`: new `tile_gather_pixels(pixels,
  fb_width, rect, out)` -- copies a strided framebuffer rectangle into a
  tightly packed row-major buffer, with documentation of the wire contract.
- `tools/frame_sender.c` tile path: allocate one reusable packed buffer
  (max rect size for the transaction), `tile_gather_pixels()` each tile,
  send the packed buffer. RECT phash now hashes the packed payload; RECT2
  re-gathers and re-hashes (same semantics, correct bytes). Allocation
  failure skips the capture and keeps the reference valid (nothing was
  sent; retry next frame). Full-frame path unchanged (contiguous by
  definition) with an explanatory comment.
- Reference commit loop was already row-wise and correct; untouched.
- Harness fidelity (mirrors Android, not a weakening):
  `ClientReceiver._feed_rect` in `scripts/e1_integration_test.py` now
  scatters the packed payload row-by-row (was a contiguous write, correct
  only for full-width rects); the per-rect apply check in
  `scripts/e11_hash_drag_test.py` verifies the scattered tile rows.
- Regression tests (`tools/test_tiles.c`, new G1/G2):
  - G1: hand-built 4x2 framebuffer; rect (1,0,2,2) must produce packed rows
    `[p10 p20 | p11 p21]` and must NOT equal the contiguous span `[p10 p20
    p30 | p40...]` -- a direct guard against this exact bug.
  - G2: production-resolution gather for all four corner tiles (clamped
    edges), sampled interior tiles, and full-width rectangle (must equal the
    contiguous framebuffer byte-for-byte).

## 7. Verification results (post-fix)

- `tools/test_tiles`: **81 checks, 0 failures** (was 74; +7 gather checks...
  exact delta per build log).
- `scripts/e11_hash_drag_test.py` (real window drag, resync disabled):
  **PASS**.
  - Client staging hashes now equal sender REHASH for every compared
    transaction: tx2 `67a8494d7b1781d4`, tx3 `630ca3bac608a20c`,
    tx4 `ad78c42e0b6a6b61` (pre-fix tx2 was `d90c5fea58da2038`).
  - 280 tile rects (tx<=4): 0 wire mismatches, 0 apply failures.
  - Reconstruction PPM comparisons: 4 compared, **0 mismatches**.
  - Independent SHA-256 check: `cap_T{n} == ref_T{n} == client_T{n}` for
    n=1..4 (full-frame and incremental alike).
  - RECT2: 0 changed regions (source stable during send, as designed).
- `scripts/e1_integration_test.py`: **PASS**, all 5 phases (initial
  full-frame byte-exact vs independent screen truth; 0 bytes over 3 s static
  window; disconnect detection + reference invalidation; reconnect
  full-frame resync byte-exact; 0 bytes over 2 s post-resync window).
  Preflight OK; production port 37373 preserved.

## 8. Production state

- Old buggy sender (PID 28001, started 15:04, old binary) stopped by exact
  PID. New sender started with the **identical** production command line:
  `./tools/frame_sender --mode tiles --fps 30 --port 37373 --hash-captures
  --resync-seconds 2`, PID **39449** (see `results/production-sender.pid`,
  log `results/production-sender.log`, both gitignored), listening on
  127.0.0.1:37373, XShmAttach confirmed, capture region 3240,0 3120x1440.
- The phone is currently disconnected. ADB reverse mappings live on the
  device; after re-enumeration run:
  `adb reverse tcp:37373 tcp:37373`.
- **Recommendation:** once tile streaming is re-verified on the physical
  phone, drop `--resync-seconds 2` from the production command line. It was
  a stopgap from the defect-unknown period; the acceptance criteria require
  correctness without periodic resynchronization, and the flag costs ~9 MB/s
  of continuous full-frame traffic (17.9 MB every 2 s) while connected.

## 9. Remaining open items (unchanged phase plan)

1. **Physical-phone verification** of tile-mode streaming (drag workload,
   static suppression, reconnect resync). The drag-load defect must not be
   declared resolved until tested on the device.
2. Receiver presentation defects from source inspection (independent of this
   bug): D1 final-publication drop under slot pressure + network silence
   (fixed by `CommittedFrame`'s persistent pending accumulator; regression
   tests in `CommittedFrameTest`), D2 time-based 150 ms bitmap-reuse
   ownership (GL/SurfaceView backend is the target architecture).
3. H4 boundary (presented-generation hash via GPU readback) and Phase 4
   acceptance benchmarks (canvas vs GL) pending phone availability.

## 10. Safety constraints honored

No kernel module loading/unloading; no VKMS reload; no XLibre/LightDM
restart; no RandR/VKMS geometry changes; no production ADB mapping changes;
process termination by exact PID only; no pixel-exactness or atomicity test
weakened (the gather tests and the hash-drag oracle were added/strengthened);
no lossy techniques introduced.
