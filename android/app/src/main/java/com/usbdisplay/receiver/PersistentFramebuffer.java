package com.usbdisplay.receiver;

import android.graphics.Bitmap;
import android.util.Log;

import java.nio.ByteBuffer;

/**
 * E1.1 persistent reconstruction framebuffer with atomic transaction
 * publication and double-buffered presentation.
 *
 * Ownership model (explicit):
 *  - `reconstruction` (int[width*height]) is owned exclusively by the
 *    network thread. Rectangle payloads are decoded directly into it; no
 *    per-rectangle Bitmaps, no Canvas drawing, no per-rectangle allocation.
 *  - Presentation data is produced at exactly one moment: transaction
 *    completion. The reconstruction is copied wholesale into one of two
 *    presentation slots via a single setPixels call.
 *  - Slot states: IDLE (available), READY (completed transaction, not yet
 *    grabbed by the renderer), DRAWING (grabbed by the renderer; the network
 *    thread must never write it). With two slots the renderer can hold at
 *    most one DRAWING slot, so a copy target always exists.
 *  - The UI thread grabs a READY slot at VSYNC (Choreographer), which
 *    atomically switches drawTarget and releases the previously drawn slot.
 *    Because the switch and the release happen under the same lock, the
 *    renderer never consumes a bitmap the network thread is modifying.
 *  - Presentation buffering is bounded: at most one READY and one DRAWING
 *    slot. A stale READY frame is recycled as the next copy target, so
 *    obsolete frames are never accumulated.
 *  - Incomplete transactions never reach this class: the assembler only
 *    calls onTransactionComplete after verifying rectangle_count and
 *    contiguous indices. On disconnect partial state is discarded and the
 *    next connection resynchronizes with a full-frame transaction.
 */
public final class PersistentFramebuffer implements TransactionAssembler.Sink {
    private static final String TAG = "UsbDisplay";

    private final int width, height;
    private final int[] reconstruction;   /* network-thread owned */
    private final Bitmap[] slots;         /* presentation slots */
    /* All slot-state transitions synchronize on this instance: the network
     * thread (applyRectangle/onTransactionComplete) and the UI thread
     * (presentAtVsync/publishedVersion) share one lock. */

    private int readySlot = -1;
    private int drawingSlot = -1;
    private long publishedVersion;
    private long readyVersion;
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
        this.slots = new Bitmap[2];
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
    public synchronized void onTransactionComplete(long transactionId, int rectangleCount) {
        completedTransactions++;
        long start = System.nanoTime();

        /* Choose a copy target:
         *  - a stale READY slot is recycled (the renderer never draws READY);
         *  - otherwise the non-DRAWING slot is used.
         * With two slots the renderer holds at most one DRAWING slot, so a
         * target always exists and presentation buffering stays bounded:
         * obsolete frames are recycled, never accumulated. */
        int target;
        if (readySlot != -1) {
            target = readySlot;
        } else if (drawingSlot == -1) {
            target = 0;
        } else {
            target = otherSlot(drawingSlot);
        }

        slots[target].setPixels(reconstruction, 0, width, 0, 0, width, height);
        presentPrepNs += System.nanoTime() - start;

        readySlot = target;
        readyVersion = ++publishedVersion;
        readyCaptureNs = System.nanoTime();
    }

    @Override
    public void onProtocolError(String reason) {
        lastProtocolError = reason;
        Log.e(TAG, "protocol error: " + reason);
    }

    private int otherSlot(int slot) {
        return slot == 0 ? 1 : 0;
    }

    /* ---- Renderer side (UI thread) ---- */

    /**
     * Called from the Choreographer frame callback at VSYNC. Grabs the
     * latest completed transaction, atomically switching drawTarget and
     * releasing the previously drawn slot under the same lock.
     *
     * @return true if a new frame was grabbed (caller should invalidate).
     */
    public synchronized boolean presentAtVsync() {
        {
            if (readySlot == -1) return false;
            int grab = readySlot;
            readySlot = -1;
            /* Releasing the previous drawing slot happens here, together
             * with the drawTarget switch, so the renderer can never draw a
             * slot the network thread is about to write. */
            drawingSlot = grab;
            drawTarget = slots[grab];
            drawTargetVersion = readyVersion;
            long latency = System.nanoTime() - readyCaptureNs;
            lastPresentLatencyNs = latency;
            if (latency > maxPresentLatencyNs) maxPresentLatencyNs = latency;
            return true;
        }
    }

    /** Count one distinct presented frame (called from onDraw). */
    public void notePresented() {
        presentedFrames++;
    }

    public long presentedFrames() { return presentedFrames; }
    public long completedTransactions() { return completedTransactions; }
    public synchronized long publishedVersion() { return publishedVersion; }
}
