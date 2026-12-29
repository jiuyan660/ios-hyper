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


---

## 8. 背屏交互 v4、Wi-Fi 固件崩溃修复与快充遥测（2026-12-26）

### 8.1 Wi-Fi 稳定性修复（回滚 5 GHz 主动扫描崩溃）
- **真机日志定位（`new21` / `new22` / `new23`）**：
  - `new21` 证实 iOS `UI-SCAN` 的 `names[0]` 布局为 `{ u32 version=1; u32 ssid_len; u8 ssid[32]; }`，且 `PDCN`（2.4 GHz）以 `wpa3-transition` 兼容 `wpa2-personal` 正常接入；`5 GHz` 仍受限于管制域/单 pdev 报告 `0/0/0/0/0 (pdev 0)`。
  - `new22` / `new23` 证实：只要清除 5 GHz 信道（`0x143c` / 5180 MHz）的 `WMI_CHAN_INFO_PASSIVE`（`1u << 7`）发起定向主动扫描，即便去掉 `0x04|0x08`、`n_probes=2` 与 `repeat_probe_time`，固件仍会在该信道 **100% 触发崩溃**（`BHI 0x1325d2f / 0x25c`），耗尽 `3/3` 恢复次数后锁死在 `state=6 err=-4`（`ENETDOWN`），连 2.4 GHz `PDCN` 也一并失联。
- **本轮修复（已写入，待 `new24` 真机验证）**：
  - `drivers/board/PeachWmi.c`：恢复 `configure_scan_channels()` 与 `peach_wmi_passive_scan()` 为**纯被动扫描**（全信道保留 `WMI_CHAN_INFO_PASSIVE`，`p+60=0x21u | (scan_id==0xa001 ? 0x10u : 0)`、`dwell=220 ms`、`max_scan_time=20000`、`tlv(p,19,0)` 无 SSID 过滤），保留 `PEACH_WMI_BSS_ENTRIES=128u` 与 `WMI 5GHz first ch/flags` 诊断日志。
  - `drivers/board/apple80211.c`：`names[0]` 解析改为**仅诊断日志**，不再填入 `what->ssid` 触发定向扫描。
  - `drivers/board/pk.c`：`sta_scan()` 恢复为连接中不切信道、带去抖的纯被动扫描；保留基于 `wifi_rx.received` 的真实断链看门狗（40 s 无 RX 或 30 s RSSI < `-90 dBm` 自动离网）与实时 `peer_rssi` 信号格更新。
- **暂不盲改的后续专题**：
  - `5 GHz 0/0/0/0/0 (pdev 0)`：下一轮在稳态下单独评估 `peach_wmi_init_dual`（双 MAC pdev）。
  - 纯 **WPA3-Personal (SAE)**：`crypto/` 目前仅含 AES 与 SHA-256，缺少 P-256 ECC / 大数库与 802.11w (PMF/BIP)，属多日工程量，后续单独开分支评估。

### 8.2 背屏交互 `reard v4`（`components/rear/reard.m`，仅改 `boot_b-avb.img`）
- **移除镜像投屏**：保留启动强制写 `kern.hakios.rear_mirror=0`。
- **全玻璃虚化音乐页**：
  - 按封面 `NSData` 缓存：`48 x 30` 高质量下采样 + 3 轮可分离均值模糊（柔和散景光晕）+ 轻度饱和度增强。
  - **铺满整块背屏玻璃 `0..976 x 596`**（含左侧摄像头区域 `0..325` 自然光晕包裹，不盖纯黑遮罩），并叠加随主题自适应的渐变遮罩；缩略图、歌名、歌手、歌词、进度条、切歌/播放按钮、页码圆点与提示气泡全部严格留在右侧可用区 `349..952`。
  - 保留 `.lrc` / `MediaRemote` 歌词探测（`/var/mobile/Media/RearLyrics/*.lrc`）。
- **主屏级轻柔滑动切页动画**：双离屏缓冲（`976 x 596`），`220 ms` / 8 帧 `easeOut` 横向平移（约 30 fps），切完即回落 1 Hz 低功耗刷新。
- **系统双语（中 / 英）**：自动读取 `[NSLocale preferredLanguages]`，覆盖全部标题、日期、表盘提示、充电模式标签、卡片名、预计充满/剩余时间、番茄钟、系统倒计时及 Toast。
- **日 / 夜双主题自适应**：实时监测 `/var/mobile/Library/Preferences/.GlobalPreferences.plist` 的 `AppleInterfaceStyle`；**正屏息屏且处于夜间（22:00–07:00）时自动强制切换为 OLED 护眼深色**，避免夜间反扣刺眼。
- **背屏自动熄灭节能**：正屏息屏、非活跃音乐/计时/番茄钟场景（及夜间反扣充电时）默认显示 **3 分钟（180 s）** 后自动关闭 `kern.hakios.rear_power=0` 熄屏（可通过 `/var/mobile/Library/Preferences/com.ioshyper.rear.timeout` 自定义秒数，`0` 为常亮）；轻触、插拔充电器或点亮正屏即刻唤醒。
- **正屏亮屏背屏 AOD + 防误触双击解锁**：
  - `hw.backlight.power == 1` 时，背屏自动进入低亮度极简 AOD（上限 `0x160`，含像素防烧屏位移：时间、电量/实时瓦数/预计充满、当前歌曲或歌词/日期）。
  - 亮屏握持期间忽略单击/误滑；**双击背屏解锁 8 秒完整交互窗口**（每次交互自动顺延 8 秒）。
- **智能切页与充满时间估算**：
  - 插入充电器自动唤醒并切至功率页（15 s 预览），展示实时瓦数、模式标签（`4:1 快充`/`2:1 快充`/`QC 快充`/`无线充电`/`PD 快充`）、`V/I/Peak`、电芯卡、48 格功耗曲线与**预计充满时间**（优先读 `kern.hakios.battery_minutes`，无数据时按库仑计满充容量与电流诚实估算）。
  - 放电态显示剩余电量、健康度、循环次数、容量与**预计剩余续航**。

### 8.3 快充遥测与其它已保留修改
- `drivers/board/soccp.c`：补充 `SYSCTL_DECL(_kern_hakios);` 并导出 6 个只读实时遥测 sysctl（`chg_vbus_mv` / `chg_ibus_ma` / `chg_power_mw` / `chg_cp_mode` / `chg_peak_mw` / `chg_vbat_mv`）。
- `drivers/board/vbat.c`：`sc8585@6e` 保护门限修正（含 `4:1` / `2:1` 独立配置与校验）。
- `drivers/board/bt_host.c`：默认启用 `BT_Q_ADV_ADDR | BT_Q_LE_SCAN`（支持 `bt_adv_fix=0` 关闭）。
- **正屏息屏显示（AOD）评估结论**：`components/brightness/inject_backlight.c` 位于 `system27.apfs`（非 `boot_b`），且 `iPhone12,1` 缺乏原生 LTPO 1 Hz DOZE 硬件；本轮遵照确认**不强开正屏 AOD**，以背屏定时熄灭方案替代，避免额外功耗与烧屏风险。

### 8.4 本轮验证状态
- **已验证项**：`new21` 证实背屏触控正常、`PDCN` 2.4 GHz 可通过 WPA2-PSK 接入；`new22` / `new23` 完整复现并定位 5 GHz 清除 `PASSIVE` 标志崩溃。
- **已构建 / 待 `new24` 真机验证项**：
  - Wi-Fi 纯被动扫描回滚后无 `BHI 0x1325d2f / 0x25c` / `state=6 err=-4` 崩溃，`PDCN` 稳定连接。
  - `reard v4` 启动日志 `rear: reard v4 ready:`、全玻璃虚化音乐封面、轻柔横向切页动画、中英文随系统、日夜主题切换（含夜间深色保护）、3 分钟自动熄屏、亮屏 AOD 双击解锁 8 秒交互、充电预计充满时间显示。


