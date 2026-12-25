package com.usbdisplay.receiver;

import android.opengl.GLES20;
import android.opengl.GLSurfaceView;
import android.util.Log;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;

import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

/**
 * Phase 3 presentation backend: a dedicated GL render thread (GLSurfaceView)
 * with a persistent GPU texture and incremental glTexSubImage2D uploads of
 * committed dirty regions.
 *
 * Ownership model: the render thread is the only consumer of the texture;
 * pixel data for a batch is snapshotted into a render-thread-owned staging
 * buffer under the CommittedFrame lock (same lock that guards the CPU
 * reconstruction), then uploaded without the lock. Display-buffer ownership
 * and queueing are handled by the graphics API (EGL / SurfaceView buffer
 * queue), so no resource is ever reused based on elapsed-time inference.
 *
 * Skipped generations: CommittedFrame accumulates every dirty region since
 * the last take; a take applies the whole accumulated set, never discarding
 * intermediate tile deltas. If the accumulator exceeds its bound it collapses
 * to a single full-frame upload (latest complete reconstruction).
 */
public final class GLCommittedRenderer implements GLSurfaceView.Renderer {
    private static final String TAG = "UsbDisplayGL";

    private static final String VERT =
            "attribute vec4 aPos; attribute vec2 aTex; varying vec2 vTex;" +
            "void main() { gl_Position = aPos; vTex = aTex; }";
    private static final String FRAG =
            "precision mediump float; uniform sampler2D uTex; varying vec2 vTex;" +
            "void main() { gl_FragColor = texture2D(uTex, vTex); }";

    private final CommittedFrame frame;
    private final boolean diag;
    private final int width, height;
    private final ByteBuffer staging;
    private FloatBuffer quad;
    private int program = -1;
    private int textureId = -1;
    private int aPos = -1, aTex = -1, uTex = -1;
    private ByteBuffer readback;
    private long uploadedBatches = 0;
    private long uploadedBytes = 0;
    private long presentedGen = -1;

    public GLCommittedRenderer(CommittedFrame frame, boolean diag) {
        this.frame = frame;
        this.diag = diag;
        this.width = frame.width();
        this.height = frame.height();
        this.staging = ByteBuffer.allocateDirect(width * height * 4)
                .order(ByteOrder.nativeOrder());
        float[] coords = {
                /* TL */ -1f,  1f, 0f, 0f,
                /* TR */  1f,  1f, 1f, 0f,
                /* BL */ -1f, -1f, 0f, 1f,
                /* BL */ -1f, -1f, 0f, 1f,
                /* BR */  1f, -1f, 1f, 1f,
                /* TL */ -1f,  1f, 0f, 0f,
        };
        this.quad = ByteBuffer.allocateDirect(coords.length * 4)
                .order(ByteOrder.nativeOrder()).asFloatBuffer();
        quad.put(coords);
        quad.position(0);
    }

