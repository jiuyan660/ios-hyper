package com.ioshyper.switchios;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.res.ColorStateList;
import android.content.res.Configuration;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Insets;
import android.graphics.Outline;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RecordingCanvas;
import android.graphics.RectF;
import android.graphics.RenderEffect;
import android.graphics.RenderNode;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.VelocityTracker;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.ViewGroup;
import android.view.ViewOutlineProvider;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.animation.DecelerateInterpolator;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.OverScroller;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;

/*
 * HyperOS <-> iOS 27 Root Toolbox for Xiaomi 17 Pro Max (popsicle)
 * Author: Miles
 * v3.2:
 *  - Removed navWrap wrapper & bottomEdgeScrim so glassPill casts its soft shadow directly on full-screen rootFrame (zero horizontal shadow cut/seam)
 *  - Lowered gesture-mode floating bottom margin to 15dp (sits 4dp cleanly above the gesture bar with soft 8dp shadow)
 * v3.1:
 *  - Fixed HyperOS edge-to-edge floating glass bottom bar (no double-lifted chin, no split seam, true translucent blur)
 *  - Logs now keep at most 4 rounds (matching Boot images), auto-pruning older log rounds and pairing .bin + FG per row
 * v3.0:
 *  - Streamlined Logs Center to 2 primary buttons: "Extract Latest Log" & "Export Selected Log"
 *  - Expanded extracted logs list (matching Boot images list) with per-file single-file "Share" (WeChat friendly) and "Clean Logs"
 *  - Bounded log terminal height so it never extends under the floating bottom navigation bar
 * v2.9:
 *  - Fixed SwipePager intercepting horizontal swipes on log category chips and log viewer (canScrollHorizontal + nested touch handling)
 *  - Streamlined Logs Center controls from 8 buttons into 2 clean rows + "More..." action sheet
 * v2.8:
 *  - Added Fingerprint (gfus/qtee_sm8850), Infrared (hakios-ir), and 2FA/AWDL/CarPlay log chips
 *  - Summary highlights latest gfus_summary, hakios-ir probe, and iOS hakios-diag summary
 *  - Added 1-tap "Copy FP+IR Report" button in Logs Center
 * v2.7:
 *  - Separated Dual-Boot Switch, boot_b Flasher, and Logs into dedicated tabs
 *  - Android frosted-glass floating bottom navigation bar with live RenderNode blur
 *    and default edge-to-edge gesture bar (pill) inset adaptation
 *  - Ordered quick-pick image paths: (1) Download, (2) Download/WeiXin, (3) Download/MiShare
 *  - Auto-scans those 3 folders on launch for the newest non-backup boot image
 *  - Merges App runtime log into exported iOS logs (full .txt, share bundle, category export)
 *  - Adds live "App Log" chip inside Logs viewer
 */
public class MainActivity extends Activity {
    private static final int REQ_PICK_IMG = 1001;
    private static final long BOOT_B_SIZE = 100663296L; // 96 MiB
    private static final String LOG_EXPORT_DIR = "/sdcard/Documents";
    private static final String DOWNLOAD_DIR = "/sdcard/Download";
    private static final String PREFS_NAME = "ios_hyper_prefs";
    private static final String KEY_DARK_MODE = "dark_mode";
    private static final String APP_VERSION = "v3.2";
    private static final int MAX_LOG_ROUNDS = 4;

    private static final int TAB_SWITCH = 0;
    private static final int TAB_FLASH = 1;
    private static final int TAB_LOGS = 2;

    private static final int NAV_HEIGHT_DP = 62;
    private static final int NAV_BOTTOM_EXTRA_DP = 6;
    private static final int CONTENT_NAV_GAP_DP = 14;

    // Theme palette
    private boolean darkMode = true;
    private boolean isZh = true;
    private int bgPage, bgCard, bgCardAlt, bgTerm, border;
    private int textPri, textSec, textTerm;
    private int accent, green, amber, red, violet;
    private int onAccent, onGreen, onAmber, rippleColor;

    // Navigation & glass chrome
    private int activeTab = TAB_SWITCH;
    private int insetTop = 0;
    private int insetBottom = 0;
    private int insetBottomTappable = 0;
    private int insetLeft = 0;
    private int insetRight = 0;

    private FrameLayout rootFrame;
    private SwipePager pageHost;
    private ScrollView[] pages = new ScrollView[3];
    private LinearLayout[] pageContents = new LinearLayout[3];
    private View topEdgeScrim;
    private FrameLayout glassPill;
    private GlassBackdropView glassBackdrop;
    private View activeIndicator;
    private NavIconView[] navIcons = new NavIconView[3];
    private TextView[] navLabels = new TextView[3];
    private LinearLayout[] navItems = new LinearLayout[3];
    private LinearLayout tabRow;

    // Live UI references (per theme build)
    private final List<TextView> slotBadges = new ArrayList<>();
    private final List<TextView> rootBadges = new ArrayList<>();
    private TextView tvHomeLatestImg;
    private Button btnHomeFlashLatest;
    private TextView tvFlashLatestTitle;
    private TextView tvFlashLatestMeta;
    private Button btnFlashLatestAction;
    private LinearLayout flashRecentList;
    private LinearLayout logFilesList;
    private TextView tvLogMetaInfo;
    private TextView tvLogView;
    private LinearLayout chipRow;
    private final List<TextView> chips = new ArrayList<>();

    private static class LogFileEntry {
        final String path;
        final String name;
        final long sizeBytes;
        final String dateStr;
        final String pairedFgPath;
        final String pairedFgName;
        LogFileEntry(String path, String name, long sizeBytes, String dateStr,
                     String pairedFgPath, String pairedFgName) {
            this.path = path;
            this.name = name;
            this.sizeBytes = sizeBytes;
            this.dateStr = dateStr;
            this.pairedFgPath = pairedFgPath;
            this.pairedFgName = pairedFgName;
        }
    }
    private final List<LogFileEntry> scannedLogs = new ArrayList<>();

    // Cached state preserved across theme/locale rebuilds
    private boolean busy = false;
    private String currentSlot = "?";
    private boolean rootOk = false;
    private boolean rootChecked = false;
    private String lastStatusMsg = "";
    private int lastStatusKind = 1; // 0=accent, 1=green, 2=amber, 3=red
    private LogParser.ParsedLog parsedLog = null;
    private File lastLogBin = null;
    private String lastHyperFg = "";
    private int currentCat = 0;
    private final StringBuilder appLogBuf = new StringBuilder();
    private File appLogFile = null;

    // Scanned boot images across the 3 folders (auto-polled every 5s on Home)
    private static final long AUTO_SCAN_INTERVAL_MS = 5000L;
    private final Handler autoScanHandler = new Handler(Looper.getMainLooper());
    private boolean autoScanActive = false;
    private String lastScanSignature = "";
    private final Runnable autoScanRunnable = new Runnable() {
        @Override
        public void run() {
            if (!autoScanActive) return;
            if (!busy && !scanning && activeTab == TAB_SWITCH) {
                scanBootImages(false, true);
            }
            autoScanHandler.postDelayed(this, AUTO_SCAN_INTERVAL_MS);
        }
    };
    private boolean scanDone = false;
    private boolean scanning = false;
    private String resolvedDir1 = DOWNLOAD_DIR;
    private String resolvedDir2 = DOWNLOAD_DIR + "/WeiXin";
    private String resolvedDir3 = DOWNLOAD_DIR + "/MiShare";
    private final List<BootImageCandidate> scannedImages = new ArrayList<>();
    private BootImageCandidate latestBootImg = null;

    private static class BootImageCandidate {
        final int priority;      // 1=Download, 2=WeiXin, 3=MiShare
        final long mtimeEpoch;
        final long sizeBytes;
        final String dateStr;
        final String sourceLabel;
        final String path;
        final String name;
        final boolean isBootName;
        final boolean isBackup;
        final boolean isExactSize;

        BootImageCandidate(int priority, long mtimeEpoch, long sizeBytes, String dateStr,
                           String sourceLabel, String path) {
            this.priority = priority;
            this.mtimeEpoch = mtimeEpoch;
            this.sizeBytes = sizeBytes;
            this.dateStr = dateStr;
            this.sourceLabel = sourceLabel;
            this.path = path;
            this.name = new File(path).getName();
            String lower = this.name.toLowerCase(Locale.US);
            this.isBootName = lower.contains("boot");
            this.isBackup = lower.contains("backup");
            this.isExactSize = (sizeBytes == BOOT_B_SIZE);
        }
    }

    private String t(String zh, String en) {
        return isZh ? zh : en;
    }

    private void detectLocale() {
        String lang = Locale.getDefault().getLanguage();
        isZh = "zh".equalsIgnoreCase(lang);
    }

    private void loadThemePref() {
        SharedPreferences sp = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        if (sp.contains(KEY_DARK_MODE)) {
            darkMode = sp.getBoolean(KEY_DARK_MODE, true);
        } else {
            int uiMode = getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK;
            darkMode = (uiMode != Configuration.UI_MODE_NIGHT_NO);
        }
        applyPalette();
    }

    private void applyPalette() {
        if (darkMode) {
            bgPage = 0xFF0A0E17;
            bgCard = 0xFF141B29;
            bgCardAlt = 0xFF1B2436;
            bgTerm = 0xFF080C13;
            border = 0xFF253047;
            textPri = 0xFFF1F5F9;
            textSec = 0xFF94A3B8;
            textTerm = 0xFFCBD5E1;
            accent = 0xFF38BDF8;
            green = 0xFF22C55E;
            amber = 0xFFF59E0B;
            red = 0xFFEF4444;
            violet = 0xFFA78BFA;
            onAccent = 0xFF04131E;
            onGreen = 0xFF051B0D;
            onAmber = 0xFF1F1300;
            rippleColor = 0x33FFFFFF;
        } else {
            bgPage = 0xFFF1F5F9;
            bgCard = 0xFFFFFFFF;
            bgCardAlt = 0xFFEBF0F6;
            bgTerm = 0xFFF8FAFC;
            border = 0xFFD8E0EB;
            textPri = 0xFF0F172A;
            textSec = 0xFF64748B;
            textTerm = 0xFF1E293B;
            accent = 0xFF0284C7;
            green = 0xFF16A34A;
            amber = 0xFFD97706;
            red = 0xFFDC2626;
            violet = 0xFF7C3AED;
            onAccent = 0xFFFFFFFF;
            onGreen = 0xFFFFFFFF;
            onAmber = 0xFFFFFFFF;
            rippleColor = 0x1F0F172A;
        }
    }

