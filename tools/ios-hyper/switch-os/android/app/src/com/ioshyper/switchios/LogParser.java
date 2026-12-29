package com.ioshyper.switchios;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.regex.Pattern;

/*
 * Fast streaming decoder & category classifier for ios-hyper boot_b ring logs.
 * v2.8: Adds dedicated Fingerprint (gfus/qtee_sm8850), Infrared (hakios-ir/irtool),
 *       and 2FA/AWDL/CarPlay categories plus 1-tap FP+IR diagnostic report bundling.
 */
public class LogParser {
    public static final int CAT_SUMMARY = 0;
    public static final int CAT_FP      = 1;
    public static final int CAT_IR      = 2;
    public static final int CAT_2FA_NET = 3;
    public static final int CAT_CHG     = 4;
    public static final int CAT_BATT    = 5;
    public static final int CAT_NET     = 6;
    public static final int CAT_CALL    = 7;
    public static final int CAT_CAM     = 8;
    public static final int CAT_ERR     = 9;
    public static final int CAT_TAIL    = 10;
    public static final int CAT_APP_LOG = 11;

    public static final String[] CAT_NAMES_ZH = new String[]{
        "摘要", "指纹", "红外", "2FA/AWDL", "充电", "电量/温控", "Wi-Fi/蜂窝", "通话/音频", "相机/GPU", "崩溃/错误", "全文末尾", "App 日志"
    };
    public static final String[] CAT_NAMES_EN = new String[]{
        "Summary", "Fingerprint", "Infrared", "2FA/AWDL", "Charging", "Battery", "Wi-Fi/Cell", "Calls/Audio", "Camera/GPU", "Crashes", "Tail", "App Log"
    };

    public static String[] catNames(boolean isZh) {
        return isZh ? CAT_NAMES_ZH : CAT_NAMES_EN;
    }

    private static final Pattern PAT_FP = Pattern.compile(
        "(gfus_summary|gfus_v1|gfus_probe|gfus:|qtee_sm8850|goodix|biometrickit|hakios-diag:)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_IR = Pattern.compile(
        "(hakios-ir|irtool|qup1_se0|ir-spi|hakios-diag:)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_2FA_NET = Pattern.compile(
        "(redwood_anisetted|redwood:|anisetted|login_code|libhakios-icloud|disable_self_2fa|awdl0|awdl:|wifip2pd|accessoryd|caraccessoryd|carkitd|hakios-diag:)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_CHG = Pattern.compile(
        "(soccp: fastchg:|soccp: chg_hist|^\\s*(\\[[\\s0-9.]+\\]:\\s*)?H\\d+:|QC9V|QC12|cp2to1|prep_2to1|nu1671|sc8585|usb_diag|pd_caps|pdo\\d|wls_clr|clr_int)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_BATT = Pattern.compile(
        "(bq27z561:|vbat:|hakios: battery|thermal:|cputop: 30 s:|battmgr:)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_NET = Pattern.compile(
        "(wifid\\[|nw: pk:|Peach|maxbw|160MHz|mpss:|imsa|cellular|SIM\\s?[12]|ICCID)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_CALL = Pattern.compile(
        "(InCallService|hakios-calls|MobilePhone|HakiosAudio|audio_plugin|ics:|IDSDaemon)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_CAM = Pattern.compile(
        "(camera|gpu2-vk|device lost|0xe00002d8|HakiosMetal|backboardd.*error|cam3a|MiniIOMobileFramebuffer.*err)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_ERR = Pattern.compile(
        "(hakios: crash|signal 11|SIGKILL|panic|fatal|device lost|0xe00002d8|SEGFAULT|abort)",
        Pattern.CASE_INSENSITIVE
    );

    public static class ParsedLog {
        public final List<String> lines;
        public final int totalBytes;
        public final boolean hasMagic;
        public final int fpCount;
        public final int irCount;
        public final int tfaNetCount;
        public final int chgCount;
        public final int battCount;
        public final int netCount;
        public final int callCount;
        public final int camCount;
        public final int errCount;
        public final String lastGfus;
        public final String lastIrProbe;
        public final String lastDiag;
        public final String lastHist;
        public final String lastBq;
        public final String lastCpu;
        public final String lastFastchg;

