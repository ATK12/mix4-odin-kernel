#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Project Odin Leica Studio — on-demand CLI & WebUI backend (zero daemon).

MODDIR=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BIN="$MODDIR/bin/odin_leica_postproc"
LUTDIR="$MODDIR/etc/leica_lut"
CONF_DIR=/data/adb/odin_leica
CONF="$CONF_DIR/config.conf"
SRC_DIR=/sdcard/DCIM/Camera
DST_DIR=/sdcard/DCIM/LeicaPost

# Default settings (Red Line 6 neutral AWB by default)
STYLE=leica_classic
MOMENT=1
BLACK=0
TEMP=0
TINT=0
AWB=0
QUALITY=94
AUTO=1
AWBCAL=0
AWBR=0
AWBG=0
AWBB=0
AWBN=20

lut_for() {
    case "$1" in
        leica_classic)      echo "170_LeicaClassic.png" ;;
        leica_vivid)        echo "129_LeicaVivid.png" ;;
        leica_natural)      echo "130_LeicaNatural.png" ;;
        leica_chrome)       echo "169_LeicaChrome.png" ;;
        leica_contemporary) echo "171_LeicaContemporary.png" ;;
        leica_eternal)      echo "172_LeicaEternal.png" ;;
        leica_brass)        echo "173_LeicaBrass.png" ;;
        leica_teal)         echo "174_LeicaTeal.png" ;;
        leica_imodela)      echo "175_LeicaIModelA.png" ;;
        bw_true)            echo "131_MonochromeTrue.png" ;;
        bw_hc)              echo "132_MonochromeHighContrast.png" ;;
        bw_brown)           echo "133_MonochromeBrown.png" ;;
        bw_blue)            echo "134_MonochromeBlue.png" ;;
        film_fr500)         echo "141_FR500.png" ;;
        film_fe250)         echo "142_FE250.png" ;;
        film_kc64)          echo "153_KC64.png" ;;
        film_v250)          echo "154_V250.png" ;;
        film_h400)          echo "155_H400.png" ;;
        film_kp160)         echo "161_KP160.png" ;;
        film_kg200)         echo "163_KG200.png" ;;
        film_fc400)         echo "164_FC400.png" ;;
        film_c50d)          echo "165_C50D.png" ;;
        film_f50)           echo "166_F50.png" ;;
        film_cc)            echo "167_CC.png" ;;
        film_nc)            echo "168_NC.png" ;;
        *) echo "" ;;
    esac
}

is_uint() {
    case "$1" in
        ''|*[!0-9]*) return 1 ;;
        *) return 0 ;;
    esac
}

is_sint() {
    case "$1" in
        -[0-9]*)
            is_uint "${1#-}" ;;
        +[0-9]*)
            is_uint "${1#+}" ;;
        *)
            is_uint "$1" ;;
    esac
}

strip_leading_zeros() {
    v="$1"
    neg=""
    case "$v" in
        -*) neg="-"; v="${v#-}" ;;
        +*) v="${v#+}" ;;
    esac
    while [ "${v#0}" != "$v" ] && [ -n "${v#0}" ]; do
        v="${v#0}"
    done
    [ "$v" = "0" ] && neg=""
    echo "${neg}${v}"
}

clamp_int() {
    val=$(strip_leading_zeros "$1")
    lo="$2"; hi="$3"
    [ "$val" -lt "$lo" ] 2>/dev/null && val="$lo"
    [ "$val" -gt "$hi" ] 2>/dev/null && val="$hi"
    echo "$val"
}

json_esc() {
    printf '%s' "$1" | tr '\r\n\t' '   ' | sed 's/\\/\\\\/g; s/"/\\"/g'
}

