package com.usbdisplay.receiver;

import android.graphics.Bitmap;
import android.view.Choreographer;

/**
 * Canvas presentation backend (production default).
 *
 * One authoritative reconstruction lives in {@link CommittedFrame}. A
 * Choreographer VSYNC callback on the UI thread takes the pending
 * dirty-rectangle batch, region-copies those rectangles from the
 * reconstruction into a SINGLE presentation bitmap (incremental copies,
 * never a full-frame copy), and invalidates the view.
 *
 * Ownership invariants (replaces the time-based slot policy):
 *  - presentPixels and `present` are touched ONLY on the UI thread: the
 *    VSYNC callback writes them and onDraw reads them during the UI draw
 *    pass. The network thread never touches them.
 *  - The reconstruction is read under CommittedFrame's lock inside the
 *    snapshot; the returned batch is immutable afterwards.
 *  - No slots, no elapsed-time reuse rules, no dropped publications:
 *    pending rectangles accumulate in CommittedFrame until the next VSYNC
 *    takes them, so the latest committed state is always eventually
 *    presented even after indefinite network silence.
 *  - Window-layer composition (plain View + Bitmap) sidesteps the
 *    SurfaceView/BLAST composite defect seen on some Samsung/Android 12
 *    phones (screen-fixed black wedge with GLSurfaceView); see
 *    docs/live-s10-verification.md section 4.
 */
public final class CanvasPresenter {
    private final CommittedFrame frame;
    private final boolean diag;
    private final int[] presentPixels;
    private final Bitmap present;
    private final Runnable onPresented;
    private final Choreographer choreographer = Choreographer.getInstance();
    private final Choreographer.FrameCallback vsync =
            new Choreographer.FrameCallback() {
        @Override public void doFrame(long frameTimeNanos) { presentNow(); }
    };
    private volatile boolean scheduled = false;
    private long presentedGen = -1;
    private long presents = 0;
    private long copiedRects = 0;
    private long copiedPixels = 0;

    public CanvasPresenter(CommittedFrame frame, boolean diag,
                           Runnable onPresented) {
        this.frame = frame;
        this.diag = diag;
        this.onPresented = onPresented;
        this.presentPixels = new int[frame.width() * frame.height()];
        this.present = Bitmap.createBitmap(frame.width(), frame.height(),
                Bitmap.Config.ARGB_8888);
        this.present.eraseColor(0xFF000000);
    }

    /** UI thread: the bitmap onDraw draws. */
    public Bitmap bitmap() { return present; }

    public long presentedGeneration() { return presentedGen; }
    public long presents() { return presents; }
    public long copiedRects() { return copiedRects; }
    public long copiedPixels() { return copiedPixels; }

    /** Network thread: request presentation at the next VSYNC (coalesces). */
    public void schedulePresent() {
        synchronized (this) {
            if (scheduled) return;
            scheduled = true;
        }
        choreographer.postFrameCallback(vsync);
    }

    /** UI thread: take pending dirty regions, region-copy, invalidate. */
    private void presentNow() {
        synchronized (this) { scheduled = false; }
        CommittedFrame.Batch batch = frame.takeAndSnapshotInts(presentPixels);
        if (batch == null) return;
        int w = frame.width();
        for (int[] r : batch.rects) {
            present.setPixels(presentPixels, r[1] * w + r[0], w,
                    r[0], r[1], r[2], r[3]);
            copiedRects++;
            copiedPixels += (long) r[2] * r[3];
        }
        presentedGen = batch.generation;
        presents++;
        frame.applied(batch.generation);
        if (diag) {
            /* H4 boundary: hash of the pixels that were just made
             * visible, in wire byte order (B, G, R, A). Compared
             * against the sender's REHASH for the same generation. */
            long h = 0xcbf29ce484222325L;
            for (int i = 0; i < presentPixels.length; i++) {
                int q = presentPixels[i];
                h = (h ^ (q & 0xff)) * 0x100000001b3L;
                h = (h ^ ((q >> 8) & 0xff)) * 0x100000001b3L;
                h = (h ^ ((q >> 16) & 0xff)) * 0x100000001b3L;
                h = (h ^ 0xff) * 0x100000001b3L;
            }
            android.util.Log.i("UsbDisplayGL", String.format(
                    "PRESENTHASH gen=%d src=canvas hash=%016x",
                    batch.generation, h));
        }
        onPresented.run();
    }
}
