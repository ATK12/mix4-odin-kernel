#!/usr/bin/env python3
# pack_ak3.py - assemble the 5.4.233 #151 AnyKernel3 flashable zip (no proprietary assets)
#
# Usage:
#   python3 tools/pack_ak3.py <Image> <staging_ak3_dir> <out.zip> [--module-zip <odin_unified_module.zip>]
#
# Notes:
#   - Strictly excludes ak3/odin_unified_module/ (source-only tree in git),
#     plus any stray images/binaries/keys/logs.
#   - When --module-zip is passed, it is placed at module/odin_unified_module.zip
#     to match anykernel.sh.
import argparse
import os
import stat
import sys
import zipfile

EXCLUDE_TOP_DIRS = {"odin_unified_module", "__pycache__", ".git"}
EXCLUDE_EXTS = {".png", ".jpg", ".jpeg", ".webp", ".so", ".apk", ".pem", ".key", ".log", ".orig", ".rej", ".pyc"}
EXEC_RELPATHS = {
    "anykernel.sh",
    "META-INF/com/google/android/update-binary",
    "tools/ak3-core.sh",
    "tools/busybox",
    "tools/fec",
    "tools/httools_static",
    "tools/lptools_static",
    "tools/magiskboot",
    "tools/magiskpolicy",
    "tools/snapshotupdater_static",
}
PLACEHOLDERS = (
    "modules/system/lib/modules/placeholder",
    "patch/placeholder",
    "ramdisk/placeholder",
)


def write_bytes(zf, arcname, data, mode=0o644):
    zi = zipfile.ZipInfo(arcname)
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.external_attr = (stat.S_IFREG | mode) << 16
    zf.writestr(zi, data)


def write_file(zf, src_path, arcname, mode=None):
    if mode is None:
        st = os.stat(src_path)
        mode = 0o755 if (arcname in EXEC_RELPATHS or (st.st_mode & 0o111)) else 0o644
    zi = zipfile.ZipInfo.from_file(src_path, arcname)
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.external_attr = (stat.S_IFREG | mode) << 16
    with open(src_path, "rb") as f:
        zf.writestr(zi, f.read())


def main():
    parser = argparse.ArgumentParser(description="Assemble MIX4 (odin) 5.4.233 #151 AnyKernel3 zip")
    parser.add_argument("image", help="Path to compiled arm64 Image")
    parser.add_argument("ak3_dir", help="Path to AK3 skeleton directory (e.g. ak3)")
    parser.add_argument("out_zip", help="Output zip path")
    parser.add_argument("--module-zip", default="", help="Optional path to prebuilt odin_unified_module.zip")
    args = parser.parse_args()

    if not os.path.isfile(args.image):
        sys.exit(f"error: Image not found: {args.image}")
    if not os.path.isdir(args.ak3_dir):
        sys.exit(f"error: AK3 dir not found: {args.ak3_dir}")
    if args.module_zip and not os.path.isfile(args.module_zip):
        sys.exit(f"error: module zip not found: {args.module_zip}")

    out_dir = os.path.dirname(os.path.abspath(args.out_zip))
    os.makedirs(out_dir, exist_ok=True)
    if os.path.exists(args.out_zip):
        os.remove(args.out_zip)

    seen = set()
    with zipfile.ZipFile(args.out_zip, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for root, dirs, files in os.walk(args.ak3_dir):
            rel_root = os.path.relpath(root, args.ak3_dir).replace("\\", "/")
            if rel_root == ".":
                dirs[:] = sorted(d for d in dirs if d not in EXCLUDE_TOP_DIRS)
            else:
                dirs[:] = sorted(d for d in dirs if d not in {"__pycache__", ".git"})
            for fname in sorted(files):
                ext = os.path.splitext(fname)[1].lower()
                if ext in EXCLUDE_EXTS or fname == "keybox.xml":
                    continue
                full = os.path.join(root, fname)
                arc = os.path.relpath(full, args.ak3_dir).replace("\\", "/")
                write_file(zf, full, arc)
                seen.add(arc)

        for ph in PLACEHOLDERS:
            if ph not in seen:
                write_bytes(zf, ph, b"", mode=0o644)

        write_file(zf, args.image, "Image", mode=0o644)

        if args.module_zip:
            write_file(zf, args.module_zip, "module/odin_unified_module.zip", mode=0o644)

    print("ak3 zip done:", args.out_zip, os.path.getsize(args.out_zip), "bytes")


if __name__ == "__main__":
    main()
