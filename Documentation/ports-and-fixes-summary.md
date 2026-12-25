# Xiaomi 17 Pro Max (`popsicle` / SM8850) 移植与修复总览

本文档汇总当前 `main` 分支（基于上游 `melvincarroz/ios-hyper` `5de1690`）在 Xiaomi 17 Pro Max（SM8850 / iOS 27.0 `24A437`）上完成的全部功能移植、适配与问题修复记录。

---

## 一、蜂窝网络、双卡 5G 与通话体验

| 模块 | 关键改动与修复 | 涉及主要文件 |
| :--- | :--- | :--- |
| **双卡并发 5G / IMS / VSID 语音** | 修复副卡（SIM 2）ICCID2 读取、运营商配置包匹配与 SIM 2 VSID 音频路由；保留 iOS 27 原生电话布局（双卡显示 `SIM 1` / `SIM 2`） | `drivers/board/mpss.c`, `components/calls/inject_calls.m`, `components/cellular/cellular.m` |
| **副号 20 位含 `'F'` ICCID 修复** | 修正 `bcd_digits()` 遇到首个 `0xF` 即截断的问题，改为读取全部字节后仅裁剪末尾 `0xF` 填充，解决中国移动等 20 位含 `'F'` 副号 ICCID 显示不全 | `drivers/board/mpss.c` |
| **全屏拨号界面防卡死修复** | 为 `InCallService` 补齐 `calls_ids_unblock_try()`、`calls_tu_hook_try()` 及 dyld 镜像加载回调，修复因等待 `IDSDaemonController` 触发 `0x2182baad` 强杀导致仅剩灵动岛、无法弹出全屏拨号界面的问题 | `components/calls/inject_calls.m` |
| **拨号选卡权限** | 允许 `MobilePhone` 写入 `cellular_voice_sim` 控制当前语音卡槽 | `drivers/board/mpss.c` |

---

## 二、图形、Metal、视频、录屏与相机

| 模块 | 关键改动与修复 | 涉及主要文件 |
| :--- | :--- | :--- |
| **旧版 Metal AIR (LLVM 3.5) 兼容与启动提速** | 支持 MTLB v2.1 / v2.2 实时升级，修复旧版引擎 App 黑屏有声问题；吸纳上游快速路径跳过 `> v2.2` 的 iOS 27 原生 v2.9 库（减少每 App 启动约 30 ms/MB 读取开销） | `components/metal/plugin/plugin/mtlb_llvm35_upgrade.c`, `components/metal/plugin/plugin/mtlb_llvm35_upgrade.h` |
| **MiniM2Scaler 录屏快路径** | 接入 `MiniM2Scaler` 整数缩放与像素格式转换快路径，大幅提升录屏帧率与相册导出速度 | `drivers/iokit/MiniM2Scaler.cpp`, `components/video/src/photos_save.c` |
| **IOSurface 映射策略** | 同步上游默认 `surf_pageable=0`，避免 120 Hz 刷新下每帧动态映射开销 | `drivers/iokit/MiniIOSurface.cpp` |
| **全格式视频多线程软解与硬解预留** | 在 FFmpeg 中补编 `vp9` 与 `av1` 解码器/解析器；向 VideoToolbox 与 paravirt 会话注册 `'avc1'`、`'hvc1'`、`'hev1'`、`'vp09'`、`'av01'`（支持 8/10-bit）；1080p 及以上提升至 6 线程软解，`PENDING_MAX` 扩至 96，并预留 `/dev/hakios-iris` 硬解优先/软解兜底探测钩子 | `external/ffmpeg/build.sh`, `components/video/src/videodec.c`, `components/video/src/vtparavirt.c` |
| **相机录像防重入崩溃** | 在 `Camera` 中新增 `AudioRemixSubscriber` `activate` 重入防护锁，防止录像场景并发重入崩溃 | `components/camera/src/inject_camera_app.c` |

---

## 三、Wi-Fi、音频、Siri 与语音听写

