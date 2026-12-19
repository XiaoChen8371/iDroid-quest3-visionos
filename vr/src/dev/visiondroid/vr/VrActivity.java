// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;

/**
 * Immersive OpenXR + Vulkan VR entry point for Quest 3.
 * Launches directly in Horizon OS VR mode (com.oculus.intent.category.VR), enables
 * Passthrough, and composites frames received over @idroid-display onto a floating 3D quad.
 */
public final class VrActivity extends Activity {
    private static final String TAG = "VisionDroidVR";

    static {
        System.loadLibrary("openxr_loader");
        System.loadLibrary("vrhost");
    }

    private static native void nativeStart(Activity activity);
    private static native void nativeStop();

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Log.i(TAG, "VrActivity onCreate");
        nativeStart(this);
    }

    @Override
    protected void onDestroy() {
        Log.i(TAG, "VrActivity onDestroy");
        nativeStop();
        super.onDestroy();
    }
}
