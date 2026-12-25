package com.usbdisplay.receiver;

import android.app.Activity;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.opengl.GLSurfaceView;
import android.content.res.Configuration;
import android.graphics.Point;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.util.Log;
import android.view.Choreographer;
import android.view.View;
import android.view.WindowManager;

import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;

/**
 * E1.1 receiver: network thread assembles transactions (never presenting
 * partial state); the UI thread presents completed transactions at VSYNC
 * through double-buffered slots owned by PersistentFramebuffer.
 */
public final class ReceiverActivity extends Activity {
    private static final String TAG = "UsbDisplay";
    private static final int FRAME_WIDTH = 3120;
    private static final int FRAME_HEIGHT = 1440;
    private static final int PORT = 37373;

    private PersistentFramebuffer framebuffer;   /* canvas backend */
    private CommittedFrame committed;             /* GL + canvas state */
    private CanvasPresenter presenter;             /* canvas backend (default) */
    private boolean legacyBackend;                 /* old slot canvas (benchmark) */
    private GLSurfaceView glView;
    private GLCommittedRenderer glRenderer;
    private boolean glBackend;
    private boolean diagHash;
    private final ArrayList<int[]> txRects = new ArrayList<>();
    private volatile String lastProtocolError;
    private TransactionAssembler assembler;
    private FrameView view;
    private volatile boolean running = true;
    private Thread receiverThread;
    private Handler metricsHandler;
    /* Cached on the UI thread: Choreographer.getInstance() requires the
     * calling thread to have a Looper, but postFrameCallback() itself is
     * thread-safe (synchronized internally). */
    private Choreographer choreographer;

    /* Receiver-side counters written by the network thread. */
    private volatile long bytesReceived;
    private volatile long rectanglesReceived;

    /* Metrics interval state (UI thread only). */
    private long metricStartNs;
    private long metricBaseTx;
    private long metricBasePresented;
    private long metricBaseDecodeNs;
    private long metricBaseReconstructNs;
    private long metricBasePresentPrepNs;
    private long metricBaseBytes;
    private long metricBaseRectangles;

