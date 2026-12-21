# Mi MIX4 (odin) 定制内核 — MIUI 14 / 5.4.233 #151

适用于小米 MIX4（`odin` / SM8350，`lahaina`）MIUI 14 `V14.0.8.0.TKMCNXM`（Android 13）的开源内核改动层、配置与 AnyKernel3 构建脚本。

- 当前内核基线：`5.4.233-qgki-g9aeee7f5ec3e #151`（对应 Turn 529）
- 旧版 MIUI 12.5（`5.4.86` / `v50`）仍保留在 git tag `v50-full-ATK12`，`config/v50susfs_prod.cfg` 也继续留在仓库里备查。
- 署名：AK3 刷入界面署名 `atk12`（`by atk12`）。

> **先说清楚分发边界**：线刷一体官改包（`.tgz`）和本地整合的徕卡 5.0 移植相机只放本地发布，不传 GitHub。本仓库只放开源内核补丁/配置、编译脚本、AK3 开源骨架和 `odin_unified_module` 的纯开源源码与脚本，不含任何 `.png` LUT 素材、预编译 `.so`/`.apk`/`.img`、固件、私钥或第三方闭源二进制。

---

## 一、仓库结构

| 路径 | 说明 |
|---|---|
| `odin_patch/` | 相对 `5.4.233` 底座源树的 46 个覆盖式内核改动文件（含 `odin_ctrl` / `odin_tune`、调度、内存、UFS、GPU、显示、电池、触控等），不含 `verify/` 临时脚本或 `.patch`/备份文件 |
| `config/odin_5.4.233_151.cfg` | `#151` 实际使用的内核 `.config` |
| `config/vendor_abi_ref.tsv` | 外置厂商 `.ko` 依赖的 1296 组 `(crc, symbol)` ABI 基线，构建后自动校验 |
| `config/v50susfs_prod.cfg` | 旧版 MIUI 12.5（`v50-full-ATK12`）配置，仅作留档 |
| `local/builder_odin.sh` | 本地与 GitHub Actions 共用的编译与校验脚本（LLVM/clang-11 + `msm_reboot_cmd_hook` + `Module.symvers` CRC 校验） |
| `tools/pack_ak3.py` | 组装 `5.4.233 #151` AnyKernel3 刷机包（默认跳过源码目录与二进制/图片；可选 `--module-zip`） |
| `tools/pack_boot.py` | 把新 `Image` 打进底包 `boot.img`（兼容 header v0–v3；注意不自动重签 AVB） |
| `ak3/` | AnyKernel3 骨架（`anykernel.sh`、`META-INF/`、`tools/`），以及仅含开源文件的 `odin_unified_module/`（剔除清单见 `ak3/odin_unified_module/README_SOURCE.md`） |
| `.github/workflows/build.yml` | GitHub Actions 编译工作流（默认指向 tag `v5.4.233-151-ATK12`） |

---

## 二、相对 `5.4.86`（MIUI 12.5）的核心改动

底层的 `KernelSU / BakaSU`（Manual Hook）与 `SUSFS v1.5.5` 保持原样未改，以下是 `5.4.233 #151` 自己的改动层：

### 1. 电池、Si-C 容量学习与真旁路
- 通过 `qti_battery_charger` 的 `restrict_chg=1` + `restrict_cur=0` 实现停充但保留 VBUS→VSYS 供电的真旁路，不碰 `input_suspend`；支持充电上限 `3%` 迟滞、高温 Fail-Closed（有线 `43°C` / 无线 `42°C` / 无线 Si-C `41°C`）与 CV 尾段动态退坡。
- 软件库仑积分（`CURRENT_NOW` + `ktime_get_boottime_ns()` 含休眠时钟）配合 2S 双电芯三套化学曲线 UVP 软关机重映射；容量学习充电期间临时持有轻量 `batt_learn` wakeup source，拔线/完成/非学习立即释放，避免息屏丢积分。
- 后台 `odin_chg_work_fn` 仅在开启学习或后台限充需求时激活，通过 `power_supply_set_property()` 钳制被温控改写的 `CONSTANT_CHARGE_CURRENT`（不在 `kworker` 内做 `filp_open`）。
- 新增只读诊断命令 `ODIN_CMD_GET_BATT_DIAG (0x0C)`，可在 WebUI 直接看到学习状态、起点、累计 mAh 和尾流持续时间。

