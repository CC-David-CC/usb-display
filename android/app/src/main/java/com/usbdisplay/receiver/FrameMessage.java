package com.usbdisplay.receiver;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Protocol v2 wire message header (128 bytes, big-endian integers).
 *
 * One capture that produces changes is transmitted as one transaction:
 * N rectangle updates followed by exactly one TX_END marker. Full-frame
 * synchronization is a transaction containing a single rectangle flagged
 * FULL_FRAME. Unchanged captures transmit nothing. The receiver presents a
 * transaction only when its TX_END arrives and verifies completeness.
 *
 * Pure Java (no Android dependencies) so it can be unit-tested on the host.
 */
public final class FrameMessage {
    public static final int MAGIC = 0x55444931;
    public static final int VERSION = 2;
    public static final int HEADER_SIZE = 128;
    public static final int FORMAT_BGRA8888 = 1;

    public static final int MSG_RECT_UPDATE = 1;
    public static final int MSG_TX_END = 2;

    public static final long FLAG_FULL_FRAME = 1L;

    public final int messageType;
    public final long flags;
    public final long transactionId;
    public final long sequence;
    public final long captureRealtimeNs;
    public final long captureMonotonicNs;
    public final long captureNs;
    public final long convertNs;
    public final int rectangleCount;
    public final int rectangleIndex;
    public final int x, y, width, height;
    public final int frameWidth, frameHeight;
    public final long payloadBytes;
    public final ByteBuffer payload;

    private FrameMessage(ByteBuffer header, ByteBuffer payload) {
        header.order(ByteOrder.BIG_ENDIAN);
        int magic = header.getInt(0);
        int version = header.getInt(4);
        int headerSize = header.getInt(8);
        int format = header.getInt(12);
        if (magic != MAGIC || version != VERSION || headerSize != HEADER_SIZE) {
            throw new IllegalArgumentException(
                    "invalid header: magic=" + magic + " version=" + version
                    + " headerSize=" + headerSize);
        }
        if (format != FORMAT_BGRA8888) {
            throw new IllegalArgumentException("unsupported format: " + format);
        }
        messageType = header.getInt(16);
        if (messageType != MSG_RECT_UPDATE && messageType != MSG_TX_END) {
            throw new IllegalArgumentException("unknown message_type: " + messageType);
        }
        flags = header.getLong(24);
        transactionId = header.getLong(32);
        sequence = header.getLong(40);
        captureRealtimeNs = header.getLong(48);
        captureMonotonicNs = header.getLong(56);
        captureNs = header.getLong(64);
        convertNs = header.getLong(72);
        rectangleCount = header.getInt(80);
        rectangleIndex = header.getInt(84);
        x = header.getInt(88);
        y = header.getInt(92);
        width = header.getInt(96);
        height = header.getInt(100);
        frameWidth = header.getInt(104);
        frameHeight = header.getInt(108);
        payloadBytes = header.getLong(112);

        if (frameWidth <= 0 || frameHeight <= 0) {
            throw new IllegalArgumentException("invalid frame dimensions");
        }
        if (messageType == MSG_RECT_UPDATE) {
            if (width <= 0 || height <= 0) {
                throw new IllegalArgumentException("invalid rectangle dimensions");
            }
            if (x < 0 || y < 0 || x + width > frameWidth || y + height > frameHeight) {
                throw new IllegalArgumentException("rectangle outside framebuffer");
            }
            long expected = (long) width * height * 4L;
            if (payloadBytes != expected || payload.remaining() != expected) {
                throw new IllegalArgumentException(
                        "payload size mismatch: header=" + payloadBytes
                        + " remaining=" + payload.remaining() + " expected=" + expected);
            }
        } else {
            if (payloadBytes != 0 || payload.remaining() != 0) {
                throw new IllegalArgumentException("TX_END must carry no payload");
            }
            if (rectangleCount <= 0 || rectangleIndex != rectangleCount) {
                throw new IllegalArgumentException(
                        "invalid TX_END: count=" + rectangleCount
                        + " index=" + rectangleIndex);
            }
        }
        this.payload = payload;
    }

    public static FrameMessage read(ByteBuffer header, ByteBuffer payload) {
        return new FrameMessage(header, payload);
    }

    public boolean isFullFrameRectangle() {
        return messageType == MSG_RECT_UPDATE && (flags & FLAG_FULL_FRAME) != 0;
    }
}
