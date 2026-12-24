package com.usbdisplay.receiver;

/**
 * E1.2 presentation slot ownership policy (pure Java; no Android
 * dependencies, so it is unit-testable on the host).
 *
 * Problem this solves: with two slots, the previous DRAWING slot was
 * released at the next VSYNC grab, but the Android RenderThread may still
 * be uploading that bitmap when the network thread recycles the slot for a
 * new transaction. During sustained updates (e.g. dragging a window) the
 * recycled write can corrupt a frame that RenderThread is still consuming,
 * producing torn/rectangular artifacts that persist while the desktop is
 * static (no later transaction overwrites them).
 *
 * Policy: three slots with a two-generation release rule.
 *  - FREE: available for the network thread to write a completed
 *    transaction into.
 *  - READY: written, not yet grabbed by the renderer.
 *  - DRAWING: the bitmap the renderer is drawing now.
 *  - RENDERING: the bitmap drawn at the previous grab; the RenderThread may
 *    still be uploading it. Never handed to the network thread.
 * A slot drawn at grab k becomes RENDERING at grab k+1 and FREE only at
 * grab k+2, so a network write can never touch a bitmap the renderer drew
 * within the last two VSYNCs (covers RenderThread lag of <= 2 frames, the
 * common case; larger lag self-heals at the next grab).
 *
 * Invariants (enforced and unit-tested):
 *  - allocateTarget() never returns a DRAWING or RENDERING slot.
 *  - A slot is recycled as a write target only after two grabs since it was
 *    DRAWING *and* after a minimum reuse time has elapsed since it was
 *    grabbed. The time bound covers RenderThread upload backlog longer than
 *    two grabs (every present uploads a full 3120x1440 bitmap; under
 *    sustained update load the renderer can fall arbitrarily far behind,
 *    and writing into a slot the GPU still has queued corrupts the
 *    presented frame).
 *  - At most one READY slot exists; stale READY slots are recycled, so
 *    presentation buffering stays bounded (<= 3 slots in flight).
 *  - allocateTarget() returns -1 when no slot is eligible (no READY and no
 *    FREE slot past the reuse bound); the caller counts a dropped
 *    publication. The next completed transaction publishes the (always
 *    current) reconstruction, so this is bounded and self-healing.
 *  - grabReady() returns -1 when no completed transaction is pending.
 */
public final class PresentationSlots {
    public static final int STATE_FREE = 0;
    public static final int STATE_READY = 1;
    public static final int STATE_DRAWING = 2;
    public static final int STATE_RENDERING = 3;
    public static final int COUNT = 3;

    private final int[] state = new int[COUNT];
    /* Wall-clock (System.nanoTime) time of each slot's last grab; 0 = never. */
    private final long[] lastGrabNs = new long[COUNT];
    private int readySlot = -1;
    private int drawingSlot = -1;
    private int renderingSlot = -1;

    /** Slot state for diagnostics/tests. */
    public int stateOf(int slot) {
        return state[slot];
    }

    public int readySlot() { return readySlot; }
    public int drawingSlot() { return drawingSlot; }
    public int renderingSlot() { return renderingSlot; }

    /**
     * Network thread: choose the slot to write a completed transaction into.
     * Recycles a stale READY slot first; otherwise any FREE slot. Never
     * returns a slot the renderer drew within the last two grabs.
     * Returns -1 only if no slot is available (impossible with COUNT=3 and
     * at most one READY outstanding, but checked for safety).
     */
    public int allocateTarget(long nowNs, long minReuseNs) {
        if (readySlot != -1) {
            int t = readySlot;
            state[t] = STATE_READY;
            readySlot = -1;
            return t;
        }
        for (int i = 0; i < COUNT; i++) {
            if (state[i] != STATE_FREE) {
                continue;
            }
            if (lastGrabNs[i] != 0 && nowNs - lastGrabNs[i] < minReuseNs) {
                continue; /* GPU may still have this slot queued for upload */
            }
            return i;
        }
        return -1;
    }

    /** Network thread: mark a written slot as completed/ready. */
    public void markReady(int slot, long version) {
        state[slot] = STATE_READY;
        readySlot = slot;
    }

    /**
     * Renderer thread (at VSYNC): grab the latest READY slot. The previous
     * DRAWING slot becomes RENDERING; the slot that was RENDERING (drawn two
     * grabs ago) becomes FREE and available for the network thread.
     * Returns the grabbed slot, or -1 if nothing is pending.
     */
    public int grabReady(long nowNs) {
        if (readySlot == -1) return -1;
        int grab = readySlot;
        readySlot = -1;
        lastGrabNs[grab] = nowNs;
        if (renderingSlot != -1) {
            state[renderingSlot] = STATE_FREE;
        }
        renderingSlot = drawingSlot;
        if (drawingSlot != -1) {
            state[drawingSlot] = STATE_RENDERING;
        }
        drawingSlot = grab;
        state[grab] = STATE_DRAWING;
        return grab;
    }

    /** Renderer thread: window destroyed / activity stopping. */
    public void reset() {
        for (int i = 0; i < COUNT; i++) {
            state[i] = STATE_FREE;
            lastGrabNs[i] = 0;
        }
        readySlot = -1;
        drawingSlot = -1;
        renderingSlot = -1;
    }
}
