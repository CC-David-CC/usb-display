package com.usbdisplay.receiver;

import java.nio.ByteBuffer;
import java.util.ArrayList;

/**
 * Authoritative CPU reconstruction with committed-generation semantics and
 * renderer-consumed dirty regions (pure Java; host-testable).
 *
 * This replaces the time-based presentation-slot policy of the Canvas
 * backend. Key properties:
 *
 *  - One authoritative reconstruction (`recon`), written only by the network
 *    thread under a lock.
 *  - Every committed transaction increments a generation and appends its
 *    dirty rectangles to a PENDING accumulator. Pending state is persistent:
 *    it is never dropped. A renderer that is busy, stalled, or simply idle
 *    will eventually take the pending batch and apply ALL dirty regions
 *    since its last applied generation. Therefore "network silence means the
 *    desktop stopped changing" but the receiver still makes progress toward
 *    displaying it: the final committed state is presented without any
 *    further network transaction (fixes the dropped-final-publication
 *    defect).
 *  - Skipped intermediate generations are handled by accumulation: the
 *    renderer applies the union of dirty regions since its last applied
 *    generation, never discarding intermediate tile deltas.
 *  - Bounded memory: if the pending accumulator exceeds MAX_PENDING_RECTS
 *    (renderer fell arbitrarily far behind), it collapses to a single
 *    full-frame rectangle, i.e. the renderer uploads the latest complete
 *    reconstruction instead of an unbounded delta list.
 *  - Ownership: the renderer snapshots the dirty regions' pixels into its
 *    own staging buffer under the same lock that guards `recon`, then
 *    consumes that immutable snapshot without the lock. No resource is
 *    reused based on elapsed time; correctness comes from the lock and from
 *    the graphics API's own buffer ownership (GL backend: EGL/SurfaceView
 *    queue semantics), not from timing assumptions.
 */
public final class CommittedFrame {
    /** One renderer consumption batch: all dirty regions committed up to
     *  `generation`. */
    public static final class Batch {
        public final long generation;
        public final int[][] rects;   /* {x, y, w, h} */
        public final boolean fullFrame;
        Batch(long generation, int[][] rects, boolean fullFrame) {
            this.generation = generation;
            this.rects = rects;
            this.fullFrame = fullFrame;
        }
    }

    /* Collapse the pending accumulator to a full-frame upload once it grows
     * beyond this many rectangles (bounded memory). */
    public static final int MAX_PENDING_RECTS = 4096;

    private final int[] recon;
    private final int width, height;
    private final Object lock = new Object();

    private long committedGen = 0;
    private long appliedGen = 0;
    private final ArrayList<int[]> pending = new ArrayList<>();
    private long pendingCollapses = 0;
    private long batchesTaken = 0;

    public CommittedFrame(int width, int height) {
        this.width = width;
        this.height = height;
        this.recon = new int[width * height];
    }

    public int width() { return width; }
    public int height() { return height; }

    /** Network thread: write one rectangle's pixels (wire BGRA bytes) into
     *  the reconstruction WITHOUT committing. Used by renderers that apply
     *  rectangles as they arrive and commit the generation at completion. */
    public void applyToReconstruction(int[] rect, ByteBuffer payload) {
        synchronized (lock) {
            byte[] buf = payload.array();
            int off = payload.arrayOffset();
            int rw = rect[2], rh = rect[3];
            int dest = rect[1] * width + rect[0];
            for (int y = 0; y < rh; y++) {
                int srcRow = off + y * rw * 4;
                int destRow = dest + y * width;
                for (int x = 0; x < rw; x++) {
                    int j = srcRow + x * 4;
                    int b = buf[j] & 0xff;
                    int g = buf[j + 1] & 0xff;
                    int rr = buf[j + 2] & 0xff;
                    recon[destRow + x] = 0xff000000 | (rr << 16) | (g << 8) | b;
                }
            }
        }
    }

    /** Network thread: commit already-applied rectangles as one generation. */
    public void commit(int[][] rects) {
        synchronized (lock) {
            for (int[] r : rects) pending.add(r);
            committedGen++;
            if (pending.size() > MAX_PENDING_RECTS) {
                pending.clear();
                pending.add(new int[] {0, 0, width, height});
                pendingCollapses++;
            }
        }
    }

