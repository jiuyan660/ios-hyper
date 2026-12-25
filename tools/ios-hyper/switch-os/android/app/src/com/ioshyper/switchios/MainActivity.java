package com.ioshyper.switchios;

import android.app.Activity;
import android.app.AlertDialog;
import android.os.Bundle;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.InputStreamReader;

/*
 * One-tap switch from HyperOS to iOS 27 on Xiaomi 17 Pro Max (popsicle).
 * Delegates strictly to /data/adb/ios-hyper/restart-to-ios.sh (auto-detects active slot,
 * verifies IOSHBOOT magic, writes IOSHNEXTios wish at 95 MiB, activates the menu slot, and reboots).
 */
public class MainActivity extends Activity {
    private boolean switching = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().setBackgroundDrawableResource(android.R.color.transparent);
        showConfirmDialog();
    }

    private void showConfirmDialog() {
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("切换到 iOS 27")
            .setMessage("手机将立即重启并跳过启动菜单直接进入 iOS 27。\n\n（如需回到澎湃 OS，在 iOS「设置」底部点击「切回澎湃 OS」即可）")
            .setPositiveButton("立即切换", (d, w) -> triggerSwitch())
            .setNegativeButton("取消", (d, w) -> finish())
            .setOnCancelListener(d -> finish())
            .show();
    }

    private void triggerSwitch() {
        if (switching) return;
        switching = true;
        Toast.makeText(this, "正在切换到 iOS 27…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            try {
                Process p = new ProcessBuilder("su", "-c", "sh /data/adb/ios-hyper/restart-to-ios.sh")
                    .redirectErrorStream(true)
                    .start();
                StringBuilder out = new StringBuilder();
                try (BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
                    String line;
                    while ((line = br.readLine()) != null) {
                        out.append(line).append('\n');
                    }
                }
                int code = p.waitFor();
                if (code != 0) {
                    final String msg = out.toString().trim();
                    runOnUiThread(() -> showErrorDialog(code, msg));
                }
            } catch (final Exception e) {
                runOnUiThread(() -> showErrorDialog(-1, e.getMessage()));
            }
        }).start();
    }

    private void showErrorDialog(int code, String detail) {
        switching = false;
        String text = "执行切换失败（code=" + code + "）。\n\n"
            + "请确认：\n"
            + "1. 已在 KernelSU / Magisk 中为「切换到 iOS」授予 Root 权限；\n"
            + "2. /data/adb/ios-hyper/restart-to-ios.sh 已安装。";
        if (detail != null && !detail.isEmpty()) {
            text += "\n\n详情：" + detail;
        }
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("切换失败")
            .setMessage(text)
            .setPositiveButton("知道了", (d, w) -> finish())
            .setOnCancelListener(d -> finish())
            .show();
    }
}
