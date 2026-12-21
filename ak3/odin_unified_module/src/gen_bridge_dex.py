#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Deterministic pure-Python Dalvik DEX (035) generator & verifier for odin_17u_bridge.

Emits jni/bridge_dex_data.h containing five minimal classes loaded in-memory via
dalvik.system.InMemoryDexClassLoader(ByteBuffer, app.getClassLoader()):

  1. odin.bridge.OdinLeica50 extends <ishtar Leica 5.0 obfuscated Common>:
       public static int[] sCupEvs;
       public static java.util.List sStreetRanges;
       public static android.util.SparseArray sWatermarkMap;
       + 82 verified Common virtual overrides enabling Modern Leica MM UI
         (mm.MiThemeCompatMM), Leica Authentic/Vibrant dual native styles,
         native "XIAOMI MIX 4" Leica watermark & film frame, Leica mechanical
         shutter & filter catalog, Street Photography / Fastshot, MIX 4 under-display
         CUP front camera 7-frame EV table, and MIX 4 real 3-camera SAT topology
         (0.6x UW + 1x 108MP HMX + 5x Periscope, disabling fake 3.2x / variable
         aperture / floating tele macro / standalone macro).

  2. com.mi.device.Odin17U extends com.mi.device.Odin (stock APK fallback).

  3. odin.bridge.BridgeRunner implements java.lang.Runnable:
       public int mode;
       public static native void onMainTick(int mode);
       public BridgeRunner(int m) { super(); this.mode = m; }
  4. odin.bridge.OdinLeicaProcessor extends Leica:
       public OdinLeicaProcessor() { super(); }
       public static native void onProcessI420(CvWatermarkParam param);
       public I420Image processWatermark(CvWatermarkParam param) {
           onProcessI420(param);
           return super.processWatermark(param);
       }

   5. odin.bridge.IdlePrewarmHandler implements android.os.MessageQueue$IdleHandler:
       public int mode;
       public static native void onIdlePrewarm(int mode);
       public IdlePrewarmHandler(int m) { super(); this.mode = m; }
       public boolean queueIdle() { onIdlePrewarm(this.mode); return false; }
