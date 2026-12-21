#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Project Odin — late_start service stage (Stage 3 Batch 1, #03 + #26 + #28)
#
# One-shot only.  There is no persistent loop anywhere in this file: it
# waits for sys.boot_completed with a hard iteration cap, applies the user
# config, performs the two runtime fixes, sleeps once for 30 s to confirm the
# boot was stable, then exits.
#
# Boot-loop protection (true two-strike threshold):
#   post-fs-data.sh increments /data/adb/odin_ctrl/boot_fail_cnt at the very
#   start of every boot, so this script observes 1 on boot 1, 2 on boot 2 and
#   3 on boot 3.  It only resets the counter to 0 after a 30 s stable run.
#
#     boot 1 -> CNT=1  : normal, apply config.conf
#     boot 2 -> CNT=2  : normal, apply config.conf   (first strike)
#     boot 3 -> CNT=3  : QUARANTINE config.conf -> config.conf.bad,
#                        force balanced profile 1   (second strike)
#
#   Requiring CNT >= 3 means two consecutive failed boots must actually happen
#   before the user config is quarantined -- a single unlucky boot never
#   throws the user's settings away.
#
# Hard rules:
#   - No while-true; the wait loop is bounded.
#   - Never writes to /sdcard or /data/local/tmp.
#   - Ends with an explicit `exit 0` on every path.

