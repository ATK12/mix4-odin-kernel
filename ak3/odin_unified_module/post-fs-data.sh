#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Project Odin — post-fs-data stage (Stage 3 Batch 1, #04)
#
# Responsibilities, in order, and nothing else:
#   1. Create /data/adb/odin_ctrl with 0700 root:root and bump a boot counter.
#   2. One-shot GPU shader-cache self-heal: purge /data/vendor/gpu and
#      /data/misc/gpu only when the live Adreno GLES driver digest changed.
#      Runs here because the vendor init shell domain has no /data write
#      permission (proven against vendor_sepolicy.cil); this root module hook
#      is the only AVC-free place for it.  Never a daemon, never a poll.
#   3. Detect whether the running ROM already carries the Stage-2 overlay.
#      If it does, do nothing at all (zero writes, zero resetprop calls).
#      If it does not, apply a minimal resetprop fallback so the power/thermal
#      profile still behaves.  Either way we exit immediately after.
#
# Hard rules:
#   - No while-true, no polling, no background worker.
#   - Never writes to /sdcard or /data/local/tmp.
#   - Ends with an explicit `exit 0` on every path.

MODDIR=${0%/*}
CTL=/data/adb/odin_ctrl

# Some module installers extract the zip without the executable bit; the CLI is
# invoked directly by the WebUI (ksu.exec) and by service.sh, so restore it
# here (this runs before any early exit below).
chmod 0755 "$MODDIR/bin/odin_cli" 2>/dev/null
chmod 0755 "$MODDIR/bin/odin_bench_apex.sh" 2>/dev/null
chmod 0755 "$MODDIR/bin/odin_leica_batch.sh" 2>/dev/null
chmod 0755 "$MODDIR/bin/odin_leica_postproc" 2>/dev/null

umask 077

# ---- 1. state dir + boot counter -------------------------------------
# The counter is the "how many boots since the last known-good boot" marker.
# It is bumped here, at the earliest possible point, so that even a boot that
# dies before `service.sh` runs is still counted:
#
#   boot 1 -> 0 -> 1
#   boot 2 -> 1 -> 2      (if boot 1 never reset it, boot 1 failed)
#   boot 3 -> 2 -> 3      -> service.sh sees 3 and quarantines config.conf
#
# service.sh resets it back to 0 only after a 30 s stable run, which is what
# makes the count a *consecutive* failure count rather than a boot tally.
[ -d "$CTL" ] || mkdir -p "$CTL" 2>/dev/null
chmod 0700 "$CTL" 2>/dev/null
chown 0:0 "$CTL" 2>/dev/null

[ -f "$CTL/boot_fail_cnt" ] || printf '0\n' > "$CTL/boot_fail_cnt" 2>/dev/null
chmod 0600 "$CTL/boot_fail_cnt" 2>/dev/null

CNT=$(cat "$CTL/boot_fail_cnt" 2>/dev/null)
case "$CNT" in
    ''|*[!0-9]*) CNT=0 ;;
esac
# Clamp: anything above 999 (or >3 digits) is nonsense (or a corrupted file) --
# restart from 0 instead of overflowing sh arithmetic or skewing >= 3 checks.
[ "${#CNT}" -gt 3 ] && CNT=0
[ "$CNT" -gt 999 ] && CNT=0
CNT=$((CNT + 1))

TMP="$CTL/.boot_fail_cnt.$$"
if printf '%s\n' "$CNT" > "$TMP" 2>/dev/null && chmod 0600 "$TMP" 2>/dev/null; then
    mv -f "$TMP" "$CTL/boot_fail_cnt" 2>/dev/null
else
    rm -f "$TMP" 2>/dev/null
fi

# ---- 1b. one-shot GPU shader-cache self-heal --------------------------
# Trigger: digest of the live Adreno GLES driver changed (Stage B statically
# replaced the 17 vendor GPU libraries in EROFS).  Purge targets are
# corroborated from the driver string tables, not guessed: libgsl.so and
# libGLESv2_adreno.so reference /data/vendor/gpu/ (glslfs.txt, glslvs.txt,
# perfCounterDump.txt, resolve_log.txt, scdevdump.txt) and /data/misc/gpu/
# (EGL_ANDROID_blob_cache).  Identical digest => zero writes, zero purge.
# The fingerprint is persisted ONLY after every purge target succeeded.
gpu_cache_selfheal() {
    GPU_LIB=/vendor/lib64/egl/libGLESv2_adreno.so
    GPU_FP="$CTL/gpu_driver_fp"
    GPU_LOCK="$CTL/.gpu_fp.lock"

    [ -f "$GPU_LIB" ] || return 0

    if command -v sha256sum >/dev/null 2>&1; then
        NEW=$(sha256sum "$GPU_LIB" | cut -d' ' -f1)
    elif command -v busybox >/dev/null 2>&1; then
        NEW=$(busybox sha256sum "$GPU_LIB" | cut -d' ' -f1)
    else
        echo "odin: gpu: no sha256sum implementation, fingerprint check skipped" >&2
        return 0
    fi
    [ -n "$NEW" ] || { echo "odin: gpu: empty digest for $GPU_LIB" >&2; return 0; }

    OLD=$(cat "$GPU_FP" 2>/dev/null)
    [ "$NEW" = "$OLD" ] && return 0

    # mkdir lock + pid liveness gives stale-lock recovery without flock(1).
    if ! mkdir "$GPU_LOCK" 2>/dev/null; then
        LP=$(cat "$GPU_LOCK/pid" 2>/dev/null)
        if [ -n "$LP" ] && kill -0 "$LP" 2>/dev/null; then
            echo "odin: gpu: cache lock held by live pid $LP, skipping this boot" >&2
            return 0
        fi
        rm -rf "$GPU_LOCK"
        if ! mkdir "$GPU_LOCK" 2>/dev/null; then
            echo "odin: gpu: cannot acquire cache lock" >&2
            return 0
        fi
    fi
    printf '%s\n' "$$" > "$GPU_LOCK/pid" 2>/dev/null
    trap 'rm -rf "$CTL/.gpu_fp.lock"' EXIT INT TERM

    PURGE_OK=1
    for d in /data/vendor/gpu /data/misc/gpu; do
        [ -d "$d" ] || continue
        for e in "$d"/* "$d"/.[!.]* "$d"/..?*; do
            [ -e "$e" ] || [ -L "$e" ] || continue
            if ! rm -rf "$e"; then
                echo "odin: gpu: failed to purge $e" >&2
                PURGE_OK=0
            fi
        done
    done

    # Android 13 libEGL mirrors the EGL blob cache per app under code_cache
    # (HWUI/Skia pipelines).  A user-mode driver swap must invalidate those or
    # the first frame after the swap can reuse a binary blob from the old
    # compiler.  Globbed per user (0..999) and per app; unmatched globs stay
    # literal and are filtered by the -e/-L test.
    for f in /data/user/*/*/code_cache/com.android.opengl.shaders_cache* \
             /data/user/*/*/code_cache/com.android.skia.shaders_cache* \
             /data/user_de/*/*/code_cache/com.android.opengl.shaders_cache* \
             /data/user_de/*/*/code_cache/com.android.skia.shaders_cache*; do
        [ -e "$f" ] || [ -L "$f" ] || continue
        if ! rm -rf "$f"; then
            echo "odin: gpu: failed to purge $f" >&2
            PURGE_OK=0
        fi
    done

    # Stage C.1: purge can drop SELinux labels on the GPU data dirs; make
    # sure the driver can still reach them after the cache wipe.
    if command -v restorecon >/dev/null 2>&1; then
        restorecon -R /data/vendor/gpu /data/misc/gpu 2>/dev/null || true
    fi

    if [ "$PURGE_OK" -eq 1 ]; then
        TMPF="$CTL/.gpu_driver_fp.$$"
        if printf '%s\n' "$NEW" > "$TMPF" && mv -f "$TMPF" "$GPU_FP"; then
            :
        else
            rm -f "$TMPF"
            echo "odin: gpu: failed to persist driver fingerprint" >&2
        fi
    else
        echo "odin: gpu: purge incomplete; fingerprint left unchanged" >&2
    fi

    rm -rf "$GPU_LOCK"
    trap - EXIT INT TERM
}

