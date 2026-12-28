// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

/**
 * Pure-Java firmware catalog, ZIP64 central-directory parser, resumable chunk ledger parser,
 * and fwprep stdout protocol helpers for on-headset visionOS 27.2.1 (24N124) deployment.
 */
final class VisionFirmware {
    static final String MODEL = "RealityDevice14,1";
    static final String SYSTEM_LABEL = "visionOS 27.2.1 (24N124)";
    static final String DEFAULT_IPSW_URL =
            "https://updates.cdn-apple.com/2026FallFCS/6dde6100-c105-462d-81cc-99bdbd84de8b/"
                    + "Apple_Vision_Pro_27.2.1_24N124_Restore.ipsw";
    static final long IPSW_SIZE = 13_021_336_589L;

    /**
     * Only the two IPSW members fwprep needs for RealityDevice14,1 (DeviceTree + System AEA).
     * Compressed sizes match Apple CDN's ZIP64 central directory; uncompressed sizes match
     * tools/fwprep/install.go.
     */
    static final String[] MEMBERS = {
            "Firmware/all_flash/DeviceTree.n301ap.im4p",
            "141-17569-169.dmg.aea",
    };
    static final long[] MEMBER_COMPRESSED_SIZES = {
            47_094L,
            12_348_030_976L,
    };
    static final long[] MEMBER_UNCOMPRESSED_SIZES = {
            47_079L,
            12_348_030_976L,
    };

    /** Progress weights for fwprep steps: system, cache, registry, data (no OS cryptex on visionOS). */
    static final String[] INSTALL_STEPS = {"system", "cache", "registry", "data"};
    static final long[] INSTALL_WEIGHTS = {
            16_500_000_000L,
            150_000_000L,
            50_000_000L,
            350_000_000L,
    };

    static final long CHUNK_SIZE = 32L << 20;
    static final long MIN_FREE_ONLINE_BYTES = 32L << 30;
    static final long MIN_FREE_LOCAL_BYTES = 20L << 30;

    private VisionFirmware() {}

    static String memberBaseName(String member) {
        int slash = member.lastIndexOf('/');
        return slash >= 0 ? member.substring(slash + 1) : member;
    }

    static long downloadTotalBytes() {
        long total = 0;
        for (long s : MEMBER_COMPRESSED_SIZES) total += s;
        return total;
    }

    static long installTotalWeight() {
        long total = 0;
        for (long w : INSTALL_WEIGHTS) total += w;
        return total;
    }

    static long memberCompressedSize(String member) {
        for (int i = 0; i < MEMBERS.length; i++) {
            if (MEMBERS[i].equals(member)) return MEMBER_COMPRESSED_SIZES[i];
        }
        throw new IllegalArgumentException("Unknown visionOS IPSW member: " + member);
    }

    static long chunkSize(long totalSize, int chunkIndex) {
        long start = (long) chunkIndex * CHUNK_SIZE;
        return Math.max(0L, Math.min(totalSize, start + CHUNK_SIZE) - start);
    }

    static int chunkCount(long totalSize) {
        return (int) ((totalSize + CHUNK_SIZE - 1L) / CHUNK_SIZE);
    }

    /** Parses a newline-terminated chunk ledger ("I" for complete, "I+N" for partial bytes). */
    static long[] parseChunkLedger(String text, long totalSize, long partLength) {
        int count = chunkCount(totalSize);
        long[] got = new long[count];
        if (partLength <= 0 || partLength > totalSize) return got;
        if (text == null) {
            for (int i = 0; i < count; i++) {
                got[i] = Math.max(0L, Math.min(chunkSize(totalSize, i), partLength - (long) i * CHUNK_SIZE));
            }
            return got;
        }
        int lastNl = text.lastIndexOf('\n');
        if (lastNl < 0) return got;
        String[] lines = text.substring(0, lastNl + 1).split("\n");
        for (String raw : lines) {
            String line = raw.trim();
            if (line.isEmpty()) continue;
            try {
                int plus = line.indexOf('+');
                int idx = Integer.parseInt(plus < 0 ? line : line.substring(0, plus));
                if (idx < 0 || idx >= count) continue;
                long maxChunk = chunkSize(totalSize, idx);
                long n = plus < 0 ? maxChunk : Long.parseLong(line.substring(plus + 1));
                long avail = partLength - (long) idx * CHUNK_SIZE;
                if (n >= 0 && n <= maxChunk && avail > 0) {
                    got[idx] = Math.max(got[idx], Math.min(n, avail));
                }
            } catch (NumberFormatException ignored) {}
        }
        return got;
    }

    static long sumBytes(long[] got) {
        long n = 0;
        for (long g : got) n += g;
        return n;
    }