MODDIR=${0%/*}
CTL=/data/adb/odin_ctrl
BIN="$MODDIR/bin/odin_cli"
[ -x "$BIN" ] || BIN=/data/adb/modules/odin_unified/bin/odin_cli

umask 077
[ -d "$CTL" ] || mkdir -p "$CTL" 2>/dev/null
chmod 0700 "$CTL" 2>/dev/null

# ---- wait for boot_completed (bounded: 90 attempts, ~90 s) -----------
i=0
while [ "$i" -lt 90 ]; do
    [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] && break
    sleep 1
    i=$((i + 1))
done
[ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] || exit 0

# ---- Stage C.1: restore animation scales if rebooted in Apex mode -----
[ -x "$MODDIR/bin/odin_bench_apex.sh" ] && "$MODDIR/bin/odin_bench_apex.sh" boot-restore >/dev/null 2>&1 || true

# ---- boot-loop guard -------------------------------------------------
CNT=$(cat "$CTL/boot_fail_cnt" 2>/dev/null)
case "$CNT" in
    ''|*[!0-9]*) CNT=0 ;;
esac
[ "${#CNT}" -gt 3 ] && CNT=0

if [ "$CNT" -ge 3 ]; then
    # Two consecutive failed boots (boot 1 and boot 2 both failed): the user
    # config is the prime suspect.  Quarantine it so boot 4 cannot loop on
    # the same bad file, then fall back to the balanced profile.
    if [ -f "$CTL/config.conf" ]; then
        mv -f "$CTL/config.conf" "$CTL/config.conf.bad" 2>/dev/null
    fi
    [ -x "$BIN" ] && "$BIN" set-profile 1 >/dev/null 2>&1
    # Stage C.1: a quarantined config must also drop the HWUI Vulkan
    # renderer back to skiagl so the fallback path is a safe stock path.
    RPV=""
    for p in /data/adb/ksu/bin/resetprop /data/adb/magisk/resetprop /system/bin/resetprop; do
        if [ -x "$p" ]; then RPV="$p"; break; fi
    done
    [ -n "$RPV" ] || RPV=$(command -v resetprop 2>/dev/null)
    if [ -n "$RPV" ] && [ -x "$RPV" ]; then
        "$RPV" -n debug.hwui.renderer skiagl 2>/dev/null || \
        "$RPV" debug.hwui.renderer skiagl 2>/dev/null || true
    fi
elif [ -f "$CTL/config.conf" ]; then
    # Legacy config.conf may carry charge=1,<lim>,<watt> (a persisted manual
    # bypass).  Never restore bypass=1 across reboot: push bypass=0 first so
    # the phone can never boot into a stuck no-charge state.
    if [ -x "$BIN" ]; then
        LEGACY_CHG=$(sed -n 's/^[[:space:]]*charge[[:space:]]*=[[:space:]]*1[[:space:]]*,[[:space:]]*\([0-9][0-9]*\)[[:space:]]*,[[:space:]]*\([0-9][0-9]*\)[[:space:]]*$/\1 \2/p' "$CTL/config.conf" 2>/dev/null | tail -n 1)
        if [ -n "$LEGACY_CHG" ]; then
            set -- $LEGACY_CHG
            "$BIN" set-charge 0 "$1" "$2" >/dev/null 2>&1 || true
        fi
    fi
    [ -x "$BIN" ] && "$BIN" apply-conf "$CTL/config.conf" >/dev/null 2>&1

    # ---- #46: HWUI renderer (userspace-only knob) ---------------------
    # hwui_vk is skipped by apply-conf (odin_cli APPLY_SKIP) and read here.
    # Only a real (uncommented) hwui_vk=1 triggers a property write; absent
    # or 0 leaves the property untouched (zero dirty pages on stock config).
    HWUI_VK=$(sed -n 's/^[[:space:]]*hwui_vk[[:space:]]*=[[:space:]]*\([01]\)[[:space:]]*$/\1/p' \
              "$CTL/config.conf" 2>/dev/null | tail -n 1)
    if [ "$HWUI_VK" = "1" ]; then
        RPV=""
        for p in /data/adb/ksu/bin/resetprop /data/adb/magisk/resetprop /system/bin/resetprop; do
            if [ -x "$p" ]; then
                RPV="$p"
                break
            fi
        done
        [ -n "$RPV" ] || RPV=$(command -v resetprop 2>/dev/null)
        if [ -n "$RPV" ] && [ -x "$RPV" ]; then
            "$RPV" -n debug.hwui.renderer skiavk 2>/dev/null || \
            "$RPV" debug.hwui.renderer skiavk 2>/dev/null
        fi
    fi
fi

# ---- Stage C UX: profile-coupled animation scales --------------------
# Pure Android framework settings (same values app.js writes on set-profile).
# Reads config.conf profile= and applies one-shot at boot; no daemon.
PROF=$(sed -n 's/^[[:space:]]*profile[[:space:]]*=[[:space:]]*\([012]\)[[:space:]]*$/\1/p' "$CTL/config.conf" 2>/dev/null | tail -n 1)
[ -n "$PROF" ] || PROF=1
case "$PROF" in
    0) ANIM_SCALE=0.5 ;;
    1) ANIM_SCALE=0.75 ;;
    2) ANIM_SCALE=1.0 ;;
esac
SETBIN=/system/bin/settings
[ -x "$SETBIN" ] || SETBIN=$(command -v settings 2>/dev/null)
if [ -n "$SETBIN" ] && [ -x "$SETBIN" ]; then
    "$SETBIN" put global window_animation_scale "$ANIM_SCALE" >/dev/null 2>&1 || true
    "$SETBIN" put global transition_animation_scale "$ANIM_SCALE" >/dev/null 2>&1 || true
    "$SETBIN" put global animator_duration_scale "$ANIM_SCALE" >/dev/null 2>&1 || true
fi

# ---- Stage C.1: restore persisted battery calibration ------------------
# Runs AFTER apply-conf so an existing valid batt_cal.conf is the single
# authoritative (chem, fcc) source; apply-conf skips legacy battery_cal=0,0
# when this file is present.
if [ -f "$CTL/batt_cal.conf" ] && [ -x "$BIN" ]; then
    "$BIN" apply-cal "$CTL/batt_cal.conf" >/dev/null 2>&1 || true
fi

# ---- #28: lift the phantom-process ceiling ---------------------------
# Android 12+ caps "phantom" (empty) processes aggressively; MIUI 14 kills
# resident helpers we care about.  Raising the ceiling to INT_MAX is the
# documented device_config knob and needs a reboot to fully take effect.
# set_sync_disabled_for_tests stops GMS from re-syncing our value back.
DC=/system/bin/device_config
[ -x "$DC" ] || DC=$(command -v device_config 2>/dev/null)
if [ -n "$DC" ] && [ -x "$DC" ]; then
    "$DC" set_sync_disabled_for_tests persistent >/dev/null 2>&1 || true
    "$DC" put activity_manager max_phantom_processes 2147483647 >/dev/null 2>&1
    "$DC" put activity_manager_native_boot max_phantom_processes 2147483647 >/dev/null 2>&1

    # ---- Stage C UX: native freezer / compaction / cached-process cap ----
    # Android 13 native mechanisms only; no daemon and no polling loop.
    # services.jar CachedAppOptimizer reads:
    #   Settings.Global cached_apps_freezer = "enabled"
    #   activity_manager_native_boot: use_freezer, freeze_debounce_timeout
    #   activity_manager: use_compaction, compact_action_1/2,
    #                     compact_throttle_min/max_oom_adj
    # MIUI A13 compaction enum (COMPACT_ACTION_STRING {"","file","anon","all"}):
    # 0=none, 1=file, 2=anon, 3=all; value 4 maps to "" (ignored), so the
    # aggressive action_1 uses 3 (all) and action_2 keeps 2 (anon).
    "$DC" put activity_manager_native_boot use_freezer true >/dev/null 2>&1 || true
    "$DC" put activity_manager_native_boot freeze_debounce_timeout 10000 >/dev/null 2>&1 || true
    "$DC" put activity_manager use_compaction true >/dev/null 2>&1 || true
    "$DC" put activity_manager compact_action_1 3 >/dev/null 2>&1 || true
    "$DC" put activity_manager compact_action_2 2 >/dev/null 2>&1 || true
    "$DC" put activity_manager compact_throttle_min_oom_adj 900 >/dev/null 2>&1 || true
    "$DC" put activity_manager compact_throttle_max_oom_adj 999 >/dev/null 2>&1 || true
    "$DC" put activity_manager max_cached_processes 24 >/dev/null 2>&1 || true
fi
if [ -n "$SETBIN" ] && [ -x "$SETBIN" ]; then
    "$SETBIN" put global cached_apps_freezer enabled >/dev/null 2>&1 || true
fi

# ---- #26: force the extm property back to 0 if /data overrode it ------
# build.prop already says 0, but persist.* lives in /data/property and is
# replayed on every boot.  resetprop rewrites the live value.
if [ "$(getprop persist.miui.extm.enable 2>/dev/null)" = "1" ]; then
    RP=""
    for p in /data/adb/ksu/bin/resetprop /data/adb/magisk/resetprop /system/bin/resetprop; do
        if [ -x "$p" ]; then
            RP="$p"
            break
        fi
    done
    [ -n "$RP" ] || RP=$(command -v resetprop 2>/dev/null)
    if [ -n "$RP" ] && [ -x "$RP" ]; then
        "$RP" -p persist.miui.extm.enable 0 2>/dev/null || "$RP" persist.miui.extm.enable 0 2>/dev/null
    fi
fi

# ---- stability confirmation: one 30 s sleep, then clear the counter ---
sleep 30
if [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ]; then
    TMP="$CTL/.boot_fail_cnt.$$"
    if printf '0\n' > "$TMP" 2>/dev/null && chmod 0600 "$TMP" 2>/dev/null; then
        mv -f "$TMP" "$CTL/boot_fail_cnt" 2>/dev/null
    else
        rm -f "$TMP" 2>/dev/null
    fi
fi

# ---- optional one-shot Leica boot post-processing ---------------------
# Controlled by the Leica Studio "auto" switch (chkAuto in leica.html), stored
# as auto=1 in /data/adb/odin_leica/config.conf.  One incremental pass in the
# background; it exits by itself (no daemon, no loop).
LEICA_ON=""
LDCONF=/data/adb/odin_leica/config.conf
if [ -f "$LDCONF" ]; then
    LEICA_ON=$(sed -n 's/^auto=\([01]\)$/\1/p' "$LDCONF" 2>/dev/null | tail -n 1)
fi
if [ "$LEICA_ON" = "1" ]; then
    LB="$MODDIR/bin/odin_leica_batch.sh"
    if [ -x "$LB" ]; then
        mkdir -p /data/adb/odin_leica 2>/dev/null
        ( sh "$LB" run-all > /data/adb/odin_leica/boot.log 2>&1; \
          chmod 0600 /data/adb/odin_leica/boot.log 2>/dev/null ) &
    fi
fi

exit 0
