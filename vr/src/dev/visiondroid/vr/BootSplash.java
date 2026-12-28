// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PorterDuff;
import android.graphics.RectF;
import android.graphics.Shader;

import java.nio.ByteBuffer;

/**
 * Minimalist Quest 3 boot screen: pure-black rounded square matching the official iDroid
 * website logo (assets/idroid-logo.svg) with a single clean loading bar underneath.
 */
final class BootSplash {
    static final int WIDTH = 640;
    static final int HEIGHT = 640;
    static final int DOT_SIZE = 32;

    // Must match BootStage enum in vr/jni/xr_host.cpp.
    static final int STAGE_PREPARING = 0;
    static final int STAGE_PANEL = 1;
    static final int STAGE_FRAME = 2;
    static final int STAGE_HOME = 3;
    static final int STAGE_FINISHING = 4;
    static final int STAGE_ACTIVE = 5;
    static final int STAGE_FAILED = 6;

    // Official iDroid colors (assets/idroid-logo.svg & app/res/values/colors.xml).
    private static final int COLOR_BG = 0xF5000000;
    private static final int COLOR_RIM = 0xFF2C2C2E;
    private static final int COLOR_BAR_TRACK = 0xFF2C2C2E;
    private static final int COLOR_BAR_FILL = 0xFFF5F5F7;
    private static final int COLOR_BAR_ERROR = 0xFFFF453A;

    private final BootAnimation logo = new BootAnimation();
    private final Bitmap bitmap = Bitmap.createBitmap(WIDTH, HEIGHT, Bitmap.Config.ARGB_8888);
    private final Canvas canvas = new Canvas(bitmap);
    private final ByteBuffer buffer = ByteBuffer.allocate(WIDTH * HEIGHT * 4);
    private final RectF cardRect = new RectF(8f, 8f, WIDTH - 8f, HEIGHT - 8f);
    private final Path cardClip = new Path();
    private final RectF barTrackRect = new RectF();
    private final RectF barFillRect = new RectF();

    private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint shimmerPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

    private float smoothedProgress = 0.05f;

    BootSplash() {
        // Match assets/idroid-logo.svg corner proportion (44 / 400 = 11%).
        cardClip.addRoundRect(cardRect, 70f, 70f, Path.Direction.CW);
        strokePaint.setStyle(Paint.Style.STROKE);
        strokePaint.setStrokeWidth(1.5f);
        strokePaint.setColor(COLOR_RIM);
    }