### 2. 温控、调度与跑分
- SM8350 三档甜点频点表（省电 `1.80 / 2.00 / 2.27 GHz`、均衡 `1.80 / 2.34 / 2.69 GHz`、性能 `1.80 / 2.42 / 2.995 GHz`），配合 `uclamp.min`（`top-app` 省电 `8%` / 均衡 `18%` / 性能 `25%`）与 CPU7 准入调整，走 race-to-sleep 思路避免轻中载锁死小核反而更卡。
- `panel0-backlight` 联动 `lpm-levels.c`：亮屏压制深睡唤醒延迟（省电 `<=120us`，均衡/性能/Apex `<=43us`），灭屏放开深睡；`WALT` / `schedutil` / `core_ctl` 与 `bw_hwmon` 总线迟滞同步调优。
- `ODIN_CMD_SET_APEX (0x0B)` 把临时跑分模式（Apex）收进内核，退出一键还原，不常驻改 `/sys` 的 shell 守护。
- `CONFIG_ODIN_RELEASE_QUIET=y` 短路高频 `ipc_logging` 写入路径；按实机 DTB 裁剪了 `SHIMA` / `YUPIK` / `Lontium` 等不用的平台驱动，但保留 `QCOM_RTB*`、`FTRACE`（关 `FUNCTION_TRACER`）以及 VINTF Level 5 必需项以守住外置 `.ko` ABI。

### 3. 后台、ZRAM 与墓碑
- 内核态硬锁 ZRAM 算法为 `lz4` 并封死 writeback，`page-cluster=0`、`stat_interval=30`、`vfs_cache_pressure=50`、`watermark_scale_factor=30`。
- `mm/rmap.c`、`mm/vmscan.c`、`mm/compaction.c` 减少前台同步规整抖动并保护可执行页；`fs/f2fs/gc.c` 仅在空闲时拉长 GC 周期（不影响 `GC_URGENT`）。
- 脱壳零 `/sys` 节点的 Wakelock 过滤（精确名称匹配，保留充电/基带/USB 等 6 类必留源白名单）。
- 模块启动脚本配合 Android 13 原生 `cached_apps_freezer`、`use_compaction` 与 `max_cached_processes=24`（无常驻轮询杀后台进程）。

### 4. 显示、GPU 与流畅性
- `dsi_panel` / `mi_dsi_panel` 亮屏 120Hz 护航（放行 AOD / `LP1` / `LP2` 与省电档）和 CUP 区域户外 HBM 保护。
- `kgsl_pwrctrl` / `kgsl_pool` 调整空闲与唤醒策略；`binder.c` 给前台关键同步事务临时借用更高优先级；`xiaomi_touch.c` 加固 ioctl 判空与越界校验；`aw8697.c` 拦截非前台流氓振动。
- 配套 ROM 层修复了 SurfaceFlinger 属性冲突（如 `latch_unsignaled`、`disable_client_composition_cache` 与实验 layer caching 冲突），改善掉模糊与部分视频应用闪屏现象。

### 5. `OdinControl` 私有接口与零挂载模块
- 所有控制与遥测收口到 `kernel/reboot.c` → `msm_reboot_cmd_hook()`（`ODIN_CTRL_MAGIC = 0x4F44494E`），不新增 `/sys`、`/proc`、`/dev` 或 `debugfs` 节点，也不新增 `EXPORT_SYMBOL*`。
- `odin_unified_module` 取代了旧版 `odin_tools` / `sleep_saver_rf` / `gpu0805_dual` 三个模块，不含 `system/`/`vendor/`/`product/` 挂载目录；带两击防调崩熔断（连续两次未稳定启动自动隔离 `config.conf` 并回退均衡档）。
- `odin_cli` 为纯 C `-nostdlib -static` 无依赖二进制，WebUI 为纯离线原生 HTML/CSS/JS。

