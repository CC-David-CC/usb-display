package com.usbdisplay.receiver;

/**
 * Deterministic tests for the E1.2 presentation slot ownership policy.
 *
 * The core invariant: a bitmap the renderer drew at grab k must never be
 * handed to the network thread as a write target until grab k+2 (the
 * two-generation release rule), so a RenderThread that lags by up to two
 * frames can never have its upload corrupted by a recycled slot. Also
 * covers READY recycling (bounded buffering), empty grabs, and reset.
 *
 * Pure Java: runs on the host via android/run-tests.sh.
 */
public final class PresentationSlotsTest {
    private static int checks;
    private static int failures;

    private static void check(boolean cond, String what) {
        checks++;
        if (!cond) {
            failures++;
            System.out.println("FAIL: " + what);
        }
    }

    /** Simulated renderer: a slot drawn at grab k is "in renderer use"
     *  (RenderThread uploading) until grab k+lag. */
    private static final class RendererModel {
        final int lag;
        final int[] drawGrabAt = new int[PresentationSlots.COUNT];
        int grabCount = 0;

        RendererModel(int lag) {
            this.lag = lag;
            for (int i = 0; i < drawGrabAt.length; i++) drawGrabAt[i] = -1;
        }

        void observeGrab(int slot) {
            drawGrabAt[slot] = grabCount;
            grabCount++;
        }

        /** True if the renderer (possibly lagging) may still be using slot. */
        boolean stillInUse(int slot) {
            int g = drawGrabAt[slot];
            return g != -1 && grabCount - g <= lag;
        }
    }

    public static void main(String[] args) {
        /* T1: basic lifecycle and states. */
        {
            PresentationSlots s = new PresentationSlots();
            int t = s.allocateTarget();
            check(t == 0, "T1 first target is slot 0");
            check(s.stateOf(t) == PresentationSlots.STATE_FREE,
                    "T1 allocated slot still FREE before markReady");
            s.markReady(t, 1);
            check(s.stateOf(t) == PresentationSlots.STATE_READY, "T1 markReady");
            check(s.grabReady() == t, "T1 grab returns ready slot");
            check(s.stateOf(t) == PresentationSlots.STATE_DRAWING,
                    "T1 grabbed slot is DRAWING");
            check(s.grabReady() == -1, "T1 empty grab returns -1");
            int t2 = s.allocateTarget();
            check(t2 != t, "T1 target never the DRAWING slot");
            check(s.stateOf(t2) == PresentationSlots.STATE_FREE,
                    "T1 second target is a FREE slot");
        }

        /* T2: two-generation release under sustained updates with an
         * immediate grab per completion (worst-case churn). */
        {
            PresentationSlots s = new PresentationSlots();
            RendererModel r = new RendererModel(2);
            long version = 0;
            for (int i = 0; i < 500; i++) {
                int target = s.allocateTarget();
                check(target != -1, "T2 allocation unavailable at step " + i);
                if (target == -1) break;
                check(!r.stillInUse(target),
                        "T2 recycled slot still in renderer use at step " + i);
                s.markReady(target, ++version);
                int grab = s.grabReady();
                check(grab == target, "T2 grab returns the ready slot");
                r.observeGrab(grab);
            }
        }

        /* T3: lagging renderer (grabs every 2nd/3rd completion) and bursts
         * of completions with no grabs (stale READY recycling). */
        {
            PresentationSlots s = new PresentationSlots();
            RendererModel r = new RendererModel(2);
            long version = 0;
            for (int round = 0; round < 100; round++) {
                /* burst of 3 completions, no grabs in between */
                for (int b = 0; b < 3; b++) {
                    int target = s.allocateTarget();
                    check(target != -1, "T3 allocation unavailable");
                    if (target == -1) break;
                    check(!r.stillInUse(target),
                            "T3 recycled slot still in renderer use");
                    s.markReady(target, ++version);
                }
                /* drain: one grab per round, sometimes two */
                int grabs = (round % 3 == 0) ? 2 : 1;
                for (int g = 0; g < grabs; g++) {
                    int grab = s.grabReady();
                    if (grab != -1) r.observeGrab(grab);
                }
            }
        }

        /* T4: a slot drawn at grab k is protected for exactly grabs k+1
         * and k+2 (available again at the allocation after grab k+2). */
        {
            PresentationSlots s = new PresentationSlots();
            int first = s.allocateTarget();
            s.markReady(first, 1);
            int g1 = s.grabReady();
            check(g1 == first, "T4 first grab");
            /* complete + grab again: first slot becomes RENDERING */
            int t2 = s.allocateTarget();
            s.markReady(t2, 2);
            s.grabReady();
            check(s.stateOf(first) == PresentationSlots.STATE_RENDERING,
                    "T4 slot is RENDERING one grab after drawing");
            int t3 = s.allocateTarget();
            check(t3 != first, "T4 RENDERING slot not a write target");
            s.markReady(t3, 3);
            s.grabReady(); /* second grab after drawing first slot */
            check(s.stateOf(first) == PresentationSlots.STATE_FREE,
                    "T4 slot FREE two grabs after drawing");
            int t4 = s.allocateTarget();
            check(t4 == first, "T4 slot recyclable after two grabs");
        }

        /* T5: bounded buffering: at most COUNT slots leave FREE. */
        {
            PresentationSlots s = new PresentationSlots();
            for (int i = 0; i < 10; i++) {
                int target = s.allocateTarget();
                if (target == -1) break;
                s.markReady(target, i + 1);
            }
            int nonFree = 0;
            for (int i = 0; i < PresentationSlots.COUNT; i++) {
                if (s.stateOf(i) != PresentationSlots.STATE_FREE) nonFree++;
            }
            check(nonFree <= PresentationSlots.COUNT, "T5 bounded slots");
            check(nonFree == 1, "T5 stale READYs recycle to one slot");
            s.reset();
            for (int i = 0; i < PresentationSlots.COUNT; i++) {
                check(s.stateOf(i) == PresentationSlots.STATE_FREE,
                        "T5 reset frees slot " + i);
            }
            check(s.grabReady() == -1, "T5 reset: nothing pending");
        }

        System.out.println("PresentationSlotsTest: " + checks + " checks, "
                + failures + " failures");
        System.exit(failures == 0 ? 0 : 1);
    }
}
