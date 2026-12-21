#!/usr/bin/env bash
# =====================================================================
# MIX4 (odin) 5.4.233 #151 kernel builder - local / GitHub Actions shared
# Usage:
#   bash local/builder_odin.sh --tree <kernel-src-dir>
#   bash local/builder_odin.sh --fetch-pack <src-pack-url> [--clang-pack <clang-url>]
#   optional: --cfg <path> --clang <dir> --ccache <dir> --jobs N --out <dir>
#             --skip-modules
# Output: <out>/Image (and <out>/Module.symvers unless --skip-modules)
# =====================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$SCRIPT_DIR"

TREE=""
FETCH_PACK=""
CLANG_DIR=""
CLANG_PACK=""
CCACHE_DIR=""
JOBS="$(nproc 2>/dev/null || echo 4)"
OUT_DIR="$PWD/out-artifacts"
CFG="$SCRIPT_DIR/config/odin_5.4.233_151.cfg"
ABI_REF="$SCRIPT_DIR/config/vendor_abi_ref.tsv"
PATCH_DIR="$SCRIPT_DIR/odin_patch"
WORK="$PWD/work"
SKIP_MODULES=0
EXPECT_MODULE_LAYOUT="0x770130fe"

while [ $# -gt 0 ]; do
  case "$1" in
    --tree) TREE="$2"; shift 2;;
    --fetch-pack) FETCH_PACK="$2"; shift 2;;
    --cfg) CFG="$2"; shift 2;;
    --clang) CLANG_DIR="$2"; shift 2;;
    --clang-pack) CLANG_PACK="$2"; shift 2;;
    --ccache) CCACHE_DIR="$2"; shift 2;;
    --jobs) JOBS="$2"; shift 2;;
    --out) OUT_DIR="$2"; shift 2;;
    --skip-modules) SKIP_MODULES=1; shift 1;;
    *) echo "unknown arg: $1" >&2; exit 1;;
  esac
done

[ -f "$CFG" ] || { echo "error: config not found: $CFG" >&2; exit 1; }
[ -d "$PATCH_DIR" ] || { echo "error: patch dir not found: $PATCH_DIR" >&2; exit 1; }

# ---- source tree ----
if [ -n "$FETCH_PACK" ]; then
  echo ">>> fetch src pack: $FETCH_PACK"
  mkdir -p "$WORK"
  curl -L --retry 3 -o "$WORK/src.tar.zst" "$FETCH_PACK"
  echo ">>> unpack src ..."
  mkdir -p "$WORK/src"
  tar -I zstd -xf "$WORK/src.tar.zst" -C "$WORK/src"
  TREE="$WORK/src"
elif [ -n "$TREE" ]; then
  [ -d "$TREE/kernel" ] || { echo "error: $TREE has no kernel/" >&2; exit 1; }
else
  echo "error: need --tree or --fetch-pack" >&2; exit 1
fi
echo ">>> tree: $TREE"
echo ">>> cfg : $CFG"

# ---- toolchain ----
if [ -z "$CLANG_DIR" ]; then
  CLANG_DIR="$WORK/clang1102"
  if [ ! -x "$CLANG_DIR/bin/clang-11" ] && [ ! -x "$CLANG_DIR/bin/clang" ]; then
    if [ -z "$CLANG_PACK" ]; then
      echo "error: no clang found; pass --clang <dir> or --clang-pack <url>" >&2
      exit 1
    fi
    echo ">>> fetch clang pack: $CLANG_PACK"
    mkdir -p "$WORK"
    curl -L --retry 3 -o "$WORK/clang.tar.zst" "$CLANG_PACK"
    tar -I zstd -xf "$WORK/clang.tar.zst" -C "$WORK"
  fi
fi
export PATH="$CLANG_DIR/bin:$CLANG_DIR:$PATH"
export LD_LIBRARY_PATH="$CLANG_DIR/lib:$CLANG_DIR/lib64:$CLANG_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# ---- ccache (wrapper symlinks) ----
if [ -n "$CCACHE_DIR" ]; then
  export CCACHE_DIR="$CCACHE_DIR"
  export CCACHE_COMPRESS=1
  mkdir -p "$CCACHE_DIR"
  CCBIN="$WORK/ccache-bin"
  mkdir -p "$CCBIN"
  CACHE_EXE="$(command -v ccache || true)"
  if [ -n "$CACHE_EXE" ]; then
    ln -sf "$CACHE_EXE" "$CCBIN/clang-11"
    ln -sf "$CACHE_EXE" "$CCBIN/clang"
    export PATH="$CCBIN:$PATH"
    echo ">>> ccache wrapper: $CCBIN ($CACHE_EXE)"
  else
    echo ">>> warning: ccache not found, building without cache"
  fi
fi