### 6. 近期关键修复（Turn 527 / 527B / 528 / 529，截至 `#151`）
- **调度与并发（527/527B）**：移除调度热路径上的 `cgroup_name()`（规避 `kernfs_rename_lock` 死锁风险），改为非热路径缓存 `css->id` 做 O(1) 无锁比较；封堵 `SET_CLAMPS` 越权改动 `BIT(6)` Apex 标志，补上 `odin_apex_op_lock` / `odin_apex_aff_lock` 锁序保护；IRQ 亲和备份去重并剔除不可迁移的 `rcuc*`（仅留 `rcuo*`）。
- **电池与充电（528/529）**：重写 `trend_full` 判满逻辑（仅学习态生效、要求 2S 高压末端 + 低尾流持续 >=60s，修掉充到一半误判 100%）；修复 `short_span` 卡死 `mode=2 / FCC=0` 和 `fcc_begin` 清空旧 FCC；补齐锁内 `ktime_get_boottime_ns()` 防回拨、拔线放电双算重置和 `counter` 回跳清零；修复高温开旁路反转报错与 `67W` 限流漏进不限流分支；修正 `GET_STATUS` 中 `odin_charge_sync()` 读序滞后、`service.sh` 的 `apply-cal` 与 `apply-conf` 顺序倒挂、以及 WebUI `autoBypassBtn` 闭包 bug（`bypass` 也改为仅会话态，不跨重启锁死拒充）。
- **体验与诊断（529）**：重标定省电/均衡频点与 `uclamp` 并允许省电档 `top-app` 上 CPU7；新增 `ODIN_CMD_GET_BATT_DIAG (0x0C)` 与 `batt_learn` 门控防息屏丢积分；`post-fs-data.sh` 补齐 `bin/*` 四个文件的 `0755` 权限；调整三档动画缩放联动与原生墓碑/后台压缩参数。

注：若与其他第三方模块同时使用遇到 `keymaster` 等问题，请先做单模块排查排除已知冲突。

---

## 三、Release 资源说明（tag：`v5.4.233-151-ATK12`）

本版 Release 采用与旧版 `v50-full-ATK12` 相同的目录与附件组织方式：

- `odin-base-src-5.4.233-151.tar.zst`（213 MiB，`sha256: 3b9b777799cae5406ad0a68ff5b020ce2769fb7752bbfc6a4c2e16e6f217a197`）— 完整可编译 `5.4.233` 内核源树快照（已排除 `out/`、缓存与本地备份，保留 `KernelSU/.git` 以满足 `Kbuild` 检查）
- `Project_Odin_Kernel_MIX4_5.4.233_AK3_OSS.zip`（20 MiB，`sha256: cb254ecf1aab2fbd7750026272a3133fbcdad380c7ce394cb71411cf13913908`）— 公开版 AnyKernel3 刷机包（含 `#151` `Image` 与去除了专有 `etc/leica_lut/*.png` 的 `odin_unified_module.zip`，刷入署名 `atk12`）
- `odin-clang.tar.zst`（237 MiB）— 直接复用旧版 Release `v50-full-ATK12` 中的 clang 11.0.2 工具链包，不重复上传
- `cur_boot.img`（可选）— 原厂 MIUI 14 `boot.img`（header v3），存在时工作流会顺带打包 `boot.img`
- `odin_unified_module.zip`（可选）— 本地打好的完整统一模块包；不上传时工作流只打纯内核 AK3 包

---

## 四、本地编译与校验

```bash
# 方式一：用本地已有 5.4.233 源树（例如 WSL 构建树）
bash local/builder_odin.sh \
  --tree /path/to/micode-233c \
  --clang /path/to/clang1102 \
  --jobs "$(nproc)" \
  --out ./out-artifacts

# 方式二：从 Release 拉取源包与工具链
bash local/builder_odin.sh \
  --fetch-pack https://github.com/ATK12/mix4-odin-kernel/releases/download/v5.4.233-151-ATK12/odin-base-src-5.4.233-151.tar.zst \
  --clang-pack https://github.com/ATK12/mix4-odin-kernel/releases/download/v50-full-ATK12/odin-clang.tar.zst \
  --jobs "$(nproc)" \
  --out ./out-artifacts
```

脚本会用 `LLVM=1 CC=clang-11 HOSTCC=gcc CLANG_TRIPLE=aarch64-linux-gnu- CROSS_COMPILE=aarch64-linux-gnu-` 编译 `Image` 和 `modules`（加 `--skip-modules` 可跳过模块步骤），并自动做四项检查：
1. `out/.config` 里 `CONFIG_ODIN_CTRL=y` 且 `CONFIG_SHADOW_CALL_STACK=y`
2. `vmlinux` 反汇编中存在 `msm_reboot_cmd_hook`
3. `Module.symvers` 的 `module_layout` 为 `0x770130fe`，且 `vmlinux` 中所有 `__crc_*` 与 `Module.symvers` 一致
4. 若存在 `config/vendor_abi_ref.tsv`，校验全部 1296 组外置 `.ko` ABI 引用未漂移

### 打包 AK3 或 `boot.img`