    private void configureEdgeToEdgeWindow() {
        try {
            Window w = getWindow();
            if (w == null) return;
            try { w.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS); } catch (Throwable ignored) {}
            try {
                w.clearFlags(WindowManager.LayoutParams.FLAG_TRANSLUCENT_STATUS
                    | WindowManager.LayoutParams.FLAG_TRANSLUCENT_NAVIGATION);
            } catch (Throwable ignored) {}
            try { w.setDecorFitsSystemWindows(false); } catch (Throwable ignored) {}
            try { w.setStatusBarColor(Color.TRANSPARENT); } catch (Throwable ignored) {}
            try { w.setNavigationBarColor(Color.TRANSPARENT); } catch (Throwable ignored) {}
            try { w.setNavigationBarContrastEnforced(false); } catch (Throwable ignored) {}
            try { w.setStatusBarContrastEnforced(false); } catch (Throwable ignored) {}
            try {
                WindowManager.LayoutParams lp = w.getAttributes();
                if (lp != null) {
                    lp.layoutInDisplayCutoutMode =
                        WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
                    w.setAttributes(lp);
                }
            } catch (Throwable ignored) {}
        } catch (Throwable ignored) {}
    }

    private void applySystemBars() {
        try {
            Window w = getWindow();
            if (w == null) return;
            try { w.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS); } catch (Throwable ignored) {}
            try {
                w.clearFlags(WindowManager.LayoutParams.FLAG_TRANSLUCENT_STATUS
                    | WindowManager.LayoutParams.FLAG_TRANSLUCENT_NAVIGATION);
            } catch (Throwable ignored) {}
            try { w.setDecorFitsSystemWindows(false); } catch (Throwable ignored) {}
            try { w.setStatusBarColor(Color.TRANSPARENT); } catch (Throwable ignored) {}
            try { w.setNavigationBarColor(Color.TRANSPARENT); } catch (Throwable ignored) {}
            try { w.setNavigationBarContrastEnforced(false); } catch (Throwable ignored) {}
            try { w.setStatusBarContrastEnforced(false); } catch (Throwable ignored) {}
            try { w.setBackgroundDrawable(new ColorDrawable(bgPage)); } catch (Throwable ignored) {}
            View decor = w.peekDecorView();
            if (decor == null) return;
            try { decor.setBackgroundColor(bgPage); } catch (Throwable ignored) {}
            try {
                @SuppressWarnings("deprecation")
                int flags = View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN;
                decor.setSystemUiVisibility(flags);
            } catch (Throwable ignored) {}
            decor.post(() -> {
                try {
                    decor.setBackgroundColor(bgPage);
                    WindowInsetsController ic = w.getInsetsController();
                    if (ic != null) {
                        int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                            | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                        ic.setSystemBarsAppearance(darkMode ? 0 : mask, mask);
                    }
                    if (rootFrame != null) rootFrame.requestApplyInsets();
                } catch (Throwable ignored) {}
            });
        } catch (Throwable ignored) {}
    }

    private int statusColor(int kind) {
        switch (kind) {
            case 0: return accent;
            case 1: return green;
            case 2: return amber;
            case 3: return red;
            default: return textSec;
        }
    }

    private int dialogTheme() {
        return darkMode
            ? android.R.style.Theme_DeviceDefault_Dialog_Alert
            : android.R.style.Theme_DeviceDefault_Light_Dialog_Alert;
    }

    private void toggleTheme() {
        darkMode = !darkMode;
        getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit().putBoolean(KEY_DARK_MODE, darkMode).apply();
        applyPalette();
        rebuildUi();
    }

    private void rebuildUi() {
        setContentView(buildUi());
        applySystemBars();
        restoreCachedUiState();
        applyInsetsToLayout();
        showTab(activeTab, false);
        scheduleBackdropRefresh();
    }

    private void restoreCachedUiState() {
        if (!rootChecked) {
            updateAllBadges(t("槽位检测中…", "Checking slot…"), accent,
                t("Root 检测中…", "Checking Root…"), amber);
        } else if (!rootOk) {
            updateAllBadges(t("槽位未知", "Slot Unknown"), amber,
                t("Root 未授权", "Root Denied"), red);
        } else {
            updateAllBadges(
                t("当前槽位: ", "Slot: ") + currentSlot + ("_a".equals(currentSlot) ? " (HyperOS)" : " ⚠"),
                "_a".equals(currentSlot) ? green : red,
                t("Root 已就绪", "Root Ready"), green);
        }
        renderScanUi();
        renderLogUi();
    }

    private void showCrashScreen(Throwable err) {
        try {
            StringBuilder sb = new StringBuilder();
            sb.append(err.getClass().getName()).append(": ").append(err.getMessage()).append('\n');
            for (StackTraceElement el : err.getStackTrace()) {
                sb.append("  at ").append(el.toString()).append('\n');
            }
            Throwable cause = err.getCause();
            if (cause != null) {
                sb.append("Caused by: ").append(cause.getClass().getName()).append(": ").append(cause.getMessage()).append('\n');
                for (StackTraceElement el : cause.getStackTrace()) {
                    sb.append("  at ").append(el.toString()).append('\n');
                }
            }
            String trace = sb.toString();
            appendAppLog("FATAL:\n" + trace);

            ScrollView sv = new ScrollView(this);
            sv.setBackgroundColor(0xFF1A0E10);
            LinearLayout box = new LinearLayout(this);
            box.setOrientation(LinearLayout.VERTICAL);
            box.setPadding(dp(16), dp(42), dp(16), dp(36));

            TextView title = new TextView(this);
            title.setText("iOS-Hyper Toolbox " + APP_VERSION + " 启动异常");
            title.setTextColor(0xFFFF6B6B);
            title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
            title.setTypeface(Typeface.DEFAULT_BOLD);
            box.addView(title);

            Button copy = new Button(this);
            copy.setText("复制崩溃堆栈");
            copy.setOnClickListener(v -> {
                ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) cm.setPrimaryClip(ClipData.newPlainText("crash", trace));
                Toast.makeText(this, "已复制崩溃信息", Toast.LENGTH_SHORT).show();
            });
            box.addView(copy);

            TextView body = new TextView(this);
            body.setText(trace);
            body.setTextColor(0xFFF1F5F9);
            body.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
            body.setTypeface(Typeface.MONOSPACE);
            body.setTextIsSelectable(true);
            body.setPadding(0, dp(12), 0, 0);
            box.addView(body);

            sv.addView(box);
            setContentView(sv);
        } catch (Throwable ignored) {}
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        try { requestWindowFeature(Window.FEATURE_NO_TITLE); } catch (Throwable ignored) {}
        configureEdgeToEdgeWindow();
        initAppLog();
        try {
            detectLocale();
            loadThemePref();
            lastStatusMsg = t("就绪", "Ready");
            setContentView(buildUi());
            applySystemBars();
            showTab(activeTab, false);
            refreshStatus(false);
            loadLatestCachedLog();
        } catch (Throwable err) {
            showCrashScreen(err);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        startAutoScanLoop();
    }

    @Override
    protected void onPause() {
        stopAutoScanLoop();
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        stopAutoScanLoop();
        super.onDestroy();
    }

    private void startAutoScanLoop() {
        autoScanActive = true;
        autoScanHandler.removeCallbacks(autoScanRunnable);
        if (!busy && !scanning) {
            scanBootImages(false, scanDone);
        }
        autoScanHandler.postDelayed(autoScanRunnable, AUTO_SCAN_INTERVAL_MS);
    }

    private void stopAutoScanLoop() {
        autoScanActive = false;
        autoScanHandler.removeCallbacks(autoScanRunnable);
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        try {
            boolean prevZh = isZh;
            detectLocale();
            SharedPreferences sp = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
            boolean themeChanged = false;
            if (!sp.contains(KEY_DARK_MODE)) {
                int uiMode = newConfig.uiMode & Configuration.UI_MODE_NIGHT_MASK;
                boolean sysDark = (uiMode != Configuration.UI_MODE_NIGHT_NO);
                if (sysDark != darkMode) {
                    darkMode = sysDark;
                    applyPalette();
                    themeChanged = true;
                }
            }
            if (prevZh != isZh || themeChanged) {
                rebuildUi();
            } else {
                scheduleBackdropRefresh();
            }
        } catch (Throwable err) {
            appendAppLog("onConfigurationChanged error: " + err);
        }
    }

    private void initAppLog() {
        try {
            File shareDir = new File(getCacheDir(), "share");
            if (!shareDir.exists()) shareDir.mkdirs();
            appLogFile = new File(shareDir, "ios-hyper-app.log");
            appendAppLog("==== iOS-Hyper Toolbox " + APP_VERSION + " by Miles started ====");
        } catch (Exception ignored) {}
    }

    private synchronized void appendAppLog(String msg) {
        String ts = new SimpleDateFormat("MM-dd HH:mm:ss.SSS", Locale.US).format(new Date());
        String line = "[" + ts + "] " + msg + "\n";
        appLogBuf.append(line);
        if (appLogBuf.length() > 128 * 1024) {
            appLogBuf.delete(0, appLogBuf.length() - 64 * 1024);
        }
        if (appLogFile != null) {
            try (FileOutputStream fos = new FileOutputStream(appLogFile, true)) {
                fos.write(line.getBytes(StandardCharsets.UTF_8));
            } catch (Exception ignored) {}
        }
    }

    private synchronized String readAppLogText() {
        if (appLogFile != null && appLogFile.exists() && appLogFile.length() > 0) {
            try {
                long len = appLogFile.length();
                long maxRead = 256 * 1024;
                try (FileInputStream fis = new FileInputStream(appLogFile)) {
                    if (len > maxRead) {
                        long skip = len - maxRead;
                        while (skip > 0) {
                            long s = fis.skip(skip);
                            if (s <= 0) break;
                            skip -= s;
                        }
                    }
                    byte[] buf = new byte[(int) Math.min(len, maxRead)];
                    int off = 0;
                    while (off < buf.length) {
                        int r = fis.read(buf, off, buf.length - off);
                        if (r <= 0) break;
                        off += r;
                    }
                    String text = new String(buf, 0, off, StandardCharsets.UTF_8);
                    if (len > maxRead) {
                        return "...(truncated earlier entries, showing last 256 KB)...\n" + text;
                    }
                    return text;
                }
            } catch (Exception ignored) {}
        }
        return appLogBuf.toString();
    }

    private void exportAppLogDialog() {
        String all = readAppLogText();
        if (all.trim().isEmpty()) {
            showMsg(t("暂无 App 日志", "No App Log"), t("请先执行一次操作后再查看。", "Run an action first."));
            return;
        }
        int s = Math.max(0, all.length() - 6000);
        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(t("App 运行日志（独立查看）", "App Runtime Log (Standalone)"))
            .setMessage(all.substring(s))
            .setPositiveButton(t("复制 App 日志", "Copy App Log"), (d, w) -> {
                ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
                if (cm != null) {
                    cm.setPrimaryClip(ClipData.newPlainText("ios-hyper-app-log", all));
                    Toast.makeText(this, t("已复制 App 日志", "Copied App log"), Toast.LENGTH_SHORT).show();
                }
            })
            .setNegativeButton(t("关闭", "Close"), null)
            .show();
    }

    private int dp(int v) {
        return (int) TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    private float dpF(float v) {
        return TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    private GradientDrawable roundBg(int fill, int stroke, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setCornerRadius(dp(radiusDp));
        if (stroke != 0) d.setStroke(dp(1), stroke);
        return d;
    }

    private RippleDrawable rippleBg(int fill, int stroke, int radiusDp) {
        GradientDrawable content = roundBg(fill, stroke, radiusDp);
        GradientDrawable mask = roundBg(0xFFFFFFFF, 0, radiusDp);
        return new RippleDrawable(ColorStateList.valueOf(rippleColor), content, mask);
    }

    private LinearLayout card() {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(roundBg(bgCard, border, 22));
        c.setPadding(dp(16), dp(15), dp(16), dp(15));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(12);
        c.setLayoutParams(lp);
        return c;
    }

    private TextView label(String text, int sp, int color, boolean bold) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        tv.setTextColor(color);
        if (bold) tv.setTypeface(Typeface.DEFAULT_BOLD);
        return tv;
    }

    private TextView badge(String text, int color) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        tv.setTextColor(color);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setPadding(dp(10), dp(4), dp(10), dp(4));
        int bg = (color & 0x00FFFFFF) | (darkMode ? 0x26000000 : 0x1A000000);
        int st = (color & 0x00FFFFFF) | (darkMode ? 0x55000000 : 0x44000000);
        tv.setBackground(roundBg(bg, st, 999));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.rightMargin = dp(8);
        tv.setLayoutParams(lp);
        return tv;
    }

    private Button actionBtn(String text, int fill, int textColor, int radiusDp, Runnable onClick) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setSingleLine(true);
        b.setEllipsize(TextUtils.TruncateAt.END);
        b.setTextColor(textColor);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setElevation(0f);
        b.setStateListAnimator(null);
        b.setBackground(rippleBg(fill, fill == bgCardAlt ? border : 0, radiusDp));
        b.setPadding(dp(14), dp(10), dp(14), dp(10));
        b.setMinimumHeight(dp(44));
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setOnClickListener(v -> onClick.run());
        return b;
    }

    private LinearLayout btnRow(Button left, Button right) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(10);
        row.setLayoutParams(lp);
        LinearLayout.LayoutParams l1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        if (right != null) l1.rightMargin = dp(5);
        left.setLayoutParams(l1);
        row.addView(left);
        if (right != null) {
            LinearLayout.LayoutParams l2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            l2.leftMargin = dp(5);
            right.setLayoutParams(l2);
            row.addView(right);
        }
        return row;
    }

    private View creditItem(String index, String title, String subtitle, String url) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setBackground(rippleBg(bgCardAlt, border, 14));
        row.setPadding(dp(12), dp(10), dp(12), dp(10));
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.topMargin = dp(8);
        row.setLayoutParams(rlp);

        TextView num = new TextView(this);
        num.setText(index);
        num.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        num.setTypeface(Typeface.DEFAULT_BOLD);
        num.setTextColor(accent);
        num.setGravity(Gravity.CENTER);
        int nb = (accent & 0x00FFFFFF) | (darkMode ? 0x26000000 : 0x1A000000);
        num.setBackground(roundBg(nb, 0, 999));
        LinearLayout.LayoutParams nlp = new LinearLayout.LayoutParams(dp(24), dp(24));
        nlp.rightMargin = dp(10);
        num.setLayoutParams(nlp);
        row.addView(num);

        LinearLayout info = new LinearLayout(this);
        info.setOrientation(LinearLayout.VERTICAL);
        info.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        info.addView(label(title, 13, textPri, true));
        TextView sub = label(subtitle, 11, textSec, false);
        sub.setSingleLine(true);
        sub.setEllipsize(TextUtils.TruncateAt.MIDDLE);
        sub.setPadding(0, dp(2), 0, 0);
        info.addView(sub);
        row.addView(info);

        TextView arrow = label("↗", 14, accent, true);
        arrow.setPadding(dp(8), 0, dp(2), 0);
        row.addView(arrow);

        row.setOnClickListener(v -> openUrl(url));
        return row;
    }

    private void openUrl(String url) {
        try {
            Intent i = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
            startActivity(i);
        } catch (Exception e) {
            ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
            if (cm != null) {
                cm.setPrimaryClip(ClipData.newPlainText("github-url", url));
            }
            Toast.makeText(this, t("已复制链接：", "Copied URL: ") + url, Toast.LENGTH_SHORT).show();
        }
    }

    private LinearLayout buildHeader(String titleText, String subtitleText) {
        LinearLayout hdr = new LinearLayout(this);
        hdr.setOrientation(LinearLayout.HORIZONTAL);
        hdr.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams hlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hlp.bottomMargin = dp(14);
        hdr.setLayoutParams(hlp);

        LinearLayout titleBox = new LinearLayout(this);
        titleBox.setOrientation(LinearLayout.VERTICAL);
        titleBox.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        LinearLayout titleLine = new LinearLayout(this);
        titleLine.setOrientation(LinearLayout.HORIZONTAL);
        titleLine.setGravity(Gravity.CENTER_VERTICAL);
        TextView tvTitle = label(titleText, 21, textPri, true);
        tvTitle.setSingleLine(true);
        tvTitle.setEllipsize(TextUtils.TruncateAt.END);
        titleLine.addView(tvTitle);

        TextView tvAuthor = label("Miles", 10, accent, true);
        tvAuthor.setPadding(dp(7), dp(2), dp(7), dp(2));
        int abg = (accent & 0x00FFFFFF) | (darkMode ? 0x26000000 : 0x1A000000);
        int ast = (accent & 0x00FFFFFF) | (darkMode ? 0x55000000 : 0x44000000);
        tvAuthor.setBackground(roundBg(abg, ast, 999));
        LinearLayout.LayoutParams alp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        alp.leftMargin = dp(8);
        tvAuthor.setLayoutParams(alp);
        titleLine.addView(tvAuthor);
        titleBox.addView(titleLine);

        TextView sub = label(subtitleText, 11, textSec, false);
        sub.setPadding(0, dp(3), 0, 0);
        titleBox.addView(sub);
        hdr.addView(titleBox);

        Button themeBtn = actionBtn(darkMode ? "☀" : "☾", bgCardAlt, darkMode ? amber : violet, 999, this::toggleTheme);
        themeBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        themeBtn.setPadding(0, 0, 0, 0);
        themeBtn.setContentDescription(t("切换白天/夜晚模式", "Toggle light/dark theme"));
        LinearLayout.LayoutParams thlp = new LinearLayout.LayoutParams(dp(38), dp(38));
        thlp.rightMargin = dp(8);
        themeBtn.setLayoutParams(thlp);
        hdr.addView(themeBtn);

        Button refreshBtn = actionBtn(t("刷新", "Refresh"), bgCardAlt, accent, 999, () -> refreshAll(true));
        refreshBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        refreshBtn.setPadding(dp(14), 0, dp(14), 0);
        refreshBtn.setLayoutParams(new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, dp(38)));
        hdr.addView(refreshBtn);
        return hdr;
    }

    private View buildUi() {
        chips.clear();
        slotBadges.clear();
        rootBadges.clear();

        rootFrame = new FrameLayout(this);
        rootFrame.setBackgroundColor(bgPage);
        rootFrame.setFitsSystemWindows(false);
        rootFrame.setClipChildren(false);
        rootFrame.setClipToPadding(false);

        pageHost = new SwipePager(this);
        pageHost.setBackgroundColor(bgPage);
        pageHost.setFitsSystemWindows(false);
        rootFrame.addView(pageHost, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Build 3 separated pages placed side-by-side inside SwipePager
        pages[TAB_SWITCH] = buildSwitchPage();
        pages[TAB_FLASH] = buildFlashPage();
        pages[TAB_LOGS] = buildLogsPage();
        for (int i = 0; i < 3; i++) {
            final ScrollView sv = pages[i];
            sv.setClipToPadding(false);
            sv.setFillViewport(true);
            sv.setVerticalScrollBarEnabled(false);
            sv.setOnScrollChangeListener((v, scrollX, scrollY, oldScrollX, oldScrollY) -> {
                if (glassBackdrop != null) glassBackdrop.invalidate();
            });
            sv.setVisibility(View.VISIBLE);
            pageHost.addView(sv, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        }
        pageHost.setOnPageProgressListener((progress, settledPage) -> {
            updateActiveIndicatorProgress(progress);
            int nearest = Math.max(0, Math.min(2, Math.round(progress)));
            updateNavTabColors(nearest);
            if (glassBackdrop != null) glassBackdrop.invalidate();
            if (settledPage >= 0 && settledPage != activeTab) {
                activeTab = settledPage;
                if (activeTab == TAB_SWITCH && !busy && !scanning) {
                    scanBootImages(false, true);
                } else if (activeTab == TAB_LOGS) {
                    scanExtractedLogs();
                    if (currentCat == LogParser.CAT_APP_LOG) {
                        renderLogUi();
                    }
                }
                scheduleBackdropRefresh();
            }
        });
        pageHost.setCurrentPage(activeTab, false);

        // Top subtle fade scrim behind status bar / cutout
        topEdgeScrim = new View(this);
        int topSolid = bgPage;
        int topFade = bgPage & 0x00FFFFFF;
        GradientDrawable scrimBg = new GradientDrawable(
            GradientDrawable.Orientation.TOP_BOTTOM,
            new int[]{topSolid, (topSolid & 0x00FFFFFF) | 0xCC000000, topFade});
        topEdgeScrim.setBackground(scrimBg);
        rootFrame.addView(topEdgeScrim, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, dp(42), Gravity.TOP));

        // Floating glass bottom navigation pill directly on full-screen rootFrame
        // (avoids any wrapper RenderNode clipping the bottom drop shadow into a hard horizontal seam)
        glassPill = new FrameLayout(this);
        glassPill.setElevation(dpF(8));
        glassPill.setOutlineAmbientShadowColor(darkMode ? 0x55000000 : 0x1E0F172A);
        glassPill.setOutlineSpotShadowColor(darkMode ? 0x7A000000 : 0x2E0F172A);
        glassPill.setOutlineProvider(new ViewOutlineProvider() {
            @Override
            public void getOutline(View view, Outline outline) {
                outline.setRoundRect(0, 0, view.getWidth(), view.getHeight(), view.getHeight() / 2f);
            }
        });
        glassPill.setClipToOutline(true);

        FrameLayout.LayoutParams gplp = new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, dp(NAV_HEIGHT_DP), Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        gplp.leftMargin = dp(20);
        gplp.rightMargin = dp(20);
        gplp.bottomMargin = dp(15);
        glassPill.setLayoutParams(gplp);

        // Layer 1: Live blurred backdrop sampling pageHost behind the pill
        glassBackdrop = new GlassBackdropView(this);
        glassBackdrop.setSourceView(pageHost);
        glassPill.addView(glassBackdrop, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Layer 2: Frosted tint + luminous top specular hairline border
        View glassOverlay = new View(this);
        glassOverlay.setBackground(new GlassBorderDrawable(darkMode, dpF(NAV_HEIGHT_DP / 2f), dpF(1)));
        glassPill.addView(glassOverlay, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Layer 3: Sliding active tab capsule
        activeIndicator = new View(this);
        int indFill = darkMode ? 0x3F38BDF8 : 0x260284C7;
        int indStroke = darkMode ? 0x7338BDF8 : 0x520284C7;
        activeIndicator.setBackground(roundBg(indFill, indStroke, 999));
        FrameLayout.LayoutParams indLp = new FrameLayout.LayoutParams(dp(80), dp(NAV_HEIGHT_DP - 10), Gravity.START | Gravity.CENTER_VERTICAL);
        indLp.leftMargin = dp(5);
        activeIndicator.setLayoutParams(indLp);
        glassPill.addView(activeIndicator);

        // Layer 4: 3 navigation items
        tabRow = new LinearLayout(this);
        tabRow.setOrientation(LinearLayout.HORIZONTAL);
        tabRow.setGravity(Gravity.CENTER_VERTICAL);
        tabRow.setPadding(dp(5), dp(5), dp(5), dp(5));

        String[] tabTitles = new String[]{
            t("切换", "Switch"),
            t("刷入", "Flash"),
            t("日志", "Logs")
        };
        for (int i = 0; i < 3; i++) {
            final int idx = i;
            LinearLayout item = new LinearLayout(this);
            item.setOrientation(LinearLayout.VERTICAL);
            item.setGravity(Gravity.CENTER);
            item.setPadding(0, dp(1), 0, dp(1));
            item.setBackground(rippleBg(Color.TRANSPARENT, 0, 999));
            item.setLayoutParams(new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.MATCH_PARENT, 1f));

            NavIconView icon = new NavIconView(this, idx);
            LinearLayout.LayoutParams icLp = new LinearLayout.LayoutParams(dp(22), dp(22));
            icLp.gravity = Gravity.CENTER_HORIZONTAL;
            icLp.bottomMargin = dp(3);
            icon.setLayoutParams(icLp);

            TextView lbl = new TextView(this);
            lbl.setText(tabTitles[i]);
            lbl.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
            lbl.setGravity(Gravity.CENTER);
            lbl.setTextAlignment(View.TEXT_ALIGNMENT_CENTER);
            lbl.setIncludeFontPadding(false);
            lbl.setSingleLine(true);
            LinearLayout.LayoutParams lblLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lblLp.gravity = Gravity.CENTER_HORIZONTAL;
            lbl.setLayoutParams(lblLp);

            item.addView(icon);
            item.addView(lbl);
            item.setOnClickListener(v -> showTab(idx, true));

            navIcons[i] = icon;
            navLabels[i] = lbl;
            navItems[i] = item;
            tabRow.addView(item);
        }
        glassPill.addView(tabRow, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Position active pill accurately once laid out
        glassPill.post(() -> positionActiveIndicator(activeTab, false));

        rootFrame.addView(glassPill);

        // Edge-to-edge WindowInsets adaptation (gesture pill / 小白条 + cutout + 3-button nav)
        rootFrame.setOnApplyWindowInsetsListener((v, insets) -> {
            try {
                Insets bars = insets.getInsets(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
                Insets tappable = insets.getInsets(WindowInsets.Type.tappableElement());
                insetTop = bars.top;
                insetBottom = bars.bottom;
                insetBottomTappable = tappable.bottom;
                insetLeft = bars.left;
                insetRight = bars.right;
                applyInsetsToLayout();
            } catch (Throwable ignored) {}
            return WindowInsets.CONSUMED;
        });

        applyInsetsToLayout();
        return rootFrame;
    }

    private int computeNavBottomMargin() {
        if (insetBottomTappable > 0) {
            // 3-button navigation bar
            return insetBottomTappable + dp(8);
        }
        // Full-screen gesture bar (小白条 sits ~9-11dp from bottom): float cleanly 4dp above it
        return dp(15);
    }

    private void applyInsetsToLayout() {
        int navBottom = computeNavBottomMargin();
        int topPad = insetTop + dp(14);
        int bottomPad = navBottom + dp(NAV_HEIGHT_DP + CONTENT_NAV_GAP_DP);
        int leftPad = insetLeft + dp(14);
        int rightPad = insetRight + dp(14);

        for (int i = 0; i < 3; i++) {
            if (pageContents[i] != null) {
                pageContents[i].setPadding(leftPad, topPad, rightPad, bottomPad);
            }
        }
        if (topEdgeScrim != null) {
            ViewGroup.LayoutParams slp = topEdgeScrim.getLayoutParams();
            slp.height = insetTop + dp(24);
            topEdgeScrim.setLayoutParams(slp);
        }
        if (glassPill != null) {
            FrameLayout.LayoutParams gplp = (FrameLayout.LayoutParams) glassPill.getLayoutParams();
            gplp.bottomMargin = navBottom;
            gplp.leftMargin = insetLeft + dp(20);
            gplp.rightMargin = insetRight + dp(20);
            glassPill.setLayoutParams(gplp);
            glassPill.post(() -> {
                positionActiveIndicator(activeTab, false);
                scheduleBackdropRefresh();
            });
        }
    }

    private void updateActiveIndicatorProgress(float progress) {
        if (tabRow == null || activeIndicator == null) return;
        int innerW = tabRow.getWidth() - tabRow.getPaddingLeft() - tabRow.getPaddingRight();
        if (innerW <= 0) return;
        float slotWf = innerW / 3f;
        int slotW = Math.round(slotWf);
        ViewGroup.LayoutParams lp = activeIndicator.getLayoutParams();
        if (lp.width != slotW) {
            lp.width = slotW;
            activeIndicator.setLayoutParams(lp);
        }
        float clamped = Math.max(0f, Math.min(2f, progress));
        activeIndicator.animate().cancel();
        activeIndicator.setTranslationX(clamped * slotWf);
    }

    private void updateNavTabColors(int selectedTab) {
        for (int i = 0; i < 3; i++) {
            boolean sel = (i == selectedTab);
            if (navIcons[i] != null) {
                navIcons[i].setIconColor(sel ? accent : textSec);
                navIcons[i].setActive(sel);
            }
            if (navLabels[i] != null) {
                navLabels[i].setTextColor(sel ? accent : textSec);
                navLabels[i].setTypeface(sel ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            }
        }
    }

    private void positionActiveIndicator(int tab, boolean animate) {
        if (tabRow == null || activeIndicator == null) return;
        int innerW = tabRow.getWidth() - tabRow.getPaddingLeft() - tabRow.getPaddingRight();
        if (innerW <= 0) return;
        float slotWf = innerW / 3f;
        int slotW = Math.round(slotWf);
        ViewGroup.LayoutParams lp = activeIndicator.getLayoutParams();
        if (lp.width != slotW) {
            lp.width = slotW;
            activeIndicator.setLayoutParams(lp);
        }
        float targetX = tab * slotWf;
        activeIndicator.animate().cancel();
        if (animate) {
            activeIndicator.animate()
                .translationX(targetX)
                .setDuration(220)
                .setInterpolator(new DecelerateInterpolator(1.6f))
                .withEndAction(this::scheduleBackdropRefresh)
                .start();
        } else {
            activeIndicator.setTranslationX(targetX);
        }
    }

    private void showTab(int tab, boolean animate) {
        activeTab = Math.max(0, Math.min(2, tab));
        if (pageHost != null) {
            pageHost.setCurrentPage(activeTab, animate);
        }
        updateNavTabColors(activeTab);
        if (!animate) {
            positionActiveIndicator(activeTab, false);
        }
        if (activeTab == TAB_SWITCH && !busy && !scanning) {
            scanBootImages(false, true);
        } else if (activeTab == TAB_LOGS) {
            scanExtractedLogs();
            if (currentCat == LogParser.CAT_APP_LOG) {
                renderLogUi();
            }
        }
        scheduleBackdropRefresh();
    }

    private void scheduleBackdropRefresh() {
        if (glassBackdrop == null) return;
        glassBackdrop.invalidate();
        glassBackdrop.post(glassBackdrop::invalidate);
        glassBackdrop.postDelayed(glassBackdrop::invalidate, 60);
    }

    private ScrollView buildSwitchPage() {
        ScrollView scroll = new ScrollView(this);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        pageContents[TAB_SWITCH] = col;
        scroll.addView(col);

        // Slot & Root badges at the very top (Home page ONLY)
        LinearLayout badgeRow = new LinearLayout(this);
        badgeRow.setOrientation(LinearLayout.HORIZONTAL);
        badgeRow.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams brlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        brlp.bottomMargin = dp(8);
        badgeRow.setLayoutParams(brlp);
        TextView sBadge = badge(t("槽位检测中…", "Checking slot…"), accent);
        TextView rBadge = badge(t("Root 检测中…", "Checking Root…"), amber);
        slotBadges.add(sBadge);
        rootBadges.add(rBadge);
        badgeRow.addView(sBadge);
        badgeRow.addView(rBadge);
        col.addView(badgeRow);

        col.addView(buildHeader(
            t("双系统切换", "Dual-Boot Switch"),
            "Xiaomi 17 Pro Max · popsicle · " + APP_VERSION));

        // Dedicated One-tap Switch card
        LinearLayout switchCard = card();
        switchCard.addView(label(t("一键重启到 iOS 27", "One-Tap Switch to iOS 27"), 16, textPri, true));
        TextView swDesc = label(
            t("写入 IOSHNEXTios 并跳过启动菜单直进 iOS 27。\n提示：回到澎湃 OS 请在 iOS「设置」底部点击「切回澎湃 OS」。",
              "Writes IOSHNEXTios to skip the boot menu straight into iOS 27.\nNote: Return to HyperOS from the footer of iOS Settings."),
            12, textSec, false);
        swDesc.setPadding(0, dp(6), 0, dp(4));
        switchCard.addView(swDesc);
        Button switchBtn = actionBtn(t("立即重启到 iOS 27", "Reboot to iOS 27"), accent, onAccent, 16, this::confirmSwitchToIos);
        switchBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        switchBtn.setMinimumHeight(dp(52));
        switchCard.addView(btnRow(switchBtn, null));
        col.addView(switchCard);

        // Compact latest-image quick-access card (auto-scanned from the 3 paths)
        LinearLayout latestCard = card();
        latestCard.addView(label(t("最新检测到的 Boot 镜像", "Latest Detected Boot Image"), 14, textPri, true));
        tvHomeLatestImg = label(
            t("启动时自动扫描 Download · WeiXin · MiShare…",
              "Auto-scanning Download · WeiXin · MiShare…"),
            12, textSec, false);
        tvHomeLatestImg.setPadding(0, dp(6), 0, 0);
        latestCard.addView(tvHomeLatestImg);
        btnHomeFlashLatest = actionBtn(t("预检并刷入", "Check & Flash"), green, onGreen, 14, () -> {
            if (latestBootImg != null) {
                precheckAndConfirmFlash(latestBootImg.path);
            } else {
                showTab(TAB_FLASH, true);
            }
        });
        latestCard.addView(btnRow(
            btnHomeFlashLatest,
            actionBtn(t("打开刷入页", "Open Flasher"), bgCardAlt, textPri, 14, () -> showTab(TAB_FLASH, true))
        ));
        col.addView(latestCard);

        // Credits card
        LinearLayout creditsCard = card();
        creditsCard.addView(label(t("致谢 · GitHub 项目提供者", "Credits · GitHub Contributors"), 15, textPri, true));
        TextView crDesc = label(
            t("感谢以下开源项目的作者与贡献者（点击打开 GitHub）：",
              "Thanks to the open-source authors and contributors below (tap to open):"),
            12, textSec, false);
        crDesc.setPadding(0, dp(4), 0, dp(2));
        creditsCard.addView(crDesc);
        creditsCard.addView(creditItem(
            "1",
            "chashaochang / nx789j-hackios",
            "https://github.com/chashaochang/nx789j-hackios",
            "https://github.com/chashaochang/nx789j-hackios"));
        creditsCard.addView(creditItem(
            "2",
            "melvincarroz / ios-hyper",
            "https://github.com/melvincarroz/ios-hyper",
            "https://github.com/melvincarroz/ios-hyper"));
        creditsCard.addView(creditItem(
            "3",
            "jiuyan660 / ios-hyper",
            "https://github.com/jiuyan660/ios-hyper",
            "https://github.com/jiuyan660/ios-hyper"));
        col.addView(creditsCard);

        return scroll;
    }

    private LinearLayout compactCard() {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(roundBg(bgCard, border, 20));
        c.setPadding(dp(14), dp(12), dp(14), dp(12));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(10);
        c.setLayoutParams(lp);
        return c;
    }

    private ScrollView buildFlashPage() {
        ScrollView scroll = new ScrollView(this);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        pageContents[TAB_FLASH] = col;
        scroll.addView(col);

        LinearLayout hdr = buildHeader(
            t("刷入镜像", "Flash Image"),
            t("boot_b · 自动备份与回读校验", "boot_b · Backup & SHA-256 verify"));
        ((LinearLayout.LayoutParams) hdr.getLayoutParams()).bottomMargin = dp(10);
        col.addView(hdr);

        // Card 1: Latest auto-scanned boot image
        LinearLayout latestCard = compactCard();
        latestCard.addView(label(t("最新 Boot 镜像", "Latest Boot Image"), 13, textSec, true));
        tvFlashLatestTitle = label(t("正在扫描…", "Scanning…"), 14, accent, true);
        tvFlashLatestTitle.setSingleLine(true);
        tvFlashLatestTitle.setEllipsize(TextUtils.TruncateAt.MIDDLE);
        tvFlashLatestTitle.setPadding(0, dp(4), 0, dp(1));
        latestCard.addView(tvFlashLatestTitle);
        tvFlashLatestMeta = label(
            t("Download · WeiXin · MiShare", "Download · WeiXin · MiShare"),
            11, textSec, false);
        tvFlashLatestMeta.setPadding(0, dp(1), 0, 0);
        latestCard.addView(tvFlashLatestMeta);
        btnFlashLatestAction = actionBtn(t("刷入此镜像", "Flash Latest"), green, onGreen, 13, () -> {
            if (latestBootImg != null) {
                precheckAndConfirmFlash(latestBootImg.path);
            } else {
                scanBootImages(true);
            }
        });
        btnFlashLatestAction.setMinimumHeight(dp(40));
        btnFlashLatestAction.setPadding(dp(12), dp(8), dp(12), dp(8));
        Button rescanBtn = actionBtn(t("重扫", "Rescan"), bgCardAlt, accent, 13, () -> scanBootImages(true));
        rescanBtn.setMinimumHeight(dp(40));
        rescanBtn.setPadding(dp(12), dp(8), dp(12), dp(8));
        LinearLayout latestRow = new LinearLayout(this);
        latestRow.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams lrlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lrlp.topMargin = dp(8);
        latestRow.setLayoutParams(lrlp);
        LinearLayout.LayoutParams blp1 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 2f);
        blp1.rightMargin = dp(5);
        btnFlashLatestAction.setLayoutParams(blp1);
        LinearLayout.LayoutParams blp2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        blp2.leftMargin = dp(5);
        rescanBtn.setLayoutParams(blp2);
        latestRow.addView(btnFlashLatestAction);
        latestRow.addView(rescanBtn);
        latestCard.addView(latestRow);
        col.addView(latestCard);

        // Card 2: Compact 2x2 folder picker
        LinearLayout pathCard = compactCard();
        pathCard.addView(label(t("按路径选择", "Pick from Folder"), 13, textSec, true));
        Button bDl = actionBtn(t("Download", "Download"), bgCardAlt, textPri, 13, () -> pickFromDir(1, "Download"));
        Button bWx = actionBtn(t("WeiXin", "WeiXin"), bgCardAlt, textPri, 13, () -> pickFromDir(2, "Download/WeiXin"));
        Button bMs = actionBtn(t("MiShare", "MiShare"), bgCardAlt, textPri, 13, () -> pickFromDir(3, "Download/MiShare"));
        Button bOt = actionBtn(t("其他文件", "Browse…"), bgCardAlt, accent, 13, this::pickViaSaf);
        for (Button b : new Button[]{bDl, bWx, bMs, bOt}) {
            b.setMinimumHeight(dp(38));
            b.setPadding(dp(10), dp(7), dp(10), dp(7));
        }
        LinearLayout r1 = btnRow(bDl, bWx);
        ((LinearLayout.LayoutParams) r1.getLayoutParams()).topMargin = dp(7);
        LinearLayout r2 = btnRow(bMs, bOt);
        ((LinearLayout.LayoutParams) r2.getLayoutParams()).topMargin = dp(7);
        pathCard.addView(r1);
        pathCard.addView(r2);
        col.addView(pathCard);

        // Card 3: Compact recent list with inline "清理旧镜像" on the right
        LinearLayout listCard = compactCard();
        LinearLayout listHdr = new LinearLayout(this);
        listHdr.setOrientation(LinearLayout.HORIZONTAL);
        listHdr.setGravity(Gravity.CENTER_VERTICAL);
        TextView listTitle = label(t("最近镜像", "Recent Images"), 13, textSec, true);
        listTitle.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        listHdr.addView(listTitle);

        TextView cleanPill = label(t("清理旧镜像", "Clean Old"), 11, amber, true);
        cleanPill.setPadding(dp(10), dp(4), dp(10), dp(4));
        int cbg = (amber & 0x00FFFFFF) | (darkMode ? 0x24000000 : 0x18000000);
        int cst = (amber & 0x00FFFFFF) | (darkMode ? 0x55000000 : 0x44000000);
        cleanPill.setBackground(rippleBg(cbg, cst, 999));
        cleanPill.setOnClickListener(v -> confirmCleanOldImages());
        listHdr.addView(cleanPill);
        listCard.addView(listHdr);

        flashRecentList = new LinearLayout(this);
        flashRecentList.setOrientation(LinearLayout.VERTICAL);
        flashRecentList.setPadding(0, dp(2), 0, 0);
        listCard.addView(flashRecentList);
        col.addView(listCard);

        return scroll;
    }

    private ScrollView buildLogsPage() {
        ScrollView scroll = new ScrollView(this);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        pageContents[TAB_LOGS] = col;
        scroll.addView(col);

        LinearLayout hdr = buildHeader(
            t("日志中心", "Logs Center"),
            t("iOS boot_b 离线日志提取与单文件分享", "iOS boot_b extract & single-file share"));
        ((LinearLayout.LayoutParams) hdr.getLayoutParams()).bottomMargin = dp(10);
        col.addView(hdr);

        // Card 1: Only 2 primary buttons ("提取最新日志" & "导出当前所选日志")
        LinearLayout logCtrl = compactCard();
        tvLogMetaInfo = null;
        Button bExtract = actionBtn(t("提取最新日志", "Extract Latest"), amber, onAmber, 13, this::extractLog);
        Button bExportSel = actionBtn(t("导出当前所选日志", "Export Selected"), accent, onAccent, 13, this::exportCurrentSelectedLog);
        bExtract.setMinimumHeight(dp(42));
        bExportSel.setMinimumHeight(dp(42));
        LinearLayout actRow = btnRow(bExtract, bExportSel);
        ((LinearLayout.LayoutParams) actRow.getLayoutParams()).topMargin = 0;
        logCtrl.addView(actRow);
        col.addView(logCtrl);

        // Card 2: Expanded extracted logs list (matching Recent Boot Images style) + Clean Logs pill
        LinearLayout filesCard = compactCard();
        LinearLayout filesHdr = new LinearLayout(this);
        filesHdr.setOrientation(LinearLayout.HORIZONTAL);
        filesHdr.setGravity(Gravity.CENTER_VERTICAL);
        TextView filesTitle = label(t("已提取日志", "Extracted Logs"), 13, textSec, true);
        filesTitle.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        filesHdr.addView(filesTitle);

        TextView cleanLogsPill = label(t("清理日志", "Clean Logs"), 11, amber, true);
        cleanLogsPill.setPadding(dp(10), dp(4), dp(10), dp(4));
        int lcbg = (amber & 0x00FFFFFF) | (darkMode ? 0x24000000 : 0x18000000);
        int lcst = (amber & 0x00FFFFFF) | (darkMode ? 0x55000000 : 0x44000000);
        cleanLogsPill.setBackground(rippleBg(lcbg, lcst, 999));
        cleanLogsPill.setOnClickListener(v -> confirmCleanLogs());
        filesHdr.addView(cleanLogsPill);
        filesCard.addView(filesHdr);

        logFilesList = new LinearLayout(this);
        logFilesList.setOrientation(LinearLayout.VERTICAL);
        logFilesList.setPadding(0, dp(2), 0, 0);
        filesCard.addView(logFilesList);
        col.addView(filesCard);

        // Card 3: Viewer card with horizontally-scrollable chips + bounded terminal (never overlaps floating nav bar)
        LinearLayout viewerCard = compactCard();
        HorizontalScrollView hscroll = new HorizontalScrollView(this) {
            @Override
            public boolean dispatchTouchEvent(MotionEvent ev) {
                int a = ev.getActionMasked();
                if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_MOVE) {
                    if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
                } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) {
                    if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(false);
                }
                return super.dispatchTouchEvent(ev);
            }
        };
        hscroll.setHorizontalScrollBarEnabled(false);
        LinearLayout.LayoutParams hslp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hslp.bottomMargin = dp(8);
        hscroll.setLayoutParams(hslp);

        chipRow = new LinearLayout(this);
        chipRow.setOrientation(LinearLayout.HORIZONTAL);
        String[] catNames = LogParser.catNames(isZh);
        for (int i = 0; i < catNames.length; i++) {
            final int cat = i;
            TextView chip = new TextView(this);
            chip.setText(catNames[i]);
            chip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
            chip.setPadding(dp(11), dp(6), dp(11), dp(6));
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            clp.rightMargin = dp(6);
            chip.setLayoutParams(clp);
            chip.setOnClickListener(v -> selectCategory(cat));
            chips.add(chip);
            chipRow.addView(chip);
        }
        hscroll.addView(chipRow);
        viewerCard.addView(hscroll);

        tvLogView = new TextView(this);
        tvLogView.setText(t(
            "尚未加载日志。\n点击「提取最新日志」或在上方列表点选 .bin 文件查看。",
            "No log loaded yet.\nTap \"Extract Latest\" or pick a .bin file above."));
        tvLogView.setTextColor(textTerm);
        tvLogView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10.5f);
        tvLogView.setTypeface(Typeface.MONOSPACE);
        tvLogView.setTextIsSelectable(true);
        tvLogView.setPadding(dp(10), dp(8), dp(10), dp(8));

        int screenH = getResources().getDisplayMetrics().heightPixels;
        int termH = Math.max(dp(220), Math.min(dp(330), (int) (screenH * 0.32f)));
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, termH);
        HorizontalScrollView termHView = new HorizontalScrollView(this) {
            @Override
            public boolean dispatchTouchEvent(MotionEvent ev) {
                int a = ev.getActionMasked();
                if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_MOVE) {
                    if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
                } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) {
                    if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(false);
                }
                return super.dispatchTouchEvent(ev);
            }
        };
        ScrollView termV = new ScrollView(this) {
            @Override
            public boolean dispatchTouchEvent(MotionEvent ev) {
                int a = ev.getActionMasked();
                if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_MOVE) {
                    if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
                } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) {
                    if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(false);
                }
                return super.dispatchTouchEvent(ev);
            }
        };
        termV.setLayoutParams(tlp);
        termV.setBackground(roundBg(bgTerm, border, 14));
        termV.setNestedScrollingEnabled(true);
        termV.setOnScrollChangeListener((v, sx, sy, osx, osy) -> {
            if (glassBackdrop != null) glassBackdrop.invalidate();
        });
        tvLogView.setLayoutParams(new ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        tvLogView.setBackground(null);
        termHView.addView(tvLogView);
        termV.addView(termHView);
        viewerCard.addView(termV);
        col.addView(viewerCard);

        renderLogFilesList();
        scanExtractedLogs();

        updateChipStyles();
        return scroll;
    }

    private void updateChipStyles() {
        for (int i = 0; i < chips.size(); i++) {
            TextView c = chips.get(i);
            boolean sel = (i == currentCat);
            c.setTextColor(sel ? onAccent : textSec);
            c.setTypeface(sel ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            c.setBackground(roundBg(sel ? accent : bgCardAlt, sel ? 0 : border, 999));
        }
    }

    private void selectCategory(int cat) {
        currentCat = cat;
        updateChipStyles();
        renderLogUi();
    }

    private void renderLogUi() {
        if (tvLogView == null) return;
        updateChipStyles();
        tvLogView.setText(LogParser.formatCategory(parsedLog, currentCat, lastHyperFg, readAppLogText(), isZh));
        scheduleBackdropRefresh();
    }

    private void setStatus(String msg, int kind) {
        // No persistent status line is rendered on any page; keep latest state internally only.
        lastStatusMsg = msg;
        lastStatusKind = kind;
    }

    private void updateAllBadges(String slotText, int slotColor, String rootText, int rootColor) {
        for (TextView tv : slotBadges) setBadge(tv, slotText, slotColor);
        for (TextView tv : rootBadges) setBadge(tv, rootText, rootColor);
    }

    private void setBadge(TextView tv, String text, int color) {
        if (tv == null) return;
        int bg = (color & 0x00FFFFFF) | (darkMode ? 0x26000000 : 0x1A000000);
        int st = (color & 0x00FFFFFF) | (darkMode ? 0x55000000 : 0x44000000);
        tv.setText(text);
        tv.setTextColor(color);
        tv.setBackground(roundBg(bg, st, 999));
    }

    private static class CmdResult {
        int code;
        String out;
        CmdResult(int code, String out) {
            this.code = code;
            this.out = out;
        }
    }

    private CmdResult runSu(String script) {
        return runSu(script, true);
    }

    private CmdResult runSu(String script, boolean logCmd) {
        if (logCmd) {
            String preview = script.length() > 140 ? script.substring(0, 140).replace('\n', ' ') + "..." : script.replace('\n', ' ');
            appendAppLog("SU> " + preview);
        }
        try {
            Process p = new ProcessBuilder("su", "-c", script)
                .redirectErrorStream(true)
                .start();
            StringBuilder sb = new StringBuilder();
            try (BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                while ((line = br.readLine()) != null) {
                    sb.append(line).append('\n');
                }
            }
            int code = p.waitFor();
            String out = sb.toString().trim();
            if (logCmd) {
                String outPreview = out.length() > 600 ? out.substring(0, 600) + "...(truncated)" : out;
                appendAppLog("SU< code=" + code + (outPreview.isEmpty() ? "" : "\n" + outPreview));
            }
            return new CmdResult(code, out);
        } catch (Exception e) {
            String err = e.getMessage() == null ? e.toString() : e.getMessage();
            if (logCmd) appendAppLog("SU! exception: " + err);
            return new CmdResult(-1, err);
        }
    }

    private void refreshAll() {
        refreshAll(false);
    }

    private void refreshAll(boolean notifyUser) {
        refreshStatus(notifyUser);
        scanBootImages(false, false);
    }

    private void refreshStatus(boolean notifyUser) {
        new Thread(() -> {
            CmdResult r = runSu(
                "echo SLOT=$(getprop ro.boot.slot_suffix)\n" +
                "echo CAP=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null)\n" +
                "echo VOLT=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)\n" +
                "echo CURR=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null)\n" +
                "echo TEMP=$(cat /sys/class/power_supply/battery/temp 2>/dev/null)\n" +
                "echo CYC=$(cat /sys/class/power_supply/battery/cycle_count 2>/dev/null)\n"
            );
            runOnUiThread(() -> {
                rootChecked = true;
                if (r.code != 0) {
                    rootOk = false;
                    updateAllBadges(t("槽位未知", "Slot Unknown"), amber,
                        t("Root 未授权", "Root Denied"), red);
                    if (notifyUser) {
                        Toast.makeText(this, t("Root 未授权 (code=", "Root denied (code=") + r.code + ")", Toast.LENGTH_SHORT).show();
                    }
                    return;
                }
                rootOk = true;
                String slot = "?", cap = "?", volt = "0", curr = "0", temp = "0", cyc = "?";
                for (String line : r.out.split("\n")) {
                    if (line.startsWith("SLOT=")) slot = line.substring(5).trim();
                    else if (line.startsWith("CAP=")) cap = line.substring(4).trim();
                    else if (line.startsWith("VOLT=")) volt = line.substring(5).trim();
                    else if (line.startsWith("CURR=")) curr = line.substring(5).trim();
                    else if (line.startsWith("TEMP=")) temp = line.substring(5).trim();
                    else if (line.startsWith("CYC=")) cyc = line.substring(4).trim();
                }
                currentSlot = slot;
                updateAllBadges(
                    t("当前槽位: ", "Slot: ") + slot + ("_a".equals(slot) ? " (HyperOS)" : " ⚠"),
                    "_a".equals(slot) ? green : red,
                    t("Root 已就绪", "Root Ready"), green);
                lastHyperFg = String.format(Locale.US,
                    "/sys/class/power_supply/battery/capacity:%s\nvoltage_now:%s\ncurrent_now:%s\ntemp:%s\ncycle_count:%s",
                    cap, volt, curr, temp, cyc);
                if (notifyUser) {
                    Toast.makeText(this, t("已刷新", "Refreshed"), Toast.LENGTH_SHORT).show();
                }
                scheduleBackdropRefresh();
            });
        }).start();
    }

    private void scanBootImages(boolean notifyUser) {
        scanBootImages(notifyUser, false);
    }

    private void scanBootImages(boolean notifyUser, boolean quiet) {
        if (scanning) return;
        scanning = true;
        new Thread(() -> {
            String script =
                "resolve_dir() {\n" +
                "  p=\"$1\"; name=\"$2\"\n" +
                "  if [ -d \"$p/$name\" ]; then echo \"$p/$name\"; return; fi\n" +
                "  find \"$p\" -mindepth 1 -maxdepth 1 -type d -iname \"$name\" 2>/dev/null | head -n 1\n" +
                "}\n" +
                "scan_one() {\n" +
                "  prio=\"$1\"; label=\"$2\"; dir=\"$3\"\n" +
                "  echo \"DIR|$prio|$dir\"\n" +
                "  [ -n \"$dir\" ] && [ -d \"$dir\" ] || return 0\n" +
                "  find \"$dir\" -maxdepth 1 -type f -iname '*.img' 2>/dev/null | while IFS= read -r f; do\n" +
                "    ep=$(stat -c %Y \"$f\" 2>/dev/null || echo 0)\n" +
                "    sz=$(stat -c %s \"$f\" 2>/dev/null || echo 0)\n" +
                "    dt=$(date -r \"$f\" '+%m-%d %H:%M' 2>/dev/null || echo '')\n" +
                "    echo \"IMG|$prio|$ep|$sz|$dt|$label|$f\"\n" +
                "  done\n" +
                "}\n" +
                "D1='/sdcard/Download'\n" +
                "D2=$(resolve_dir '/sdcard/Download' 'WeiXin')\n" +
                "D3=$(resolve_dir '/sdcard/Download' 'MiShare')\n" +
                "scan_one 1 'Download' \"$D1\"\n" +
                "scan_one 2 'Download/WeiXin' \"$D2\"\n" +
                "scan_one 3 'Download/MiShare' \"$D3\"\n";
            CmdResult r = runSu(script, !quiet);
            List<BootImageCandidate> list = new ArrayList<>();
            Set<String> seen = new HashSet<>();
            String d1 = DOWNLOAD_DIR, d2 = DOWNLOAD_DIR + "/WeiXin", d3 = DOWNLOAD_DIR + "/MiShare";
            if (r.code == 0 && !r.out.isEmpty()) {
                for (String line : r.out.split("\n")) {
                    if (line.startsWith("DIR|")) {
                        String[] p = line.split("\\|", 3);
                        if (p.length >= 3 && !p[2].trim().isEmpty()) {
                            int prio = (int) parseLong(p[1]);
                            String path = p[2].trim();
                            if (prio == 1) d1 = path;
                            else if (prio == 2) d2 = path;
                            else if (prio == 3) d3 = path;
                        }
                    } else if (line.startsWith("IMG|")) {
                        String[] p = line.split("\\|", 7);
                        if (p.length >= 7) {
                            String fp = p[6].trim();
                            if (seen.add(fp)) {
                                list.add(new BootImageCandidate(
                                    (int) parseLong(p[1]),
                                    parseLong(p[2]),
                                    parseLong(p[3]),
                                    p[4].trim(),
                                    p[5].trim(),
                                    fp
                                ));
                            }
                        }
                    }
                }
            }
            Collections.sort(list, (a, b) -> {
                int cmp = Long.compare(b.mtimeEpoch, a.mtimeEpoch);
                if (cmp != 0) return cmp;
                return Integer.compare(a.priority, b.priority);
            });
            BootImageCandidate best = null;
            for (BootImageCandidate c : list) {
                if (!c.isBackup && c.isBootName) {
                    best = c;
                    break;
                }
            }
            if (best == null) {
                for (BootImageCandidate c : list) {
                    if (!c.isBackup && c.isExactSize) {
                        best = c;
                        break;
                    }
                }
            }
            StringBuilder sigBuf = new StringBuilder();
            sigBuf.append(best != null ? best.path + "|" + best.mtimeEpoch : "none");
            for (int i = 0; i < Math.min(list.size(), 5); i++) {
                BootImageCandidate c = list.get(i);
                sigBuf.append(';').append(c.path).append(':').append(c.mtimeEpoch).append(':').append(c.sizeBytes);
            }
            final String sig = sigBuf.toString();
            final String fd1 = d1, fd2 = d2, fd3 = d3;
            final BootImageCandidate fBest = best;
            final boolean changed = !sig.equals(lastScanSignature);
            if (!quiet || changed) {
                appendAppLog("scanBootImages: found=" + list.size()
                    + ", latest=" + (best != null ? (best.sourceLabel + "/" + best.name) : "none"));
            }
            runOnUiThread(() -> {
                scanning = false;
                boolean first = !scanDone;
                scanDone = true;
                resolvedDir1 = fd1;
                resolvedDir2 = fd2;
                resolvedDir3 = fd3;
                if (first || changed || notifyUser) {
                    lastScanSignature = sig;
                    scannedImages.clear();
                    scannedImages.addAll(list);
                    latestBootImg = fBest;
                    renderScanUi();
                    scheduleBackdropRefresh();
                }
                if (notifyUser) {
                    String msg = (fBest != null)
                        ? t("已找到最新镜像：", "Latest: ") + fBest.sourceLabel + "/" + fBest.name
                        : t("3 个目录中未找到 boot 镜像", "No boot image found in 3 folders");
                    Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
                }
            });
        }).start();
    }

    private void renderScanUi() {
        if (!scanDone) {
            if (tvHomeLatestImg != null) {
                tvHomeLatestImg.setText(t("启动时自动扫描 Download · WeiXin · MiShare…",
                    "Auto-scanning Download · WeiXin · MiShare…"));
                tvHomeLatestImg.setTextColor(textSec);
            }
            if (tvFlashLatestTitle != null) {
                tvFlashLatestTitle.setText(t("正在扫描…", "Scanning…"));
                tvFlashLatestTitle.setTextColor(accent);
            }
            return;
        }
        if (latestBootImg != null) {
            String sizeTag = String.format(Locale.US, "%.1f MB", latestBootImg.sizeBytes / (1024.0 * 1024.0))
                + (latestBootImg.isExactSize ? " ✓" : "");
            if (tvHomeLatestImg != null) {
                tvHomeLatestImg.setText(
                    latestBootImg.name + "\n"
                        + latestBootImg.sourceLabel + "  ·  " + sizeTag + "  ·  " + latestBootImg.dateStr);
                tvHomeLatestImg.setTextColor(textPri);
            }
            if (btnHomeFlashLatest != null) {
                btnHomeFlashLatest.setText(t("预检并刷入", "Check & Flash"));
            }
            if (tvFlashLatestTitle != null) {
                tvFlashLatestTitle.setText(latestBootImg.name);
                tvFlashLatestTitle.setTextColor(green);
            }
            if (tvFlashLatestMeta != null) {
                tvFlashLatestMeta.setText(
                    latestBootImg.sourceLabel + "  ·  " + sizeTag + "  ·  " + latestBootImg.dateStr);
            }
            if (btnFlashLatestAction != null) {
                btnFlashLatestAction.setText(t("刷入此镜像", "Flash Latest"));
            }
        } else {
            if (tvHomeLatestImg != null) {
                tvHomeLatestImg.setText(t("未找到非备份 boot 镜像。",
                    "No non-backup boot image found."));
                tvHomeLatestImg.setTextColor(amber);
            }
            if (btnHomeFlashLatest != null) {
                btnHomeFlashLatest.setText(t("去选择镜像", "Pick Image"));
            }
            if (tvFlashLatestTitle != null) {
                tvFlashLatestTitle.setText(t("未找到 boot 镜像", "No boot image found"));
                tvFlashLatestTitle.setTextColor(amber);
            }
            if (tvFlashLatestMeta != null) {
                tvFlashLatestMeta.setText(t(
                    "已扫描 Download / WeiXin / MiShare（跳过备份）",
                    "Scanned Download / WeiXin / MiShare (backups skipped)"));
            }
            if (btnFlashLatestAction != null) {
                btnFlashLatestAction.setText(t("重扫", "Rescan"));
            }
        }

        if (flashRecentList != null) {
            flashRecentList.removeAllViews();
            if (scannedImages.isEmpty()) {
                TextView empty = label(t("暂无 .img 文件。", "No .img files found."), 12, textSec, false);
                empty.setPadding(0, dp(4), 0, dp(2));
                flashRecentList.addView(empty);
            } else {
                int showCount = Math.min(scannedImages.size(), 4);
                for (int i = 0; i < showCount; i++) {
                    final BootImageCandidate c = scannedImages.get(i);
                    boolean isLatest = (latestBootImg != null && latestBootImg.path.equals(c.path));
                    LinearLayout row = new LinearLayout(this);
                    row.setOrientation(LinearLayout.VERTICAL);
                    int fill = isLatest
                        ? ((green & 0x00FFFFFF) | (darkMode ? 0x1F000000 : 0x14000000))
                        : bgCardAlt;
                    int st = isLatest
                        ? ((green & 0x00FFFFFF) | 0x55000000)
                        : border;
                    row.setBackground(rippleBg(fill, st, 12));
                    row.setPadding(dp(11), dp(7), dp(11), dp(7));
                    LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                    rlp.topMargin = dp(6);
                    row.setLayoutParams(rlp);

                    LinearLayout topLine = new LinearLayout(this);
                    topLine.setOrientation(LinearLayout.HORIZONTAL);
                    topLine.setGravity(Gravity.CENTER_VERTICAL);
                    TextView nameTv = label(c.name, 13, isLatest ? green : textPri, true);
                    nameTv.setSingleLine(true);
                    nameTv.setEllipsize(TextUtils.TruncateAt.MIDDLE);
                    nameTv.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
                    topLine.addView(nameTv);

                    if (isLatest) {
                        topLine.addView(miniTag(t("最新", "NEW"), green));
                    } else if (c.isBackup) {
                        topLine.addView(miniTag(t("备份", "BAK"), amber));
                    }
                    row.addView(topLine);

                    String shortSrc = c.sourceLabel.replace("Download/", "");
                    String meta = shortSrc + "  ·  "
                        + String.format(Locale.US, "%.1f MB", c.sizeBytes / (1024.0 * 1024.0))
                        + "  ·  " + c.dateStr;
                    TextView metaTv = label(meta, 11, textSec, false);
                    metaTv.setPadding(0, dp(2), 0, 0);
                    row.addView(metaTv);

                    row.setOnClickListener(v -> precheckAndConfirmFlash(c.path));
                    flashRecentList.addView(row);
                }
            }
        }
    }

    private TextView miniTag(String text, int color) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 9.5f);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setTextColor(color);
        tv.setPadding(dp(6), dp(2), dp(6), dp(2));
        int bg = (color & 0x00FFFFFF) | (darkMode ? 0x2A000000 : 0x1A000000);
        tv.setBackground(roundBg(bg, 0, 999));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.leftMargin = dp(6);
        tv.setLayoutParams(lp);
        return tv;
    }

    private long parseLong(String s) {
        try { return Long.parseLong(s.trim()); } catch (Exception e) { return 0L; }
    }

    private void loadLatestCachedLog() {
        new Thread(() -> {
            CmdResult r = runSu("ls -1t /sdcard/Documents/ios-log*.bin /sdcard/Download/ios-log*.bin 2>/dev/null | head -n 1");
            if (r.code == 0 && !r.out.isEmpty()) {
                File f = new File(r.out.split("\n")[0].trim());
                parseFileViaSu(f, false, false);
            }
        }).start();
    }

    private void confirmSwitchToIos() {
        if (busy) return;
        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(t("切换到 iOS 27", "Switch to iOS 27"))
            .setMessage(t(
                "手机将立即重启并跳过启动菜单直接进入 iOS 27。\n\n（如需回到澎湃 OS，在 iOS「设置」底部点击「切回澎湃 OS」即可）",
                "The phone will reboot immediately straight into iOS 27.\n\n(To return, tap the HyperOS option at the bottom of iOS Settings.)"))
            .setPositiveButton(t("立即切换", "Reboot Now"), (d, w) -> doSwitchToIos())
            .setNegativeButton(t("取消", "Cancel"), null)
            .show();
    }

    private void doSwitchToIos() {
        busy = true;
        setStatus(t("正在写入 IOSHNEXTios 并切换到 iOS 27…", "Writing IOSHNEXTios and rebooting to iOS 27…"), 0);
        Toast.makeText(this, t("正在切换到 iOS 27…", "Switching to iOS 27…"), Toast.LENGTH_SHORT).show();
        appendAppLog("doSwitchToIos: start");
        new Thread(() -> {
            String cmd =
                "if [ -f /data/adb/ios-hyper/restart-to-ios.sh ]; then\n" +
                "  echo 'mode=external_script'\n" +
                "  exec sh /data/adb/ios-hyper/restart-to-ios.sh\n" +
                "fi\n" +
                "set -e\n" +
                "echo 'mode=builtin'\n" +
                "SLOT=$(getprop ro.boot.slot_suffix)\n" +
                "case \"$SLOT\" in\n" +
                "  _a) M=b; N=1 ;;\n" +
                "  _b) M=a; N=0 ;;\n" +
                "  *) echo \"unknown slot: $SLOT\"; exit 1 ;;\n" +
                "esac\n" +
                "DEV=/dev/block/by-name/boot_$M\n" +
                "[ -e \"$DEV\" ] || { echo \"no $DEV\"; exit 1; }\n" +
                "MAGIC=$(dd if=\"$DEV\" bs=1M skip=8 count=1 2>/dev/null | head -c 8)\n" +
                "MHEX=$(dd if=\"$DEV\" bs=1M skip=8 count=1 2>/dev/null | od -An -tx1 -N16 | tr -d ' \\n')\n" +
                "echo \"target=$DEV magic=$MAGIC hex=$MHEX\"\n" +
                "if [ \"$MAGIC\" != \"IOSHBOOT\" ] && [ \"$(echo \"$MHEX\" | cut -c1-16)\" != \"494f5348424f4f54\" ]; then\n" +
                "  echo \"boot_$M has no IOSHBOOT image (magic='$MAGIC' hex='$MHEX')\"\n" +
                "  echo \"head0=$(dd if=\"$DEV\" bs=4096 count=1 2>/dev/null | od -An -tx1 -N16 | tr -d ' \\n')\"\n" +
                "  echo \"dd_err=$(dd if=\"$DEV\" bs=1M skip=8 count=1 of=/dev/null 2>&1)\"\n" +
                "  exit 1\n" +
                "fi\n" +
                "TMP=/data/local/tmp/ios-hyper-next.bin\n" +
                "dd if=/dev/zero of=\"$TMP\" bs=4096 count=1 2>/dev/null\n" +
                "printf 'IOSHNEXTios' | dd of=\"$TMP\" conv=notrunc 2>/dev/null\n" +
                "dd if=\"$TMP\" of=\"$DEV\" bs=4096 seek=$((95 * 256)) count=1 conv=fsync 2>/dev/null\n" +
                "sync\n" +
                "BACK=$(dd if=\"$DEV\" bs=4096 skip=$((95 * 256)) count=1 2>/dev/null | head -c 11)\n" +
                "rm -f \"$TMP\"\n" +
                "echo \"wish_readback=$BACK\"\n" +
                "[ \"$BACK\" = \"IOSHNEXTios\" ] || { echo \"wish readback mismatch\"; exit 1; }\n" +
                "S=android.hardware.boot.IBootControl/default\n" +
                "SET_OUT=$(service call $S 9 i32 $N 2>&1 || true)\n" +
                "echo \"bootctl_set=$SET_OUT\"\n" +
                "SAID=$(service call $S 1 2>&1 || true)\n" +
                "echo \"bootctl_get=$SAID\"\n" +
                "case \"$SAID\" in\n" +
                "  *\"00000000 0000000$N\"*) ;;\n" +
                "  *) echo \"slot $M could not be made active ($SAID)\"; exit 1 ;;\n" +
                "esac\n" +
                "echo 'restarting to iOS...'\n" +
                "sync\n" +
                "svc power reboot 2>/dev/null || reboot\n";
            CmdResult r = runSu(cmd);
            busy = false;
            if (r.code != 0) {
                runOnUiThread(() -> {
                    new AlertDialog.Builder(this, dialogTheme())
                        .setTitle(t("切换失败 (code=", "Switch failed (code=") + r.code + ")")
                        .setMessage(r.out.isEmpty() ? t("(无输出)", "(no output)") : r.out)
                        .setPositiveButton(t("查看 App 日志", "View App Log"), (d, w) -> exportAppLogDialog())
                        .setNegativeButton(t("知道了", "OK"), null)
                        .show();
                });
                setStatus(t("切换失败 (code=", "Switch failed (code=") + r.code + ")", 3);
            }
        }).start();
    }

    private void pickFromDir(int priority, String displayLabel) {
        if (busy) return;
        setStatus(t("正在扫描 ", "Scanning ") + displayLabel + "…", 0);
        new Thread(() -> {
            String targetName = (priority == 2) ? "WeiXin" : (priority == 3 ? "MiShare" : "");
            String script;
            if (priority == 1) {
                script = "DIR='/sdcard/Download'\n";
            } else {
                script =
                    "DIR='/sdcard/Download/" + targetName + "'\n" +
                    "if [ ! -d \"$DIR\" ]; then\n" +
                    "  DIR=$(find '/sdcard/Download' -mindepth 1 -maxdepth 1 -type d -iname '" + targetName + "' 2>/dev/null | head -n 1)\n" +
                    "fi\n";
            }
            script +=
                "[ -n \"$DIR\" ] && [ -d \"$DIR\" ] || { echo 'MISSING_DIR'; exit 0; }\n" +
                "echo \"DIR=$DIR\"\n" +
                "find \"$DIR\" -maxdepth 1 -type f -iname '*.img' 2>/dev/null | while IFS= read -r f; do\n" +
                "  ep=$(stat -c %Y \"$f\" 2>/dev/null || echo 0)\n" +
                "  sz=$(stat -c %s \"$f\" 2>/dev/null || echo 0)\n" +
                "  mt=$(date -r \"$f\" '+%m-%d %H:%M' 2>/dev/null || echo '')\n" +
                "  echo \"ROW|$ep|$sz|$mt|$f\"\n" +
                "done\n";
            CmdResult r = runSu(script);
            List<BootImageCandidate> found = new ArrayList<>();
            String actualDir = displayLabel;
            boolean missing = r.out.contains("MISSING_DIR");
            if (!missing && r.code == 0 && !r.out.isEmpty()) {
                for (String line : r.out.split("\n")) {
                    if (line.startsWith("DIR=")) {
                        actualDir = line.substring(4).trim();
                    } else if (line.startsWith("ROW|")) {
                        String[] p = line.split("\\|", 5);
                        if (p.length >= 5) {
                            found.add(new BootImageCandidate(
                                priority, parseLong(p[1]), parseLong(p[2]), p[3].trim(), displayLabel, p[4].trim()));
                        }
                    }
                }
            }
            Collections.sort(found, (a, b) -> Long.compare(b.mtimeEpoch, a.mtimeEpoch));
            final String fActualDir = actualDir;
            runOnUiThread(() -> {
                if (priority == 2 && !missing) resolvedDir2 = fActualDir;
                if (priority == 3 && !missing) resolvedDir3 = fActualDir;
                if (missing || found.isEmpty()) {
                    showMsg(t("未找到镜像", "No Image Found"),
                        missing
                            ? t("目录不存在：/sdcard/" + displayLabel + "\n请确认目录已创建或放入 .img 文件。",
                                "Directory not found: /sdcard/" + displayLabel)
                            : t("目录 " + fActualDir + " 下未找到 .img 文件。",
                                "No .img files found in " + fActualDir));
                    setStatus(displayLabel + t(" 中无 .img 文件", " has no .img files"), 2);
                    return;
                }
                int count = Math.min(found.size(), 25);
                String[] labels = new String[count];
                String[] paths = new String[count];
                for (int i = 0; i < count; i++) {
                    BootImageCandidate c = found.get(i);
                    paths[i] = c.path;
                    String tag = c.isBackup ? t(" [备份]", " [BAK]") : (c.isBootName && i == 0 ? t(" [最新]", " [NEW]") : "");
                    labels[i] = c.name + tag + "\n"
                        + String.format(Locale.US, "%.1f MB  ·  %s", c.sizeBytes / (1024.0 * 1024.0), c.dateStr);
                }
                new AlertDialog.Builder(this, dialogTheme())
                    .setTitle(displayLabel + t(" · 选择镜像", " · Select Image"))
                    .setItems(labels, (d, idx) -> precheckAndConfirmFlash(paths[idx]))
                    .setNegativeButton(t("取消", "Cancel"), null)
                    .show();
                setStatus(t("请选择镜像", "Select an image"), 0);
            });
        }).start();
    }

    private void pickViaSaf() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        startActivityForResult(i, REQ_PICK_IMG);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_PICK_IMG && resultCode == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            setStatus(t("正在导入选中文件到临时缓存…", "Copying selected file to cache…"), 0);
            new Thread(() -> {
                try {
                    File dst = new File(getCacheDir(), "flash_candidate.img");
                    try (InputStream is = getContentResolver().openInputStream(uri);
                         FileOutputStream fos = new FileOutputStream(dst)) {
                        byte[] buf = new byte[1024 * 1024];
                        int r;
                        while ((r = is.read(buf)) > 0) {
                            fos.write(buf, 0, r);
                        }
                    }
                    runOnUiThread(() -> precheckAndConfirmFlash(dst.getAbsolutePath()));
                } catch (Exception e) {
                    runOnUiThread(() -> showMsg(t("读取文件失败", "Read Failed"), e.getMessage()));
                    setStatus(t("读取失败", "Read failed"), 3);
                }
            }).start();
        }
    }

    private void precheckAndConfirmFlash(String path) {
        setStatus(t("正在预检镜像与计算 SHA-256…", "Checking image & computing SHA-256…"), 0);
        new Thread(() -> {
            String esc = shQuote(path);
            CmdResult r = runSu(
                "SLOT=$(getprop ro.boot.slot_suffix)\n" +
                "echo SLOT=$SLOT\n" +
                "SZ=$(stat -c %s " + esc + " 2>/dev/null || echo 0)\n" +
                "echo SZ=$SZ\n" +
                "SHA=$(sha256sum " + esc + " 2>/dev/null | awk '{print $1}')\n" +
                "echo SHA=$SHA\n" +
                "MAG=$(dd if=" + esc + " bs=1M skip=8 count=1 2>/dev/null | head -c 8)\n" +
                "MHEX=$(dd if=" + esc + " bs=1M skip=8 count=1 2>/dev/null | od -An -tx1 -N8 | tr -d ' \\n')\n" +
                "if [ \"$MHEX\" = \"494f5348424f4f54\" ]; then MAG=IOSHBOOT; fi\n" +
                "echo MAG=$MAG\n" +
                "SUMF=$(dirname " + esc + ")/SHA256SUMS\n" +
                "if [ -f \"$SUMF\" ]; then echo SUM=$(grep \"$(basename " + esc + ")\" \"$SUMF\" | head -n1); fi\n"
            );
            String slot = "?", sha = "?", mag = "", sum = "";
            long sz = 0;
            for (String line : r.out.split("\n")) {
                if (line.startsWith("SLOT=")) slot = line.substring(5).trim();
                else if (line.startsWith("SZ=")) sz = parseLong(line.substring(3));
                else if (line.startsWith("SHA=")) sha = line.substring(4).trim();
                else if (line.startsWith("MAG=")) mag = line.substring(4).trim();
                else if (line.startsWith("SUM=")) sum = line.substring(4).trim();
            }
            final String fSlot = slot, fSha = sha, fMag = mag, fSum = sum;
            final long fSz = sz;
            runOnUiThread(() -> {
                if (!"_a".equals(fSlot)) {
                    showMsg(t("安全拦截", "Safety Block"),
                        t("当前槽位是 " + fSlot + "（不是 _a），为防止覆盖当前 HyperOS，已禁止写入 boot_b！",
                          "Current slot is " + fSlot + " (not _a). Flashing boot_b is blocked to protect HyperOS."));
                    setStatus(t("已拦截：槽位非 _a", "Blocked: slot != _a"), 3);
                    return;
                }
                if (fSz != BOOT_B_SIZE) {
                    showMsg(t("安全拦截", "Safety Block"),
                        t("镜像大小异常：" + fSz + " 字节（boot_b-avb.img 必须为 100663296 字节 / 96 MiB）。",
                          "Invalid image size: " + fSz + " bytes (must be 100663296 bytes / 96 MiB)."));
                    setStatus(t("已拦截：大小不匹配", "Blocked: wrong size"), 3);
                    return;
                }
                boolean hasMagic = fMag.contains("IOSHBOOT");
                boolean sumMatch = !fSum.isEmpty() && fSum.toLowerCase(Locale.US).contains(fSha.toLowerCase(Locale.US));
                String msg = t("文件: ", "File: ") + new File(path).getName() + "\n"
                    + t("路径: ", "Path: ") + path + "\n"
                    + t("大小: ", "Size: ") + fSz + " B (96 MiB ✓)\n"
                    + t("IOSHBOOT 魔数: ", "IOSHBOOT Magic: ")
                    + (hasMagic ? t("✓ 已检测到", "✓ Detected") : t("⚠ 未检测到（请确认来源！）", "⚠ Missing (verify source!)")) + "\n"
                    + "SHA-256:\n" + fSha + "\n";
                if (!fSum.isEmpty()) {
                    msg += "\n" + t("SHA256SUMS 校验: ", "SHA256SUMS Check: ")
                        + (sumMatch ? t("✓ 一致", "✓ Match") : t("✗ 不一致！", "✗ Mismatch!"));
                }
                msg += t(
                    "\n\n刷写流程：\n1. 自动备份当前 boot_b 到 Download\n2. dd bs=4M conv=fsync 写入 boot_b\n3. 全盘回读校验 SHA-256",
                    "\n\nFlash plan:\n1. Backup current boot_b to Download\n2. dd bs=4M conv=fsync to boot_b\n3. Full readback SHA-256 verify");
                new AlertDialog.Builder(this, dialogTheme())
                    .setTitle(t("确认刷入 boot_b？", "Flash boot_b?"))
                    .setMessage(msg)
                    .setPositiveButton(t("备份并刷入", "Backup & Flash"), (d, w) -> doFlashBootB(path, fSha))
                    .setNegativeButton(t("取消", "Cancel"), null)
                    .show();
                setStatus(t("等待确认刷入", "Awaiting confirmation"), 2);
            });
        }).start();
    }

    private void doFlashBootB(String path, String expSha) {
        if (busy) return;
        busy = true;
        setStatus(t("正在备份旧 boot_b 并写入校验…（约 5–10 秒）", "Backing up & flashing boot_b… (~5–10 s)"), 2);
        String ts = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        String backup = "/sdcard/Download/boot_b-backup-" + ts + ".img";
        String esc = shQuote(path);
        new Thread(() -> {
            CmdResult r = runSu(
                "set -e\n" +
                "[ \"$(getprop ro.boot.slot_suffix)\" = \"_a\" ] || { echo 'ABORT: slot != _a'; exit 1; }\n" +
                "dd if=/dev/block/by-name/boot_b of=" + shQuote(backup) + " bs=1M status=none\n" +
                "dd if=" + esc + " of=/dev/block/by-name/boot_b bs=4M conv=fsync status=none\n" +
                "sync\n" +
                "CHK=$(dd if=/dev/block/by-name/boot_b bs=1M count=96 status=none | sha256sum | awk '{print $1}')\n" +
                "echo CHK=$CHK\n" +
                "if [ \"$CHK\" != " + shQuote(expSha) + " ]; then echo 'ERROR: SHA mismatch'; exit 2; fi\n" +
                "echo BACKUP=" + backup + "\n" +
                "echo FLASH_OK=1\n"
            );
            busy = false;
            runOnUiThread(() -> {
                if (r.code == 0 && r.out.contains("FLASH_OK=1")) {
                    setStatus(t("boot_b 刷入并回读校验通过 ✓", "boot_b flashed & verified ✓"), 1);
                    refreshAll();
                    new AlertDialog.Builder(this, dialogTheme())
                        .setTitle(t("刷入成功 ✓", "Flash Complete ✓"))
                        .setMessage(t(
                            "回读 SHA-256 校验通过！\n旧 boot_b 已备份至：\n" + backup + "\n\n是否立即重启进入 iOS 27？",
                            "Readback SHA-256 verified!\nOld boot_b backed up to:\n" + backup + "\n\nReboot into iOS 27 now?"))
                        .setPositiveButton(t("立即重启到 iOS", "Reboot to iOS"), (d, w) -> doSwitchToIos())
                        .setNegativeButton(t("稍后", "Later"), null)
                        .show();
                } else {
                    setStatus(t("刷入失败 (code=", "Flash failed (code=") + r.code + ")", 3);
                    showMsg(t("刷入失败", "Flash Failed"), r.out);
                }
            });
        }).start();
    }

    private void inspectDsuReadOnly() {
        setStatus(t("正在只读检查 DSU / system 卷…", "Inspecting DSU / system volumes…"), 0);
        new Thread(() -> {
            CmdResult r = runSu(
                "echo '=== /data/gsi/dsu ==='\n" +
                "ls -lh /data/gsi/dsu /data/gsi/dsu/* 2>/dev/null || echo '(none)'\n" +
                "echo '\n=== df -h /data ==='\n" +
                "df -h /data\n" +
                "echo '\n=== /sdcard/Download/*.apfs ==='\n" +
                "ls -lh /sdcard/Download/*.apfs 2>/dev/null || echo '(none)'\n"
            );
            runOnUiThread(() -> {
                showMsg(t("system / DSU 状态（只读）", "system / DSU Status (Read-Only)"),
                    t("说明：system27.apfs 为 5.5 GB 动态卷镜像，不能用 dd 裸写。\n确认实际部署路径后可再接入安全写入。\n\n",
                      "Note: system27.apfs is a 5.5 GB dynamic volume and must not be raw-dd'd.\n\n") + r.out);
                setStatus(t("DSU 只读检查完成", "DSU inspection done"), 1);
            });
        }).start();
    }

    private boolean isCleanableBootImage(BootImageCandidate c) {
        String lower = c.name.toLowerCase(Locale.US);
        return c.isBackup
            || c.isExactSize
            || lower.startsWith("boot_b")
            || lower.startsWith("ios-boot")
            || lower.contains("test-boot");
    }

    private void confirmCleanOldImages() {
        if (busy) return;
        setStatus(t("正在扫描可清理的旧镜像…", "Scanning old images…"), 0);
        new Thread(() -> {
            String script =
                "resolve_dir() {\n" +
                "  p=\"$1\"; name=\"$2\"\n" +
                "  if [ -d \"$p/$name\" ]; then echo \"$p/$name\"; return; fi\n" +
                "  find \"$p\" -mindepth 1 -maxdepth 1 -type d -iname \"$name\" 2>/dev/null | head -n 1\n" +
                "}\n" +
                "scan_one() {\n" +
                "  prio=\"$1\"; label=\"$2\"; dir=\"$3\"\n" +
                "  [ -n \"$dir\" ] && [ -d \"$dir\" ] || return 0\n" +
                "  find \"$dir\" -maxdepth 1 -type f -iname '*.img' 2>/dev/null | while IFS= read -r f; do\n" +
                "    ep=$(stat -c %Y \"$f\" 2>/dev/null || echo 0)\n" +
                "    sz=$(stat -c %s \"$f\" 2>/dev/null || echo 0)\n" +
                "    dt=$(date -r \"$f\" '+%m-%d %H:%M' 2>/dev/null || echo '')\n" +
                "    echo \"IMG|$prio|$ep|$sz|$dt|$label|$f\"\n" +
                "  done\n" +
                "}\n" +
                "D1='/sdcard/Download'\n" +
                "D2=$(resolve_dir '/sdcard/Download' 'WeiXin')\n" +
                "D3=$(resolve_dir '/sdcard/Download' 'MiShare')\n" +
                "scan_one 1 'Download' \"$D1\"\n" +
                "scan_one 2 'Download/WeiXin' \"$D2\"\n" +
                "scan_one 3 'Download/MiShare' \"$D3\"\n";
            CmdResult r = runSu(script);
            List<BootImageCandidate> bootList = new ArrayList<>();
            List<BootImageCandidate> bakList = new ArrayList<>();
            Set<String> seen = new HashSet<>();
            if (r.code == 0 && !r.out.isEmpty()) {
                for (String line : r.out.split("\n")) {
                    if (!line.startsWith("IMG|")) continue;
                    String[] p = line.split("\\|", 7);
                    if (p.length < 7) continue;
                    String fp = p[6].trim();
                    if (!seen.add(fp)) continue;
                    BootImageCandidate c = new BootImageCandidate(
                        (int) parseLong(p[1]), parseLong(p[2]), parseLong(p[3]),
                        p[4].trim(), p[5].trim(), fp);
                    if (!isCleanableBootImage(c)) continue;
                    if (c.isBackup) bakList.add(c);
                    else bootList.add(c);
                }
            }
            Collections.sort(bootList, (a, b) -> {
                int cmp = Long.compare(b.mtimeEpoch, a.mtimeEpoch);
                return cmp != 0 ? cmp : Integer.compare(a.priority, b.priority);
            });
            Collections.sort(bakList, (a, b) -> {
                int cmp = Long.compare(b.mtimeEpoch, a.mtimeEpoch);
                return cmp != 0 ? cmp : Integer.compare(a.priority, b.priority);
            });

            List<BootImageCandidate> keepList = new ArrayList<>();
            List<String> keepTags = new ArrayList<>();
            List<BootImageCandidate> delList = new ArrayList<>();

            for (int i = 0; i < bootList.size(); i++) {
                if (i == 0) {
                    keepList.add(bootList.get(i));
                    keepTags.add(t("最新", "Latest"));
                } else if (i == 1) {
                    keepList.add(bootList.get(i));
                    keepTags.add(t("上一版", "Previous"));
                } else {
                    delList.add(bootList.get(i));
                }
            }
            for (int i = 0; i < bakList.size(); i++) {
                if (i == 0) {
                    keepList.add(bakList.get(i));
                    keepTags.add(t("最新备份", "Latest backup"));
                } else {
                    delList.add(bakList.get(i));
                }
            }

            long totalDelBytes = 0;
            for (BootImageCandidate c : delList) totalDelBytes += c.sizeBytes;
            final long fTotalDelBytes = totalDelBytes;

            runOnUiThread(() -> {
                if (delList.isEmpty()) {
                    StringBuilder info = new StringBuilder();
                    info.append(t("当前没有可清理的旧 boot 镜像（策略：保留最新 + 上一版 + 最新 1 份备份）。\n",
                                  "No old boot images to clean (keeps latest + previous + latest backup).\n"));
                    if (!keepList.isEmpty()) {
                        info.append('\n').append(t("已保留：", "Kept:")).append('\n');
                        for (int i = 0; i < keepList.size(); i++) {
                            BootImageCandidate c = keepList.get(i);
                            info.append("• [").append(keepTags.get(i)).append("] ")
                                .append(c.sourceLabel.replace("Download/", "")).append('/').append(c.name).append('\n');
                        }
                    }
                    showMsg(t("无需清理", "Nothing to Clean"), info.toString().trim());
                    setStatus(t("无需清理旧镜像", "No old images to clean"), 1);
                    return;
                }
                StringBuilder msg = new StringBuilder();
                msg.append(t("保留（最新 + 上一版 + 最新备份）：\n", "Keep (latest + previous + latest backup):\n"));
                for (int i = 0; i < keepList.size(); i++) {
                    BootImageCandidate c = keepList.get(i);
                    msg.append("• [").append(keepTags.get(i)).append("] ")
                       .append(c.sourceLabel.replace("Download/", "")).append('/').append(c.name).append('\n');
                }
                msg.append('\n').append(String.format(Locale.US,
                    isZh ? "将删除 %d 个旧镜像（约释放 %.1f MB）：\n"
                         : "Will delete %d old image(s) (~%.1f MB):\n",
                    delList.size(), fTotalDelBytes / (1024.0 * 1024.0)));
                for (BootImageCandidate c : delList) {
                    msg.append("× ").append(c.sourceLabel.replace("Download/", "")).append('/').append(c.name)
                       .append(String.format(Locale.US, " (%.1f MB · %s)\n", c.sizeBytes / (1024.0 * 1024.0), c.dateStr));
                }
                new AlertDialog.Builder(this, dialogTheme())
                    .setTitle(t("清理旧镜像？", "Clean Old Images?"))
                    .setMessage(msg.toString().trim())
                    .setPositiveButton(t("确认删除", "Delete"), (d, w) -> doCleanOldImages(delList))
                    .setNegativeButton(t("取消", "Cancel"), null)
                    .show();
                setStatus(t("等待确认清理", "Awaiting cleanup confirmation"), 2);
            });
        }).start();
    }

    private void doCleanOldImages(List<BootImageCandidate> delList) {
        if (busy || delList.isEmpty()) return;
        busy = true;
        setStatus(t("正在清理旧镜像…", "Cleaning old images…"), 0);
        new Thread(() -> {
            int deleted = 0;
            long freed = 0;
            StringBuilder failBuf = new StringBuilder();
            for (BootImageCandidate c : delList) {
                CmdResult r = runSu("rm -f " + shQuote(c.path) + " && [ ! -e " + shQuote(c.path) + " ]");
                if (r.code == 0) {
                    deleted++;
                    freed += c.sizeBytes;
                    appendAppLog("cleanOldImages: deleted " + c.path);
                } else {
                    failBuf.append(c.name).append(": ").append(r.out).append('\n');
                }
            }
            busy = false;
            final int fDel = deleted;
            final long fFreed = freed;
            final String fFail = failBuf.toString().trim();
            runOnUiThread(() -> {
                String summary = String.format(Locale.US,
                    isZh ? "已清理 %d 个旧镜像，释放约 %.1f MB。\n已保留最新镜像、上一版与最新备份。"
                         : "Deleted %d old image(s), freed ~%.1f MB.\nKept latest, previous, and latest backup.",
                    fDel, fFreed / (1024.0 * 1024.0));
                if (!fFail.isEmpty()) {
                    summary += "\n\n" + t("删除失败：\n", "Failed:\n") + fFail;
                }
                showMsg(t("清理完成", "Cleanup Done"), summary);
                setStatus(String.format(Locale.US,
                    isZh ? "已清理 %d 个旧镜像（释放 %.1f MB）" : "Cleaned %d image(s) (%.1f MB)",
                    fDel, fFreed / (1024.0 * 1024.0)), fFail.isEmpty() ? 1 : 2);
                scanBootImages(false);
            });
        }).start();
    }

    private void extractLog() {
        if (busy) return;
        busy = true;
        setStatus(t("正在从 boot_b 提取日志至文档文件夹…", "Extracting boot_b log to Documents…"), 0);
        String ts = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        String binName = "ios-log-" + ts + ".bin";
        String binPath = LOG_EXPORT_DIR + "/" + binName;
        String fgPath = LOG_EXPORT_DIR + "/hyperos-fg-" + ts + ".txt";
        appendAppLog("extractLog: exporting " + binName + " (App log NOT merged)");
        new Thread(() -> {
            CmdResult r = runSu(
                "set -e\n" +
                "mkdir -p " + shQuote(LOG_EXPORT_DIR) + "\n" +
                "dd if=/dev/block/by-name/boot_b bs=1M skip=92 count=3 of=" + shQuote(binPath) + " status=none\n" +
                "{\n" +
                "  for f in capacity voltage_now current_now temp cycle_count; do\n" +
                "    printf '%s:' \"/sys/class/power_supply/battery/$f\"\n" +
                "    cat \"/sys/class/power_supply/battery/$f\"\n" +
                "  done\n" +
                "} > " + shQuote(fgPath) + "\n" +
                "cat " + shQuote(fgPath) + "\n"
            );
            busy = false;
            if (r.code != 0) {
                runOnUiThread(() -> showMsg(t("提取失败 (code=", "Extract failed (code=") + r.code + ")", r.out));
                setStatus(t("提取失败", "Extract failed"), 3);
                return;
            }
            lastHyperFg = r.out.trim();
            lastLogBin = new File(binPath);
            pruneOldLogsLocked();
            parseFileViaSu(lastLogBin, true, true);
        }).start();
    }

    private void pickExistingBin() {
        new Thread(() -> {
            CmdResult r = runSu("ls -1t /sdcard/Documents/*.bin /sdcard/Download/*.bin 2>/dev/null | head -n 20");
            runOnUiThread(() -> {
                if (r.code != 0 || r.out.isEmpty()) {
                    showMsg(t("未找到 .bin 日志", "No .bin Logs Found"),
                        t("请先点击「提取最新日志」。", "Tap \"Extract Latest Log\" first."));
                    return;
                }
                String[] paths = r.out.split("\n");
                String[] names = new String[paths.length];
                for (int i = 0; i < paths.length; i++) {
                    File f = new File(paths[i].trim());
                    String dir = f.getParentFile() != null ? f.getParentFile().getName() + "/" : "";
                    names[i] = dir + f.getName();
                }
                new AlertDialog.Builder(this, dialogTheme())
                    .setTitle(t("选择 .bin 日志查看", "Open .bin Log"))
                    .setItems(names, (d, idx) -> {
                        File f = new File(paths[idx].trim());
                        lastLogBin = f;
                        parseFileViaSu(f, true, false);
                    })
                    .setNegativeButton(t("取消", "Cancel"), null)
                    .show();
            });
        }).start();
    }

    private void parseFileViaSu(File srcBin, boolean toast, boolean savedToDocs) {
        new Thread(() -> {
            try {
                File shareDir = new File(getCacheDir(), "share");
                if (!shareDir.exists()) shareDir.mkdirs();
                File localBin = new File(shareDir, srcBin.getName());
                CmdResult cp = runSu("cp -f " + shQuote(srcBin.getAbsolutePath()) + " " + shQuote(localBin.getAbsolutePath())
                    + " && chmod 644 " + shQuote(localBin.getAbsolutePath()));
                if (cp.code != 0) {
                    setStatus(t("读取日志失败", "Failed to read log"), 3);
                    return;
                }
                LogParser.ParsedLog p = LogParser.parse(localBin);
                parsedLog = p;
                lastLogBin = localBin;

                runOnUiThread(() -> {
                    renderLogUi();
                    scanExtractedLogs();
                    setStatus(
                        isZh ? ("已加载 " + srcBin.getName() + "（" + p.lines.size() + " 行 · 崩溃 " + p.errCount + "）")
                             : ("Loaded " + srcBin.getName() + " (" + p.lines.size() + " lines · " + p.errCount + " crashes)"),
                        p.hasMagic ? 1 : 2);
                    if (toast) {
                        String prefix = savedToDocs
                            ? t("已保存至文档并解析：", "Saved to Documents & parsed: ")
                            : t("已解析：", "Parsed: ");
                        Toast.makeText(this, prefix + srcBin.getName(), Toast.LENGTH_SHORT).show();
                    }
                });
            } catch (Exception e) {
                setStatus(t("解析异常: ", "Parse error: ") + e.getMessage(), 3);
            }
        }).start();
    }

    private void shareRawBundle() {
        if (lastLogBin == null || !lastLogBin.exists()) {
            showMsg(t("暂无日志", "No Log Loaded"), t("请先点击「提取最新日志」。", "Tap \"Extract Latest Log\" first."));
            return;
        }
        try {
            File shareDir = new File(getCacheDir(), "share");
            if (!shareDir.exists()) shareDir.mkdirs();
            ArrayList<Uri> uris = new ArrayList<>();
            uris.add(ShareProvider.uriFor(lastLogBin));
            if (lastHyperFg != null && !lastHyperFg.isEmpty()) {
                File fg = new File(shareDir, "hyperos-fg-latest.txt");
                try (FileOutputStream fos = new FileOutputStream(fg)) {
                    fos.write(lastHyperFg.getBytes(StandardCharsets.UTF_8));
                }
                uris.add(ShareProvider.uriFor(fg));
            }
            Intent share = new Intent(Intent.ACTION_SEND_MULTIPLE);
            share.setType("*/*");
            share.putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris);
            share.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            startActivity(Intent.createChooser(share, t("分享日志 (.bin + 电量)", "Share Log (.bin + FG)")));
        } catch (Exception e) {
            showMsg(t("分享失败", "Share Failed"), e.getMessage());
        }
    }

    private void pruneOldLogsLocked() {
        // Keep at most MAX_LOG_ROUNDS (4) rounds of logs in /sdcard/Documents and app share cache
        String dir = shQuote(LOG_EXPORT_DIR);
        String pruneCmd =
            "keep=" + MAX_LOG_ROUNDS + "\n" +
            "ls -1t " + dir + "/ios-log-*.bin 2>/dev/null | tail -n +$((keep + 1)) | while IFS= read -r old; do rm -f \"$old\"; done\n" +
            "ls -1t " + dir + "/hyperos-fg-*.txt 2>/dev/null | tail -n +$((keep + 1)) | while IFS= read -r old; do rm -f \"$old\"; done\n" +
            "ls -1t " + dir + "/ios-log-*.txt " + dir + "/ios-fp-ir-*.txt 2>/dev/null | tail -n +$((keep + 1)) | while IFS= read -r old; do rm -f \"$old\"; done\n";
        runSu(pruneCmd, false);
        try {
            File shareDir = new File(getCacheDir(), "share");
            if (shareDir.exists()) {
                File[] all = shareDir.listFiles();
                if (all != null) {
                    List<File> bins = new ArrayList<>();
                    List<File> txts = new ArrayList<>();
                    for (File f : all) {
                        String n = f.getName();
                        if (n.startsWith("ios-log-") && n.endsWith(".bin")) bins.add(f);
                        else if ((n.startsWith("ios-log-") || n.startsWith("ios-fp-ir-") || n.startsWith("hyperos-fg-")) && n.endsWith(".txt")) txts.add(f);
                    }
                    Collections.sort(bins, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
                    Collections.sort(txts, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
                    for (int i = MAX_LOG_ROUNDS; i < bins.size(); i++) bins.get(i).delete();
                    for (int i = MAX_LOG_ROUNDS * 2; i < txts.size(); i++) txts.get(i).delete();
                }
            }
        } catch (Throwable ignored) {}
    }

    private void scanExtractedLogs() {
        new Thread(() -> {
            pruneOldLogsLocked();
            CmdResult r = runSu(
                "for f in $(ls -1t " + shQuote(LOG_EXPORT_DIR) + "/ios-log-*.bin " +
                shQuote(LOG_EXPORT_DIR) + "/ios-log-*.txt " +
                shQuote(LOG_EXPORT_DIR) + "/ios-fp-ir-*.txt 2>/dev/null | head -n 12); do\n" +
                "  [ -f \"$f\" ] || continue\n" +
                "  sz=$(stat -c '%s' \"$f\" 2>/dev/null || wc -c < \"$f\")\n" +
                "  mt=$(stat -c '%Y' \"$f\" 2>/dev/null || echo 0)\n" +
                "  bn=$(basename \"$f\")\n" +
                "  fg=''\n" +
                "  case \"$bn\" in\n" +
                "    ios-log-*.bin)\n" +
                "      ts=${bn#ios-log-}; ts=${ts%.bin}\n" +
                "      cand=" + shQuote(LOG_EXPORT_DIR) + "/hyperos-fg-${ts}.txt\n" +
                "      [ -f \"$cand\" ] && fg=\"$cand\"\n" +
                "      ;;\n" +
                "  esac\n" +
                "  printf '%s|%s|%s|%s\\n' \"$f\" \"$sz\" \"$mt\" \"$fg\"\n" +
                "done"
            );
            List<LogFileEntry> found = new ArrayList<>();
            SimpleDateFormat df = new SimpleDateFormat("MM-dd HH:mm", Locale.US);
            if (r.code == 0 && !r.out.trim().isEmpty()) {
                for (String line : r.out.trim().split("\n")) {
                    String[] parts = line.split("\\|", -1);
                    if (parts.length < 3) continue;
                    String path = parts[0].trim();
                    File f = new File(path);
                    long sz = 0, mt = 0;
                    try { sz = Long.parseLong(parts[1].trim()); } catch (Exception ignored) {}
                    try { mt = Long.parseLong(parts[2].trim()); } catch (Exception ignored) {}
                    String ds = mt > 0 ? df.format(new Date(mt * 1000L)) : "";
                    String fgPath = (parts.length >= 4 && !parts[3].trim().isEmpty()) ? parts[3].trim() : null;
                    String fgName = fgPath != null ? new File(fgPath).getName() : null;
                    found.add(new LogFileEntry(path, f.getName(), sz, ds, fgPath, fgName));
                    if (found.size() >= MAX_LOG_ROUNDS) break;
                }
            }
            runOnUiThread(() -> {
                scannedLogs.clear();
                scannedLogs.addAll(found);
                renderLogFilesList();
                scheduleBackdropRefresh();
            });
        }).start();
    }

    private void renderLogFilesList() {
        if (logFilesList == null) return;
        logFilesList.removeAllViews();
        if (scannedLogs.isEmpty()) {
            TextView empty = label(t("暂无已提取日志，请点击上方「提取最新日志」（最多保留 4 轮）。", "No extracted logs yet (keeps up to 4 rounds)."), 12, textSec, false);
            empty.setPadding(0, dp(6), 0, dp(2));
            logFilesList.addView(empty);
            return;
        }
        int showCount = Math.min(scannedLogs.size(), MAX_LOG_ROUNDS);
        String activeBinName = lastLogBin != null ? lastLogBin.getName() : "";
        for (int i = 0; i < showCount; i++) {
            final LogFileEntry item = scannedLogs.get(i);
            boolean isActive = !activeBinName.isEmpty() && activeBinName.equals(item.name);

            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            int fill = isActive
                ? ((green & 0x00FFFFFF) | (darkMode ? 0x1F000000 : 0x14000000))
                : bgCardAlt;
            int st = isActive
                ? ((green & 0x00FFFFFF) | 0x55000000)
                : border;
            row.setBackground(rippleBg(fill, st, 14));
            row.setPadding(dp(11), dp(8), dp(10), dp(8));
            LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            rlp.topMargin = dp(6);
            row.setLayoutParams(rlp);

            LinearLayout infoCol = new LinearLayout(this);
            infoCol.setOrientation(LinearLayout.VERTICAL);
            infoCol.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            LinearLayout titleRow = new LinearLayout(this);
            titleRow.setOrientation(LinearLayout.HORIZONTAL);
            titleRow.setGravity(Gravity.CENTER_VERTICAL);
            TextView nameTv = label(item.name, 12, isActive ? green : textPri, true);
            nameTv.setSingleLine(true);
            nameTv.setEllipsize(TextUtils.TruncateAt.MIDDLE);
            nameTv.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
            titleRow.addView(nameTv);
            if (isActive) {
                TextView tag = miniTag(t("当前", "ACTIVE"), green);
                LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                tlp.leftMargin = dp(6);
                tag.setLayoutParams(tlp);
                titleRow.addView(tag);
            }
            infoCol.addView(titleRow);

            String szStr = item.sizeBytes >= 1024 * 1024
                ? String.format(Locale.US, "%.1f MB", item.sizeBytes / (1024.0 * 1024.0))
                : String.format(Locale.US, "%.1f KB", Math.max(0.1, item.sizeBytes / 1024.0));
            TextView metaTv = label(szStr + (item.dateStr.isEmpty() ? "" : ("  ·  " + item.dateStr)), 11, textSec, false);
            metaTv.setPadding(0, dp(2), 0, 0);
            infoCol.addView(metaTv);

            infoCol.setOnClickListener(v -> {
                if (item.name.endsWith(".bin")) {
                    parseFileViaSu(new File(item.path), true, false);
                } else {
                    shareSinglePath(item.path, item.name);
                }
            });
            row.addView(infoCol);

            if (item.pairedFgPath != null && item.pairedFgName != null) {
                TextView fgBtn = label(t("电量", "FG"), 11, textPri, true);
                fgBtn.setPadding(dp(9), dp(6), dp(9), dp(6));
                fgBtn.setBackground(rippleBg(bgCard, border, 999));
                LinearLayout.LayoutParams flp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                flp.leftMargin = dp(6);
                fgBtn.setLayoutParams(flp);
                fgBtn.setOnClickListener(v -> shareSinglePath(item.pairedFgPath, item.pairedFgName));
                row.addView(fgBtn);
            }

            TextView shareBtn = label(t("分享", "Share"), 12, onAccent, true);
            shareBtn.setPadding(dp(11), dp(6), dp(11), dp(6));
            shareBtn.setBackground(rippleBg(accent, 0, 999));
            LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            slp.leftMargin = dp(6);
            shareBtn.setLayoutParams(slp);
            shareBtn.setOnClickListener(v -> shareSinglePath(item.path, item.name));
            row.addView(shareBtn);

            logFilesList.addView(row);
        }
    }

    private void shareSinglePath(String filePath, String fileName) {
        new Thread(() -> {
            try {
                File shareDir = new File(getCacheDir(), "share");
                if (!shareDir.exists()) shareDir.mkdirs();
                File local = new File(shareDir, fileName);
                CmdResult cp = runSu("cp -f " + shQuote(filePath) + " " + shQuote(local.getAbsolutePath())
                    + " && chmod 644 " + shQuote(local.getAbsolutePath()));
                if (cp.code != 0 || !local.exists()) {
                    runOnUiThread(() -> showMsg(t("分享失败", "Share Failed"), t("无法读取文件：", "Cannot read: ") + fileName));
                    return;
                }
                String mime = fileName.endsWith(".txt") ? "text/plain" : "application/octet-stream";
                runOnUiThread(() -> {
                    Intent share = new Intent(Intent.ACTION_SEND);
                    share.setType(mime);
                    share.putExtra(Intent.EXTRA_STREAM, ShareProvider.uriFor(local));
                    share.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                    startActivity(Intent.createChooser(share, t("分享文件：", "Share: ") + fileName));
                });
            } catch (Exception e) {
                runOnUiThread(() -> showMsg(t("分享失败", "Share Failed"), e.getMessage()));
            }
        }).start();
    }

    private void exportCurrentSelectedLog() {
        if (currentCat != LogParser.CAT_APP_LOG && parsedLog == null) {
            showMsg(t("暂无日志", "No Log Loaded"), t("请先点击「提取最新日志」。", "Tap \"Extract Latest\" first."));
            return;
        }
        String text = LogParser.formatCategory(parsedLog, currentCat, lastHyperFg, readAppLogText(), isZh);
        String catName = LogParser.catNames(isZh)[currentCat];
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("ios-hyper-log", text));
        }
        new Thread(() -> {
            try {
                File shareDir = new File(getCacheDir(), "share");
                if (!shareDir.exists()) shareDir.mkdirs();
                String slug = "cat" + currentCat;
                if (currentCat == LogParser.CAT_SUMMARY) slug = "summary";
                else if (currentCat == LogParser.CAT_FP) slug = "fp";
                else if (currentCat == LogParser.CAT_IR) slug = "ir";
                else if (currentCat == LogParser.CAT_2FA_NET) slug = "2fa-awdl";
                else if (currentCat == LogParser.CAT_APP_LOG) slug = "app";
                String name = "ios-log-" + slug + "-" +
                    new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date()) + ".txt";
                File out = new File(shareDir, name);
                try (FileOutputStream fos = new FileOutputStream(out)) {
                    fos.write(text.getBytes(StandardCharsets.UTF_8));
                }
                runSu("mkdir -p " + shQuote(LOG_EXPORT_DIR) + " && cp -f " + shQuote(out.getAbsolutePath())
                    + " " + shQuote(LOG_EXPORT_DIR + "/" + name));
                pruneOldLogsLocked();
                runOnUiThread(() -> {
                    scanExtractedLogs();
                    Toast.makeText(this,
                        t("已导出「" + catName + "」并复制，可在上方列表一键分享",
                          "Exported \"" + catName + "\" & copied; tap Share above"),
                        Toast.LENGTH_SHORT).show();
                });
            } catch (Exception e) {
                runOnUiThread(() -> showMsg(t("导出失败", "Export Failed"), e.getMessage()));
            }
        }).start();
    }

    private void confirmCleanLogs() {
        if (scannedLogs.isEmpty()) {
            Toast.makeText(this, t("暂无可清理的日志文件", "No log files to clean"), Toast.LENGTH_SHORT).show();
            return;
        }
        long totalBytes = 0;
        for (LogFileEntry e : scannedLogs) totalBytes += e.sizeBytes;
        String szStr = String.format(Locale.US, "%.1f MB", totalBytes / (1024.0 * 1024.0));
        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(t("清理已提取日志", "Clean Extracted Logs"))
            .setMessage(t("将删除 Documents 中全部 " + scannedLogs.size() + " 个已提取日志文件（约 " + szStr + "）及缓存副本，不影响任何系统或 Boot 镜像。确认清理？",
                          "Delete all " + scannedLogs.size() + " extracted log files (~" + szStr + ") in Documents and cache? Boot images are untouched."))
            .setPositiveButton(t("确认清理", "Clean"), (d, w) -> {
                new Thread(() -> {
                    runSu("rm -f " + shQuote(LOG_EXPORT_DIR) + "/ios-log-*.bin " +
                          shQuote(LOG_EXPORT_DIR) + "/hyperos-fg-*.txt " +
                          shQuote(LOG_EXPORT_DIR) + "/ios-log-*.txt " +
                          shQuote(LOG_EXPORT_DIR) + "/ios-fp-ir-*.txt");
                    File shareDir = new File(getCacheDir(), "share");
                    if (shareDir.exists()) {
                        File[] fs = shareDir.listFiles();
                        if (fs != null) {
                            for (File f : fs) {
                                if (f.getName().endsWith(".bin") || f.getName().endsWith(".txt")) {
                                    //noinspection ResultOfMethodCallIgnored
                                    f.delete();
                                }
                            }
                        }
                    }
                    runOnUiThread(() -> {
                        parsedLog = null;
                        lastLogBin = null;
                        renderLogUi();
                        scanExtractedLogs();
                        Toast.makeText(this, t("已清理全部日志", "Cleaned all logs"), Toast.LENGTH_SHORT).show();
                    });
                }).start();
            })
            .setNegativeButton(t("取消", "Cancel"), null)
            .show();
    }

    private void showMoreLogActions() {
        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(t("日志更多操作", "More Log Actions"))
            .setItems(new String[]{
                t("打开已有 .bin 日志", "Open existing .bin"),
                t("分享 .bin + HyperOS 电量", "Share .bin + HyperOS FG"),
                t("查看 / 复制 App 运行日志", "View / Copy App Log"),
                t("DSU 只读检查", "DSU Read-Only Check")
            }, (d, which) -> {
                if (which == 0) pickExistingBin();
                else if (which == 1) shareRawBundle();
                else if (which == 2) exportAppLogDialog();
                else if (which == 3) inspectDsuReadOnly();
            })
            .show();
    }

    private void copyFpIrReport() {
        if (parsedLog == null) {
            showMsg(t("暂无日志", "No Log Loaded"), t("请先点击「提取最新日志」。", "Tap \"Extract Latest Log\" first."));
            return;
        }
        String text = LogParser.formatFpIrBundle(parsedLog, isZh);
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("ios-hyper-fp-ir", text));
        }
        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(t("已复制指纹 + 红外 + 2FA 专项报告", "Copied FP + IR + 2FA Report"))
            .setMessage(text.length() > 3500 ? text.substring(0, 3500) + "\n... (full report copied)" : text)
            .setPositiveButton(t("导出 .txt 并分享", "Export .txt & Share"), (d, w) -> {
                new Thread(() -> {
                    try {
                        File shareDir = new File(getCacheDir(), "share");
                        if (!shareDir.exists()) shareDir.mkdirs();
                        String name = "ios-fp-ir-" +
                            new SimpleDateFormat("MMdd-HHmmss", Locale.US).format(new Date()) + ".txt";
                        File out = new File(shareDir, name);
                        try (FileOutputStream fos = new FileOutputStream(out)) {
                            fos.write(text.getBytes(StandardCharsets.UTF_8));
                        }
                        runSu("mkdir -p " + shQuote(LOG_EXPORT_DIR) + " && cp -f " + shQuote(out.getAbsolutePath())
                            + " " + shQuote(LOG_EXPORT_DIR + "/" + name));
                        runOnUiThread(() -> {
                            Intent share = new Intent(Intent.ACTION_SEND);
                            share.setType("text/plain");
                            share.putExtra(Intent.EXTRA_STREAM, ShareProvider.uriFor(out));
                            share.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                            startActivity(Intent.createChooser(share, t("分享指纹+红外报告", "Share FP+IR Report")));
                        });
                    } catch (Exception e) {
                        runOnUiThread(() -> showMsg(t("导出失败", "Export Failed"), e.getMessage()));
                    }
                }).start();
            })
            .setNegativeButton(t("关闭", "Close"), null)
            .show();
    }

    private void exportOrCopyCategory() {
        if (currentCat != LogParser.CAT_APP_LOG && parsedLog == null) {
            showMsg(t("暂无日志", "No Log Loaded"), t("请先点击「提取最新日志」。", "Tap \"Extract Latest Log\" first."));
            return;
        }
        String text = LogParser.formatCategory(parsedLog, currentCat, lastHyperFg, readAppLogText(), isZh);
        String catName = LogParser.catNames(isZh)[currentCat];

        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(t("当前分类：", "Category: ") + catName)
            .setItems(new String[]{
                t("复制到剪贴板", "Copy to clipboard"),
                t("导出 .txt 到文档文件夹并分享", "Export .txt to Documents & share")
            }, (d, which) -> {
                if (which == 0) {
                    ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
                    if (cm != null) {
                        cm.setPrimaryClip(ClipData.newPlainText("ios-hyper-log", text));
                        Toast.makeText(this, t("已复制当前分类内容", "Copied category content"), Toast.LENGTH_SHORT).show();
                    }
                } else {
                    new Thread(() -> {
                        try {
                            File shareDir = new File(getCacheDir(), "share");
                            if (!shareDir.exists()) shareDir.mkdirs();
                            String name = "ios-log-cat" + currentCat + "-" +
                                new SimpleDateFormat("MMdd-HHmmss", Locale.US).format(new Date()) + ".txt";
                            File out = new File(shareDir, name);
                            try (FileOutputStream fos = new FileOutputStream(out)) {
                                fos.write(text.getBytes(StandardCharsets.UTF_8));
                            }
                            runSu("mkdir -p " + shQuote(LOG_EXPORT_DIR) + " && cp -f " + shQuote(out.getAbsolutePath())
                                + " " + shQuote(LOG_EXPORT_DIR + "/" + name));
                            runOnUiThread(() -> {
                                Intent share = new Intent(Intent.ACTION_SEND);
                                share.setType("text/plain");
                                share.putExtra(Intent.EXTRA_STREAM, ShareProvider.uriFor(out));
                                share.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                                startActivity(Intent.createChooser(share, t("分享分类日志", "Share Category Log")));
                            });
                        } catch (Exception e) {
                            runOnUiThread(() -> showMsg(t("导出失败", "Export Failed"), e.getMessage()));
                        }
                    }).start();
                }
            })
            .setNegativeButton(t("取消", "Cancel"), null)
            .show();
    }

    private void showMsg(String title, String body) {
        new AlertDialog.Builder(this, dialogTheme())
            .setTitle(title)
            .setMessage(body)
            .setPositiveButton(t("知道了", "OK"), null)
            .show();
    }

    private static String shQuote(String s) {
        return "'" + s.replace("'", "'\"'\"'") + "'";
    }

    /*
     * Real-time frosted glass backdrop view (API 31+ RenderNode + RenderEffect blur).
     * Samples the sibling pageHost strictly behind this capsule pill with re-entrancy guard.
     */
    private class GlassBackdropView extends View {
        private View sourceView;
        private RenderNode blurNode;
        private boolean drawingBlur = false;
        private final int[] srcLoc = new int[2];
        private final int[] dstLoc = new int[2];
        private float blurRadiusPx;

        GlassBackdropView(Context ctx) {
            super(ctx);
            blurRadiusPx = dpF(30);
            try {
                blurNode = new RenderNode("glass_nav_blur");
            } catch (Throwable ignored) {
                blurNode = null;
            }
        }

        void setSourceView(View v) {
            sourceView = v;
        }

        @Override
        protected void onDraw(Canvas canvas) {
            if (drawingBlur || sourceView == null || blurNode == null || !canvas.isHardwareAccelerated()) {
                return;
            }
            int w = getWidth();
            int h = getHeight();
            if (w <= 0 || h <= 0) return;

            drawingBlur = true;
            try {
                sourceView.getLocationInWindow(srcLoc);
                getLocationInWindow(dstLoc);
                float dx = dstLoc[0] - srcLoc[0];
                float dy = dstLoc[1] - srcLoc[1];

                blurNode.setPosition(0, 0, w, h);
                blurNode.setRenderEffect(RenderEffect.createBlurEffect(
                    blurRadiusPx, blurRadiusPx, Shader.TileMode.CLAMP));

                RecordingCanvas rc = blurNode.beginRecording(w, h);
                try {
                    rc.drawColor(bgPage);
                    rc.translate(-dx, -dy);
                    sourceView.draw(rc);
                } finally {
                    blurNode.endRecording();
                }
                canvas.drawRenderNode(blurNode);
            } catch (Throwable ignored) {
                // Graceful fallback: GlassBorderDrawable still renders translucent frosted glass
            } finally {
                drawingBlur = false;
            }
        }
    }

    /*
     * Frosted glass tint overlay + top specular sheen + crisp capsule rim stroke.
     */
    private static class GlassBorderDrawable extends android.graphics.drawable.Drawable {
        private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint sheenPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF rect = new RectF();
        private final boolean dark;
        private final float radius;
        private final float strokeW;

        GlassBorderDrawable(boolean dark, float radiusPx, float strokeWidthPx) {
            this.dark = dark;
            this.radius = radiusPx;
            this.strokeW = strokeWidthPx;
            strokePaint.setStyle(Paint.Style.STROKE);
            strokePaint.setStrokeWidth(strokeWidthPx);
        }

        @Override
        protected void onBoundsChange(android.graphics.Rect b) {
            super.onBoundsChange(b);
            rect.set(b.left + strokeW * 0.5f, b.top + strokeW * 0.5f,
                b.right - strokeW * 0.5f, b.bottom - strokeW * 0.5f);
            float h = Math.max(1f, b.height());
            fillPaint.setColor(dark ? 0xAD111827 : 0xCCF8FAFC);
            sheenPaint.setShader(new android.graphics.LinearGradient(
                0, b.top, 0, b.top + h * 0.50f,
                dark ? 0x2EFFFFFF : 0x7AFFFFFF,
                0x00FFFFFF,
                Shader.TileMode.CLAMP));
            strokePaint.setShader(new android.graphics.LinearGradient(
                0, b.top, 0, b.bottom,
                dark ? new int[]{0x66FFFFFF, 0x22FFFFFF, 0x3A38BDF8}
                     : new int[]{0xFFFFFFFF, 0x260F172A, 0x2E0284C7},
                new float[]{0f, 0.55f, 1f},
                Shader.TileMode.CLAMP));
        }

        @Override
        public void draw(Canvas canvas) {
            canvas.drawRoundRect(rect, radius, radius, fillPaint);
            canvas.drawRoundRect(rect, radius, radius, sheenPaint);
            canvas.drawRoundRect(rect, radius, radius, strokePaint);
        }

        @Override public void setAlpha(int alpha) {}
        @Override public void setColorFilter(android.graphics.ColorFilter cf) {}
        @Override @SuppressWarnings("deprecation") public int getOpacity() { return android.graphics.PixelFormat.TRANSLUCENT; }
    }

    /*
     * Lightweight horizontal swipe pager (zero androidx) with VelocityTracker,
     * edge resistance, OverScroller snap, and live progress callback for the glass pill.
     */
    private class SwipePager extends ViewGroup {
        private final OverScroller scroller;
        private final int touchSlop;
        private final int minFlingVel;
        private VelocityTracker vt;
        private float downX, downY, lastX;
        private boolean dragging = false;
        private boolean settling = false;
        private int currentPage = 0;
        private OnPageProgressListener listener;

        SwipePager(Context ctx) {
            super(ctx);
            scroller = new OverScroller(ctx, new DecelerateInterpolator(1.6f));
            ViewConfiguration vc = ViewConfiguration.get(ctx);
            touchSlop = vc.getScaledTouchSlop();
            minFlingVel = (int) dpF(420);
        }

        void setOnPageProgressListener(OnPageProgressListener l) {
            this.listener = l;
        }

        void setCurrentPage(int page, boolean animate) {
            int count = getChildCount();
            if (count == 0) return;
            int target = Math.max(0, Math.min(count - 1, page));
            currentPage = target;
            int w = getWidth();
            if (w <= 0) {
                post(() -> setCurrentPage(target, false));
                return;
            }
            int targetX = target * w;
            if (!scroller.isFinished()) scroller.abortAnimation();
            if (animate) {
                int dx = targetX - getScrollX();
                if (dx != 0) {
                    settling = true;
                    scroller.startScroll(getScrollX(), 0, dx, 0, 260);
                    postInvalidateOnAnimation();
                } else {
                    settling = false;
                    notifyProgress(target);
                }
            } else {
                scrollTo(targetX, 0);
                notifyProgress(target);
            }
        }

        private void notifyProgress(int settledPage) {
            int w = getWidth();
            if (w <= 0 || listener == null) return;
            float progress = getScrollX() / (float) w;
            listener.onProgress(progress, settledPage);
        }

        @Override
        protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
            int w = MeasureSpec.getSize(widthMeasureSpec);
            int h = MeasureSpec.getSize(heightMeasureSpec);
            setMeasuredDimension(w, h);
            int cw = MeasureSpec.makeMeasureSpec(w, MeasureSpec.EXACTLY);
            int ch = MeasureSpec.makeMeasureSpec(h, MeasureSpec.EXACTLY);
            for (int i = 0; i < getChildCount(); i++) {
                getChildAt(i).measure(cw, ch);
            }
        }

        @Override
        protected void onLayout(boolean changed, int l, int t, int r, int b) {
            int w = r - l;
            int h = b - t;
            for (int i = 0; i < getChildCount(); i++) {
                getChildAt(i).layout(i * w, 0, (i + 1) * w, h);
            }
            if (changed && w > 0) {
                scrollTo(currentPage * w, 0);
                notifyProgress(-1);
            }
        }

        private boolean canScrollHorizontal(View v, boolean checkV, int dx, int x, int y) {
            if (v instanceof ViewGroup) {
                ViewGroup group = (ViewGroup) v;
                int sx = v.getScrollX();
                int sy = v.getScrollY();
                for (int i = group.getChildCount() - 1; i >= 0; i--) {
                    View child = group.getChildAt(i);
                    if (child.getVisibility() != View.VISIBLE) continue;
                    int cx = x + sx;
                    int cy = y + sy;
                    if (cx >= child.getLeft() && cx < child.getRight()
                        && cy >= child.getTop() && cy < child.getBottom()
                        && canScrollHorizontal(child, true, dx, cx - child.getLeft(), cy - child.getTop())) {
                        return true;
                    }
                }
            }
            return checkV && v.canScrollHorizontally(-dx);
        }

        @Override
        public boolean onInterceptTouchEvent(MotionEvent ev) {
            int action = ev.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN) {
                if (!scroller.isFinished()) scroller.abortAnimation();
                downX = lastX = ev.getX();
                downY = ev.getY();
                dragging = false;
                if (vt != null) vt.recycle();
                vt = VelocityTracker.obtain();
                vt.addMovement(ev);
                return false;
            }
            if (action == MotionEvent.ACTION_MOVE) {
                if (vt != null) vt.addMovement(ev);
                float dx = ev.getX() - downX;
                float dy = ev.getY() - downY;
                if (Math.abs(dx) > touchSlop && Math.abs(dx) > Math.abs(dy) * 1.25f) {
                    if (canScrollHorizontal(this, false, Math.round(dx), Math.round(ev.getX()), Math.round(ev.getY()))) {
                        downX = lastX = ev.getX();
                        return false;
                    }
                    dragging = true;
                    lastX = ev.getX();
                    return true;
                }
            } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                dragging = false;
                if (vt != null) {
                    vt.recycle();
                    vt = null;
                }
            }
            return false;
        }

        @Override
        public boolean onTouchEvent(MotionEvent ev) {
            int w = getWidth();
            int count = getChildCount();
            if (w <= 0 || count == 0) return false;
            if (vt == null) vt = VelocityTracker.obtain();
            vt.addMovement(ev);

            int action = ev.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN) {
                if (!scroller.isFinished()) scroller.abortAnimation();
                downX = lastX = ev.getX();
                downY = ev.getY();
                return true;
            } else if (action == MotionEvent.ACTION_MOVE) {
                float x = ev.getX();
                float dx = lastX - x;
                lastX = x;
                int maxScroll = (count - 1) * w;
                float next = getScrollX() + dx;
                if (next < 0) next = getScrollX() + dx * 0.25f;
                else if (next > maxScroll) next = getScrollX() + dx * 0.25f;
                scrollTo(Math.round(next), 0);
                notifyProgress(-1);
                return true;
            } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                vt.computeCurrentVelocity(1000);
                float vx = vt.getXVelocity();
                vt.recycle();
                vt = null;
                dragging = false;

                int maxScroll = (count - 1) * w;
                float pageF = Math.max(0f, Math.min(count - 1f, getScrollX() / (float) w));
                int target;
                if (Math.abs(vx) > minFlingVel) {
                    target = vx < 0 ? Math.min(count - 1, currentPage + 1) : Math.max(0, currentPage - 1);
                } else {
                    float delta = pageF - currentPage;
                    if (delta > 0.30f) target = Math.min(count - 1, currentPage + 1);
                    else if (delta < -0.30f) target = Math.max(0, currentPage - 1);
                    else target = currentPage;
                }
                currentPage = target;
                int targetX = Math.max(0, Math.min(maxScroll, target * w));
                int rem = targetX - getScrollX();
                settling = true;
                scroller.startScroll(getScrollX(), 0, rem, 0, 240);
                postInvalidateOnAnimation();
                return true;
            }
            return super.onTouchEvent(ev);
        }

        @Override
        public void computeScroll() {
            if (scroller.computeScrollOffset()) {
                scrollTo(scroller.getCurrX(), 0);
                notifyProgress(-1);
                postInvalidateOnAnimation();
            } else if (settling && !dragging) {
                settling = false;
                notifyProgress(currentPage);
            }
        }
    }

    private interface OnPageProgressListener {
        void onProgress(float progress, int settledPage);
    }

    /*
     * Minimal geometric vector icons for the 3 bottom tabs (no emoji inconsistency).
     */
    private class NavIconView extends View {
        private final int kind;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path path = new Path();
        private final RectF box = new RectF();
        private boolean active = false;

        NavIconView(Context ctx, int kind) {
            super(ctx);
            this.kind = kind;
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeJoin(Paint.Join.ROUND);
            paint.setStrokeWidth(dpF(1.8f));
            paint.setColor(textSec);
        }

        void setIconColor(int color) {
            paint.setColor(color);
            invalidate();
        }

        void setActive(boolean active) {
            this.active = active;
            paint.setStrokeWidth(dpF(active ? 2.1f : 1.7f));
            invalidate();
        }

        @Override
        protected void onDraw(Canvas canvas) {
            float w = getWidth();
            float h = getHeight();
            if (w <= 0 || h <= 0) return;
            float p = dpF(2.2f);
            path.reset();

            if (kind == TAB_SWITCH) {
                // Dual-arrow swap icon
                float y1 = h * 0.34f;
                float y2 = h * 0.66f;
                path.moveTo(p, y1);
                path.lineTo(w - p, y1);
                path.moveTo(w - p - w * 0.2f, y1 - h * 0.16f);
                path.lineTo(w - p, y1);
                path.lineTo(w - p - w * 0.2f, y1 + h * 0.16f);

                path.moveTo(w - p, y2);
                path.lineTo(p, y2);
                path.moveTo(p + w * 0.2f, y2 - h * 0.16f);
                path.lineTo(p, y2);
                path.lineTo(p + w * 0.2f, y2 + h * 0.16f);
                canvas.drawPath(path, paint);
            } else if (kind == TAB_FLASH) {
                // Download/flash into tray icon
                float cx = w * 0.5f;
                path.moveTo(cx, p);
                path.lineTo(cx, h * 0.60f);
                path.moveTo(cx - w * 0.22f, h * 0.40f);
                path.lineTo(cx, h * 0.62f);
                path.lineTo(cx + w * 0.22f, h * 0.40f);

                path.moveTo(p, h * 0.66f);
                path.lineTo(p, h - p);
                path.lineTo(w - p, h - p);
                path.lineTo(w - p, h * 0.66f);
                canvas.drawPath(path, paint);
            } else {
                // Document / terminal lines icon
                box.set(p + dpF(0.5f), p, w - p - dpF(0.5f), h - p);
                canvas.drawRoundRect(box, dpF(3), dpF(3), paint);
                float lx = p + dpF(3.6f);
                float rx = w - p - dpF(3.6f);
                canvas.drawLine(lx, h * 0.36f, rx, h * 0.36f, paint);
                canvas.drawLine(lx, h * 0.53f, rx, h * 0.53f, paint);
                canvas.drawLine(lx, h * 0.70f, lx + (rx - lx) * 0.62f, h * 0.70f, paint);
            }
        }
    }
}
