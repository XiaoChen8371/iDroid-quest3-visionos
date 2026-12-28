// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.zip.CRC32;
import java.util.zip.Inflater;
import java.util.zip.InflaterInputStream;

/**
 * Resumable, multi-connection HTTP Range downloader for visionOS 27.2.1 (24N124) IPSW members.
 * Fetches only DeviceTree.n301ap.im4p (47 KB) and 141-17569-169.dmg.aea (~11.50 GiB) from
 * Apple's CDN (or a custom IPSW URL), writing 32 MB resumable chunks into files/visionos/firmware/
 * and verifying ZIP CRC32 before finalizing each member.
 */
final class VisionFirmwareDownloader {
    private static final String TAG = "VisionDroidDownload";
    private static final int PARALLEL_CONNECTIONS = 4;
    private static final int CONNECT_TIMEOUT_MS = 20_000;
    private static final int READ_TIMEOUT_MS = 30_000;

    enum Phase { IDLE, CONNECTING, DOWNLOADING, WAITING, VERIFYING, PAUSED, DONE, FAILED }

    static final class Status {
        volatile Phase phase = Phase.IDLE;
        volatile long done;
        volatile long total = VisionFirmware.downloadTotalBytes();
        volatile double speedBytesPerSec;
        volatile int retryInSec;
        volatile String detail = "";
        volatile String error;
        volatile boolean noSpace;
    }

    private final File firmwareDir;
    private final String ipswUrl;
    private final Status status;
    private final Set<HttpURLConnection> openConnections = Collections.synchronizedSet(new HashSet<>());
    private volatile boolean stopped;
    private String etag;
    private long lastSpeedSampleNs;
    private long lastSpeedBytes;

    VisionFirmwareDownloader(File homeDir, String ipswUrl, Status status) {
        this.firmwareDir = new File(homeDir, "firmware");
        this.ipswUrl = (ipswUrl != null && !ipswUrl.trim().isEmpty())
                ? ipswUrl.trim()
                : VisionFirmware.DEFAULT_IPSW_URL;
        this.status = status;
    }

    static File firmwareDir(File homeDir) {
        return new File(homeDir, "firmware");
    }

    static File memberFile(File homeDir, String member) {
        return new File(firmwareDir(homeDir), VisionFirmware.memberBaseName(member));
    }

    static File partFile(File homeDir, String member) {
        return new File(memberFile(homeDir, member).getPath() + ".part");
    }

    static File chunksFile(File homeDir, String member) {
        return new File(memberFile(homeDir, member).getPath() + ".part.chunks");
    }

    static boolean isDownloaded(File homeDir) {
        for (String m : VisionFirmware.MEMBERS) {
            if (!memberFile(homeDir, m).isFile()) return false;
        }
        return true;
    }

    static long downloadedBytes(File homeDir) {
        long n = 0;
        for (String m : VisionFirmware.MEMBERS) {
            long size = VisionFirmware.memberCompressedSize(m);
            if (memberFile(homeDir, m).isFile()) {
                n += size;
            } else {
                n += VisionFirmware.sumBytes(readChunksGot(homeDir, m, size));
            }
        }
        return n;
    }

    static void clearDownloads(File homeDir) {
        for (String m : VisionFirmware.MEMBERS) {
            File f = memberFile(homeDir, m);
            File p = partFile(homeDir, m);
            File c = chunksFile(homeDir, m);
            f.delete();
            p.delete();
            new File(p.getPath() + ".inflated").delete();
            c.delete();
            new File(c.getPath() + ".new").delete();
        }
    }

    private static long[] readChunksGot(File homeDir, String member, long size) {
        File part = partFile(homeDir, member);
        File list = chunksFile(homeDir, member);
        if (!part.isFile()) return new long[VisionFirmware.chunkCount(size)];
        String text = null;
        if (list.isFile()) {
            try {
                text = new String(readSmallFile(list), StandardCharsets.US_ASCII);
            } catch (IOException ignored) {}
        }
        return VisionFirmware.parseChunkLedger(text, size, part.length());
    }

