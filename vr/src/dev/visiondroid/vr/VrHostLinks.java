// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.RouteInfo;
import android.net.TransportInfo;
import android.net.wifi.ScanResult;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.os.BatteryManager;
import android.os.Build;
import android.system.Os;
import android.util.Log;

import java.io.DataOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;

/**
 * Self-contained Android host bridge for standalone on-headset visionOS execution.
 * Runs inside the same UID as libikernel.so so SO_PEERCRED succeeds natively without ADB/shell:
 * - Publishes <home>/network-dns.lock (F_WRLCK), <home>/network-dns, and <home>/network-v4.
 * - Uses FLAG_INCLUDE_LOCATION_INFO + TRANSPORT_WIFI NetworkCallback + WifiManager broadcasts
 *   to stream live unredacted 'IDWF' / 'IDWS' Wi-Fi reports and scan tables over <home>/wifi.sock.
 * - Streams live 'IDBT' Quest 3 battery & charging telemetry over <home>/battery.sock.
 */
final class VrHostLinks {
    private static final String TAG = "VisionDroidLinks";

    private static final int WIFI_REPORT_MAGIC = 0x46574449;  // 'IDWF'
    private static final int WIFI_SCAN_MAGIC = 0x53574449;    // 'IDWS'
    private static final int WIFI_CMD_MAGIC = 0x43574449;     // 'IDWC'
    private static final int BATTERY_MAGIC = 0x54424449;      // 'IDBT'

    private static final int MAX_SCAN_RESULTS = 64;
    private static final int SCAN_ENTRY_BYTES = 564;

    private static final byte SEC_UNKNOWN = 0;
    private static final byte SEC_OPEN = 1;
    private static final byte SEC_WEP = 2;
    private static final byte SEC_WPA2_PSK = 3;
    private static final byte SEC_WPA3_SAE = 4;
    private static final byte SEC_EAP = 5;

    private static final byte[] FALLBACK_SSID = "Quest 3 Wi-Fi".getBytes(StandardCharsets.UTF_8);
    private static final byte[] FALLBACK_BSSID = {0x02, (byte) 0xd2, 0x7a, 0x00, 0x00, 0x02};

    private static final class NetEntry {
        NetworkCapabilities caps;
        LinkProperties props;
    }

    private final Context app;
    private final File home;
    private final File wifiSockFile;
    private final File batterySockFile;

    private volatile boolean running;
    private ConnectivityManager cm;
    private ConnectivityManager.NetworkCallback defaultCallback;
    private ConnectivityManager.NetworkCallback wifiCallback;
    private BroadcastReceiver wifiReceiver;
    private BroadcastReceiver batteryReceiver;
    private RandomAccessFile dnsLockRaf;
    private FileLock dnsFileLock;

    private final Object wifiLock = new Object();
    private final LinkedHashMap<Network, NetEntry> wifiNetworks = new LinkedHashMap<>();
    private byte[] latestWifiReport;
    private byte[] latestWifiScans;
    private boolean wifiDirty;
    private boolean scansDirty;
    private int scanSeq = 1;
    private LocalSocket wifiSock;
    private Thread wifiThread;

    // Remember active AP details so scan list always includes the connected network.
    private volatile boolean curAssoc;
    private volatile byte[] curSsid = FALLBACK_SSID;
    private volatile byte[] curBssid = FALLBACK_BSSID;
    private volatile int curRssi = -48;
    private volatile int curFreq = 5745;
    private volatile byte curSec = SEC_WPA2_PSK;

    private final Object batLock = new Object();
    private byte[] latestBattery;
    private boolean batDirty;
    private LocalSocket batSock;
    private Thread batThread;

    VrHostLinks(Context context, File homeDir) {
        this.app = context.getApplicationContext();
        this.home = homeDir;
        this.wifiSockFile = new File(homeDir, "wifi.sock");
        this.batterySockFile = new File(homeDir, "battery.sock");
    }

    File wifiSocketFile() { return wifiSockFile; }
    File batterySocketFile() { return batterySockFile; }

