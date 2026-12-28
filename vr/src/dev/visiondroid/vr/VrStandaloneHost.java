// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import android.content.Context;
import android.content.Intent;
import android.os.PowerManager;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;

/**
 * Self-contained on-headset visionOS runtime launcher for Quest 3.
 * When standalone firmware is staged in files/visionos/root (via Setup-Standalone-Quest3.cmd),
 * tapping iDroid VR directly inside Quest 3 boots Turnip gpu-host + ikernel + Wi-Fi/DNS/Battery
 * links without any PC or USB cable. Automatically yields when launched by PC Quest3-Home-Preview.
 */
final class VrStandaloneHost {
    private static final String TAG = "VisionDroidStandalone";
    private static final String GPU_SOCKET = "@dev.visiondroid.vr.gpu";
    private static final long GPU_FLUSH_TIMEOUT_MS = 3200L;

    private final Context app;
    private final File homeDir;
    private final File rootDir;
    private final File scratchDir;
    private final File cacheDir;
    private final File logsDir;

    private volatile boolean running;
    private Thread bootThread;
    private VrHostLinks hostLinks;
    private PowerManager.WakeLock wakeLock;

    VrStandaloneHost(Context context) {
        this.app = context.getApplicationContext();
        this.homeDir = new File(app.getFilesDir(), "visionos");
        this.rootDir = new File(homeDir, "root");
        this.scratchDir = new File(homeDir, "scratch");
        this.cacheDir = new File(homeDir, "gpu-cache");
        this.logsDir = new File(homeDir, "logs");
    }

    static boolean isPcManagedLaunch(Context context, Intent intent) {
        if (intent != null && intent.getBooleanExtra("pc_managed", false)) {
            return true;
        }
        File flag = new File(context.getCacheDir(), "preview-panel");
        if (!flag.isFile()) return false;
        long ageMs = System.currentTimeMillis() - flag.lastModified();
        if (ageMs < 0 || ageMs > 15_000L) return false;
        String text = readFirstLine(flag);
        return text.startsWith("Loading|");
    }

    boolean isStandaloneReady() {
        String libs = app.getApplicationInfo().nativeLibraryDir;
        return new File(rootDir, "sbin/launchd").isFile()
                && new File(libs, "libikernel.so").isFile()
                && new File(libs, "libgpuhost.so").isFile()
                && new File(libs, "libreims_vgpu.so").isFile()
                && new File(libs, "libidroidrelay.so").isFile();
    }

    synchronized void start() {
        if (running) return;
        if (!isStandaloneReady()) {
            Log.i(TAG, "Standalone visionOS rootfs not staged yet; waiting for external/PC display link");
            return;
        }
        running = true;
        acquireWakeLock();
        bootThread = new Thread(this::bootAndWatch, "idroid-standalone-boot");
        bootThread.start();
    }

    synchronized void stop() {
        if (!running) return;
        running = false;
        if (bootThread != null) {
            bootThread.interrupt();
            try { bootThread.join(1500); } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            bootThread = null;
        }
        killAllGuestProcesses();
        if (hostLinks != null) {
            hostLinks.stop();
            hostLinks = null;
        }
        deletePanelFlag();
        clearTestOverrides();
        releaseWakeLock();
        Log.i(TAG, "Standalone visionOS stopped cleanly");
    }