    void stop() {
        stopped = true;
        HttpURLConnection[] snapshot;
        synchronized (openConnections) {
            snapshot = openConnections.toArray(new HttpURLConnection[0]);
        }
        for (HttpURLConnection c : snapshot) {
            try { c.disconnect(); } catch (Throwable ignored) {}
        }
    }

    private static final class Stopped extends IOException {}
    private static final class Fatal extends IOException {
        final boolean noSpace;
        Fatal(String msg, boolean noSpace) {
            super(msg);
            this.noSpace = noSpace;
        }
    }

    boolean run() {
        status.error = null;
        status.noSpace = false;
        status.speedBytesPerSec = 0;
        status.total = VisionFirmware.downloadTotalBytes();
        status.done = downloadedBytes(firmwareDir.getParentFile());

        int retryWaitSec = 2;
        while (!stopped) {
            status.phase = Phase.CONNECTING;
            status.detail = "正在连接服务器读取 IPSW 目录...";
            status.done = downloadedBytes(firmwareDir.getParentFile());
            try {
                if (!firmwareDir.isDirectory() && !firmwareDir.mkdirs()) {
                    throw new Fatal("无法创建固件缓存目录: " + firmwareDir.getPath(), false);
                }
                List<VisionFirmware.ZipMember> plan = fetchPlan();
                for (VisionFirmware.ZipMember m : plan) {
                    if (stopped) throw new Stopped();
                    if (memberFile(firmwareDir.getParentFile(), m.name).isFile()) continue;
                    fetchMember(m);
                    retryWaitSec = 2;
                }
                status.done = status.total;
                status.speedBytesPerSec = 0;
                status.detail = "固件下载与校验完成";
                status.phase = Phase.DONE;
                return true;
            } catch (Stopped s) {
                status.speedBytesPerSec = 0;
                status.detail = "已暂停下载（支持断点续传）";
                status.phase = Phase.PAUSED;
                return false;
            } catch (Fatal f) {
                Log.e(TAG, "Fatal firmware download error: " + f.getMessage(), f);
                status.speedBytesPerSec = 0;
                status.error = f.getMessage();
                status.noSpace = f.noSpace;
                status.phase = Phase.FAILED;
                return false;
            } catch (IOException e) {
                if (stopped) {
                    status.speedBytesPerSec = 0;
                    status.phase = Phase.PAUSED;
                    return false;
                }
                String msg = String.valueOf(e.getMessage());
                if (msg.contains("ENOSPC") || msg.contains("No space left")) {
                    status.speedBytesPerSec = 0;
                    status.error = "设备剩余存储空间不足，请清理空间后重试。";
                    status.noSpace = true;
                    status.phase = Phase.FAILED;
                    return false;
                }
                Log.w(TAG, "Transient download error (" + msg + "), retrying in " + retryWaitSec + "s");
                status.speedBytesPerSec = 0;
                status.phase = Phase.WAITING;
                for (int s = retryWaitSec; s > 0 && !stopped; s--) {
                    status.retryInSec = s;
                    status.detail = "网络中断，将在 " + s + " 秒后自动断点续传...";
                    try { Thread.sleep(1000L); } catch (InterruptedException ie) {
                        Thread.currentThread().interrupt();
                        stop();
                    }
                }
                retryWaitSec = Math.min(retryWaitSec * 2, 30);
            }
        }
        status.phase = Phase.PAUSED;
        return false;
    }