load_conf() {
    [ -f "$CONF" ] || return 0
    _cr=$(printf '\r')
    while IFS='=' read -r k v; do
        v=${v%"$_cr"}
        case "$k" in
            style)  [ -n "$(lut_for "$v")" ] && STYLE="$v" ;;
            moment) [ "$v" = "0" ] || [ "$v" = "1" ] && MOMENT="$v" ;;
            black)  [ "$v" = "0" ] || [ "$v" = "1" ] && BLACK="$v" ;;
            temp)   is_sint "$v" && TEMP=$(clamp_int "$v" -50 50) ;;
            tint)   is_sint "$v" && TINT=$(clamp_int "$v" -50 50) ;;
            awb)    is_uint "$v" && AWB=$(clamp_int "$v" 0 100) ;;
            quality) is_uint "$v" && QUALITY=$(clamp_int "$v" 70 100) ;;
            auto)   [ "$v" = "0" ] || [ "$v" = "1" ] && AUTO="$v" ;;
            awbcal) [ "$v" = "0" ] || [ "$v" = "1" ] && AWBCAL="$v" ;;
            awbr)   is_sint "$v" && AWBR=$(clamp_int "$v" -50 50) ;;
            awbg)   is_sint "$v" && AWBG=$(clamp_int "$v" -50 50) ;;
            awbb)   is_sint "$v" && AWBB=$(clamp_int "$v" -50 50) ;;
            awbn)   is_uint "$v" && AWBN=$(clamp_int "$v" 1 50) ;;
        esac
    done < "$CONF"
}

write_conf() {
    mkdir -p "$CONF_DIR" || return 1
    chmod 0700 "$CONF_DIR" 2>/dev/null
    tmp="$CONF.tmp.$$"
    {
        echo "style=$STYLE"
        echo "moment=$MOMENT"
        echo "black=$BLACK"
        echo "temp=$TEMP"
        echo "tint=$TINT"
        echo "awb=$AWB"
        echo "quality=$QUALITY"
        echo "auto=$AUTO"
        echo "awbcal=$AWBCAL"
        echo "awbr=$AWBR"
        echo "awbg=$AWBG"
        echo "awbb=$AWBB"
        echo "awbn=$AWBN"
    } > "$tmp" || { rm -f "$tmp"; return 1; }
    chmod 0600 "$tmp" 2>/dev/null
    mv -f "$tmp" "$CONF" || { rm -f "$tmp"; return 1; }
    return 0
}

awb_to_float() {
    a=$(clamp_int "$1" 0 100)
    if [ "$a" -ge 100 ]; then
        echo "1.00"
    elif [ "$a" -le 0 ]; then
        echo "0.00"
    elif [ "$a" -lt 10 ]; then
        echo "0.0${a}"
    else
        echo "0.${a}"
    fi
}

gain_str() {
    v=$((100 + $1))
    [ "$v" -lt 0 ] && v=0
    printf '%d.%02d' $((v / 100)) $((v % 100))
}

cmd_list() {
    echo "leica_classic leica_vivid leica_natural leica_chrome leica_contemporary leica_eternal leica_brass leica_teal leica_imodela bw_true bw_hc bw_brown bw_blue film_fr500 film_fe250 film_kc64 film_v250 film_h400 film_kp160 film_kg200 film_fc400 film_c50d film_f50 film_cc film_nc"
}