    @Override
    public void onSurfaceCreated(GL10 gl, EGLConfig config) {
        Log.i(TAG, "onSurfaceCreated");
        GLES20.glDisable(GLES20.GL_DEPTH_TEST);
        program = buildProgram();
        aPos = GLES20.glGetAttribLocation(program, "aPos");
        aTex = GLES20.glGetAttribLocation(program, "aTex");
        uTex = GLES20.glGetUniformLocation(program, "uTex");
        int[] tex = new int[1];
        GLES20.glGenTextures(1, tex, 0);
        textureId = tex[0];
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, textureId);
        GLES20.glTexImage2D(GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGBA,
                width, height, 0, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE,
                null);
        /* NEAREST: pixel-exact presentation, no filtering blends. */
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D,
                GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_NEAREST);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D,
                GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_NEAREST);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D,
                GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D,
                GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glClearColor(0f, 0f, 0f, 1f);
    }

    @Override
    public void onSurfaceChanged(GL10 gl, int w, int h) {
        Log.i(TAG, "onSurfaceChanged " + w + "x" + h);
        GLES20.glViewport(0, 0, w, h);
    }

    @Override
    public void onDrawFrame(GL10 gl) {
        staging.clear();
        final CommittedFrame.Batch batch = frame.takeAndSnapshot(staging);
        if (batch != null) {
            staging.position(0);
            int pos = 0;
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, textureId);
            for (int[] r : batch.rects) {
                int rw = r[2], rh = r[3];
                ByteBuffer view = staging.duplicate();
                view.position(pos);
                view.limit(pos + rw * rh * 4);
                pos += rw * rh * 4;
                GLES20.glTexSubImage2D(GLES20.GL_TEXTURE_2D, 0, r[0], r[1],
                        rw, rh, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, view);
            }
            frame.applied(batch.generation);
            presentedGen = batch.generation;
            uploadedBatches++;
            uploadedBytes += pos;
            if (diag) {
                Log.i(TAG, String.format(
                        "GPUUPLOAD gen=%d rects=%d full=%b bytes=%d "
                        + "batches=%d upload_bytes=%d",
                        batch.generation, batch.rects.length, batch.fullFrame,
                        pos, uploadedBatches, uploadedBytes));
            }
        }

        GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
        GLES20.glUseProgram(program);
        GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, textureId);
        GLES20.glUniform1i(uTex, 0);
        /* Interleaved quad: stride 16 bytes; aPos at byte offset 0
         * (float index 0), aTex at byte offset 8 (float index 2). */
        GLES20.glEnableVertexAttribArray(aPos);
        GLES20.glEnableVertexAttribArray(aTex);
        quad.position(0);
        GLES20.glVertexAttribPointer(aPos, 2, GLES20.GL_FLOAT, false, 16, quad);
        quad.position(2);
        GLES20.glVertexAttribPointer(aTex, 2, GLES20.GL_FLOAT, false, 16, quad);
        GLES20.glDrawArrays(GLES20.GL_TRIANGLES, 0, 6);
        GLES20.glDisableVertexAttribArray(aPos);
        GLES20.glDisableVertexAttribArray(aTex);
        if (diag && batch != null) {
            /* Logged after the draw so it brackets the swap that
             * GLSurfaceView performs when onDrawFrame returns. */
            Log.i(TAG, String.format(
                    "PRESENTED gen=%d rects=%d t_ns=%d",
                    batch.generation, batch.rects.length,
                    System.nanoTime()));
            /* H4 boundary: GPU readback of the back buffer after the
             * draw, hashed in wire byte order (B, G, R, A; glReadPixels
             * returns R, G, B, A). Diagnostic only: ~17 MiB readback. */
            if (readback == null) {
                readback = ByteBuffer.allocateDirect(width * height * 4)
                        .order(ByteOrder.nativeOrder());
            }
            GLES20.glReadPixels(0, 0, width, height, GLES20.GL_RGBA,
                    GLES20.GL_UNSIGNED_BYTE, readback);
            long h = 0xcbf29ce484222325L;
            for (int i = 0; i < width * height; i++) {
                int r = readback.get(i * 4) & 0xff;
                int g = readback.get(i * 4 + 1) & 0xff;
                int b = readback.get(i * 4 + 2) & 0xff;
                h = (h ^ b) * 0x100000001b3L;
                h = (h ^ g) * 0x100000001b3L;
                h = (h ^ r) * 0x100000001b3L;
                h = (h ^ 0xff) * 0x100000001b3L;
            }
            Log.i(TAG, String.format(
                    "PRESENTHASH gen=%d src=gl hash=%016x",
                    batch.generation, h));
        }
    }

    public long presentedGeneration() { return presentedGen; }
    public long uploadedBatches() { return uploadedBatches; }
    public long uploadedBytes() { return uploadedBytes; }

    private static int buildProgram() {
        int vert = compile(GLES20.GL_VERTEX_SHADER, VERT);
        int frag = compile(GLES20.GL_FRAGMENT_SHADER, FRAG);
        int prog = GLES20.glCreateProgram();
        GLES20.glAttachShader(prog, vert);
        GLES20.glAttachShader(prog, frag);
        GLES20.glLinkProgram(prog);
        int[] linked = new int[1];
        GLES20.glGetProgramiv(prog, GLES20.GL_LINK_STATUS, linked, 0);
        if (linked[0] == 0) {
            throw new RuntimeException("GL program link failed");
        }
        GLES20.glDeleteShader(vert);
        GLES20.glDeleteShader(frag);
        return prog;
    }

    private static int compile(int type, String src) {
        int sh = GLES20.glCreateShader(type);
        GLES20.glShaderSource(sh, src);
        GLES20.glCompileShader(sh);
        int[] ok = new int[1];
        GLES20.glGetShaderiv(sh, GLES20.GL_COMPILE_STATUS, ok, 0);
        if (ok[0] == 0) {
            throw new RuntimeException("GL shader compile failed");
        }
        return sh;
    }
}