    synchronized void start() {
        if (running) return;
        running = true;
        home.mkdirs();
        acquireDnsLock();

        cm = app.getSystemService(ConnectivityManager.class);
        if (cm != null) {
            defaultCallback = new ConnectivityManager.NetworkCallback() {
                @Override public void onAvailable(Network network) { refreshAll(); }
                @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) { refreshAll(); }
                @Override public void onLinkPropertiesChanged(Network network, LinkProperties props) { refreshAll(); }
                @Override public void onLost(Network network) { refreshAll(); }
            };
            try {
                cm.registerDefaultNetworkCallback(defaultCallback);
            } catch (Throwable t) {
                Log.w(TAG, "registerDefaultNetworkCallback failed", t);
            }

            wifiCallback = createWifiNetworkCallback();
            try {
                NetworkRequest req = new NetworkRequest.Builder()
                        .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                        .addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                        .build();
                cm.registerNetworkCallback(req, wifiCallback);
            } catch (Throwable t) {
                Log.w(TAG, "registerNetworkCallback(WIFI) failed", t);
            }

            // Seed initial active Wi-Fi entry synchronously so ikernel's 2s boot wait gets it immediately.
            try {
                Network active = cm.getActiveNetwork();
                if (active != null) {
                    NetworkCapabilities caps = cm.getNetworkCapabilities(active);
                    if (caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                        NetEntry e = new NetEntry();
                        e.caps = caps;
                        e.props = cm.getLinkProperties(active);
                        synchronized (wifiLock) {
                            wifiNetworks.put(active, e);
                        }
                    }
                }
            } catch (Throwable ignored) {}
        }

        IntentFilter wf = new IntentFilter();
        wf.addAction(WifiManager.WIFI_STATE_CHANGED_ACTION);
        wf.addAction(WifiManager.NETWORK_STATE_CHANGED_ACTION);
        wf.addAction(WifiManager.RSSI_CHANGED_ACTION);
        wf.addAction(WifiManager.SCAN_RESULTS_AVAILABLE_ACTION);
        wifiReceiver = new BroadcastReceiver() {
            @Override public void onReceive(Context context, Intent intent) {
                if (intent != null && WifiManager.SCAN_RESULTS_AVAILABLE_ACTION.equals(intent.getAction())) {
                    refreshScans(0);
                } else {
                    refreshAll();
                }
            }
        };
        try {
            if (Build.VERSION.SDK_INT >= 33) {
                app.registerReceiver(wifiReceiver, wf, Context.RECEIVER_NOT_EXPORTED);
            } else {
                app.registerReceiver(wifiReceiver, wf);
            }
        } catch (Throwable t) {
            Log.w(TAG, "Wi-Fi receiver failed", t);
        }

        refreshAll();
        refreshScans(0);

        IntentFilter bf = new IntentFilter(Intent.ACTION_BATTERY_CHANGED);
        batteryReceiver = new BroadcastReceiver() {
            @Override public void onReceive(Context context, Intent intent) {
                if (intent != null) publishBattery(intent);
            }
        };
        try {
            Intent sticky;
            if (Build.VERSION.SDK_INT >= 33) {
                sticky = app.registerReceiver(batteryReceiver, bf, Context.RECEIVER_NOT_EXPORTED);
            } else {
                sticky = app.registerReceiver(batteryReceiver, bf);
            }
            if (sticky != null) publishBattery(sticky);
        } catch (Throwable t) {
            Log.w(TAG, "Battery receiver failed", t);
        }

        wifiThread = new Thread(this::wifiLoop, "vr-wifi-link");
        wifiThread.setDaemon(true);
        wifiThread.start();

        batThread = new Thread(this::batteryLoop, "vr-battery-link");
        batThread.setDaemon(true);
        batThread.start();