    static final class ZipMember {
        final String name;
        final int method;
        final long crc;
        final long compressedSize;
        final long uncompressedSize;
        final long localHeaderOffset;
        long dataOffset;

        ZipMember(String name, int method, long crc, long compressedSize,
                  long uncompressedSize, long localHeaderOffset) {
            this.name = name;
            this.method = method;
            this.crc = crc;
            this.compressedSize = compressedSize;
            this.uncompressedSize = uncompressedSize;
            this.localHeaderOffset = localHeaderOffset;
        }
    }

    static final class CentralDirLocation {
        final long offset;
        final long size;
        final long zip64EndOffset;  // >=0 when ZIP64 end record must be fetched separately

        CentralDirLocation(long offset, long size, long zip64EndOffset) {
            this.offset = offset;
            this.size = size;
            this.zip64EndOffset = zip64EndOffset;
        }
    }

    /** Locates the EOCD (or ZIP64 EOCD locator) inside the tail bytes of a ZIP archive. */
    static CentralDirLocation locateCentralDir(byte[] tail) {
        ByteBuffer b = ByteBuffer.wrap(tail).order(ByteOrder.LITTLE_ENDIAN);
        int eocd = -1;
        for (int i = tail.length - 22; i >= 0; i--) {
            if (b.getInt(i) == 0x06054b50) {
                eocd = i;
                break;
            }
        }
        if (eocd < 0) throw new IllegalArgumentException("Not a ZIP/IPSW archive (EOCD missing)");
        long cdSize = b.getInt(eocd + 12) & 0xffffffffL;
        long cdOffset = b.getInt(eocd + 16) & 0xffffffffL;
        if (cdSize == 0xffffffffL || cdOffset == 0xffffffffL) {
            int loc = eocd - 20;
            if (loc < 0 || b.getInt(loc) != 0x07064b50) {
                throw new IllegalArgumentException("Missing ZIP64 end-of-central-directory locator");
            }
            long zip64Off = b.getLong(loc + 8);
            return new CentralDirLocation(-1L, -1L, zip64Off);
        }
        return new CentralDirLocation(cdOffset, cdSize, -1L);
    }

    /** Parses the 56-byte ZIP64 end-of-central-directory record. */
    static CentralDirLocation parseZip64End(byte[] rec) {
        if (rec.length < 56) throw new IllegalArgumentException("Short ZIP64 end record");
        ByteBuffer b = ByteBuffer.wrap(rec).order(ByteOrder.LITTLE_ENDIAN);
        if (b.getInt(0) != 0x06064b50) throw new IllegalArgumentException("Invalid ZIP64 end record");
        long cdSize = b.getLong(40);
        long cdOffset = b.getLong(48);
        return new CentralDirLocation(cdOffset, cdSize, -1L);
    }

    /** Extracts the required visionOS members from the ZIP central directory buffer. */
    static List<ZipMember> parseRequiredMembers(byte[] cdBytes) {
        ByteBuffer cd = ByteBuffer.wrap(cdBytes).order(ByteOrder.LITTLE_ENDIAN);
        List<ZipMember> found = new ArrayList<>();
        for (int p = 0; p + 46 <= cd.limit() && cd.getInt(p) == 0x02014b50; ) {
            int method = cd.getShort(p + 10) & 0xffff;
            long crc = cd.getInt(p + 16) & 0xffffffffL;
            long csize = cd.getInt(p + 20) & 0xffffffffL;
            long usize = cd.getInt(p + 24) & 0xffffffffL;
            int nlen = cd.getShort(p + 28) & 0xffff;
            int elen = cd.getShort(p + 30) & 0xffff;
            int clen = cd.getShort(p + 32) & 0xffff;
            long header = cd.getInt(p + 42) & 0xffffffffL;
            if (p + 46 + nlen + elen + clen > cd.limit()) break;
            String name = new String(cdBytes, p + 46, nlen, StandardCharsets.UTF_8);

            for (int e = p + 46 + nlen, endE = e + elen; e + 4 <= endE; ) {
                int id = cd.getShort(e) & 0xffff;
                int len = cd.getShort(e + 2) & 0xffff;
                if (id == 1 && e + 4 + len <= endE) {
                    int f = e + 4;
                    if (usize == 0xffffffffL && f + 8 <= e + 4 + len) { usize = cd.getLong(f); f += 8; }
                    if (csize == 0xffffffffL && f + 8 <= e + 4 + len) { csize = cd.getLong(f); f += 8; }
                    if (header == 0xffffffffL && f + 8 <= e + 4 + len) { header = cd.getLong(f); }
                }
                e += 4 + len;
            }

            for (int i = 0; i < MEMBERS.length; i++) {
                if (MEMBERS[i].equals(name)) {
                    if (csize != MEMBER_COMPRESSED_SIZES[i] || usize != MEMBER_UNCOMPRESSED_SIZES[i]
                            || (method != 0 && method != 8)) {
                        throw new IllegalArgumentException(
                                "Unexpected IPSW member metadata for " + name
                                        + " (csize=" + csize + ", usize=" + usize + ", method=" + method + ")");
                    }
                    found.add(new ZipMember(name, method, crc, csize, usize, header));
                }
            }
            p += 46 + nlen + elen + clen;
        }
        if (found.size() != MEMBERS.length) {
            throw new IllegalArgumentException(
                    "Archive does not match " + SYSTEM_LABEL + " (found " + found.size() + "/" + MEMBERS.length + " members)");
        }
        // Smallest first so metadata/network errors surface immediately.
        Collections.sort(found, (a, b) -> Long.compare(a.compressedSize, b.compressedSize));
        return found;
    }

