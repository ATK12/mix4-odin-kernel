# `odin_unified_module` 开源文件说明

本目录仅收录 `odin_unified_module`（`v1.1.0-stageC-apex`）的开源源码、脚本和 WebUI 前端文件，保持与 GitHub 仓库的开源边界一致。

## 已收录

- `CREDITS.md`、`module.prop`
- `customize.sh`、`post-fs-data.sh`、`service.sh`
- `bin/odin_bench_apex.sh`、`bin/odin_leica_batch.sh`（纯 shell 脚本，零 `/sys`/`/proc`/`/dev` 直写）
- `src/odin_cli.c`（完全自包含、无 `#include` 的 `-nostdlib -static` 控制 CLI 源码）
- `src/odin_leica_postproc.c`（自包含离线后处理引擎源码）
- `src/odin_17u_bridge.cpp`、`src/zygisk.hpp`（CC0-1.0）、`src/bridge_dex_data.h`、`src/gen_bridge_dex.py`（Zygisk 三进程桥接源码与 DEX 生成脚本）
- `webroot/index.html`、`webroot/style.css`、`webroot/app.js`

## 已剔除（不入 Git）

- `etc/leica_lut/*.png`（25 张 512×512 LUT PNG，非开源素材，未确认分发授权前不提交）
- `bin/odin_cli`（预编译 ARM64 静态 ELF，请由 `src/odin_cli.c` 自行编译）
- `bin/odin_leica_postproc`（预编译 ARM64 静态 ELF，请由 `src/odin_leica_postproc.c` 自行编译）
- `zygisk/arm64-v8a.so`（预编译 ARM64 `.so`，可用本目录 `src/odin_17u_bridge.cpp` + `src/zygisk.hpp` + `src/gen_bridge_dex.py` 配合 Android NDK r23 自行编译）

## 本地编译示例

```bash
# odin_cli（ARM64 freestanding 静态 ELF，零 libc 依赖）
clang --target=aarch64-linux-gnu -O2 -nostdlib -static -Wall -Wextra -Werror \
  -fuse-ld=lld -o bin/odin_cli src/odin_cli.c

# odin_leica_postproc（ARM64 freestanding 静态 ELF）
clang --target=aarch64-linux-gnu -DAARCH64_FREESTANDING=1 -O2 -nostdlib -static \
  -fuse-ld=lld -o bin/odin_leica_postproc src/odin_leica_postproc.c
```

注意：`tools/pack_ak3.py` 默认跳过本目录，不会把源码文件打进刷机包；如需把成品模块一并打包进 AK3，请传入 `--module-zip <odin_unified_module.zip>`。