"""

import hashlib
import os
import struct
import sys
import zlib

LEICA50_COMMON_DESC = (
    "L\ud526\ud52a\ud528\ud56b\ud528\ud52c\ud56b"
    "\ud521\ud520\ud533\ud52c\ud526\ud520\ud56b"
    "\ud506\ud52a\ud528\ud528\ud52a\ud52b;"
)
ODIN_LEICA50_DESC = "Lodin/bridge/OdinLeica50;"
ODIN_BASE_DESC = "Lcom/mi/device/Odin;"
ODIN_17U_DESC = "Lcom/mi/device/Odin17U;"
RUNNER_DESC = "Lodin/bridge/BridgeRunner;"
OBJ_DESC = "Ljava/lang/Object;"
RUNNABLE_DESC = "Ljava/lang/Runnable;"
STR_DESC = "Ljava/lang/String;"
SPARSE_ARRAY_DESC = "Landroid/util/SparseArray;"
LIST_DESC = "Ljava/util/List;"
INT_ARR_DESC = "[I"

LEICA_CLS_DESC = "Lcom/android/camera2/compat/theme/custom/cv/cvwatermark/type/Leica;"
CV_WM_PARAM_DESC = "Lcom/android/camera2/compat/theme/custom/cv/cvwatermark/CvWatermarkParam;"
I420_IMAGE_DESC = "Lcom/android/camera2/compat/theme/custom/cv/cvwatermark/I420Image;"
ODIN_PROC_DESC = "Lodin/bridge/OdinLeicaProcessor;"

LEICA50_BOOL_TRUE_METHODS = (
    # Modern Leica MM pull-down UI & Leica Authentic / Vibrant dual native color & RenderEngineV2
    "Q5", "S3", "R3", "v5",
    "F4", "I7", "J4", "J6", "K5", "L5", "L8", "Q8", "R8", "V4",
    "a6", "e2", "f2", "i6", "l4", "m4", "r6",
    # Native Leica watermark & single-side film frame & LocalParallelService AlgoUp switches
    "M5", "o7", "m8", "k5", "r7",
    # Master Filters & MM filter panel
    "q5", "l5",
    # Street Photography / Fastshot
    "k3", "C4", "C7", "W8", "b",
    # MIX 4 real 3-camera SAT topology (0.6x UW + 1x HMX + 5x Periscope) & Zoom & CUP & Video 4K/8K
    "p6", "m3", "V7", "l6",
    "V5", "U5", "e6", "x6", "U8", "w6", "v6",
    "z6", "Y5", "c6", "T1", "o6",
)

LEICA50_BOOL_FALSE_METHODS = (
    # Anti-crash hardware guards for MIX 4 (no 3.2x tele, no variable aperture, no tele/standalone macro)
    "d6", "e5", "R4", "F8", "G8",
)

LEICA50_INT_METHODS = {
    "V": 0,    # CVWatermark / Leica watermark enabled (0 = enabled, -1 = disabled)
    "Z": 2,    # Leica mechanical shutter sound edition
    "x1": 2,   # EffectControllerCv Leica filter catalog
    "P6": 3,   # 108MP UltraPixel mode support (3 -> 108MP, NOT 1 -> 50MP)
    "D1": 3,   # Real rear-camera physical sensor count (UW + 108MP + 5x Periscope -> enables SAT k2())
    "A7": 1,   # Zoom slider MM mode
    "P1": 2,   # Leica CV style / Dual style mode
    "d0": 2,   # CV watermark subtype
    "A1": 3,   # UltraPixel / CV config
    "g8": 4,   # Filter / Engine capability level
    "P7": 3,   # Filter / CV tier
    "b0": 1,   # CV config
    "n1": 1,   # Filter catalog flag
    "o1": 1,   # Filter catalog flag
}

LEICA50_STRING_METHODS = {
    "G1": "mm.MiThemeCompatMM",
    "C1": "capture:0.5:1.0:2.0:5.0;video:0.5:1.0:5.0;pixel:0.5:1:2;supernight:0.5:1.0:5.0",
    "E1": "capture_inner:0.5:1:2:5:10:50;capture_ruler:5:5:10:5:11;video_inner:0.5:1:2:5:10:15;video_ruler:5:10:10:5:10",
    "e0": "0.5:uw:0.5;1:wide:1.0;2:wide:1.0;5:ut:5.0;10:ut:5.0;1:front:1.0",
    "R2": "30FPS",  # Disable 8K@30fps denylist so MIX 4 native 8K@24fps appears
    "e8": "ultra_wide:wide",
    "X0": "3:12032x9024",
    "Y0": "3:12032x9024",
    "a1": "",
    "b1": "",
    "t0": "auto",
}

LEICA50_SFIELD_GETTERS = {
    "c": (SPARSE_ARRAY_DESC, "sWatermarkMap"),
    "q1": (LIST_DESC, "sStreetRanges"),
    "n0": (INT_ARR_DESC, "sCupEvs"),
}


def uleb128(val: int) -> bytes:
    if val < 0:
        raise ValueError("uleb128 requires non-negative integer")
    out = bytearray()
    while True:
        b = val & 0x7F
        val >>= 7
        if val:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def read_uleb128(buf: bytes, pos: int):
    res = 0
    shift = 0
    while True:
        b = buf[pos]
        pos += 1
        res |= (b & 0x7F) << shift
        if not (b & 0x80):
            return res, pos
        shift += 7


def mutf8_item(s: str) -> bytes:
    for ch in s:
        cp = ord(ch)
        if cp == 0 or cp > 0xFFFF or 0xD800 <= cp <= 0xDFFF:
            raise ValueError(f"unsupported non-BMP/NUL codepoint U+{cp:04X} in {s!r}")
    raw = s.encode("utf-8")
    return uleb128(len(s)) + raw + b"\x00"


def align4(buf: bytearray):
    rem = len(buf) & 3
    if rem:
        buf.extend(b"\x00" * (4 - rem))


def shorty_char(type_desc: str) -> str:
    return "L" if type_desc[0] in ("L", "[") else type_desc


def shorty_of(ret_type: str, param_types: tuple) -> str:
    return shorty_char(ret_type) + "".join(shorty_char(p) for p in param_types)


def build_dex() -> bytes:
    IDLE_DESC = "Lodin/bridge/IdlePrewarmHandler;"
    IDLEH_DESC = "Landroid/os/MessageQueue$IdleHandler;"
    all_leica50_names = (
        set(LEICA50_BOOL_TRUE_METHODS)
        | set(LEICA50_BOOL_FALSE_METHODS)
        | set(LEICA50_INT_METHODS)
        | set(LEICA50_STRING_METHODS)
        | set(LEICA50_SFIELD_GETTERS)
    )
    if len(all_leica50_names) != 82:
        raise AssertionError(f"expected 82 unique OdinLeica50 overrides, got {len(all_leica50_names)}")

    type_set = {
        "I",
        "V",
        "Z",
        INT_ARR_DESC,
        OBJ_DESC,
        RUNNABLE_DESC,
        STR_DESC,
        SPARSE_ARRAY_DESC,
        LIST_DESC,
        LEICA50_COMMON_DESC,
        ODIN_LEICA50_DESC,
        ODIN_BASE_DESC,
        ODIN_17U_DESC,
        RUNNER_DESC,
        LEICA_CLS_DESC,
        CV_WM_PARAM_DESC,
        I420_IMAGE_DESC,
        ODIN_PROC_DESC,
        IDLE_DESC,
        IDLEH_DESC,
    }

    raw_proto_keys = {
        ("V", ()),
        ("V", ("I",)),
        ("V", (CV_WM_PARAM_DESC,)),
        (I420_IMAGE_DESC, (CV_WM_PARAM_DESC,)),
        ("Z", ()),
        ("I", ()),
        (STR_DESC, ()),
        (SPARSE_ARRAY_DESC, ()),
        (LIST_DESC, ()),
        (INT_ARR_DESC, ()),
    }

    string_set = set(type_set) | {
        "<init>",
        "mode",
        "onMainTick",
        "onIdlePrewarm",
        "queueIdle",
        "onProcessI420",
        "processWatermark",
        "run",
        "sEnableCvType",
        "sCupEvs",
        "sStreetRanges",
        "sWatermarkMap",
        "oo0O",
        "o00OO0oo",
        "o00oO0",
        "o00o0Oo",
        "o0O00O0o",
        "o0O0oooO",
    }
    string_set.update(all_leica50_names)
    string_set.update(LEICA50_STRING_METHODS.values())
    for rt, params in raw_proto_keys:
        string_set.add(shorty_of(rt, params))

    strings = sorted(string_set, key=lambda s: tuple(ord(c) for c in s))
    str_idx = {s: i for i, s in enumerate(strings)}

    type_names = sorted(type_set, key=lambda t: str_idx[t])
    type_idx = {t: i for i, t in enumerate(type_names)}

    proto_specs = sorted(
        [(rt, params, shorty_of(rt, params)) for (rt, params) in raw_proto_keys],
        key=lambda ps: (type_idx[ps[0]], tuple(type_idx[p] for p in ps[1])),
    )
    proto_idx = {(ps[0], ps[1]): i for i, ps in enumerate(proto_specs)}

    field_specs = [
        (ODIN_LEICA50_DESC, "sCupEvs", INT_ARR_DESC),
        (ODIN_LEICA50_DESC, "sStreetRanges", LIST_DESC),
        (ODIN_LEICA50_DESC, "sWatermarkMap", SPARSE_ARRAY_DESC),
        (ODIN_17U_DESC, "sEnableCvType", "Z"),
        (RUNNER_DESC, "mode", "I"),
        (IDLE_DESC, "mode", "I"),
    ]
    field_specs.sort(key=lambda fs: (type_idx[fs[0]], str_idx[fs[1]], type_idx[fs[2]]))
    field_idx = {(fs[0], fs[1]): i for i, fs in enumerate(field_specs)}

    method_specs = [
        (LEICA50_COMMON_DESC, "<init>", ("V", ())),
        (ODIN_LEICA50_DESC, "<init>", ("V", ())),
        (ODIN_BASE_DESC, "<init>", ("V", ())),
        (ODIN_17U_DESC, "<init>", ("V", ())),
        (ODIN_17U_DESC, "o00OO0oo", ("Z", ())),
        (ODIN_17U_DESC, "o00o0Oo", ("Z", ())),
        (ODIN_17U_DESC, "o00oO0", ("Z", ())),
        (ODIN_17U_DESC, "o0O00O0o", ("Z", ())),
        (ODIN_17U_DESC, "o0O0oooO", ("Z", ())),
        (ODIN_17U_DESC, "oo0O", ("Z", ())),
        (OBJ_DESC, "<init>", ("V", ())),
        (RUNNER_DESC, "<init>", ("V", ("I",))),
        (RUNNER_DESC, "onMainTick", ("V", ("I",))),
        (RUNNER_DESC, "run", ("V", ())),
        (IDLE_DESC, "<init>", ("V", ("I",))),
        (IDLE_DESC, "onIdlePrewarm", ("V", ("I",))),
        (IDLE_DESC, "queueIdle", ("Z", ())),
        (LEICA_CLS_DESC, "<init>", ("V", ())),
        (LEICA_CLS_DESC, "processWatermark", (I420_IMAGE_DESC, (CV_WM_PARAM_DESC,))),
        (ODIN_PROC_DESC, "<init>", ("V", ())),
        (ODIN_PROC_DESC, "onProcessI420", ("V", (CV_WM_PARAM_DESC,))),
        (ODIN_PROC_DESC, "processWatermark", (I420_IMAGE_DESC, (CV_WM_PARAM_DESC,))),
    ]
    for mname in LEICA50_BOOL_TRUE_METHODS + LEICA50_BOOL_FALSE_METHODS:
        method_specs.append((ODIN_LEICA50_DESC, mname, ("Z", ())))
    for mname in LEICA50_INT_METHODS:
        method_specs.append((ODIN_LEICA50_DESC, mname, ("I", ())))
    for mname in LEICA50_STRING_METHODS:
        method_specs.append((ODIN_LEICA50_DESC, mname, (STR_DESC, ())))
    for mname, (ret_desc, _sf) in LEICA50_SFIELD_GETTERS.items():
        method_specs.append((ODIN_LEICA50_DESC, mname, (ret_desc, ())))

    method_specs.sort(key=lambda ms: (type_idx[ms[0]], str_idx[ms[1]], proto_idx[ms[2]]))
    method_idx = {(ms[0], ms[1], ms[2]): i for i, ms in enumerate(method_specs)}

    def pack_code(regs: int, ins_sz: int, outs_sz: int, insns_u16: list) -> bytes:
        raw_insns = struct.pack(f"<{len(insns_u16)}H", *insns_u16)
        return struct.pack("<HHHHII", regs, ins_sz, outs_sz, 0, 0, len(insns_u16)) + raw_insns

    def code_const4_int(val: int) -> bytes:
        if not (-8 <= val <= 7):
            raise ValueError(f"const/4 out of range: {val}")
        nib = val & 0xF
        return pack_code(2, 1, 0, [(nib << 12) | 0x0012, 0x000F])

    def code_const_string(sval: str) -> bytes:
        sidx = str_idx[sval]
        if sidx >= 0x10000:
            raise ValueError(f"string index {sidx} exceeds const-string 16-bit limit")
        return pack_code(2, 1, 0, [0x001A, sidx, 0x0011])

    def code_sget_object(cls_desc: str, fname: str) -> bytes:
        fidx = field_idx[(cls_desc, fname)]
        return pack_code(2, 1, 0, [0x0062, fidx, 0x0011])

    m_leica_common_super = method_idx[(LEICA50_COMMON_DESC, "<init>", ("V", ()))]
    code_leica50_init = pack_code(1, 1, 1, [0x1070, m_leica_common_super, 0x0000, 0x000E])

    m_odin_super = method_idx[(ODIN_BASE_DESC, "<init>", ("V", ()))]
    code_odin17u_init = pack_code(1, 1, 1, [0x1070, m_odin_super, 0x0000, 0x000E])

    f_enable_cv = field_idx[(ODIN_17U_DESC, "sEnableCvType")]
    code_ret_cv_flag = pack_code(2, 1, 0, [0x0063, f_enable_cv, 0x000F])

    m_obj_init = method_idx[(OBJ_DESC, "<init>", ("V", ()))]
    f_mode = field_idx[(RUNNER_DESC, "mode")]
    code_runner_init = pack_code(2, 2, 1, [0x1070, m_obj_init, 0x0000, 0x0159, f_mode, 0x000E])

    m_on_tick = method_idx[(RUNNER_DESC, "onMainTick", ("V", ("I",)))]
    code_runner_run = pack_code(2, 1, 1, [0x1052, f_mode, 0x1071, m_on_tick, 0x0000, 0x000E])

    f_idle_mode = field_idx[(IDLE_DESC, "mode")]
    m_idle_native = method_idx[(IDLE_DESC, "onIdlePrewarm", ("V", ("I",)))]
    code_idle_init = pack_code(2, 2, 1, [0x1070, m_obj_init, 0x0000, 0x0159, f_idle_mode, 0x000E])
    code_idle_queue = pack_code(2, 1, 1, [0x1052, f_idle_mode, 0x1071, m_idle_native, 0x0000, 0x0012, 0x000F])

    m_leica_init = method_idx[(LEICA_CLS_DESC, "<init>", ("V", ()))]
    code_proc_init = pack_code(1, 1, 1, [0x1070, m_leica_init, 0x0000, 0x000E])

    m_on_proc_i420 = method_idx[(ODIN_PROC_DESC, "onProcessI420", ("V", (CV_WM_PARAM_DESC,)))]
    m_super_proc = method_idx[(LEICA_CLS_DESC, "processWatermark", (I420_IMAGE_DESC, (CV_WM_PARAM_DESC,)))]
    # regs=3 (v0 local, v1=this, v2=param); ins=2; outs=2
    code_proc_watermark = pack_code(
        3,
        2,
        2,
        [
            0x1071, m_on_proc_i420, 0x0002,       # invoke-static {v2}, OdinLeicaProcessor.onProcessI420(param)
            0x206F, m_super_proc, 0x0021,         # invoke-super {v1, v2}, Leica.processWatermark(param)
            0x000C,                               # move-result-object v0
            0x0011,                               # return-object v0
        ],
    )

    code_items = [
        ("leica50_init", code_leica50_init),
        ("odin17u_init", code_odin17u_init),
        ("odin17u_oo0O", code_ret_cv_flag),
        ("odin17u_o00OO0oo", code_ret_cv_flag),
        ("odin17u_o00oO0", code_const4_int(1)),
        ("odin17u_o00o0Oo", code_const4_int(1)),
        ("odin17u_o0O00O0o", code_const4_int(1)),
        ("odin17u_o0O0oooO", code_const4_int(1)),
        ("runner_init", code_runner_init),
        ("runner_run", code_runner_run),
        ("idle_init", code_idle_init),
        ("idle_queue", code_idle_queue),
        ("proc_init", code_proc_init),
        ("proc_wm", code_proc_watermark),
    ]
    for mname in sorted(LEICA50_BOOL_TRUE_METHODS):
        code_items.append((f"l50_{mname}", code_const4_int(1)))
    for mname in sorted(LEICA50_BOOL_FALSE_METHODS):
        code_items.append((f"l50_{mname}", code_const4_int(0)))
    for mname, ival in sorted(LEICA50_INT_METHODS.items()):
        code_items.append((f"l50_{mname}", code_const4_int(ival)))
    for mname, sval in sorted(LEICA50_STRING_METHODS.items()):
        code_items.append((f"l50_{mname}", code_const_string(sval)))
    for mname, (_rdesc, sf_name) in sorted(LEICA50_SFIELD_GETTERS.items()):
        code_items.append((f"l50_{mname}", code_sget_object(ODIN_LEICA50_DESC, sf_name)))

    header_sz = 0x70
    str_ids_off = header_sz
    type_ids_off = str_ids_off + 4 * len(strings)
    proto_ids_off = type_ids_off + 4 * len(type_names)
    field_ids_off = proto_ids_off + 12 * len(proto_specs)
    method_ids_off = field_ids_off + 8 * len(field_specs)
    class_defs_off = method_ids_off + 8 * len(method_specs)
    n_classes = 5
    data_off = class_defs_off + 32 * n_classes

    data = bytearray()

    def data_pos() -> int:
        return data_off + len(data)

    # 1. type_list items (4-byte aligned): (I), (CvWatermarkParam), (Runnable)
    align4(data)
    tlist_off_i = data_pos()
    data.extend(struct.pack("<IH", 1, type_idx["I"]))
    align4(data)
    tlist_off_wm_param = data_pos()
    data.extend(struct.pack("<IH", 1, type_idx[CV_WM_PARAM_DESC]))
    align4(data)
    tlist_off_runnable = data_pos()
    data.extend(struct.pack("<IH", 1, type_idx[RUNNABLE_DESC]))
    align4(data)
    tlist_off_idlehandler = data_pos()
    data.extend(struct.pack("<IH", 1, type_idx[IDLEH_DESC]))
    align4(data)

    # 2. code_item blocks (4-byte aligned)
    code_offs = {}
    first_code_off = 0
    for idx, (key, cbytes) in enumerate(code_items):
        align4(data)
        pos = data_pos()
        if idx == 0:
            first_code_off = pos
        code_offs[key] = pos
        data.extend(cbytes)

    # 3. string_data_item blocks (unaligned)
    str_data_offs = []
    for s in strings:
        str_data_offs.append(data_pos())
        data.extend(mutf8_item(s))

    # 4. class_data_item blocks (unaligned)
    def encode_class_data(sfields, ifields, dmethods, vmethods) -> bytes:
        b = bytearray()
        b.extend(uleb128(len(sfields)))
        b.extend(uleb128(len(ifields)))
        b.extend(uleb128(len(dmethods)))
        b.extend(uleb128(len(vmethods)))
        prev = 0
        for f_i, acc in sfields:
            if f_i < prev:
                raise AssertionError("sfields must be sorted by ascending field_idx")
            b.extend(uleb128(f_i - prev))
            b.extend(uleb128(acc))
            prev = f_i
        prev = 0
        for f_i, acc in ifields:
            if f_i < prev:
                raise AssertionError("ifields must be sorted by ascending field_idx")
            b.extend(uleb128(f_i - prev))
            b.extend(uleb128(acc))
            prev = f_i
        prev = 0
        for m_i, acc, c_off in dmethods:
            if m_i < prev:
                raise AssertionError("dmethods must be sorted by ascending method_idx")
            b.extend(uleb128(m_i - prev))
            b.extend(uleb128(acc))
            b.extend(uleb128(c_off))
            prev = m_i
        prev = 0
        for m_i, acc, c_off in vmethods:
            if m_i < prev:
                raise AssertionError("vmethods must be sorted by ascending method_idx")
            b.extend(uleb128(m_i - prev))
            b.extend(uleb128(acc))
            b.extend(uleb128(c_off))
            prev = m_i
        return bytes(b)

    ACC_PUBLIC = 0x0001
    ACC_STATIC = 0x0008
    ACC_NATIVE = 0x0100
    ACC_CONSTRUCTOR = 0x10000

    leica50_sf = sorted(
        [
            (field_idx[(ODIN_LEICA50_DESC, "sCupEvs")], ACC_PUBLIC | ACC_STATIC),
            (field_idx[(ODIN_LEICA50_DESC, "sStreetRanges")], ACC_PUBLIC | ACC_STATIC),
            (field_idx[(ODIN_LEICA50_DESC, "sWatermarkMap")], ACC_PUBLIC | ACC_STATIC),
        ],
        key=lambda x: x[0],
    )
    leica50_vm_raw = []
    for mname in LEICA50_BOOL_TRUE_METHODS + LEICA50_BOOL_FALSE_METHODS:
        leica50_vm_raw.append(
            (method_idx[(ODIN_LEICA50_DESC, mname, ("Z", ()))], ACC_PUBLIC, code_offs[f"l50_{mname}"])
        )
    for mname in LEICA50_INT_METHODS:
        leica50_vm_raw.append(
            (method_idx[(ODIN_LEICA50_DESC, mname, ("I", ()))], ACC_PUBLIC, code_offs[f"l50_{mname}"])
        )
    for mname in LEICA50_STRING_METHODS:
        leica50_vm_raw.append(
            (method_idx[(ODIN_LEICA50_DESC, mname, (STR_DESC, ()))], ACC_PUBLIC, code_offs[f"l50_{mname}"])
        )
    for mname, (ret_desc, _sf) in LEICA50_SFIELD_GETTERS.items():
        leica50_vm_raw.append(
            (method_idx[(ODIN_LEICA50_DESC, mname, (ret_desc, ()))], ACC_PUBLIC, code_offs[f"l50_{mname}"])
        )
    leica50_vm = sorted(leica50_vm_raw, key=lambda x: x[0])

    cdata_leica50_off = data_pos()
    data.extend(
        encode_class_data(
            sfields=leica50_sf,
            ifields=[],
            dmethods=[
                (
                    method_idx[(ODIN_LEICA50_DESC, "<init>", ("V", ()))],
                    ACC_PUBLIC | ACC_CONSTRUCTOR,
                    code_offs["leica50_init"],
                )
            ],
            vmethods=leica50_vm,
        )
    )

    odin17u_vm = sorted(
        [
            (method_idx[(ODIN_17U_DESC, "oo0O", ("Z", ()))], ACC_PUBLIC, code_offs["odin17u_oo0O"]),
            (method_idx[(ODIN_17U_DESC, "o00OO0oo", ("Z", ()))], ACC_PUBLIC, code_offs["odin17u_o00OO0oo"]),
            (method_idx[(ODIN_17U_DESC, "o00oO0", ("Z", ()))], ACC_PUBLIC, code_offs["odin17u_o00oO0"]),
            (method_idx[(ODIN_17U_DESC, "o00o0Oo", ("Z", ()))], ACC_PUBLIC, code_offs["odin17u_o00o0Oo"]),
            (method_idx[(ODIN_17U_DESC, "o0O00O0o", ("Z", ()))], ACC_PUBLIC, code_offs["odin17u_o0O00O0o"]),
            (method_idx[(ODIN_17U_DESC, "o0O0oooO", ("Z", ()))], ACC_PUBLIC, code_offs["odin17u_o0O0oooO"]),
        ],
        key=lambda x: x[0],
    )
    cdata_odin17u_off = data_pos()
    data.extend(
        encode_class_data(
            sfields=[(f_enable_cv, ACC_PUBLIC | ACC_STATIC)],
            ifields=[],
            dmethods=[
                (
                    method_idx[(ODIN_17U_DESC, "<init>", ("V", ()))],
                    ACC_PUBLIC | ACC_CONSTRUCTOR,
                    code_offs["odin17u_init"],
                )
            ],
            vmethods=odin17u_vm,
        )
    )

    runner_dm = sorted(
        [
            (method_idx[(RUNNER_DESC, "<init>", ("V", ("I",)))], ACC_PUBLIC | ACC_CONSTRUCTOR, code_offs["runner_init"]),
            (method_idx[(RUNNER_DESC, "onMainTick", ("V", ("I",)))], ACC_PUBLIC | ACC_STATIC | ACC_NATIVE, 0),
        ],
        key=lambda x: x[0],
    )
    cdata_runner_off = data_pos()
    data.extend(
        encode_class_data(
            sfields=[],
            ifields=[(f_mode, ACC_PUBLIC)],
            dmethods=runner_dm,
            vmethods=[(method_idx[(RUNNER_DESC, "run", ("V", ()))], ACC_PUBLIC, code_offs["runner_run"])],
        )
    )

    proc_dm = sorted(
        [
            (
                method_idx[(ODIN_PROC_DESC, "<init>", ("V", ()))],
                ACC_PUBLIC | ACC_CONSTRUCTOR,
                code_offs["proc_init"],
            ),
            (
                method_idx[(ODIN_PROC_DESC, "onProcessI420", ("V", (CV_WM_PARAM_DESC,)))],
                ACC_PUBLIC | ACC_STATIC | ACC_NATIVE,
                0,
            ),
        ],
        key=lambda x: x[0],
    )
    proc_vm = [
        (
            method_idx[(ODIN_PROC_DESC, "processWatermark", (I420_IMAGE_DESC, (CV_WM_PARAM_DESC,)))],
            ACC_PUBLIC,
            code_offs["proc_wm"],
        )
    ]
    cdata_proc_off = data_pos()
    data.extend(
        encode_class_data(
            sfields=[],
            ifields=[],
            dmethods=proc_dm,
            vmethods=proc_vm,
        )
    )

    idle_dm = sorted(
        [
            (method_idx[(IDLE_DESC, "<init>", ("V", ("I",)))], ACC_PUBLIC | ACC_CONSTRUCTOR, code_offs["idle_init"]),
            (method_idx[(IDLE_DESC, "onIdlePrewarm", ("V", ("I",)))], ACC_PUBLIC | ACC_STATIC | ACC_NATIVE, 0),
        ],
        key=lambda x: x[0],
    )
    idle_vm = [(method_idx[(IDLE_DESC, "queueIdle", ("Z", ()))], ACC_PUBLIC, code_offs["idle_queue"])]
    cdata_idle_off = data_pos()
    data.extend(
        encode_class_data(
            sfields=[],
            ifields=[(f_idle_mode, ACC_PUBLIC)],
            dmethods=idle_dm,
            vmethods=idle_vm,
        )
    )

    # 5. map_list (4-byte aligned, mandatory at end of data section)
    align4(data)
    map_off = data_pos()
    map_entries = [
        (0x0000, 1, 0x00),
        (0x0001, len(strings), str_ids_off),
        (0x0002, len(type_names), type_ids_off),
        (0x0003, len(proto_specs), proto_ids_off),
        (0x0004, len(field_specs), field_ids_off),
        (0x0005, len(method_specs), method_ids_off),
        (0x0006, n_classes, class_defs_off),
        (0x1001, 4, tlist_off_i),
        (0x2001, len(code_items), first_code_off),
        (0x2002, len(strings), str_data_offs[0]),
        (0x2000, n_classes, cdata_leica50_off),
        (0x1000, 1, map_off),
    ]
    data.extend(struct.pack("<I", len(map_entries)))
    for m_type, m_cnt, m_off in map_entries:
        data.extend(struct.pack("<HHII", m_type, 0, m_cnt, m_off))
    align4(data)

    data_size = len(data)
    file_size = data_off + data_size

    out = bytearray()
    out.extend(b"dex\n035\x00")
    out.extend(b"\x00" * 4)   # checksum
    out.extend(b"\x00" * 20)  # SHA-1 signature
    out.extend(
        struct.pack(
            "<20I",
            file_size,
            header_sz,
            0x12345678,
            0,
            0,
            map_off,
            len(strings),
            str_ids_off,
            len(type_names),
            type_ids_off,
            len(proto_specs),
            proto_ids_off,
            len(field_specs),
            field_ids_off,
            len(method_specs),
            method_ids_off,
            n_classes,
            class_defs_off,
            data_size,
            data_off,
        )
    )
    assert len(out) == header_sz

    for off in str_data_offs:
        out.extend(struct.pack("<I", off))
    for t in type_names:
        out.extend(struct.pack("<I", str_idx[t]))
    for rtype, params, shorty in proto_specs:
        if params == ("I",):
            poff = tlist_off_i
        elif params == (CV_WM_PARAM_DESC,):
            poff = tlist_off_wm_param
        else:
            poff = 0
        out.extend(struct.pack("<3I", str_idx[shorty], type_idx[rtype], poff))
    for c_t, f_n, f_t in field_specs:
        out.extend(struct.pack("<HHI", type_idx[c_t], type_idx[f_t], str_idx[f_n]))
    for c_t, m_n, p_key in method_specs:
        out.extend(struct.pack("<HHI", type_idx[c_t], proto_idx[p_key], str_idx[m_n]))

    NO_INDEX = 0xFFFFFFFF
    # Class 0: odin.bridge.OdinLeica50 extends <Leica 5.0 Common>
    out.extend(
        struct.pack(
            "<8I",
            type_idx[ODIN_LEICA50_DESC],
            ACC_PUBLIC,
            type_idx[LEICA50_COMMON_DESC],
            0,
            NO_INDEX,
            0,
            cdata_leica50_off,
            0,
        )
    )
    # Class 1: com.mi.device.Odin17U extends com.mi.device.Odin
    out.extend(
        struct.pack(
            "<8I",
            type_idx[ODIN_17U_DESC],
            ACC_PUBLIC,
            type_idx[ODIN_BASE_DESC],
            0,
            NO_INDEX,
            0,
            cdata_odin17u_off,
            0,
        )
    )
    # Class 2: odin.bridge.BridgeRunner extends Object implements Runnable
    out.extend(
        struct.pack(
            "<8I",
            type_idx[RUNNER_DESC],
            ACC_PUBLIC,
            type_idx[OBJ_DESC],
            tlist_off_runnable,
            NO_INDEX,
            0,
            cdata_runner_off,
            0,
        )
    )
    # Class 3: odin.bridge.OdinLeicaProcessor extends Leica
    out.extend(
        struct.pack(
            "<8I",
            type_idx[ODIN_PROC_DESC],
            ACC_PUBLIC,
            type_idx[LEICA_CLS_DESC],
            0,
            NO_INDEX,
            0,
            cdata_proc_off,
            0,
        )
    )
    # Class 4: odin.bridge.IdlePrewarmHandler extends Object implements MessageQueue$IdleHandler
    out.extend(
        struct.pack(
            "<8I",
            type_idx[IDLE_DESC],
            ACC_PUBLIC,
            type_idx[OBJ_DESC],
            tlist_off_idlehandler,
            NO_INDEX,
            0,
            cdata_idle_off,
            0,
        )
    )

    assert len(out) == data_off
    out.extend(data)
    assert len(out) == file_size

    sha1_digest = hashlib.sha1(out[32:]).digest()
    out[12:32] = sha1_digest
    adler = zlib.adler32(out[12:]) & 0xFFFFFFFF
    struct.pack_into("<I", out, 8, adler)
    return bytes(out)


def verify_dex(buf: bytes):
    """Self-verify DEX checksums, table sorting, shorty descriptors, and class_data monotonicity."""
    if buf[:8] != b"dex\n035\x00":
        raise AssertionError("bad DEX magic")
    (adler,) = struct.unpack_from("<I", buf, 8)
    if adler != (zlib.adler32(buf[12:]) & 0xFFFFFFFF):
        raise AssertionError("Adler-32 checksum mismatch")
    if buf[12:32] != hashlib.sha1(buf[32:]).digest():
        raise AssertionError("SHA-1 digest mismatch")
    (
        fsize, hsz, endian, _lsz, _loff, map_off,
        s_sz, s_off, t_sz, t_off, p_sz, p_off, f_sz, f_off, m_sz, m_off, c_sz, c_off, d_sz, d_off
    ) = struct.unpack_from("<20I", buf, 32)
    assert fsize == len(buf) and hsz == 0x70 and endian == 0x12345678 and d_off + d_sz == fsize

    strs = []
    for i in range(s_sz):
        (soff,) = struct.unpack_from("<I", buf, s_off + i * 4)
        u16_len, p = read_uleb128(buf, soff)
        end = buf.index(0, p)
        s = buf[p:end].decode("utf-8")
        assert len(s) == u16_len
        strs.append(s)
    assert strs == sorted(strs, key=lambda x: tuple(ord(c) for c in x)) and len(set(strs)) == len(strs)

    t_sidxs = [struct.unpack_from("<I", buf, t_off + i * 4)[0] for i in range(t_sz)]
    assert t_sidxs == sorted(t_sidxs) and len(set(t_sidxs)) == len(t_sidxs)
    types = [strs[i] for i in t_sidxs]

    p_keys = []
    for i in range(p_sz):
        si, ri, po = struct.unpack_from("<3I", buf, p_off + i * 12)
        pts = ()
        if po:
            (cnt,) = struct.unpack_from("<I", buf, po)
            pts = tuple(struct.unpack_from("<H", buf, po + 4 + j * 2)[0] for j in range(cnt))
        assert strs[si] == shorty_of(types[ri], tuple(types[x] for x in pts))
        p_keys.append((ri, pts))
    assert p_keys == sorted(p_keys) and len(set(p_keys)) == len(p_keys)

    f_keys = []
    for i in range(f_sz):
        ci, ti, ni = struct.unpack_from("<HHI", buf, f_off + i * 8)
        f_keys.append((ci, ni, ti))
    assert f_keys == sorted(f_keys) and len(set(f_keys)) == len(f_keys)

    m_keys = []
    for i in range(m_sz):
        ci, pi, ni = struct.unpack_from("<HHI", buf, m_off + i * 8)
        m_keys.append((ci, ni, pi))
    assert m_keys == sorted(m_keys) and len(set(m_keys)) == len(m_keys)

    assert c_sz == 5
    for i in range(c_sz):
        ci, _acc, sup_i, _ifo, _srci, _anno, cdo, _svo = struct.unpack_from("<8I", buf, c_off + i * 32)
        assert ci != sup_i and cdo > d_off
        p = cdo
        sf_c, p = read_uleb128(buf, p)
        if_c, p = read_uleb128(buf, p)
        dm_c, p = read_uleb128(buf, p)
        vm_c, p = read_uleb128(buf, p)
        for cnt in (sf_c, if_c):
            prev = -1
            cur = 0
            for _ in range(cnt):
                d, p = read_uleb128(buf, p)
                _a, p = read_uleb128(buf, p)
                cur += d
                assert cur > prev and cur < f_sz
                prev = cur
        for cnt in (dm_c, vm_c):
            prev = -1
            cur = 0
            for _ in range(cnt):
                d, p = read_uleb128(buf, p)
                a, p = read_uleb128(buf, p)
                co, p = read_uleb128(buf, p)
                cur += d
                assert cur > prev and cur < m_sz
                if a & 0x0100:
                    assert co == 0
                else:
                    assert co >= d_off and (co & 3) == 0
                prev = cur


def main() -> int:
    dex_bytes = build_dex()
    verify_dex(dex_bytes)
    script_dir = os.path.dirname(os.path.realpath(__file__))
    out_hdr = sys.argv[1] if len(sys.argv) > 1 else os.path.join(script_dir, "..", "jni", "bridge_dex_data.h")
    out_dex = sys.argv[2] if len(sys.argv) > 2 else ""

    if out_dex:
        with open(out_dex, "wb") as f:
            f.write(dex_bytes)

    hex_rows = []
    for i in range(0, len(dex_bytes), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in dex_bytes[i : i + 16])
        hex_rows.append(f"    {chunk},")

    hdr_txt = (
        "// Auto-generated by tools/gen_bridge_dex.py — DO NOT EDIT BY HAND.\n"
        "// SPDX-License-Identifier: GPL-3.0-or-later\n"
        "#pragma once\n"
        "#include <cstddef>\n"
        "#include <cstdint>\n\n"
        "alignas(8) static const uint8_t kBridgeDexBytes[] = {\n"
        + "\n".join(hex_rows)
        + "\n};\n"
        f"static constexpr size_t kBridgeDexSize = {len(dex_bytes)};\n"
    )
    os.makedirs(os.path.dirname(os.path.abspath(out_hdr)), exist_ok=True)
    with open(out_hdr, "w", encoding="utf-8", newline="\n") as f:
        f.write(hdr_txt)
    print(f"gen_bridge_dex: generated & self-verified {len(dex_bytes)} bytes -> {out_hdr}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