| 模块 | 关键改动与修复 | 涉及主要文件 |
| :--- | :--- | :--- |
| **Peach Wi-Fi 160 MHz 频宽支持** | 支持 Wi-Fi 6/7（`vop[2]==1`）与传统 VHT（`vop[2]==2`）160 MHz 解析、管制域校验（不满足自动回落 80 MHz）、`MODE_11AX_HE160` / `MODE_11AC_VHT160`、`WMI_PEER_160MHZ` 与双 HE MCS 表；新增可写 `sysctl hw.hakios_wifi_maxbw`（默认 `160`）并补全宿主单元测试 | `drivers/board/PeachWmi.h`, `drivers/board/PeachWmi.c`, `drivers/board/PeachStation.c`, `drivers/board/pk.c`, `workbench/peach_join_test.c` |
| **多采样率麦克风 HAL + 游戏内 Siri 静默门控** | `HakiosAudio` `Codec` 支持 `48 / 24 / 16 kHz`（2/3 点整数均值降采样）、`mic_lock` + 读引用计数防关闭竞态、马达静音尾音跳过全零 `write()`；增加游戏模式自动异步暂停被动 16 kHz「嘿 Siri」麦克风监听（退游/语音开麦/切 24–48 kHz 立即恢复）及休眠唤醒时间戳钳位 | `components/audio/audio_plugin.c` |
| **Siri & 在线语音听写 SAP v200 认证** | 保留 `com.apple.fairplayd*` Mach 端口防死锁拦截，Hook `ADDeviceAuthenticationSessionV1`（空数据签名）与 `ADDeviceAuthenticationSessionV0`（数据签名），静态链接 `apple_auth::SapSession` + `libmbedcrypto` 实现离线自包含 `guzzoni.apple.com` 会话握手与签名 | `components/siri/inject_assistantd.mm`, `darwin/userland/inj26.sh` |

---

## 四、功耗优化、系统体验与双向切系统

| 模块 | 关键改动与修复 | 涉及主要文件 |
| :--- | :--- | :--- |
| **SM8850 功耗与轮询退避优化** | 严守 `pmic_wr=0` 与 `FP_ARITH=0`：新增 600 ms 长按触控提频衰减（`hw.hakios_touch_hold_decay`）、SCMI 短触保底与息屏 100 ms 退避（`hw.hakios_scmi_power_save`）、ADSP 线程深闲/息屏/静默退避（`hw.hakios_adsp_power_save`）及 Wi-Fi 空闲/息屏轮询退避（`hw.hakios_wifi_power_save`） | `drivers/board/input.c`, `drivers/board/scmi_perf.c`, `drivers/board/sm8850_dsp.c`, `drivers/board/pk.c` |
| **双向一键切系统（iOS 27 ⇄ 澎湃 OS）** | 在引导器 `95 MiB` 单块实现 `IOSHNEXTios` / `IOSHNEXTand` 一次性标记；内核新增白名单 `kern.hakios.switch_hyperos`（含 `CTLFLAG_ANYBODY` 与 `ufs_lock` 互斥保护），iOS 设置项与独立切系统 App 可跳过引导菜单直进澎湃 OS，配套提供 Android 侧切 iOS 工具源码 | `arch/arm64/boot/src/autoboot.c`, `arch/arm64/boot/src/slot.c`, `arch/arm64/boot/src/ufs_service.c`, `drivers/board/ufs.c`, `components/settings/tweak_prefs.m`, `components/switch-os/ios/`, `tools/ios-hyper/switch-os/android/` |
| **全局侧滑返回（EdgeBack）** | 保留内核手势支持、SpringBoard 浮层、应用内返回保护与设置项入口 | `drivers/board/edgeback.c`, `drivers/board/redwood_edgeback_core.h`, `include/board/redwood_edgeback.h`, `components/edgeback/` |
| **电池健康与商店体验** | 原生电池健康信息与电池页面指示修复；App Store 图标圆角修复 | `components/power/battery_health.m`, `components/store/appstore_corner_fix.c` |
| **主屏「自定义」天气图标修复** | Hook SpringBoard `PUIStylePickerHomeScreenItemView`，当 4 枚样式预览格天气图标为空白时异步使用 `ISIcon` 生成 `CGImage` 兜底渲染 | `components/wallpaper/sb_style_weather_fix.m`, `darwin/userland/inj26.sh`, `darwin/userland/root26-darwin.sh` |
| **免刷 DSU 动态启用屏幕使用时间** | 通过 `/hakios/bin/jbsetup job` 在启动时动态注册 `com.apple.ScreenTimeAgent.plist`（剥离 `LaunchEvents`、`ThrottleInterval=20`），无需重刷 DSU 系统卷且随时可回退 | `darwin/userland/root26-darwin.sh` |

