// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.Log;

/**
 * Immersive OpenXR + Vulkan VR entry point for Quest 3.
 * Launches directly in Horizon OS VR mode (com.oculus.intent.category.VR), enables
 * Color Passthrough, displays the minimalist iDroid boot logo + loading bar while
 * visionOS initializes, and composites frames received over @idroid-display onto a
 * floating 3D quad with Right Touch controller and bare-hand tracking support.
 */
public final class VrActivity extends Activity {
    private static final String TAG = "VisionDroidVR";
    static final String EXTRA_FORCE_DISPLAY_LINK = "force_display_link";

    static {
        System.loadLibrary("openxr_loader");
        System.loadLibrary("vrhost");
    }

    private static native void nativeStart(Activity activity, byte[] initialSplash, byte[] dotPixels);
    private static native void nativeUpdateSplash(byte[] splashPixels);
    private static native void nativeQueryBootState(int[] outState);
    private static native void nativeStop();

    private volatile boolean splashRunning;
    private Thread splashThread;
    private final VrAudioLink audioLink = new VrAudioLink();
    private VrStandaloneHost standaloneHost;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Log.i(TAG, "VrActivity onCreate");

        standaloneHost = new VrStandaloneHost(this);
        boolean pcManaged = VrStandaloneHost.isPcManagedLaunch(this, getIntent());
        boolean forceDisplayLink = getIntent() != null
                && getIntent().getBooleanExtra(EXTRA_FORCE_DISPLAY_LINK, false);
        if (!pcManaged && !forceDisplayLink && !standaloneHost.isStandaloneReady()) {
            Log.i(TAG, "Standalone visionOS rootfs not installed yet; opening on-headset SetupActivity");
            startActivity(new Intent(this, SetupActivity.class));
            finish();
            return;
        }
        if (!pcManaged && !forceDisplayLink && standaloneHost.isStandaloneReady()) {
            Log.i(TAG, "Launching visionOS in standalone on-headset mode");
            standaloneHost.start();
        } else {
            Log.i(TAG, "Display-link mode (pcManaged=" + pcManaged
                    + ", forceDisplayLink=" + forceDisplayLink
                    + ", standaloneReady=" + standaloneHost.isStandaloneReady() + ")");
        }

        BootSplash initial = new BootSplash();
        byte[] firstFrame = initial.render(0f, BootSplash.STAGE_PREPARING, 0, 0);
        byte[] dotPixels = BootSplash.pointerDotPixels();
        initial.release();

        nativeStart(this, firstFrame, dotPixels);
        audioLink.start();
        startSplashLoop();
    }

    private void startSplashLoop() {
        splashRunning = true;
        splashThread = new Thread(() -> {
            BootSplash splash = new BootSplash();
            int[] state = new int[6];
            int lastStage = -1;
            long animOriginMs = SystemClock.uptimeMillis();
            try {
                while (splashRunning) {
                    nativeQueryBootState(state);
                    if (state[5] != 0) {
                        runOnUiThread(this::finishAndRemoveTask);
                        return;
                    }
                    int stage = state[0];
                    int reportedPercent = state[1];
                    int elapsedSec = state[2];
                    int animElapsedMs = state[3];
                    boolean needSplash = state[4] != 0;

                    if (!needSplash) {
                        lastStage = stage;
                        SystemClock.sleep(250);
                        continue;
                    }

                    if (lastStage == BootSplash.STAGE_ACTIVE && stage != BootSplash.STAGE_ACTIVE) {
                        animOriginMs = SystemClock.uptimeMillis();
                    }
                    lastStage = stage;

                    float animSec = animElapsedMs >= 0
                            ? animElapsedMs / 1000.0f
                            : (SystemClock.uptimeMillis() - animOriginMs) / 1000.0f;
                    byte[] rgba = splash.render(animSec, stage, reportedPercent, elapsedSec);
                    nativeUpdateSplash(rgba);

                    SystemClock.sleep(animSec < 0.6f ? 33L : 66L);
                }
            } finally {
                splash.release();
            }
        }, "idroid-boot-splash");
        splashThread.start();
    }

    @Override
    public void onBackPressed() {
        finishAndRemoveTask();
    }

    @Override
    protected void onDestroy() {
        Log.i(TAG, "VrActivity onDestroy");
        audioLink.stop();
        if (standaloneHost != null) {
            standaloneHost.stop();
            standaloneHost = null;
        }
        splashRunning = false;
        if (splashThread != null) {
            try {
                splashThread.join(1000);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            splashThread = null;
            nativeStop();
        }
        super.onDestroy();
    }
}