        public ParsedLog(List<String> lines, int totalBytes, boolean hasMagic,
                         int fpCount, int irCount, int tfaNetCount,
                         int chgCount, int battCount, int netCount, int callCount,
                         int camCount, int errCount,
                         String lastGfus, String lastIrProbe, String lastDiag,
                         String lastHist, String lastBq, String lastCpu, String lastFastchg) {
            this.lines = lines;
            this.totalBytes = totalBytes;
            this.hasMagic = hasMagic;
            this.fpCount = fpCount;
            this.irCount = irCount;
            this.tfaNetCount = tfaNetCount;
            this.chgCount = chgCount;
            this.battCount = battCount;
            this.netCount = netCount;
            this.callCount = callCount;
            this.camCount = camCount;
            this.errCount = errCount;
            this.lastGfus = lastGfus;
            this.lastIrProbe = lastIrProbe;
            this.lastDiag = lastDiag;
            this.lastHist = lastHist;
            this.lastBq = lastBq;
            this.lastCpu = lastCpu;
            this.lastFastchg = lastFastchg;
        }
    }

    public static ParsedLog parse(File binFile) throws IOException {
        byte[] raw = new byte[(int) Math.min(binFile.length(), 4 * 1024 * 1024)];
        int n = 0;
        try (FileInputStream fis = new FileInputStream(binFile)) {
            int off = 0;
            while (off < raw.length) {
                int r = fis.read(raw, off, raw.length - off);
                if (r <= 0) break;
                off += r;
            }
            n = off;
        }
        boolean hasMagic = false;
        if (n >= 8) {
            String head = new String(raw, 0, 8);
            hasMagic = head.startsWith("IOSHLOG");
        }
        StringBuilder sb = new StringBuilder(n / 2);
        boolean inEsc = false;
        for (int i = 0; i < n; i++) {
            int b = raw[i] & 0xff;
            if (inEsc) {
                if ((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z')) inEsc = false;
                continue;
            }
            if (b == 0x1b) {
                inEsc = true;
                continue;
            }
            if ((b >= 32 && b < 127) || b == 9 || b == 10) {
                sb.append((char) b);
            }
        }
        String[] arr = sb.toString().split("\n");
        List<String> lines = new ArrayList<>(arr.length);
        int fp = 0, ir = 0, tfa = 0, chg = 0, batt = 0, net = 0, call = 0, cam = 0, err = 0;
        int lastHistIdx = -1;
        String lastGfus = "", lastIrProbe = "", lastDiag = "";
        String lastBq = "", lastCpu = "", lastFastchg = "";
        for (int i = 0; i < arr.length; i++) {
            String line = arr[i];
            if (line.isEmpty()) continue;
            lines.add(line);
            int idx = lines.size() - 1;
            if (PAT_FP.matcher(line).find()) fp++;
            if (PAT_IR.matcher(line).find()) ir++;
            if (PAT_2FA_NET.matcher(line).find()) tfa++;
            if (PAT_CHG.matcher(line).find()) chg++;
            if (PAT_BATT.matcher(line).find()) batt++;
            if (PAT_NET.matcher(line).find()) net++;
            if (PAT_CALL.matcher(line).find()) call++;
            if (PAT_CAM.matcher(line).find()) cam++;
            if (PAT_ERR.matcher(line).find()) err++;
            if (line.contains("gfus_summary")) lastGfus = line;
            if (line.contains("hakios-ir: probe")) lastIrProbe = line;
            if (line.contains("hakios-diag:")) lastDiag = line;
            if (line.contains("soccp: chg_hist")) lastHistIdx = idx;
            if (line.contains("bq27z561:")) lastBq = line;
            if (line.contains("cputop: 30 s:")) lastCpu = line;
            if (line.contains("soccp: fastchg: r=")) lastFastchg = line;
        }
        StringBuilder histBuf = new StringBuilder();
        if (lastHistIdx >= 0) {
            histBuf.append(lines.get(lastHistIdx)).append('\n');
            for (int j = lastHistIdx + 1; j < lines.size() && j <= lastHistIdx + 26; j++) {
                String s = lines.get(j);
                if (s.contains("  H") && s.contains(": ")) {
                    histBuf.append(s).append('\n');
                } else {
                    break;
                }
            }
        }
        return new ParsedLog(lines, n, hasMagic, fp, ir, tfa, chg, batt, net, call, cam, err,
            lastGfus, lastIrProbe, lastDiag, histBuf.toString().trim(), lastBq, lastCpu, lastFastchg);
    }

    private static void appendMatched(StringBuilder out, List<String> lines, Pattern pat, int maxLines) {
        List<String> matched = new ArrayList<>();
        for (String l : lines) {
            if (pat.matcher(l).find()) {
                matched.add(l);
            }
        }
        if (matched.isEmpty()) {
            out.append("  (none)\n");
            return;
        }
        int start = Math.max(0, matched.size() - maxLines);
        if (start > 0) {
            out.append("  ... (").append(start).append(" earlier lines omitted, showing last ")
               .append(matched.size() - start).append(" / ").append(matched.size()).append(")\n");
        }
        for (int i = start; i < matched.size(); i++) {
            out.append(matched.get(i)).append('\n');
        }
    }

    public static String formatFpIrBundle(ParsedLog p, boolean isZh) {
        if (p == null) {
            return isZh ? "请先点击「提取最新日志」。" : "Tap \"Extract Latest Log\" first.";
        }
        StringBuilder out = new StringBuilder();
        out.append(isZh ? "═══ 指纹 + 红外 + 2FA/AWDL 专项报告 ═══\n"
                        : "═══ Fingerprint + IR + 2FA/AWDL Report ═══\n");
        out.append("raw=").append(p.totalBytes / 1024).append("KB lines=").append(p.lines.size())
           .append(" fp=").append(p.fpCount)
           .append(" ir=").append(p.irCount)
           .append(" 2fa_net=").append(p.tfaNetCount).append("\n\n");
        if (!p.lastGfus.isEmpty()) {
            out.append("[gfus_summary (latest)]\n").append(p.lastGfus).append("\n\n");
        }
        if (!p.lastIrProbe.isEmpty()) {
            out.append("[hakios-ir probe (latest)]\n").append(p.lastIrProbe).append("\n\n");
        }
        if (!p.lastDiag.isEmpty()) {
            out.append("[hakios-diag (latest)]\n").append(p.lastDiag).append("\n\n");
        }
        out.append("── [1] Fingerprint (gfus / qtee_sm8850) ──\n");
        appendMatched(out, p.lines, PAT_FP, 60);
        out.append("\n── [2] Infrared (hakios-ir) ──\n");
        appendMatched(out, p.lines, PAT_IR, 40);
        out.append("\n── [3] 2FA / AWDL / CarPlay ──\n");
        appendMatched(out, p.lines, PAT_2FA_NET, 40);
        return out.toString();
    }

    public static String formatCategory(ParsedLog p, int cat, String hyperFg, boolean isZh) {
        return formatCategory(p, cat, hyperFg, "", isZh);
    }

    public static String formatCategory(ParsedLog p, int cat, String hyperFg, String appLog, boolean isZh) {
        if (cat == CAT_APP_LOG) {
            String body = (appLog == null || appLog.trim().isEmpty())
                ? (isZh ? "暂无 App 运行日志。" : "No App runtime log yet.")
                : appLog.trim();
            return (isZh ? "═══ App 运行日志 (ios-hyper-app.log) ═══\n"
                         : "═══ App Runtime Log (ios-hyper-app.log) ═══\n") + body + "\n";
        }
        if (p == null) {
            return isZh ? "请先点击「提取最新日志」。" : "Tap \"Extract Latest Log\" first.";
        }
        String[] names = catNames(isZh);
        StringBuilder out = new StringBuilder();
        if (cat == CAT_SUMMARY) {
            out.append(isZh ? "═══ 日志摘要 ═══\n" : "═══ Log Summary ═══\n");
            if (isZh) {
                out.append("原始大小: ").append(p.totalBytes / 1024).append(" KB  |  有效行数: ").append(p.lines.size())
                   .append("  |  IOSHLOG魔数: ").append(p.hasMagic ? "✓ 有效" : "✗ 未找到").append('\n');
                out.append("专项命中: 指纹 ").append(p.fpCount)
                   .append(" | 红外 ").append(p.irCount)
                   .append(" | 2FA/AWDL ").append(p.tfaNetCount).append('\n');
                out.append("常规命中: 充电 ").append(p.chgCount)
                   .append(" | 电量/温控 ").append(p.battCount)
                   .append(" | Wi-Fi/蜂窝 ").append(p.netCount)
                   .append(" | 通话/音频 ").append(p.callCount)
                   .append(" | 相机/GPU ").append(p.camCount)
                   .append(" | 崩溃/错误 ").append(p.errCount).append("\n\n");
            } else {
                out.append("Raw size: ").append(p.totalBytes / 1024).append(" KB  |  Lines: ").append(p.lines.size())
                   .append("  |  IOSHLOG magic: ").append(p.hasMagic ? "✓ OK" : "✗ Missing").append('\n');
                out.append("Feature hits: FP ").append(p.fpCount)
                   .append(" | IR ").append(p.irCount)
                   .append(" | 2FA/AWDL ").append(p.tfaNetCount).append('\n');
                out.append("System hits: Charging ").append(p.chgCount)
                   .append(" | Battery ").append(p.battCount)
                   .append(" | Wi-Fi/Cell ").append(p.netCount)
                   .append(" | Calls ").append(p.callCount)
                   .append(" | Cam/GPU ").append(p.camCount)
                   .append(" | Crashes ").append(p.errCount).append("\n\n");
            }
            if (!p.lastGfus.isEmpty()) {
                out.append(isZh ? "【最新指纹 gfus_summary】\n" : "[Latest Fingerprint gfus_summary]\n").append(p.lastGfus).append("\n\n");
            }
            if (!p.lastIrProbe.isEmpty()) {
                out.append(isZh ? "【最新红外 Probe】\n" : "[Latest IR Probe]\n").append(p.lastIrProbe).append("\n\n");
            }
            if (!p.lastDiag.isEmpty()) {
                out.append(isZh ? "【iOS 内置诊断摘要】\n" : "[iOS On-Device Diag]\n").append(p.lastDiag).append("\n\n");
            }
            if (!p.lastBq.isEmpty()) {
                out.append(isZh ? "【iOS 末尾电量计】\n" : "[iOS Fuel Gauge (last)]\n").append(p.lastBq).append("\n\n");
            }
            if (hyperFg != null && !hyperFg.isEmpty()) {
                out.append(isZh ? "【HyperOS 当前电量计】\n" : "[HyperOS Fuel Gauge (now)]\n").append(hyperFg.trim()).append("\n\n");
            }
            if (!p.lastFastchg.isEmpty()) {
                out.append(isZh ? "【最新快充状态】\n" : "[Latest Fastchg]\n").append(p.lastFastchg).append("\n\n");
            }
            if (!p.lastCpu.isEmpty()) {
                out.append(isZh ? "【最新 CPU 负载】\n" : "[Latest CPU Load]\n").append(p.lastCpu).append("\n\n");
            }
            if (!p.lastHist.isEmpty()) {
                out.append(isZh ? "【最新 chg_hist 事件环】\n" : "[Latest chg_hist Ring]\n").append(p.lastHist).append('\n');
            }
            return out.toString();
        }
        if (cat == CAT_TAIL) {
            int start = Math.max(0, p.lines.size() - 250);
            int count = p.lines.size() - start;
            out.append(isZh ? "═══ 日志末尾 " + count + " 行 ═══\n" : "═══ Last " + count + " Lines ═══\n");
            for (int i = start; i < p.lines.size(); i++) {
                out.append(p.lines.get(i)).append('\n');
            }
            return out.toString();
        }
        Pattern pat;
        switch (cat) {
            case CAT_FP:      pat = PAT_FP; break;
            case CAT_IR:      pat = PAT_IR; break;
            case CAT_2FA_NET: pat = PAT_2FA_NET; break;
            case CAT_CHG:     pat = PAT_CHG; break;
            case CAT_BATT:    pat = PAT_BATT; break;
            case CAT_NET:     pat = PAT_NET; break;
            case CAT_CALL:    pat = PAT_CALL; break;
            case CAT_CAM:     pat = PAT_CAM; break;
            case CAT_ERR:     pat = PAT_ERR; break;
            default:          pat = PAT_CHG;
        }
        if (cat == CAT_BATT && hyperFg != null && !hyperFg.isEmpty()) {
            out.append(isZh ? "【HyperOS 实时电量计】\n" : "[HyperOS Live Fuel Gauge]\n")
               .append(hyperFg.trim()).append("\n────────────────\n");
        }
        int maxLines = 320;
        List<String> matched = new ArrayList<>();
        for (String l : p.lines) {
            if (pat.matcher(l).find()) {
                matched.add(l);
            }
        }
        int start = Math.max(0, matched.size() - maxLines);
        if (isZh) {
            out.append("═══ ").append(names[cat]).append("（共 ").append(matched.size()).append(" 行");
            if (start > 0) out.append("，显示最新 ").append(maxLines).append(" 行");
            out.append("）═══\n");
        } else {
            out.append("═══ ").append(names[cat]).append(" (").append(matched.size()).append(" lines");
            if (start > 0) out.append(", showing last ").append(maxLines);
            out.append(") ═══\n");
        }
        for (int i = start; i < matched.size(); i++) {
            out.append(matched.get(i)).append('\n');
        }
        return out.toString();
    }
}