---

## 9. 背屏交互 v5 与 Wi-Fi 真机验证通过（2026-12-26）

- **Wi-Fi 真机验证通过**：`new24` 回滚纯被动扫描后，用户已实测确认 **Wi-Fi 可正常连接**。
- **背屏 `reard v5` 改动（`components/rear/reard.m`，仅重建 `root26-darwin.apfs` -> `boot_b-avb.img`）**：
  - **全屏底色 + 右侧控制区**：所有页面（`clock`/`music`/`power`/`pomo`/`timer`）底色与环境光晕铺满整块 `0..976×596` 背屏玻璃，所有文字/卡片/按钮严格限定在右侧可用区 `349..952`。
  - **音乐页重排**：完全移除方形封面缩略图；全屏虚化封面铺在最底层；放大歌名（`40–52 pt`）、歌手（`25–30 pt`）、三行歌词（`24/38/24 pt`）、进度条（`10 px`）与控制按钮（`126×78` / `164×94`）。
  - **60 fps 跟手滑动 + `16×16` 分块旋转**：按住拖动时实时以 `16 ms`（约 60 fps）跟随手指合成前后页，抬手按位移/速度执行 `easeOut` 回弹或切页；优化旋转为 `16×16` 缓存友好分块转置。
  - **环境光自动亮度 & 移除手动亮度手势**：跟随 `hw.sensors.lux`（回退 `hw.backlight.lux`，当前来源为传感器中枢 `tcs3760`）以 `log2` 曲线与滞回平滑调节背屏亮度（暂未在 `ssc_sm8850.h` 发现独立背屏 ALS 数据流）；移除上下滑动亮度调节手势。
  - **30 秒无触摸原地 AOD**：无触摸满 `30 s` 后停留在**当前页面**直接压暗进入原地 AOD（含防烧屏偏移与低频刷新），轻触唤醒当前页；正屏息屏闲置 `180 s`（及夜间反扣）后完全熄灭背屏；正屏亮屏握持期间继续采用双击解锁 8 s 防误触。
  - **番茄钟同步系统时钟**：`reard` 已具备 `com.apple.private.mobiletimerd` 权限；启动番茄钟时优先通过 `MTTimerManager addTimer:` + `MTMutableTimer` 同步至系统「时钟」App（带 `@try/@catch` 异常保护），若 iOS 27 选择子不匹配则自动回落至本地番茄钟。
- **正屏 AOD 说明**：本轮仍未开启正屏 AOD，因其依赖 `system27.apfs` 中的 `libhakios-backlight.dylib`，后续如需可单独开实验分支测试。


---

## 10. 背屏交互 v6（SU7 天际屏歌词、纯中文、摄像头环充电、120Hz 融合跟手，2026-12-26）

- **`reard v5` 真机已验证项**：背屏 AOD 生效、充电功率页显示出色、番茄钟成功同步至系统「时钟」倒计时、Wi-Fi 正常连接。
- **`reard v6` 改进（`components/rear/reard.m`，仅重建 `root26-darwin.apfs` -> `boot_b-avb.img`）**：
  - **小米 SU7 天际屏风格大歌词 + 5 Hz 本地时钟平滑滚动**：修复播放进度/歌词不随播放滚动的问题（新增 `live_elapsed()` 本地单调时钟锚点，避免 `MediaRemote` 缺少/滞后时间戳导致卡死）；主Tick提升至 `200 ms`（仅在内容变化时重绘），播放态即使在 AOD 下也实时滚词与走进度。
  - **移除冗余英文提示**：删除 `Now Playing`、`Tap to wake controls`、`Tap face · Swipe pages` 等无用提示；全界面默认锁定简体中文（`g_zh = true`）。
  - **统一右上角状态胶囊**：所有页面右上角统一使用同一像素坐标、字体与半透明胶囊风格（`clock` 显示 `XX%`，其余页显示 `HH:mm · XX%`）。
  - **摄像头区域充电进度环**：充电时在左侧摄像头岛外缘绘制类 HyperOS 发光圆角进度环（`0..100%`）及右下角百分比角标，全页可见。
  - **番茄钟/系统倒计时双按钮交互**：新增显式 **`[暂停 / 继续]`** 与 **`[结束删除]`** 按钮（调用 `MTTimerManager removeTimer:` 并带 `updateTimer:` 兜底与 `@try/@catch` 保护）。
  - **交互逻辑重排**：双击唤醒背屏（休眠 / 30 s 原地 AOD / 正屏亮屏锁）；时钟页改为**长按 450 ms 进入表盘选择 → 上下翻动切换 3 款表盘**；音乐页单击直接暂停/播放/切歌（无 300 ms 延迟）。
  - **最高帧率跟手引擎**：融合水平拖拽合成与 **`16×16` 分块旋转**，直写 `panel_px`（砍掉每帧一次 `2.3 MB` 中间缓冲拷贝），跟手与回弹节拍提升至 **`8 ms`（120 Hz 上限，对齐 `goodix` 8 ms 采样率）**。


---

## 11. 背屏交互 v7（效果图复刻、逐字点亮歌词、三指截图、预旋转 120Hz 滑动，2026-12-26）

- **`reard v6` 真机已验证项**：番茄钟「结束删除」生效且同步删除了系统「时钟」倒计时；右上角风格已统一。
- **`reard v7` 改动（`components/rear/reard.m`，仅重建 `root26-darwin.apfs` -> `boot_b-avb.img`）**：
  - **圆角安全区修正**：右上角胶囊内缩至 `SAFE_RIGHT = 900` / `SAFE_TOP = 38`，彻底避开背屏玻璃圆角遮挡。
  - **音乐页双模式复刻效果图（移除跳动音符）**：
    - 右上角 **`[词]`** 胶囊一键切换「歌词态」与「控制态」；
    - 歌词态：全屏虚化封面铺底 + 左对齐大号逐字点亮歌词（唱过提亮并上浮 `-3.5 px`、≥1 s 长音 `1.12×` 放大发光、支持 `<mm:ss.xx>` 增强型 LRC 及标准 LRC 自动插值、换句滚动动画、息屏 AOD 同样逐字点亮）+ 柔焦虚化下一句；
    - 控制态：左上圆角方封面（`184×184`）+ 左对齐歌名/歌手 + 底部三个无框纯净矢量控键（上一首/播放暂停/下一首）。
  - **取消摄像头外缘充电进度环**。
  - **时钟编辑模式升级**：长按 450 ms 进入带边框的编辑预览态，**右侧显示 3 枚竖向圆点**（当前表盘拉长为高亮胶囊），上下滑动切换大数字/翻页钟/指针表。
  - **三指下滑背屏截图**：支持三指同时下滑触发快门闪光反馈，生成 PNG 写入 `/var/mobile/Media/DCIM/100APPLE/REAR_*.png` 并异步调用 `PHPhotoLibrary` 请求写入相册。
  - **真 120 Hz 预旋转零计算滑动**：按下瞬间将当前页/上一页/下一页一次性预旋转至面板坐标空间（`pan_*_rot`）；滑动与回弹阶段每帧仅需 **两次连续 `memcpy()`**（`< 0.3 ms`/帧，无逐像素旋转、无 `dispatch_after` 抖动）。


---

## 12. 背屏交互 v8 与上游 `2e5d45c` 合并（2026-12-26）

- **`reard v7` 真机已验证项**：时钟编辑态（边框 + 右侧 3 竖点 + 上下翻）生效、摄像头充电环已完全移除、背屏三指截图闪光生效。
- **合并上游 `melvincarroz/ios-hyper`（`2e5d45c` / `5470091`）**：
  - `init/init.c`：`mg_cache_fresh()` 忽略每次启动变化的 `lowdma=` 与 `ufs_shared_pa=`，避免误删 MobileGestalt 缓存导致 `mg_extra` 延迟与 SpringBoard 自动重启。
  - `CHANGELOG.md`：同步上游 `2026-12-26` 条目（`5470091` 的 128 BSS 与 220 ms 驻留本地已包含）。
