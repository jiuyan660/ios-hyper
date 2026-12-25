package com.ioshyper.switchios;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.widget.Button;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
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
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/*
 * Modern HyperOS <-> iOS 27 Root Toolbox for Xiaomi 17 Pro Max (popsicle):
 *  - Live slot / boot_b / Root / HyperOS battery status header
 *  - One-tap reboot to iOS 27 (/data/adb/ios-hyper/restart-to-ios.sh)
 *  - Safe boot_b flashing (slot check, size + IOSHBOOT magic + SHA-256, auto backup, dd + readback verify)
 *  - Read-only system/DSU path inspection (never blind-writes system partition)
 *  - One-tap log extraction (boot_b tail + HyperOS battery/*), 8-category built-in viewer, copy & share
 */
public class MainActivity extends Activity {
    private static final int REQ_PICK_IMG = 1001;
    private static final long BOOT_B_SIZE = 100663296L; // 96 MiB

    // Dark obsidian palette
    private static final int BG_PAGE = 0xFF0A0E17;
    private static final int BG_CARD = 0xFF141B29;
    private static final int BG_CARD_ALT = 0xFF1B2436;
    private static final int BG_TERM = 0xFF080C13;
    private static final int BORDER = 0xFF253047;
    private static final int TEXT_PRI = 0xFFF1F5F9;
    private static final int TEXT_SEC = 0xFF94A3B8;
    private static final int ACCENT = 0xFF38BDF8;
    private static final int GREEN = 0xFF22C55E;
    private static final int AMBER = 0xFFF59E0B;
    private static final int RED = 0xFFEF4444;
    private static final int VIOLET = 0xFFA78BFA;

    private TextView tvSlotBadge;
    private TextView tvRootBadge;
    private TextView tvBatteryInfo;
    private TextView tvBootbInfo;
    private TextView tvStatus;
    private TextView tvLogView;
    private LinearLayout chipRow;
    private final List<TextView> chips = new ArrayList<>();

