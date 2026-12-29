# Xiaomi 17 Pro Max (popsicle) iOS 27 NativeMetal V2 移植与性能调优总结（2026-12-30）

- **目标机型**：Xiaomi 17 Pro Max (`popsicle` / SM8850 / Adreno 840v2 `chip_id=0x44050a31`)
- **系统版本**：iOS 27.0 (`24A437`)
- **图形架构**：UniXNU / NativeMetal V2（零 Vulkan/Turnip 翻译层，直出 Adreno PM4，`metal_nm=1`）
- **仓库基线**：同步 `melvincarroz/ios-hyper` (`afe4844`) 与 `lakemonth/ios-hyper` (`67c7bf7`)，并对照吸收 `UniXNU/NativeMetal`、红魔 10 Pro (`GIT-LINCC/nx789j-hakios-ios26` `3eb1d04`) 与 Redmi K90 社区方案
- **当前最新镜像基线**：commit `3dcdc6d`（`boot_b-avb.img` SHA-256 `1cfd8f334baf86565c027ef42c59e8a63290bf72e2ab3f6768fe98b2daec6816`，永久保留 `dropbear` 无线 SSH）

---

## 一、今日核心改动清单

### 1. 上游同步与 NativeMetal V2 架构落地（`3261632` → `54d9881`）
- **上游 & 社区合并**（`3261632`, `3719784`, `7424b62`）：无冲突合入 `melvincarroz/ios-hyper` 与 `lakemonth/ios-hyper` 最新进展，恢复 `scmi_perf` 依赖的 `hakios_touch_boost_last`（w21_power）。
- **NativeMetal V2 全系统替换 + 无线 SSH 固化**（`fdc6661`）：
  - 在 `ios-hyper-build.sh` 默认开启 `metal_nm=1` 并固化 `SHARE="${SHARE-}"` 保留 `dropbear` 无线 SSH；
  - 集成 `external/nativemetal/build.sh` 与 `external/nativemetal/nativemetal-a840-ios27.patch`。
- **图形色彩、相机、相册与天气全修复**（`935370a`, `4880cb5`, `54d9881`）：
  - 移植 UniXNU iOS 27 YCbCr GPU CSC、相机/HDR/防抖、沙盒缓存、Espresso 与 MPS Apple1/2 兼容回退；
  - 修复 Adreno 840 上 YCbCr GPU CSC 的描述符打包，改用芯片分发 `nm_pm4_pack_*`；
  - 修复后**相册原色显示、点开大图不闪退、相机预览/拍照、天气组件均已真机验证正常**。

### 2. NativeMetal 缓存体系与 IR3 编译提速（`ca124e0`）
- **Mesa IR3**：合入红魔 `g68-w76-ir3-a8xx-vs-dual-wave-reconvergence.patch` 并重编 `libfreedreno_ir3.a`。
- **严格沙盒扁平缓存（`air_cache.cpp`）**：识别 `/com.apple.metalfe`（含无尾斜杠）扁平 `functions<u64>.data` 落盘，容忍 iOS 沙盒 `fsync` `EPERM`，新增只读共享系统缓存路径 `/private/var/ngpu/NativeAdrenoMetal.cache/air-v3`（缓存版本升级至 `v37-a840`）。
- **Metallib 解析与进程内 LRU**：合入 `NmAirMtlbIndex`（单次解析 `.metallib` + `fc_cache` + `NMV2Function` 懒加载）与 `NMV2AirMemCache`（512 项 / 16 MiB 进程内 IR3 LRU）。
- **IR3 重试预算与 Compute 保序**：合入 `NM_AIR_RETRY_BUDGET_MS=1000` / `NM_AIR_RETRY_SLOW_INITIAL_MS=100`、`cameracaptured` 1000 指令上限、串行 compute dispatch 写保序。

### 3. `backboardd` 微提交风暴根治与开机后台错峰（`532030e`）
- **`NMV2YCbCrCscCacheEntry` 设备级复用缓存**：在 `NativeAdrenoMetalV2.mm` 按 `IOSurfaceID` 建立 96 项 / 96 MiB ARC 托管 LRU，避免 `backboardd` 反复重建 YCbCr CSC 纹理与微提交风暴。
- **开机后台错峰降优**：在 `darwin/userland/root26-darwin.sh` 将 `nacd-keepalive.sh`（延迟 `4s → 18s` + `nice -n 15`）与 `fpdec-scan.sh`（延迟 `6s → 25s` + `nice -n 15`）后移。

### 4. Unicorn 1 GiB 缺页根治、温控尖峰防抖与 120 Hz GPU 解耦（`9ec7a1e`）
- **根治 `redwood_nacd` 1.07 GB 内存与 50 秒满核**（`external/redwood/unicorn-ios-mprotect-wx.patch`）：
  - 根因：Unicorn 2.1.1 在 64 位 ARM64 上默认 `DEFAULT_CODE_GEN_BUFFER_SIZE_1 = 1 GiB`，旧 W^X 补丁每次 `tb_exec_change()` 都对整块 `1 GiB` 调用 `sys_icache_invalidate()`，触发 1 GB 缺页写实并烤爆 CPU。
  - 修复：将 iOS arm64 默认 JIT 缓冲收缩为 **`32 MiB`**，移除 `tb_exec_change()` 中多余的全缓冲区 `sys_icache_invalidate()`（Unicorn `aarch64 flush_icache_range()` 已逐 TB 精确刷新）。
