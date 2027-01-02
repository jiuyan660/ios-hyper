# Xiaomi 17 Pro Max (`popsicle` / SM8850) — NativeMetal V2 & App 冷启动优化方案与当前卡点说明

- **设备 / 系统**：Xiaomi 17 Pro Max (`popsicle` / SM8850 / Adreno 840v2 `0x44050a31`)，iOS 27.0 (`24A437`)
- **分支范围**：基于 `melvincarroz/ios-hyper` (`afe4844`) + `NativeMetal V2` 移植与 2026-12-30 全天优化提交栈（至 `4170704`）
- **状态**：WIP / 真机持续验证中（**已进入桌面正常运行；微信与小组件采样待拉取分析**）

---

## 一、NativeMetal V2 图形方案（`metal_nm=1`）

### 核心架构与改动
- **管线替换**（`fdc6661` → `54d9881`）：用 UniXNU / NativeMetal V2（`/hakios/lib/libNativeAdrenoMetalV2.dylib`，`14 MB`）替换旧 Metal2Vulkan/Turnip 翻译层，走 `Metal AIR → NIR/IR3 → Adreno PM4` 直出路径，默认开启 `metal_nm=1`（保留 `HakiosMetal.bundle` 回退）。
- **色彩、相机、相册与天气修复**（`935370a`, `4880cb5`, `54d9881`）：
  - 移植 iOS 27 YCbCr GPU CSC、相机/HDR/防抖、沙盒缓存、Espresso 与 MPS Apple1/2 兼容回退；
  - Adreno 840 改用芯片分发 `nm_pm4_pack_*` 描述符打包；
  - **已真机验证**：相册原色显示、点开大图不闪退、相机预览/拍照、天气组件正常。
- **缓存体系与 IR3 编译提速**（`ca124e0`）：
  - 合入 `g68-w76-ir3-a8xx-vs-dual-wave-reconvergence.patch`；
  - 严格沙盒扁平 `com.apple.metalfe` 缓存支持、只读共享缓存路径 `/private/var/ngpu/NativeAdrenoMetal.cache/air-v3`；
  - 合入 `NmAirMtlbIndex`（单次解析 `.metallib` + `fc_cache` + 懒加载）与 `NMV2AirMemCache`（512 项 / 16 MiB 进程内 LRU）；
  - 合入 `IR3` 重试预算（`1000 ms` / `100 ms`）与串行 compute 写保序。
- **`backboardd` 微提交风暴根治**（`532030e`）：
  - 设备级 `IOSurfaceID` YCbCr CSC 复用缓存（`96` 项 / `96 MiB` ARC LRU）；
  - `nacd-keepalive.sh`（18 s、`nice -n 15`）与 `fpdec-scan.sh`（25 s、`nice -n 15`）错峰降优。
- **真机体检与缓存治理（2026-12-30）**：
  - `backboardd` 稳态 CPU `1.1%`（RSS `429 MB`）、`SpringBoard` `0.2%`（RSS `253 MB`）、零 CrashReporter GPU/Metal 崩溃；
  - 已清理 `/private/var/db/m2v/` 下 **`30,487`** 个旧 Metal2Vulkan 遗留文件与 `org.unixnu.metal/native-metal-shaders` 下 **`1,012`** 个旧 `.reply` 文件（释放 **`31,499`** 个废弃 `ramfs_node`）；
  - 将 `NativeAdrenoMetalV2-air-cache` 中 `851` 个 `.nmir3` 增量同步至只读共享 `/private/var/ngpu/NativeAdrenoMetal.cache/air-v3`（`130 → 981` 个 `.nmir3`，`root:wheel` `0755`/`0644`）。

---

## 二、当前 App 冷启动与稳定性优化方案

