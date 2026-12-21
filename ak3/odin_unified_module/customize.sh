#!/system/bin/sh
# Project Odin Unified — customize.sh (install-time, lossless migration)
#
# HARD RULE: only touch Project Odin's OWN previously-split modules.
# Third-party modules (oh_my_keymint, hma_oss_zygisk, YHGames, YH_YC,
# fgetpriority, zygisksu, sys_cfg, ...) are NEVER read, moved or removed.
set -u

ODIN_CTRL=/data/adb/odin_ctrl
mkdir -p "$ODIN_CTRL" 2>/dev/null
chmod 0700 "$ODIN_CTRL" 2>/dev/null
chown 0:0 "$ODIN_CTRL" 2>/dev/null

# 1) Mark our own legacy split modules for removal (idempotent, never third-party).
for old in odin_ctrl odin_17u_bridge odin_leica; do
    if [ -d "/data/adb/modules/$old" ]; then
        touch "/data/adb/modules/$old/remove" 2>/dev/null
        echo "odin-unified: marked legacy '$old' for removal"
    fi
done

# 3) Migrate Leica AWB calibration if the old Leica module had one.
for src in /data/adb/odin_leica/awb_cal.conf /data/adb/odin_ctrl/awb_cal.conf; do
    if [ -f "$src" ] && [ ! -f "$ODIN_CTRL/awb_cal.conf" ]; then
        cp -f "$src" "$ODIN_CTRL/awb_cal.conf" 2>/dev/null && \
            chmod 0600 "$ODIN_CTRL/awb_cal.conf" 2>/dev/null && \
            echo "odin-unified: migrated AWB calibration from $src"
    fi
done

# 4) Restore executable bits (some installers drop them).
MODDIR=${0%/*}
for b in odin_cli odin_leica_postproc odin_leica_batch.sh odin_bench_apex.sh; do
    [ -f "$MODDIR/bin/$b" ] && chmod 0755 "$MODDIR/bin/$b" 2>/dev/null
done
[ -f "$MODDIR/post-fs-data.sh" ] && chmod 0755 "$MODDIR/post-fs-data.sh" 2>/dev/null
[ -f "$MODDIR/service.sh" ] && chmod 0755 "$MODDIR/service.sh" 2>/dev/null

exit 0
