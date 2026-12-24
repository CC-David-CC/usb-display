package com.usbdisplay.receiver;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;

/**
 * Phase 2 deterministic regression tests for presentation correctness.
 *
 * Part 1 proves the two architectural defects of the Canvas backend's
 * presentation path by simulating them faithfully (OldModel mirrors
 * PresentationSlots + "present only on completion" + drop-on-ineligible):
 *   D1: a final completed transaction arriving while no presentation slot
 *       is eligible is dropped, and with indefinite network silence nothing
 *       ever triggers republication => permanent stale frame.
 *   D2: ownership is inferred from elapsed time (150 ms), which can never
 *       establish that the renderer finished consuming a bitmap; a renderer
 *       consuming slower than the threshold drops publications.
 *
 * Part 2 proves CommittedFrame satisfies the required invariant: the latest
 * committed reconstruction is eventually presented without any further
 * network transaction, dirty regions accumulate correctly across skipped
 * generations, memory stays bounded, and snapshots are immutable.
 *
 * Pure Java: runs on the host via android/run-tests.sh.
 */
public final class CommittedFrameTest {
    private static int checks;
    private static int failures;

    private static void check(boolean cond, String what) {
        checks++;
        if (!cond) {
            failures++;
            System.out.println("FAIL: " + what);
        }
    }

    /* ---------------- Old design model (mirrors PresentationSlots) ---------------- */

    /** Mirrors PresentationSlots: 3 slots, two-generation release plus a
     *  minimum reuse delay, allocateTarget may return -1, and presentation
     *  is triggered only on transaction completion. */
    private static final class OldModel {
        static final int FREE = 0, READY = 1, DRAWING = 2, RENDERING = 3;
        static final long MIN_REUSE = 150_000_000L;
        final int[] state = new int[3];
        final long[] lastGrab = new long[3];
        int readySlot = -1, drawingSlot = -1, renderingSlot = -1;
        long committed = 0, presented = 0;
        long now = 1;
        int drops = 0;

        OldModel() {
            for (int i = 0; i < 3; i++) lastGrab[i] = -1;
        }

        int allocateTarget() {
            if (readySlot != -1) { int t = readySlot; readySlot = -1; return t; }
            for (int i = 0; i < 3; i++) {
                if (state[i] != FREE) continue;
                if (lastGrab[i] >= 0 && now - lastGrab[i] < MIN_REUSE) continue;
                return i;
            }
            return -1;
        }

        /* Completion allocates a slot or DROPS the publication (the defect).
         * Presentation (grab) is a separate event, as with Choreographer
         * coalescing: multiple completions may share one grab. */
        void complete() {
            committed++;
            int t = allocateTarget();
            if (t == -1) { drops++; return; }
            readySlot = t;
        }

        void presentAtVsync() {
            if (readySlot == -1) return;
            int grab = readySlot;
            readySlot = -1;
            lastGrab[grab] = now;
            if (renderingSlot != -1) state[renderingSlot] = FREE;
            renderingSlot = drawingSlot;
            if (drawingSlot != -1) state[drawingSlot] = RENDERING;
            drawingSlot = grab;
            state[grab] = DRAWING;
            presented = committed;
        }

        void advance(long ms) { now += ms; }
    }

    private static int[] rect(int x, int y, int w, int h) {
        return new int[] {x, y, w, h};
    }

    private static ByteBuffer payload(int w, int h, int fill) {
        ByteBuffer b = ByteBuffer.allocate(w * h * 4);
        for (int i = 0; i < w * h; i++) {
            b.put((byte) fill); b.put((byte) (fill + 1));
            b.put((byte) (fill + 2)); b.put((byte) 0xff);
        }
        return b;
    }