    private final Choreographer.FrameCallback presentCallback =
            new Choreographer.FrameCallback() {
        @Override
        public void doFrame(long frameTimeNanos) {
            if (framebuffer != null && framebuffer.presentAtVsync()) {
                view.invalidate();
                if (diagHash) {
                    Log.i(TAG, "PRESENTED version=" + framebuffer.drawTargetVersion);
                }
            }
        }
    };

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
                | WindowManager.LayoutParams.FLAG_FULLSCREEN
                | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN);
        getWindow().setStatusBarColor(Color.BLACK);
        getWindow().setNavigationBarColor(Color.BLACK);
        // Cutout extension DISABLED for wedge diagnosis: LAYOUT_IN_DISPLAY_
        // CUTOUT_MODE_ALWAYS on this Samsung/Android-12 device correlates
        // with the screen-fixed black triangle in SurfaceView composites
        // (see docs/live-s10-verification.md section 4). Re-enable only
        // after the wedge is proven gone on physical glass.
        // if (Build.VERSION.SDK_INT >= 28) { ... }
        diagHash = "1".equals(getIntent() != null
                ? getIntent().getStringExtra("hash") : null);
        String backend = getIntent() != null
                ? getIntent().getStringExtra("backend") : null;
        glBackend = "gl".equals(backend);
        legacyBackend = "legacy".equals(backend);
        if (glBackend) {
            committed = new CommittedFrame(FRAME_WIDTH, FRAME_HEIGHT);
            glView = new GLSurfaceView(this);
            glView.setEGLContextClientVersion(2);
            glRenderer = new GLCommittedRenderer(committed, diagHash);
            glView.setRenderer(glRenderer);
            glView.setRenderMode(GLSurfaceView.RENDERMODE_CONTINUOUSLY);
            framebuffer = null;
        } else if (legacyBackend) {
            framebuffer = new PersistentFramebuffer(FRAME_WIDTH, FRAME_HEIGHT);
        } else {
            committed = new CommittedFrame(FRAME_WIDTH, FRAME_HEIGHT);
            framebuffer = null;
        }
        assembler = new TransactionAssembler(new TransactionAssembler.Sink() {
            @Override
            public void applyRectangle(FrameMessage message) {
                if (glBackend || framebuffer == null) {
                    int[] r = new int[] {message.x, message.y,
                            message.width, message.height};
                    committed.applyToReconstruction(r, message.payload);
                    txRects.add(r);
                } else {
                    framebuffer.applyRectangle(message);
                }
            }

            @Override
            public void onTransactionComplete(long transactionId,
                                              int rectangleCount,
                                              boolean fullFrame) {
                if (glBackend || framebuffer == null) {
                    committed.commit(txRects.toArray(new int[0][]));
                    txRects.clear();
                    if (diagHash) {
                        Log.i(TAG, String.format(
                                "HASH tx=%d kind=%s rects=%d hash=%016x",
                                transactionId,
                                fullFrame ? "full" : "tiles",
                                rectangleCount, committed.hash()));
                    }
                    if (presenter != null) presenter.schedulePresent();
                    return;
                }
                framebuffer.onTransactionComplete(transactionId, rectangleCount,
                                                  fullFrame);
                if (fullFrame) {
                    Log.i(TAG, String.format(
                            "FRAMESYNC tx=%d hash=%016x", transactionId,
                            framebuffer.frameHash()));
                }
                if (diagHash) {
                    Log.i(TAG, String.format(
                            "HASH tx=%d kind=%s rects=%d hash=%016x",
                            transactionId,
                            fullFrame ? "full" : "tiles",
                            rectangleCount, framebuffer.frameHash()));
                }
                /* Schedule presentation at the next VSYNC. Choreographer
                 * coalesces duplicate posts of the same callback, so a
                 * burst of completions presents only the latest state.
                 * This runs on the network thread: use the instance cached
                 * on the UI thread (postFrameCallback is thread-safe). */
                choreographer.postFrameCallback(presentCallback);
            }

            @Override
            public void onProtocolError(String reason) {
                lastProtocolError = reason;
                if (framebuffer != null) framebuffer.onProtocolError(reason);
                Log.e(TAG, "protocol error: " + reason);
            }
        });
        if (glBackend) {
            view = null;
            setContentView(glView);
        } else {
            view = new FrameView(this);
            setContentView(view);
            if (presenter == null && framebuffer == null) {
                final View target = view;
                presenter = new CanvasPresenter(committed, diagHash, new Runnable() {
                    @Override public void run() { target.invalidate(); }
                });
            }
        }
        hideSystemUi();
        /* Device-independent startup log: the panel's native size, so
         * every verification report states the real resolution of
         * whichever phone is attached (never an assumption). */
        Point realSize = new Point();
        getWindowManager().getDefaultDisplay().getRealSize(realSize);
        Log.i(TAG, "starting; display real size=" + realSize.x + "x"
                + realSize.y + " orientation="
                + getResources().getConfiguration().orientation);

        metricsHandler = new Handler(Looper.getMainLooper());
        metricStartNs = System.nanoTime();
        resetMetricBase();
        metricsHandler.post(metricsRunnable);

        choreographer = Choreographer.getInstance();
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

    /** Connection supervisor: reconnects forever while the activity is
     *  alive. A dropped cable, a sender restart, or an adb reverse blip
     *  must never require restarting the app. The sender invalidates its
     *  reference on disconnect, so the first transaction after a
     *  reconnect is always a complete full frame. */
    private void receiveLoop() {
        while (running) {
            receiveOnce();
            if (!running) break;
            Log.i(TAG, "host connection lost; reconnecting in 2s");
            try {
                Thread.sleep(2000);
            } catch (InterruptedException e) {
                break;
            }
        }
        Log.i(TAG, "receiver thread exiting");
    }

    private void receiveOnce() {
        try (Socket socket = new Socket()) {
            socket.connect(new InetSocketAddress("127.0.0.1", PORT), 10000);
            socket.setTcpNoDelay(true);
            socket.setReceiveBufferSize(4 * 1024 * 1024);
            Log.i(TAG, "connected to host through ADB reverse");
            assembler.connectionStarted();
            DataInputStream input = new DataInputStream(socket.getInputStream());
            byte[] headerBuf = new byte[FrameMessage.HEADER_SIZE];
            ByteBuffer headerWrap = ByteBuffer.wrap(headerBuf);
            headerWrap.order(ByteOrder.BIG_ENDIAN);
            /* Reusable payload buffer: at most one full frame. */
            byte[] payloadBuf = new byte[FRAME_WIDTH * FRAME_HEIGHT * 4];
            while (running) {
                input.readFully(headerBuf);
                FrameMessage message;
                try {
                    int messageType = headerWrap.getInt(16);
                    if (messageType == FrameMessage.MSG_TX_END) {
                        message = FrameMessage.read(headerWrap,
                                ByteBuffer.wrap(payloadBuf, 0, 0));
                    } else {
                        long payloadBytes = headerWrap.getLong(112);
                        if (payloadBytes <= 0 || payloadBytes > payloadBuf.length) {
                            throw new IllegalArgumentException(
                                    "invalid payload size: " + payloadBytes);
                        }
                        input.readFully(payloadBuf, 0, (int) payloadBytes);
                        message = FrameMessage.read(headerWrap,
                                ByteBuffer.wrap(payloadBuf, 0, (int) payloadBytes));
                    }
                } catch (IllegalArgumentException e) {
                    Log.e(TAG, "malformed message; closing connection", e);
                    break;
                }
                if (message.messageType == FrameMessage.MSG_RECT_UPDATE) {
                    rectanglesReceived++;
                }
                assembler.feed(message);
                if (lastProtocolError != null) {
                    Log.e(TAG, "protocol error; closing connection: "
                            + lastProtocolError);
                    break;
                }
                bytesReceived += FrameMessage.HEADER_SIZE + (int) message.payloadBytes;
            }
        } catch (EOFException e) {
            Log.i(TAG, "host closed the stream");
        } catch (IOException e) {
            if (running) Log.w(TAG, "connection failed; will retry", e);
        } finally {
            /* Discard any partial transaction; a reconnect requires a
             * complete full-frame resynchronization. */
            assembler.connectionEnded();
        }
    }

    /* Display configuration changes (rotation, resize, density) must not
     * strand the presentation surface: log the new native geometry and
     * poke the GL renderer so a lost/ resized surface is rebuilt and
     * re-uploaded rather than left showing stale or black content. */
    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        Point real = new Point();
        getWindowManager().getDefaultDisplay().getRealSize(real);
        Log.i(TAG, "configuration changed; display real size="
                + real.x + "x" + real.y);
        if (glView != null) glView.requestRender();
    }

    private void resetMetricBase() {
        if (framebuffer == null) {
            metricBaseTx = committed.committedGeneration();
            metricBaseBytes = bytesReceived;
            metricBaseRectangles = rectanglesReceived;
            return;
        }
        metricBaseTx = framebuffer.completedTransactions();
        metricBasePresented = framebuffer.presentedFrames();
        metricBaseDecodeNs = framebuffer.decodeNs;
        metricBaseReconstructNs = framebuffer.reconstructNs;
        metricBasePresentPrepNs = framebuffer.presentPrepNs;
        metricBaseBytes = bytesReceived;
        metricBaseRectangles = rectanglesReceived;
    }

    private final Runnable metricsRunnable = new Runnable() {
        @Override
        public void run() {
            long now = System.nanoTime();
            double seconds = (now - metricStartNs) / 1_000_000_000.0;
            if (seconds >= 0.5) {
                if (glRenderer != null) {
                    long dBytes = bytesReceived - metricBaseBytes;
                    long dRects = rectanglesReceived - metricBaseRectangles;
                    Log.i(TAG, String.format(
                            "GLMETRIC committed_rate=%.3f applied=%d "
                            + "uploaded_bytes=%d throughput_mbps=%.3f "
                            + "rect_rate=%.3f rects=%d bytes=%d",
                            (committed.committedGeneration() - metricBaseTx)
                                    / seconds,
                            committed.appliedGeneration(),
                            glRenderer.uploadedBytes(),
                            dBytes * 8.0 / seconds / 1_000_000.0,
                            dRects / seconds, rectanglesReceived, bytesReceived));
                    metricStartNs = now;
                    resetMetricBase();
                } else if (presenter != null) {
                    long dBytes = bytesReceived - metricBaseBytes;
                    long dRects = rectanglesReceived - metricBaseRectangles;
                    Log.i(TAG, String.format(
                            "CANVASMETRIC committed_rate=%.3f "
                            + "presented_rate=%.3f presents=%d "
                            + "copied_rects=%d copied_pixels=%d "
                            + "throughput_mbps=%.3f rect_rate=%.3f "
                            + "rects=%d bytes=%d",
                            (committed.committedGeneration() - metricBaseTx)
                                    / seconds,
                            (presenter.presentedGeneration() - metricBaseTx)
                                    / seconds,
                            presenter.presents(), presenter.copiedRects(),
                            presenter.copiedPixels(),
                            dBytes * 8.0 / seconds / 1_000_000.0,
                            dRects / seconds, rectanglesReceived, bytesReceived));
                    metricStartNs = now;
                    resetMetricBase();
                } else {
                long dTx = framebuffer.completedTransactions() - metricBaseTx;
                long dPresented = framebuffer.presentedFrames() - metricBasePresented;
                long dDecode = framebuffer.decodeNs - metricBaseDecodeNs;
                long dReconstruct = framebuffer.reconstructNs - metricBaseReconstructNs;
                long dPrep = framebuffer.presentPrepNs - metricBasePresentPrepNs;
                long dBytes = bytesReceived - metricBaseBytes;
                long dRects = rectanglesReceived - metricBaseRectangles;
                Log.i(TAG, String.format(
                        "METRIC tx_rate=%.3f presented_rate=%.3f rect_rate=%.3f "
                        + "throughput_mbps=%.3f decode_ms_per_tx=%.3f "
                        + "reconstruct_ms_per_tx=%.3f present_prep_ms_per_tx=%.3f "
                        + "present_latency_ms=%.3f dropped=%d tx=%d presented=%d "
                        + "rects=%d bytes=%d",
                        dTx / seconds, dPresented / seconds, dRects / seconds,
                        dBytes * 8.0 / seconds / 1_000_000.0,
                        dTx > 0 ? (dDecode / 1_000_000.0) / dTx : 0,
                        dTx > 0 ? (dReconstruct / 1_000_000.0) / dTx : 0,
                        dTx > 0 ? (dPrep / 1_000_000.0) / dTx : 0,
                        framebuffer.lastPresentLatencyNs / 1_000_000.0,
                        framebuffer.droppedPublications,
                        framebuffer.completedTransactions(),
                        framebuffer.presentedFrames(),
                        rectanglesReceived, bytesReceived));
                }
                metricStartNs = now;
                resetMetricBase();
            }
            metricsHandler.postDelayed(this, 250);
        }
    };

    @Override
    protected void onPause() {
        if (glView != null) glView.onPause();
        super.onPause();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (glView != null) glView.onResume();
    }

    @Override
    protected void onDestroy() {
        running = false;
        if (metricsHandler != null) metricsHandler.removeCallbacksAndMessages(null);
        choreographer.removeFrameCallback(presentCallback);
        if (receiverThread != null) receiverThread.interrupt();
        super.onDestroy();
    }

    private final class FrameView extends View {
        private final Paint paint = new Paint();
        private final Rect destination = new Rect();
        private long lastDrawnVersion = -1;

        FrameView(ReceiverActivity activity) {
            super(activity);
            paint.setAntiAlias(false);
            paint.setFilterBitmap(false);
            setBackgroundColor(Color.BLACK);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            /* drawTarget is only ever a slot the network thread is not
             * writing (DRAWING ownership), so this read is safe. */
            Bitmap bitmap = presenter != null ? presenter.bitmap()
                    : (framebuffer != null ? framebuffer.drawTarget : null);
            long version = presenter != null ? presenter.presentedGeneration()
                    : (framebuffer != null ? framebuffer.drawTargetVersion : -1);
            if (bitmap == null) {
                canvas.drawColor(Color.BLACK);
                return;
            }
            float scale = Math.min((float) getWidth() / bitmap.getWidth(),
                                   (float) getHeight() / bitmap.getHeight());
            int width = Math.round(bitmap.getWidth() * scale);
            int height = Math.round(bitmap.getHeight() * scale);
            destination.set((getWidth() - width) / 2, (getHeight() - height) / 2,
                            (getWidth() + width) / 2, (getHeight() + height) / 2);
            canvas.drawBitmap(bitmap, null, destination, paint);
            if (version != lastDrawnVersion && framebuffer != null) {
                lastDrawnVersion = version;
                framebuffer.notePresented();
            }
        }
    }
}
