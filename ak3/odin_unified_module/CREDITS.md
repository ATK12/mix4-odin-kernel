# CREDITS — Project Odin Unified

本模块整合了 Project Odin 自研的三大动态能力，静态资产（GPU 驱动、温控/ART/Wi-Fi/徕卡 LUT、内核调优）全部沉入 EROFS 与内核，模块本身零挂载。

## 上游 / 参考
- **Zygisk Next**（Dr-TSNG / 5ec1cff）—— Zygisk 模块 API 与加载语义（`zygisk.hpp`）。
- **KernelSU / ReSukiSU / SUSFS** —— 模块安装与 `post-fs-data` / `service` 生命周期。
- **Android Open Source Project** —— `power_supply` 属性语义、`thermal` 框架、`battery_charger`/`pmic_glink` 接口。
- **Qualcomm GKI** —— `qti_battery_charger_main_k8.ko`、`cpufreq`/`devfreq`、Adreno KGSL。
- **libbinder / HWUI / Skia** —— RenderNode 预热与 `SkiaGL`/`SkiaVK` 后端切换参考。

## Project Odin 自研
- `odin_cli`（`-nostdlib -static`，`_Static_assert` 线格式）与 5 域 OLED Bento WebUI。
- 三进程白名单 Zygisk 桥接（camera / home / systemui）。
- `odin_leica_postproc` + `odin_leica_batch.sh` + 灰世界 AWB 校准。
- Stage B 静态 Adreno 660 0805 用户态驱动栈与一次性着色器缓存自愈。
- Stage C-0 真旁路限充、DCIR CV 冻结、甜点底频、wakelock 硬白名单等。

## 许可
GPL-3.0-or-later（与内核补丁一致）；第三方组件遵循其原始许可。