    private List<VisionFirmware.ZipMember> fetchPlan() throws IOException {
        etag = null;
        long totalSize = queryRemoteLength();
        long tailStart = Math.max(0L, totalSize - 65536L);
        byte[] tail = getRange(tailStart, (int) (totalSize - tailStart));
        VisionFirmware.CentralDirLocation loc;
        try {
            loc = VisionFirmware.locateCentralDir(tail);
            if (loc.zip64EndOffset >= 0) {
                byte[] z64 = getRange(loc.zip64EndOffset, 56);
                loc = VisionFirmware.parseZip64End(z64);
            }
        } catch (IllegalArgumentException e) {
            throw new Fatal(e.getMessage(), false);
        }
        if (loc.size <= 0 || loc.size > (16L << 20)) {
            throw new Fatal("IPSW 中央目录大小异常: " + loc.size, false);
        }
        byte[] cd = getRange(loc.offset, (int) loc.size);
        List<VisionFirmware.ZipMember> members;
        try {
            members = VisionFirmware.parseRequiredMembers(cd);
        } catch (IllegalArgumentException e) {
            throw new Fatal(e.getMessage(), false);
        }
        for (VisionFirmware.ZipMember m : members) {
            byte[] lh = getRange(m.localHeaderOffset, 30);
            try {
                m.dataOffset = VisionFirmware.parseLocalDataOffset(m.localHeaderOffset, lh);
            } catch (IllegalArgumentException e) {
                throw new Fatal(e.getMessage(), false);
            }
        }
        return members;
    }

    private long queryRemoteLength() throws IOException {
        HttpURLConnection conn = (HttpURLConnection) new URL(ipswUrl).openConnection();
        conn.setRequestMethod("HEAD");
        conn.setConnectTimeout(CONNECT_TIMEOUT_MS);
        conn.setReadTimeout(READ_TIMEOUT_MS);
        conn.setRequestProperty("User-Agent", "iDroid-Quest3/0.11");
        openConnections.add(conn);
        try {
            int code = conn.getResponseCode();
            if (code >= 400 && code < 500) {
                throw new Fatal("固件链接不可访问 (HTTP " + code + ")", false);
            }
            long len = conn.getContentLengthLong();
            if (len > 0) return len;
            return VisionFirmware.IPSW_SIZE;
        } finally {
            openConnections.remove(conn);
            conn.disconnect();
        }
    }

