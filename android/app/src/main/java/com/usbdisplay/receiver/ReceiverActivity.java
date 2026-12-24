package com.usbdisplay.receiver;

import android.app.Activity;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.os.Build;
import android.os.Bundle;
import android.os.Process;
import android.util.Log;
import android.view.View;
import android.view.WindowManager;

import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

public final class ReceiverActivity extends Activity {
    private static final String TAG = "UsbDisplay";
    private static final int FRAME_WIDTH = 3120;
    private static final int FRAME_HEIGHT = 1440;
    private static final int PORT = 37373;

    private PersistentFramebuffer framebuffer;
    private FrameView view;
    private volatile boolean running = true;
    private Thread receiverThread;
    private long intervalStartNs;
    private long intervalCpuStartNs;
    private long presentationFrames;
    private long presentationBytes;
    private long decodeNsTotal;
    private long presentationNsTotal;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
                | WindowManager.LayoutParams.FLAG_FULLSCREEN
                | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN);
        getWindow().setStatusBarColor(Color.BLACK);
        getWindow().setNavigationBarColor(Color.BLACK);
        // Extend under the punch-hole cutout so the window covers the full
        // panel. Without this the OS insets the window past the cutout
        // (128 px dead bar in landscape) and the bitmap is scaled and
        // letterboxed instead of mapping 1:1 to the screen.
        if (Build.VERSION.SDK_INT >= 28) {
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            lp.layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
            getWindow().setAttributes(lp);
        }
        framebuffer = new PersistentFramebuffer(FRAME_WIDTH, FRAME_HEIGHT);
        view = new FrameView(this);
        setContentView(view);
        hideSystemUi();
        intervalStartNs = System.nanoTime();
        intervalCpuStartNs = Process.getElapsedCpuTime();
        receiverThread = new Thread(new Runnable() {
            @Override public void run() { receiveLoop(); }
        }, "usb-display-receiver");
        receiverThread.start();
    }

    private void hideSystemUi() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemUi();
    }

    private void receiveLoop() {
        try (Socket socket = new Socket()) {
            socket.connect(new InetSocketAddress("127.0.0.1", PORT), 10000);
            socket.setTcpNoDelay(true);
            socket.setReceiveBufferSize(4 * 1024 * 1024);
            Log.i(TAG, "connected to host through ADB reverse");
            DataInputStream input = new DataInputStream(socket.getInputStream());
            byte[] headerBytes = new byte[FrameUpdate.HEADER_SIZE];
            while (running) {
                input.readFully(headerBytes);
                ByteBuffer header = ByteBuffer.wrap(headerBytes).order(ByteOrder.BIG_ENDIAN);
                long payloadBytes = header.getLong(88);
                if (payloadBytes < 0 || payloadBytes > (long) FRAME_WIDTH * FRAME_HEIGHT * 4L) {
                    throw new IOException("invalid payload size: " + payloadBytes);
                }
                byte[] payloadBytesArray = new byte[(int) payloadBytes];
                input.readFully(payloadBytesArray);
                ByteBuffer payload = ByteBuffer.wrap(payloadBytesArray).order(ByteOrder.LITTLE_ENDIAN);
                long decodeStart = System.nanoTime();
                FrameUpdate update = FrameUpdate.read(header, payload);
                framebuffer.apply(update);
                long decodeEnd = System.nanoTime();
                decodeNsTotal += decodeEnd - decodeStart;
                long presentationStart = System.nanoTime();
                view.present(framebuffer.bitmap());
                long presentationEnd = System.nanoTime();
                presentationNsTotal += presentationEnd - presentationStart;
                presentationFrames++;
                presentationBytes += update.payloadBytes;
                long now = System.nanoTime();
                if (now - intervalStartNs >= 2_000_000_000L) {
                    double seconds = (now - intervalStartNs) / 1_000_000_000.0;
                    long frames = presentationFrames;
                    long bytes = presentationBytes;
                    double fps = frames / seconds;
                    double mbps = bytes * 8.0 / seconds / 1_000_000.0;
                    double decodeMs = frames > 0 ? (decodeNsTotal / 1_000_000.0) / frames : 0;
                    double presentationMs = frames > 0 ? (presentationNsTotal / 1_000_000.0) / frames : 0;
                    double cpuPercent = 100.0 * (Process.getElapsedCpuTime() - intervalCpuStartNs)
                            / (now - intervalStartNs);
                    Log.i(TAG, String.format(
                            "METRIC fps=%.3f throughput_mbps=%.3f decode_ms=%.3f presentation_ms=%.3f cpu_percent=%.3f frames=%d sequence=%d",
                            fps, mbps, decodeMs, presentationMs, cpuPercent,
                            presentationFrames, framebuffer.sequence()));
                    intervalStartNs = now;
                    intervalCpuStartNs = Process.getElapsedCpuTime();
                    presentationFrames = 0;
                    presentationBytes = 0;
                    decodeNsTotal = 0;
                    presentationNsTotal = 0;
                }
            }
        } catch (EOFException e) {
            Log.i(TAG, "host closed the stream");
        } catch (IOException | RuntimeException e) {
            if (running) Log.e(TAG, "receiver stopped", e);
        } finally {
            running = false;
            Log.i(TAG, "receiver thread exiting");
        }
    }

    @Override
    protected void onDestroy() {
        running = false;
        if (receiverThread != null) receiverThread.interrupt();
        super.onDestroy();
    }

    private final class FrameView extends View {
        private final Paint paint = new Paint();
        private Bitmap current;

        FrameView(ReceiverActivity activity) {
            super(activity);
            paint.setAntiAlias(false);
            paint.setFilterBitmap(false);
            setBackgroundColor(Color.BLACK);
        }

        void present(Bitmap bitmap) {
            current = bitmap;
            postInvalidateOnAnimation();
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            Bitmap bitmap = current;
            if (bitmap == null) {
                canvas.drawColor(Color.BLACK);
                return;
            }
            float scale = Math.min((float) getWidth() / bitmap.getWidth(),
                                   (float) getHeight() / bitmap.getHeight());
            int width = Math.round(bitmap.getWidth() * scale);
            int height = Math.round(bitmap.getHeight() * scale);
            int left = (getWidth() - width) / 2;
            int top = (getHeight() - height) / 2;
            canvas.drawBitmap(bitmap, null, new Rect(left, top, left + width, top + height), paint);
        }
    }
}
