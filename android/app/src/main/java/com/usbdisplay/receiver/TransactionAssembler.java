package com.usbdisplay.receiver;

/**
 * E1.1 transaction state machine (pure Java; no Android dependencies).
 *
 * Invariants:
 *  - Rectangles of one transaction are applied to staging state through the
 *    Sink; nothing is published until the TX_END marker arrives and verifies
 *    completeness (rectangle_count and contiguous rectangle_index from 0).
 *  - Partially received transactions are never published. On disconnect the
 *    partial state is discarded; the next connection must begin with a
 *    full-frame rectangle.
 *  - transaction_id strictly increases within a connection; a new
 *    transaction_id while a previous transaction is incomplete is a protocol
 *    error (the receiver state would be desynchronized).
 *  - Any protocol error is reported once through the Sink; the host
 *    connection should then be closed and re-established.
 */
public final class TransactionAssembler {
    public interface Sink {
        void applyRectangle(FrameMessage message);
        void onTransactionComplete(long transactionId, int rectangleCount,
                                   boolean fullFrame);
        void onProtocolError(String reason);
    }

    private final Sink sink;

    private boolean connected;
    private boolean firstOfConnection = true;
    private boolean fatal;
    private long activeTransaction = -1;
    private boolean activeFullFrame;
    private int expectedCount;
    private int receivedCount;
    private long lastTransactionId;

    public TransactionAssembler(Sink sink) {
        this.sink = sink;
    }

    /** Call when a TCP connection has been established, before any message. */
    public void connectionStarted() {
        connected = true;
        fatal = false;
        firstOfConnection = true;
        activeTransaction = -1;
        expectedCount = 0;
        receivedCount = 0;
        lastTransactionId = 0;
    }

    /**
     * Call when the connection ends. Any partial transaction is discarded;
     * nothing is published. A subsequent connection must resynchronize with
     * a full-frame transaction.
     */
    public void connectionEnded() {
        connected = false;
        activeTransaction = -1;
        expectedCount = 0;
        receivedCount = 0;
    }

    public void feed(FrameMessage message) {
        if (fatal) return;
        if (!connected) {
            error("message outside of a connection");
            return;
        }
        if (message.transactionId <= lastTransactionId) {
            error("non-monotonic transaction_id: " + message.transactionId
                    + " (last=" + lastTransactionId + ")");
            return;
        }
        if (message.messageType == FrameMessage.MSG_RECT_UPDATE) {
            feedRectangle(message);
        } else {
            feedTransactionEnd(message);
        }
    }

    private void feedRectangle(FrameMessage m) {
        if (firstOfConnection) {
            if (!m.isFullFrameRectangle()) {
                error("first message of connection is not a full-frame rectangle");
                return;
            }
            firstOfConnection = false;
        }
        if (activeTransaction != -1) {
            if (m.transactionId != activeTransaction) {
                error("transaction " + activeTransaction + " incomplete when "
                        + m.transactionId + " started");
                return;
            }
            if (m.rectangleIndex != receivedCount) {
                error("non-contiguous rectangle_index: got " + m.rectangleIndex
                        + " expected " + receivedCount);
                return;
            }
        } else {
            if (m.rectangleCount <= 0) {
                error("rectangle update with rectangle_count=" + m.rectangleCount);
                return;
            }
            activeTransaction = m.transactionId;
            activeFullFrame = m.isFullFrameRectangle();
            expectedCount = m.rectangleCount;
            receivedCount = 0;
        }
        sink.applyRectangle(m);
        receivedCount++;
    }

    private void feedTransactionEnd(FrameMessage m) {
        if (activeTransaction == -1) {
            error("TX_END without an active transaction");
            return;
        }
        if (m.transactionId != activeTransaction) {
            error("TX_END transaction mismatch: " + m.transactionId
                    + " vs active " + activeTransaction);
            return;
        }
        if (m.rectangleCount != expectedCount || m.rectangleIndex != expectedCount) {
            error("TX_END count mismatch: header count=" + m.rectangleCount
                    + " index=" + m.rectangleIndex + " expected=" + expectedCount);
            return;
        }
        if (receivedCount != expectedCount) {
            error("TX_END with incomplete rectangle set: received=" + receivedCount
                    + " expected=" + expectedCount);
            return;
        }
        long tx = activeTransaction;
        int count = expectedCount;
        boolean fullFrame = activeFullFrame;
        activeTransaction = -1;
        activeFullFrame = false;
        expectedCount = 0;
        receivedCount = 0;
        lastTransactionId = tx;
        sink.onTransactionComplete(tx, count, fullFrame);
    }

    private void error(String reason) {
        fatal = true;
        sink.onProtocolError(reason);
    }
}