| 提交 | 内容 | 状态 |
| :--- | :--- | :--- |
| `9ec7a1e` | 修复 Unicorn 1 GiB JIT 全刷新（收缩至 32 MiB）+ 温控尖峰防抖 + 120 Hz GPU 解耦 | ✅ 已真机验证 |
| `5b4a887` | 新增 `libhakios-installd.dylib` 拦截 `fairplayd*`/`unfreed` 并 swizzle `fairPlaySinfInfoWithError:` 返回 `nil`，修复 `installerd.m` 3 处 `proc_listallpids()` 误除 `sizeof(int)` Bug（**根治卡苹果 Logo 死锁**） | ✅ 已真机验证 |
| `5b65162` | UFS 原生写窗口上限 `8192 → 65536` extents（移植上游 `dbcccac`） | ✅ 已真机验证 |
| `65f7d0b` | `mkimage26.py` 在 `--metal` 镜像保留 `MPSNDArray` metallib（移植上游 `98155b0`） | ⏳ 待下次重编 `system27.apfs` 生效 |
| `56b547d` | 新增 `libhakios-clock.dylib` 修正 iOS 27 `Swift Task.sleep` 24 MHz → 19.2 MHz 时基（移植上游 `824c6f0`） | ✅ 已真机验证 |
| `df0feb6` | ARMv8 硬件 `SHA-256`、16 B `memcmp`/`bcmp`、移除开发期调试检查（移植上游 `49d6b60`） | ✅ 已真机验证 |
| `21453ce` | 从 `libhakios-edgeback-app.dylib` 移出 `/var/containers/Bundle/Application/`（无 `#` 注释行），恢复 App Store 应用原生 `dyld4` 闭包 | ✅ 已真机验证（`WeChat.dyld4` 13.7 MB / `QQ.dyld4` 16.5 MB / `CoolMarket.dyld4` 3.0 MB） |
| `b490990` | 恢复 `SCMI_MAIN_KHZ = 3033600`（原 `2600000` 实际钳制 `2.496 GHz`）与 `300 ms` 双簇触摸升频（主 `>= 2.2 GHz` / Prime `>= 2.6 GHz`） | ✅ 已真机验证 |
| `cd344b4` + `12bad63` | **`ramfs_flash` 批量连续读 + 读盘释放 `rm->rm_lock`**：`ramfs_read` 批量上限 `512 KB`（用 `Z_WAITOK` 防 XNU `Z_NOFAIL` panic，失败回退单页）、`ramfs_pagein` 批量上限 `1 MB`；新增 `rf_readers` / `rf_committing` 屏障防止并发读与 `commit` 回收块冲突，并发读完重拿锁复核脏页与截断 | ✅ 已真机验证（`0` errors，最多 16 槽并发） |
| `e44fbc2` + `2e43af3` | 单独拆出 `preheat_min_bytes = 64 KiB`（对齐 16 KB 页与 64 KB 压缩块，不夹带 TLBI/DIC/IDC） | ✅ 已真机验证 |
| `aa7eda3` | 单独拆出关闭 `UBSAN_MINIMAL_RUNTIME`（BCM2837 DEVELOPMENT，payload 再减 ~`149 KB`） | ✅ 已真机验证 |
| `05de8fe` + `4170704` | `root26-darwin.sh` 移除 `fmflocatord.plist` + **`ios-hyper-build.sh` 默认 `exec_deny=fmflocatord`**（免重刷 `system27.apfs` 立即止住 `ACRenewCreds` 刷屏，同时保留 `PerfPowerServices`） | ✅ 已真机验证 |

> 注：此前 `767abf6` 因打包引入 `__ARM_RANGE_TLBI__`、`CTR_EL0.DIC/IDC` 及 `inject.conf` `#` 注释行导致 `SpringBoard` 卡转圈；本 PR 已严格拆离，**不包含** `TLBI`/`DIC`/`IDC` 与 `#` 注释行。`8ce0e2e` 也已通过 `c75c98f` 回退后按需逐项移植。

---

## 三、实测前后对比数据（Xiaomi 17 Pro Max 真机）

| 指标 | 优化前 | 优化后（当前） | 提升 |
| :--- | :--- | :--- | :--- |
| **`redwood_nacd` 启动与内存** | ~`1.07 GB` RSS / ~`50 s` 满核 | **`27.7 MB` RSS / `603 ms`（CPU `0.39 s`）** | 内存降 **39×**，速度提 **48×** |
| **温控单次 ~100°C 尖峰** | 直冲 `step 9/9`（误拔 Prime 25 s + GPU 锁 `422 MHz`） | `step 1/9`，下 1 s 归 `0` | 消除误降频掉帧 |
| **`/private/var` `dd` 读 `QQ` 128 MB（1st）** | `306 MB/s`（`0.438 s`, `sys 0.38 s`） | **`1.3 GB/s`（`0.101 s`, `sys 0.07 s`）** | **4.3×** / CPU 省 **5.4×** |
| **`/private/var` `dd` 读 `QQ` 128 MB（2nd）** | `304 MB/s`（`0.442 s`, `sys 0.38 s`） | **`1.4 GB/s`（`0.098 s`, `sys 0.06 s`）** | **4.6×** / CPU 省 **6.3×** |
| **`/private/var` `dd` 读 `WeChat` 128 MB** | `435 MB/s`（`0.308 s`, `sys 0.30 s`） | **`1.6 GB/s`（`0.086 s`, `sys 0.07 s`）** | **3.7×** / CPU 省 **4.3×** |
| **`/private/var` `dd` 读 `WeChat` 512 MB** | ~`1.7 s`（估算） | **`1.3 GB/s`（`0.399 s`, `sys 0.28 s`）** | 主二进制 0.4 s 读完 |
| **`WeChat` `dyld4` 闭包绑定（热测）** | `12.46 s` CPU（无 `.dyld4`） | **`2.47 s` CPU**（`13.7 MB` `WeChat.dyld4`） | **5.04×** |
| **`WeChat` `spawn → uncork`（热启动）** | — | **`0.045 s`（45 ms）** | 命中页缓存与闭包 |
| **系统进程 `spawn → uncork`（`2+4` 前→后）** | `sharingd` `1.255 s` / `wifid` `3.967 s` / `SpringBoard` `0.442 s` | `sharingd` **`0.544 s`** / `wifid` **`3.514 s`** / `SpringBoard` **`0.423 s`** | `sharingd` 快 **2.3×** |
| **`exec_deny=fmflocatord` 后开机负载** | `load average 7.63` / `297` 进程 / `ACRenewCreds` ×7 + 10 s 超时 ×2 | **`load average 3.28` / `280` 进程 / 零 `fmflocatord` 刷屏** | 负载降超一半 |

