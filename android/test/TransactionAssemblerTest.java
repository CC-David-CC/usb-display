package com.usbdisplay.receiver;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;

/**
 * Deterministic tests for the E1.1 transaction state machine.
 *
 * These tests demonstrate that partially received transactions can never
 * become visible: the mock sink snapshots the staging buffer only on
 * transaction completion, and every feed step asserts that the visible
 * snapshot changed if and only if a completion fired.
 *
 * Covered: full-frame transactions, deliberately slow multi-rectangle
 * transactions, interrupted transactions (disconnect mid-transaction and
 * malformed TX_END), reconnection requiring full-frame resynchronization,
 * scrolling and moving-window transaction patterns, protocol violations
 * (non-contiguous indices, non-monotonic transaction ids, transactions
 * started while a previous one is incomplete), and FrameMessage parsing.
 *
 * Pure Java: runs on the host via android/run-tests.sh (no Android SDK).
 */
public final class TransactionAssemblerTest {
    private static final int FW = 256;
    private static final int FH = 64;
    private static int checks;
    private static int failures;

    private static void check(boolean cond, String what) {
        checks++;
        if (!cond) {
            failures++;
            System.out.println("FAIL: " + what);
        }
    }

    /** Mock receiver: staging buffer + visible snapshot published at completion. */
    private static final class RecordingSink implements TransactionAssembler.Sink {
        final List<String> events = new ArrayList<>();
        final int[] staging = new int[FW * FH];
        int[] visible = null;
        int completes = 0;
        int applies = 0;
        int errors = 0;
        String lastError = null;

        @Override
        public void applyRectangle(FrameMessage message) {
            applies++;
            events.add("apply:" + message.transactionId + ":" + message.rectangleIndex);
            ByteBuffer payload = message.payload.duplicate().order(ByteOrder.LITTLE_ENDIAN);
            byte[] buf = payload.array();
            int off = payload.arrayOffset();
            for (int y = 0; y < message.height; y++) {
                for (int x = 0; x < message.width; x++) {
                    int i = off + (y * message.width + x) * 4;
                    int b = buf[i] & 0xff;
                    int g = buf[i + 1] & 0xff;
                    int r = buf[i + 2] & 0xff;
                    staging[(message.y + y) * FW + message.x + x] =
                            0xff000000 | (r << 16) | (g << 8) | b;
                }
            }
        }

        @Override
        public void onTransactionComplete(long transactionId, int rectangleCount,
                                          boolean fullFrame) {
            completes++;
            events.add("complete:" + transactionId + ":" + rectangleCount);
            visible = staging.clone(); /* the only visibility point */
        }

        @Override
        public void onProtocolError(String reason) {
            errors++;
            lastError = reason;
            events.add("error:" + reason);
        }
    }

    private static ByteBuffer header(int messageType, long flags, long txId, long sequence,
                                     int rectCount, int rectIndex,
                                     int x, int y, int w, int h,
                                     int frameW, int frameH, long payloadBytes) {
        ByteBuffer buf = ByteBuffer.allocate(FrameMessage.HEADER_SIZE);
        buf.order(ByteOrder.BIG_ENDIAN);
        buf.putInt(0, FrameMessage.MAGIC);
        buf.putInt(4, FrameMessage.VERSION);
        buf.putInt(8, FrameMessage.HEADER_SIZE);
        buf.putInt(12, FrameMessage.FORMAT_BGRA8888);
        buf.putInt(16, messageType);
        buf.putLong(24, flags);
        buf.putLong(32, txId);
        buf.putLong(40, sequence);
        buf.putInt(80, rectCount);
        buf.putInt(84, rectIndex);
        buf.putInt(88, x);
        buf.putInt(92, y);
        buf.putInt(96, w);
        buf.putInt(100, h);
        buf.putInt(104, frameW);
        buf.putInt(108, frameH);
        buf.putLong(112, payloadBytes);
        return buf;
    }