- **`reard v8` 改动（`components/rear/reard.m`、`components/rear/reard.entitlements`）**：
  - **时钟页**：去掉编辑态顶部「编辑表盘 · 上下滑动切换」提示胶囊，仅保留边框与右侧 3 竖点。
  - **音乐页极致纯净**：去掉方形封面缩略图、右上角 `[词]` 胶囊与底部横杠；仅保留**全屏虚化封面铺底 + 大号逐字点亮歌词（息屏同样支持）+ 底部三个纯净无框矢量控件**（无歌词时显示大号歌名与歌手）。
  - **通电主动切充电页**：修复 `power_splash_until` 优先级低于音乐/倒计时及仅依赖 `last_charging` 边沿漏触发问题；现同时检测 `vbus_mv > 3500` 上升沿，并赋予最高优先级自动唤醒显示充电页 15 s。
  - **背屏截图入相册修复**：为 `reard.entitlements` 补齐 `com.apple.private.tcc.allow`（`kTCCServicePhotos` / `kTCCServicePhotosAddOnly`）与 `assets` 权限，改用 `creationRequestForAssetFromImageAtFileURL:` 导入 `DCIM/100APPLE/REAR_*.png`（适配 `assetsd/photos_save.c` 普通重命名修复）并如实反馈结果 Toast。

---

## 13. 背屏交互 v9（正面亮度跟随、弱虚化、平滑卡拉OK、去底杠、双摄截图、双 pwrite 滑动，2026-12-26）

- **`reard v8` 真机已验证项**：三指下滑背屏截图成功入库系统相册；插电自动切充电页生效。
- **`reard v9` 改动（`components/rear/reard.m`，仅重建 `root26-darwin.apfs` -> `boot_b-avb.img`，`ad3030bb...`）**：
  - **音乐页**：
    - 背景虚化减弱约 1/3（`96×60`，3× 盒式半径 4，σ≈45 px vs 旧 ≈70 px），左侧暗遮罩调透至 `0.14..0.40`，并缓存 `976×596` 背景位图加速渲染。
    - 升级平滑逐字卡拉 OK（RGB/alpha 渐变 + 正弦上浮 + 活跃字发光微缩放，缩短行内演唱窗口，纯文本无时间戳歌词自动拆分多行），并打印网易云 `now_playing` 字段键名以便核查歌词来源。
    - AOD 息屏改为清晰多行歌词（当前高亮句 + 降亮下 1～2 句，移除模糊重影，带防烧屏微移）。
    - 修复点一下音乐页跳回表盘页的 bug：`chosen_screen` 锁定在用户手动停留页，并为 `MRMediaRemoteSendCommand` 增加 `1.5 s` 状态防抖窗口。
  - **电量同步、排版与预计时长**：
    - 优先读取内核实时 `kern.hakios.battery_soc`（仅无效时回退 `IOPSCopyPowerSourcesInfo`），并输出 `bat sync:` 差异日志。
    - 全页面移除底部横条（`draw_home_bar`）。
    - 性能页放电态移除左上角「电池健康」字样；去掉瞬时 `ibat_ma` 粗估兜底，增加 >80% 充电恒压 CV 修正与 2 s 平滑阻尼；底部容量与预计时长字号放大 2/3（`21 pt -> 35 pt`）。
  - **表盘页**：仅保留第一个极简大数字表盘（随系统浅色黑字/深色白字自适应），移除翻页/指针表盘与长按编辑态。
  - **插电 10 s 回活跃任务**：充电闪屏缩短为 `10 s`，到期后自动回到活跃任务（播放音乐 > 运行番茄 > 运行倒计时 > 暂停音乐 > 暂停倒计时 > 时钟）；10 s 内手动滑走则尊重用户操作。
  - **滑动帧率优化**：空闲分片预渲染并缓存左右邻页旋转缓冲（按下 `0 ms` 开拖）、按批合并 `MOVE` 事件消除主队列堆积、直接用两次带偏移 `pwrite()` 写入 `/dev/hakios-rear`（带宽减半：`4.66 MB -> 2.33 MB/帧`），并记录 `pan:` 实测 FPS / 写入耗时日志。
  - **双摄拟真截图（方案 A）**：导出 PNG 叠加 `1008×628` 圆角钛金属外框与左侧小米 17 Pro Max 拟真双摄模组（上圆形 AR 镀膜主摄 + 下圆角矩形潜望长焦）后写入相册。
  - **防刺眼智能亮度**：正屏亮起时跟随 `hw.backlight.shown`（柔和指数曲线 `0x048..0x980`），正屏熄灭时仅使用真实 `tcs3760` 测光（`hw.sensors.lux` / 非 `virtual` 的 `hw.backlight.lux`，避开内核 `virtual 300 lux` 默认值刺眼陷阱），并在每次亮屏前先下发目标亮度再唤醒面板。

---

## 14. 听歌发烫治理（温控 / SCMI / `reard v10`）与 AirPods 手柄诊断（2026-12-26）

- **问题证据（`ios-log-new23.txt`）**：播放网易云时 `thermal` 守卫在 `69.0 °C` 解除超大核停用后 `6 s` 内飙至 **`98.8 °C`**（`TH_GUARD_PARK_S=20` 循环震荡）；同时 `scmi_perf` 允许超大核空闲驻留 `1.98 GHz`、上限 `3.8 GHz`；`reard v9` 音乐页（含 AOD）持续以 `15 Hz` 刷新并 `20 Hz` 轮询 `sysctl`/`IOPSCopyPowerSourcesInfo`。
- **内核改动（`ONLY=kernel` -> `boot_b-avb.img`，`ed394090...`）**：
  - `drivers/board/thermal.c`：`guard_policy` 由 `{820, 740, 1000}` 调至 **`{760, 680, 960}`**（`76/68/96 °C`），`TH_GUARD_PARK_S` 由 `20 s` 增至 **`45 s`**，抑制反复放开导致的尖峰发热（仍支持 `th_gtrip=`/`th_gclear=` 覆盖）。
  - `drivers/board/scmi_perf.c`：`SCMI_PRIME_LIMIT_KHZ` `3.8 -> 3.0 GHz`、`GOV_PRIME_LEAST_KHZ` `1.98 -> 1.0 GHz`、`SCMI_MAIN_KHZ` `3.03 -> 2.6 GHz`（仍支持 `scmi_prime_max=`/`scmi_prime_least=`/`scmi_main=` 覆盖）。
  - `drivers/board/bt_host.c`（诊断，不改蓝牙行为）：在 `check_in()` 捕获最多 48 条非信令/非 GATT 动态 CID 短 `ACL-in` 帧（`bt: acl-in cid=0x%04x len=%u: ...`），用于定位 AirPods Pro 2 按压手柄（已有本地咔哒声、且背屏可正常控网易云）时耳机是否上送了 `AVCTP`/`AAP` 报文。
- **`reard v10` 改动（`components/rear/reard.m`，保留全部 `v9` 功能）**：
  - **动态自适应定时器**：仅在**亮屏非 AOD + 音乐页 + 播放中 + 有歌词**时切到 **`160 ms`（`~6 Hz`）**，其余场景（休眠 / AOD / 时钟 / 性能 / 番茄 / 暂停 / 无歌词）全部降至 **`1000 ms`（`1 Hz`，`100 ms` 余量）**。
  - **AOD 歌词按句刷新**：新增 `peek_lyric_idx()` 在 `1 Hz` 慢节拍下零开销检测换句，避免持续重绘同时不卡歌词。
  - **减少 IPC 与显存带宽**：`telemetry_now()` 增加 `850 ms` 缓存（唤醒 / 正屏亮灭立即强刷），行内卡拉 OK 帧跳过 `2.33 MB` `pan_curr_rot` `memcpy()`。

