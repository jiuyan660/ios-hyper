# Fork Notice, Credits & Progress (`lakemonth/ios-hyper`)

本仓库是基于 [`melvincarroz/ios-hyper`](https://github.com/melvincarroz/ios-hyper) 的个人维护分支（Xiaomi 17 Pro Max / `popsicle` / SM8850），用于记录充电协议调试、系统崩溃修复以及配套 HyperOS Root 工具箱 APK 的持续迭代。

- **Fork 维护与 Android 工具箱署名**：**Miles**（[`lakemonth/ios-hyper`](https://github.com/lakemonth/ios-hyper)）
- **基线同步点**：上游 `melvincarroz/ios-hyper` (`main` @ `5de1690`)
- **最近更新日期**：2026-12-25

---

## 1. 开源借用声明与致谢名单（Attribution & Credits）

本项目的工作建立在以下开源仓库与贡献者的成果之上，特此致谢：

1. **[`chashaochang/nx789j-hackios`](https://github.com/chashaochang/nx789j-hackios)**
   - 参考了高通平台移植经验、电源/系统调优思路与相关生态适配方案。
2. **[`melvincarroz/ios-hyper`](https://github.com/melvincarroz/ios-hyper)**
   - 本仓库直接上游基线，提供 Xiaomi 17 Pro Max (`popsicle` / SM8850) 运行 iOS 27 的核心内核、驱动、构建系统与双系统切换基础框架。
3. **[`jiuyan660/ios-hyper`](https://github.com/jiuyan660/ios-hyper)**
   - 融合了 `main` 分支（`3be9755`、`0c1f247`）的移植与修复：Wi-Fi 160 MHz (`Peach*`)、SM8850 省电调度、双系统互切（`IOSHNEXTios`）、FFmpeg VP9/AV1 软解、音频插件、`RedwoodEdgeBack`、天气样式修复、相机重入保护及通话 UI 基础实现。

> **合规声明**
> - 本仓库**不包含** Apple IPSW、个人设备密钥、从手机提取的私有固件（`fw-camera/` 等）、`sm8850_adsp_*.h` 校准头文件、`ios-hyper.conf` 或签名私钥（`debug.keystore`）。
> - 本仓库代码改动仅限学习、研究与个人真机调试，所有借用代码与思路均归原作者及原项目所有，请遵守上游仓库原有许可证条款。

---

## 2. 当前可用进度（基于实机日志 `new7`–`new10`）

| 模块 | 状态 | 说明与实测数据 |
| :--- | :--- | :--- |
| **有线快充（`MDY-10-EX` USB-A 45W）** | ✅ 已实机验证 | 稳跑 **25.17–25.22 W**（`8468 mV × 2972 mA`, `type=4 sts=4 pd=10`），`new10` 中从插线到满速仅 `r=23 → r=25`，入电芯峰值电流 `3961 mA`，高电量段（`vbat≈4.385 V`）维持 `16.4–22.0 W`。 |
| **`QC 12V` 单次安全探测（`fastchg_qc12=1`）** | 🟡 已本地构建，待低电量实测 | 已编译进最新 `boot_b-avb.img`（带 `VUSB_OVP=14V` 安全余量与掉压自动回滚 `9V`）。`new10` 因 `H5` 时充电电流将电芯电压抬升至 `4311 mV`（> `4300 mV` 阈值）而未触发；待电量 40–60% 实测。 |
| **Type-C PD/PPS `2:1` 电荷泵 Stage A** | 🟡 已实现并编译，待实测 | 默认 `≤ 4.0 A`（`~36–40 W`，`BUS_OCP=4.5A`），待接入支持 PPS 的 Type-C 充电器测试。 |
| **无线充电 RX（`nu1671@34`）** | 🟡 遥测已验证，清中断待实测 | `new8`/`new9` 已抓到 ~5 W（`11 V × 0.45 A`）并在约 1 分钟后断开，排除过热原因，锁定 `INT_LO` (`0x20` bit 0) 未清中断。`wls_clr=1`（按 `nuvolta_1671_interrupt_work` 写序 `0x0000=0x68, 0x0001=0x02, 0x0002=0xff, 0x0003=0xff, 0x0060=0x04`）已编译进 `boot_b`，待放无线板抓 `wc=` 日志。 |
| **电量计校准（`bq27z561`）** | ✅ 已实机验证 | `new10`：iOS `83%, 4368 mV (充电中), 40.45°C, cyc=43` vs HyperOS `86%, 4312 mV, 40.0°C, cyc=43`，读数高度一致。 |
| **通话全屏 UI（`InCallService`）** | ✅ 已实机验证（崩溃修复） | 修复 `requestFullScreenSpringBoardPresentationWithCompletion:nil` 空指针崩溃；用户确认完整通话页面正常，日志中崩溃次数为 `0`。（灵动岛最小化/恢复待补测。） |
| **`ScreenTimeAgent` CPU 占用** | ✅ 已实机验证 | 默认禁用（可通过 `ENABLE_SCREENTIME=1` 开启），`cputop: 30 s` 从 `~29 s` 降至 `~2 s`（`new10` 为 `0` 条）。 |
| **`jiuyan660/ios-hyper` 融合项（Wi-Fi 160 MHz / 省电 / 双系统互切 / VP9·AV1 等）** | ✅ 已合并编译 | 随 `4aaae11` 合并，`new9`/`new10` 运行稳定，`gpu2-vk device lost = 0`。 |
| **Siri** | ❌ 当前不可用 | 本地 WSL 构建环境缺少 `external/anisette-deps` 静态库，回退至桩实现。 |
| **HyperOS Root 工具箱 APK** | ✅ `v2.3` 已验证 / 🟡 `v2.6` 待实测 | `v2.3` 已实机验证刷入 `boot_b`、切 iOS 27 与日志导出；`v2.6` 已完成本地编译与签名校验，待实机安装测试。 |

---

## 3. 2026-12-25 全部提交与改动清单

按时间从旧到新（基线 `5de1690` 之上）：

| Commit | 说明 |
| :--- | :--- |
| `b01f737` | 充电栈：保存 `QC 9V`、Type-C `2:1` PPS Stage A、`nu1671@34` 无线遥测与 PD 适配器身份探测 |
| `4aaae11` | 合并 `jiuyan660/ios-hyper` (`3be9755`, `0c1f247`)，保留本地充电栈与国区 Store 配置 |
| `a79c3ae` | 修复 `InCallService` 传 `nil` completion 崩溃；默认禁用高占用 `ScreenTimeAgent`；`QC 9V` 探测延后 1 轮（`!edge`）解开 `1734 mA` 限流墙（解锁 `25.2 W`） |
| `f1c85d9` | 新增 `nu1671` 中断清除序列（`wls_clr=1`）与受控单次 `QC 12V` 探测（`fastchg_qc12=1`） |
| `bc7d951` | 修复 XNU 内核 `soccp.c` 中 `strstr` 未声明问题（改为 `strnstr`） |
| `e84cd84` | `SwitchToIos` Android 工具箱升级至 **v2.0**（`boot_b` 安全刷写 + 8 分类日志查看器） |
| `1cb6d49` | **v2.1**：内置 `IOSHNEXTios` 切换引擎（脱离外部 `restart-to-ios.sh`）与 App 自诊断日志导出 |
| `7619c2b` | **v2.2**：改用块对齐 `dd bs=1M skip=8` 读取 `IOSHBOOT` 魔数 |
| `fe4785f` | **v2.3**：直接按十六进制校验 `IOSHBOOT`（`494f5348424f4f54`）并记录 `dd` 诊断信息（**实机可用**） |
| `ea5db8d` | **v2.4**：日志默认导出至 `/sdcard/Documents`；顶部 **Miles** 署名徽章；中/英双语自适应；按钮精简为「`从 Download 选`」与圆角/水波纹优化；顶部刷新旁新增日/夜主题切换；底部 GitHub 致谢卡片 |
| `84130d5` | **v2.5**：修复 `v2.4` 在 `setContentView()` 前调用 `getInsetsController()` 导致的启动闪退，并增加启动异常兜底堆栈页 |
| `34676aa` | **v2.6**：调整 APK 与 `FORK_NOTICE.md` 致谢名单 |
| *(本次)* | **v2.6**：恢复 `jiuyan660/ios-hyper` 至 APK 与 `FORK_NOTICE.md` 致谢名单（版本号保持 `v2.6`） |

---

## 4. 配套 APK 下载与校验

仓库内附带已签名的最新 APK：

- **路径**：`tools/ios-hyper/switch-os/android/releases/SwitchToIos-v2.6.apk`
- **版本**：`v2.6`（`versionCode=8`，`45,621 B`，APK Signature Scheme v3，`minSdk=31`，`targetSdk=34`）
- **SHA-256**：`0e8456792f4ab9b2abf0ff4afed5813e58c0803adbc36794b1a2b76fd44ab126`
- **校验文件**：`tools/ios-hyper/switch-os/android/releases/SHA256SUMS`

> **刷写安全提示**：工具箱仅在 `ro.boot.slot_suffix=_a` 且校验通过（`96 MiB`、`IOSHBOOT` 魔数、`SHA-256`）时才会备份并写入 `boot_b`，刷后自动全盘回读校验；`system27.apfs` 当前仅提供只读检查。

---

## 5. 排除在 Git 之外的本地文件

为避免泄露私钥、厂商固件或构建垃圾，以下本地内容已明确排除在提交之外：
- `tools/ios-hyper/switch-os/android/debug.keystore`（本地调试签名私钥）
- `tools/ios-hyper/switch-os/android/out/`（APK 构建中间产物）
- `fw-camera/`（相机固件相关本地目录）
- `kernel/overlay/bsd/kern/ubc_subr.c`、`kernel/overlay/bsd/sys/`（本地临时文件）

---

## 6. 后续待办

- [ ] 实机安装验证 `SwitchToIos-v2.6.apk`（双语、日/夜切换、文档导出、致谢跳转与无闪退）
- [ ] 低电量（40–60%）下实测 `MDY-10-EX` 的 `QC 12V` 探测日志
- [ ] 放置无线充电板抓 `wc=` 日志，验证 `nu1671` 清中断后是否不再 1 分钟断开
- [ ] 接入 Type-C PD/PPS 充电头实测 `2:1` 电荷泵 Stage A（目标 `36–40 W`）
- [ ] 补测通话时灵动岛最小化/点击返回行为