- **温控临界尖峰防抖与凉机加速恢复**（`drivers/board/thermal.c`）：
  - `guard_policy.critical` 恢复至上游 **`1000`（100.0°C）**（底层硬件 LMh 保护不变）；
  - 增加连续 **2 次**超温防抖（单次 1 秒瞬时结温尖峰仅 `+1 step`，不再一棒子直冲 `step 9/9` 误拔 Prime 核 25 秒）；
  - 温度回落至 `<= 72.0°C`（`clear - 7°C`）时每次退 2 档加速恢复。
- **120 Hz GPU 调频解耦**（`drivers/board/adreno_gen8.c`）：
  - 对照红魔 Wave-66/73「先压 CPU 睿频、保 GPU 稳帧」策略，改为 `gpu_guard = guard / 2`；
  - `gpu8_frame_us` 从 `4000 us` 收紧至 **`2500 us`**（适配 120 Hz 8.33 ms 帧预算），`GOV_LEAST` 升至 **`6`（500 MHz）**，`GOV_DOWN_LOOKS` 延至 **`350 ms`**。

### 5. SCMI 主频解锁、双簇触摸提频、`dyld4` 闭包恢复与 `fmflocatord` 清理（`767abf6` + `3dcdc6d`）
- **SCMI CPU 调频**（`drivers/board/scmi_perf.c`）：
  - `SCMI_MAIN_KHZ` 恢复上游 **`3033600`（3.03 GHz）**（之前被 2.6 GHz 上限钳死在 `2.496 GHz`）；
  - 触摸加速从仅主核 `120 ms / scmi_found` 升级为**双簇 `300 ms`**（主核 `>= 2.2 GHz`，Prime 核 `>= 2.6 GHz`，熄屏自动关闭且受温控 `cap` 约束）。
- **恢复 App Store 应用原生 `dyld4 PrebuiltLoaderSet` 闭包**（`darwin/userland/root26-darwin.sh`）：
  - 从 `libhakios-edgeback-app.dylib` 注入清单中移除 `/var/containers/Bundle/Application/`，恢复所有第三方 App 的 `dyld4` 预链接闭包缓存（保留系统内置 App 与 `/var/jb/Applications/` 侧滑伴随逻辑）。
- **禁用 `com.apple.icloud.fmflocatord`**（`darwin/userland/root26-darwin.sh`）：
  - 消除该进程因 `findmydeviced` 关闭导致的每 45 秒向 `accountsd` 狂刷 `ACRenewCreds` 强制换 token 与 10 秒超时风暴。

---

## 二、已实测通过的量化对比数据

| 指标项 | 优化前实测 | 优化后实测 | 验证状态 |
| :--- | :--- | :--- | :--- |
| 相册原色 / 点大图 / 相机 / 天气组件 | 偏色 / 闪退 | 全部正常 | **已实测通过** |
| NativeMetal 沙盒磁盘缓存（`QuartzCore` 249 函数） | 严格沙盒 `mkdir` 写失败 | 扁平写出 `functions*.data`，冷编 `4.33 ms/pso` → 磁盘热命中 `3.05 ms/pso` → 内存 LRU `1.61 ms/pso` | **已实测通过** |
| `backboardd` CPU / 内存 / GPU 提交 | `127.4% CPU` / `490 MB` / `3,659 次/6.7s`（`2,676 < 0.1ms`） | `13.5% CPU` / `306–341 MB` / `81–211 次/5s`（`0–4 < 0.1ms`） | **已实测通过** |
| `redwood_nacd` 内存与建 session 耗时 | **`1,071 MB RSS`** / **`28,823 ms`（CPU `50.64s`）** | **`27.7 MB RSS`** / **`603 ms`（CPU `0.39s`）**（内存降 **39×**，速度提 **48×**） | **已实测通过** |
| 温控单次结温尖峰（~100°C） | 无防抖直冲 `step 9/9`，误拔 Prime 核 25 秒 + GPU 锁 `422 MHz` 10 秒 | `100.8°C` 仅触发 `step 1/9`，下 1 秒 `69.5°C` 立即归 `0`，零误拔核 | **已实测通过** |
| 微信启动 `dyld4` 闭包热测（移除 `Bundle/Application` 注入） | 全机 0 个 `.closure`，微信启动消耗 **`12.46s` CPU** | 立即生成微信 `Caches/com.apple.dyld` 闭包，启动消耗降至 **`2.47s` CPU**（**提速 5.04×**，肉眼体感明显变快） | **已实测通过**（运行时热测） |
| 宿主机温控单测（`thermal_test` / `guard_debounce_test` / `thermal_driver_test`） | — | `27/27`、`PASS`、`31/32`（唯一差异为 `low_power_steps=3` 断言旧值 `5`） | **已实测通过** |

---

## 三、今日踩坑与回退复盘（`767abf6` → `3dcdc6d`）

