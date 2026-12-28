// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.os.Build;
import android.os.Process;
import android.util.Log;

import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Low-latency TCP client for ikernel's speaker link (127.0.0.1:27195, panel_port + 1).
 * Streams live visionOS PCM16 / Float32 audio to Quest 3 speakers via AudioTrack with
 * a 25ms start threshold for crisp short UI clicks, stale-lag drop to stay AV-synced,
 * silence pause to prevent idle underruns, and automatic reconnect across guest boots.
 */
final class VrAudioLink {
    private static final String TAG = "VisionDroidAudio";
    private static final int AUDIO_MAGIC = 0x55414449;  // 'IDAU'
    private static final int AUDIO_PORT = 27195;        // panel-port (27194) + 1
    private static final int IDLE_TIMEOUT_MS = 50;
    private static final int TARGET_CUSHION_MS = 25;
    private static final int BUFFER_MS = 60;
    private static final int MAX_LAG_MS = 120;

    private volatile boolean running;
    private volatile Socket activeSocket;
    private Thread thread;

    synchronized void start() {
        if (running) return;
        running = true;
        thread = new Thread(this::runLoop, "idroid-vr-audio");
        thread.setDaemon(true);
        thread.start();
    }

    synchronized void stop() {
        running = false;
        Socket s = activeSocket;
        if (s != null) {
            try { s.close(); } catch (IOException ignored) {}
            activeSocket = null;
        }
        if (thread != null) {
            thread.interrupt();
            try { thread.join(500); } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            thread = null;
        }
    }

    private void runLoop() {
        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
        } catch (Throwable ignored) {}

        final byte[] hdr = new byte[16];
        while (running) {
            Socket sock = null;
            AudioTrack track = null;
            try {
                sock = new Socket();
                activeSocket = sock;
                sock.setTcpNoDelay(true);
                sock.connect(new InetSocketAddress("127.0.0.1", AUDIO_PORT), 1000);
                sock.setSoTimeout(5000);
                DataInputStream in = new DataInputStream(sock.getInputStream());
                in.readFully(hdr);
                ByteBuffer bb = ByteBuffer.wrap(hdr).order(ByteOrder.LITTLE_ENDIAN);
                int magic = bb.getInt();
                int rate = bb.getInt();
                int channels = bb.getInt();
                int bits = bb.getInt();
                if (magic != AUDIO_MAGIC || rate < 8000 || rate > 192000 ||
                        (channels != 1 && channels != 2) || (bits != 16 && bits != 32)) {
                    Log.w(TAG, "Invalid audio header: magic=0x" + Integer.toHexString(magic)
                            + " rate=" + rate + " ch=" + channels + " bits=" + bits);
                    sleepQuiet(600);
                    continue;
                }

                int chMask = (channels == 1) ? AudioFormat.CHANNEL_OUT_MONO : AudioFormat.CHANNEL_OUT_STEREO;
                int encoding = (bits == 32) ? AudioFormat.ENCODING_PCM_FLOAT : AudioFormat.ENCODING_PCM_16BIT;
                int frameBytes = channels * (bits / 8);
                int minBuf = AudioTrack.getMinBufferSize(rate, chMask, encoding);
                if (minBuf <= 0) {
                    sleepQuiet(600);
                    continue;
                }
                int targetBuf = Math.max(minBuf, ((rate * BUFFER_MS) / 1000) * frameBytes);
                targetBuf += (frameBytes - targetBuf % frameBytes) % frameBytes;

                track = new AudioTrack.Builder()
                        .setAudioAttributes(new AudioAttributes.Builder()
                                .setUsage(AudioAttributes.USAGE_MEDIA)
                                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                                .build())
                        .setAudioFormat(new AudioFormat.Builder()
                                .setSampleRate(rate)
                                .setChannelMask(chMask)
                                .setEncoding(encoding)
                                .build())
                        .setBufferSizeInBytes(targetBuf)
                        .setTransferMode(AudioTrack.MODE_STREAM)
                        .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                        .build();

                int bufFrames = Math.max(1, track.getBufferSizeInFrames());
                int startFrames = Math.min((rate * TARGET_CUSHION_MS) / 1000, Math.max(1, bufFrames / 2));
                if (Build.VERSION.SDK_INT >= 31) {
                    track.setStartThresholdInFrames(startFrames);
                }

                Log.i(TAG, "visionOS audio active: " + rate + " Hz, " + channels + " ch, " + bits + "-bit");
                sock.setSoTimeout(IDLE_TIMEOUT_MS);

                int chunkBytes = Math.max(frameBytes * 256, ((rate / 100) * frameBytes));
                int maxLagBytes = Math.max(targetBuf, ((rate * MAX_LAG_MS) / 1000) * frameBytes);
                int keepBytes = ((rate * (TARGET_CUSHION_MS + 15)) / 1000) * frameBytes;
                byte[] buf = new byte[chunkBytes];
                ByteBuffer direct = ByteBuffer.allocateDirect(chunkBytes);
                int pending = 0;
                boolean playing = false;

                while (running) {
                    // Drop stale backlog if TCP buffered >120ms behind live audio.
                    if (playing && pending == 0) {
                        int avail = in.available();
                        if (avail > maxLagBytes) {
                            int skip = avail - keepBytes;
                            skip -= skip % frameBytes;
                            while (skip > 0) {
                                int drop = Math.min(skip, buf.length);
                                in.readFully(buf, 0, drop);
                                skip -= drop;
                            }
                        }
                    }

                    int n;
                    try {
                        n = sock.getInputStream().read(buf, pending, buf.length - pending);
                    } catch (SocketTimeoutException idle) {
                        if (playing) {
                            track.pause();
                            track.flush();
                            playing = false;
                        }
                        continue;
                    }
                    if (n < 0) throw new EOFException("audio stream ended");
                    int total = pending + n;
                    int usable = total - (total % frameBytes);
                    if (usable > 0) {
                        if (!playing) {
                            track.play();
                            playing = true;
                        }
                        direct.clear();
                        direct.put(buf, 0, usable);
                        direct.flip();
                        track.write(direct, usable, AudioTrack.WRITE_BLOCKING);
                    }
                    pending = total - usable;
                    if (pending > 0) {
                        System.arraycopy(buf, usable, buf, 0, pending);
                    }
                }
            } catch (Throwable ignored) {
                // Reconnect quietly when guest restarts or audio server is not up yet.
            } finally {
                if (track != null) {
                    try { track.stop(); } catch (Throwable ignored) {}
                    try { track.release(); } catch (Throwable ignored) {}
                }
                if (sock != null) {
                    try { sock.close(); } catch (IOException ignored) {}
                    if (activeSocket == sock) activeSocket = null;
                }
            }
            sleepQuiet(600);
        }
    }

    private static void sleepQuiet(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException ignored) {
            Thread.currentThread().interrupt();
        }
    }
}