cmd_status() {
    load_conf
    lut_cnt=0
    if [ -d "$LUTDIR" ]; then
        for _p in "$LUTDIR"/*.png; do
            [ -f "$_p" ] && lut_cnt=$((lut_cnt + 1))
        done
    fi
    cam_cnt=0
    newest=""
    if [ -d "$SRC_DIR" ]; then
        set -f
        old_ifs="$IFS"
        IFS='
'
        for name in $(cd "$SRC_DIR" && ls -1t 2>/dev/null); do
            case "$name" in
                *.jpg|*.jpeg|*.JPG|*.JPEG)
                    if [ -f "$SRC_DIR/$name" ]; then
                        cam_cnt=$((cam_cnt + 1))
                        [ -z "$newest" ] && newest="$name"
                    fi
                    ;;
            esac
        done
        IFS="$old_ifs"
        set +f
    fi
    out_cnt=0
    if [ -d "$DST_DIR" ]; then
        for _p in "$DST_DIR"/*.jpg "$DST_DIR"/*.jpeg "$DST_DIR"/*.JPG "$DST_DIR"/*.JPEG; do
            [ -f "$_p" ] && out_cnt=$((out_cnt + 1))
        done
    fi
    ver="unknown"
    [ -x "$BIN" ] && ver=$("$BIN" -V 2>/dev/null | head -n 1)
    printf '{"ok":true,"ver":"%s","luts":%d,"style":"%s","moment":%d,"black":%d,"temp":%d,"tint":%d,"awb":%d,"cam_cnt":%d,"out_cnt":%d,"newest":"%s","auto":%d,"awbcal":%d,"awbr":%d,"awbg":%d,"awbb":%d,"awbn":%d}\n' \
        "$(json_esc "$ver")" "$lut_cnt" "$STYLE" "$MOMENT" "$BLACK" "$TEMP" "$TINT" "$AWB" "$cam_cnt" "$out_cnt" "$(json_esc "$newest")" "$AUTO" "$AWBCAL" "$AWBR" "$AWBG" "$AWBB" "$AWBN"
}

cmd_save() {
    load_conf
    s="$1"; m="$2"; b="$3"; t="$4"; n="$5"; a="$6"
    if [ -z "$(lut_for "$s")" ]; then
        echo '{"ok":false,"err":"invalid_style"}'; return 1
    fi
    if { [ "$m" != "0" ] && [ "$m" != "1" ]; } || { [ "$b" != "0" ] && [ "$b" != "1" ]; }; then
        echo '{"ok":false,"err":"invalid_flag"}'; return 1
    fi
    if ! is_sint "$t" || ! is_sint "$n" || ! is_uint "$a"; then
        echo '{"ok":false,"err":"invalid_wb"}'; return 1
    fi
    STYLE="$s"; MOMENT="$m"; BLACK="$b"
    TEMP=$(clamp_int "$t" -50 50)
    TINT=$(clamp_int "$n" -50 50)
    AWB=$(clamp_int "$a" 0 100)
    write_conf || { echo '{"ok":false,"err":"write_conf"}'; return 1; }
    printf '{"ok":true,"style":"%s","moment":%d,"black":%d,"temp":%d,"tint":%d,"awb":%d}\n' \
        "$STYLE" "$MOMENT" "$BLACK" "$TEMP" "$TINT" "$AWB"
}

cmd_setkey() {
    key="$1"; val="$2"
    load_conf
    case "$key" in
        auto)
            case "$val" in 0|1) AUTO="$val" ;; *) echo '{"ok":false,"err":"invalid_value"}'; return 1 ;; esac ;;
        awbcal)
            case "$val" in 0|1) AWBCAL="$val" ;; *) echo '{"ok":false,"err":"invalid_value"}'; return 1 ;; esac ;;
        awbn)
            is_uint "$val" || { echo '{"ok":false,"err":"invalid_value"}'; return 1; }
            AWBN=$(clamp_int "$val" 1 50); val="$AWBN" ;;
        *) echo '{"ok":false,"err":"invalid_key"}'; return 1 ;;
    esac
    write_conf || { echo '{"ok":false,"err":"write_conf"}'; return 1; }
    printf '{"ok":true,"key":"%s","value":"%s"}\n' "$key" "$val"
}

cmd_awb_calib() {
    load_conf
    n="${1:-$AWBN}"
    is_uint "$n" || { echo '{"ok":false,"err":"invalid_count"}'; return 1; }
    n=$(clamp_int "$n" 1 50)
    [ -x "$BIN" ] || { echo '{"ok":false,"err":"missing_bin"}'; return 1; }
    [ -d "$SRC_DIR" ] || { echo '{"ok":false,"err":"no_camera_dir"}'; return 1; }

    set -f
    old_ifs="$IFS"
    IFS='
'
    set --
    cnt=0
    for name in $(cd "$SRC_DIR" && ls -1t 2>/dev/null); do
        case "$name" in
            *.jpg|*.jpeg|*.JPG|*.JPEG) : ;;
            *) continue ;;
        esac
        [ -f "$SRC_DIR/$name" ] || continue
        set -- "$@" "$SRC_DIR/$name"
        cnt=$((cnt + 1))
        [ "$cnt" -ge "$n" ] && break
    done
    IFS="$old_ifs"
    set +f
    [ "$cnt" -gt 0 ] || { echo '{"ok":false,"err":"no_photos"}'; return 1; }

    out=$("$BIN" --awb-stats "$@" 2>/dev/null) || { echo '{"ok":false,"err":"stats_failed"}'; return 1; }
    case "$out" in
        *'"ok":true'*) : ;;
        *) echo '{"ok":false,"err":"stats_failed"}'; return 1 ;;
    esac
    dr=$(printf '%s' "$out" | sed -n 's/.*"devR":\(-*[0-9][0-9]*\).*/\1/p')
    dg=$(printf '%s' "$out" | sed -n 's/.*"devG":\(-*[0-9][0-9]*\).*/\1/p')
    db=$(printf '%s' "$out" | sed -n 's/.*"devB":\(-*[0-9][0-9]*\).*/\1/p')
    case "$dr" in
        ''|*[!0-9-]*) echo '{"ok":false,"err":"stats_failed"}'; return 1 ;;
    esac
    case "$dg" in
        ''|*[!0-9-]*) echo '{"ok":false,"err":"stats_failed"}'; return 1 ;;
    esac
    case "$db" in
        ''|*[!0-9-]*) echo '{"ok":false,"err":"stats_failed"}'; return 1 ;;
    esac
    AWBR=$(clamp_int "$dr" -50 50)
    AWBG=$(clamp_int "$dg" -50 50)
    AWBB=$(clamp_int "$db" -50 50)
    AWBCAL=1
    AWBN="$n"
    write_conf || { echo '{"ok":false,"err":"write_conf"}'; return 1; }
    printf '{"ok":true,"n":%d,"devR":%d,"devG":%d,"devB":%d,"awbcal":1}\n' \
        "$cnt" "$AWBR" "$AWBG" "$AWBB"
}