        Log.i(TAG, "Standalone host links started in " + home.getPath());
    }

    private ConnectivityManager.NetworkCallback createWifiNetworkCallback() {
        if (Build.VERSION.SDK_INT >= 31) {
            return new ConnectivityManager.NetworkCallback(
                    ConnectivityManager.NetworkCallback.FLAG_INCLUDE_LOCATION_INFO) {
                @Override public void onAvailable(Network n) { updateWifiEntry(n, null, null); }
                @Override public void onCapabilitiesChanged(Network n, NetworkCapabilities c) { updateWifiEntry(n, c, null); }
                @Override public void onLinkPropertiesChanged(Network n, LinkProperties p) { updateWifiEntry(n, null, p); }
                @Override public void onLost(Network n) { removeWifiEntry(n); }
            };
        }
        return new ConnectivityManager.NetworkCallback() {
            @Override public void onAvailable(Network n) { updateWifiEntry(n, null, null); }
            @Override public void onCapabilitiesChanged(Network n, NetworkCapabilities c) { updateWifiEntry(n, c, null); }
            @Override public void onLinkPropertiesChanged(Network n, LinkProperties p) { updateWifiEntry(n, null, p); }
            @Override public void onLost(Network n) { removeWifiEntry(n); }
        };
    }

    private void updateWifiEntry(Network n, NetworkCapabilities caps, LinkProperties props) {
        if (!running) return;
        if (caps == null && cm != null) {
            try { caps = cm.getNetworkCapabilities(n); } catch (Throwable ignored) {}
        }
        if (props == null && cm != null) {
            try { props = cm.getLinkProperties(n); } catch (Throwable ignored) {}
        }
        synchronized (wifiLock) {
            NetEntry e = wifiNetworks.get(n);
            if (e == null) {
                e = new NetEntry();
                wifiNetworks.put(n, e);
            }
            if (caps != null) e.caps = caps;
            if (props != null) e.props = props;
        }
        refreshAll();
    }

    private void removeWifiEntry(Network n) {
        if (!running) return;
        synchronized (wifiLock) {
            wifiNetworks.remove(n);
        }
        refreshAll();
    }

    synchronized void stop() {
        if (!running) return;
        running = false;
        if (cm != null && defaultCallback != null) {
            try { cm.unregisterNetworkCallback(defaultCallback); } catch (Throwable ignored) {}
            defaultCallback = null;
        }
        if (cm != null && wifiCallback != null) {
            try { cm.unregisterNetworkCallback(wifiCallback); } catch (Throwable ignored) {}
            wifiCallback = null;
        }
        if (wifiReceiver != null) {
            try { app.unregisterReceiver(wifiReceiver); } catch (Throwable ignored) {}
            wifiReceiver = null;
        }
        if (batteryReceiver != null) {
            try { app.unregisterReceiver(batteryReceiver); } catch (Throwable ignored) {}
            batteryReceiver = null;
        }
        closeQuiet(wifiSock);
        closeQuiet(batSock);
        synchronized (wifiLock) {
            wifiNetworks.clear();
            wifiLock.notifyAll();
        }
        synchronized (batLock) { batLock.notifyAll(); }
        if (wifiThread != null) { wifiThread.interrupt(); wifiThread = null; }
        if (batThread != null) { batThread.interrupt(); batThread = null; }
        releaseDnsLock();
        new File(home, "network-v4").delete();
        new File(home, "network-dns").delete();
        new File(home, "network-dns.lock").delete();
    }

    private void acquireDnsLock() {
        try {
            File lf = new File(home, "network-dns.lock");
            dnsLockRaf = new RandomAccessFile(lf, "rw");
            FileChannel ch = dnsLockRaf.getChannel();
            dnsFileLock = ch.tryLock();
        } catch (Throwable t) {
            Log.w(TAG, "network-dns.lock failed", t);
        }
    }

    private void releaseDnsLock() {
        if (dnsFileLock != null) {
            try { dnsFileLock.release(); } catch (Throwable ignored) {}
            dnsFileLock = null;
        }
        if (dnsLockRaf != null) {
            try { dnsLockRaf.close(); } catch (Throwable ignored) {}
            dnsLockRaf = null;
        }
    }

    private void refreshAll() {
        if (!running) return;
        Network active = null;
        NetworkCapabilities defCaps = null;
        LinkProperties defProps = null;
        if (cm != null) {
            try {
                active = cm.getActiveNetwork();
                if (active != null) {
                    defCaps = cm.getNetworkCapabilities(active);
                    defProps = cm.getLinkProperties(active);
                }
            } catch (Throwable ignored) {}
        }

        // Choose best Wi-Fi network entry (prefer active, else tracked TRANSPORT_WIFI network).
        NetworkCapabilities wifiCaps = null;
        LinkProperties wifiProps = null;
        synchronized (wifiLock) {
            if (active != null && wifiNetworks.containsKey(active)) {
                NetEntry e = wifiNetworks.get(active);
                if (e != null) { wifiCaps = e.caps; wifiProps = e.props; }
            }
            if (wifiCaps == null && !wifiNetworks.isEmpty()) {
                for (NetEntry e : wifiNetworks.values()) {
                    if (e != null && e.caps != null && e.caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                        wifiCaps = e.caps;
                        wifiProps = e.props;
                        if (e.caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)) break;
                    }
                }
            }
        }
        if (wifiCaps == null && defCaps != null && defCaps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
            wifiCaps = defCaps;
            wifiProps = defProps;
        }
        if (defProps == null && wifiProps != null) {
            defCaps = wifiCaps;
            defProps = wifiProps;
        }

        publishNetworkFiles(defCaps, defProps);
        boolean ssidChanged = publishWifiReport(wifiCaps, wifiProps);
        if (ssidChanged) {
            refreshScans(0);
        }
    }

    private void publishNetworkFiles(NetworkCapabilities caps, LinkProperties props) {
        File dnsFile = new File(home, "network-dns");
        File dnsTmp = new File(home, "network-dns.tmp");
        try {
            StringBuilder sb = new StringBuilder();
            if (props != null && !isPrivateDns(props)) {
                LinkedHashSet<String> v4 = new LinkedHashSet<>();
                for (InetAddress a : props.getDnsServers()) {
                    if (a instanceof Inet4Address && !a.isAnyLocalAddress() && !a.isLoopbackAddress()) {
                        String host = a.getHostAddress();
                        if (host != null && !host.isEmpty() && v4.size() < 4) v4.add(host);
                    }
                }
                for (String s : v4) sb.append(s).append('\n');
            }
            try (FileOutputStream fos = new FileOutputStream(dnsTmp)) {
                fos.write(sb.toString().getBytes(StandardCharsets.UTF_8));
            }
            dnsTmp.renameTo(dnsFile);
        } catch (IOException e) {
            dnsTmp.delete();
        }

        File v4File = new File(home, "network-v4");
        File v4Tmp = new File(home, "network-v4.tmp");
        try (DataOutputStream out = new DataOutputStream(new FileOutputStream(v4Tmp))) {
            if (props != null) {
                byte[] gw = selectGateway(props.getRoutes());
                boolean hasDefault = hasV4Default(props);
                int flags = (hasDefault ? 1 : 0) | 4 | 32;
                if (caps != null) {
                    if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) flags |= 2;
                    boolean unmetered = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
                    if (!unmetered) flags |= 64;
                } else {
                    flags |= 2;
                }
                String ifName = props.getInterfaceName();
                if (ifName != null) {
                    try {
                        int idx = Os.if_nametoindex(ifName);
                        if (idx > 0 && idx <= 0xffffff) flags |= (idx << 8);
                    } catch (Throwable ignored) {}
                }
                for (LinkAddress la : props.getLinkAddresses()) {
                    if (!(la.getAddress() instanceof Inet4Address)) continue;
                    byte[] addr = la.getAddress().getAddress();
                    if (addr[0] == 127) continue;
                    int pfx = Math.max(1, Math.min(32, la.getPrefixLength()));
                    int mask = -1 << (32 - pfx);
                    out.write(addr);
                    out.writeInt(mask);
                    out.write(gw);
                    out.writeInt(flags);
                    break;
                }
            }
            out.flush();
            v4Tmp.renameTo(v4File);
        } catch (IOException e) {
            v4Tmp.delete();
        }
    }

    private static boolean isPrivateDns(LinkProperties props) {
        return Build.VERSION.SDK_INT >= 28
                && (props.getPrivateDnsServerName() != null || props.isPrivateDnsActive());
    }

    private static boolean hasV4Default(LinkProperties props) {
        for (RouteInfo r : props.getRoutes()) {
            if (r.getDestination().getAddress() instanceof Inet4Address && r.isDefaultRoute()) {
                return true;
            }
        }
        return false;
    }

    private static byte[] selectGateway(List<RouteInfo> routes) {
        for (RouteInfo r : routes) {
            if (r.isDefaultRoute() && r.getGateway() instanceof Inet4Address
                    && !r.getGateway().isAnyLocalAddress()) {
                return r.getGateway().getAddress();
            }
        }
        return new byte[4];
    }

    @SuppressWarnings("deprecation")
    private boolean publishWifiReport(NetworkCapabilities caps, LinkProperties props) {
        WifiManager wm = app.getSystemService(WifiManager.class);
        boolean powered = true;
        if (wm != null) {
            try { powered = wm.isWifiEnabled(); } catch (SecurityException ignored) {}
        }
        boolean associated = caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI);
        if (associated) powered = true;

        int rssi = -48;
        int freq = 5745;
        int speed = 866;
        byte sec = associated ? SEC_WPA2_PSK : SEC_UNKNOWN;
        byte[] ssid = FALLBACK_SSID;
        byte[] bssid = FALLBACK_BSSID;

        WifiInfo info = null;
        if (Build.VERSION.SDK_INT >= 29 && caps != null) {
            TransportInfo ti = caps.getTransportInfo();
            if (ti instanceof WifiInfo) info = (WifiInfo) ti;
        }
        boolean infoRedacted = (info == null || info.getSSID() == null || "<unknown ssid>".equals(info.getSSID()));
        if (infoRedacted && wm != null) {
            try {
                WifiInfo fresh = wm.getConnectionInfo();
                if (fresh != null) info = fresh;
            } catch (SecurityException ignored) {}
        }
        if (info != null) {
            int r = info.getRssi();
            if (r > -120 && r < 0) rssi = r;
            int f = info.getFrequency();
            if (f >= 2400 && f <= 7200) freq = f;
            int s = Build.VERSION.SDK_INT >= 29 ? info.getTxLinkSpeedMbps() : info.getLinkSpeed();
            if (s <= 0) s = info.getLinkSpeed();
            if (s > 0) speed = s;
            if (Build.VERSION.SDK_INT >= 31) {
                switch (info.getCurrentSecurityType()) {
                    case WifiInfo.SECURITY_TYPE_OPEN:
                    case WifiInfo.SECURITY_TYPE_OWE: sec = SEC_OPEN; break;
                    case WifiInfo.SECURITY_TYPE_WEP: sec = SEC_WEP; break;
                    case WifiInfo.SECURITY_TYPE_PSK: sec = SEC_WPA2_PSK; break;
                    case WifiInfo.SECURITY_TYPE_SAE: sec = SEC_WPA3_SAE; break;
                    case WifiInfo.SECURITY_TYPE_EAP:
                    case WifiInfo.SECURITY_TYPE_EAP_WPA3_ENTERPRISE: sec = SEC_EAP; break;
                    default: break;
                }
            }
            String raw = info.getSSID();
            if (raw != null && !raw.isEmpty() && !"<unknown ssid>".equals(raw)) {
                if (raw.length() >= 2 && raw.startsWith("\"") && raw.endsWith("\"")) {
                    raw = raw.substring(1, raw.length() - 1);
                }
                if (!raw.isEmpty()) {
                    byte[] utf8 = raw.getBytes(StandardCharsets.UTF_8);
                    if (utf8.length <= 32) ssid = utf8;
                }
            }
            byte[] mac = parseMac(info.getBSSID());
            if (mac != null) bssid = mac;
        }

        byte[] ip4 = new byte[4];
        byte[] mask4 = new byte[4];
        byte[] gw4 = new byte[4];
        String ipStr = "0.0.0.0";
        if (associated && props != null) {
            for (LinkAddress la : props.getLinkAddresses()) {
                if (la.getAddress() instanceof Inet4Address && !la.getAddress().isLoopbackAddress()) {
                    ip4 = la.getAddress().getAddress();
                    ipStr = la.getAddress().getHostAddress();
                    int pfx = Math.max(1, Math.min(32, la.getPrefixLength()));
                    int m = -1 << (32 - pfx);
                    mask4[0] = (byte) ((m >>> 24) & 0xff);
                    mask4[1] = (byte) ((m >>> 16) & 0xff);
                    mask4[2] = (byte) ((m >>> 8) & 0xff);
                    mask4[3] = (byte) (m & 0xff);
                    break;
                }
            }
            gw4 = selectGateway(props.getRoutes());
        }

        boolean changed = (curAssoc != associated) || !Arrays.equals(curSsid, ssid);
        curAssoc = associated;
        curSsid = ssid;
        curBssid = bssid;
        curRssi = rssi;
        curFreq = freq;
        curSec = sec;

        ByteBuffer bb = ByteBuffer.allocate(88).order(ByteOrder.LITTLE_ENDIAN);
        bb.putInt(WIFI_REPORT_MAGIC);
        bb.putInt(powered ? 1 : 0);
        bb.putInt(associated ? 1 : 0);
        bb.putInt(rssi);
        bb.putInt(freq);
        bb.putInt(speed);
        bb.put(ip4);
        bb.put(mask4);
        bb.put(gw4);
        bb.putInt(associated ? ssid.length : 0);
        byte[] ssidPad = new byte[32];
        if (associated) System.arraycopy(ssid, 0, ssidPad, 0, Math.min(32, ssid.length));
        bb.put(ssidPad);
        bb.put(associated ? bssid : new byte[6]);
        bb.put(associated ? sec : SEC_UNKNOWN);
        bb.put((byte) 0);
        bb.putInt(0);
        bb.putInt(0);

        byte[] next = bb.array();
        synchronized (wifiLock) {
            if (!Arrays.equals(latestWifiReport, next)) {
                latestWifiReport = next;
                wifiDirty = true;
                wifiLock.notifyAll();
                Log.i(TAG, "Wi-Fi update: assoc=" + associated + " ssid='"
                        + new String(ssid, StandardCharsets.UTF_8) + "' rssi=" + rssi
                        + " freq=" + freq + " ip=" + ipStr);
            }
        }
        return changed;
    }

    @SuppressWarnings("deprecation")
    private void refreshScans(int requestedSeq) {
        List<ScanEntryData> list = new ArrayList<>();
        boolean hasCurrent = false;
        byte[] activeSsid = curSsid;
        WifiManager wm = app.getSystemService(WifiManager.class);
        if (wm != null) {
            try {
                List<ScanResult> raw = wm.getScanResults();
                if (raw != null) {
                    Map<String, ScanEntryData> dedup = new LinkedHashMap<>();
                    for (ScanResult sr : raw) {
                        if (sr == null || sr.SSID == null || sr.SSID.isEmpty()) continue;
                        byte[] sb = sr.SSID.getBytes(StandardCharsets.UTF_8);
                        if (sb.length == 0 || sb.length > 32) continue;
                        ScanEntryData item = new ScanEntryData();
                        item.rssi = sr.level;
                        item.freq = sr.frequency;
                        item.sec = parseCapsSecurity(sr.capabilities);
                        item.ssid = sb;
                        byte[] mac = parseMac(sr.BSSID);
                        item.bssid = (mac != null) ? mac : FALLBACK_BSSID;
                        ScanEntryData prev = dedup.get(sr.SSID);
                        if (prev == null || item.rssi > prev.rssi) {
                            dedup.put(sr.SSID, item);
                        }
                        if (dedup.size() >= MAX_SCAN_RESULTS) break;
                    }
                    for (ScanEntryData d : dedup.values()) {
                        list.add(d);
                        if (curAssoc && Arrays.equals(d.ssid, activeSsid)) hasCurrent = true;
                    }
                }
            } catch (SecurityException ignored) {
            }
        }
        if (curAssoc && activeSsid != null && activeSsid.length > 0 && !hasCurrent) {
            ScanEntryData cur = new ScanEntryData();
            cur.rssi = curRssi;
            cur.freq = curFreq;
            cur.sec = curSec;
            cur.ssid = activeSsid;
            cur.bssid = curBssid;
            if (list.size() >= MAX_SCAN_RESULTS) list.remove(list.size() - 1);
            list.add(0, cur);
        }

        int seq = (requestedSeq > 0) ? requestedSeq : scanSeq++;
        int count = Math.min(list.size(), MAX_SCAN_RESULTS);
        ByteBuffer bb = ByteBuffer.allocate(12 + count * SCAN_ENTRY_BYTES).order(ByteOrder.LITTLE_ENDIAN);
        bb.putInt(WIFI_SCAN_MAGIC);
        bb.putInt(seq);
        bb.putInt(count);
        for (int i = 0; i < count; ++i) {
            ScanEntryData e = list.get(i);
            bb.putInt(e.rssi);
            bb.putInt(e.freq);
            bb.putShort((short) 0);
            bb.put(e.sec);
            bb.put((byte) e.ssid.length);
            byte[] sp = new byte[32];
            System.arraycopy(e.ssid, 0, sp, 0, e.ssid.length);
            bb.put(sp);
            bb.put(e.bssid, 0, 6);
            bb.putShort((short) 0);
            bb.put(new byte[512]);
        }

        synchronized (wifiLock) {
            latestWifiScans = bb.array();
            scansDirty = true;
            wifiLock.notifyAll();
        }
    }

    private void wifiLoop() {
        while (running) {
            LocalSocket s = null;
            try {
                s = new LocalSocket();
                s.connect(new LocalSocketAddress(wifiSockFile.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
                wifiSock = s;
                OutputStream out = s.getOutputStream();
                InputStream in = s.getInputStream();

                final LocalSocket readerSock = s;
                Thread cmdReader = new Thread(() -> {
                    byte[] cmdBuf = new byte[16];
                    try {
                        while (running) {
                            int got = 0;
                            while (got < 16) {
                                int r = in.read(cmdBuf, got, 16 - got);
                                if (r <= 0) return;
                                got += r;
                            }
                            ByteBuffer cb = ByteBuffer.wrap(cmdBuf).order(ByteOrder.LITTLE_ENDIAN);
                            int magic = cb.getInt();
                            int seq = cb.getInt();
                            int op = cb.getInt();
                            if (magic == WIFI_CMD_MAGIC && op == 1) {
                                refreshAll();
                                refreshScans(seq);
                            }
                        }
                    } catch (IOException ignored) {
                    } finally {
                        closeQuiet(readerSock);
                        synchronized (wifiLock) { wifiLock.notifyAll(); }
                    }
                }, "vr-wifi-cmd");
                cmdReader.setDaemon(true);
                cmdReader.start();

                synchronized (wifiLock) {
                    wifiDirty = true;
                    scansDirty = true;
                }
                while (running && wifiSock == s) {
                    byte[] rep = null;
                    byte[] scn = null;
                    synchronized (wifiLock) {
                        while (running && !wifiDirty && !scansDirty && wifiSock == s) {
                            try { wifiLock.wait(2000); } catch (InterruptedException ignored) { break; }
                        }
                        if (!running || wifiSock != s) break;
                        if (wifiDirty) { rep = latestWifiReport; wifiDirty = false; }
                        if (scansDirty) { scn = latestWifiScans; scansDirty = false; }
                    }
                    if (rep != null) { out.write(rep); out.flush(); }
                    if (scn != null) { out.write(scn); out.flush(); }
                }
            } catch (IOException ignored) {
                sleepQuiet(250);
            } finally {
                if (wifiSock == s) wifiSock = null;
                closeQuiet(s);
            }
        }
    }

    private void publishBattery(Intent i) {
        int level = i.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
        int scale = i.getIntExtra(BatteryManager.EXTRA_SCALE, 100);
        if (level < 0 || scale <= 0) return;
        int percent = Math.max(0, Math.min(100, (level * 100) / scale));
        int status = i.getIntExtra(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_DISCHARGING);
        if (status < 1 || status > 5) status = BatteryManager.BATTERY_STATUS_DISCHARGING;
        int plugged = Math.max(0, i.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0));
        int present = i.getBooleanExtra(BatteryManager.EXTRA_PRESENT, true) ? 1 : 0;
        int temp = Math.max(-2731, Math.min(2000, i.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 250)));
        int voltage = Math.max(0, Math.min(100000, i.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 4000)));
        int current = 0;
        int charge = -1;
        BatteryManager bm = app.getSystemService(BatteryManager.class);
        if (bm != null) {
            int ua = bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW);
            if (ua != Integer.MIN_VALUE) {
                current = Math.abs(ua / 1000);
                if (status != BatteryManager.BATTERY_STATUS_CHARGING) current = -current;
                current = Math.max(-100000, Math.min(100000, current));
            }
            int uah = bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER);
            if (uah != Integer.MIN_VALUE && uah > 0) charge = uah / 1000;
        }
        int cycles = (Build.VERSION.SDK_INT >= 34) ? i.getIntExtra(BatteryManager.EXTRA_CYCLE_COUNT, -1) : -1;

        ByteBuffer bb = ByteBuffer.allocate(40).order(ByteOrder.LITTLE_ENDIAN);
        bb.putInt(BATTERY_MAGIC);
        bb.putInt(percent);
        bb.putInt(status);
        bb.putInt(plugged);
        bb.putInt(present);
        bb.putInt(temp);
        bb.putInt(voltage);
        bb.putInt(current);
        bb.putInt(charge);
        bb.putInt(cycles);

        synchronized (batLock) {
            latestBattery = bb.array();
            batDirty = true;
            batLock.notifyAll();
        }
    }

    private void batteryLoop() {
        while (running) {
            LocalSocket s = null;
            try {
                s = new LocalSocket();
                s.connect(new LocalSocketAddress(batterySockFile.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
                batSock = s;
                OutputStream out = s.getOutputStream();
                synchronized (batLock) { batDirty = true; }
                while (running && batSock == s) {
                    byte[] pkt = null;
                    synchronized (batLock) {
                        while (running && !batDirty && batSock == s) {
                            try { batLock.wait(2000); } catch (InterruptedException ignored) { break; }
                        }
                        if (!running || batSock != s) break;
                        pkt = latestBattery;
                        batDirty = false;
                    }
                    if (pkt != null) { out.write(pkt); out.flush(); }
                }
            } catch (IOException ignored) {
                sleepQuiet(250);
            } finally {
                if (batSock == s) batSock = null;
                closeQuiet(s);
            }
        }
    }

    private static final class ScanEntryData {
        int rssi;
        int freq;
        byte sec;
        byte[] ssid;
        byte[] bssid;
    }

    private static byte parseCapsSecurity(String caps) {
        if (caps == null) return SEC_UNKNOWN;
        if (caps.contains("SAE") || caps.contains("WPA3")) return SEC_WPA3_SAE;
        if (caps.contains("EAP")) return SEC_EAP;
        if (caps.contains("WPA2") || caps.contains("RSN") || caps.contains("WPA") || caps.contains("PSK")) {
            return SEC_WPA2_PSK;
        }
        if (caps.contains("WEP")) return SEC_WEP;
        return SEC_OPEN;
    }

    private static byte[] parseMac(String s) {
        if (s == null || s.length() < 17 || "02:00:00:00:00:00".equals(s)) return null;
        String[] parts = s.split(":");
        if (parts.length != 6) return null;
        byte[] out = new byte[6];
        try {
            for (int i = 0; i < 6; ++i) out[i] = (byte) Integer.parseInt(parts[i], 16);
            return out;
        } catch (NumberFormatException e) {
            return null;
        }
    }

    private static void closeQuiet(LocalSocket s) {
        if (s != null) {
            try { s.close(); } catch (IOException ignored) {}
        }
    }

    private static void sleepQuiet(long ms) {
        try { Thread.sleep(ms); } catch (InterruptedException ignored) {
            Thread.currentThread().interrupt();
        }
    }
}