    public static void main(String[] args) {
        /* D1: old design, final transaction dropped + indefinite silence. */
        {
            OldModel m = new OldModel();
            /* Fill and keep all three slots hot: complete+grab every 1ms. */
            for (int i = 0; i < 3; i++) {
                m.complete();
                m.presentAtVsync();
                m.advance(1);
            }
            /* All slots grabbed within the last 150ms; the next completion
             * finds no eligible slot and is dropped. */
            long committedBefore = m.committed;
            long presentedBefore = m.presented;
            m.complete();
            check(m.drops == 1, "D1 final completion dropped");
            check(m.committed == committedBefore + 1, "D1 committed advanced");
            check(m.presented == presentedBefore, "D1 presented unchanged");
            /* Indefinite network silence: periodic present triggers fire but
             * there is no READY slot and no new data. */
            for (int i = 0; i < 100; i++) { m.advance(50); m.presentAtVsync(); }
            check(m.presented != m.committed,
                    "D1 old design stays stale after silence (defect proven)");
        }

        /* D2: old design, renderer consuming slower than the reuse delay. */
        {
            OldModel m = new OldModel();
            /* Burst: a completion every 10ms while the renderer grabs every
             * 20ms (faster than the 75ms recycling rate the 3-slot/150ms
             * policy can sustain): publications drop. */
            for (int t = 0; t < 100; t += 10) {
                m.advance(10);
                m.complete();
                if (t % 20 == 0) m.presentAtVsync();
            }
            check(m.drops > 0,
                    "D2 old design drops when renderer lags the delay");
        }

        /* N1: new design, final transaction + indefinite silence. */
        {
            CommittedFrame cf = new CommittedFrame(64, 64);
            cf.commitGeneration(new int[][] {rect(0, 0, 64, 64)},
                    new ByteBuffer[] {payload(64, 64, 1)});
            ByteBuffer staging = ByteBuffer.allocate(64 * 64 * 4);
            CommittedFrame.Batch b = cf.takeAndSnapshot(staging);
            check(b != null && b.generation == 1, "N1 initial batch");
            cf.applied(b.generation);
            /* Final transaction while renderer busy; then silence. */
            cf.commitGeneration(new int[][] {rect(0, 0, 32, 32)},
                    new ByteBuffer[] {payload(32, 32, 2)});
            for (int i = 0; i < 50; i++) {
                /* renderer idle loops find nothing only if it had taken;
                 * here it has not taken since the commit: */
                staging.clear();
                CommittedFrame.Batch nb = cf.takeAndSnapshot(staging);
                if (nb != null) { cf.applied(nb.generation); break; }
            }
            check(cf.appliedGeneration() == cf.committedGeneration(),
                    "N1 latest committed state applied without new network data");
            check(cf.committedGeneration() == 2, "N1 generations");
        }

        /* N2: renderer stall + recovery; dirty regions accumulate. */
        {
            CommittedFrame cf = new CommittedFrame(128, 64);
            List<int[]> expected = new ArrayList<>();
            for (int g = 0; g < 5; g++) {
                int[] r = rect(g * 8, 0, 8, 8);
                expected.add(r);
                cf.commitGeneration(new int[][] {r},
                        new ByteBuffer[] {payload(8, 8, g * 10)});
            }
            check(cf.pendingRectCount() == 5, "N2 pending accumulates 5");
            ByteBuffer staging = ByteBuffer.allocate(128 * 64 * 4);
            CommittedFrame.Batch b = cf.takeAndSnapshot(staging);
            check(b != null && b.rects.length == 5, "N2 batch has all 5 rects");
            check(b.generation == 5, "N2 batch generation is latest");
            cf.applied(b.generation);
            check(cf.appliedGeneration() == cf.committedGeneration(),
                    "N2 applied up to committed");
            check(cf.pendingRectCount() == 0, "N2 pending drained");
            /* Snapshot pixels match the payload pattern of each rect. */
            int pos = 0;
            boolean pixelsOk = true;
            for (int g = 0; g < b.rects.length; g++) {
                int[] r = b.rects[g];
                int fill = g * 10;
                for (int i = 0; i < r[2] * r[3]; i++) {
                    if (staging.get(pos++) != (byte) (fill + 2)) pixelsOk = false;
                    if (staging.get(pos++) != (byte) (fill + 1)) pixelsOk = false;
                    if (staging.get(pos++) != (byte) fill) pixelsOk = false;
                    if (staging.get(pos++) != (byte) 0xff) pixelsOk = false;
                }
            }
            check(pixelsOk, "N2 snapshot matches reconstruction");
        }

        /* N3: snapshot immutability across later commits. */
        {
            CommittedFrame cf = new CommittedFrame(32, 32);
            cf.commitGeneration(new int[][] {rect(0, 0, 32, 32)},
                    new ByteBuffer[] {payload(32, 32, 1)});
            ByteBuffer snap = ByteBuffer.allocate(32 * 32 * 4);
            CommittedFrame.Batch b = cf.takeAndSnapshot(snap);
            byte[] frozen = snap.array().clone();
            cf.commitGeneration(new int[][] {rect(0, 0, 32, 32)},
                    new ByteBuffer[] {payload(32, 32, 9)});
            check(snap.array() != null &&
                    java.util.Arrays.equals(frozen, snap.array()),
                    "N3 taken snapshot immutable across later commits");
            cf.applied(b.generation);
        }

        /* N4: bounded memory via full-frame collapse. */
        {
            CommittedFrame cf = new CommittedFrame(16, 16);
            for (int g = 0; g < CommittedFrame.MAX_PENDING_RECTS + 1; g++) {
                cf.commitGeneration(new int[][] {rect(0, 0, 1, 1)},
                        new ByteBuffer[] {payload(1, 1, g)});
            }
            check(cf.pendingRectCount() == 1, "N4 collapsed to one rect");
            ByteBuffer staging = ByteBuffer.allocate(16 * 16 * 4);
            CommittedFrame.Batch b = cf.takeAndSnapshot(staging);
            check(b != null && b.fullFrame, "N4 collapse is full-frame");
            cf.applied(b.generation);
            check(cf.pendingCollapses() >= 1, "N4 collapse counted");
        }

        /* N5: hash diagnostic changes with content. */
        {
            CommittedFrame cf = new CommittedFrame(8, 8);
            long h0 = cf.hash();
            cf.commitGeneration(new int[][] {rect(0, 0, 8, 8)},
                    new ByteBuffer[] {payload(8, 8, 1)});
            long h1 = cf.hash();
            check(h0 != h1, "N5 hash reflects content");
            cf.commitGeneration(new int[][] {rect(0, 0, 8, 8)},
                    new ByteBuffer[] {payload(8, 8, 2)});
            check(cf.hash() != h1, "N5 hash changes again");
        }

        /* T-ints: takeAndSnapshotInts copies dirty regions at their own
         * coordinates into a full-frame dst, clears pending, and returns
         * null when empty (canvas presenter contract). */
        {
            CommittedFrame cf = new CommittedFrame(8, 4);
            ByteBuffer pl = ByteBuffer.wrap(new byte[4 * 2 * 4]);
            pl.order(java.nio.ByteOrder.BIG_ENDIAN);
            int[] src = new int[] {0xff112233, 0xff445566, 0xff778899, 0xffaabbcc};
            for (int i = 0; i < 4; i++) {
                pl.put((byte) (src[i] & 0xff));
                pl.put((byte) ((src[i] >> 8) & 0xff));
                pl.put((byte) ((src[i] >> 16) & 0xff));
                pl.put((byte) 0xff);
            }
            pl.flip();
            int[] rect = {2, 1, 2, 2};
            cf.applyToReconstruction(rect, pl);
            cf.commit(new int[][] {rect});
            int[] dst = new int[8 * 4];
            CommittedFrame.Batch b = cf.takeAndSnapshotInts(dst);
            check(b != null, "ints batch not null after commit");
            check(b.generation == 1 && b.rects.length == 1, "ints batch gen/rects");
            check(dst[1 * 8 + 2] == 0xff112233
                    && dst[1 * 8 + 3] == 0xff445566
                    && dst[2 * 8 + 2] == 0xff778899
                    && dst[2 * 8 + 3] == 0xffaabbcc,
                    "ints snapshot copies at own coordinates");
            check(dst[0] == 0 && dst[8 * 4 - 1] == 0, "ints snapshot leaves rest");
            check(cf.takeAndSnapshotInts(dst) == null, "ints snapshot null when empty");
            cf.applied(b.generation);
            check(cf.appliedGeneration() == 1, "ints applied gen");
        }

        System.out.println("CommittedFrameTest: " + checks + " checks, "
                + failures + " failures");
        System.exit(failures == 0 ? 0 : 1);
    }
}
