// SPDX-License-Identifier: GPL-3.0-or-later

package dev.visiondroid.vr;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.StatFs;
import android.text.InputType;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.util.Locale;

/**
 * Native Quest 3 Horizon OS 2D panel setup wizard for one-click on-headset visionOS deployment.
 * Supports resumable Apple CDN partial downloads, zero-copy local .ipsw selection via SAF,
 * bundled libfwprep.so unpacking/patching, permission setup, and crash log inspection.
 */
public final class SetupActivity extends Activity {
    private static final int REQ_PICK_IPSW = 1001;
    private static final int REQ_WIFI_PERM = 1002;

    // Shared active task state survives Horizon OS window resizes / Activity recreation.
    private static final Object TASK_LOCK = new Object();
    private static final VisionFirmwareDownloader.Status DL_STATUS = new VisionFirmwareDownloader.Status();
    private static final VisionFirmwareInstaller.Status INST_STATUS = new VisionFirmwareInstaller.Status();
    private static volatile boolean taskRunning;
    private static volatile boolean taskIsInstallPhase;
    private static volatile VisionFirmwareDownloader activeDownloader;
    private static volatile VisionFirmwareInstaller activeInstaller;

    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private VrStandaloneHost host;

    private TextView badgeView;
    private TextView checkSummaryView;
    private TextView progressTitleView;
    private TextView progressDetailView;
    private ProgressBar progressBar;
    private EditText urlInput;
    private Button btnDownloadInstall;
    private Button btnPickLocal;
    private Button btnStopTask;
    private Button btnClearCache;
    private Button btnLaunchVr;
    private Button btnDisplayLink;
    private Button btnGrantWifi;
    private Button btnViewLogs;