---

## 15. 背屏交互 v11、网易云实时双行歌词、`scmi_perf` 4.6 GHz 修复与无过滤 ACL 诊断（2026-12-26）

- **`new30` 真机已验证项**：插电弹出充电面板 + 10 s 自动退出正常；预渲染滑动缓存命中（`write=0.25 ms`, `prep=0.01 ms`, 实测 `46–81.5 FPS`）；真实 `tcs3760` 环境光上报（`246 lux`）；听歌稳态温度降至 `44–68°C`（仅在 `fc` 绕过上限触发 `4.6 GHz` 时短暂飙至 `97.3°C`）。
- **定位 `new30` 四大根因**：
  - 网易云音乐将单句歌词写入 `MediaRemote` 的 `Title` 字段（无 `Lyrics` 字段），导致 `reard` 落入单行 `fit_font` 缩放、无双行、无卡拉 OK 且 1 Hz 轮询延迟大；
  - 浅色系统主题下深色/深蓝封面的文字区亮度仍暗，但旧逻辑按 `g_dark=false` 渲染黑字；
  - `drivers/board/scmi_perf.c:595` 在 `fc==true` 时直接取 `4.6 GHz` 绕过了 `SCMI_PRIME_LIMIT_KHZ`（`3.0 GHz`）；
  - `bt: self-check` 600 s 仅有 154 条 `ACL-in`，先前过滤 `0x0001/0x0004/0x0005` 且 `n<=48` 捕获 0 条。
- **改动（`boot_b-avb.img`，`981478f0...`，无需重刷 `system27.apfs`）**：
  - **`components/rear/reard.m`（`reard v11`）**：
    - 接入 `MRMediaRemoteRegisterForNowPlayingNotifications` 实时事件通知（换句瞬时刷新 + 260 ms / 40 ms 滑动动画突发），保留 1 Hz 兜底轮询。
    - 网易云 `Title` 歌词模式改为**自动换行大字当前句（`48 pt Bold`，最多 3 行）+ 上一句柔淡上下文（`30 pt`）**，AOD 同步多行显示（彻底消除单行微缩）。
    - 新增 `blit_cached_music_bg()` Rec.709 文字区真实亮度采样（`< 0.58` 强制白字，否则黑字），杜绝深蓝底黑字。
    - 移除**全部页面**右上角时间/电量胶囊；移除音乐页播放/暂停/切歌 Toast 字幕。
    - 新增独立 **`33 ms`（`30 Hz`）平滑亮度渐变定时器**（纯写 `rear_brightness`，零重绘），解决亮度阶梯跳变。
    - 放宽双击亮屏判定（`580 ms` / `85 px` / `600 ms`，边缘微容差）；新增小米原生风格**双击非按钮空白区进入原地 AOD**（音乐页下半区三等分 `y>=415` 专控上一首/播放暂停/下一首，上半区双击进 AOD）。
  - **`drivers/board/scmi_perf.c`**：修复 `fc==true` 分支绕过 `SCMI_PRIME_LIMIT_KHZ`（现同样受 `3.0 GHz` 约束，避免 `97.3°C` 触发大核掉到 `1.55 GHz` 导致更卡）。
  - **`drivers/board/bt_host.c`**：无过滤限频 `bt: acl-in #%u pb=%u len=%u cid=0x%04x:` 诊断（最多 120 条）。

---

## 16. `reard v12` 解卡死、深浅色真实同步、亮度防横跳、隐藏空闲音乐页、灵动岛/状态栏上移与合并上游 `21d87d7`（2026-12-26）

- **`new31` 根因定位**：
  - `reard[43]` 打印 `MediaRemote notifications registered (n1=1 n2=1)` 与 `brightness 272 sent` 后主队列无响应直至关机被 `SIGKILL`（而 `goodix` 正常上报 87 次按下/抬起），系在无 `NSRunLoop` 的 `dispatch_main()` 守护进程里注册 `MRMediaRemoteRegisterForNowPlayingNotifications` + `[NSOperationQueue mainQueue]` 引发死锁/阻塞。
  - `reard` 读取 `.GlobalPreferences.plist` 拿到 stale/空值误判为 `theme: light`，导致夜间模式仍显示亮白背景。
  - `new31` 中 `scmi_perf` 修复后稳态温度保持 `42–74°C`（`domain 0: 1113–2496 MHz`，`domain 1: 883–1497 MHz`）；未连接 AirPods（`A2DP: 0`）。
- **已合并上游 `melvincarroz/ios-hyper`（`2e5d45c..21d87d7`）**：
  - `21d87d7`：相机 `TU_CACHED_MAP=1` 缓存映射（11 ms → 1 ms）与 `kCFNull` 回调保护（上游署名 `lakemonth`）。
  - `9c76ae4`：`drivers/board/PeachHtt.{c,h}` 接收 `RX_ADDBA`/`RX_DELBA` 防止部分路由器断开 Wi-Fi（上游署名 `lakemonth`）。
  - `5d14990`：iOS 27 Apple Intelligence 外观（`siri_look=1`，默认关闭）。
  - 注：`camera_device.c`/`inject_capture.c` 属于 `ONLY=small`/`libraries` 外的系统库或按需打包范围，本轮已合入源码；`PeachHtt`、`siri_look` 与 `HakiosMetalCA.m` 已随 `ONLY=kernel`/`libraries`/`small`/`boot` 编入 `boot_b-avb.img`。
- **改动（`boot_b-avb.img`，`dd6b356f...`，无需重刷 `system27.apfs`）**：
  - **`components/rear/reard.m`（`reard v12`）**：
    - 移除 `MRMediaRemoteRegisterForNowPlayingNotifications` 与 `NSNotificationCenter`，改为非重入 `g_in_refresh` (`@try/@finally`) + 亮屏播放音乐页 `300 ms` 轮询（其余 `1 Hz`）；新增首帧与前 5 次触控存活日志。
    - `refresh_theme()` 优先读取 SpringBoard 实时写入的 `/var/mobile/Library/Preferences/com.ioshyper.rear.style`，兜底查询 `cfprefsd` (`CFPreferencesCopyValue`)，默认 OLED 安全深色。
    - 亮度防横跳：`tcs3760` `lux` 做 `0.8/0.2` EMA 平滑，增加 `>= 48` 迟滞死区 + 连续 2 次防抖，熄正屏 15 s 内 `als` 不超过 `g_last_front_bright`，保留 `33 ms` 丝滑渐变。
    - 空闲无播放音乐时从 `pages_list()` 隐藏 `music` 页（播放时自动出现并切换）。
  - **`components/rear/sb_rear.c`**：在 SpringBoard 内每 `2 s` 读取实时 `traitCollection.userInterfaceStyle` 并写入 `com.ioshyper.rear.style`。
  - **`components/island/sb_island.m` & `components/statusbar/inject_statusbar.c`**：灵动岛与药丸默认上移 `~1/3`（`island_y = -4.5`, `pill_y = 6.0`，放宽负 `y` 保护），状态栏（`STUIStatusBar` 与 `_UIStatusBar`）同步上移 `-4.5 pt`（仍支持 `com.ioshyper.island.plist` `yPos`/`pillY` 覆盖）。

