package com.usbdisplay.receiver;

/**
 * Deterministic tests for the presentation slot ownership policy.
 *
 * Core invariants:
 *  - a bitmap the renderer drew is never handed to the network thread as a
 *    write target until two grabs AND the minimum reuse time have passed
 *    (the time bound covers RenderThread upload backlog of any depth);
 *  - READY slots are recycled (bounded buffering);
 *  - allocateTarget() returns -1 when nothing is eligible (dropped
 *    publication) without corrupting state;
 *  - empty grabs and reset behave.
 *
 * Pure Java: runs on the host via android/run-tests.sh with a fake clock.
 */
public final class PresentationSlotsTest {
    /* Fake-clock units: the policy only compares differences, so any unit
   works; 1000 keeps the arithmetic readable. */
    private static final long MIN_REUSE = 1000;
    private static int checks;
    private static int failures;

    private static void check(boolean cond, String what) {
        checks++;
        if (!cond) {
            failures++;
            System.out.println("FAIL: " + what);
        }
    }

    public static void main(String[] args) {
        /* T1: basic lifecycle and states. */
        {
            PresentationSlots s = new PresentationSlots();
            long t = 0;
            int a = s.allocateTarget(t, MIN_REUSE);
            check(a == 0, "T1 first target is slot 0");
            s.markReady(a, 1);
            check(s.stateOf(a) == PresentationSlots.STATE_READY, "T1 markReady");
            t += 1000;
            check(s.grabReady(t) == a, "T1 grab returns ready slot");
            check(s.stateOf(a) == PresentationSlots.STATE_DRAWING,
                    "T1 grabbed slot is DRAWING");
            check(s.grabReady(t) == -1, "T1 empty grab returns -1");
            t += 1000;
            int b = s.allocateTarget(t, MIN_REUSE);
            check(b != a && b != -1, "T1 next target is another free slot");
        }

        /* T2: time-based protection window. A slot grabbed at t0 must not
         * be writable before t0+MIN_REUSE even though it is FREE. */
        {
            PresentationSlots s = new PresentationSlots();
            long t = 0;
            s.markReady(s.allocateTarget(t, MIN_REUSE), 1);
            t += 10;
            s.grabReady(t); /* slot 0 grabbed at t=10 */
            /* drain the other slots so only time protects slot 0 */
            s.markReady(s.allocateTarget(t + 1000, MIN_REUSE), 2);
            t += 1000;
            s.grabReady(t); /* slot 1 grabbed */
            s.markReady(s.allocateTarget(t + 1000, MIN_REUSE), 3);
            t += 1000;
            s.grabReady(t); /* slot 2 grabbed; slot 0 FREE since two grabs */
            t += 1000;      /* slot 0: grabbed at 10, now 4010: eligible */
            int target = s.allocateTarget(t, MIN_REUSE);
            check(target == 0, "T2 slot eligible after reuse window");
            /* now grab it and check the window immediately after */
            s.markReady(target, 4);
            t += 10;
            s.grabReady(t); /* slot 0 grabbed again at t */
            s.markReady(s.allocateTarget(t + 1000, MIN_REUSE), 5);
            t += 1000;
            s.grabReady(t);
            s.markReady(s.allocateTarget(t + 1000, MIN_REUSE), 6);
            t += 1000;
            s.grabReady(t);
            /* (The in-window blocking case is T3: with fast grabs the
             * two-generation rule alone is not enough and the time bound
             * must hold the freed slot back.) */
        }

        /* T3: dropped publication when nothing is eligible; state stays
         * consistent and recovers when time advances. */
        {
            PresentationSlots s = new PresentationSlots();
            long t = 0;
            /* Grab all three slots inside a tight window: after the third
             * grab slot 0 is FREE but only 20 units since its grab, slot 1
             * is RENDERING and slot 2 is DRAWING. */
            s.markReady(s.allocateTarget(t, MIN_REUSE), 1);
            t += 10;
            s.grabReady(t);
            s.markReady(s.allocateTarget(t + 5, MIN_REUSE), 2);
            t += 5;
            s.grabReady(t);
            s.markReady(s.allocateTarget(t + 5, MIN_REUSE), 3);
            t += 5;
            s.grabReady(t);
            int none = s.allocateTarget(t, MIN_REUSE);
            check(none == -1, "T3 no eligible slot returns -1");
            t += MIN_REUSE + 1;
            int ok = s.allocateTarget(t, MIN_REUSE);
            check(ok == 0, "T3 allocation recovers to the freed slot");
        }

        /* T4: sustained churn with a lagging renderer: never allocate a slot
         * the renderer drew within the last two grabs or the reuse window. */
        {
            PresentationSlots s = new PresentationSlots();
            long t = 0;
            int[] drawGrab = new int[PresentationSlots.COUNT];
            for (int i = 0; i < drawGrab.length; i++) drawGrab[i] = -1;
            long[] drawNs = new long[PresentationSlots.COUNT];
            int grabs = 0;
            for (int round = 0; round < 400; round++) {
                int target = s.allocateTarget(t, MIN_REUSE);
                check(target != -1 || round > 0, "T4 allocation available");
                if (target == -1) {
                    t += MIN_REUSE + 1;
                    continue;
                }
                for (int i = 0; i < PresentationSlots.COUNT; i++) {
                    if (drawGrab[i] >= 0
                            && (grabs - drawGrab[i] <= 2
                                || t - drawNs[i] < MIN_REUSE)) {
                        check(i != target,
                                "T4 allocated a slot still in renderer use");
                    }
                }
                s.markReady(target, round + 1);
                /* renderer grabs at a variable cadence */
                if (round % 3 != 2) {
                    t += 16;
                    int g = s.grabReady(t);
                    if (g != -1) {
                        drawGrab[g] = grabs;
                        drawNs[g] = t;
                        grabs++;
                    }
                }
                t += 5;
            }
        }

        /* T5: reset clears everything. */
        {
            PresentationSlots s = new PresentationSlots();
            long t = 0;
            s.markReady(s.allocateTarget(t, MIN_REUSE), 1);
            t += 10;
            s.grabReady(t);
            s.reset();
            for (int i = 0; i < PresentationSlots.COUNT; i++) {
                check(s.stateOf(i) == PresentationSlots.STATE_FREE,
                        "T5 reset frees slot " + i);
            }
            check(s.grabReady(t) == -1, "T5 reset: nothing pending");
            check(s.allocateTarget(t, MIN_REUSE) == 0,
                    "T5 allocate after reset");
        }

        System.out.println("PresentationSlotsTest: " + checks + " checks, "
                + failures + " failures");
        System.exit(failures == 0 ? 0 : 1);
    }
}