    static byte[] pointerDotPixels() {
        // Static atlas shared by the Vision Pro multi-state cursor and hands-free overhead controls:
        // Row 0..32:
        //   [0..32]   Hover frosted ring (hollow center so keyboard letters stay readable)
        //   [32..64]  Active pinch/press luminous dot
        //   [64..128] Window/keyboard grab-bar frosted pill glow (64x32)
        //   [128..160] Subtle head-gaze fallback dot
        // Rows 32..1760:
        //   3 frosted overhead pills x 9 dwell steps x 64px (Exit, Recenter, Home).
        final int width = 256, height = DOT_SIZE + 3 * 9 * 64;
        Bitmap dot = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(dot);
        c.drawColor(Color.TRANSPARENT, PorterDuff.Mode.CLEAR);
        Paint pen = new Paint(Paint.ANTI_ALIAS_FLAG);
        final float cy = DOT_SIZE * 0.5f;

        // 1. Hover ring [0..32]: crisp Vision Pro hollow frosted glass ring with soft outer shadow
        pen.setStyle(Paint.Style.STROKE);
        pen.setStrokeWidth(4.2f);
        pen.setColor(0x58101620);
        c.drawCircle(16f, cy, 11.2f, pen);
        pen.setStrokeWidth(2.4f);
        pen.setColor(0xF5FFFFFF);
        c.drawCircle(16f, cy, 11.0f, pen);
        pen.setStyle(Paint.Style.FILL);
        pen.setColor(0x2EFFFFFF);
        c.drawCircle(16f, cy, 9.6f, pen);

        // 2. Active pinch / pressed [32..64]: bright compact luminous core + sky-white rim
        pen.setStyle(Paint.Style.FILL);
        pen.setColor(0x7058C4FF);
        c.drawCircle(48f, cy, 12.5f, pen);
        pen.setColor(0xFCFFFFFF);
        c.drawCircle(48f, cy, 7.6f, pen);
        pen.setStyle(Paint.Style.STROKE);
        pen.setStrokeWidth(2.0f);
        pen.setColor(0xE8B8ECFF);
        c.drawCircle(48f, cy, 11.2f, pen);

        // 3. Handle / grab-bar hover glow [64..128]: sleek horizontal Vision Pro bar highlight
        pen.setStyle(Paint.Style.FILL);
        pen.setColor(0x48101824);
        c.drawRoundRect(67f, 7f, 125f, 25f, 9f, 9f, pen);
        pen.setColor(0xD8F2F7FF);
        c.drawRoundRect(70f, 10f, 122f, 22f, 6f, 6f, pen);
        pen.setStyle(Paint.Style.STROKE);
        pen.setStrokeWidth(1.5f);
        pen.setColor(0xFFFFFFFF);
        c.drawRoundRect(70f, 10f, 122f, 22f, 6f, 6f, pen);

        // 4. Subtle head-gaze fallback dot [128..160]
        pen.setStyle(Paint.Style.FILL);
        pen.setColor(0x40101620);
        c.drawCircle(144f, cy, 7.5f, pen);
        pen.setColor(0xB8FFFFFF);
        c.drawCircle(144f, cy, 4.6f, pen);

        // 5. Direct finger-touch proximity hover ring [160..192]: crisp cyan-tinted ring + pinpoint center
        pen.setStyle(Paint.Style.STROKE);
        pen.setStrokeWidth(3.6f);
        pen.setColor(0x520D2234);
        c.drawCircle(176f, cy, 11.4f, pen);
        pen.setStrokeWidth(2.2f);
        pen.setColor(0xF09CE8FF);
        c.drawCircle(176f, cy, 11.0f, pen);
        pen.setStyle(Paint.Style.FILL);
        pen.setColor(0xE0FFFFFF);
        c.drawCircle(176f, cy, 2.8f, pen);

        // 6. Direct finger-touch active press [192..224]: bright aqua-white tactile contact point
        pen.setStyle(Paint.Style.FILL);
        pen.setColor(0x7848E0FF);
        c.drawCircle(208f, cy, 13.0f, pen);
        pen.setColor(0xFFFFFFFF);
        c.drawCircle(208f, cy, 7.8f, pen);
        pen.setStyle(Paint.Style.STROKE);
        pen.setStrokeWidth(2.0f);
        pen.setColor(0xF0C8F6FF);
        c.drawCircle(208f, cy, 11.6f, pen);

        // Overhead frosted-glass control pills (revealed only when glancing upward)
        final String[] labels = {"退出到 Quest", "居中视野", "返回主屏"};
        final int[] accents = {0xFFFF7A70, 0xFF85DBFF, 0xFFA8F0C6};
        pen.setTextAlign(Paint.Align.CENTER);
        pen.setTextSize(28f);
        for (int p = 0; p < labels.length; ++p) {
            final int base = DOT_SIZE + p * 9 * 64;
            for (int i = 0; i <= 8; ++i) {
                float y = base + i * 64 + 2;
                pen.setStyle(Paint.Style.FILL);
                pen.setColor(i == 0 ? 0x9C1B2230 : 0xE8243044);
                c.drawRoundRect(4, y, 252, y + 60, 30, 30, pen);
                pen.setStyle(Paint.Style.STROKE);
                pen.setStrokeWidth(1.6f);
                pen.setColor(i == 0 ? 0x55FFFFFF : 0xB8FFFFFF);
                c.drawRoundRect(5, y + 1, 251, y + 59, 29, 29, pen);
                pen.setStyle(Paint.Style.FILL);
                pen.setColor(Color.WHITE);
                c.drawText(labels[p], 128, y + 39, pen);
                if (i > 0) {
                    pen.setColor(accents[p]);
                    c.drawRoundRect(32, y + 50, 32 + 24 * i, y + 55, 2.5f, 2.5f, pen);
                }
            }
        }
        ByteBuffer out = ByteBuffer.allocate(width * height * 4);
        dot.copyPixelsToBuffer(out);
        dot.recycle();
        return out.array();
    }

