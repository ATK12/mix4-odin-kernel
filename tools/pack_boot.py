#!/usr/bin/env python3
# pack_boot.py - pack a new Image into a stock boot.img (supports header v0-v3, e.g. MIX4 MIUI 14 v3)
#
# Usage: python3 tools/pack_boot.py <Image> <base_boot.img> <out.img>
#
# Note: This replaces only the kernel payload while keeping header + ramdisk and
# padding to the base partition size.  It does NOT regenerate an AVB hash footer;
# when building a verified fastboot boot.img, re-sign with avbtool using the
# stock com.android.build.boot.* properties.  For AK3 flashing, anykernel.sh
# patches boot in-place.
import hashlib
import struct
import sys


def align(x, page_size):
    return ((x + page_size - 1) // page_size) * page_size


def main():
    if len(sys.argv) != 4:
        sys.exit("usage: pack_boot.py <Image> <base_boot.img> <out.img>")

    img_path, base_path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
    with open(base_path, "rb") as f:
        data = f.read()
    with open(img_path, "rb") as f:
        img = f.read()

    if data[:8] != b"ANDROID!":
        sys.exit("error: base_boot.img is not an ANDROID! boot image")

    ksz, rsz = struct.unpack("<II", data[8:16])
    hdr_ver = struct.unpack("<I", data[40:44])[0]
    if hdr_ver >= 3:
        page_size = 4096
        hsz = struct.unpack("<I", data[0x14:0x18])[0]
    else:
        page_size = struct.unpack("<I", data[36:40])[0] or 4096
        hsz = page_size

    r_start = align(page_size + ksz, page_size)
    ramdisk = data[r_start:r_start + rsz]

    hdr = bytearray(data[:min(hsz, page_size)])
    struct.pack_into("<II", hdr, 8, len(img), len(ramdisk))

    out = bytearray(hdr)
    out.extend(bytes(page_size - len(hdr)))
    out.extend(img)
    out.extend(bytes(align(len(img), page_size) - len(img)))
    out.extend(ramdisk)
    out.extend(bytes(align(len(ramdisk), page_size) - len(ramdisk)))

    if len(out) < len(data):
        out.extend(bytes(len(data) - len(out)))

    with open(out_path, "wb") as f:
        f.write(out)

    print(f"written: {out_path} ({len(out)} bytes, header v{hdr_ver}, page={page_size})")
    print("img sha256:", hashlib.sha256(img).hexdigest())


if __name__ == "__main__":
    main()