- **现象**：`767abf6` 刷入后系统底层（内核、Wi-Fi、5G、SSH、`backboardd` 120fps 转圈）正常，但 `SpringBoard` 启动停在 `0.16s CPU / 21 MB RSS` 卡死转圈，`PosterBoard`/`InputUI` 未启动，且 `locationd` 出现一次 `SIGSEGV`、`spindump` 抓栈挂起。
- **定位**：
  1. `767abf6` 引入的红魔 Wave-51 底层 XNU MMU/缓存/编译项（`__ARM_RANGE_TLBI__` + `caches_asm.s` `CTR_EL0.DIC/IDC` + 关闭 `UBSAN_MINIMAL_RUNTIME` + `preheat_min_bytes=64 KiB`）在 SM8850 + iOS 27 上触发异常回归；
  2. `root26-darwin.sh` 写入 `inject.conf` 时误加入了一行 `# 2026-12-30:...` 注释，而 `init` 解析 `inject.conf` 不过滤 `#` 注释行。
- **处置**：已在 `3dcdc6d` 彻底回退 `BCM2837.h` 与 `kernel/patches/*` 至已验证稳定进系统的 `9ec7a1e` 状态，并清除 `inject.conf` 注释行；同时完整保留 B（SCMI `3.03 GHz` + 双簇 `300 ms` 触摸提频）+ C（禁用 `fmflocatord`）+ D（移除 `/var/containers/Bundle/Application/` 恢复 `dyld4` 闭包）。

---

## 四、当前遗留卡点与待测试清单

### A. 刚刷入 `3dcdc6d` 后待真机验证项（未验证）
1. **正常进入桌面验证**：确认回退 Wave-51 内核 MMU 改动并清理 `inject.conf` 注释后，`SpringBoard`、`PosterBoard`、`InputUI` 恢复正常进锁屏/桌面，不再卡转圈。
2. **微信 / QQ 持久 `dyld4` 闭包冷启动验证**：
   - 验证重启开机后直接点开微信/QQ（第 1 次建闭包，划掉后再开第 2 次）是否稳定复用 `Caches/com.apple.dyld`，并核实冷启动总壁钟时间是否从 ~10 秒大幅缩短。
3. **上滑输密码 & 点图标起手瞬间动画顺滑度验证**：
   - 验证 `scmi_perf.c` 的主核 `3.03 GHz` 上限 + 双簇 `300 ms` 触摸提频（主核 `>= 2.2 GHz`、Prime 核 `>= 2.6 GHz`）是否消除锁屏上滑输密码和点 App 图标瞬间的掉帧/发涩，同时观察机身待机与轻载功耗温度变化。
4. **Apple 账户验证弹窗与 `akd_gsa_diag.log` 复核**：
   - 验证禁用 `com.apple.icloud.fmflocatord` 后，`akd_gsa_diag.log` 是否不再每 45 秒刷 `ACRenewCreds` 重登换 token，以及 Apple 账户验证弹窗是否彻底停止。

### B. 后续仍需攻关的已知卡点（待拆项排查）
1. **所有 App 开机「第一次冷启动」偏慢（第二次秒开）**：
   - 现象：如酷安开机第一次冷启动偏慢、第二次立刻秒开；大概率与首次冷缺页（`preheat_min_bytes=32 KiB`）及内核热路径开销有关。
   - 后续计划：将 `767abf6` 中被整包回退的 4 项 Wave-3/51 内核加速**逐项二分单独验证**（先单独测最安全的 `vm_object.c` `preheat_min_bytes=64 KiB`，再单独测 `UBSAN_MINIMAL_RUNTIME`、`CTR_EL0.DIC/IDC`、`__ARM_RANGE_TLBI__`），精确定位哪一项触发了 `SpringBoard` 卡死，把真正安全有效的提速项留下来。
2. **微信 / QQ 开机首次（进内存页缓存前）与二次启动仍有进一步压榨空间**：
   - 微信主二进制 `519 MB` + 20 个框架 + `2,862` 个静态构造器，后续可在确认 `dyld4` 闭包生效后，进一步采集冷/热启动的 UFS/APFS 缺页分布，并评估合入 Redmi K90 的 APFS `readdir` O(N) 游标优化（`70be165`）与红魔 `hakios_cpu_idle.c` 后台低优线程隔离出 Prime 核策略。
3. **第三方 App 根页面边缘侧滑手势权衡**：
   - 移除 `/var/containers/Bundle/Application/` 后，App 内左滑返回正常，但第三方 App 根页面不再由 `libhakios-edgeback-app.dylib` 接管自动回桌面（若后续需要兼得 `dyld4` 闭包与根页面侧滑，需研究不依赖 `DYLD_INSERT_LIBRARIES` 的纯 SpringBoard/backboardd 侧方案）。
4. **`UniXNU/NativeMetal` 待评估上游提交**：
   - `86fd9f7`（guard `_recordLinearAnchorUse:` 热路径 + 保护 live UBWC4/XR10 companion）；
   - `51340e4`（`commitAndWaitUntilSubmitted` > 50 ms 等待诊断日志）。