cmd_awb_reset() {
    load_conf
    AWBR=0; AWBG=0; AWBB=0; AWBCAL=0
    write_conf || { echo '{"ok":false,"err":"write_conf"}'; return 1; }
    echo '{"ok":true,"devR":0,"devG":0,"devB":0,"awbcal":0}'
}

LOCK_DIR="$CONF_DIR/run.lock"
acquire_lock() {
    mkdir -p "$CONF_DIR" 2>/dev/null || return 1
    chmod 0700 "$CONF_DIR" 2>/dev/null
    if ! mkdir "$LOCK_DIR" 2>/dev/null; then
        [ -f "$LOCK_DIR/pid" ] || sleep 1
        old_pid=""
        [ -f "$LOCK_DIR/pid" ] && old_pid=$(cat "$LOCK_DIR/pid" 2>/dev/null)
        if [ -n "$old_pid" ] && kill -0 "$old_pid" 2>/dev/null; then
            return 1
        fi
        rm -rf "$LOCK_DIR" 2>/dev/null
        mkdir "$LOCK_DIR" 2>/dev/null || return 1
    fi
    echo "$$" > "$LOCK_DIR/pid" 2>/dev/null
    return 0
}
release_lock() {
    rm -rf "$LOCK_DIR" 2>/dev/null
}