# ---- apply odin overlay (idempotent) ----
echo ">>> apply odin_patch ..."
( cd "$PATCH_DIR" && find . -type d ) | while IFS= read -r d; do
  [ -z "$d" ] && continue
  t="$TREE/$d"
  if [ -L "$t" ]; then
    echo "  unlink symlink $t"
    rm -f "$t"
  fi
done
cp -a "$PATCH_DIR/." "$TREE/"

for req in drivers/misc/odin_ctrl.c drivers/misc/odin_tune.c include/linux/odin_ctrl.h include/linux/odin_tune.h kernel/reboot.c; do
  [ -f "$TREE/$req" ] || { echo "error: missing patched file $req" >&2; exit 1; }
done
grep -q "msm_reboot_cmd_hook" "$TREE/drivers/misc/odin_ctrl.c" \
  && grep -q "msm_reboot_cmd_hook" "$TREE/kernel/reboot.c" \
  || { echo "error: msm_reboot_cmd_hook missing after applying odin_patch" >&2; exit 1; }

# ---- config + build ----
echo ">>> config ..."
mkdir -p "$TREE/out"
cp "$CFG" "$TREE/out/.config"
cd "$TREE"
MAKE_FLAGS="ARCH=arm64 O=out LLVM=1 CC=clang-11 HOSTCC=gcc CLANG_TRIPLE=aarch64-linux-gnu- CROSS_COMPILE=aarch64-linux-gnu-"
echo ">>> olddefconfig ..."
# shellcheck disable=SC2086
make $MAKE_FLAGS olddefconfig < /dev/null

# ---- pre-build config assertions ----
grep -qx "CONFIG_ODIN_CTRL=y" "$TREE/out/.config" \
  || { echo "error: CONFIG_ODIN_CTRL=y missing after olddefconfig" >&2; exit 1; }
grep -qx "CONFIG_SHADOW_CALL_STACK=y" "$TREE/out/.config" \
  || { echo "error: CONFIG_SHADOW_CALL_STACK=y missing after olddefconfig" >&2; exit 1; }

echo ">>> build Image (jobs=$JOBS) ..."
# shellcheck disable=SC2086
make $MAKE_FLAGS -j"$JOBS" Image

if [ "$SKIP_MODULES" -eq 0 ]; then
  echo ">>> build modules (jobs=$JOBS) ..."
  # shellcheck disable=SC2086
  make $MAKE_FLAGS -j"$JOBS" modules
fi

# ---- post-build verification ----
VMLINUX="$TREE/out/vmlinux"
SYMVERS="$TREE/out/Module.symvers"
[ -f "$VMLINUX" ] || { echo "error: vmlinux not found at $VMLINUX" >&2; exit 1; }

OBJDUMP="$(command -v llvm-objdump || command -v aarch64-linux-gnu-objdump || true)"
NM="$(command -v llvm-nm || command -v aarch64-linux-gnu-nm || true)"
[ -n "$OBJDUMP" ] || { echo "error: need llvm-objdump or aarch64-linux-gnu-objdump" >&2; exit 1; }
[ -n "$NM" ] || { echo "error: need llvm-nm or aarch64-linux-gnu-nm" >&2; exit 1; }

echo ">>> verify msm_reboot_cmd_hook in vmlinux disassembly ..."
HOOK_INFO="$("$NM" -S "$VMLINUX" | awk '$NF=="msm_reboot_cmd_hook"{print $1, $2}' | head -n 1 || true)"
# If nm returned empty (e.g. non-GNU format), fall back cleanly to Python/nm
if [ -z "$HOOK_INFO" ]; then
  HOOK_INFO="$(python3 - "$NM" "$VMLINUX" <<'PY'
import subprocess, sys
out = subprocess.check_output([sys.argv[1], "-S", sys.argv[2]], text=True, errors="replace")
for line in out.splitlines():
    toks = line.split()
    if toks and toks[-1] == "msm_reboot_cmd_hook":
        addr = toks[0]
        size = toks[1] if len(toks) >= 4 else "0"
        print(addr, size)
        break
PY
)"
fi
[ -n "$HOOK_INFO" ] || { echo "error: msm_reboot_cmd_hook symbol missing from vmlinux" >&2; exit 1; }
HOOK_ADDR="0x$(echo "$HOOK_INFO" | awk '{print $1}')"
HOOK_SIZE_HEX="$(echo "$HOOK_INFO" | awk '{print $2}')"
if [ -n "$HOOK_SIZE_HEX" ] && [ "$HOOK_SIZE_HEX" != "0" ] && [ "$HOOK_SIZE_HEX" != "0000000000000000" ]; then
  HOOK_STOP="$(python3 -c "print(hex(int('$HOOK_ADDR', 16) + min(int('$HOOK_SIZE_HEX', 16), 64)))")"
  HOOK_DISASM="$("$OBJDUMP" -d --start-address="$HOOK_ADDR" --stop-address="$HOOK_STOP" "$VMLINUX")"
