package dev.ahport.atomicheart;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.os.SystemClock;
import android.view.View;

/**
 * A small spinner in a screen corner that shows when a hitch comes from compiling: an inner cream ring
 * while the JIT compiles new game code, an outer red ring while DXVK compiles new shader pipelines.
 *
 * It reads two counters the native side already keeps (GameActivity.nativeJitCompiles and
 * nativePipelineCompiles) a few times a second on the UI thread, and stays up a moment after the last
 * compile so short bursts don't flicker. While nothing compiles it is hidden and does no drawing; while
 * shown it redraws about 15 times a second, a few hundred pixels.
 */
final class CompileIndicator extends View {
    private static final long POLL_MS = 100, LINGER_MS = 500, FRAME_MS = 66;
    private static final int CREAM = 0xFFEFE6D2, RED = 0xFFD63A2F, SHADE = 0x99000000;

    private final Paint ring = new Paint(Paint.ANTI_ALIAS_FLAG), bg = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF box = new RectF();
    private long jitSeen = -1, pipeSeen = -1, jitUntil, pipeUntil;
    private float angle;
    private boolean running;

    CompileIndicator(Context c) {
        super(c);
        ring.setStyle(Paint.Style.STROKE);
        ring.setStrokeCap(Paint.Cap.ROUND);
        bg.setColor(SHADE);
        setVisibility(GONE);
        setFocusable(false);
        setClickable(false);
    }

    private final Runnable poll = new Runnable() {
        @Override public void run() {
            if (!running) return;
            long now = SystemClock.uptimeMillis();
            long jit = GameActivity.nativeJitCompiles(), pipe = GameActivity.nativePipelineCompiles();
            if (jitSeen >= 0 && jit > jitSeen) jitUntil = now + LINGER_MS;
            if (pipeSeen >= 0 && pipe > pipeSeen) pipeUntil = now + LINGER_MS;
            jitSeen = jit;
            pipeSeen = pipe;
            boolean show = now < jitUntil || now < pipeUntil;
            if (show && getVisibility() != VISIBLE) {
                setVisibility(VISIBLE);
                postDelayed(frame, FRAME_MS);
            } else if (!show && getVisibility() == VISIBLE) {
                setVisibility(GONE);
            }
            postDelayed(this, POLL_MS);
        }
    };

    private final Runnable frame = new Runnable() {
        @Override public void run() {
            if (!running || getVisibility() != VISIBLE) return;
            angle = (angle + 30f) % 360f;
            invalidate();
            postDelayed(this, FRAME_MS);
        }
    };

    void start() {
        if (running) return;
        running = true;
        post(poll);
    }

    void stop() {
        running = false;
        removeCallbacks(poll);
        removeCallbacks(frame);
        setVisibility(GONE);
    }

    @Override protected void onDetachedFromWindow() {
        stop();
        super.onDetachedFromWindow();
    }

    @Override protected void onDraw(Canvas cv) {
        long now = SystemClock.uptimeMillis();
        float w = getWidth(), h = getHeight(), r = Math.min(w, h) / 2f, cx = w / 2f, cy = h / 2f;
        cv.drawCircle(cx, cy, r, bg);
        float stroke = r * 0.16f;
        ring.setStrokeWidth(stroke);
        if (now < pipeUntil) {
            float o = r - stroke * 1.2f;
            box.set(cx - o, cy - o, cx + o, cy + o);
            ring.setColor(RED);
            cv.drawArc(box, -angle, 250f, false, ring);
        }
        if (now < jitUntil) {
            float i = r * 0.45f;
            box.set(cx - i, cy - i, cx + i, cy + i);
            ring.setColor(CREAM);
            cv.drawArc(box, angle, 250f, false, ring);
        }
    }
}