---

## 五、当前验证状态

- **已通过主机与构建验证**：
  - `tools/lint.sh` 全仓语法、链接与可发布合规检查通过（`lint: ok`）
  - `workbench/peach_join_test.c`（含 80 MHz / 160 MHz HE/VHT 用例）通过
  - 内核、FFmpeg（`h264/hevc/vp9/av1`）、用户态动态库、`HakiosMetal`、`root26-darwin.apfs` 及 `boot_b-avb.img` 全链路编译与 AVB/FNV 校验通过
- **待刷入最新版 `boot_b-avb.img` 真机验证项**：
  - 设置内一键切回澎湃 OS 直接跳过引导菜单
  - Siri 对话、语音回复与系统键盘在线听写
  - 屏幕使用时间开启及后台 CPU / 发热表现
  - VP9 / AV1 视频播放流畅度与相机录像稳定性
  - 主屏「自定义」样式面板天气预览图标
  - 全屏拨号界面弹出、副号 20 位 ICCID 及 Wi-Fi 160 MHz 协商带宽


## 7. SM8850 真有线 Apple USB Mode 1（爱思助手 / iTunes / 访达识别，已真机实测通过）
- **硬件适配（`popsicle.dtb` 实测对齐，严守 `pmic_wr=0`）**：
  - 新增 `drivers/board/usbcdc/soc/Sm8850.h`：DWC3 `0x0a600000`（INTID `165`）、APPS SMMU `0x15000000`（Bypass Bank, SID `0x40`）、QSCRATCH `HS_PHY_CTRL` 软件 VBUS 双位 `UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL`（`0x10100000`），静态日志 BSS 精简至 `16 KiB`。
  - 修改 `arch/arm64/boot/loader.c` 与 `arch/arm64/boot/src/commands.c`：`autoboot` 模式下先由高通原厂 UEFI `usb_start()` 唤醒时钟与 PHY，随后置 `usb_xnu_owned = 1` 让 Core 0 停止轮询 `USB->handle_event()`，将 DWC3 100% 移交 XNU 独占。
- **内核桥接与 IOKit 唤醒**：
  - 新增 `drivers/board/hakios_usbmux.c`（`/dev/hakios-usbmux`、`kern.hakios.usb_enable` / `usb_mode` / `usb_serial` / `usb_stats`）与 `drivers/iokit/RedwoodUSBMux.cpp`（发布 `AppleUSBDeviceMux` + `IOUSBDeviceInterface (AppleUSBMux)` 并发送 `0xe3ff8201` 唤醒 `lockdownd`）。
- **用户态 `hakios-usbmuxd` 与 iOS 27 `lockdownd` 修复**：
  - 新增 `components/usb/hakios_usbmuxd.c`（修正 Apple usbmux TCP 握手序列号 `seq=0->1`、纯 `TH_ACK` 数据标志与标准窗口值 `0x0200`）。
  - 新增 `components/usb/inject_lockdown.m`：拦截 iOS 27 `lockdownd` 对缺失 `com.apple.fairplayd*` 的阻塞查询（返回 `BOOTSTRAP_UNKNOWN_SERVICE`），彻底解决 `lockdownd` 启动后无响应 `62078` 端口问题。
  - 在 `darwin/userland/root26-darwin.sh` 中新增 `/hakios/bin/usb-autostart.sh`（开机 6 秒后自动开启 `kern.hakios.usb_enable=2` 并启动 `hakios-usbmuxd`）及 `SHARE=""` 可选本地 `dropbear` 免密 SSH 打包支持。
- **真机实测结果**：Windows 完整识别为 `Apple Mobile Device USB Composite Device`（`VID_05AC&PID_12A8`，UDID 对齐），手机正常弹出「信任此电脑」，爱思助手完整读取 `iPhone19,3` / `iOS 27.0 (24A437)` / `256 GB` / 已激活 / 已越狱 / 电池信息与动态服务端口，双向有线吞吐零丢包（`drops=0`）。