    private void bootAndWatch() {
        try {
            clearTestOverrides();
            writePanelFlag("Loading|preparing|8", true);
            killAllGuestProcesses();

            homeDir.mkdirs();
            scratchDir.mkdirs();
            logsDir.mkdirs();
            File mesaCache = new File(cacheDir, ".cache/mesa");
            File gpuTmp = new File(cacheDir, "tmp");
            File gpuPrecompile = new File(cacheDir, "precompile");
            mesaCache.mkdirs();
            gpuTmp.mkdirs();
            gpuPrecompile.mkdirs();

            // Sync RealitySimulation preferences (1600x1440 taller vertical FOV + ShowCursor=false)
            // across all 5 preference locations so upgrading the APK immediately fixes keyboard clipping
            // and removes the duplicate black gaze reticle without re-running setup-standalone.
            syncRealitySimulationPrefs();

            hostLinks = new VrHostLinks(app, homeDir);
            hostLinks.start();

            String libs = app.getApplicationInfo().nativeLibraryDir;
            File gpuLog = new File(logsDir, "gpu.log");
            File kernelLog = new File(logsDir, "kernel.log");
            gpuLog.delete();
            kernelLog.delete();

            // 1. Start Turnip gpu-host with persistent shader/pipeline cache
            List<String> gpuCmd = new ArrayList<>();
            Collections.addAll(gpuCmd,
                    libs + "/libgpuhost.so",
                    "--mode", "1600x1440",
                    "--env", "IDROID_VULKAN_DRIVER_NAME=libvulkan_freedreno.so",
                    "--env", "M2V_SMALL_FLOOR=1",
                    "--env", "M2V_DIAGNOSTIC_NO_DUAL_SRC=1",
                    "--driver", libs,
                    "--env", "RGFX_TEST_MEMORYLESS_STENCIL=1",
                    "--env", "M2V_TEST_CALAYER_SAMPLE_LOCAL=1",
                    "--env", "M2V_TEST_UNLIT_SAMPLE_LOCAL=1",
                    "--display", libs + "/libidroidrelay.so",
                    GPU_SOCKET);

            ProcessBuilder gpb = new ProcessBuilder(gpuCmd)
                    .directory(cacheDir)
                    .redirectErrorStream(true)
                    .redirectOutput(gpuLog);
            Map<String, String> genv = gpb.environment();
            genv.put("HOME", cacheDir.getPath());
            genv.put("XDG_CACHE_HOME", new File(cacheDir, ".cache").getPath());
            genv.put("MESA_SHADER_CACHE_DIR", mesaCache.getPath());
            genv.put("MESA_SHADER_CACHE_MAX_SIZE", "512M");
            genv.put("TMPDIR", gpuTmp.getPath());
            genv.put("REIMS_VGPU_PRECOMPILE", gpuPrecompile.getPath());
            genv.put("IDROID_COLOR_TEST", "1");
            String calayerMode = readFirstLine(new File(homeDir, "calayer-mode.txt"));
            if (calayerMode.isEmpty()) calayerMode = "frosted_glass";
            genv.put("IDROID_CALAYER_MODE", calayerMode);
            genv.put("IDROID_DIAG_XR_SRGB", "1");
            genv.put("LD_LIBRARY_PATH", libs);

            Log.i(TAG, "Starting standalone Turnip gpu-host (1600x1440, calayer_mode=" + calayerMode + ")...");
            Process gpuProc = gpb.start();

            if (!waitForLogLine(gpuProc, gpuLog, "gpu-host: listening on " + GPU_SOCKET, 15_000L)) {
                Log.e(TAG, "Standalone gpu-host failed to listen (see " + gpuLog.getPath() + ")");
                writePanelFlag("Failed|gpu", true);
                return;
            }
            if (!running) return;
            writePanelFlag("Loading|panel|26", false);

            // 2. Start visionOS ikernel
            List<String> kcmd = new ArrayList<>();
            Collections.addAll(kcmd,
                    libs + "/libikernel.so",
                    "--root", rootDir.getPath(),
                    "--scratch", scratchDir.getPath(),
                    "--panel", "1600x1440@326",
                    "--panel-port", "27194",
                    "--gpu", GPU_SOCKET,
                    "--wifi-socket", hostLinks.wifiSocketFile().getPath(),
                    "--battery-socket", hostLinks.batterySocketFile().getPath(),
                    "--only", "wakeboardd,SurfBoard,backboardd",
                    "--system-env", "CA_DISABLE_PRECOMPILED_PIPELINES=1",
                    "--system-env", "CA_DISABLE_COMPRESSED_CG_IMAGES=1",
                    "--system-env", "RB_DISABLE_GPU=1",
                    "--system-env", "CA_DISABLE_COMPUTE_BLUR=1",
                    "--system-env", "CA_DISABLE_BACKDROP_COMPUTE=1",
                    "--system-env", "CA_DISABLE_COMPUTE_COPY_BASE_MIP=1",
                    "--system-env", "CA_DISABLE_COMPUTE_DOWNSAMPLE_BLUR=1",
                    "--poke", "1000b87a0:f9400400=f9400000",
                    "--poke", "1000b87ac:d61f085f=1400685f",
                    "--poke", "1000b87bc:f9400400=f9400000",
                    "--poke", "1000b87c8:d61f087f=14006858",
                    "--poke", "100080c68:5281fb68=528eea08",
                    "--poke", "100080c6c:72a7e928=72a7eac8",
                    "--poke", "1816bb84c=52800028",
                    "--poke", "181739358=52800008",
                    "--poke", "181739664=52800000",
                    // True 6DoF head pose bridge: route RSSimulatedHeadset getPose/hmdPose to
                    // ikernel's cross-process shared XR pose page at 0x0000000fffff0000.
                    "--poke", "25f251dbc:d00b4568=d2bfffe2",
                    "--poke", "25f251dc0:b98d8108=f2c001e2",
                    "--poke", "25f251dc4:8b080262=d503201f",
                    "--poke", "25f252a80:b00b4568=d2bfffe8",
                    "--poke", "25f252a84:b98d8108=f2c001e8",
                    "--poke", "25f252a88:8b080008=d503201f",
                    // True 3D gaze hover bridge: route RSSimulatedHeadset getEyePose:forEye: (eye==2)
                    // to ikernel's shared XR gaze pose at 0x0000000fffff0020 so hand/controller rays
                    // drive native visionOS 3D hover highlights (icons, keyboard keys, window bars).
                    "--poke", "25f251f74:d00b4568=f100087f",
                    "--poke", "25f251f78:b98d6d08=54000341",
                    "--poke", "25f251f7c:8b080008=d2800408",
                    "--poke", "25f251f80:39400108=f2bfffe8",
                    "--poke", "25f251f84:7100051f=f2c001e8",
                    "--poke", "25f251f88:540002c1=ad400500",
                    "--poke", "25f251f8c:f100087f=ad000660",
                    "--poke", "25f251f90:54000281=1400000f",
                    "/sbin/launchd");

            ProcessBuilder kpb = new ProcessBuilder(kcmd)
                    .directory(homeDir)
                    .redirectErrorStream(true)
                    .redirectOutput(kernelLog);
            Log.i(TAG, "Starting standalone visionOS ikernel...");
            Process kernelProc = kpb.start();

            long startMs = SystemClock.uptimeMillis();
            while (running) {
                if (!kernelProc.isAlive()) {
                    Log.w(TAG, "Standalone ikernel exited with code " + kernelProc.exitValue());
                    if (running) writePanelFlag("Failed|kernel", true);
                    break;
                }
                if (!gpuProc.isAlive()) {
                    Log.w(TAG, "Standalone gpu-host exited with code " + gpuProc.exitValue());
                    if (running) writePanelFlag("Failed|gpu", true);
                    break;
                }
                File flagFile = new File(app.getCacheDir(), "preview-panel");
                if (!readFirstLine(flagFile).startsWith("Active")) {
                    long sec = (SystemClock.uptimeMillis() - startMs) / 1000L;
                    if (sec < 30) {
                        int pct = (int) Math.min(58, 28 + sec);
                        writePanelFlag("Loading|panel|" + pct, false);
                    } else {
                        int pct = (int) Math.min(94, 58 + (sec - 30) * 36 / 60);
                        writePanelFlag("Loading|home|" + pct, false);
                    }
                }
                try {
                    Thread.sleep(1500);
                } catch (InterruptedException ignored) {
                    break;
                }
            }
        } catch (Throwable t) {
            Log.e(TAG, "Standalone boot failed", t);
            if (running) writePanelFlag("Failed|exception", true);
        }
    }

