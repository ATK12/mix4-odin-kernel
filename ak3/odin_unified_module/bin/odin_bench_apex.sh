#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Project Odin — benchmark Apex shell helper (boot-restore only)
#
# Apex kernel / hardware tuning now lives behind the ODIN_CTRL private
# supercall (odin_cli set-apex 0|1).  This script contains no kernel node
# access of any kind.  Its only optional job is restoring Android framework
# animation scales after a reboot that interrupted Apex, using the Android
# `settings` service (a framework operation, not a kernel interface).
#
# Usage:
#   boot-restore   Replay saved animation scales from apex_saved.env and
#                  clear the stale Apex marker.

CTL=/data/adb/odin_ctrl
SAVED="$CTL/apex_saved.env"
SAVED_TMP="$CTL/apex_saved.env.tmp"
ACTIVE="$CTL/apex_active"

json_out() {
    printf '{"ok":%s,"active":%s,"step":"%s"}\n' "$1" "$2" "$3"
}

cmd_boot_restore() {
    if [ ! -f "$SAVED" ]; then
        rm -f "$ACTIVE" || true
        json_out true 0 "clean"
        return 0
    fi
    while IFS='|' read -r _kind _k _v || [ -n "$_kind" ]; do
        [ "$_kind" = "S" ] || continue
        case "$_k" in
            window_animation_scale|transition_animation_scale|animator_duration_scale)
                case "$_v" in
                    ''|*[!0-9.]*) continue ;;
                esac
                settings put global "$_k" "$_v" || true
                ;;
        esac
    done < "$SAVED"
    rm -f "$SAVED" "$SAVED_TMP" "$ACTIVE" || true
    json_out true 0 "boot_restored"
    return 0
}

case "${1:-}" in
    boot-restore)
        cmd_boot_restore
        exit $?
        ;;
    *)
        exit 0
        ;;
esac
