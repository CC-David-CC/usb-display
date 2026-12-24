package com.usbdisplay.receiver;

import android.graphics.Bitmap;
import android.util.Log;

import java.nio.ByteBuffer;

/**
 * E1.2 persistent reconstruction framebuffer with atomic transaction
 * publication and three-slot presentation with a two-generation release
 * rule (see PresentationSlots).
 *
 * Ownership model (explicit):
 *  - `reconstruction` (int[width*height]) is owned exclusively by the
 *    network thread. Rectangle payloads are decoded directly into it; no
 *    per-rectangle Bitmaps, no Canvas drawing, no per-rectangle allocation.
 *  - Presentation data is produced at exactly one moment: transaction
 *    completion. The reconstruction is copied wholesale into one of three
 *    presentation slots via a single setPixels call.
 *  - Slot states (PresentationSlots): FREE, READY (completed transaction,
 *    not yet grabbed), DRAWING (the bitmap the renderer is drawing now),
 *    RENDERING (the bitmap drawn at the previous grab; the RenderThread may
 *    still be uploading it).
 *  - The UI thread grabs a READY slot at VSYNC (Choreographer); the grab
 *    atomically switches drawTarget and demotes the previous DRAWING slot to
 *    RENDERING, and frees the slot that was RENDERING (drawn two grabs ago).
 *    The network thread may only write FREE slots, so it never touches a
 *    bitmap the renderer drew within the last two VSYNCs — closing the race
 *    that produced torn/rectangular artifacts during sustained updates
 *    (window drags) and left them visible while the desktop was static.
 *  - Presentation buffering is bounded: at most one READY slot; a stale
 *    READY is recycled as the next write target, so obsolete frames are
 *    recycled, never accumulated. Three slots total.
 *  - Incomplete transactions never reach this class: the assembler only
 *    calls onTransactionComplete after verifying rectangle_count and
 *    contiguous indices. On disconnect partial state is discarded and the
 *    next connection resynchronizes with a full-frame transaction.
 */
public final class PersistentFramebuffer implements TransactionAssembler.Sink {
    private static final String TAG = "UsbDisplay";
    /* A freed slot is not reused for this long after its last grab: covers
     * RenderThread upload backlog longer than two grabs. A completion that
     * finds no eligible slot drops its publication (counted); the next
     * completion publishes the always-current reconstruction. */
    private static final long MIN_SLOT_REUSE_NS = 150_000_000L;

    private final int width, height;
    private final int[] reconstruction;   /* network-thread owned */
    private final Bitmap[] slots;         /* presentation slots (3) */
    private final PresentationSlots policy = new PresentationSlots();
    private final long[] slotVersion = new long[PresentationSlots.COUNT];
    /* All slot-state transitions synchronize on this instance: the network
     * thread (applyRectangle/onTransactionComplete) and the UI thread
     * (presentAtVsync) share one lock. */

    private long publishedVersion;
    private long readyCaptureNs;

    /* Published to the UI thread; written under `lock`, read in onDraw. */
    volatile Bitmap drawTarget;
    volatile long drawTargetVersion = -1;

    /* Cross-thread metrics (single writer each unless noted). */
    volatile long completedTransactions;
    volatile long presentedFrames;
    volatile long decodeNs;
    volatile long reconstructNs;
    volatile long presentPrepNs;
    volatile long droppedPublications;
    volatile long lastPresentLatencyNs;
    volatile long maxPresentLatencyNs;
    volatile String lastProtocolError;

    public PersistentFramebuffer(int width, int height) {
        this.width = width;
        this.height = height;
        this.reconstruction = new int[width * height];
        this.slots = new Bitmap[PresentationSlots.COUNT];
        for (int i = 0; i < slots.length; i++) {
            slots[i] = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            slots[i].eraseColor(0xFF000000);
        }
    }

    public int width() { return width; }
    public int height() { return height; }

    /* ---- TransactionAssembler.Sink (network thread) ---- */