gpu_cache_selfheal

# ---- 1c. one-shot thermal config stale-overlay self-heal ---------------
# /data/vendor/thermal/config holds mi_thermald's persistently decrypted
# copies of the /vendor/etc/thermal-*.conf set and takes priority over
# /vendor/etc.  A stale copy (e.g. left over from a previous ROM/tweak)
# silently overrides a freshly patched vendor config, which showed up on
# target device as leftover 39C/41C/42C SS-CPU gates and the 15C GPU lock.
# Once per driver fingerprint change: drop those cached copies so the
# patched /vendor/etc config is re-decrypted on first use.  Idempotent,
# zero daemon, never removes the directory itself (keeps its SELinux label).
thermal_cache_selfheal() {
    THERM_SRC=/vendor/etc/thermal-normal.conf
    THERM_FP="$CTL/thermal_fp"
    THERM_LOCK="$CTL/.thermal_fp.lock"

    [ -f "$THERM_SRC" ] || return 0

    if command -v sha256sum >/dev/null 2>&1; then
        NEW=$(sha256sum "$THERM_SRC" | cut -d' ' -f1)
    elif command -v busybox >/dev/null 2>&1; then
        NEW=$(busybox sha256sum "$THERM_SRC" | cut -d' ' -f1)
    else
        return 0
    fi
    [ -n "$NEW" ] || return 0

    OLD=$(cat "$THERM_FP" 2>/dev/null)
    [ "$NEW" = "$OLD" ] && return 0

    if ! mkdir "$THERM_LOCK" 2>/dev/null; then
        LP=$(cat "$THERM_LOCK/pid" 2>/dev/null)
        if [ -n "$LP" ] && kill -0 "$LP" 2>/dev/null; then
            return 0
        fi
        rm -rf "$THERM_LOCK"
        mkdir "$THERM_LOCK" 2>/dev/null || return 0
    fi
    printf '%s
' "$$" > "$THERM_LOCK/pid" 2>/dev/null
    trap 'rm -rf "$CTL/.thermal_fp.lock"' EXIT INT TERM

    THERM_OK=1
    for f in /data/vendor/thermal/config/thermal-*.conf              /data/vendor/thermal/decrypt.txt; do
        [ -e "$f" ] || continue
        rm -f "$f" 2>/dev/null || THERM_OK=0
    done
    # Directory itself is kept (its SELinux context is what mi_thermald
    # expects); only the cached files are dropped.
    if command -v restorecon >/dev/null 2>&1; then
        restorecon -R /data/vendor/thermal/config 2>/dev/null || true
    fi

    if [ "$THERM_OK" -eq 1 ]; then
        TMPF="$CTL/.thermal_fp.$$"
        if printf '%s
' "$NEW" > "$TMPF" && mv -f "$TMPF" "$THERM_FP"; then
            :
        else
            rm -f "$TMPF" 2>/dev/null
        fi
    fi

    rm -rf "$THERM_LOCK"
    trap - EXIT INT TERM
}