    private void fetchMember(VisionFirmware.ZipMember m) throws IOException {
        File home = firmwareDir.getParentFile();
        File dest = memberFile(home, m.name);
        File part = partFile(home, m.name);
        File ledger = chunksFile(home, m.name);
        long size = m.compressedSize;
        long[] got = readChunksGot(home, m.name, size);
        int chunks = got.length;

        // Pre-allocate or validate part file length.
        try (RandomAccessFile raf = new RandomAccessFile(part, "rw")) {
            if (raf.length() > size) {
                raf.setLength(0);
                got = new long[chunks];
                ledger.delete();
            }
        }

        status.phase = Phase.DOWNLOADING;
        status.detail = "正在下载 " + VisionFirmware.memberBaseName(m.name);
        lastSpeedSampleNs = System.nanoTime();
        lastSpeedBytes = status.done;

        final Object ledgerLock = new Object();
        final AtomicInteger nextChunk = new AtomicInteger(0);
        final AtomicReference<Throwable> failure = new AtomicReference<>();
        int workerCount = Math.min(PARALLEL_CONNECTIONS, Math.max(1, chunks));
        Thread[] workers = new Thread[workerCount];
        final long[] gotRef = got;

        for (int w = 0; w < workerCount; w++) {
            workers[w] = new Thread(() -> {
                byte[] buf = new byte[128 * 1024];
                try (RandomAccessFile raf = new RandomAccessFile(part, "rw")) {
                    while (!stopped && failure.get() == null) {
                        int idx = nextChunk.getAndIncrement();
                        if (idx >= chunks) break;
                        long cSize = VisionFirmware.chunkSize(size, idx);
                        long have;
                        synchronized (ledgerLock) {
                            have = gotRef[idx];
                        }
                        if (have >= cSize) continue;
                        long fileStart = (long) idx * VisionFirmware.CHUNK_SIZE + have;
                        long remoteStart = m.dataOffset + fileStart;
                        long remoteEnd = m.dataOffset + (long) idx * VisionFirmware.CHUNK_SIZE + cSize - 1L;
                        HttpURLConnection conn = openRange(remoteStart, remoteEnd);
                        long writtenSinceFlush = 0;
                        try (InputStream in = conn.getInputStream()) {
                            raf.seek(fileStart);
                            while (have < cSize) {
                                if (stopped || failure.get() != null) return;
                                int want = (int) Math.min(buf.length, cSize - have);
                                int n = in.read(buf, 0, want);
                                if (n < 0) throw new EOFException("Range stream closed early");
                                if (n == 0) continue;
                                raf.write(buf, 0, n);
                                have += n;
                                writtenSinceFlush += n;
                                recordProgress(n);
                                if (writtenSinceFlush >= (4L << 20)) {
                                    synchronized (ledgerLock) {
                                        gotRef[idx] = have;
                                        writeLedger(ledger, gotRef, size);
                                    }
                                    writtenSinceFlush = 0;
                                }
                            }
                        } finally {
                            openConnections.remove(conn);
                            conn.disconnect();
                        }
                        synchronized (ledgerLock) {
                            gotRef[idx] = have;
                            writeLedger(ledger, gotRef, size);
                        }
                    }
                } catch (Throwable t) {
                    failure.compareAndSet(null, t);
                    if (t instanceof Fatal) stop();
                }
            }, "visionos-dl-" + w);
            workers[w].start();
        }

        for (Thread t : workers) {
            try {
                t.join();
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                stop();
            }
        }
        if (stopped) throw new Stopped();
        Throwable err = failure.get();
        if (err != null) {
            if (err instanceof IOException) throw (IOException) err;
            throw new IOException("下载线程异常: " + err.getMessage(), err);
        }

        // Verify CRC32 (and inflate if deflated like DeviceTree.n301ap.im4p).
        status.phase = Phase.VERIFYING;
        status.speedBytesPerSec = 0;
        status.detail = "正在校验 " + VisionFirmware.memberBaseName(m.name) + " (CRC32)...";
        if (m.method == 8) {
            File inflated = new File(part.getPath() + ".inflated");
            inflated.delete();
            long crc = inflateAndCrc(part, inflated, m.uncompressedSize);
            if (crc != m.crc) {
                part.delete();
                ledger.delete();
                inflated.delete();
                throw new IOException(m.name + " CRC32 校验失败，将重新下载");
            }
            dest.delete();
            if (!inflated.renameTo(dest)) {
                throw new IOException("无法写入 " + dest.getName());
            }
            part.delete();
            ledger.delete();
        } else {
            long crc = computeCrc(part);
            if (crc != m.crc) {
                part.delete();
                ledger.delete();
                throw new IOException(m.name + " CRC32 校验失败，将重新下载");
            }
            dest.delete();
            if (!part.renameTo(dest)) {
                throw new IOException("无法重命名 " + dest.getName());
            }
            ledger.delete();
        }
    }

    private synchronized void recordProgress(int delta) {
        status.done += delta;
        long now = System.nanoTime();
        long dt = now - lastSpeedSampleNs;
        if (dt >= 500_000_000L) {
            double instant = (status.done - lastSpeedBytes) * 1e9 / dt;
            status.speedBytesPerSec = status.speedBytesPerSec <= 0
                    ? instant
                    : (status.speedBytesPerSec * 0.65 + instant * 0.35);
            lastSpeedSampleNs = now;
            lastSpeedBytes = status.done;
        }
    }