    private final Runnable uiTicker = new Runnable() {
        @Override
        public void run() {
            refreshUi();
            uiHandler.postDelayed(this, taskRunning ? 350L : 1200L);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        host = new VrStandaloneHost(this);
        setContentView(buildUi());
        refreshUi();
    }

    @Override
    protected void onResume() {
        super.onResume();
        uiHandler.removeCallbacks(uiTicker);
        uiHandler.post(uiTicker);
    }

    @Override
    protected void onPause() {
        uiHandler.removeCallbacks(uiTicker);
        super.onPause();
    }

    private View buildUi() {
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(0xFF0B0F17);
        scroll.setFillViewport(true);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(24);
        root.setPadding(pad, pad, pad, pad);
        scroll.addView(root, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // Header row
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        LinearLayout titleCol = new LinearLayout(this);
        titleCol.setOrientation(LinearLayout.VERTICAL);
        TextView title = makeText("iDroid Quest 3 · visionOS 安装向导", 22, 0xFFF5F7FA, true);
        TextView subtitle = makeText("独立头显固件下载、本地 IPSW 解包与运行诊断（" + VisionFirmware.SYSTEM_LABEL + "）",
                13, 0xFF9AA7BD, false);
        titleCol.addView(title);
        titleCol.addView(subtitle);
        header.addView(titleCol, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        badgeView = makeText("检查中", 13, Color.WHITE, true);
        badgeView.setPadding(dp(12), dp(6), dp(12), dp(6));
        badgeView.setBackground(roundRect(0xFF2B3A55, 16));
        header.addView(badgeView);
        root.addView(header);
        root.addView(spacer(16));

        // Card 1: Environment & storage checks
        LinearLayout envCard = makeCard();
        envCard.addView(makeText("1. 环境与存储检查", 16, 0xFFEAF0FA, true));
        envCard.addView(spacer(8));
        checkSummaryView = makeText("", 13, 0xFFC5D0E3, false);
        checkSummaryView.setLineSpacing(dp(4), 1.0f);
        envCard.addView(checkSummaryView);
        envCard.addView(spacer(10));
        btnGrantWifi = makeButton("授予 Wi-Fi 定位权限（显示真实 SSID）", 0xFF26344B, 0xFFEAF0FA);
        btnGrantWifi.setOnClickListener(v -> requestPermissions(
                new String[]{Manifest.permission.ACCESS_FINE_LOCATION, Manifest.permission.ACCESS_COARSE_LOCATION},
                REQ_WIFI_PERM));
        envCard.addView(btnGrantWifi);
        root.addView(envCard);
        root.addView(spacer(14));

        // Card 2: Firmware download & install
        LinearLayout fwCard = makeCard();
        fwCard.addView(makeText("2. 一键获取并部署 visionOS 固件", 16, 0xFFEAF0FA, true));
        fwCard.addView(spacer(6));
        fwCard.addView(makeText(
                "本应用不含任何 Apple 软件。在线模式直接从 Apple 官方 CDN 按需断点续传所需镜像（约 11.5 GB），"
                        + "也可直接选用头显本机已存的 .ipsw 文件零拷贝解包。",
                12.5f, 0xFF9AA7BD, false));
        fwCard.addView(spacer(10));

        fwCard.addView(makeText("IPSW 下载地址（默认官方 Apple CDN，可替换为局域网镜像）", 12, 0xFF8FA0BC, false));
        fwCard.addView(spacer(4));
        urlInput = new EditText(this);
        urlInput.setText(VisionFirmware.DEFAULT_IPSW_URL);
        urlInput.setSingleLine(true);
        urlInput.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        urlInput.setTextColor(0xFFEAF0FA);
        urlInput.setHintTextColor(0xFF6B7991);
        urlInput.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        urlInput.setPadding(dp(12), dp(10), dp(12), dp(10));
        urlInput.setBackground(roundRect(0xFF101622, 10));
        fwCard.addView(urlInput);
        fwCard.addView(spacer(12));

        LinearLayout actionRow = new LinearLayout(this);
        actionRow.setOrientation(LinearLayout.HORIZONTAL);
        btnDownloadInstall = makeButton("一键在线下载并安装", 0xFF1F6FEB, Color.WHITE);
        btnDownloadInstall.setOnClickListener(v -> startOnlineDownloadAndInstall());
        btnPickLocal = makeButton("选择本地 .ipsw 安装", 0xFF283A57, 0xFFF0F6FF);
        btnPickLocal.setOnClickListener(v -> pickLocalIpsw());
        LinearLayout.LayoutParams lp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        lp1.rightMargin = dp(8);
        LinearLayout.LayoutParams lp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        actionRow.addView(btnDownloadInstall, lp1);
        actionRow.addView(btnPickLocal, lp2);
        fwCard.addView(actionRow);
        fwCard.addView(spacer(10));

        LinearLayout secondaryRow = new LinearLayout(this);
        secondaryRow.setOrientation(LinearLayout.HORIZONTAL);
        btnStopTask = makeButton("暂停 / 取消当前任务", 0xFF6E2B33, Color.WHITE);
        btnStopTask.setOnClickListener(v -> stopActiveTask());
        btnClearCache = makeButton("清理下载缓存", 0xFF232C3D, 0xFFC5D0E3);
        btnClearCache.setOnClickListener(v -> {
            VisionFirmwareDownloader.clearDownloads(host.homeDir());
            DL_STATUS.phase = VisionFirmwareDownloader.Phase.IDLE;
            DL_STATUS.done = 0;
            DL_STATUS.error = null;
            refreshUi();
        });
        LinearLayout.LayoutParams sp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        sp1.rightMargin = dp(8);
        LinearLayout.LayoutParams sp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        secondaryRow.addView(btnStopTask, sp1);
        secondaryRow.addView(btnClearCache, sp2);
        fwCard.addView(secondaryRow);
        fwCard.addView(spacer(12));

        progressTitleView = makeText("等待操作", 13.5f, 0xFFEAF0FA, true);
        progressDetailView = makeText("", 12.5f, 0xFF9AA7BD, false);
        progressBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        progressBar.setMax(1000);
        progressBar.setProgress(0);
        fwCard.addView(progressTitleView);
        fwCard.addView(spacer(4));
        fwCard.addView(progressBar, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(10)));
        fwCard.addView(spacer(6));
        fwCard.addView(progressDetailView);
        root.addView(fwCard);
        root.addView(spacer(14));

        // Card 3: Launch & diagnostics
        LinearLayout launchCard = makeCard();
        launchCard.addView(makeText("3. 启动与诊断", 16, 0xFFEAF0FA, true));
        launchCard.addView(spacer(10));

        btnLaunchVr = makeButton("启动 visionOS（沉浸模式）", 0xFF1E8E5A, Color.WHITE);
        btnLaunchVr.setOnClickListener(v -> launchVr(false));
        launchCard.addView(btnLaunchVr);
        launchCard.addView(spacer(8));

        LinearLayout diagRow = new LinearLayout(this);
        diagRow.setOrientation(LinearLayout.HORIZONTAL);
        btnDisplayLink = makeButton("仅进入 PC / 外部显示模式", 0xFF232C3D, 0xFFD7E0F0);
        btnDisplayLink.setOnClickListener(v -> launchVr(true));
        btnViewLogs = makeButton("查看运行 / 崩溃日志", 0xFF232C3D, 0xFFD7E0F0);
        btnViewLogs.setOnClickListener(v -> showLogsDialog());
        LinearLayout.LayoutParams dp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        dp1.rightMargin = dp(8);
        LinearLayout.LayoutParams dp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        diagRow.addView(btnDisplayLink, dp1);
        diagRow.addView(btnViewLogs, dp2);
        launchCard.addView(diagRow);
        root.addView(launchCard);

        return scroll;
    }

    private void startOnlineDownloadAndInstall() {
        if (taskRunning) return;
        if (!VisionFirmwareInstaller.hasFwprep(this)) {
            showAlert("缺少内置安装器", "当前 APK 未打包 libfwprep.so 或 libikernel.so，请使用完整独立版 APK。");
            return;
        }
        long free = availableBytes();
        long alreadyDownloaded = VisionFirmwareDownloader.downloadedBytes(host.homeDir());
        long need = Math.max(VisionFirmware.MIN_FREE_LOCAL_BYTES,
                VisionFirmware.MIN_FREE_ONLINE_BYTES - alreadyDownloaded);
        if (free < need) {
            showAlert("存储空间不足", "当前可用空间 " + VisionFirmware.formatBytes(free)
                    + "，建议至少预留 " + VisionFirmware.formatBytes(need) + " 再开始在线下载与解包。");
            return;
        }

        final String url = urlInput.getText().toString().trim();
        synchronized (TASK_LOCK) {
            if (taskRunning) return;
            taskRunning = true;
            taskIsInstallPhase = false;
            DL_STATUS.error = null;
            INST_STATUS.error = null;
            INST_STATUS.phase = VisionFirmwareInstaller.Phase.IDLE;
        }
        refreshUi();

        new Thread(() -> {
            try {
                if (!VisionFirmwareDownloader.isDownloaded(host.homeDir())) {
                    VisionFirmwareDownloader dl = new VisionFirmwareDownloader(host.homeDir(), url, DL_STATUS);
                    activeDownloader = dl;
                    boolean ok = dl.run();
                    activeDownloader = null;
                    if (!ok) return;
                } else {
                    DL_STATUS.phase = VisionFirmwareDownloader.Phase.DONE;
                    DL_STATUS.done = VisionFirmware.downloadTotalBytes();
                }

                taskIsInstallPhase = true;
                VisionFirmwareInstaller installer = new VisionFirmwareInstaller(
                        getApplicationContext(), host.homeDir(), null, INST_STATUS);
                activeInstaller = installer;
                installer.run();
                activeInstaller = null;
            } finally {
                activeDownloader = null;
                activeInstaller = null;
                taskRunning = false;
                uiHandler.post(this::refreshUi);
            }
        }, "visionos-online-setup").start();
    }

    private void pickLocalIpsw() {
        if (taskRunning) return;
        if (!VisionFirmwareInstaller.hasFwprep(this)) {
            showAlert("缺少内置安装器", "当前 APK 未打包 libfwprep.so 或 libikernel.so，请使用完整独立版 APK。");
            return;
        }
        long free = availableBytes();
        if (free < VisionFirmware.MIN_FREE_LOCAL_BYTES) {
            showAlert("存储空间不足", "当前可用空间 " + VisionFirmware.formatBytes(free)
                    + "，本地 IPSW 解包建议至少预留 " + VisionFirmware.formatBytes(VisionFirmware.MIN_FREE_LOCAL_BYTES) + "。");
            return;
        }
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        startActivityForResult(intent, REQ_PICK_IPSW);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_PICK_IPSW && resultCode == RESULT_OK && data != null && data.getData() != null) {
            startLocalInstall(data.getData());
        }
    }

    private void startLocalInstall(Uri uri) {
        synchronized (TASK_LOCK) {
            if (taskRunning) return;
            taskRunning = true;
            taskIsInstallPhase = true;
            INST_STATUS.error = null;
            DL_STATUS.error = null;
        }
        refreshUi();

        new Thread(() -> {
            try {
                VisionFirmwareInstaller installer = new VisionFirmwareInstaller(
                        getApplicationContext(), host.homeDir(), uri, INST_STATUS);
                activeInstaller = installer;
                installer.run();
                activeInstaller = null;
            } finally {
                activeInstaller = null;
                taskRunning = false;
                uiHandler.post(this::refreshUi);
            }
        }, "visionos-local-setup").start();
    }

    private void stopActiveTask() {
        VisionFirmwareDownloader dl = activeDownloader;
        if (dl != null) dl.stop();
        VisionFirmwareInstaller inst = activeInstaller;
        if (inst != null) inst.stop();
        refreshUi();
    }

    private void launchVr(boolean displayLinkOnly) {
        Intent intent = new Intent(this, VrActivity.class);
        if (displayLinkOnly) {
            intent.putExtra(VrActivity.EXTRA_FORCE_DISPLAY_LINK, true);
        }
        startActivity(intent);
        finish();
    }

    private void refreshUi() {
        boolean hasRoot = host.hasRootfs();
        boolean hasLibs = host.hasNativeLibs();
        boolean hasFwprep = VisionFirmwareInstaller.hasFwprep(this);
        boolean ready = host.isStandaloneReady();
        boolean wifiPerm = checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                == PackageManager.PERMISSION_GRANTED;
        long free = availableBytes();
        long cached = VisionFirmwareDownloader.downloadedBytes(host.homeDir());

        StringBuilder env = new StringBuilder();
        env.append(hasLibs ? "✓ 独立运行时库就绪（ikernel / gpu-host / reims-vgpu / Turnip）\n"
                : "✗ 缺少部分独立原生库，请确认安装了完整版 APK\n");
        env.append(hasFwprep ? "✓ 内置固件准备工具 libfwprep.so 就绪\n"
                : "✗ 未内置 libfwprep.so（仅支持外部导入 rootfs）\n");
        env.append(hasRoot ? "✓ visionOS 根文件系统已就绪（files/visionos/root）\n"
                : "• visionOS 根文件系统尚未部署\n");
        env.append("• 头显可用存储：").append(VisionFirmware.formatBytes(free))
                .append(free >= VisionFirmware.MIN_FREE_ONLINE_BYTES ? "（满足在线下载与解包）"
                        : (free >= VisionFirmware.MIN_FREE_LOCAL_BYTES ? "（满足本地 IPSW 零拷贝安装）" : "（空间偏紧）"));
        if (cached > 0) {
            env.append("\n• 已缓存固件分片：").append(VisionFirmware.formatBytes(cached))
                    .append(" / ").append(VisionFirmware.formatBytes(VisionFirmware.downloadTotalBytes()));
        }
        checkSummaryView.setText(env.toString());
        btnGrantWifi.setVisibility(wifiPerm ? View.GONE : View.VISIBLE);

        // Badge + progress display
        if (taskRunning) {
            if (taskIsInstallPhase) {
                setBadge("解包配置中", 0xFF8B5CF6);
                long done = INST_STATUS.doneWeight;
                long total = Math.max(1L, INST_STATUS.totalWeight);
                int permille = (int) Math.min(1000L, (done * 1000L) / total);
                progressBar.setProgress(permille);
                progressTitleView.setText(String.format(Locale.US, "正在部署系统 · %.1f%%", permille / 10.0));
                String eta = "";
                double elapsedSec = (System.nanoTime() - INST_STATUS.startedNs) / 1e9;
                if (elapsedSec >= 8 && done > total / 100 && done < total) {
                    long left = (long) (elapsedSec * (total - done) / done);
                    eta = " · 预计剩余 " + VisionFirmware.formatDuration(left);
                }
                progressDetailView.setText(INST_STATUS.stepLabel + eta);
            } else {
                setBadge("下载中", 0xFF1F6FEB);
                long done = DL_STATUS.done;
                long total = Math.max(1L, DL_STATUS.total);
                int permille = (int) Math.min(1000L, (done * 1000L) / total);
                progressBar.setProgress(permille);
                progressTitleView.setText(String.format(Locale.US, "正在下载固件 · %.1f%%（%s / %s）",
                        permille / 10.0, VisionFirmware.formatBytes(done), VisionFirmware.formatBytes(total)));
                StringBuilder det = new StringBuilder(DL_STATUS.detail);
                if (DL_STATUS.speedBytesPerSec > 1024) {
                    det.append(" · ").append(VisionFirmware.formatBytes((long) DL_STATUS.speedBytesPerSec)).append("/s");
                    long left = (long) ((total - done) / DL_STATUS.speedBytesPerSec);
                    det.append(" · 预计剩余 ").append(VisionFirmware.formatDuration(left));
                }
                progressDetailView.setText(det.toString());
            }
        } else if (INST_STATUS.phase == VisionFirmwareInstaller.Phase.FAILED && INST_STATUS.error != null) {
            setBadge("安装失败", 0xFFC93B3B);
            progressTitleView.setText("固件安装中断");
            progressDetailView.setText(INST_STATUS.error);
        } else if (DL_STATUS.phase == VisionFirmwareDownloader.Phase.FAILED && DL_STATUS.error != null) {
            setBadge("下载失败", 0xFFC93B3B);
            progressTitleView.setText("固件下载失败");
            progressDetailView.setText(DL_STATUS.error);
        } else if (ready) {
            setBadge("已就绪", 0xFF1E8E5A);
            progressBar.setProgress(1000);
            progressTitleView.setText("visionOS 独立环境已准备完毕");
            progressDetailView.setText("点击下方「启动 visionOS」即可直接进入 OpenXR 空间桌面。");
        } else if (DL_STATUS.phase == VisionFirmwareDownloader.Phase.PAUSED || cached > 0) {
            setBadge("可续传", 0xFFB8791F);
            int permille = (int) Math.min(1000L, (cached * 1000L) / Math.max(1L, VisionFirmware.downloadTotalBytes()));
            progressBar.setProgress(permille);
            progressTitleView.setText("已暂停下载 · 支持断点续传");
            progressDetailView.setText("再次点击「一键在线下载并安装」将从已下载分片继续。");
        } else {
            setBadge("待部署", 0xFF33415C);
            progressBar.setProgress(0);
            progressTitleView.setText("尚未部署 visionOS 固件");
            progressDetailView.setText("选择「一键在线下载并安装」或「选择本地 .ipsw 安装」。");
        }

        btnDownloadInstall.setEnabled(!taskRunning && hasFwprep);
        btnDownloadInstall.setText(cached > 0 ? "继续下载并安装" : (hasRoot ? "重新下载并覆盖安装" : "一键在线下载并安装"));
        btnPickLocal.setEnabled(!taskRunning && hasFwprep);
        urlInput.setEnabled(!taskRunning);
        btnStopTask.setEnabled(taskRunning);
        btnStopTask.setVisibility(taskRunning ? View.VISIBLE : View.GONE);
        btnClearCache.setEnabled(!taskRunning && cached > 0);
        btnLaunchVr.setEnabled(!taskRunning && ready);
        btnLaunchVr.setAlpha((!taskRunning && ready) ? 1.0f : 0.45f);
        btnDisplayLink.setEnabled(!taskRunning);
    }

    private void showLogsDialog() {
        File logsDir = host.logsDir();
        String[] names = {"fwprep.log", "last-crash-gpu.log", "last-crash-kernel.log", "gpu.log", "kernel.log"};
        StringBuilder sb = new StringBuilder();
        for (String name : names) {
            File f = new File(logsDir, name);
            if (!f.isFile() || f.length() == 0) continue;
            sb.append("=== ").append(name).append(" (").append(VisionFirmware.formatBytes(f.length())).append(") ===\n");
            sb.append(readTail(f, 3500)).append("\n\n");
        }
        if (sb.length() == 0) sb.append("暂无日志文件（位于 files/visionos/logs/）。");
        TextView tv = makeText(sb.toString(), 11.5f, 0xFFEAF0FA, false);
        tv.setTypeface(Typeface.MONOSPACE);
        tv.setPadding(dp(16), dp(12), dp(16), dp(12));
        ScrollView sv = new ScrollView(this);
        sv.addView(tv);
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle("运行与崩溃日志（末尾节选）")
                .setView(sv)
                .setPositiveButton("关闭", null)
                .show();
    }

    private void showAlert(String title, String message) {
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle(title)
                .setMessage(message)
                .setPositiveButton("知道了", null)
                .show();
    }

    private static String readTail(File f, int maxBytes) {
        try (RandomAccessFile raf = new RandomAccessFile(f, "r")) {
            long len = raf.length();
            long start = Math.max(0L, len - maxBytes);
            raf.seek(start);
            byte[] buf = new byte[(int) (len - start)];
            raf.readFully(buf);
            return new String(buf, StandardCharsets.UTF_8).trim();
        } catch (IOException e) {
            return "(读取失败: " + e.getMessage() + ")";
        }
    }

    private long availableBytes() {
        try {
            StatFs sf = new StatFs(getFilesDir().getPath());
            return sf.getAvailableBytes();
        } catch (Throwable ignored) {
            return 0L;
        }
    }

    private void setBadge(String text, int color) {
        badgeView.setText(text);
        badgeView.setBackground(roundRect(color, 16));
    }

    private LinearLayout makeCard() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        int p = dp(16);
        card.setPadding(p, p, p, p);
        card.setBackground(roundRect(0xFF151C2A, 14));
        return card;
    }

    private TextView makeText(String text, float sp, int color, boolean bold) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(color);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        if (bold) tv.setTypeface(Typeface.DEFAULT_BOLD);
        return tv;
    }

    private Button makeButton(String text, int bgColor, int textColor) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextColor(textColor);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setBackground(roundRect(bgColor, 10));
        b.setPadding(dp(14), dp(12), dp(14), dp(12));
        return b;
    }

    private GradientDrawable roundRect(int fill, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setCornerRadius(dp(radiusDp));
        return d;
    }

    private View spacer(int heightDp) {
        View v = new View(this);
        v.setLayoutParams(new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(heightDp)));
        return v;
    }

    private int dp(int value) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, value, getResources().getDisplayMetrics()));
    }
}