> 说明：旧 Metal2Vulkan 与 NativeMetal V2 之间未保留同口径历史帧率/整机功耗基准数据，故不在此给出未实测的帧率/功耗百分比。

---

## 四、当前仍存在的卡点与待排查项

1. **点开微信瞬间仍卡顿、冷启动体感未彻底突破（核心卡点）**
   - 实测 `dd` 读微信 `512 MB` 仅需 `0.399 s`，热启动 `spawn → uncork` 仅 `0.045 s`；
   - 但冷启动 **`WeChat[418]`**（`23:10:21.915`）的 `spawn → uncork` 仍需 **`4.347 s`**（之前 `WeChat[374]` 为 `2.867 s`、`WeChat[360]` 为 `4.246 s`）；
   - **`uncork → uncorking domain` 才是最大耗时段**：热启动 `WeChat[375]` 仍需 **`4.02 s`**，冷启动 `WeChat[360]` 高达 **`19.17 s`**（期间出现 `failed lookup: com.apple.commcenter.coretelephony.xpc`）；
   - **当前进度**：已使用临时诊断镜像（`stacks=WeChat,MusicWidgets stacks_every=2`）抓完 `WeChat[418]` 启动全周期样本，待回澎湃 OS 拉取 `IOSHLOG2` 堆栈精确定位阻塞点。
2. **`fmflocatord` 的 `launchd` 每 10 秒重试提示**
   - `exec_deny=fmflocatord` 已完全拦截进程启动（`EPERM`），但 `system27.apfs` 内仍保留 `/System/Library/LaunchDaemons/com.apple.icloud.fmflocatord.plist`，`launchd` 会每 10 s throttle 重试一次。需下次重编 `ONLY=system` 并更新 DSU 时连同 `65f7d0b`（`MPSNDArray` metallib）一起彻底移除。
3. **开机小组件 30 s Watchdog**
   - `MusicWidgets`（桌面有 Apple Music 小组件）以及开机早期并发时的 `weather.widget` / `GeneralMapsWidget` / `ScreenTimeWidgetExtension` 仍会触发 `ChronodWidgetExtensionWatchdog` 被杀。`MusicWidgets` 堆栈已同步采集，待与微信一同解析。
4. **`com.apple.metalfe/` 沙盒空目录 & 共享缓存自动回写**
   - 真机检出 20 个系统进程与 17 个 App 的 `com.apple.metalfe/` 均为 `0` 文件，当前实际缓存落在 `NativeAdrenoMetalV2-air-cache` 与手动同步后的只读 `air-v3`（`981` `.nmir3`）；后续可评估由特权侧定期增量发布新 `.nmir3` 至 `air-v3`。
5. **与 `upstream/main` (`824c6f0`) 的合并冲突与待评估项**
   - 因本分支含 `lakemonth` 合并及 `NativeMetal V2` 大改动，与 `upstream/main` 存在 17 个文件冲突（15 内容 + 2 add/add: `irtool.c`、`inject_photoluts.m`），需按模块拆分上游 PR，**不建议直接整包合入**。
   - 以下独立优化已干跑确认**零冲突**，待本轮堆栈分析稳定后单独评估合入：
     - 上游 `4f67fa2`（`gpu_irq=1` + Turnip wait）
     - `8ce0e2e` 中的 `external/nativemetal/nativemetal-a840-ios27.patch`（`autotune` + `large-const` + `A840 WFI`）
     - 上游 `3d4d7a7`（`ipcc_irq=1`）、`dc7cb1f`/`de17915`（`ssc_demand=1`）
6. **第三方 App 根页面侧滑手势权衡**
   - 移出 `/var/containers/Bundle/Application/` 恢复 `dyld4` 闭包后，App 内原生左滑返回正常，但第三方 App 根页面不再由 `libhakios-edgeback-app.dylib` 接管自动回桌面。