    private static byte[] patternPayload(int w, int h, int seed) {
        byte[] payload = new byte[w * h * 4];
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int v = (x * 7 + y * 13 + seed * 29) & 0xff;
                int i = (y * w + x) * 4;
                payload[i] = (byte) v;
                payload[i + 1] = (byte) v;
                payload[i + 2] = (byte) v;
                payload[i + 3] = (byte) 0xff;
            }
        }
        return payload;
    }

    private static FrameMessage rect(long txId, long sequence, int rectCount, int rectIndex,
                                     int x, int y, int w, int h, int seed, boolean fullFrame) {
        long payloadBytes = (long) w * h * 4;
        ByteBuffer payload = ByteBuffer.wrap(patternPayload(w, h, seed));
        return FrameMessage.read(
                header(FrameMessage.MSG_RECT_UPDATE,
                       fullFrame ? FrameMessage.FLAG_FULL_FRAME : 0,
                       txId, sequence, rectCount, rectIndex,
                       x, y, w, h, FW, FH, payloadBytes),
                payload);
    }

    private static FrameMessage txEnd(long txId, long sequence, int rectCount) {
        return FrameMessage.read(
                header(FrameMessage.MSG_TX_END, 0, txId, sequence,
                       rectCount, rectCount, 0, 0, 0, 0, FW, FH, 0),
                ByteBuffer.wrap(new byte[0]));
    }

    /** Feed and assert the visibility invariant: the visible snapshot may
     *  change if and only if a completion fired during this feed. */
    private static void feedChecked(TransactionAssembler assembler, RecordingSink sink,
                                    FrameMessage message) {
        int[] before = sink.visible;
        int eventsBefore = sink.events.size();
        assembler.feed(message);
        boolean completed = false;
        for (int i = eventsBefore; i < sink.events.size(); i++) {
            if (sink.events.get(i).startsWith("complete:")) completed = true;
        }
        check(completed == (sink.visible != before),
              "visibility changed without completion (or vice versa) for tx "
              + message.transactionId);
        if (!completed) {
            check(sink.visible == before, "visible snapshot mutated mid-transaction");
        }
    }

    private static void connectFullFrame(TransactionAssembler assembler, RecordingSink sink,
                                         long txId, long[] sequence) {
        assembler.connectionStarted();
        feedChecked(assembler, sink,
                rect(txId, ++sequence[0], 1, 0, 0, 0, FW, FH, (int) txId, true));
        check(sink.visible == null, "full-frame rectangle alone must not be visible");
        feedChecked(assembler, sink, txEnd(txId, ++sequence[0], 1));
        check(sink.visible != null, "full-frame transaction must become visible");
    }

    public static void main(String[] args) {
        long[] sequence = {0};

        /* T1: full-frame transaction. */
        {
            RecordingSink sink = new RecordingSink();
            TransactionAssembler assembler = new TransactionAssembler(sink);
            connectFullFrame(assembler, sink, 1, sequence);
            check(sink.applies == 1 && sink.completes == 1 && sink.errors == 0,
                    "T1 full-frame transaction events");
            /* Pattern at (0,0) with seed=1: v = (0*7 + 0*13 + 1*29) & 0xff. */
            int v = (0 * 7 + 0 * 13 + 1 * 29) & 0xff;
            int expected = 0xff000000 | (v << 16) | (v << 8) | v;
            check(sink.visible[0] == expected, "T1 visible corner content");
        }

        /* T2: deliberately slow multi-rectangle transaction: nothing is
         * visible until TX_END, no matter how the rectangles are spread. */
        {
            RecordingSink sink = new RecordingSink();
            TransactionAssembler assembler = new TransactionAssembler(sink);
            connectFullFrame(assembler, sink, 1, sequence);
            int[] visibleBefore = sink.visible;
            int eventsBefore = sink.events.size();
            feedChecked(assembler, sink, rect(2, ++sequence[0], 3, 0, 0, 0, 64, 64, 2, false));
            feedChecked(assembler, sink, rect(2, ++sequence[0], 3, 1, 64, 0, 64, 64, 2, false));
            feedChecked(assembler, sink, rect(2, ++sequence[0], 3, 2, 128, 0, 64, 64, 2, false));
            check(sink.visible == visibleBefore, "T2 partial transaction became visible");
            feedChecked(assembler, sink, txEnd(2, ++sequence[0], 3));
            check(sink.visible != visibleBefore, "T2 completion did not publish");
            check(sink.completes == 2, "T2 completion count");
            /* Event order: all applies precede the completion. */
            int lastApply = -1, firstComplete = -1;
            for (int i = eventsBefore; i < sink.events.size(); i++) {
                String e = sink.events.get(i);
                if (e.startsWith("apply:")) lastApply = i;
                if (e.startsWith("complete:") && firstComplete < 0) firstComplete = i;
            }
            check(lastApply < firstComplete, "T2 completion before applies finished");
        }

        /* T3: interrupted transaction + reconnection resynchronization. */
        {
            RecordingSink sink = new RecordingSink();
            TransactionAssembler assembler = new TransactionAssembler(sink);
            connectFullFrame(assembler, sink, 1, sequence);
            int[] visibleBefore = sink.visible;
            feedChecked(assembler, sink, rect(2, ++sequence[0], 4, 0, 0, 0, 64, 64, 2, false));
            feedChecked(assembler, sink, rect(2, ++sequence[0], 4, 1, 64, 0, 64, 64, 2, false));
            assembler.connectionEnded(); /* disconnect mid-transaction */
            check(sink.completes == 1, "T3 interrupted transaction completed");
            check(sink.visible == visibleBefore, "T3 interrupted transaction became visible");

            /* Reconnect: a tile rectangle first must be rejected. A protocol
             * error is fatal for the connection (the host closes it), so model
             * the host closing and the receiver establishing a fresh
             * connection before attempting full-frame resynchronization. */
            assembler.connectionStarted();
            int errorsBefore = sink.errors;
            assembler.feed(rect(1, ++sequence[0], 4, 0, 0, 0, 64, 64, 3, false));
            check(sink.errors == errorsBefore + 1, "T3 first-message rule not enforced");
            check(sink.visible == visibleBefore, "T3 rejected message changed visibility");

            assembler.connectionEnded();
            assembler.connectionStarted();
            feedChecked(assembler, sink, rect(1, ++sequence[0], 1, 0, 0, 0, FW, FH, 4, true));
            feedChecked(assembler, sink, txEnd(1, ++sequence[0], 1));
            check(sink.completes == 2, "T3 resync transaction did not complete");
            check(sink.visible != visibleBefore, "T3 resync did not publish");
        }

        /* T4: TX_END with mismatched count must not publish. */
        {
            RecordingSink sink = new RecordingSink();
            TransactionAssembler assembler = new TransactionAssembler(sink);
            connectFullFrame(assembler, sink, 1, sequence);
            int[] visibleBefore = sink.visible;
            feedChecked(assembler, sink, rect(2, ++sequence[0], 3, 0, 0, 0, 64, 64, 2, false));
            feedChecked(assembler, sink, rect(2, ++sequence[0], 3, 1, 64, 0, 64, 64, 2, false));
            feedChecked(assembler, sink, rect(2, ++sequence[0], 3, 2, 128, 0, 64, 64, 2, false));
            int errorsBefore = sink.errors;
            assembler.feed(txEnd(2, ++sequence[0], 4)); /* claims 4 rectangles */
            check(sink.errors == errorsBefore + 1, "T4 count mismatch not reported");
            check(sink.completes == 1, "T4 mismatched TX_END completed");
            check(sink.visible == visibleBefore, "T4 mismatched TX_END published");
        }

        /* T5: non-contiguous rectangle index must not publish. */
        {
            RecordingSink sink = new RecordingSink();
            TransactionAssembler assembler = new TransactionAssembler(sink);
            connectFullFrame(assembler, sink, 1, sequence);
            int errorsBefore = sink.errors;
            assembler.feed(rect(2, ++sequence[0], 3, 0, 0, 0, 64, 64, 2, false));
            assembler.feed(rect(2, ++sequence[0], 3, 2, 128, 0, 64, 64, 2, false)); /* skips 1 */
            check(sink.errors == errorsBefore + 1, "T5 gap not reported");
            check(sink.completes == 1, "T5 gapped transaction completed");
        }

        /* T6: non-monotonic transaction id must be rejected. */
        {
            RecordingSink sink = new RecordingSink();
            TransactionAssembler assembler = new TransactionAssembler(sink);
            connectFullFrame(assembler, sink, 5, sequence);
            int errorsBefore = sink.errors;
            assembler.feed(rect(4, ++sequence[0], 1, 0, 0, 0, 64, 64, 2, false));
            check(sink.errors == errorsBefore + 1, "T6 non-monotonic tx not reported");
        }

        /* T7: a new transaction while the previous is incomplete is desync. */
        {
            RecordingSink sink = new RecordingSink();
            TransactionAssembler assembler = new TransactionAssembler(sink);
            connectFullFrame(assembler, sink, 1, sequence);
            feedChecked(assembler, sink, rect(2, ++sequence[0], 3, 0, 0, 0, 64, 64, 2, false));
            int errorsBefore = sink.errors;
            assembler.feed(rect(3, ++sequence[0], 1, 0, 0, 0, 64, 64, 3, false));
            check(sink.errors == errorsBefore + 1, "T7 incomplete-transaction overlap not reported");
            check(sink.completes == 1, "T7 overlapped transaction completed");
        }

        /* T8: scrolling pattern — repeated atomic multi-rectangle
         * transactions; each becomes visible exactly at its TX_END. */
        {
            RecordingSink sink = new RecordingSink();
            TransactionAssembler assembler = new TransactionAssembler(sink);
            connectFullFrame(assembler, sink, 1, sequence);
            int scrolls = 10;
            for (int s = 2; s < 2 + scrolls; s++) {
                int[] visibleBefore = sink.visible;
                int eventsBefore = sink.events.size();
                /* A scroll frame: three horizontal bands. */
                feedChecked(assembler, sink, rect(s, ++sequence[0], 3, 0, 0, 0, FW, 22, s, false));
                feedChecked(assembler, sink, rect(s, ++sequence[0], 3, 1, 0, 22, FW, 21, s, false));
                feedChecked(assembler, sink, rect(s, ++sequence[0], 3, 2, 0, 43, FW, 21, s, false));
                check(sink.visible == visibleBefore, "T8 scroll frame visible before TX_END");
                feedChecked(assembler, sink, txEnd(s, ++sequence[0], 3));
                check(sink.visible != visibleBefore, "T8 scroll frame not published");
                int appliesInTx = 0;
                for (int i = eventsBefore; i < sink.events.size(); i++) {
                    if (sink.events.get(i).startsWith("apply:")) appliesInTx++;
                }
                check(appliesInTx == 3, "T8 scroll apply count");
            }
            check(sink.completes == 1 + scrolls, "T8 total completions");
            check(sink.errors == 0, "T8 unexpected errors");
        }

        /* T9: moving-window pattern — old and new positions update in one
         * atomic transaction. */
        {
            RecordingSink sink = new RecordingSink();
            TransactionAssembler assembler = new TransactionAssembler(sink);
            connectFullFrame(assembler, sink, 1, sequence);
            for (int step = 0; step < 5; step++) {
                long tx = 2 + step;
                int[] visibleBefore = sink.visible;
                feedChecked(assembler, sink,
                        rect(tx, ++sequence[0], 2, 0, 16 + step * 8, 16, 64, 32, (int) tx, false));
                feedChecked(assembler, sink,
                        rect(tx, ++sequence[0], 2, 1, 24 + step * 8, 16, 64, 32, (int) tx + 100, false));
                check(sink.visible == visibleBefore, "T9 move visible before TX_END");
                feedChecked(assembler, sink, txEnd(tx, ++sequence[0], 2));
                check(sink.visible != visibleBefore, "T9 move not published");
            }
            check(sink.completes == 6, "T9 total completions");
        }

        /* T10: FrameMessage parsing validation. */
        {
            FrameMessage m = rect(7, 42, 2, 0, 8, 4, 16, 8, 1, false);
            check(m.transactionId == 7 && m.sequence == 42 && m.rectangleCount == 2
                            && m.rectangleIndex == 0 && m.x == 8 && m.y == 4
                            && m.width == 16 && m.height == 8
                            && m.frameWidth == FW && m.frameHeight == FH,
                    "T10 parsed fields");
            check(m.payloadBytes == 16 * 8 * 4 && m.payload.remaining() == 16 * 8 * 4,
                    "T10 payload size");
            boolean threw = false;
            try {
                ByteBuffer bad = header(FrameMessage.MSG_RECT_UPDATE, 0, 1, 1, 1, 0,
                        0, 0, 16, 8, FW, FH, 16 * 8 * 4);
                bad.putInt(0, 0xdeadbeef);
                FrameMessage.read(bad, ByteBuffer.wrap(new byte[16 * 8 * 4]));
            } catch (IllegalArgumentException e) {
                threw = true;
            }
            check(threw, "T10 bad magic accepted");
            threw = false;
            try {
                ByteBuffer bad = header(FrameMessage.MSG_RECT_UPDATE, 0, 1, 1, 1, 0,
                        0, 0, 16, 8, FW, FH, 16 * 8 * 4);
                bad.putInt(4, 1); /* wrong version */
                FrameMessage.read(bad, ByteBuffer.wrap(new byte[16 * 8 * 4]));
            } catch (IllegalArgumentException e) {
                threw = true;
            }
            check(threw, "T10 wrong version accepted");
            threw = false;
            try {
                ByteBuffer bad = header(FrameMessage.MSG_RECT_UPDATE, 0, 1, 1, 1, 0,
                        0, 0, 16, 8, FW, FH, 999);
                FrameMessage.read(bad, ByteBuffer.wrap(new byte[16 * 8 * 4]));
            } catch (IllegalArgumentException e) {
                threw = true;
            }
            check(threw, "T10 payload size mismatch accepted");
            threw = false;
            try {
                ByteBuffer bad = header(FrameMessage.MSG_RECT_UPDATE, 0, 1, 1, 1, 0,
                        FW - 4, 0, 16, 8, FW, FH, 16 * 8 * 4);
                FrameMessage.read(bad, ByteBuffer.wrap(new byte[16 * 8 * 4]));
            } catch (IllegalArgumentException e) {
                threw = true;
            }
            check(threw, "T10 out-of-bounds rectangle accepted");
        }

        System.out.println("TransactionAssemblerTest: " + checks + " checks, "
                + failures + " failures");
        System.exit(failures == 0 ? 0 : 1);
    }
}