    private boolean busy = false;
    private String currentSlot = "?";
    private LogParser.ParsedLog parsedLog = null;
    private File lastLogBin = null;
    private File lastFgTxt = null;
    private String lastHyperFg = "";
    private int currentCat = 0;
    private final StringBuilder appLogBuf = new StringBuilder();
    private File appLogFile = null;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        getWindow().setStatusBarColor(BG_PAGE);
        getWindow().setNavigationBarColor(BG_PAGE);
        setContentView(buildUi());
        initAppLog();
        refreshStatus();
        loadLatestCachedLog();
    }

    private void initAppLog() {
        try {
            File shareDir = new File(getCacheDir(), "share");
            if (!shareDir.exists()) shareDir.mkdirs();
            appLogFile = new File(shareDir, "ios-hyper-app.log");
            appendAppLog("==== iOS-Hyper Toolbox v2.3 started ====");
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

    private void exportAppLog() {
        if (appLogFile == null || !appLogFile.exists()) {
            showMsg("暂无 App 日志", "请先执行一次操作后再导出。");
            return;
        }
        new Thread(() -> {
            String dst = "/sdcard/Download/ios-hyper-app-" +
                new SimpleDateFormat("MMdd-HHmmss", Locale.US).format(new Date()) + ".log";
            runSu("cp -f " + shQuote(appLogFile.getAbsolutePath()) + " " + shQuote(dst));
            runOnUiThread(() -> {
                new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                    .setTitle("App 运行日志")
                    .setMessage("已保存至：\n" + dst + "\n\n（" + appLogFile.length() + " 字节）")
                    .setPositiveButton("分享日志", (d, w) -> {
                        Intent share = new Intent(Intent.ACTION_SEND);
                        share.setType("text/plain");
                        share.putExtra(Intent.EXTRA_STREAM, ShareProvider.uriFor(appLogFile));
                        share.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                        startActivity(Intent.createChooser(share, "分享 App 运行日志"));
                    })
                    .setNeutralButton("预览内容", (d, w) -> {
                        String all = appLogBuf.toString();
                        int s = Math.max(0, all.length() - 4000);
                        showMsg("App 日志末尾", all.substring(s));
                    })
                    .setNegativeButton("关闭", null)
                    .show();
            });
        }).start();
    }

    private int dp(int v) {
        return (int) TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    private GradientDrawable roundBg(int fill, int stroke, int radiusDp) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(fill);
        d.setCornerRadius(dp(radiusDp));
        if (stroke != 0) d.setStroke(dp(1), stroke);
        return d;
    }

    private LinearLayout card() {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(roundBg(BG_CARD, BORDER, 18));
        c.setPadding(dp(16), dp(14), dp(16), dp(14));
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
        int bg = (color & 0x00FFFFFF) | 0x26000000;
        tv.setBackground(roundBg(bg, (color & 0x00FFFFFF) | 0x55000000, 999));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.rightMargin = dp(8);
        tv.setLayoutParams(lp);
        return tv;
    }

    private Button actionBtn(String text, int fill, int textColor, Runnable onClick) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextColor(textColor);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setBackground(roundBg(fill, fill == BG_CARD_ALT ? BORDER : 0, 12));
        b.setPadding(dp(12), dp(10), dp(12), dp(10));
        b.setMinimumHeight(dp(42));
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
        l1.rightMargin = dp(6);
        left.setLayoutParams(l1);
        row.addView(left);
        if (right != null) {
            LinearLayout.LayoutParams l2 = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            l2.leftMargin = dp(6);
            right.setLayoutParams(l2);
            row.addView(right);
        }
        return row;
    }

    private View buildUi() {
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(BG_PAGE);
        scroll.setFillViewport(true);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(14), dp(18), dp(14), dp(26));
        scroll.addView(root);

        // Header
        LinearLayout hdr = new LinearLayout(this);
        hdr.setOrientation(LinearLayout.HORIZONTAL);
        hdr.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams hlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hlp.bottomMargin = dp(12);
        hdr.setLayoutParams(hlp);

        LinearLayout titleBox = new LinearLayout(this);
        titleBox.setOrientation(LinearLayout.VERTICAL);
        titleBox.setLayoutParams(new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        titleBox.addView(label("iOS-Hyper 工具箱", 22, TEXT_PRI, true));
        TextView sub = label("Xiaomi 17 Pro Max · popsicle · v2.3", 12, TEXT_SEC, false);
        sub.setPadding(0, dp(2), 0, 0);
        titleBox.addView(sub);
        hdr.addView(titleBox);

        Button refreshBtn = actionBtn("刷新", BG_CARD_ALT, ACCENT, this::refreshStatus);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, dp(38));
        refreshBtn.setLayoutParams(rlp);
        hdr.addView(refreshBtn);
        root.addView(hdr);

        // Live status card
        LinearLayout statusCard = card();
        LinearLayout badgeRow = new LinearLayout(this);
        badgeRow.setOrientation(LinearLayout.HORIZONTAL);
        tvSlotBadge = badge("槽位检测中…", ACCENT);
        tvRootBadge = badge("Root 检测中…", AMBER);
        badgeRow.addView(tvSlotBadge);
        badgeRow.addView(tvRootBadge);
        statusCard.addView(badgeRow);

        tvBootbInfo = label("boot_b: 读取中…", 12, TEXT_SEC, false);
        tvBootbInfo.setPadding(0, dp(10), 0, dp(2));
        statusCard.addView(tvBootbInfo);

        tvBatteryInfo = label("HyperOS 电池: 读取中…", 12, TEXT_PRI, false);
        tvBatteryInfo.setPadding(0, dp(2), 0, 0);
        statusCard.addView(tvBatteryInfo);

        tvStatus = label("就绪", 12, GREEN, false);
        tvStatus.setPadding(0, dp(8), 0, 0);
        statusCard.addView(tvStatus);
        statusCard.addView(btnRow(
            actionBtn("查看 / 导出 App 运行日志", BG_CARD_ALT, TEXT_SEC, this::exportAppLog),
            null
        ));
        root.addView(statusCard);

        // Switch OS card
        LinearLayout switchCard = card();
        switchCard.addView(label("双系统切换", 15, TEXT_PRI, true));
        TextView swDesc = label("跳过启动菜单直进 iOS 27；回澎湃 OS 请在 iOS「设置」底部操作。", 12, TEXT_SEC, false);
        swDesc.setPadding(0, dp(4), 0, 0);
        switchCard.addView(swDesc);
        switchCard.addView(btnRow(
            actionBtn("立即重启到 iOS 27", ACCENT, 0xFF04131E, this::confirmSwitchToIos),
            null
        ));
        root.addView(switchCard);

        // Boot_b flash card
        LinearLayout flashCard = card();
        flashCard.addView(label("安全刷入 B 槽镜像（脱离电脑）", 15, TEXT_PRI, true));
        TextView flDesc = label("自动校验槽位=_a、96 MiB、IOSHBOOT 魔数与 SHA-256；刷前自动备份 boot_b，刷后回读校验。", 12, TEXT_SEC, false);
        flDesc.setPadding(0, dp(4), 0, 0);
        flashCard.addView(flDesc);
        flashCard.addView(btnRow(
            actionBtn("从 Download 选 boot_b", GREEN, 0xFF051B0D, this::pickFromDownload),
            actionBtn("浏览其他文件…", BG_CARD_ALT, TEXT_PRI, this::pickViaSaf)
        ));
        flashCard.addView(btnRow(
            actionBtn("查看 system/DSU 卷状态（只读）", BG_CARD_ALT, VIOLET, this::inspectDsuReadOnly),
            null
        ));
        root.addView(flashCard);

        // Log extraction & categorized viewer card
        LinearLayout logCard = card();
        logCard.addView(label("iOS 日志提取与分类查看", 15, TEXT_PRI, true));
        TextView lgDesc = label("自动导出 boot_b 尾部 3 MB + HyperOS 电池参数，本地秒级分类（充电 / 电量 / Wi-Fi / 通话 / 相机 / 崩溃）。", 12, TEXT_SEC, false);
        lgDesc.setPadding(0, dp(4), 0, 0);
        logCard.addView(lgDesc);
        logCard.addView(btnRow(
            actionBtn("一键提取最新日志", AMBER, 0xFF1F1300, this::extractLog),
            actionBtn("打开已有 .bin 日志", BG_CARD_ALT, TEXT_PRI, this::pickExistingBin)
        ));
        logCard.addView(btnRow(
            actionBtn("分享原始 .bin + 电量", BG_CARD_ALT, ACCENT, this::shareRawBundle),
            actionBtn("复制 / 导出当前分类", BG_CARD_ALT, TEXT_PRI, this::exportOrCopyCategory)
        ));

        // Category chips
        HorizontalScrollView hscroll = new HorizontalScrollView(this);
        hscroll.setHorizontalScrollBarEnabled(false);
        LinearLayout.LayoutParams hslp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hslp.topMargin = dp(12);
        hslp.bottomMargin = dp(8);
        hscroll.setLayoutParams(hslp);

        chipRow = new LinearLayout(this);
        chipRow.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < LogParser.CAT_NAMES.length; i++) {
            final int cat = i;
            TextView chip = new TextView(this);
            chip.setText(LogParser.CAT_NAMES[i]);
            chip.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
            chip.setPadding(dp(12), dp(6), dp(12), dp(6));
            LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            clp.rightMargin = dp(6);
            chip.setLayoutParams(clp);
            chip.setOnClickListener(v -> selectCategory(cat));
            chips.add(chip);
            chipRow.addView(chip);
        }
        hscroll.addView(chipRow);
        logCard.addView(hscroll);

        // Embedded monospace viewer
        tvLogView = new TextView(this);
        tvLogView.setText("尚未加载日志。\n点击「一键提取最新日志」从 boot_b 导出并自动分类。");
        tvLogView.setTextColor(0xFFCBD5E1);
        tvLogView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10.5f);
        tvLogView.setTypeface(Typeface.MONOSPACE);
        tvLogView.setTextIsSelectable(true);
        tvLogView.setBackground(roundBg(BG_TERM, BORDER, 12));
        tvLogView.setPadding(dp(10), dp(10), dp(10), dp(10));
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, dp(340));
        tvLogView.setLayoutParams(tlp);

        HorizontalScrollView termH = new HorizontalScrollView(this);
        ScrollView termV = new ScrollView(this);
        termV.setLayoutParams(tlp);
        termV.setBackground(roundBg(BG_TERM, BORDER, 12));
        tvLogView.setLayoutParams(new ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        tvLogView.setBackground(null);
        termH.addView(tvLogView);
        termV.addView(termH);
        logCard.addView(termV);
        root.addView(logCard);

        updateChipStyles();
        return scroll;
    }

    private void updateChipStyles() {
        for (int i = 0; i < chips.size(); i++) {
            TextView c = chips.get(i);
            boolean sel = (i == currentCat);
            c.setTextColor(sel ? 0xFF04131E : TEXT_SEC);
            c.setTypeface(sel ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT);
            c.setBackground(roundBg(sel ? ACCENT : BG_CARD_ALT, sel ? 0 : BORDER, 999));
        }
    }

    private void selectCategory(int cat) {
        currentCat = cat;
        updateChipStyles();
        tvLogView.setText(LogParser.formatCategory(parsedLog, currentCat, lastHyperFg));
    }

    private void setStatus(String msg, int color) {
        runOnUiThread(() -> {
            tvStatus.setText(msg);
            tvStatus.setTextColor(color);
        });
    }

    private void setBadge(TextView tv, String text, int color) {
        int bg = (color & 0x00FFFFFF) | 0x26000000;
        tv.setText(text);
        tv.setTextColor(color);
        tv.setBackground(roundBg(bg, (color & 0x00FFFFFF) | 0x55000000, 999));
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
        String preview = script.length() > 140 ? script.substring(0, 140).replace('\n', ' ') + "..." : script.replace('\n', ' ');
        appendAppLog("SU> " + preview);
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
            String outPreview = out.length() > 600 ? out.substring(0, 600) + "...(truncated)" : out;
            appendAppLog("SU< code=" + code + (outPreview.isEmpty() ? "" : "\n" + outPreview));
            return new CmdResult(code, out);
        } catch (Exception e) {
            String err = e.getMessage() == null ? e.toString() : e.getMessage();
            appendAppLog("SU! exception: " + err);
            return new CmdResult(-1, err);
        }
    }

    private void refreshStatus() {
        setStatus("正在读取槽位 / Root / 电池状态…", ACCENT);
        new Thread(() -> {
            CmdResult r = runSu(
                "echo SLOT=$(getprop ro.boot.slot_suffix)\n" +
                "echo CAP=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null)\n" +
                "echo VOLT=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)\n" +
                "echo CURR=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null)\n" +
                "echo TEMP=$(cat /sys/class/power_supply/battery/temp 2>/dev/null)\n" +
                "echo CYC=$(cat /sys/class/power_supply/battery/cycle_count 2>/dev/null)\n" +
                "echo MAGIC=$(dd if=/dev/block/by-name/boot_b bs=1M skip=8 count=1 2>/dev/null | head -c 8 | tr -cd 'A-Za-z0-9')\n" +
                "echo MHEX=$(dd if=/dev/block/by-name/boot_b bs=1M skip=8 count=1 2>/dev/null | od -An -tx1 -N16 | tr -d ' \\n')\n" +
                "echo BSIZE=$(blockdev --getsize64 /dev/block/by-name/boot_b 2>/dev/null)\n" +
                "echo HAS_SW=$( [ -f /data/adb/ios-hyper/restart-to-ios.sh ] && echo yes || echo no )\n"
            );
            runOnUiThread(() -> {
                if (r.code != 0) {
                    setBadge(tvRootBadge, "Root 未授权", RED);
                    setBadge(tvSlotBadge, "槽位未知", AMBER);
                    tvBootbInfo.setText("请在 KernelSU / Magisk 中授予 Root 权限后点「刷新」。");
                    setStatus("Root 调用失败 (code=" + r.code + ")", RED);
                    return;
                }
                String slot = "?", cap = "?", volt = "0", curr = "0", temp = "0", cyc = "?", bsize = "?", hasSw = "no", magic = "";
                for (String line : r.out.split("\n")) {
                    if (line.startsWith("SLOT=")) slot = line.substring(5).trim();
                    else if (line.startsWith("CAP=")) cap = line.substring(4).trim();
                    else if (line.startsWith("VOLT=")) volt = line.substring(5).trim();
                    else if (line.startsWith("CURR=")) curr = line.substring(5).trim();
                    else if (line.startsWith("TEMP=")) temp = line.substring(5).trim();
                    else if (line.startsWith("CYC=")) cyc = line.substring(4).trim();
                    else if (line.startsWith("BSIZE=")) bsize = line.substring(6).trim();
                    else if (line.startsWith("HAS_SW=")) hasSw = line.substring(7).trim();
                    else if (line.startsWith("MAGIC=")) magic = line.substring(6).trim();
                }
                currentSlot = slot;
                setBadge(tvRootBadge, "Root 已就绪", GREEN);
                setBadge(tvSlotBadge, "当前槽位: " + slot + ("_a".equals(slot) ? " (HyperOS)" : " ⚠"),
                    "_a".equals(slot) ? GREEN : RED);
                long bs = 0;
                try { bs = Long.parseLong(bsize); } catch (Exception ignored) {}
                tvBootbInfo.setText("boot_b: " + (bs > 0 ? (bs / (1024 * 1024)) + " MiB" : "?")
                    + "  |  切iOS: " + ("yes".equals(hasSw) ? "外部脚本✓" : "内置引擎✓")
                    + (magic.isEmpty() ? "" : "  |  " + magic));
                double vV = parseLong(volt) / 1e6;
                double cMa = parseLong(curr) / 1e3;
                double tC = parseLong(temp) / 10.0;
                tvBatteryInfo.setText(String.format(Locale.US,
                    "HyperOS 电池: %s%%  ·  %.3f V  ·  %.0f mA  ·  %.1f °C  ·  循环 %s",
                    cap, vV, cMa, tC, cyc));
                lastHyperFg = String.format(Locale.US,
                    "/sys/class/power_supply/battery/capacity:%s\nvoltage_now:%s\ncurrent_now:%s\ntemp:%s\ncycle_count:%s",
                    cap, volt, curr, temp, cyc);
                setStatus("状态已刷新", GREEN);
            });
        }).start();
    }

    private long parseLong(String s) {
        try { return Long.parseLong(s.trim()); } catch (Exception e) { return 0L; }
    }

    private void loadLatestCachedLog() {
        new Thread(() -> {
            CmdResult r = runSu("ls -1t /sdcard/Download/ios-log*.bin 2>/dev/null | head -n 1");
            if (r.code == 0 && !r.out.isEmpty()) {
                File f = new File(r.out.split("\n")[0].trim());
                parseFileViaSu(f, false);
            }
        }).start();
    }

    private void confirmSwitchToIos() {
        if (busy) return;
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("切换到 iOS 27")
            .setMessage("手机将立即重启并跳过启动菜单直接进入 iOS 27。\n\n（如需回到澎湃 OS，在 iOS「设置」底部点击「切回澎湃 OS」即可）")
            .setPositiveButton("立即切换", (d, w) -> doSwitchToIos())
            .setNegativeButton("取消", null)
            .show();
    }

    private void doSwitchToIos() {
        busy = true;
        setStatus("正在写入 IOSHNEXTios 并切换到 iOS 27…", ACCENT);
        Toast.makeText(this, "正在切换到 iOS 27…", Toast.LENGTH_SHORT).show();
        appendAppLog("doSwitchToIos: start");
        new Thread(() -> {
            // Prefer /data/adb/ios-hyper/restart-to-ios.sh if installed, otherwise run the exact same logic built-in.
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
                    new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                        .setTitle("切换失败 (code=" + r.code + ")")
                        .setMessage(r.out.isEmpty() ? "(无输出)" : r.out)
                        .setPositiveButton("导出 App 日志", (d, w) -> exportAppLog())
                        .setNegativeButton("知道了", null)
                        .show();
                });
                setStatus("切换失败 (code=" + r.code + ")", RED);
            }
        }).start();
    }

    private void pickFromDownload() {
        if (busy) return;
        setStatus("正在扫描 /sdcard/Download/*.img …", ACCENT);
        new Thread(() -> {
            CmdResult r = runSu(
                "ls -1t /sdcard/Download/*.img 2>/dev/null | head -n 20 | while read f; do " +
                "  sz=$(stat -c %s \"$f\" 2>/dev/null || echo 0); " +
                "  mt=$(date -r \"$f\" '+%m-%d %H:%M' 2>/dev/null || echo ''); " +
                "  echo \"$sz|$mt|$f\"; " +
                "done"
            );
            runOnUiThread(() -> {
                if (r.code != 0 || r.out.isEmpty()) {
                    showMsg("未找到镜像", "请先把 boot_b-avb.img 放到 /sdcard/Download/ 目录（或点「浏览其他文件」）。");
                    setStatus("Download 中无 .img 文件", AMBER);
                    return;
                }
                String[] rows = r.out.split("\n");
                String[] labels = new String[rows.length];
                String[] paths = new String[rows.length];
                for (int i = 0; i < rows.length; i++) {
                    String[] p = rows[i].split("\\|", 3);
                    long sz = p.length > 0 ? parseLong(p[0]) : 0;
                    String mt = p.length > 1 ? p[1] : "";
                    String fp = p.length > 2 ? p[2] : rows[i];
                    paths[i] = fp;
                    String name = new File(fp).getName();
                    labels[i] = name + "\n" + String.format(Locale.US, "%.1f MB  ·  %s", sz / (1024.0 * 1024.0), mt);
                }
                new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                    .setTitle("选择要刷入 boot_b 的镜像")
                    .setItems(labels, (d, idx) -> precheckAndConfirmFlash(paths[idx]))
                    .setNegativeButton("取消", null)
                    .show();
                setStatus("请选择镜像", ACCENT);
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
            setStatus("正在导入选中文件到临时缓存…", ACCENT);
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
                    runOnUiThread(() -> showMsg("读取文件失败", e.getMessage()));
                    setStatus("读取失败", RED);
                }
            }).start();
        }
    }

    private void precheckAndConfirmFlash(String path) {
        setStatus("正在预检镜像与计算 SHA-256…", ACCENT);
        new Thread(() -> {
            String esc = shQuote(path);
            CmdResult r = runSu(
                "SLOT=$(getprop ro.boot.slot_suffix)\n" +
                "echo SLOT=$SLOT\n" +
                "SZ=$(stat -c %s " + esc + " 2>/dev/null || echo 0)\n" +
                "echo SZ=$SZ\n" +
                "SHA=$(sha256sum " + esc + " 2>/dev/null | awk '{print $1}')\n" +
                "echo SHA=$SHA\n" +
                "MAG=$(dd if=" + esc + " bs=1M skip=8 count=1 2>/dev/null | head -c 8 | tr -cd 'A-Za-z0-9')\n" +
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
                    showMsg("安全拦截", "当前槽位是 " + fSlot + "（不是 _a），为防止覆盖当前 HyperOS，已禁止写入 boot_b！");
                    setStatus("已拦截：槽位非 _a", RED);
                    return;
                }
                if (fSz != BOOT_B_SIZE) {
                    showMsg("安全拦截", "镜像大小异常：" + fSz + " 字节（boot_b-avb.img 必须为 100663296 字节 / 96 MiB）。");
                    setStatus("已拦截：大小不匹配", RED);
                    return;
                }
                boolean hasMagic = fMag.contains("IOSHBOOT");
                boolean sumMatch = !fSum.isEmpty() && fSum.toLowerCase(Locale.US).contains(fSha.toLowerCase(Locale.US));
                String msg = "文件: " + new File(path).getName() + "\n"
                    + "大小: " + fSz + " B (96 MiB ✓)\n"
                    + "IOSHBOOT 魔数: " + (hasMagic ? "✓ 已检测到" : "⚠ 未检测到（请确认来源！）") + "\n"
                    + "SHA-256:\n" + fSha + "\n";
                if (!fSum.isEmpty()) {
                    msg += "\nSHA256SUMS 校验: " + (sumMatch ? "✓ 一致" : "✗ 不一致！");
                }
                msg += "\n\n刷写流程：\n1. 自动备份当前 boot_b 到 Download\n2. dd bs=4M conv=fsync 写入 boot_b\n3. 全盘回读校验 SHA-256";
                new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                    .setTitle("确认刷入 boot_b？")
                    .setMessage(msg)
                    .setPositiveButton("备份并刷入", (d, w) -> doFlashBootB(path, fSha))
                    .setNegativeButton("取消", null)
                    .show();
                setStatus("等待确认刷入", AMBER);
            });
        }).start();
    }

    private void doFlashBootB(String path, String expSha) {
        if (busy) return;
        busy = true;
        setStatus("正在备份旧 boot_b 并写入校验…（约 5–10 秒）", AMBER);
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
                    setStatus("boot_b 刷入并回读校验通过 ✓", GREEN);
                    refreshStatus();
                    new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                        .setTitle("刷入成功 ✓")
                        .setMessage("回读 SHA-256 校验通过！\n旧 boot_b 已备份至：\n" + backup + "\n\n是否立即重启进入 iOS 27？")
                        .setPositiveButton("立即重启到 iOS", (d, w) -> doSwitchToIos())
                        .setNegativeButton("稍后", null)
                        .show();
                } else {
                    setStatus("刷入失败 (code=" + r.code + ")", RED);
                    showMsg("刷入失败", r.out);
                }
            });
        }).start();
    }

    private void inspectDsuReadOnly() {
        setStatus("正在只读检查 DSU / system 卷…", ACCENT);
        new Thread(() -> {
            CmdResult r = runSu(
                "echo '=== /data/gsi/dsu ==='\n" +
                "ls -lh /data/gsi/dsu /data/gsi/dsu/* 2>/dev/null || echo '(无)'\n" +
                "echo '\n=== df -h /data ==='\n" +
                "df -h /data\n" +
                "echo '\n=== /sdcard/Download/*.apfs ==='\n" +
                "ls -lh /sdcard/Download/*.apfs 2>/dev/null || echo '(无)'\n"
            );
            runOnUiThread(() -> {
                showMsg("system / DSU 状态（只读）",
                    "说明：system27.apfs 为 5.5 GB 动态卷镜像，不能用 dd 裸写。\n确认实际部署路径后可再接入安全写入。\n\n" + r.out);
                setStatus("DSU 只读检查完成", GREEN);
            });
        }).start();
    }

    private void extractLog() {
        if (busy) return;
        busy = true;
        setStatus("正在从 boot_b 提取日志与 HyperOS 电量…", ACCENT);
        String ts = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        String binPath = "/sdcard/Download/ios-log-" + ts + ".bin";
        String fgPath = "/sdcard/Download/hyperos-fg-" + ts + ".txt";
        new Thread(() -> {
            CmdResult r = runSu(
                "set -e\n" +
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
                runOnUiThread(() -> showMsg("提取失败 (code=" + r.code + ")", r.out));
                setStatus("提取失败", RED);
                return;
            }
            lastHyperFg = r.out.trim();
            lastLogBin = new File(binPath);
            lastFgTxt = new File(fgPath);
            parseFileViaSu(lastLogBin, true);
        }).start();
    }

    private void pickExistingBin() {
        new Thread(() -> {
            CmdResult r = runSu("ls -1t /sdcard/Download/*.bin 2>/dev/null | head -n 15");
            runOnUiThread(() -> {
                if (r.code != 0 || r.out.isEmpty()) {
                    showMsg("未找到 .bin 日志", "请先点击「一键提取最新日志」。");
                    return;
                }
                String[] paths = r.out.split("\n");
                String[] names = new String[paths.length];
                for (int i = 0; i < paths.length; i++) names[i] = new File(paths[i].trim()).getName();
                new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                    .setTitle("选择 .bin 日志查看")
                    .setItems(names, (d, idx) -> {
                        File f = new File(paths[idx].trim());
                        lastLogBin = f;
                        parseFileViaSu(f, true);
                    })
                    .setNegativeButton("取消", null)
                    .show();
            });
        }).start();
    }

    private void parseFileViaSu(File srcBin, boolean toast) {
        new Thread(() -> {
            try {
                File shareDir = new File(getCacheDir(), "share");
                if (!shareDir.exists()) shareDir.mkdirs();
                File localBin = new File(shareDir, srcBin.getName());
                CmdResult cp = runSu("cp -f " + shQuote(srcBin.getAbsolutePath()) + " " + shQuote(localBin.getAbsolutePath())
                    + " && chmod 644 " + shQuote(localBin.getAbsolutePath()));
                if (cp.code != 0) {
                    setStatus("读取日志失败", RED);
                    return;
                }
                LogParser.ParsedLog p = LogParser.parse(localBin);
                parsedLog = p;
                lastLogBin = localBin;
                runOnUiThread(() -> {
                    tvLogView.setText(LogParser.formatCategory(p, currentCat, lastHyperFg));
                    setStatus("已加载 " + srcBin.getName() + "（" + p.lines.size() + " 行 · 崩溃 " + p.errCount + "）",
                        p.hasMagic ? GREEN : AMBER);
                    if (toast) Toast.makeText(this, "已解析：" + srcBin.getName(), Toast.LENGTH_SHORT).show();
                });
            } catch (Exception e) {
                setStatus("解析异常: " + e.getMessage(), RED);
            }
        }).start();
    }

    private void shareRawBundle() {
        if (lastLogBin == null || !lastLogBin.exists()) {
            showMsg("暂无日志", "请先点击「一键提取最新日志」。");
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
            startActivity(Intent.createChooser(share, "分享日志 (.bin + 电量)"));
        } catch (Exception e) {
            showMsg("分享失败", e.getMessage());
        }
    }

    private void exportOrCopyCategory() {
        if (parsedLog == null) {
            showMsg("暂无日志", "请先点击「一键提取最新日志」。");
            return;
        }
        String text = LogParser.formatCategory(parsedLog, currentCat, lastHyperFg);
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("当前分类：" + LogParser.CAT_NAMES[currentCat])
            .setItems(new String[]{"复制到剪贴板", "导出 .txt 到 Download 并分享"}, (d, which) -> {
                if (which == 0) {
                    ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
                    if (cm != null) {
                        cm.setPrimaryClip(ClipData.newPlainText("ios-hyper-log", text));
                        Toast.makeText(this, "已复制当前分类内容", Toast.LENGTH_SHORT).show();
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
                            runSu("cp -f " + shQuote(out.getAbsolutePath()) + " /sdcard/Download/" + name);
                            runOnUiThread(() -> {
                                Intent share = new Intent(Intent.ACTION_SEND);
                                share.setType("text/plain");
                                share.putExtra(Intent.EXTRA_STREAM, ShareProvider.uriFor(out));
                                share.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                                startActivity(Intent.createChooser(share, "分享分类日志"));
                            });
                        } catch (Exception e) {
                            runOnUiThread(() -> showMsg("导出失败", e.getMessage()));
                        }
                    }).start();
                }
            })
            .setNegativeButton("取消", null)
            .show();
    }

    private void showMsg(String title, String body) {
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(title)
            .setMessage(body)
            .setPositiveButton("知道了", null)
            .show();
    }

    private static String shQuote(String s) {
        return "'" + s.replace("'", "'\"'\"'") + "'";
    }
}