### 17. `new32` 崩溃根因定位、`reard v13`（扫光 + 充电不抢音乐 + 切歌保活）与灵动岛回调（2026-12-26）
- **`new32` 真机实测结论（[ios-log-new32.txt]）**：
  - **背屏深色模式已实测生效**：`rear: theme: dark (src=sb-trait)`。
  - **背屏卡死/无法触摸/无歌词根因（100% 实锤）**：`reard_v12.m:680` `blit_cached_music_bg()` 中 `g_bg_cache_px` 为 `uint32_t *` 却未强转 `const uint8_t *` 就执行 `+ ((size_t)sy * SEEN_W + sx) * 4`，导致切入音乐页采样背景亮度时越界 `4×` 读取触发 `SIGSEGV`（`esr 92000007`，`ldr b4, [x11]`，`far ...6f6f2`），`reard[43..466]` 共崩溃 **15 次**；且每次重启触发 `!g_seen_first_tel` 10 s 充电 splash，造成“充电抢头版 + 完全卡死”。
  - **状态栏偏移实测生效**：`hakios: statusbar Preferences[479]: _UIStatusBar vertical shift -4.5 pt`（用户反馈上移过多 `1.5 pt`）。
  - **温控/频率/电量**：稳态 `50.8–65.1°C`（仅 `674 s` 瞬时 `99.2°C` 触发 `0x60` 停核后 9 s 回落至 `59.3°C`）；`domain 1` 维持 `883.2 MHz`、`domain 0` `1113.6 MHz`。HyperOS FG（`66%`, `4008 mV`, `37.0°C`, `cyc=45`）与 iOS `vbat`（`65%`, `4073 mV`, `36.75°C`, `cyc=45`）基本一致。
  - **蓝牙**：本轮 `ACL out 0 in 0`（AirPods Pro 2 未连接），内核无过滤 `bt: acl-in` 诊断仍待连接测试。
- **改动（仅更新 `boot_b-avb.img`，`1fe989c1...`，无需重刷 `system27.apfs`）**：
  - **`components/rear/reard.m`（`reard v13`）**：
    - 修复 `blit_cached_music_bg()` 指针算术强转 `(const uint8_t *)g_bg_cache_px + ((size_t)sy * SEEN_W + sx) * 4`。
    - 借鉴开源项目 `killerprojecte/REAREye` `WordLyricRenderer.kt` 思路：实现基于 CoreGraphics `kCGBlendModeSourceIn` 透明层的整行 `CGGradient` 羽化扫光（`0.28 * fontSize` 羽化边 + 已唱区间柔光），同时驱动 LRC 与网易云 `Title` 模式（`Title` 变更间隔 EMA 估时、`125 ms / ~8 FPS` 轻量刷新、跳过 `2.33 MB` `pan_curr_rot` 拷贝）；诚实说明：网易云 `MediaRemote` 仍不提供未来句或逐字时间戳，当前展示上一句 + 自动换行当前句 + 节奏扫光。
    - 播放音乐时接入充电不再劫持整屏，改为音乐页顶部紧凑胶囊条（`8 s`）；`reard` 重启时若已在充电亦不强制覆盖音乐。
    - `prev`/`next`/`play`/`pause` 增加 `8 s` `g_music_keep_until_ms` 与 `2 s` `g_music_cmd_until_ms` 过渡保活，防止切歌瞬间 `Title` 为空/暂停被 `pages_list()` 踢回时钟页。
    - `double-tap` 进出 AOD 增加 `650 ms` 冷却防止误连触。
  - **`components/island/sb_island.m` & `components/statusbar/inject_statusbar.c`**：灵动岛与状态栏从 `-4.5 pt` 向下回调 `1.5 pt` 至 `-3.0 pt`（`pill_y: 6.0 -> 7.5`）。