    /** Network thread: write rectangle pixels (wire BGRA bytes) and commit
     *  them as one generation. */
    public void commitGeneration(int[][] rects, ByteBuffer[] payloads) {
        for (int i = 0; i < rects.length; i++) {
            applyToReconstruction(rects[i], payloads[i]);
        }
        synchronized (lock) {
            for (int[] r : rects) pending.add(r);
            committedGen++;
            if (pending.size() > MAX_PENDING_RECTS) {
                pending.clear();
                pending.add(new int[] {0, 0, width, height});
                pendingCollapses++;
            }
        }
    }

    /**
     * Renderer thread: take the pending batch and snapshot the dirty
     * regions' pixels into `dst` (BGRA, tightly packed per rectangle, in
     * batch order) under the same lock, so the batch is pixel-consistent at
     * its generation. Returns null when nothing is pending.
     */
    public Batch takeAndSnapshot(ByteBuffer dst) {
        synchronized (lock) {
            if (pending.isEmpty()) return null;
            int n = pending.size();
            int[][] rects = pending.toArray(new int[0][]);
            long gen = committedGen;
            boolean full = n == 1 && rects[0][2] == width && rects[0][3] == height;
            int pos = 0;
            for (int i = 0; i < n; i++) {
                int[] r = rects[i];
                int rw = r[2], rh = r[3];
                for (int y = 0; y < rh; y++) {
                    int row = (r[1] + y) * width + r[0];
                    for (int x = 0; x < rw; x++) {
                        int p = recon[row + x];
                        dst.put(pos++, (byte) ((p >> 16) & 0xff));  /* R */
                        dst.put(pos++, (byte) ((p >> 8) & 0xff));   /* G */
                        dst.put(pos++, (byte) (p & 0xff));          /* B */
                        dst.put(pos++, (byte) 0xff);                /* A */
                    }
                }
            }
            pending.clear();
            batchesTaken++;
            return new Batch(gen, rects, full);
        }
    }

    /**
     * Renderer thread (canvas backend): take the pending batch and copy
     * the dirty regions' pixels from the reconstruction into a
     * full-frame-sized `dst` AT THEIR OWN COORDINATES, under the same
     * lock, so the copy is pixel-consistent at its generation. Returns
     * null when nothing is pending. Unlike takeAndSnapshot (packed per
     * rectangle for GL uploads), dst keeps the framebuffer layout so a
     * canvas presenter can region-copy straight into a Bitmap.
     */
    public Batch takeAndSnapshotInts(int[] dst) {
        synchronized (lock) {
            if (pending.isEmpty()) return null;
            int n = pending.size();
            int[][] rects = pending.toArray(new int[0][]);
            long gen = committedGen;
            boolean full = n == 1 && rects[0][2] == width && rects[0][3] == height;
            for (int i = 0; i < n; i++) {
                int[] r = rects[i];
                int rw = r[2], rh = r[3];
                for (int y = 0; y < rh; y++) {
                    int row = (r[1] + y) * width + r[0];
                    System.arraycopy(recon, row, dst, row, rw);
                }
            }
            pending.clear();
            batchesTaken++;
            return new Batch(gen, rects, full);
        }
    }

    /** Renderer thread: mark a batch fully applied. */
    public void applied(long generation) {
        synchronized (lock) {
            if (generation > appliedGen) appliedGen = generation;
        }
    }

    public long committedGeneration() {
        synchronized (lock) { return committedGen; }
    }

    public long appliedGeneration() {
        synchronized (lock) { return appliedGen; }
    }

    public int pendingRectCount() {
        synchronized (lock) { return pending.size(); }
    }

    public long pendingCollapses() {
        synchronized (lock) { return pendingCollapses; }
    }

    public long batchesTaken() {
        synchronized (lock) { return batchesTaken; }
    }

    /** Diagnostic: FNV-1a 64 over the reconstruction in wire byte order. */
    public long hash() {
        synchronized (lock) {
            long h = 0xcbf29ce484222325L;
            for (int i = 0; i < recon.length; i++) {
                int p = recon[i];
                h = (h ^ (p & 0xff)) * 0x100000001b3L;
                h = (h ^ ((p >> 8) & 0xff)) * 0x100000001b3L;
                h = (h ^ ((p >> 16) & 0xff)) * 0x100000001b3L;
                h = (h ^ 0xff) * 0x100000001b3L;
            }
            return h;
        }
    }
}