    private boolean waitForLogLine(Process proc, File logFile, String needle, long timeoutMs) {
        long deadline = SystemClock.uptimeMillis() + timeoutMs;
        while (running && SystemClock.uptimeMillis() < deadline) {
            if (fileContains(logFile, needle)) return true;
            if (!proc.isAlive()) return fileContains(logFile, needle);
            try { Thread.sleep(100); } catch (InterruptedException ignored) { return false; }
        }
        return fileContains(logFile, needle);
    }

    private static boolean fileContains(File file, String needle) {
        if (!file.isFile() || file.length() == 0) return false;
        try (RandomAccessFile raf = new RandomAccessFile(file, "r")) {
            int len = (int) Math.min(raf.length(), 65536);
            byte[] data = new byte[len];
            raf.readFully(data);
            return new String(data, StandardCharsets.UTF_8).contains(needle);
        } catch (IOException ignored) {
            return false;
        }
    }

    /**
     * Kills all guest processes belonging to this app UID: terminates ikernel/relay/compiler first,
     * then sends SIGTERM to libgpuhost.so and waits up to 3.2s so persistent shader caches flush.
     */
    private static void killAllGuestProcesses() {
        File[] entries = new File("/proc").listFiles();
        if (entries == null) return;
        int self = android.os.Process.myPid();
        int uid = android.os.Process.myUid();
        List<Integer> gpuHosts = new ArrayList<>();
        for (File e : entries) {
            int pid;
            try { pid = Integer.parseInt(e.getName()); } catch (NumberFormatException ignored) { continue; }
            if (pid == self) continue;
            try {
                if (Os.stat(e.getPath()).st_uid != uid) continue;
                String exe = Os.readlink("/proc/" + pid + "/exe");
                if (exe.endsWith(" (deleted)")) exe = exe.substring(0, exe.length() - 10);
                if (exe.endsWith("/libikernel.so")
                        || exe.endsWith("/libidroidrelay.so")
                        || exe.endsWith("/libreims_vgpu_compile.so")) {
                    android.os.Process.killProcess(pid);
                } else if (exe.endsWith("/libgpuhost.so")) {
                    gpuHosts.add(pid);
                }
            } catch (ErrnoException ignored) {}
        }
        for (int pid : gpuHosts) {
            try { Os.kill(pid, OsConstants.SIGTERM); } catch (ErrnoException ignored) {}
        }
        long deadline = SystemClock.uptimeMillis() + GPU_FLUSH_TIMEOUT_MS;
        for (int pid : gpuHosts) {
            while (new File("/proc/" + pid).exists() && SystemClock.uptimeMillis() < deadline) {
                try { Thread.sleep(50); } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            if (new File("/proc/" + pid).exists()) {
                android.os.Process.killProcess(pid);
            }
        }
    }

    private void syncRealitySimulationPrefs() {
        final String xml =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                + "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                + "<plist version=\"1.0\">\n"
                + "<dict>\n"
                + "\t<key>DepthPixelFormat</key>\n"
                + "\t<string>MTLPixelFormatDepth32Float_Stencil8</string>\n"
                + "\t<key>DisplayRevealValidHeadPoseTimeout</key>\n"
                + "\t<integer>0</integer>\n"
                + "\t<key>EnableEnvironmentProbes</key>\n"
                + "\t<false/>\n"
                + "\t<key>EnableHardwarePassthroughTinting</key>\n"
                + "\t<false/>\n"
                + "\t<key>EnableLiteBodyTracking</key>\n"
                + "\t<false/>\n"
                + "\t<key>InitialBootUserActiveDelay</key>\n"
                + "\t<integer>0</integer>\n"
                + "\t<key>OverrideColorPixelFormat</key>\n"
                + "\t<string>MTLPixelFormatBGRA8Unorm_sRGB</string>\n"
                + "\t<key>PassthroughEffectsDisabled</key>\n"
                + "\t<true/>\n"
                + "\t<key>PassthroughProviderEnabled</key>\n"
                + "\t<false/>\n"
                + "\t<key>SeparateDepthStencil</key>\n"
                + "\t<false/>\n"
                + "\t<key>ShowCursor</key>\n"
                + "\t<false/>\n"
                + "\t<key>SimulateOnHeadRevealNextBoot</key>\n"
                + "\t<true/>\n"
                + "\t<key>SimulatedHeadset</key>\n"
                + "\t<true/>\n"
                + "\t<key>SuppressLogoOnNextBoot</key>\n"
                + "\t<true/>\n"
                + "\t<key>VRREnabled</key>\n"
                + "\t<false/>\n"
                + "\t<key>VirtualDisplayHeight</key>\n"
                + "\t<integer>1440</integer>\n"
                + "\t<key>VirtualDisplayPointScale</key>\n"
                + "\t<integer>2</integer>\n"
                + "\t<key>VirtualDisplayRefreshRate</key>\n"
                + "\t<integer>60</integer>\n"
                + "\t<key>VirtualDisplayWidth</key>\n"
                + "\t<integer>1600</integer>\n"
                + "</dict>\n"
                + "</plist>\n";
        final byte[] bytes = xml.getBytes(StandardCharsets.UTF_8);
        final String[] relPaths = {
                "private/var/Managed Preferences/mobile/com.apple.RealitySimulation.plist",
                "private/var/mobile/Library/Preferences/com.apple.RealitySimulation.plist",
                "private/var/root/Library/Preferences/com.apple.RealitySimulation.plist",
                "private/var/preferences/com.apple.RealitySimulation.plist",
                "Library/Preferences/com.apple.RealitySimulation.plist",
        };
        for (String rel : relPaths) {
            File dst = new File(rootDir, rel);
            File parent = dst.getParentFile();
            if (parent != null) parent.mkdirs();
            File tmp = new File(parent, "com.apple.RealitySimulation.plist.tmp");
            try (FileOutputStream fos = new FileOutputStream(tmp)) {
                fos.write(bytes);
                fos.flush();
                if (!tmp.renameTo(dst)) {
                    dst.delete();
                    tmp.renameTo(dst);
                }
            } catch (IOException e) {
                tmp.delete();
                Log.w(TAG, "Could not sync " + rel + ": " + e.getMessage());
            }
        }
    }

    private void writePanelFlag(String content, boolean allowOverrideActive) {
        File dst = new File(app.getCacheDir(), "preview-panel");
        if (!allowOverrideActive && readFirstLine(dst).startsWith("Active")) return;
        File tmp = new File(app.getCacheDir(), "preview-panel.tmp");
        try (FileOutputStream fos = new FileOutputStream(tmp)) {
            fos.write((content + "\n").getBytes(StandardCharsets.UTF_8));
            fos.flush();
            tmp.renameTo(dst);
        } catch (IOException ignored) {
            tmp.delete();
        }
    }

    private void deletePanelFlag() {
        new File(app.getCacheDir(), "preview-panel").delete();
        new File(app.getCacheDir(), "preview-panel.tmp").delete();
    }

    private void clearTestOverrides() {
        File cache = app.getCacheDir();
        new File(cache, "test-head-pose.txt").delete();
        new File(cache, "test-gaze-pose.txt").delete();
        new File(cache, "capture-quad").delete();
    }

    private static String readFirstLine(File f) {
        if (!f.isFile()) return "";
        try (RandomAccessFile raf = new RandomAccessFile(f, "r")) {
            int len = (int) Math.min(raf.length(), 256);
            byte[] b = new byte[len];
            raf.readFully(b);
            String s = new String(b, StandardCharsets.UTF_8);
            int nl = s.indexOf('\n');
            return (nl >= 0 ? s.substring(0, nl) : s).trim();
        } catch (IOException ignored) {
            return "";
        }
    }

    private void acquireWakeLock() {
        try {
            PowerManager pm = app.getSystemService(PowerManager.class);
            if (pm != null) {
                wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "VisionDroidVR:GuestOS");
                wakeLock.setReferenceCounted(false);
                wakeLock.acquire(4 * 60 * 60 * 1000L);
            }
        } catch (Throwable ignored) {}
    }

    private void releaseWakeLock() {
        if (wakeLock != null) {
            try { if (wakeLock.isHeld()) wakeLock.release(); } catch (Throwable ignored) {}
            wakeLock = null;
        }
    }
}