    byte[] render(float animSeconds, int stage, int reportedPercent, int elapsedSec) {
        canvas.drawColor(Color.TRANSPARENT, PorterDuff.Mode.CLEAR);

        fillPaint.setStyle(Paint.Style.FILL);
        fillPaint.setColor(COLOR_BG);
        canvas.drawRoundRect(cardRect, 70f, 70f, fillPaint);

        canvas.save();
        canvas.clipPath(cardClip);

        final boolean failed = stage == STAGE_FAILED;
        final float fadeIn = Math.max(0f, Math.min(1f, animSeconds / 0.35f));
        final float logoAlpha = failed ? 0.45f : (0.2f + 0.8f * fadeIn);

        // Draw the official website logo pose (robot upright with white apple on its belly,
        // gentle apple breathing and occasional eye blink while loading).
        final float unit = 252f / BootAnimation.WIDTH;
        final float logoTime = BootAnimation.INTRO + Math.max(0f, animSeconds);
        logo.draw(canvas, WIDTH * 0.5f, 326f, unit, logoTime, logoAlpha);

        // Update smoothed loading bar progress.
        float targetProgress = failed ? smoothedProgress : computeProgress(stage, reportedPercent, elapsedSec);
        if (!failed) {
            if (targetProgress < smoothedProgress && elapsedSec <= 2) {
                smoothedProgress = targetProgress;
            } else {
                smoothedProgress += (targetProgress - smoothedProgress) * 0.16f;
                if (Math.abs(targetProgress - smoothedProgress) < 0.002f) smoothedProgress = targetProgress;
            }
        }

        // Single clean loading bar centered beneath the logo.
        final float barW = 288f;
        final float barH = 7f;
        final float barLeft = (WIDTH - barW) * 0.5f;
        final float barTop = 516f;
        final float radius = barH * 0.5f;

        barTrackRect.set(barLeft, barTop, barLeft + barW, barTop + barH);
        fillPaint.setColor(COLOR_BAR_TRACK);
        fillPaint.setAlpha((int) (235 * (0.3f + 0.7f * fadeIn)));
        canvas.drawRoundRect(barTrackRect, radius, radius, fillPaint);

        final float progress = Math.max(0.04f, Math.min(1f, smoothedProgress));
        final float fillW = Math.max(barH * 2f, barW * progress);
        barFillRect.set(barLeft, barTop, barLeft + fillW, barTop + barH);
        fillPaint.setColor(failed ? COLOR_BAR_ERROR : COLOR_BAR_FILL);
        fillPaint.setAlpha((int) (245 * (0.3f + 0.7f * fadeIn)));
        canvas.drawRoundRect(barFillRect, radius, radius, fillPaint);

        if (!failed && stage < STAGE_FINISHING && fillW > 28f) {
            float cycle = (animSeconds * 0.55f) % 1.5f;
            float sx = barLeft + (cycle - 0.25f) * fillW;
            shimmerPaint.setShader(new LinearGradient(
                    sx - 36f, barTop, sx + 36f, barTop,
                    new int[] {0x00FFFFFF, 0x55FFFFFF, 0x00FFFFFF},
                    new float[] {0f, 0.5f, 1f},
                    Shader.TileMode.CLAMP));
            canvas.save();
            canvas.clipRect(barFillRect);
            canvas.drawRoundRect(barFillRect, radius, radius, shimmerPaint);
            canvas.restore();
            shimmerPaint.setShader(null);
        }

        canvas.restore();
        canvas.drawRoundRect(cardRect, 70f, 70f, strokePaint);

        buffer.rewind();
        bitmap.copyPixelsToBuffer(buffer);
        return buffer.array();
    }

    private static float computeProgress(int stage, int reportedPercent, int elapsedSec) {
        if (stage >= STAGE_FINISHING) return 1.0f;
        if (reportedPercent > 0 && reportedPercent <= 100) {
            return reportedPercent / 100.0f;
        }
        float timeHint = Math.min(0.92f, elapsedSec / 140.0f);
        switch (stage) {
            case STAGE_PREPARING:
                return Math.max(0.06f, Math.min(0.24f, 0.06f + elapsedSec * 0.012f));
            case STAGE_PANEL:
                return Math.max(0.25f, Math.min(0.42f, 0.25f + timeHint * 0.22f));
            case STAGE_FRAME:
                return Math.max(0.44f, Math.min(0.68f, 0.44f + timeHint * 0.30f));
            case STAGE_HOME:
                return Math.max(0.70f, Math.min(0.94f, 0.70f + Math.max(0f, elapsedSec - 35) * 0.0028f));
            default:
                return 0.12f;
        }
    }

    void release() {
        if (!bitmap.isRecycled()) bitmap.recycle();
    }
}