render_batch() {
    limit="$1"
    skip_existing="$2"
    load_conf

    lut_file=$(lut_for "$STYLE")
    lut_path="$LUTDIR/$lut_file"
    if [ ! -x "$BIN" ]; then
        echo '{"ok":false,"err":"missing_bin"}'; return 1
    fi
    if [ -z "$lut_file" ] || [ ! -f "$lut_path" ]; then
        echo '{"ok":false,"err":"missing_lut"}'; return 1
    fi
    if [ ! -d "$SRC_DIR" ]; then
        echo '{"ok":false,"err":"no_camera_dir"}'; return 1
    fi
    if ! acquire_lock; then
        echo '{"ok":false,"err":"busy"}'; return 1
    fi
    mkdir -p "$DST_DIR" || { release_lock; echo '{"ok":false,"err":"mkdir_dst"}'; return 1; }
    for _t in "$DST_DIR"/.odin_tmp.*.jpg; do
        [ -f "$_t" ] && rm -f "$_t" 2>/dev/null
    done

    tmp_out="$DST_DIR/.odin_tmp.$$.jpg"
    cleanup_batch() {
        rm -f "$tmp_out" 2>/dev/null
        release_lock
    }
    trap 'cleanup_batch' EXIT
    trap 'cleanup_batch; exit 130' INT
    trap 'cleanup_batch; exit 143' TERM

    awb_f=$(awb_to_float "$AWB")
    if [ "$AWBCAL" = "1" ]; then
        gx=$(gain_str "$AWBR"); gy=$(gain_str "$AWBG"); gz=$(gain_str "$AWBB")
    else
        gx=1.00; gy=1.00; gz=1.00
    fi
    msuf=""
    if [ "$MOMENT" = "1" ]; then
        if [ "$BLACK" = "1" ]; then
            msuf="_mk"
        else
            msuf="_m"
        fi
    fi

    ok_cnt=0
    fail_cnt=0
    skip_cnt=0
    taken=0
    last_out=""

    set -f
    old_ifs="$IFS"
    IFS='
'
    for name in $(cd "$SRC_DIR" && ls -1t 2>/dev/null); do
        case "$name" in
            *.jpg|*.jpeg|*.JPG|*.JPEG) : ;;
            *) continue ;;
        esac
        in_path="$SRC_DIR/$name"
        [ -f "$in_path" ] || continue
        if [ "$limit" -gt 0 ] && [ "$taken" -ge "$limit" ]; then
            break
        fi
        stem="${name%.*}"
        out_name="${stem}_${STYLE}${msuf}.jpg"
        out_path="$DST_DIR/$out_name"
        if [ "$skip_existing" = "1" ] && [ -s "$out_path" ]; then
            skip_cnt=$((skip_cnt + 1))
            continue
        fi
        taken=$((taken + 1))

        rm -f "$tmp_out" 2>/dev/null
        set -- "$in_path" "$tmp_out" -l "$lut_path" -p neutral -W "$TEMP" -T "$TINT" -A "$awb_f" -x "$gx" -y "$gy" -z "$gz" -q "$QUALITY"
        [ "$MOMENT" = "1" ] && set -- "$@" -m
        [ "$BLACK" = "1" ] && set -- "$@" -K
        if "$BIN" "$@" >/dev/null 2>&1 && [ -s "$tmp_out" ] && mv -f "$tmp_out" "$out_path"; then
            ok_cnt=$((ok_cnt + 1))
            last_out="$out_name"
            am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d "file://$out_path" >/dev/null 2>&1 || true
        else
            rm -f "$tmp_out" 2>/dev/null
            fail_cnt=$((fail_cnt + 1))
        fi
    done
    IFS="$old_ifs"
    set +f
    trap - EXIT INT TERM
    cleanup_batch

    printf '{"ok":true,"processed":%d,"failed":%d,"skipped":%d,"last":"%s","out_dir":"%s"}\n' \
        "$ok_cnt" "$fail_cnt" "$skip_cnt" "$(json_esc "$last_out")" "$DST_DIR"
}

cmd="$1"
case "$cmd" in
    status)
        cmd_status ;;
    save)
        [ "$#" -eq 7 ] || { echo '{"ok":false,"err":"usage_save"}'; exit 1; }
        cmd_save "$2" "$3" "$4" "$5" "$6" "$7" ;;
    setkey)
        [ "$#" -eq 3 ] || { echo '{"ok":false,"err":"usage_setkey"}'; exit 1; }
        cmd_setkey "$2" "$3" ;;
    awb-calib)
        cmd_awb_calib "${2:-}" ;;
    awb-reset)
        cmd_awb_reset ;;
    run-latest)
        n="${2:-1}"
        is_uint "$n" || { echo '{"ok":false,"err":"invalid_count"}'; exit 1; }
        n=$(clamp_int "$n" 1 50)
        render_batch "$n" 0 ;;
    run-all)
        force=0
        [ "$2" = "--force" ] && force=1
        if [ "$force" = "1" ]; then
            render_batch 0 0
        else
            render_batch 0 1
        fi ;;
    -l|--list)
        cmd_list ;;
    *)
        echo '{"ok":false,"err":"unknown_cmd"}'; exit 1 ;;
esac
