// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import android.content.Context;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.os.PowerManager;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.file.Files;
import java.util.UUID;

/**
 * On-headset visionOS firmware unpacker & preparer driven by bundled libfwprep.so.
 * Supports both downloaded IPSW members (files/visionos/firmware/) and zero-copy local .ipsw
 * files selected via Android SAF (handed over LocalSocket SCM_RIGHTS to fwprep -local-ipsw).
 */
final class VisionFirmwareInstaller {
    private static final String TAG = "VisionDroidInstall";

    enum Phase { IDLE, RUNNING, DONE, FAILED }

    static final class Status {
        volatile Phase phase = Phase.IDLE;
        volatile long doneWeight;
        volatile long totalWeight = VisionFirmware.installTotalWeight();
        volatile long startedNs;
        volatile String stepLabel = "";
        volatile String error;
    }

    private final Context app;
    private final File homeDir;
    private final Uri localIpswUri;
    private final Status status;
    private volatile Process process;
    private volatile boolean stopped;

    VisionFirmwareInstaller(Context context, File homeDir, Uri localIpswUri, Status status) {
        this.app = context.getApplicationContext();
        this.homeDir = homeDir;
        this.localIpswUri = localIpswUri;
        this.status = status;
    }

    static boolean hasFwprep(Context context) {
        String libs = context.getApplicationInfo().nativeLibraryDir;
        return new File(libs, "libfwprep.so").isFile()
                && new File(libs, "libikernel.so").isFile();
    }

    void stop() {
        stopped = true;
        Process p = process;
        if (p != null) p.destroyForcibly();
    }

    boolean run() {
        status.error = null;
        status.doneWeight = 0;
        status.totalWeight = VisionFirmware.installTotalWeight();
        status.startedNs = System.nanoTime();
        status.stepLabel = "正在启动 fwprep 安装程序...";
        status.phase = Phase.RUNNING;

        homeDir.mkdirs();
        File logsDir = new File(homeDir, "logs");
        logsDir.mkdirs();
        File fwDir = VisionFirmwareDownloader.firmwareDir(homeDir);
        fwDir.mkdirs();
        File rootDir = new File(homeDir, "root");
        File stagingDir = new File(homeDir, "root.new");
        File logFile = new File(logsDir, "fwprep.log");
        String libs = app.getApplicationInfo().nativeLibraryDir;

        File socketPath = localIpswUri == null
                ? null
                : new File(homeDir, "ipsw-" + UUID.randomUUID().toString().substring(0, 12) + ".sock");

        PowerManager.WakeLock wakeLock = null;
        try {
            PowerManager pm = app.getSystemService(PowerManager.class);
            if (pm != null) {
                wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "VisionDroidVR:Fwprep");
                wakeLock.setReferenceCounted(false);
                wakeLock.acquire(2 * 60 * 60 * 1000L);
            }
        } catch (Throwable ignored) {}