    private static void writeLedger(File ledger, long[] got, long totalSize) throws IOException {
        StringBuilder sb = new StringBuilder(got.length * 14);
        for (int i = 0; i < got.length; i++) {
            if (got[i] <= 0) continue;
            long max = VisionFirmware.chunkSize(totalSize, i);
            if (got[i] >= max) {
                sb.append(i).append('\n');
            } else {
                sb.append(i).append('+').append(got[i]).append('\n');
            }
        }
        File tmp = new File(ledger.getPath() + ".new");
        try (FileOutputStream fos = new FileOutputStream(tmp)) {
            fos.write(sb.toString().getBytes(StandardCharsets.US_ASCII));
            fos.flush();
        }
        if (!tmp.renameTo(ledger)) {
            ledger.delete();
            tmp.renameTo(ledger);
        }
    }

    private byte[] getRange(long start, int length) throws IOException {
        HttpURLConnection conn = openRange(start, start + length - 1L);
        try (InputStream in = conn.getInputStream()) {
            ByteArrayOutputStream out = new ByteArrayOutputStream(length);
            byte[] buf = new byte[16384];
            while (out.size() < length) {
                if (stopped) throw new Stopped();
                int n = in.read(buf, 0, Math.min(buf.length, length - out.size()));
                if (n < 0) break;
                out.write(buf, 0, n);
            }
            if (out.size() != length) {
                throw new EOFException("Short HTTP Range read: " + out.size() + "/" + length);
            }
            return out.toByteArray();
        } finally {
            openConnections.remove(conn);
            conn.disconnect();
        }
    }

    private HttpURLConnection openRange(long start, long end) throws IOException {
        if (stopped) throw new Stopped();
        HttpURLConnection conn = (HttpURLConnection) new URL(ipswUrl).openConnection();
        conn.setConnectTimeout(CONNECT_TIMEOUT_MS);
        conn.setReadTimeout(READ_TIMEOUT_MS);
        conn.setRequestProperty("User-Agent", "iDroid-Quest3/0.11");
        conn.setRequestProperty("Range", "bytes=" + start + "-" + end);
        if (etag != null) conn.setRequestProperty("If-Range", etag);
        openConnections.add(conn);
        int code = conn.getResponseCode();
        if (code != 206) {
            openConnections.remove(conn);
            conn.disconnect();
            if (code == 200) {
                throw new Fatal("服务器不支持断点续传 (HTTP Range 206)", false);
            }
            if (code >= 400 && code < 500 && code != 408 && code != 429) {
                throw new Fatal("服务器拒绝请求 (HTTP " + code + ")", false);
            }
            throw new IOException("HTTP " + code);
        }
        String respEtag = conn.getHeaderField("ETag");
        if (etag == null && respEtag != null && !respEtag.startsWith("W/")) {
            etag = respEtag;
        }
        return conn;
    }

    private long computeCrc(File file) throws IOException {
        CRC32 crc = new CRC32();
        byte[] buf = new byte[256 * 1024];
        try (FileInputStream in = new FileInputStream(file)) {
            for (int n; (n = in.read(buf)) > 0; ) {
                if (stopped) throw new Stopped();
                crc.update(buf, 0, n);
            }
        }
        return crc.getValue();
    }

    private long inflateAndCrc(File src, File dst, long expectedSize) throws IOException {
        CRC32 crc = new CRC32();
        long written = 0;
        byte[] buf = new byte[65536];
        Inflater inflater = new Inflater(true);
        try (InputStream raw = new FileInputStream(src);
             InflaterInputStream in = new InflaterInputStream(raw, inflater, 65536);
             FileOutputStream out = new FileOutputStream(dst)) {
            for (int n; (n = in.read(buf)) > 0; ) {
                if (stopped) throw new Stopped();
                out.write(buf, 0, n);
                crc.update(buf, 0, n);
                written += n;
            }
        } finally {
            inflater.end();
        }
        if (written != expectedSize) {
            throw new IOException("解压大小不匹配: " + written + "/" + expectedSize);
        }
        return crc.getValue();
    }

    private static byte[] readSmallFile(File f) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream((int) Math.min(f.length(), 1 << 20));
        byte[] buf = new byte[8192];
        try (FileInputStream in = new FileInputStream(f)) {
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
        }
        return out.toByteArray();
    }
}
