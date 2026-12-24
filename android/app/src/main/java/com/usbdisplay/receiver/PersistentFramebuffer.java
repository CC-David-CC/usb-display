package com.usbdisplay.receiver;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Persistent receiver framebuffer with rectangular, in-place updates. */
public final class PersistentFramebuffer {
    private final int width, height;
    private final Bitmap bitmap;
    private final Canvas canvas;
    private final Paint paint = new Paint();
    private long sequence = -1;
    private long frames;
    private long bytes;

    public PersistentFramebuffer(int width, int height) {
        this.width = width;
        this.height = height;
        this.bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        this.bitmap.eraseColor(Color.BLACK);
        this.canvas = new Canvas(bitmap);
        this.paint.setAntiAlias(false);
        this.paint.setFilterBitmap(false);
    }

    public synchronized void apply(FrameUpdate update) {
        if (update.sequence <= sequence) return;
        sequence = update.sequence;
        ByteBuffer source = update.payload.duplicate().order(ByteOrder.LITTLE_ENDIAN);
        int[] pixels = new int[update.width * update.height];
        for (int i = 0; i < pixels.length; i++) {
            int b = source.get() & 0xff;
            int g = source.get() & 0xff;
            int r = source.get() & 0xff;
            source.get();
            pixels[i] = 0xff000000 | (r << 16) | (g << 8) | b;
        }
        Bitmap rectangle = Bitmap.createBitmap(pixels, update.width, update.height, Bitmap.Config.ARGB_8888);
        canvas.drawBitmap(rectangle, null, new Rect(update.x, update.y, update.x + update.width, update.y + update.height), paint);
        rectangle.recycle();
        frames++;
        bytes += update.payloadBytes;
    }

    public synchronized Bitmap bitmap() { return bitmap; }
    public synchronized long frames() { return frames; }
    public synchronized long bytes() { return bytes; }
    public synchronized long sequence() { return sequence; }
    public int width() { return width; }
    public int height() { return height; }
}
