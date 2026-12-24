package com.usbdisplay.receiver;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Version 1 wire update. All header integers are big-endian. */
public final class FrameUpdate {
    public static final int MAGIC = 0x55444931;
    public static final int VERSION = 1;
    public static final int HEADER_SIZE = 96;
    public static final int FORMAT_BGRA8888 = 1;
    public static final long FLAG_FULL_FRAME = 1L;

    public final long sequence;
    public final int x, y, width, height, frameWidth, frameHeight, format;
    public final long flags, captureRealtimeNs, captureMonotonicNs, captureNs, convertNs, payloadBytes;
    public final ByteBuffer payload;

    private FrameUpdate(ByteBuffer header, ByteBuffer payload) {
        header.order(ByteOrder.BIG_ENDIAN);
        int magic = header.getInt();
        int version = header.getInt();
        int headerSize = header.getInt();
        format = header.getInt();
        if (magic != MAGIC || version != VERSION || headerSize != HEADER_SIZE) throw new IllegalArgumentException("invalid frame header");
        flags = header.getLong();
        sequence = header.getLong();
        captureRealtimeNs = header.getLong();
        captureMonotonicNs = header.getLong();
        captureNs = header.getLong();
        convertNs = header.getLong();
        x = header.getInt();
        y = header.getInt();
        width = header.getInt();
        height = header.getInt();
        frameWidth = header.getInt();
        frameHeight = header.getInt();
        payloadBytes = header.getLong();
        if (format != FORMAT_BGRA8888) throw new IllegalArgumentException("unsupported format");
        if (width <= 0 || height <= 0 || frameWidth <= 0 || frameHeight <= 0) throw new IllegalArgumentException("invalid rectangle");
        if (x < 0 || y < 0 || x + width > frameWidth || y + height > frameHeight) throw new IllegalArgumentException("rectangle outside framebuffer");
        long expected = (long) width * height * 4L;
        if (payloadBytes != expected || payload.remaining() != expected) throw new IllegalArgumentException("payload size mismatch");
        this.payload = payload;
    }

    public static FrameUpdate read(ByteBuffer header, ByteBuffer payload) {
        return new FrameUpdate(header, payload);
    }
}