else
  HOOK_DISASM="$("$OBJDUMP" -d "$VMLINUX" | grep -m1 -A3 '<msm_reboot_cmd_hook>:' || true)"
fi
case "$HOOK_DISASM" in
  *msm_reboot_cmd_hook*) : ;;
  *) echo "error: msm_reboot_cmd_hook not found in vmlinux disassembly" >&2; exit 1 ;;
esac
echo "    OK: msm_reboot_cmd_hook @ $HOOK_ADDR"

echo ">>> verify Module.symvers CRCs ..."
[ -f "$SYMVERS" ] || { echo "error: Module.symvers not found at $SYMVERS" >&2; exit 1; }
ML_LINE="$(awk -F'\t' '$2=="module_layout"{print $1; exit}' "$SYMVERS")"
if [ "$ML_LINE" != "$EXPECT_MODULE_LAYOUT" ]; then
  echo "error: module_layout CRC mismatch (got '${ML_LINE:-MISSING}', expected '$EXPECT_MODULE_LAYOUT')" >&2
  exit 1
fi
echo "    OK: module_layout = $ML_LINE"

python3 - "$SYMVERS" "$NM" "$VMLINUX" "$ABI_REF" "$SKIP_MODULES" <<'PY'
import os, subprocess, sys

symvers_path, nm_bin, vmlinux_path, abi_ref_path, skip_modules = sys.argv[1:6]
skip_modules = (skip_modules == "1")

symvers = {}
with open(symvers_path, "r", encoding="utf-8", errors="replace") as f:
    for line in f:
        parts = line.rstrip("\n").split("\t")
        if len(parts) >= 2:
            symvers[parts[1]] = parts[0].lower()

nm_out = subprocess.check_output([nm_bin, vmlinux_path], text=True, errors="replace")
vmlinux_crc = {}
for line in nm_out.splitlines():
    toks = line.split()
    if len(toks) == 3 and toks[2].startswith("__crc_"):
        name = toks[2][6:]
        vmlinux_crc[name] = "0x" + toks[0][-8:].lower()

mismatch = []
missing = []
for name, crc in vmlinux_crc.items():
    if name not in symvers:
        missing.append(name)
    elif symvers[name] != crc:
        mismatch.append((name, symvers[name], crc))

if mismatch or missing:
    print(f"error: vmlinux __crc_* vs Module.symvers mismatch={len(mismatch)} missing={len(missing)}", file=sys.stderr)
    for item in mismatch[:10]:
        print("  MISMATCH:", item, file=sys.stderr)
    for item in missing[:10]:
        print("  MISSING :", item, file=sys.stderr)
    sys.exit(1)
print(f"    OK: vmlinux __crc_* == Module.symvers ({len(vmlinux_crc)}/{len(vmlinux_crc)}, 0 mismatch)")

if abi_ref_path and os.path.isfile(abi_ref_path):
    if skip_modules:
        ref_total = 0
        ref_drift = []
        ref_in_vmlinux = 0
        with open(abi_ref_path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.rstrip("\n")
                if not line:
                    continue
                crc, name = line.split("\t", 1)
                ref_total += 1
                if name in vmlinux_crc:
                    ref_in_vmlinux += 1
                    if symvers.get(name) != crc.lower():
                        ref_drift.append((crc, name, symvers.get(name)))
        if ref_drift:
            print(f"error: vendor ABI vmlinux subset drifted: {len(ref_drift)}/{ref_in_vmlinux}", file=sys.stderr)
            for item in ref_drift[:15]:
                print("  ABI:", item, file=sys.stderr)
            sys.exit(1)
        print(f"    OK: vendor ABI vmlinux subset {ref_in_vmlinux}/{ref_in_vmlinux} preserved (--skip-modules; total ref={ref_total})")
    else:
        ref_total = 0
        ref_missing = []
        with open(abi_ref_path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.rstrip("\n")
                if not line:
                    continue
                crc, name = line.split("\t", 1)
                ref_total += 1
                if symvers.get(name) != crc.lower():
                    ref_missing.append((crc, name, symvers.get(name)))
        if ref_missing:
            print(f"error: vendor ABI ref missing/drifted: {len(ref_missing)}/{ref_total}", file=sys.stderr)
            for item in ref_missing[:15]:
                print("  ABI:", item, file=sys.stderr)
            sys.exit(1)
        print(f"    OK: vendor ABI ref {ref_total}/{ref_total} preserved")
PY

# ---- output ----
mkdir -p "$OUT_DIR"
cp -v "$TREE/out/arch/arm64/boot/Image" "$OUT_DIR/Image"
if [ -f "$SYMVERS" ]; then
  cp -f "$SYMVERS" "$OUT_DIR/Module.symvers"
fi
echo "=========================================="
echo "done: $OUT_DIR/Image"
sha256sum "$OUT_DIR/Image"
echo "=========================================="