    static long parseLocalDataOffset(long localHeaderOffset, byte[] localHeader30) {
        if (localHeader30.length < 30) throw new IllegalArgumentException("Short local header");
        ByteBuffer h = ByteBuffer.wrap(localHeader30).order(ByteOrder.LITTLE_ENDIAN);
        if (h.getInt(0) != 0x04034b50) throw new IllegalArgumentException("Bad ZIP local file header");
        int nlen = h.getShort(26) & 0xffff;
        int elen = h.getShort(28) & 0xffff;
        return localHeaderOffset + 30L + nlen + elen;
    }

    static final class FwprepProgress {
        int stepIndex = -1;
        long baseWeight = 0;
        long doneWeight = 0;
        boolean finished = false;
        String lastError = null;

        void consumeLine(String line) {
            if (line == null || line.isEmpty()) return;
            String[] w = line.split(" ", 3);
            if ("step".equals(w[0]) && w.length > 1) {
                if (stepIndex >= 0 && stepIndex < INSTALL_WEIGHTS.length) {
                    baseWeight += INSTALL_WEIGHTS[stepIndex];
                }
                if ("done".equals(w[1])) {
                    finished = true;
                    doneWeight = installTotalWeight();
                    stepIndex = INSTALL_STEPS.length;
                } else {
                    stepIndex = indexOfStep(w[1]);
                    doneWeight = baseWeight;
                }
            } else if ("progress".equals(w[0]) && w.length > 2 && stepIndex >= 0 && stepIndex < INSTALL_WEIGHTS.length) {
                try {
                    long a = Long.parseLong(w[1]);
                    long t = Long.parseLong(w[2].split(" ")[0]);
                    long weight = INSTALL_WEIGHTS[stepIndex];
                    long part = (stepIndex == 0)
                            ? Math.min(Math.max(0L, a), weight)
                            : (t > 0 ? (long) (weight * Math.min(1.0, (double) a / t)) : 0L);
                    doneWeight = Math.min(installTotalWeight(), baseWeight + part);
                } catch (NumberFormatException ignored) {}
            } else if ("error".equals(w[0]) && line.length() > 6) {
                lastError = line.substring(6).trim();
            }
        }

        String stepLabelZh() {
            if (finished) return "安装完成";
            switch (stepIndex) {
                case 0: return "解包 visionOS 系统镜像（耗时最长，请保持亮屏或充电）";
                case 1: return "修补 dyld 共享缓存（Quest 3 虚拟硬件适配）";
                case 2: return "生成 IOKit 设备树注册表";
                case 3: return "格式化 APFS 数据卷并配置系统偏好";
                default: return "正在初始化固件安装环境...";
            }
        }
    }

    private static int indexOfStep(String name) {
        for (int i = 0; i < INSTALL_STEPS.length; i++) {
            if (INSTALL_STEPS[i].equals(name)) return i;
        }
        return -1;
    }

    static String formatBytes(long bytes) {
        if (bytes < 0) bytes = 0;
        if (bytes >= (1L << 30)) return String.format(Locale.US, "%.2f GB", bytes / (double) (1L << 30));
        if (bytes >= (1L << 20)) return String.format(Locale.US, "%.1f MB", bytes / (double) (1L << 20));
        if (bytes >= (1L << 10)) return String.format(Locale.US, "%.0f KB", bytes / (double) (1L << 10));
        return bytes + " B";
    }

    static String formatDuration(long seconds) {
        if (seconds < 0) seconds = 0;
        long h = seconds / 3600;
        long m = (seconds % 3600) / 60;
        long s = seconds % 60;
        if (h > 0) return String.format(Locale.US, "%d 小时 %d 分", h, m);
        if (m > 0) return String.format(Locale.US, "%d 分 %02d 秒", m, s);
        return s + " 秒";
    }
}