        VisionFirmware.FwprepProgress progress = new VisionFirmware.FwprepProgress();
        try (ParcelFileDescriptor pfd = localIpswUri == null
                ? null
                : app.getContentResolver().openFileDescriptor(localIpswUri, "r")) {
            if (localIpswUri != null && pfd == null) {
                throw new IOException("无法打开选中的本地 IPSW 文件");
            }
            if (pfd != null) {
                try {
                    Os.lseek(pfd.getFileDescriptor(), 0, OsConstants.SEEK_SET);
                } catch (ErrnoException e) {
                    throw new IOException("请选择本机存储中可直接定位读取的 .ipsw 文件");
                }
            }

            ProcessBuilder pb = new ProcessBuilder(
                    libs + "/libfwprep.so",
                    "install",
                    "-firmware", fwDir.getPath(),
                    "-root", stagingDir.getPath(),
                    "-ikernel", libs + "/libikernel.so",
                    "-device", VisionFirmware.MODEL)
                    .directory(homeDir)
                    .redirectError(logFile);
            if (pfd != null) {
                pb.command().add("-local-ipsw");
                pb.command().add("-local-ipsw-socket");
                pb.command().add(socketPath.getAbsolutePath());
            }

            Log.i(TAG, "Running fwprep install (local=" + (pfd != null) + ")");
            process = pb.start();
            if (stopped) {
                process.destroyForcibly();
                status.phase = Phase.IDLE;
                return false;
            }
            if (pfd != null) {
                sendFirmwareFd(socketPath, pfd);
            }

            try (BufferedReader reader = new BufferedReader(new InputStreamReader(process.getInputStream()))) {
                for (String line; (line = reader.readLine()) != null; ) {
                    progress.consumeLine(line);
                    status.doneWeight = progress.doneWeight;
                    status.stepLabel = progress.stepLabelZh();
                }
            }

            int exit = process.waitFor();
            if (stopped) {
                status.phase = Phase.IDLE;
                return false;
            }
            if (exit != 0 || !progress.finished) {
                String msg = progress.lastError != null
                        ? progress.lastError
                        : "fwprep 异常退出（code=" + exit + "，详见 fwprep.log）";
                throw new IOException(msg);
            }

            status.stepLabel = "正在部署 Quest 3 GPU 驱动与最终切换...";
            VrStandaloneHost.syncBundledGpuDriver(app, stagingDir);

            if (rootDir.exists() && !deleteTree(rootDir)) {
                throw new IOException("无法清理旧版系统目录: " + rootDir.getPath());
            }
            if (!stagingDir.renameTo(rootDir)) {
                throw new IOException("无法切换到新版系统目录: " + stagingDir.getPath());
            }

            status.doneWeight = status.totalWeight;
            status.stepLabel = "visionOS 部署完成，可立即启动";
            status.phase = Phase.DONE;
            Log.i(TAG, "visionOS firmware installed cleanly into " + rootDir.getPath());
            return true;
        } catch (IOException | InterruptedException | RuntimeException e) {
            if (e instanceof InterruptedException) Thread.currentThread().interrupt();
            Log.e(TAG, "fwprep install failed", e);
            status.error = stopped ? null : ("固件安装失败：" + e.getMessage());
            status.phase = stopped ? Phase.IDLE : Phase.FAILED;
            return false;
        } finally {
            Process p = process;
            if (p != null && p.isAlive()) {
                p.destroyForcibly();
                try { p.waitFor(); } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                }
            }
            process = null;
            if (socketPath != null) socketPath.delete();
            if (localIpswUri != null) {
                new File(fwDir, VisionFirmware.memberBaseName(VisionFirmware.MEMBERS[0]) + ".local").delete();
            }
            if (status.phase != Phase.DONE) {
                deleteTree(stagingDir);
            }
            if (wakeLock != null) {
                try { if (wakeLock.isHeld()) wakeLock.release(); } catch (Throwable ignored) {}
            }
        }
    }

    private void sendFirmwareFd(File path, ParcelFileDescriptor pfd) throws IOException, InterruptedException {
        long deadline = System.nanoTime() + 15_000_000_000L;
        IOException last = null;
        while (!stopped && process != null && process.isAlive() && System.nanoTime() < deadline) {
            try (LocalSocket socket = new LocalSocket()) {
                try {
                    socket.connect(new LocalSocketAddress(path.getAbsolutePath(), LocalSocketAddress.Namespace.FILESYSTEM));
                } catch (IOException e) {
                    last = e;
                    Thread.sleep(50L);
                    continue;
                }
                if (socket.getPeerCredentials().getUid() != android.os.Process.myUid()) {
                    throw new IOException("Unexpected fwprep socket peer UID");
                }
                socket.setFileDescriptorsForSend(new FileDescriptor[]{pfd.getFileDescriptor()});
                socket.getOutputStream().write(1);
                socket.getOutputStream().flush();
                return;
            }
        }
        throw new IOException("无法向 fwprep 传递本地 IPSW 文件句柄", last);
    }

    static boolean deleteTree(File f) {
        if (!f.exists() && !Files.isSymbolicLink(f.toPath())) return true;
        if (f.isDirectory() && !Files.isSymbolicLink(f.toPath())) {
            if (!f.canRead() || !f.canWrite() || !f.canExecute()) {
                f.setReadable(true, true);
                f.setWritable(true, true);
                f.setExecutable(true, true);
            }
            File[] children = f.listFiles();
            if (children != null) {
                for (File child : children) deleteTree(child);
            }
        }
        return f.delete() || !f.exists();
    }
}