### 18. `reard v14`：合入 `killerprojecte/REAREye` 可借鉴机制（2026-12-26）
- 在 `v13`（修复 `g_bg_cache_px` `SIGSEGV` + 充电不抢音乐 + 切歌保活 + 羽化扫光 + 灵动岛/状态栏 `-3.0 pt`）基础上，继续移植开源项目 [killerprojecte/REAREye](https://github.com/killerprojecte/REAREye) 中适配 iOS 27 原生 `reard` 的 6 项机制（`boot_b-avb.img`，`5cff51ee...`，无需重刷 `system27.apfs`）：
  - **`PanelColorSampler.kt` → 分区亮度采样（类型安全 `bg_zone_lum(const uint8_t *, ...)`）**：歌词区（`y=70..395`）与底栏控制区（`y=420..565`）独立执行 Rec.709 采样，上下撞色封面也能同时保持歌词与按键清晰，并从类型层杜绝 `uint32_t *` 误乘 4。
  - **`MusicControlMetadata.kt` → `ContentItemIdentifier` 切歌匹配**：`track_title_lyric()` 优先以 `ContentItemIdentifier` 判定同一曲目，回退 `artist\talbum`，防止蓝牙/过渡帧空字段误重置歌词历史。
  - **`LyricParser.kt` → 重复时间戳纠偏 & 前奏显示歌手**：LRC 重复时间戳前移至上一句中点、尾句封顶 `8.0 s`；前奏（`firstLine.time > 2.0 s`）及网易云 `Title` 模式首句无上一句时展示 `歌手：xxx`。
  - **`LyricTimeline.kt` → 二分查找 / 三行滑窗 / 精确边界唤醒**：`lrc_bsearch()` 替代线性扫描；亮屏 LRC 升级为 `上一句 + 扫光当前句 + 下一句`；`lrc_next_delay_ms()`（下限 `40 ms`）在句界精准唤醒。
  - **`WordLyricRenderer.kt` → `lyricOffsetMs` 运行时可调**：支持 `/var/mobile/Library/Preferences/com.ioshyper.rear.lyric-offset`（`-5000..+5000 ms`，`stat` 缓存）。
  - **`AodLyricFrames.kt` → AOD 换句突发调度**：AOD 播放音乐时仅在换句 `650 ms` 内升频至 `160 ms`（`~6 Hz`）保证滚动顺滑，其余时间 `500 ms`（`2 Hz`），暂停/非音乐页回落 `1 Hz`。

### 19. `new33` 实测确认（0 崩溃）+ `reard v15`（2× 巨幅多行歌词 + 90ms AOD 扫光 + 左右分栏番茄钟）+ `bt_host` 尾环（2026-12-26）
- **`new33` 真机实测结论（[ios-log-new33.txt]，运行 `1110 s` / 18.5 min）**：
  - **背屏 `SIGSEGV` 完全修复**：`reard[43]` 全程 **0 崩溃**（退出为关机 `signal 9`），滑动实测 **`49.4–90.6 FPS`**（`write=0.25–0.41 ms`, `prep=0.01–0.02 ms`），CPU 仅占单核 `~2.5%`（`738–762 ms / 30 s`）。
  - **黑白模式切换实测正常**（`dark -> light -> dark`, `src=sb-trait`）。
  - **上下撞色分区取色实测生效**：`rear: music bg: text_lum=0.44(LIGHT) ctrl_lum=0.59(DARK)`。
  - **状态栏 `-3.0 pt` 生效**（`hakios: statusbar Preferences[507]: _UIStatusBar vertical shift -3.0 pt`）；温控 `59.4–75.7°C`；电量与 HyperOS FG（`70%`, `4111 mV`, `36.3°C`, `cyc=45`）基本一致（iOS `67–68%`, `4218 mV`, `35.95°C`, `cyc=45`）。
  - **问题根因**：
    - 充电页未弹出：开机时 `soccp` 已 `online=1 vbus=8537 mV`，`v13/v14` 禁用了开机 `power_splash` 且未发生插拔沿。
    - 歌词仍显单行偏小：`v14` 优先用 `ContentItemIdentifier` 判定同曲，怀疑网易云每句歌词更新 `cid` 导致 `g_title_prev` 被清空（全程未触发 `title-mode line #1` 日志）；且原字号 `42–46 pt` 在 `596 px` 高屏上偏小。
    - AOD 扫光卡顿：`v14` 非突发期为 `500 ms` (`2 Hz`) + `12` 阶量化。
    - `bt: acl-in` 缺失：长时运行（`1110 s`）导致 `logfs` 环形覆盖了 `t = 50..985 s`（前 120 条 `acl-in` 与 `self-check 5/30/120/600 s` 均被冲掉）。
- **改动（`boot_b-avb.img`，`13ebdba1...`，无需重刷 `system27.apfs`）**：
  - **`components/rear/reard.m`（`reard v15`）**：
    - 同曲判定改回 **`artist\talbum` 优先**（仅双空时回退 `cid`），并记录 `cid_chg`/`ctx_chg`；放大歌词区至 `MUSIC_LEFT=355, MUSIC_W=568`；**2× 巨幅强制多行歌词**（亮屏当前句 `84 pt Bold` / AOD `88 pt Bold`，`pick_giant_lyric_font()` 仅在超过 3 行或越界时按 6 pt 步进至下限 `62 pt`，上一句 `44–46 pt` 或首句 `歌手：xxx`）。
    - **流畅 AOD 扫光**：亮屏 `66 ms`（`~15 Hz`，`60` 阶）、AOD 主动扫光 **`90 ms`（`~11 Hz`，`48` 阶）**、行尾等待 `250 ms`、暂停/非音乐 `1000 ms`；AOD 与亮屏扫光均跳过 `2.33 MB` `pan_curr_rot` 拷贝。
    - **平衡充电弹出**：开机已充电或非播放状态下实时插电均弹 `10 s` 充电页（新增 `boot tel:` 日志）；正在播放音乐时实时插电保留音乐页并显示顶部 `8 s` 紧凑充电胶囊。
    - **番茄钟 & 系统倒计时左右分栏**：左侧圆环（`POMO_CX=515, R=134`；空闲居中文字改为 **`点击开始`**，移除开始/暂停/继续/删除/选档全部 Toast 提示，`timer` 下 **`结束于 HH:MM` 放大至 `32 pt` / AOD `36 pt`**）；右侧巨型触控列（`x=678, w=226`：空闲 `5/15/25 分钟` `226×104` 胶囊；运行/暂停为 **`暂停`(橙)/`继续`(绿)** + **`结束删除`(红)** `226×148` 大按钮）。
  - **`components/island/sb_island.m` & `components/statusbar/inject_statusbar.c`**：再下移 `1 pt` 至 **`-2.0 pt`**（`pill_y: 7.5 -> 8.5`）。
  - **`drivers/board/bt_host.c`**：新增线程安全 `40` 条短入站 `BT_H4_ACL`（`n <= 96`）滚动尾环，于 `pipe_disconnected()` 关机前输出 `bt: acl-tail dump:`，彻底避免长时运行冲掉 AirPods Pro 2 按键报文。

### 20. `new34` 真机反馈 + `reard v16`（歌词 `-1/3`、网易云全曲 LRC/YRC 异步反查、番茄圆环对齐、插电必弹 10s 页、双击与流畅度升级）（2026-12-26）
- **`new34` 真机反馈**：灵动岛 `-2.0 pt`（`pill_y=8.5`）确认位置合适；待修歌词偏大、番茄钟圆环开始前后跳动、播歌时插电未弹出新页面、双击唤醒/AOD 难触发、背屏流畅度及提前展示下一句歌词。
- **改动（`components/rear/reard.m`，`ONLY=small` + `ONLY=boot` -> `boot_b-avb.img` `736b0fff...`，无需重编内核与 `system27.apfs`）**：
  - **歌词缩小 1/3**：亮屏 `54–56 pt` / AOD `58 pt`（下限 `38–40 pt`），上一/下一句 `28–32 pt`（LRC 亮屏高度充足时同时展示下 2 句）。
  - **绕过网易云单句 `Title` 限制（异步全曲 LRC/YRC 反查）**：后台 `NSURLSession` 请求免鉴权 `music.163.com/api/search/get/web` + `/api/song/lyric?id=<id>&lv=1&yv=1&tv=1`（支持标准 LRC 与网易云 YRC 逐字格式），以 `artist + album + duration + 当前句` 验真命中并缓存至 `/var/mobile/Media/RearLyrics/net_<fnv64>.lrc`（可建 `com.ioshyper.rear.no-net-lyrics` 关闭）。
  - **番茄钟/倒计时圆环统一**：亮屏统一 `POMO_CX=515, POMO_CY=280, R=134`，AOD 统一 `cy=268, r=166`，开始前后像素级不动。
  - **插电必弹 10 s 充电页**：无论是否在播放音乐，插电边沿均退出 AOD 并弹出 `10 s` 充电页，到期自动回到音乐页（手动滑走则尊重用户）。
  - **双击唤醒与双击进 AOD**：`1.2 s` 残留手指位自愈、移除按下瞬间同步渲染邻页、精确按按钮 `CGRect` 排除空白留白、放宽窗口（`650/580 ms`、`95/65 px`、间距 `140/130 px`）并加诊断日志。
  - **流畅度与发热优化**：移除每帧 CPU 高斯模糊阴影、缓存 `wrap_lyric_rows()` 与字号挑选、歌词扫光帧局部脏列旋转与 `pwrite()`（跳过左侧 36% 摄像头列）、亮屏 `50 ms` / AOD `80 ms`、滑动 `MOVE >= 7 ms` 节流。

### 21. `new35` 实测确认 + `reard v17`（居中两行渐隐歌词选项 A、番茄 AOD 提示、修复双击重叠吞击）（2026-12-26）
- **`new35`（`v16`）实测确认**：网易云全曲歌词异步反查已能读取到未来行；番茄钟开始前后圆环位置已对齐；灵动岛 `-2.0 pt` 合适。
- **改动（`components/rear/reard.m`，`ONLY=small` + `ONLY=boot` -> `boot_b-avb.img` `12ce6d9f...`）**：
  - **居中两行渐隐歌词（选项 A）**：右侧歌词区垂直居中仅保留「当前句 + 下一句」（亮屏 `56/32 pt`、AOD `60/34 pt`）；下一句采用 `kCGBlendModeDestinationIn` 竖向透明度渐隐遮罩（上亮下淡）；上一句仅在 `360 ms` 换句过渡中向上滑出并渐隐至 `0%` 消失（同步将换句突发期扩至 `420/480 ms`）。
  - **番茄钟 AOD 文案**：未开始在 AOD 下改显示 `双击唤醒`（亮屏 `点击开始`）；已完成在 AOD 下显示 `已完成`（亮屏 `点击重置`）。
  - **双击唤醒与双击进 AOD**：修复 `t.type==1` 快速双击重叠仍置 `spoilt=true` 吞击的漏洞（非拖动下直接接管）；息屏/AOD 盲按放宽至 `x>=180`、`720 ms` / `105 px` / `180 px` / 冷却 `320 ms`；亮屏 `650 ms` / `75 px` / `160 px` / 冷却 `350 ms`；输出 `dtap wake/aod OK|miss|skip|btn`（各限频 20 条）待 `new36` 日志复核。

### 22. `new36` 实时 `syslog_relay` 锁定 AirPods AVRCP 断链根因 + `reard v18` + `BTAvrcp` `jbsetup job`（2026-12-26）
- **`new36`（`reard v17`）实时取证（`ios-live-syslog-new36.txt`，`9,291,784 B` / `56,175` 行）**：
  - **AirPods Pro 2 手柄播放/暂停/切歌 100% 锁定根因**：`bt_host.c` 与 ACL/RF 链路完全正常；`19:34:33/34/36` 出现 `bluetoothd[47]: Received AVRCP Play command from device 00:C5:85:75:34:7E` 与 `audioaccessoryd[112]: Stem click gesture notification received, wx ... cmd Play`，紧接着 **`bluetoothd[47] <Error>: XPC error for message SendCommand: Connection invalid`**。
  - 反查 `bluetoothd` 确认 `SendCommand` 发往 Mach 服务 `com.apple.BTServer.avrcp`；`/usr/sbin/BTAvrcp`（`175,664 B`，链接 `MediaRemote.framework`）已在 `system27.apfs` 内，但 `mkjobs.py` 因 `ALLOW="audio bluetooth locationd"` 不匹配 `BTServer` 前缀而漏掉了 `com.apple.BTServer.avrcp.plist`。
  - **`goodix (rear)` 确认健康**：`394 reports in 1376 looks (4 bad), 227 finger positions`、`1021 us`；`rear: brightness` `33 ms` 渐变丝滑。
  - **用户反馈**：播放音乐时背屏未主动弹出音乐页；歌词字号偏小（需再放大 1/3）。
- **改动（`ONLY=small` + `ONLY=boot` -> `boot_b-avb.img` `24df3ba7...`，无需重编内核与 `system27.apfs`）**：
  - **`darwin/userland/root26-darwin.sh`**：
    - 注意：`jobs26/` 仅在重打 `system27.apfs` 时才会打包进系统卷；因此除在 `$J/` 补留一份外，**按 `ScreenTimeAgent`/`airplayd` 同路径通过 `jbsetup job` 注册**：将 `com.apple.BTServer.avrcp.plist`（设 `ThrottleInterval=10` 防异常自旋）拷入 `$T/LaunchDaemons/` 并向 `$T/etc/rc.jobs` 追加 `/hakios/bin/jbsetup job /hakios/LaunchDaemons/com.apple.BTServer.avrcp.plist &`（`jbsetup.c` 在 `launchd_has(label)` 为真时安全跳过，兼容未来重建系统卷）。
  - **`components/rear/reard.m`（`reard v18`）**：
    - **歌词放大 +1/3**：亮屏当前句 `56 -> 74 pt Bold` / AOD `60 -> 78 pt Bold`（下限 `48 pt`），下一句渐隐 `32/34 -> 42/44 pt`，前奏 `50/54 -> 66/70 pt`（`歌手：` `26 -> 32 pt`），退场上一句 `32/34 -> 40/42 pt`，Title 回退 `56/60 -> 74/78 pt`。
    - **播放开始自动弹出音乐页**：新增 `g_was_active_music` 上升沿检测（`active_music && !g_was_active_music && !(power_splash && !g_splash_user_moved)`），清 `chosen_screen`、退 AOD、记录 `music: auto-pop music page (chosen cleared)`；播放中手动翻页不再拉回。

### 23. `new37` 实机验证 AirPods 正常 + 上游 PR #35/#33/#34 + `reard v19`（消除退音乐闪控 + 盲按双击唤醒 + 快速亮起）（2026-12-26）
- **`new37`（`reard v18` + `BTAvrcp`）实测结果**：
  - **AirPods Pro 2 单击/双击/三击已恢复正常**；`ios-live-syslog-new37.txt` 见 `BTAvrcp(MediaRemote)[348]` 正常响应、`0` 次 `SendCommand: Connection invalid`。
  - `19:53:04/15/17` 连续 3/3 双击触发 `rear: brightness` 渐变（`830->272`、`363->921`、`830->272`）。
  - 上游已开 [PR #35](https://github.com/melvincarroz/ios-hyper/pull/35)（`pr/bt-avrcp-job`，`b9fb771`），更新 [PR #33](https://github.com/melvincarroz/ios-hyper/pull/33) 与 [PR #34](https://github.com/melvincarroz/ios-hyper/pull/34)（`v18`，`a4b04cc`）。
- **`reard v19`（`ONLY=small` + `ONLY=boot` -> `boot_b-avb.img` `dc54a248...`，含 `BTAvrcp` job）**：
  - **消除退出音乐播放器闪现「音乐控制」**：`get_info` 仅在 `playing && now_ms() < g_music_keep_until_ms` 时保留空信息；`pages_list()` / `active_music` / `auto_music` 统一要求 `has_song()` 为真；`!has_song()` 时立即清 `chosen_screen` 与 `paused_here`；`prev`/`next` 保活缩至 `3000 ms`，播放/暂停不再挂 `g_music_keep_until_ms`。
  - **盲按双击唤醒放宽**：`x >= 120`、`dx/dy <= 125`、`held <= 750 ms`、`gap 30..850 ms`、`dist <= 360 px`、冷却 `260 ms`。
  - **唤醒亮度渐变提速**：`update_brightness_smooth()` 上升沿 `0.36`（约 `165 ms` 亮起），下降沿保持 `0.14` 丝滑渐变。

### 24. `new38` 反馈全链路审查 + `reard v20` + `rear.c` + `goodix.c`（2026-12-26）
- **`new38`（`reard v19`）实测反馈**：首次播放音乐卡顿且歌词未滚动、唤醒亮度割裂伴闪屏、左右滑动割裂不跟手、双击唤醒仍不如原生丝滑。
- **代码审查与根治改动（`ONLY=kernel` + `ONLY=small` + `ONLY=boot` -> `boot_b-avb.img` `258a8fb6...`，`pre-on=True`）**：
  - **`components/rear/reard.m`（`reard v20`）**：
    - 左右滑动：`pan_stage_rot` 单次 `pwrite()` 取代双 `pwrite()` 分裂撕裂；`15 ms` (~66 Hz) + `SNAP_MS=185 ms / FRAME_NS=16 ms`；`pan_anchor_dx` 零起跳；跨批互斥合并 `MOVE` 队列；切页零拷贝指针轮换；歌词局部刷新同步写 `pan_curr_rot`。
    - 唤醒亮度：改用 `360 ms`（升）/ `420 ms`（降）三次 S 曲线 ease-in-out（`>=6` 死区、反向重锚定），替换 `v19` 突兀 `0.36` 阶跃。
    - 首次播歌：`make_blurred_backdrop()` 移至后台串行队列（加 `g_art_pending_data` 防竞态）；`detail` 纳入 `g_net_lrc.count`/`g_cached_lrc.count`（加 `curCtx` 防串歌），`g_net_fetching` 期间保持 `250 ms` 轮询。
    - 双击唤醒：改在第 2 次 **`DOWN`** 瞬时唤醒（`40..680 ms`、`360 px`、`suppress_wake_finger` 吞掉对应 `UP`，保留 `UP` 回退）；`ms - last_down_ms > 1200` 同步清 `f_on[]` 防假三指。
  - **`drivers/board/rear.c`**：`rear_panel_on(int initial_bright)` 改为 **`DCS 0x51` 置于 `0x29` 显示开启之前**，消除唤醒 20 ms 硬件闪屏。
  - **`drivers/board/goodix.c`**：`rear_quiet` 静置轮询由 `24 ms / 1000 ms` 收紧为 `16 ms / 250 ms`。

### 25. 合并上游 `df9c3c5`（相机 H.264/快开/回放、OpenGL 直出 GPU、Metal 三游戏、状态栏跨沙盒）+ 完整重构建 `new40`（2026-12-26）
- **上游合入进度**：
  - [PR #29](https://github.com/melvincarroz/ios-hyper/pull/29)（充电）：已合入（`7a7c9ee`）。
  - [PR #33](https://github.com/melvincarroz/ios-hyper/pull/33)（灵动岛与状态栏 `-2.0 pt`）：已合入（`9a4d71d`），作者并补充 `23a0f78` 通过通知状态把用户自设高度透传给沙盒内应用。
  - [PR #34](https://github.com/melvincarroz/ios-hyper/pull/34)（背屏 `reard v18`）：已合入（2026-12-26T12:45:51Z，含 `e7a1771` 双语/可选 `net-lyrics` 及 `56d2293` 四线程 Metal 管线编译）；本地暂保留中文默认开全曲歌词的 `reard v20`，未盲目覆盖。
  - [PR #35](https://github.com/melvincarroz/ios-hyper/pull/35)（`BTAvrcp` job）：仍处于 `OPEN`（`b9fb771`）。
- **合并范围（`21d87d7..df9c3c5`，共 14 个文件）**：
  - 13/14 零冲突合入：`CHANGELOG.md`、`components/camera/src/camera_device.c`、`components/camera/src/inject_capture.c`、`components/metal/plugin/plugin/HakiosMetalCA.m`、`components/opengl/opengl_core.c`、`components/video/src/videodec.c`、`components/video/src/vtparavirt.c`、`darwin/userland/inj26.sh`、`darwin/userland/root26-darwin.sh`（同时保留 `BTAvrcp` 的 `jbsetup job` 与 `videodec` 前置于 `capture`）、`external/metal2vulkan/metal2vulkan-13d88d6e.patch`、`external/turnip/mesa-85fda3b-popsicle.patch`、`components/statusbar/inject_statusbar.c`、`components/island/sb_island.m`。
  - `drivers/board/camera_sm8850.c`（唯一冲突）：保留本地更快的 `line_sda`/`line_scl`/`i2c_bus_set`，并在 `i2c_bit()` 中合入上游 `in = out ? ((rd(sda_in_addr) & 1) != 0) : false;`。
- **构建产物（`new40`，`turnip` + `metal2vulkan` + `metal27` + `opengl27` + `kernel` + `libraries` + `small` + `boot`）**：
  - `out/boot_b-avb.img`：`100,663,296 B`，SHA-256 `7ba58b51f09a332bf734f8333bd254de2fb6fe63fb5282a507a870d265ca3c79`（`system27.apfs` 未改动：`a53ffd93...`）。
  - 注意：`libhakios-openglcore.dylib`（含 `gl_direct`）仅由 `darwin/userland/opengl27.sh` 单独编译（不在 `ONLY=libraries` 内）；补编后 9/9 关键标记全部 `True`（`reard_v20`、`dtap_down_ok`、`kernel_pre_on`、`sb_y_shared`、`gl_direct`、`gl_flushsync`、`cam_hevc_opt`、`videodec_present`、`hakios_metal_nonempty`），`rc.jobs` 含 `BTServer.avrcp`、`inject.conf` 含 `videodec ... replayd cameracaptured`。
  - 状态：**已编译并完成二进制标记校验，待实机刷入测试**。

### 26. Upstream `4dbb3f7` merge, EdgeBack/`sbstyle` restoration (`new43`), and root `fp-audit` (2026-12-27)
- **Upstream `df9c3c5..4dbb3f7` merged (`new41`)**: PR #36 (dual-MAC 5 GHz low-band RX, 160 MHz HE, band steering, `b684cd0`, `7464f2b` `wifi_stats`), PR #37 (`SoH`/`DesignCapacity` + `PerfPowerServices` `ENABLE_POWERLOG=1`), `56d2293` (4-thread Metal pipelines), `afeb0fd` (App Store Update button), `957b80b` (download ring), `0125590` (`spaceattributiond` idle), `4dbb3f7` (side button 40 ms release). Kept local `reard v20` / `rear.c` / `goodix.c` / `sc8585` `4:1`.
- **EdgeBack & `sbstyle` restoration (`new42` -> `new43`)**:
  - Restored `root26-darwin.sh` lines dropped during `6465515` merge (`rw-edgebackctl`, `libhakios-edgeback.dylib SpringBoard`, `libhakios-sbstyle.dylib SpringBoard`, `libhakios-edgeback-app.dylib Preferences @apps ... /var/containers/Bundle/Application/`, `fat-arm64.py`).
  - Added source build rules for `libhakios-edgeback.dylib`, `libhakios-edgeback-app.dylib`, `rw-edgebackctl`, and `libhakios-sbstyle.dylib` to `darwin/userland/inj26.sh` (`tools/check-injected-libs.sh: PASS`).
  - Added `侧滑返回 / EdgeBack` row directly under `HyperOS` in `components/settings/tweak_prefs.m`, removed duplicate `General` hook in `RedwoodEdgeBackPrefsUI.m`, and widened `root->home` commit window from `450 ms` to `900 ms` in `RedwoodEdgeBack.m`.
  - Built `new43` `boot_b-avb.img` (`100,663,296 B`, SHA-256 `52fea5b9b3ab2f4230efb008bae887b08fe4c5d3e76bdde675b830e96a519d3c`, 11/11 markers `True`). Pending device test.
- **Root `fp-audit` Stage 0 update (`popsicle`, no personal UID/blobs committed)**:
  - Confirmed actual sensor is **`goodix_us2` / `QTech`** (`cali_data_0.so` / `.bak`, `198,048 B`), matching TA **`gfus_v1`** (`GFP_4.03.04.07.02` / `pacific`), NOT Qualcomm Ontario (`fp_qcom`).
  - Confirmed `devcfg_a.img`: `fingerprint_cs` on **`TOP_QUP_1_SE_2`**.
  - Confirmed `synaptics_tcm2.ko` / `xiaomi_touch.ko` / `dmesg`: `mode:1001` (`syna_set_fod_downup`), `mode:1011` (`300`), `Touch_Fod_Enable`, `DRM_PANEL_EVENT_BLANK`/`UNBLANK`.
  - Remaining: `keymaster_a` (`sde12` > 8 MiB) / `vendor.keymint` check, `gfus_v1` + `libgf_hal.so` command protocol, `drivers/board/synaptics.c` FOD wiring. `k90-annibale` Ontario code remains isolated/staged only.

### 27. `fp-goodix-pack` 4/4 audit + opt-in read-only `fod_probe=1` (`new44`, 2026-12-27)
- **Completed 4/4 read-only root fingerprint audit (`popsicle` / SM8850, no vendor blobs/UIDs committed)**:
  - `cali_data_0.so` / `.bak`: `198,048 B`, magic `0x0003056c`, per-unit encrypted/scrambled payload.
  - `libgf_hal.so` (unstripped C++, `453 KB`) uses `QSEECom_start_app` / `QSEECom_send_cmd` / `QSEECom_send_modified_cmd` over `libQSEEComAPI.so` (`smcinvoke` / `CListenerCBO` / `IRegisterListenerCBO`).
  - `keymaster_a.img` (`10 MiB`, `sde12`) runs SM8850 (`kaanapali`) **Rust `kmr-common` / `onekeymint` `v0.3.21_cr4589795`** (`gatekeeper::key::WrappingKeyOperations`, `hardware_auth_token_mac_input`, `get_hmac_key`), incompatible with SM8750 C `keymaster64`.
  - Feasibility: full `goodix_us2` unlock requires (1) `smcinvoke`/`QSEECom` + TZ FS/RPMB listener, (2) `gfus_v1` TA (`.b01` 4.4 MB + `.b04` 7.1 MB) reversal, and (3) Rust `onekeymint` adapter. `k90-annibale` Ontario code remains isolated.
- **First safe opt-in step (`new44`)**:
  - Added `drivers/board/fp_goodix_us2.h` (hardware/FOD geometry constants + `popsicle_fp_in_us_target()`).
  - Added default-OFF, strictly read-only `fod_probe=1` logging in `drivers/board/synaptics.c` (raw `1200x2608` coordinates vs `514,1894..678,2074`, capped at 64 lines, zero HW/TZ writes).
  - Added `workbench/fp_goodix_us2_test.c` (`gcc -Wall -Wextra -Werror -fsanitize=address,undefined` -> `PASS`).
  - Built `new44` `boot_b-avb.img` (`100,663,296 B`, SHA-256 `d9e4e56549c4830ca12abc0614c341468b97e9c87283771134f327d33b7a297f`, 12/12 markers `True`). Device testing pending.
