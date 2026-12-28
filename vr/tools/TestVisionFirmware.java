// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import java.io.ByteArrayOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.List;

/**
 * Host unit tests for VisionFirmware ZIP64 central-directory parsing, resumable chunk ledger,
 * and fwprep stdout progress protocol.
 * Run: javac -d /tmp/vrtest vr/src/dev/visiondroid/vr/VisionFirmware.java vr/tools/TestVisionFirmware.java
 *      java -cp /tmp/vrtest dev.visiondroid.vr.TestVisionFirmware
 */
public final class TestVisionFirmware {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) {
        testChunkLedger();
        testZip64Parsing();
        testFwprepProgress();
        testFormatting();
        System.out.println("VisionFirmware tests passed");
    }

    private static void testChunkLedger() {
        long total = 100L << 20; // 100 MiB => 4 chunks (32, 32, 32, 4)
        check(VisionFirmware.chunkCount(total) == 4, "chunkCount");
        check(VisionFirmware.chunkSize(total, 0) == (32L << 20), "chunk 0 size");
        check(VisionFirmware.chunkSize(total, 3) == (4L << 20), "chunk 3 size");

        // Chunk 0 complete, chunk 1 partial 10 MiB, chunk 2 truncated without newline (ignored),
        // chunk 3 beyond part length (clamped to partLength).
        String ledger = "0\n1+10485760\n3+4194304\n2+9999999";
        long partLen = (64L << 20); // only 64 MiB physically present on disk
        long[] got = VisionFirmware.parseChunkLedger(ledger, total, partLen);
        check(got[0] == (32L << 20), "chunk 0 complete");
        check(got[1] == 10_485_760L, "chunk 1 partial");
        check(got[2] == 0L, "unterminated line ignored");
        check(got[3] == 0L, "chunk past partLength clamped to 0");
        check(VisionFirmware.sumBytes(got) == (32L << 20) + 10_485_760L, "sumBytes");

        // Fallback when ledger is absent
        long[] noLedger = VisionFirmware.parseChunkLedger(null, total, (40L << 20));
        check(noLedger[0] == (32L << 20) && noLedger[1] == (8L << 20) && noLedger[2] == 0L, "fallback ledger");
    }

    private static void testZip64Parsing() {
        // Synthetic ZIP64 locator + EOCD tail
        ByteBuffer tail = ByteBuffer.allocate(20 + 22).order(ByteOrder.LITTLE_ENDIAN);
        tail.putInt(0x07064b50);     // ZIP64 locator sig
        tail.putInt(0);
        tail.putLong(12_999_000_000L); // ZIP64 EOCD offset
        tail.putInt(1);
        tail.putInt(0x06054b50);     // EOCD sig
        tail.putShort((short) 0);
        tail.putShort((short) 0);
        tail.putShort((short) 0);
        tail.putShort((short) 0);
        tail.putInt(0xffffffff);     // cdSize -> ZIP64
        tail.putInt(0xffffffff);     // cdOffset -> ZIP64
        tail.putShort((short) 0);

        VisionFirmware.CentralDirLocation loc = VisionFirmware.locateCentralDir(tail.array());
        check(loc.zip64EndOffset == 12_999_000_000L, "zip64EndOffset");

        ByteBuffer z64 = ByteBuffer.allocate(56).order(ByteOrder.LITTLE_ENDIAN);
        z64.putInt(0x06064b50);
        z64.putLong(44L);
        z64.position(40);
        z64.putLong(4096L);          // cdSize
        z64.putLong(12_998_000_000L); // cdOffset
        VisionFirmware.CentralDirLocation resolved = VisionFirmware.parseZip64End(z64.array());
        check(resolved.size == 4096L && resolved.offset == 12_998_000_000L, "zip64 end parsed");

        // Synthetic central directory containing both visionOS 27.2.1 members (one using ZIP64 extra field)
        ByteArrayOutputStream cd = new ByteArrayOutputStream();
        appendCdEntry(cd, VisionFirmware.MEMBERS[1], 0, 0xb5b7c93aL,
                VisionFirmware.MEMBER_COMPRESSED_SIZES[1], VisionFirmware.MEMBER_UNCOMPRESSED_SIZES[1],
                222_298_163L);
        appendCdEntry(cd, VisionFirmware.MEMBERS[0], 8, 0x83af47a5L,
                VisionFirmware.MEMBER_COMPRESSED_SIZES[0], VisionFirmware.MEMBER_UNCOMPRESSED_SIZES[0],
                12_967_524_011L);

        List<VisionFirmware.ZipMember> members = VisionFirmware.parseRequiredMembers(cd.toByteArray());
        check(members.size() == 2, "2 members parsed");
        // Must be sorted smallest first (DeviceTree before 12 GB AEA)
        check(members.get(0).name.equals(VisionFirmware.MEMBERS[0]), "smallest member first");
        check(members.get(0).localHeaderOffset == 12_967_524_011L, "zip64 local header offset");
        check(members.get(1).name.equals(VisionFirmware.MEMBERS[1]), "system AEA second");
        check(members.get(1).compressedSize == 12_348_030_976L, "system AEA zip64 size");

        ByteBuffer lh = ByteBuffer.allocate(30).order(ByteOrder.LITTLE_ENDIAN);
        lh.putInt(0x04034b50);
        lh.position(26);
        lh.putShort((short) 22);
        lh.putShort((short) 16);
        check(VisionFirmware.parseLocalDataOffset(1000L, lh.array()) == 1068L, "local data offset");

        // Wrong archive must throw
        boolean threw = false;
        try {
            VisionFirmware.parseRequiredMembers(new byte[0]);
        } catch (IllegalArgumentException expected) {
            threw = true;
        }
        check(threw, "empty archive rejected");
    }

    private static void appendCdEntry(ByteArrayOutputStream out, String name, int method, long crc,
                                      long csize, long usize, long headerOff) {
        byte[] nameBytes = name.getBytes(StandardCharsets.UTF_8);
        boolean needU = usize >= 0xffffffffL;
        boolean needC = csize >= 0xffffffffL;
        boolean needH = headerOff >= 0xffffffffL;
        int extraPayload = (needU ? 8 : 0) + (needC ? 8 : 0) + (needH ? 8 : 0);
        int extraTotal = extraPayload > 0 ? (4 + extraPayload) : 0;

        ByteBuffer b = ByteBuffer.allocate(46 + nameBytes.length + extraTotal).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(0x02014b50);
        b.putShort((short) 45);
        b.putShort((short) 45);
        b.putShort((short) 0);
        b.putShort((short) method);
        b.putShort((short) 0);
        b.putShort((short) 0);
        b.putInt((int) crc);
        b.putInt(needC ? 0xffffffff : (int) csize);
        b.putInt(needU ? 0xffffffff : (int) usize);
        b.putShort((short) nameBytes.length);
        b.putShort((short) extraTotal);
        b.putShort((short) 0);
        b.putShort((short) 0);
        b.putShort((short) 0);
        b.putInt(0);
        b.putInt(needH ? 0xffffffff : (int) headerOff);
        b.put(nameBytes);
        if (extraTotal > 0) {
            b.putShort((short) 1);
            b.putShort((short) extraPayload);
            if (needU) b.putLong(usize);
            if (needC) b.putLong(csize);
            if (needH) b.putLong(headerOff);
        }
        out.write(b.array(), 0, b.capacity());
    }

    private static void testFwprepProgress() {
        VisionFirmware.FwprepProgress p = new VisionFirmware.FwprepProgress();
        p.consumeLine("step system");
        check(p.stepIndex == 0 && p.doneWeight == 0, "step system");
        p.consumeLine("progress 8250000000 12345");
        check(p.doneWeight == 8_250_000_000L, "system bytes progress");
        p.consumeLine("step cache");
        check(p.stepIndex == 1 && p.doneWeight == VisionFirmware.INSTALL_WEIGHTS[0], "step cache base");
        p.consumeLine("progress 1 2");
        check(p.doneWeight == VisionFirmware.INSTALL_WEIGHTS[0] + VisionFirmware.INSTALL_WEIGHTS[1] / 2, "cache ratio");
        p.consumeLine("step registry");
        p.consumeLine("step data");
        p.consumeLine("step done");
        check(p.finished && p.doneWeight == VisionFirmware.installTotalWeight(), "step done");
        p.consumeLine("error invalid HMAC");
        check("invalid HMAC".equals(p.lastError), "error capture");
    }

    private static void testFormatting() {
        check("1.50 GB".equals(VisionFirmware.formatBytes(1610612736L)), "formatBytes GB");
        check("12.0 MB".equals(VisionFirmware.formatBytes(12L << 20)), "formatBytes MB");
        check("1 小时 5 分".equals(VisionFirmware.formatDuration(3900)), "formatDuration h");
        check("2 分 05 秒".equals(VisionFirmware.formatDuration(125)), "formatDuration m");
    }
}