```bash
# 纯内核 AK3 包
python3 tools/pack_ak3.py out-artifacts/Image ak3 out-artifacts/Project_Odin_Kernel_MIX4_5.4.233_AK3.zip

# 如需附带本地打好的 odin_unified_module.zip
python3 tools/pack_ak3.py out-artifacts/Image ak3 out-artifacts/Project_Odin_Kernel_MIX4_5.4.233_AK3.zip \
  --module-zip /path/to/odin_unified_module.zip

# 替换原厂 boot.img 内核段（注意：不包含 AVB hash footer 重签）
python3 tools/pack_boot.py out-artifacts/Image cur_boot.img out-artifacts/boot.img
```

### 更新底座源包快照

```bash
tar --exclude=./out --exclude='*.bak*' -I "zstd -T0 -19" \
  -cf odin-base-src-5.4.233-151.tar.zst -C <源树目录> .
```

---

## 五、AK3 刷入与回滚

1. **完整安装顺序**（配套本地官改包时）：第一步先线刷官改 `.tgz` 包（严禁回锁 BL）→ 开机装好 KernelSU 与 Zygisk Next → 第二步在 TWRP / OrangeFox 或支持 AnyKernel3 的环境下刷入 `Project_Odin_Kernel_MIX4_5.4.233_AK3_OSS.zip`（或本地完整版 AK3）。脚本只校验 `odin`、改写当前槽位 `boot`，并优先调用 `ksud` / `magisk` 自动安装内置 `odin_unified_module.zip`；加密 recovery 未挂载 `/data/adb` 时，开机后在管理器手动补装即可。
2. **仅升级内核 / 模块**：已有官改底包时跳过第一步，直接刷 AK3 即可。
3. **回滚**：刷回对应版本的原厂 `boot.img`（MIUI 14 `V14.0.8.0.TKMCNXM`），并在管理器里移除 `odin_unified`。

---

## 六、相机与官改包说明

- **本地官改线刷包**已集成徕卡 5.0 移植相机与配套静态资源（仅本地发布，不传 GitHub）。
- 如果只刷本仓库构建的单内核到原厂 MIUI 14，不影响内核本身功能，但不会包含官改包里的移植相机、温控平滑配置和 ROM 静态层改动。

---

## 七、鸣谢

- **@AMPKOP**：整理 Adreno `V@0805.0.1` 驱动栈（酷安原帖：https://www.coolapk.com/feed/73494924?s=MDQzMGY3ODAxYTBjODljZzZhOWNkNTFhega1661 ）
- **内核 / Root / 刷写底座**：KernelSU（`tiann/KernelSU`）、BakaSU（`Baka-SU/BakaSU`）、SUSFS（`simonpunk/susfs4ksu`，`v1.5.5`）、AnyKernel3（`osm0sis/AnyKernel3`）
- **设备与内核参考**：`Inkypen79/kernel_xiaomi_odin`、Boeffla Wakelock Blocker（`andip71/boeffla_wl_blocker`）
- **模块 / Zygisk / 策略参考**：Zygisk Next（`Dr-TSNG` / `5ec1cff` / LSPosed）、`topjohnwu/zygisk-module-sample`（`zygisk.hpp`，CC0-1.0）、ACC（`VR-25/acc`）、`barsikus007/ksu-webui-module-template`、`UAD-ng`（`@0x192` & contributors），以及 `kino516/HyperPower`、`mhmithu/Smart-Bypass-Charging`、`Eynnzerr/TelemetryCleaner`、`mi-thermal-crypt`、`ReChronoRain/HyperCeiler`（均仅作思路参考，未复制第三方源码）

---

## 八、开源许可与免责声明

- 内核代码与 `odin_patch/` 遵循 **GPL-2.0-only**。
- `ak3/odin_unified_module/` 内的自研脚本、CLI、WebUI 与后处理源码遵循 **GPL-3.0-or-later**（第三方组件如 AnyKernel3、KernelSU/BakaSU、SUSFS、Zygisk API 遵循各自原始许可）。
- 本仓库不包含任何小米专有固件、线刷包、`*.img`、`*.apk`、专有 `*.so`、`etc/leica_lut/*.png`、签名私钥或测试日志（`ak3/tools/` 仅保留上游 AnyKernel3 通用静态工具）。
- Fork 后如需用自己的 Release 跑云端编译，修改 `.github/workflows/build.yml` 顶部的 `REPO`、`BASE_TAG`、`SRC_PACK` 即可。

Author / Maintainer: `atk12`