    @Override
    public synchronized void applyRectangle(FrameMessage message) {
        long callStart = System.nanoTime();
        ByteBuffer payload = message.payload;
        byte[] buf = payload.array();
        int off = payload.arrayOffset();
        int w = message.width;
        int h = message.height;
        int[] recon = reconstruction;
        int dest = message.y * width + message.x;
        for (int y = 0; y < h; y++) {
            int srcRow = off + y * w * 4;
            int destRow = dest + y * width;
            for (int x = 0; x < w; x++) {
                int i = srcRow + x * 4;
                int b = buf[i] & 0xff;
                int g = buf[i + 1] & 0xff;
                int r = buf[i + 2] & 0xff;
                recon[destRow + x] = 0xff000000 | (r << 16) | (g << 8) | b;
            }
        }
        long callEnd = System.nanoTime();
        decodeNs += callEnd - callStart;
        reconstructNs += callEnd - callStart;
    }

    @Override
    public synchronized void onTransactionComplete(long transactionId,
                                                    int rectangleCount,
                                                    boolean fullFrame) {
        completedTransactions++;
        long start = System.nanoTime();

        /* FREE slots only: never a slot the renderer drew in the last two
         * grabs. Stale READY slots are recycled first, keeping presentation
         * buffering bounded. */
        int target = policy.allocateTarget(System.nanoTime(),
                                           MIN_SLOT_REUSE_NS);
        if (target == -1) {
            /* Unreachable with three slots and one READY at a time; counted
             * rather than silently dropping. */
            droppedPublications++;
            return;
        }
        slots[target].setPixels(reconstruction, 0, width, 0, 0, width, height);
        presentPrepNs += System.nanoTime() - start;
        long version = ++publishedVersion;
        slotVersion[target] = version;
        policy.markReady(target, version);
        readyCaptureNs = System.nanoTime();
    }

    @Override
    public void onProtocolError(String reason) {
        lastProtocolError = reason;
        Log.e(TAG, "protocol error: " + reason);
    }

    /* ---- Renderer side (UI thread) ---- */

    /**
     * Called from the Choreographer frame callback at VSYNC. Grabs the
     * latest completed transaction and switches drawTarget under the lock;
     * the previous DRAWING slot becomes RENDERING and the slot from two
     * grabs ago becomes FREE for the network thread.
     *
     * @return true if a new frame was grabbed (caller should invalidate).
     */
    public synchronized boolean presentAtVsync() {
        int grab = policy.grabReady(System.nanoTime());
        if (grab == -1) return false;
        drawTarget = slots[grab];
        drawTargetVersion = slotVersion[grab];
        long latency = System.nanoTime() - readyCaptureNs;
        lastPresentLatencyNs = latency;
        if (latency > maxPresentLatencyNs) maxPresentLatencyNs = latency;
        return true;
    }

    /**
     * FNV-1a 64 over the reconstruction in the sender's wire byte order
     * (B, G, R, 0xff per pixel), so host capture hashes and receiver
     * reconstruction hashes compare exactly. Only called for full-frame
     * transactions, where the reconstruction must equal one capture
     * generation byte-for-byte.
     */
    public synchronized long frameHash() {
        long h = 0xcbf29ce484222325L;
        for (int i = 0; i < reconstruction.length; i++) {
            int p = reconstruction[i];
            h = (h ^ (p & 0xff)) * 0x100000001b3L;          /* B */
            h = (h ^ ((p >> 8) & 0xff)) * 0x100000001b3L;   /* G */
            h = (h ^ ((p >> 16) & 0xff)) * 0x100000001b3L;  /* R */
            h = (h ^ 0xff) * 0x100000001b3L;                /* A */
        }
        return h;
    }

    /** Count one distinct presented frame (called from onDraw). */
    public void notePresented() {
        presentedFrames++;
    }

    public long presentedFrames() { return presentedFrames; }
    public long completedTransactions() { return completedTransactions; }
    public synchronized long publishedVersion() { return publishedVersion; }
}