thermal_cache_selfheal

# ---- 2. dual-environment split ---------------------------------------
# Stage-2 overlay fingerprint: ro.lmk.kill_timeout_ms == 100 (Batch 2 #24)
# and ro.vendor.fps.switch.thermal == false (Batch 1 #06).  Both are
# read-only build.prop values, so they are stable for the whole boot.
LMK=$(getprop ro.lmk.kill_timeout_ms 2>/dev/null)
THR=$(getprop ro.vendor.fps.switch.thermal 2>/dev/null)

if [ "$LMK" = "100" ] && [ "$THR" = "false" ]; then
    # Official-mod ROM: the super partition already carries every tweak.
    # Touching resetprop here would only create dirty pages for nothing.
    exit 0
fi

# Stock ROM (or a partial overlay): apply the minimal fallback set.
RP=""
for p in /data/adb/ksu/bin/resetprop /data/adb/magisk/resetprop /system/bin/resetprop; do
    if [ -x "$p" ]; then
        RP="$p"
        break
    fi
done
[ -n "$RP" ] || RP=$(command -v resetprop 2>/dev/null)

if [ -n "$RP" ] && [ -x "$RP" ]; then
    "$RP" ro.lmk.kill_timeout_ms 100 2>/dev/null
    "$RP" ro.vendor.fps.switch.thermal false 2>/dev/null
    "$RP" -p persist.vendor.dfps.level 60 2>/dev/null || "$RP" persist.vendor.dfps.level 60 2>/dev/null
    "$RP" -p persist.miui.extm.enable 0 2>/dev/null || "$RP" persist.miui.extm.enable 0 2>/dev/null
fi

exit 0
