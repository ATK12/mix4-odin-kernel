// SPDX-License-Identifier: GPL-3.0-or-later
// Wave 6 W6-2/Stage A: Three-Process Zygisk Next Bridge (com.android.camera + com.miui.home + com.android.systemui; all others incl system_server 100% dlclose).
// Strict isolation: DLCLOSE_MODULE_LIBRARY on system_server and every non-target process.

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <type_traits>
#include <unistd.h>

#include "bridge_dex_data.h"
#include "zygisk.hpp"

void operator delete(void *p) noexcept {
    std::free(p);
}
void operator delete(void *p, size_t) noexcept {
    std::free(p);
}
void operator delete[](void *p) noexcept {
    std::free(p);
}
void operator delete[](void *p, size_t) noexcept {
    std::free(p);
}

namespace {

enum class TargetApp : int {
    NONE = 0,
    CAMERA = 1,
    HOME = 2,
    SYSTEMUI = 3,
};

static constexpr const char *kAssetOverrideRoot = "/product/etc/camera/odin_17u_assets/";
static constexpr const char *kSymAssetCreateFromFile =
    "_ZN7android5Asset14createFromFileEPKcNS0_10AccessModeE";
static constexpr const char *kSymAssetManager2Open =
    "_ZNK7android13AssetManager24OpenERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEENS_5Asset10AccessModeE";
static constexpr const char *kSymAssetManager2OpenNonAsset =
    "_ZNK7android13AssetManager212OpenNonAssetERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEENS_5Asset10AccessModeEPi";
static constexpr const char *kSymAssetManager2OpenNonAssetCookie =
    "_ZNK7android13AssetManager212OpenNonAssetERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEiNS_5Asset10AccessModeE";

// Obfuscated Common superclass name & descriptor in Xiaomi 13 Ultra (ishtar) Android 13 Leica 5.0.000970.1
static constexpr const char kLeica50CommonDotName[] =
    u8"\ud526\ud52a\ud528\ud56b\ud528\ud52c\ud56b"
    u8"\ud521\ud520\ud533\ud52c\ud526\ud520\ud56b"
    u8"\ud506\ud52a\ud528\ud528\ud52a\ud52b";
static constexpr const char kLeica50CommonDesc[] =
    u8"L\ud526\ud52a\ud528\ud56b\ud528\ud52c\ud56b"
    u8"\ud521\ud520\ud533\ud52c\ud526\ud520\ud56b"
    u8"\ud506\ud52a\ud528\ud528\ud52a\ud52b;";
static_assert(sizeof(kLeica50CommonDotName) == 61, "Unexpected UTF-8 byte length for Leica 5.0 Common");
static_assert(sizeof(kLeica50CommonDesc) == 63, "Unexpected UTF-8 byte length for Leica 5.0 Common descriptor");

// Exact 24-byte layout of Android 13 Platform Bionic libc++ std::__1::basic_string<char>
// (verified via llvm-objdump of MIX 4 /system/lib64/libandroid.so AAssetManager_open 0x17138..0x171ac).
// NOTE: NDK r23 std::__ndk1::string defines _LIBCPP_ABI_ALTERNATE_STRING_LAYOUT (putting __data_ at +0),
// whereas Platform std::__1::string uses standard little-endian libc++ layout (__cap_|1 at +0, __size_ at +8,
// __data_ at +16; short: size<<1 at byte 0, inline chars at bytes 1..23). Never mix std::__ndk1::string here!
struct PlatformStdString {
    union {
        struct {
            uint64_t cap;
            uint64_t size;
            const char *data;
        } l;
        struct {
            uint8_t size_x2;
            char data[23];
        } s;
        uint8_t raw[24];
    };

    bool is_long() const noexcept { return (s.size_x2 & 1u) != 0u; }
    size_t length() const noexcept {
        return is_long() ? static_cast<size_t>(l.size) : static_cast<size_t>(s.size_x2 >> 1);
    }
    const char *data_ptr() const noexcept { return is_long() ? l.data : s.data; }
};
static_assert(sizeof(PlatformStdString) == 24, "PlatformStdString must be 24 bytes");
static_assert(offsetof(PlatformStdString, l.data) == 16, "PlatformStdString long data offset must be 16");
static_assert(offsetof(PlatformStdString, s.data) == 1, "PlatformStdString short data offset must be 1");

// Matches Itanium C++ / AAPCS64 indirect-return ABI (X8) of std::unique_ptr<android::Asset>
// without invoking any synthetic vtable destructor inside this translation unit.
struct UniqueAssetAbi {
    void *ptr;
    explicit UniqueAssetAbi(void *p = nullptr) noexcept : ptr(p) {}
    ~UniqueAssetAbi() noexcept {}
    UniqueAssetAbi(const UniqueAssetAbi &) = delete;
    UniqueAssetAbi &operator=(const UniqueAssetAbi &) = delete;
};
static_assert(sizeof(UniqueAssetAbi) == sizeof(void *), "UniqueAssetAbi size mismatch");
static_assert(!std::is_trivially_copyable_v<UniqueAssetAbi>, "UniqueAssetAbi must use X8 sret");

using AssetCreateFromFileFn = void *(*)(const char *path, int mode);
using AssetManager2OpenFn = UniqueAssetAbi (*)(
    const void *self, const PlatformStdString &filename, int mode);
using AssetManager2OpenNonAssetFn = UniqueAssetAbi (*)(
    const void *self, const PlatformStdString &filename, int mode, int *out_cookie);
using AssetManager2OpenNonAssetCookieFn = UniqueAssetAbi (*)(
    const void *self, const PlatformStdString &filename, int cookie, int mode);

static AssetCreateFromFileFn g_asset_create_from_file = nullptr;
static AssetManager2OpenFn g_orig_open_runtime = nullptr;
static AssetManager2OpenFn g_orig_open_ndk = nullptr;
static AssetManager2OpenNonAssetFn g_orig_open_non_asset_runtime = nullptr;
static AssetManager2OpenNonAssetCookieFn g_orig_open_non_asset_cookie_runtime = nullptr;

static JavaVM *g_jvm = nullptr;
static std::atomic<jobject> g_bridge_loader{nullptr};

static bool slice_has_prefix(const char *s, size_t n, const char *p, size_t plen) noexcept {
    return n > plen && std::memcmp(s, p, plen) == 0;
}

static bool is_safe_17u_rel_slice(const char *s, size_t n, bool allow_res) noexcept {
    if (s == nullptr || n == 0 || n >= 180 || s[0] == '/') {
        return false;
    }
    bool allowed_prefix =
        slice_has_prefix(s, n, "filter/", 7) ||
        slice_has_prefix(s, n, "sounds/", 7) ||
        slice_has_prefix(s, n, "watermarks/", 11) ||
        slice_has_prefix(s, n, "cloud_watermark_material/", 25);
    if (!allowed_prefix && allow_res) {
        // Leica 5.0 compiled 512x512 Hald CLUTs live at top-level res/<3char>.png (zero collision with framework-res)
        if (slice_has_prefix(s, n, "res/", 4) && n >= 9 && n <= 24 &&
            std::memcmp(s + n - 4, ".png", 4) == 0 &&
            std::memchr(s + 4, '/', n - 4) == nullptr) {
            allowed_prefix = true;
        }
    }
    if (!allowed_prefix) {
        return false;
    }
    size_t seg_start = 0;
    for (size_t i = 0; i <= n; ++i) {
        char c = (i < n) ? s[i] : '/';
        if (i < n && (c == '\0' || c == '\\')) {
            return false;
        }
        if (c == '/') {
            size_t seg_len = i - seg_start;
            if (seg_len == 0) {
                return false;
            }
            if (seg_len == 1 && s[seg_start] == '.') {
                return false;
            }
            if (seg_len == 2 && s[seg_start] == '.' && s[seg_start + 1] == '.') {
                return false;
            }
            seg_start = i + 1;
        }
    }
    return true;
}

struct StubResLutEntry {
    const char *res_rel;
    const char *lut_name;
};

// All 24 64x64 dummy placeholder LUTs inside ishtar MiuiCamera.apk mapped to real 17U 512x512 LUTs
static constexpr StubResLutEntry kStubResLutMap[] = {
    // 18 Leica Classic / cvstyle_* (64x64 stub -> 512x512 17U LUT)
    {"res/DjB.png", "130_LeicaNatural.png"},  // cvstyle_common
    {"res/ApO.png", "130_LeicaNatural.png"},  // cvstyle_fuxi_common
    {"res/p9j.png", "130_LeicaNatural.png"},  // cvstyle_zizhan_common
    {"res/Zua.png", "130_LeicaNatural.png"},  // cvstyle_human
    {"res/73j.png", "130_LeicaNatural.png"},  // cvstyle_fuxi_human
    {"res/QFg.png", "130_LeicaNatural.png"},  // cvstyle_zizhan_human
    {"res/Pa1.png", "130_LeicaNatural.png"},  // cvstyle_night
    {"res/B13.png", "130_LeicaNatural.png"},  // cvstyle_fuxi_night
    {"res/Fvb.png", "130_LeicaNatural.png"},  // cvstyle_zizhan_night
    {"res/nbl.png", "130_LeicaNatural.png"},  // cvstyle_plants
    {"res/fXQ.png", "130_LeicaNatural.png"},  // cvstyle_fuxi_plants
    {"res/0X9.png", "130_LeicaNatural.png"},  // cvstyle_zizhan_plants
    {"res/s-R.png", "129_LeicaVivid.png"},    // cvstyle_food
    {"res/L3h.png", "129_LeicaVivid.png"},    // cvstyle_fuxi_food
    {"res/1Fh.png", "129_LeicaVivid.png"},    // cvstyle_zizhan_food
    {"res/cqx.png", "129_LeicaVivid.png"},    // cvstyle_sunrise_sunset
    {"res/Q_P.png", "129_LeicaVivid.png"},    // cvstyle_fuxi_sunrise_sunset
    {"res/yDe.png", "129_LeicaVivid.png"},    // cvstyle_zizhan_sunrise_sunset
    // 6 Leica core filters (64x64 stub -> 512x512 17U LUT, including M3/I Model A Monopan 50)
    {"res/eit.png", "129_LeicaVivid.png"},             // normal_bright
    {"res/6p2.png", "130_LeicaNatural.png"},           // normal_natural
    {"res/zIK.png", "131_MonochromeTrue.png"},         // normal_dark
    {"res/8Bj.png", "175_LeicaIModelA.png"},           // normal_dark_high -> 17U M3/I Model A Monopan 50
    {"res/bnu.png", "133_MonochromeBrown.png"},        // normal_brown
    {"res/FQ5.png", "134_MonochromeBlue.png"},         // normal_blue
};

static void *try_open_lut_by_name(const char *lut_file, int mode) noexcept {
    if (g_asset_create_from_file == nullptr || lut_file == nullptr) {
        return nullptr;
    }
    char full_path[256];
    int n = std::snprintf(full_path, sizeof(full_path), "%slut/%s", kAssetOverrideRoot, lut_file);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(full_path)) {
        return nullptr;
    }
    if (::access(full_path, R_OK) != 0) {
        return nullptr;
    }
    return g_asset_create_from_file(full_path, mode);
}

static void *try_open_17u_override_slice(
    const char *rel, size_t rel_len, int mode, bool allow_res = false) noexcept {
    if (g_asset_create_from_file == nullptr || !is_safe_17u_rel_slice(rel, rel_len, allow_res)) {
        return nullptr;
    }
    if (allow_res && rel_len == 11 && std::memcmp(rel, "res/WPY.png", 11) == 0) {
        // Redirect 生动 (normal_lively) to real 17U M9 Legend CCD 512x512 Hald LUT
        if (void *m9_disk = try_open_lut_by_name("17U_LeicaM9_CCD.png", mode)) {
            return m9_disk;
        }
        if (void *fb = try_open_lut_by_name("170_LeicaClassic.png", mode)) {
            return fb;
        }
    }
    char full_path[256];
    int n = std::snprintf(
        full_path, sizeof(full_path), "%s%.*s", kAssetOverrideRoot, static_cast<int>(rel_len), rel);
    if (n > 0 && static_cast<size_t>(n) < sizeof(full_path) && ::access(full_path, R_OK) == 0) {
        return g_asset_create_from_file(full_path, mode);
    }
    if (allow_res && slice_has_prefix(rel, rel_len, "res/", 4)) {
        for (const auto &entry : kStubResLutMap) {
            if (std::strlen(entry.res_rel) == rel_len &&
                std::memcmp(entry.res_rel, rel, rel_len) == 0) {
                return try_open_lut_by_name(entry.lut_name, mode);
            }
        }
    }
    return nullptr;
}

static UniqueAssetAbi hook_AssetManager2_Open_runtime(
    const void *self, const PlatformStdString &filename, int mode) {
    if (void *ov = try_open_17u_override_slice(filename.data_ptr(), filename.length(), mode, false)) {
        return UniqueAssetAbi(ov);
    }
    if (g_orig_open_runtime != nullptr) {
        return g_orig_open_runtime(self, filename, mode);
    }
    return UniqueAssetAbi(nullptr);
}

static UniqueAssetAbi hook_AssetManager2_Open_ndk(
    const void *self, const PlatformStdString &filename, int mode) {
    if (void *ov = try_open_17u_override_slice(filename.data_ptr(), filename.length(), mode, false)) {
        return UniqueAssetAbi(ov);
    }
    if (g_orig_open_ndk != nullptr) {
        return g_orig_open_ndk(self, filename, mode);
    }
    return UniqueAssetAbi(nullptr);
}

static UniqueAssetAbi hook_AssetManager2_OpenNonAsset_runtime(
    const void *self, const PlatformStdString &filename, int mode, int *out_cookie) {
    const char *s = filename.data_ptr();
    const size_t n = filename.length();
    if (s != nullptr) {
        void *ov = nullptr;
        if (slice_has_prefix(s, n, "assets/", 7)) {
            ov = try_open_17u_override_slice(s + 7, n - 7, mode, false);
        } else if (slice_has_prefix(s, n, "res/", 4)) {
            ov = try_open_17u_override_slice(s, n, mode, true);
        }
        if (ov != nullptr) {
            if (out_cookie != nullptr) {
                *out_cookie = 1;
            }
            return UniqueAssetAbi(ov);
        }
    }
    if (g_orig_open_non_asset_runtime != nullptr) {
        return g_orig_open_non_asset_runtime(self, filename, mode, out_cookie);
    }
    return UniqueAssetAbi(nullptr);
}

static UniqueAssetAbi hook_AssetManager2_OpenNonAsset_cookie_runtime(
    const void *self, const PlatformStdString &filename, int cookie, int mode) {
    // ApkAssetsCookie 0 is framework-res.apk; only redirect app/overlay cookies (cookie > 0).
    if (cookie > 0) {
        const char *s = filename.data_ptr();
        const size_t n = filename.length();
        if (s != nullptr) {
            void *ov = nullptr;
            if (slice_has_prefix(s, n, "assets/", 7)) {
                ov = try_open_17u_override_slice(s + 7, n - 7, mode, false);
            } else if (slice_has_prefix(s, n, "res/", 4)) {
                ov = try_open_17u_override_slice(s, n, mode, true);
            }
            if (ov != nullptr) {
                return UniqueAssetAbi(ov);
            }
        }
    }
    if (g_orig_open_non_asset_cookie_runtime != nullptr) {
        return g_orig_open_non_asset_cookie_runtime(self, filename, cookie, mode);
    }
    return UniqueAssetAbi(nullptr);
}

static void register_camera_asset_hooks(zygisk::Api *api) noexcept {
    void *fw_handle = ::dlopen("libandroidfw.so", RTLD_NOW | RTLD_NOLOAD);
    if (fw_handle == nullptr) {
        fw_handle = ::dlopen("libandroidfw.so", RTLD_NOW);
    }
    if (fw_handle == nullptr) {
        return;
    }
    g_asset_create_from_file = reinterpret_cast<AssetCreateFromFileFn>(
        ::dlsym(fw_handle, kSymAssetCreateFromFile));
    if (g_asset_create_from_file == nullptr) {
        return;
    }

    FILE *fp = std::fopen("/proc/self/maps", "re");
    if (fp == nullptr) {
        return;
    }

    bool hooked_rt = false;
    bool hooked_ndk = false;
    dev_t rt_dev = 0, ndk_dev = 0;
    ino_t rt_ino = 0, ndk_ino = 0;

    char line[512];
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        unsigned int maj = 0, min = 0;
        unsigned long long ino = 0;
        int path_off = 0;
        if (std::sscanf(line, "%*x-%*x %*4s %*x %x:%x %llu %n", &maj, &min, &ino, &path_off) < 3) {
            continue;
        }
        if (ino == 0 || path_off <= 0) {
            continue;
        }
        char *path = line + path_off;
        size_t plen = std::strcspn(path, "\r\n");
        path[plen] = '\0';

        auto ends_with = [&](const char *suffix) -> bool {
            size_t slen = std::strlen(suffix);
            return plen >= slen && std::memcmp(path + plen - slen, suffix, slen) == 0;
        };

        if (!hooked_rt && ends_with("/libandroid_runtime.so")) {
            rt_dev = makedev(maj, min);
            rt_ino = static_cast<ino_t>(ino);
            hooked_rt = true;
        } else if (!hooked_ndk && ends_with("/libandroid.so")) {
            ndk_dev = makedev(maj, min);
            ndk_ino = static_cast<ino_t>(ino);
            hooked_ndk = true;
        }
        if (hooked_rt && hooked_ndk) {
            break;
        }
    }
    std::fclose(fp);

    if (hooked_rt) {
        api->pltHookRegister(
            rt_dev,
            rt_ino,
            kSymAssetManager2Open,
            reinterpret_cast<void *>(&hook_AssetManager2_Open_runtime),
            reinterpret_cast<void **>(&g_orig_open_runtime));
        api->pltHookRegister(
            rt_dev,
            rt_ino,
            kSymAssetManager2OpenNonAsset,
            reinterpret_cast<void *>(&hook_AssetManager2_OpenNonAsset_runtime),
            reinterpret_cast<void **>(&g_orig_open_non_asset_runtime));
        api->pltHookRegister(
            rt_dev,
            rt_ino,
            kSymAssetManager2OpenNonAssetCookie,
            reinterpret_cast<void *>(&hook_AssetManager2_OpenNonAsset_cookie_runtime),
            reinterpret_cast<void **>(&g_orig_open_non_asset_cookie_runtime));
    }
    if (hooked_ndk) {
        api->pltHookRegister(
            ndk_dev,
            ndk_ino,
            kSymAssetManager2Open,
            reinterpret_cast<void *>(&hook_AssetManager2_Open_ndk),
            reinterpret_cast<void **>(&g_orig_open_ndk));
    }
    if (hooked_rt || hooked_ndk) {
        api->pltHookCommit();
    }
}

static bool clear_exc(JNIEnv *env) noexcept {
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return true;
    }
    return false;
}

static jclass load_app_class(JNIEnv *env, jobject class_loader, const char *dot_name) noexcept {
    if (class_loader == nullptr) {
        return nullptr;
    }
    jclass cl_cls = env->FindClass("java/lang/ClassLoader");
    if (clear_exc(env) || cl_cls == nullptr) {
        return nullptr;
    }
    jmethodID load_mid = env->GetMethodID(cl_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    if (clear_exc(env) || load_mid == nullptr) {
        return nullptr;
    }
    jstring jname = env->NewStringUTF(dot_name);
    if (clear_exc(env) || jname == nullptr) {
        return nullptr;
    }
    jobject res = env->CallObjectMethod(class_loader, load_mid, jname);
    env->DeleteLocalRef(jname);
    if (clear_exc(env) || res == nullptr) {
        return nullptr;
    }
    return static_cast<jclass>(res);
}

static jobject get_current_application(JNIEnv *env) noexcept {
    jclass at_cls = env->FindClass("android/app/ActivityThread");
    if (clear_exc(env) || at_cls == nullptr) {
        return nullptr;
    }
    jmethodID cur_app_mid = env->GetStaticMethodID(
        at_cls, "currentApplication", "()Landroid/app/Application;");
    if (clear_exc(env) || cur_app_mid == nullptr) {
        return nullptr;
    }
    jobject app = env->CallStaticObjectMethod(at_cls, cur_app_mid);
    if (clear_exc(env)) {
        return nullptr;
    }
    return app;
}

static jobject get_app_classloader(JNIEnv *env, jobject app) noexcept {
    if (app == nullptr) {
        return nullptr;
    }
    jclass ctx_cls = env->FindClass("android/content/Context");
    if (clear_exc(env) || ctx_cls == nullptr) {
        return nullptr;
    }
    jmethodID gcl_mid = env->GetMethodID(ctx_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    if (clear_exc(env) || gcl_mid == nullptr) {
        return nullptr;
    }
    jobject cl = env->CallObjectMethod(app, gcl_mid);
    if (clear_exc(env)) {
        return nullptr;
    }
    return cl;
}

static void clear_obj_field_if_exists(
    JNIEnv *env, jclass cls, jobject obj, const char *name, const char *sig) noexcept {
    jfieldID fid = env->GetFieldID(cls, name, sig);
    if (!clear_exc(env) && fid != nullptr) {
        env->SetObjectField(obj, fid, nullptr);
        clear_exc(env);
    }
}

static void clear_static_obj_field_if_exists(
    JNIEnv *env, jclass cls, const char *name, const char *sig) noexcept {
    jfieldID fid = env->GetStaticFieldID(cls, name, sig);
    if (!clear_exc(env) && fid != nullptr) {
        env->SetStaticObjectField(cls, fid, nullptr);
        clear_exc(env);
    }
}

static void set_static_string_field(
    JNIEnv *env, jclass cls, const char *name, const char *utf8) noexcept {
    if (cls == nullptr || utf8 == nullptr) {
        return;
    }
    jfieldID fid = env->GetStaticFieldID(cls, name, "Ljava/lang/String;");
    if (clear_exc(env) || fid == nullptr) {
        return;
    }
    jstring jval = env->NewStringUTF(utf8);
    if (!clear_exc(env) && jval != nullptr) {
        env->SetStaticObjectField(cls, fid, jval);
        clear_exc(env);
        env->DeleteLocalRef(jval);
    }
}

static void set_build_device_prop(JNIEnv *env, const char *dev_name) noexcept {
    jclass build_cls = env->FindClass("android/os/Build");
    if (!clear_exc(env) && build_cls != nullptr) {
        set_static_string_field(env, build_cls, "DEVICE", dev_name);
        env->DeleteLocalRef(build_cls);
    }
}

static bool init_leica50_static_tables(JNIEnv *env, jclass leica50_cls) noexcept {
    jfieldID wm_fid = env->GetStaticFieldID(leica50_cls, "sWatermarkMap", "Landroid/util/SparseArray;");
    jfieldID sr_fid = env->GetStaticFieldID(leica50_cls, "sStreetRanges", "Ljava/util/List;");
    jfieldID cup_fid = env->GetStaticFieldID(leica50_cls, "sCupEvs", "[I");
    if (clear_exc(env) || wm_fid == nullptr || sr_fid == nullptr || cup_fid == nullptr) {
        return false;
    }

    // 1. Native Leica Watermark & Film Frame Brand -> "XIAOMI MIX 4"
    jclass sa_cls = env->FindClass("android/util/SparseArray");
    jclass str_cls = env->FindClass("java/lang/String");
    if (clear_exc(env) || sa_cls == nullptr || str_cls == nullptr) {
        return false;
    }
    jmethodID sa_ctor = env->GetMethodID(sa_cls, "<init>", "()V");
    jmethodID sa_put = env->GetMethodID(sa_cls, "put", "(ILjava/lang/Object;)V");
    if (clear_exc(env) || sa_ctor == nullptr || sa_put == nullptr) {
        return false;
    }
    jobject wm_map = env->NewObject(sa_cls, sa_ctor);
    jobjectArray brand_arr = env->NewObjectArray(2, str_cls, nullptr);
    jstring s_xiaomi = env->NewStringUTF("XIAOMI");
    jstring s_mix4 = env->NewStringUTF("MIX 4");
    if (clear_exc(env) || wm_map == nullptr || brand_arr == nullptr || s_xiaomi == nullptr || s_mix4 == nullptr) {
        return false;
    }
    env->SetObjectArrayElement(brand_arr, 0, s_xiaomi);
    env->SetObjectArrayElement(brand_arr, 1, s_mix4);
    if (clear_exc(env)) {
        return false;
    }
    for (jint region_key = 0; region_key <= 2; ++region_key) {
        env->CallVoidMethod(wm_map, sa_put, region_key, brand_arr);
        if (clear_exc(env)) {
            return false;
        }
    }

    // 2. Street Photography / Fastshot hyperfocal distance ranges (mm)
    jclass al_cls = env->FindClass("java/util/ArrayList");
    jclass int_cls = env->FindClass("java/lang/Integer");
    jclass rng_cls = env->FindClass("android/util/Range");
    if (clear_exc(env) || al_cls == nullptr || int_cls == nullptr || rng_cls == nullptr) {
        return false;
    }
    jmethodID al_ctor = env->GetMethodID(al_cls, "<init>", "()V");
    jmethodID al_add = env->GetMethodID(al_cls, "add", "(Ljava/lang/Object;)Z");
    jmethodID int_vo = env->GetStaticMethodID(int_cls, "valueOf", "(I)Ljava/lang/Integer;");
    jmethodID rng_ctor = env->GetMethodID(
        rng_cls, "<init>", "(Ljava/lang/Comparable;Ljava/lang/Comparable;)V");
    if (clear_exc(env) || al_ctor == nullptr || al_add == nullptr || int_vo == nullptr || rng_ctor == nullptr) {
        return false;
    }
    jobject street_list = env->NewObject(al_cls, al_ctor);
    if (clear_exc(env) || street_list == nullptr) {
        return false;
    }
    static constexpr jint kStreetPairs[3][2] = {{49, 75}, {85, 200}, {185, 3207}};
    for (const auto &pair : kStreetPairs) {
        jobject lo = env->CallStaticObjectMethod(int_cls, int_vo, pair[0]);
        jobject hi = env->CallStaticObjectMethod(int_cls, int_vo, pair[1]);
        if (clear_exc(env) || lo == nullptr || hi == nullptr) {
            return false;
        }
        jobject rng = env->NewObject(rng_cls, rng_ctor, lo, hi);
        if (clear_exc(env) || rng == nullptr) {
            return false;
        }
        (void)env->CallBooleanMethod(street_list, al_add, rng);
        if (clear_exc(env)) {
            return false;
        }
    }

    // 3. MIX 4 under-display front camera (CUP) 7-frame EV table
    static constexpr jint kOdinCupEvs[7] = {0, 0, 0, 0, 0, -12, -24};
    jintArray cup_arr = env->NewIntArray(7);
    if (clear_exc(env) || cup_arr == nullptr) {
        return false;
    }
    env->SetIntArrayRegion(cup_arr, 0, 7, kOdinCupEvs);
    if (clear_exc(env)) {
        return false;
    }

    env->SetStaticObjectField(leica50_cls, wm_fid, wm_map);
    env->SetStaticObjectField(leica50_cls, sr_fid, street_list);
    env->SetStaticObjectField(leica50_cls, cup_fid, cup_arr);
    return !clear_exc(env);
}

static void ensure_mitheme_mm(JNIEnv *env, jobject app, jobject app_cl) noexcept {
    jclass mt_cls = load_app_class(env, app_cl, "com.android.camera2.compat.theme.MiThemeCompat");
    jclass mm_cls = load_app_class(env, app_cl, "com.android.camera2.compat.theme.custom.mm.MiThemeCompatMM");
    if (mt_cls == nullptr || mm_cls == nullptr) {
        return;
    }
    jfieldID impl_fid = env->GetStaticFieldID(
        mt_cls, "IMPL", "Lcom/android/camera2/compat/theme/MiThemeInterface;");
    if (clear_exc(env) || impl_fid == nullptr) {
        return;
    }
    jobject cur_impl = env->GetStaticObjectField(mt_cls, impl_fid);
    if (!clear_exc(env) && cur_impl != nullptr && env->IsInstanceOf(cur_impl, mm_cls)) {
        return;
    }
    jmethodID mm_ctor = env->GetMethodID(mm_cls, "<init>", "()V");
    jmethodID mm_create = env->GetMethodID(mm_cls, "create", "(Landroid/content/Context;)V");
    if (clear_exc(env) || mm_ctor == nullptr || mm_create == nullptr) {
        return;
    }
    jobject mm_obj = env->NewObject(mm_cls, mm_ctor);
    if (clear_exc(env) || mm_obj == nullptr) {
        return;
    }
    env->CallVoidMethod(mm_obj, mm_create, app);
    if (!clear_exc(env)) {
        env->SetStaticObjectField(mt_cls, impl_fid, mm_obj);
        clear_exc(env);
    }
}

static inline uint8_t clamp_u8(int v) noexcept {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline float clamp_f(float v, float lo, float hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

struct CpuAlgoLut {
    float srgb_to_lin[256];
    uint8_t lin_to_srgb[4096];
    bool initialized;
};

static CpuAlgoLut g_lut{};

static void ensure_cpu_algo_luts() noexcept {
    if (g_lut.initialized) {
        return;
    }
    for (int i = 0; i < 256; ++i) {
        const float x = static_cast<float>(i) / 255.0f;
        g_lut.srgb_to_lin[i] = (x <= 0.04045f)
            ? (x / 12.92f)
            : std::pow((x + 0.055f) / 1.055f, 2.4f);
    }
    for (int i = 0; i < 4096; ++i) {
        const float x = static_cast<float>(i) / 4095.0f;
        const float s = (x <= 0.0031308f)
            ? (12.92f * x)
            : (1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f);
        g_lut.lin_to_srgb[i] = clamp_u8(static_cast<int>(s * 255.0f + 0.5f));
    }
    g_lut.initialized = true;
}

static inline uint8_t lin_to_srgb_fast(float lin) noexcept {
    if (lin <= 0.0f) return 0;
    if (lin >= 1.0f) return 255;
    const int idx = static_cast<int>(lin * 4095.0f + 0.5f);
    return g_lut.lin_to_srgb[idx < 0 ? 0 : (idx > 4095 ? 4095 : idx)];
}

static bool load_optional_awb_cal(float &rg, float &gg, float &bg) noexcept {
    FILE *fp = std::fopen("/data/adb/odin_ctrl/awb_cal.conf", "re");
    if (fp == nullptr) {
        return false;
    }
    float r = 1.0f, g = 1.0f, b = 1.0f;
    const int n = std::fscanf(fp, "%f %f %f", &r, &g, &b);
    std::fclose(fp);
    if (n != 3) {
        return false;
    }
    if (r < 0.80f || r > 1.35f || g < 0.80f || g > 1.35f || b < 0.80f || b > 1.35f) {
        return false;
    }
    rg *= r;
    gg *= g;
    bg *= b;
    return true;
}

struct ChromaWorkerArgs {
    const uint8_t *u_src;
    const uint8_t *v_src;
    uint8_t *u_dst;
    uint8_t *v_dst;
    int cw;
    int ch;
    int y0;
    int y1;
    int thresh;
};

static void *chroma_denoise_worker(void *raw) noexcept {
    const auto *a = static_cast<const ChromaWorkerArgs *>(raw);
    const int cw = a->cw;
    const int ch = a->ch;
    const int th = a->thresh;
    for (int cy = a->y0; cy < a->y1; ++cy) {
        if (cy < 2 || cy >= ch - 2) {
            std::memcpy(a->u_dst + static_cast<size_t>(cy) * cw,
                        a->u_src + static_cast<size_t>(cy) * cw,
                        static_cast<size_t>(cw));
            std::memcpy(a->v_dst + static_cast<size_t>(cy) * cw,
                        a->v_src + static_cast<size_t>(cy) * cw,
                        static_cast<size_t>(cw));
            continue;
        }
        const uint8_t *ur = a->u_src + static_cast<size_t>(cy) * cw;
        const uint8_t *vr = a->v_src + static_cast<size_t>(cy) * cw;
        uint8_t *ud = a->u_dst + static_cast<size_t>(cy) * cw;
        uint8_t *vd = a->v_dst + static_cast<size_t>(cy) * cw;
        ud[0] = ur[0]; ud[1] = ur[1];
        vd[0] = vr[0]; vd[1] = vr[1];
        for (int cx = 2; cx < cw - 2; ++cx) {
            const int u0 = ur[cx];
            const int v0 = vr[cx];
            int usum = u0 * 2, vsum = v0 * 2, wsum = 2;
            for (int dy = -2; dy <= 2; ++dy) {
                const uint8_t *us = a->u_src + static_cast<size_t>(cy + dy) * cw;
                const uint8_t *vs = a->v_src + static_cast<size_t>(cy + dy) * cw;
                for (int dx = -2; dx <= 2; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    const int un = us[cx + dx];
                    const int vn = vs[cx + dx];
                    const int diff = std::abs(un - u0) + std::abs(vn - v0);
                    if (diff < th) {
                        const int wt = (th - diff);
                        usum += un * wt;
                        vsum += vn * wt;
                        wsum += wt;
                    }
                }
            }
            ud[cx] = static_cast<uint8_t>((usum + (wsum >> 1)) / wsum);
            vd[cx] = static_cast<uint8_t>((vsum + (wsum >> 1)) / wsum);
        }
        ud[cw - 2] = ur[cw - 2]; ud[cw - 1] = ur[cw - 1];
        vd[cw - 2] = vr[cw - 2]; vd[cw - 1] = vr[cw - 1];
    }
    return nullptr;
}

struct LumaAwbWorkerArgs {
    const uint8_t *y_src;
    const uint8_t *u_src;
    const uint8_t *v_src;
    uint8_t *y_dst;
    uint8_t *u_dst;
    uint8_t *v_dst;
    const uint8_t *y_lut;
    int w;
    int h;
    int cy0;
    int cy1;
    int y_thresh_base;
    int y_thresh_shadow;
    float gain_r;
    float gain_g;
    float gain_b;
    float mc_strength;
};

static void *luma_awb_worker(void *raw) noexcept {
    const auto *a = static_cast<const LumaAwbWorkerArgs *>(raw);
    const int w = a->w;
    const int h = a->h;
    const int cw = w >> 1;
    const bool apply_awb =
        (std::fabs(a->gain_r - 1.0f) > 0.005f) ||
        (std::fabs(a->gain_g - 1.0f) > 0.005f) ||
        (std::fabs(a->gain_b - 1.0f) > 0.005f);

    for (int cy = a->cy0; cy < a->cy1; ++cy) {
        const int y_even = cy << 1;
        const int y_odd = y_even + 1;
        const uint8_t *ur = a->u_src + static_cast<size_t>(cy) * cw;
        const uint8_t *vr = a->v_src + static_cast<size_t>(cy) * cw;
        uint8_t *ud = a->u_dst + static_cast<size_t>(cy) * cw;
        uint8_t *vd = a->v_dst + static_cast<size_t>(cy) * cw;

        const uint8_t *yr0 = a->y_src + static_cast<size_t>(y_even) * w;
        const uint8_t *yr1 = a->y_src + static_cast<size_t>(y_odd) * w;
        uint8_t *yd0 = a->y_dst + static_cast<size_t>(y_even) * w;
        uint8_t *yd1 = a->y_dst + static_cast<size_t>(y_odd) * w;

        const uint8_t *yp0 = (y_even > 0) ? (yr0 - w) : yr0;
        const uint8_t *yn1 = (y_odd + 1 < h) ? (yr1 + w) : yr1;

        for (int cx = 0; cx < cw; ++cx) {
            const int x0 = cx << 1;
            const int x1 = x0 + 1;
            const int u_in = static_cast<int>(ur[cx]) - 128;
            const int v_in = static_cast<int>(vr[cx]) - 128;

            int y_vals[4];
            const int xs[4] = {x0, x1, x0, x1};
            const uint8_t *rows_prev[4] = {yp0, yp0, yr0, yr0};
            const uint8_t *rows_cur[4] = {yr0, yr0, yr1, yr1};
            const uint8_t *rows_next[4] = {yr1, yr1, yn1, yn1};

            for (int k = 0; k < 4; ++k) {
                const int px = xs[k];
                const int xm = (px > 0) ? (px - 1) : 0;
                const int xp = (px + 1 < w) ? (px + 1) : (w - 1);
                const int yc = rows_cur[k][px];
                const int th = (yc < 72) ? a->y_thresh_shadow : a->y_thresh_base;

                const int nb[8] = {
                    rows_prev[k][xm], rows_prev[k][px], rows_prev[k][xp],
                    rows_cur[k][xm],                    rows_cur[k][xp],
                    rows_next[k][xm], rows_next[k][px], rows_next[k][xp],
                };
                int sum = yc * 4;
                int wsum = 4;
                for (int i = 0; i < 8; ++i) {
                    const int d = std::abs(nb[i] - yc);
                    if (d < th) {
                        const int wt = (th - d);
                        sum += nb[i] * wt;
                        wsum += wt;
                    }
                }
                int yd = (sum + (wsum >> 1)) / wsum;
                // Subtle midtone micro-contrast to preserve crisp micro-texture after denoise
                if (yc >= 40 && yc <= 212) {
                    const int local_mean = (sum - yc * 4 + yd * 4) / wsum;
                    int detail = static_cast<int>((static_cast<float>(yc - local_mean)) * a->mc_strength);
                    if (detail > 8) detail = 8;
                    else if (detail < -8) detail = -8;
                    yd += detail;
                }
                yd = yd < 0 ? 0 : (yd > 255 ? 255 : yd);
                y_vals[k] = a->y_lut[yd];
            }

            if (!apply_awb) {
                yd0[x0] = static_cast<uint8_t>(y_vals[0]);
                yd0[x1] = static_cast<uint8_t>(y_vals[1]);
                yd1[x0] = static_cast<uint8_t>(y_vals[2]);
                yd1[x1] = static_cast<uint8_t>(y_vals[3]);
                ud[cx] = ur[cx];
                vd[cx] = vr[cx];
            } else {
                const int cr_r = static_cast<int>(1.402f * v_in);
                const int cg_uv = static_cast<int>(-0.344136f * u_in - 0.714136f * v_in);
                const int cb_u = static_cast<int>(1.772f * u_in);
                float r_acc = 0.0f, g_acc = 0.0f, b_acc = 0.0f;
                for (int k = 0; k < 4; ++k) {
                    const int yy = y_vals[k];
                    const uint8_t r8 = clamp_u8(yy + cr_r);
                    const uint8_t g8 = clamp_u8(yy + cg_uv);
                    const uint8_t b8 = clamp_u8(yy + cb_u);
                    const float r_out = lin_to_srgb_fast(g_lut.srgb_to_lin[r8] * a->gain_r);
                    const float g_out = lin_to_srgb_fast(g_lut.srgb_to_lin[g8] * a->gain_g);
                    const float b_out = lin_to_srgb_fast(g_lut.srgb_to_lin[b8] * a->gain_b);
                    const int y_new = static_cast<int>(0.299f * r_out + 0.587f * g_out + 0.114f * b_out + 0.5f);
                    uint8_t *dst_row = (k < 2) ? yd0 : yd1;
                    dst_row[xs[k]] = clamp_u8(y_new);
                    r_acc += r_out;
                    g_acc += g_out;
                    b_acc += b_out;
                }
                const float rm = r_acc * 0.25f;
                const float gm = g_acc * 0.25f;
                const float bm = b_acc * 0.25f;
                const int u_new = static_cast<int>(-0.168736f * rm - 0.331264f * gm + 0.5f * bm + 128.5f);
                const int v_new = static_cast<int>(0.5f * rm - 0.418688f * gm - 0.081312f * bm + 128.5f);
                ud[cx] = clamp_u8(u_new);
                vd[cx] = clamp_u8(v_new);
            }
        }
    }
    return nullptr;
}

static void JNICALL native_on_process_i420(JNIEnv *env, jclass, jobject param) {
    if (param == nullptr || env->PushLocalFrame(32) < 0) {
        clear_exc(env);
        return;
    }

    jclass param_cls = env->GetObjectClass(param);
    if (clear_exc(env) || param_cls == nullptr) {
        env->PopLocalFrame(nullptr);
        return;
    }
    jmethodID get_orig = env->GetMethodID(
        param_cls, "getOriginImage", "()Lcom/android/camera2/compat/theme/custom/cv/cvwatermark/I420Image;");
    jmethodID get_iso = env->GetMethodID(param_cls, "getIso", "()I");
    if (clear_exc(env) || get_orig == nullptr || get_iso == nullptr) {
        env->PopLocalFrame(nullptr);
        return;
    }

    jobject origin = env->CallObjectMethod(param, get_orig);
    jint iso = env->CallIntMethod(param, get_iso);
    if (clear_exc(env) || origin == nullptr) {
        env->PopLocalFrame(nullptr);
        return;
    }

    jclass img_cls = env->GetObjectClass(origin);
    jmethodID get_w = env->GetMethodID(img_cls, "getWidth", "()I");
    jmethodID get_h = env->GetMethodID(img_cls, "getHeight", "()I");
    jmethodID get_yuv = env->GetMethodID(img_cls, "getYuvData", "()[B");
    if (clear_exc(env) || get_w == nullptr || get_h == nullptr || get_yuv == nullptr) {
        env->PopLocalFrame(nullptr);
        return;
    }

    const int w = static_cast<int>(env->CallIntMethod(origin, get_w));
    const int h = static_cast<int>(env->CallIntMethod(origin, get_h));
    auto jdata = static_cast<jbyteArray>(env->CallObjectMethod(origin, get_yuv));
    if (clear_exc(env) || jdata == nullptr || w < 1200 || h < 900 || (w & 1) != 0 || (h & 1) != 0) {
        env->PopLocalFrame(nullptr);
        return;
    }

    const int64_t y_sz = static_cast<int64_t>(w) * h;
    const int cw = w >> 1;
    const int ch = h >> 1;
    const int64_t uv_sz = static_cast<int64_t>(cw) * ch;
    const int64_t total_sz = y_sz + uv_sz * 2;
    if (env->GetArrayLength(jdata) < total_sz) {
        env->PopLocalFrame(nullptr);
        return;
    }

    auto *yuv = reinterpret_cast<uint8_t *>(env->GetByteArrayElements(jdata, nullptr));
    if (clear_exc(env) || yuv == nullptr) {
        env->PopLocalFrame(nullptr);
        return;
    }

    ensure_cpu_algo_luts();
    uint8_t *y_plane = yuv;
    uint8_t *u_plane = yuv + y_sz;
    uint8_t *v_plane = u_plane + uv_sz;

    // Pass 1: Fast 4x4 subsampled scene histogram & MIX 4 resin-lens yellow-green cast analysis
    uint32_t hist[256] = {};
    uint32_t hist_total = 0;
    double sum_lr = 0.0, sum_lg = 0.0, sum_lb = 0.0;
    uint32_t neut_cnt = 0;
    uint32_t mono_cnt = 0, samp_cnt = 0;
    for (int cy = 0; cy < ch; cy += 2) {
        const uint8_t *yr = y_plane + static_cast<size_t>(cy << 1) * w;
        const uint8_t *ur = u_plane + static_cast<size_t>(cy) * cw;
        const uint8_t *vr = v_plane + static_cast<size_t>(cy) * cw;
        for (int cx = 0; cx < cw; cx += 2) {
            const int yy = yr[cx << 1];
            hist[yy]++;
            hist_total++;
            const int u_in = static_cast<int>(ur[cx]) - 128;
            const int v_in = static_cast<int>(vr[cx]) - 128;
            {
                const int du = u_in < 0 ? -u_in : u_in;
                const int dv = v_in < 0 ? -v_in : v_in;
                ++samp_cnt;
                if (du + dv <= 6) {
                    ++mono_cnt;
                }
            }
            const uint8_t r8 = clamp_u8(yy + static_cast<int>(1.402f * v_in));
            const uint8_t g8 = clamp_u8(yy - static_cast<int>(0.344136f * u_in + 0.714136f * v_in));
            const uint8_t b8 = clamp_u8(yy + static_cast<int>(1.772f * u_in));
            const float lr = g_lut.srgb_to_lin[r8];
            const float lg = g_lut.srgb_to_lin[g8];
            const float lb = g_lut.srgb_to_lin[b8];
            const float lum = 0.2126f * lr + 0.7152f * lg + 0.0722f * lb;
            const float cmax = lr > lg ? (lr > lb ? lr : lb) : (lg > lb ? lg : lb);
            const float cmin = lr < lg ? (lr < lb ? lr : lb) : (lg < lb ? lg : lb);
            if (lum > 0.12f && lum < 0.90f && cmax > 0.01f && ((cmax - cmin) / cmax) < 0.35f) {
                sum_lr += lr;
                sum_lg += lg;
                sum_lb += lb;
                neut_cnt++;
            }
        }
    }

    int p20 = 40, p50 = 110;
    if (hist_total > 0) {
        const uint32_t t20 = hist_total / 5;
        const uint32_t t50 = hist_total / 2;
        uint32_t acc = 0;
        bool got20 = false;
        for (int i = 0; i < 256; ++i) {
            acc += hist[i];
            if (!got20 && acc >= t20) {
                p20 = i;
                got20 = true;
            }
            if (acc >= t50) {
                p50 = i;
                break;
            }
        }
    }

    // Resin-lens yellowing auto AWB gains (bounded to preserve intentional Leica scene mood)
    const bool mono_scene =
        (samp_cnt > 0 && (uint64_t)mono_cnt * 100ULL >= (uint64_t)samp_cnt * 90ULL);

    float gain_r = 1.0f, gain_g = 1.0f, gain_b = 1.0f;
    if (!mono_scene) {
    if (neut_cnt >= 64) {
        const float ar = static_cast<float>(sum_lr / neut_cnt);
        const float ag = static_cast<float>(sum_lg / neut_cnt);
        const float ab = static_cast<float>(sum_lb / neut_cnt);
        if (ar > 0.05f && ag > 0.05f && ab > 0.05f) {
            const float gray = 0.2126f * ar + 0.7152f * ag + 0.0722f * ab;
            const float raw_rg = gray / ar;
            const float raw_gg = gray / ag;
            const float raw_bg = gray / ab;
            // Dampen slightly if strong warm intent; compensate yellow/green shift up to 75%
            const float damp = (ab < ar * 0.78f) ? 0.45f : 0.75f;
            gain_r = clamp_f(1.0f + (raw_rg - 1.0f) * damp, 0.95f, 1.03f);
            gain_g = clamp_f(1.0f + (raw_gg - 1.0f) * damp, 0.96f, 1.02f);
            gain_b = clamp_f(1.0f + (raw_bg - 1.0f) * damp, 1.00f, 1.20f);
        }
    } else {
        // Gentle baseline resin-lens UV-yellowing neutralization when neutral pixels are scarce
        gain_b = 1.04f;
    }
        (void)load_optional_awb_cal(gain_r, gain_g, gain_b);
    }

    // Filmic Shadow Lift + Highlight Shoulder LUT (pins deep black <= 8, smoothly recovers dark areas)
    uint8_t y_lut[256];
    float lift_strength = 0.08f;
    if (p20 < 48 || p50 < 95) {
        lift_strength = 0.16f;
    } else if (p20 < 72 || p50 < 120) {
        lift_strength = 0.12f;
    }
    for (int i = 0; i < 256; ++i) {
        if (i <= 8) {
            y_lut[i] = static_cast<uint8_t>(i);
            continue;
        }
        float v = static_cast<float>(i);
        if (i < 128) {
            const float t = static_cast<float>(i - 8) / 120.0f;
            const float bell = t * (1.0f - t) * 4.0f;
            v += 28.0f * lift_strength * bell * 2.5f;
        }
        if (i > 224) {
            const float over = static_cast<float>(i - 224) / 31.0f;
            v -= 4.0f * over * over;
        }
        y_lut[i] = clamp_u8(static_cast<int>(v + 0.5f));
    }

    // ISO-adaptive edge-preserving thresholds
    int iso_clamped = iso < 50 ? 50 : (iso > 3200 ? 3200 : iso);
    int chroma_th = 10 + (iso_clamped * 14) / 1600;
    if (chroma_th > 26) chroma_th = 26;
    int y_th_base = 8 + (iso_clamped * 10) / 1600;
    if (y_th_base > 20) y_th_base = 20;
    int y_th_shadow = y_th_base + 7;

    constexpr int kThreads = 4;
    auto *u_clean = static_cast<uint8_t *>(std::malloc(static_cast<size_t>(uv_sz)));
    auto *v_clean = static_cast<uint8_t *>(std::malloc(static_cast<size_t>(uv_sz)));
    auto *y_src_copy = static_cast<uint8_t *>(std::malloc(static_cast<size_t>(y_sz)));
    if (u_clean != nullptr && v_clean != nullptr && y_src_copy != nullptr) {
        // Pass 2: 4-thread edge-preserving 5x5 chroma denoise
        ChromaWorkerArgs cargs[kThreads]{};
        pthread_t ctids[kThreads]{};
        for (int t = 0; t < kThreads; ++t) {
            const int y0 = (ch * t) / kThreads;
            const int y1 = (ch * (t + 1)) / kThreads;
            cargs[t] = {u_plane, v_plane, u_clean, v_clean, cw, ch, y0, y1, chroma_th};
            if (t < kThreads - 1) {
                (void)::pthread_create(&ctids[t], nullptr, &chroma_denoise_worker, &cargs[t]);
            }
        }
        (void)chroma_denoise_worker(&cargs[kThreads - 1]);
        for (int t = 0; t < kThreads - 1; ++t) {
            (void)::pthread_join(ctids[t], nullptr);
        }

        // Pass 3: 4-thread fused luma denoise + micro-contrast + shadow lift + linear-light AWB
        std::memcpy(y_src_copy, y_plane, static_cast<size_t>(y_sz));
        LumaAwbWorkerArgs largs[kThreads]{};
        pthread_t ltids[kThreads]{};
        for (int t = 0; t < kThreads; ++t) {
            const int cy0 = (ch * t) / kThreads;
            const int cy1 = (ch * (t + 1)) / kThreads;
            largs[t] = {
                y_src_copy, u_clean, v_clean, y_plane, u_plane, v_plane,
                y_lut, w, h, cy0, cy1, y_th_base, y_th_shadow, gain_r, gain_g, gain_b, 0.14f,
            };
            if (t < kThreads - 1) {
                (void)::pthread_create(&ltids[t], nullptr, &luma_awb_worker, &largs[t]);
            }
        }
        (void)luma_awb_worker(&largs[kThreads - 1]);
        for (int t = 0; t < kThreads - 1; ++t) {
            (void)::pthread_join(ltids[t], nullptr);
        }
    }
    std::free(y_src_copy);
    std::free(v_clean);
    std::free(u_clean);

    env->ReleaseByteArrayElements(jdata, reinterpret_cast<jbyte *>(yuv), 0);
    env->PopLocalFrame(nullptr);
}

static void ensure_algo_parallel_ready(JNIEnv *env, jobject app_cl, jclass dif_cls, jobject dif_obj) noexcept {
    jclass ac_cls = load_app_class(env, app_cl, "d.c.a.l6.a");
    if (ac_cls == nullptr) {
        return;
    }
    jmethodID ac_inst = env->GetStaticMethodID(ac_cls, "a", "()Ld/c/a/l6/a;");
    jmethodID ac_get_binder = env->GetMethodID(ac_cls, "c", "(Z)Ld/c/a/e4$b;");
    jmethodID ac_start = env->GetMethodID(ac_cls, "e", "()V");
    if (clear_exc(env) || !ac_inst || !ac_get_binder || !ac_start) {
        return;
    }
    jobject ac_obj = env->CallStaticObjectMethod(ac_cls, ac_inst);
    if (clear_exc(env) || ac_obj == nullptr) {
        return;
    }
    jobject binder = env->CallObjectMethod(ac_obj, ac_get_binder, JNI_FALSE);
    if (!clear_exc(env) && binder != nullptr) {
        env->DeleteLocalRef(binder);
        return;
    }

    // Initialize ImagePool & HalPoolInstance skipped by CameraAppImpl.attachBaseContext before DIF swap
    jint max_wait = 0;
    if (jclass app_cls = load_app_class(env, app_cl, "com.android.camera.CameraAppImpl")) {
        jfieldID c_fid = env->GetStaticFieldID(app_cls, "c", "I");
        if (!clear_exc(env) && c_fid != nullptr) {
            max_wait = env->GetStaticIntField(app_cls, c_fid);
            clear_exc(env);
        }
        env->DeleteLocalRef(app_cls);
    }
    auto get_dif_int = [&](const char *mname, jint fallback) -> jint {
        jmethodID mid = env->GetMethodID(dif_cls, mname, "()I");
        if (clear_exc(env) || mid == nullptr) return fallback;
        jint v = env->CallIntMethod(dif_obj, mid);
        return clear_exc(env) ? fallback : v;
    };
    const jint acq_cnt = get_dif_int("g9", 30);
    const jint deq_cnt = get_dif_int("i9", 4);
    const jint hal_acq = get_dif_int("S8", 24);
    const jint hal_deq = get_dif_int("T8", 4);

    if (jclass pool_cls = load_app_class(env, app_cl, "com.xiaomi.camera.imagecodec.ImagePool")) {
        jmethodID p_inst = env->GetStaticMethodID(
            pool_cls, "getInstance", "()Lcom/xiaomi/camera/imagecodec/ImagePool;");
        jmethodID p_hal = env->GetStaticMethodID(
            pool_cls, "getHalPoolInstance", "()Lcom/xiaomi/camera/imagecodec/ImagePool;");
        jmethodID p_init = env->GetMethodID(pool_cls, "init", "(III)V");
        if (!clear_exc(env) && p_inst && p_hal && p_init) {
            if (jobject p1 = env->CallStaticObjectMethod(pool_cls, p_inst)) {
                env->CallVoidMethod(p1, p_init, acq_cnt, deq_cnt, max_wait);
                clear_exc(env);
                env->DeleteLocalRef(p1);
            }
            clear_exc(env);
            if (jobject p2 = env->CallStaticObjectMethod(pool_cls, p_hal)) {
                env->CallVoidMethod(p2, p_init, hal_acq, hal_deq, max_wait);
                clear_exc(env);
                env->DeleteLocalRef(p2);
            }
            clear_exc(env);
        }
        env->DeleteLocalRef(pool_cls);
    }

    env->CallVoidMethod(ac_obj, ac_start);
    clear_exc(env);
}

static void install_odin_leica_processor(JNIEnv *env, jobject app_cl, jobject bridge_cl) noexcept {
    jclass wm_cls = load_app_class(
        env, app_cl, "com.android.camera2.compat.theme.custom.cv.cvwatermark.CVWatermark");
    jclass proc_cls = load_app_class(env, bridge_cl, "odin.bridge.OdinLeicaProcessor");
    if (wm_cls == nullptr || proc_cls == nullptr) {
        return;
    }

    jfieldID inst_fid = env->GetStaticFieldID(
        wm_cls, "sCvWatermark", "Lcom/android/camera2/compat/theme/custom/cv/cvwatermark/ICvWatermark;");
    if (clear_exc(env) || inst_fid == nullptr) {
        return;
    }
    jobject cur_inst = env->GetStaticObjectField(wm_cls, inst_fid);
    if (clear_exc(env)) {
        return;
    }
    if (cur_inst != nullptr && env->IsInstanceOf(cur_inst, proc_cls)) {
        return;
    }

    static const JNINativeMethod kProcMethods[] = {
        {
            "onProcessI420",
            "(Lcom/android/camera2/compat/theme/custom/cv/cvwatermark/CvWatermarkParam;)V",
            reinterpret_cast<void *>(&native_on_process_i420),
        },
    };
    if (env->RegisterNatives(proc_cls, kProcMethods, 1) != JNI_OK || clear_exc(env)) {
        return;
    }

    jmethodID proc_ctor = env->GetMethodID(proc_cls, "<init>", "()V");
    if (clear_exc(env) || proc_ctor == nullptr) {
        return;
    }
    jobject proc_obj = env->NewObject(proc_cls, proc_ctor);
    if (clear_exc(env) || proc_obj == nullptr) {
        return;
    }
    env->SetStaticObjectField(wm_cls, inst_fid, proc_obj);
    clear_exc(env);
}

static void set_static_int_if_exists(JNIEnv *env, jclass cls, const char *name, jint val) noexcept {
    jfieldID fid = env->GetStaticFieldID(cls, name, "I");
    if (!clear_exc(env) && fid != nullptr) {
        env->SetStaticIntField(cls, fid, val);
        clear_exc(env);
    }
}

static bool apply_leica50_camera_bridge(
    JNIEnv *env, jobject app, jobject app_cl, jobject bridge_cl, bool with_theme) noexcept {
    jclass dif_cls = load_app_class(env, app_cl, "d.i.a.b");
    if (dif_cls == nullptr) {
        return false;
    }
    jclass common_cls = load_app_class(env, app_cl, kLeica50CommonDotName);
    if (common_cls == nullptr) {
        return false;
    }
    jmethodID f2_mid = env->GetStaticMethodID(dif_cls, "f2", "()Ld/i/a/b;");
    jfieldID z_fid = env->GetFieldID(dif_cls, "z", kLeica50CommonDesc);
    if (clear_exc(env) || f2_mid == nullptr || z_fid == nullptr) {
        return false;
    }
    jobject dif_obj = env->CallStaticObjectMethod(dif_cls, f2_mid);
    if (clear_exc(env) || dif_obj == nullptr) {
        return false;
    }

    jclass leica50_cls = load_app_class(env, bridge_cl, "odin.bridge.OdinLeica50");
    if (leica50_cls == nullptr) {
        return false;
    }

    jobject cur_z = env->GetObjectField(dif_obj, z_fid);
    if (clear_exc(env)) {
        return false;
    }
    if (cur_z == nullptr || !env->IsInstanceOf(cur_z, leica50_cls)) {
        if (!init_leica50_static_tables(env, leica50_cls)) {
            return false;
        }
        jmethodID ctor_mid = env->GetMethodID(leica50_cls, "<init>", "()V");
        if (clear_exc(env) || ctor_mid == nullptr) {
            return false;
        }
        jobject new_dev = env->NewObject(leica50_cls, ctor_mid);
        if (clear_exc(env) || new_dev == nullptr) {
            return false;
        }
        env->SetObjectField(dif_obj, z_fid, new_dev);
        if (clear_exc(env)) {
            return false;
        }
        // Restore real device identity after bypassing ishtar's pruned ClassDeobfuscator map
        set_build_device_prop(env, "odin");
        set_static_string_field(env, dif_cls, "a", "odin");
        if (jclass dev_cls = load_app_class(env, app_cl, "d.i.a.c")) {
            set_static_string_field(env, dev_cls, "a", "odin");
            env->DeleteLocalRef(dev_cls);
        }
        // DataItemFeature.<clinit> caches rear-camera count in static int n (k2() checks n >= 3 for SAT)
        set_static_int_if_exists(env, dif_cls, "n", 3);
        // Flush any lazy caches computed on DataItemFeature before z swap
        static constexpr const char *kStrCacheFields[] = {"q", "r", "s", "t"};
        for (const char *sf : kStrCacheFields) {
            clear_obj_field_if_exists(env, dif_cls, dif_obj, sf, "Ljava/lang/String;");
        }
        static constexpr const char *kBoolCacheFields[] = {"u", "v", "w", "x", "y"};
        for (const char *bf : kBoolCacheFields) {
            clear_obj_field_if_exists(env, dif_cls, dif_obj, bf, "Ljava/lang/Boolean;");
        }
        clear_static_obj_field_if_exists(env, dif_cls, "m", "Ljava/lang/Float;");
    }

    if (with_theme) {
        ensure_mitheme_mm(env, app, app_cl);
    }
    ensure_algo_parallel_ready(env, app_cl, dif_cls, dif_obj);
    install_odin_leica_processor(env, app_cl, bridge_cl);
    return true;
}

static bool swap_dif_common_reflect(
    JNIEnv *env, jclass dif_cls, jclass common_cls, jclass odin17u_cls, jobject new_dev) noexcept {
    jclass cls_cls = env->FindClass("java/lang/Class");
    jclass mth_cls = env->FindClass("java/lang/reflect/Method");
    jclass fld_cls = env->FindClass("java/lang/reflect/Field");
    jclass mod_cls = env->FindClass("java/lang/reflect/Modifier");
    if (clear_exc(env) || !cls_cls || !mth_cls || !fld_cls || !mod_cls) {
        return false;
    }

    jmethodID get_mths = env->GetMethodID(cls_cls, "getDeclaredMethods", "()[Ljava/lang/reflect/Method;");
    jmethodID get_flds = env->GetMethodID(cls_cls, "getDeclaredFields", "()[Ljava/lang/reflect/Field;");
    jmethodID m_mods = env->GetMethodID(mth_cls, "getModifiers", "()I");
    jmethodID m_pcount = env->GetMethodID(mth_cls, "getParameterCount", "()I");
    jmethodID m_rtype = env->GetMethodID(mth_cls, "getReturnType", "()Ljava/lang/Class;");
    jmethodID m_set_acc = env->GetMethodID(mth_cls, "setAccessible", "(Z)V");
    jmethodID m_invoke = env->GetMethodID(
        mth_cls, "invoke", "(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;");
    jmethodID f_mods = env->GetMethodID(fld_cls, "getModifiers", "()I");
    jmethodID f_type = env->GetMethodID(fld_cls, "getType", "()Ljava/lang/Class;");
    jmethodID f_set_acc = env->GetMethodID(fld_cls, "setAccessible", "(Z)V");
    jmethodID f_get = env->GetMethodID(fld_cls, "get", "(Ljava/lang/Object;)Ljava/lang/Object;");
    jmethodID f_set = env->GetMethodID(fld_cls, "set", "(Ljava/lang/Object;Ljava/lang/Object;)V");
    jmethodID is_static = env->GetStaticMethodID(mod_cls, "isStatic", "(I)Z");
    if (clear_exc(env) || !get_mths || !get_flds || !m_mods || !m_pcount || !m_rtype ||
        !m_set_acc || !m_invoke || !f_mods || !f_type || !f_set_acc || !f_get || !f_set || !is_static) {
        return false;
    }

    jobject dif_obj = nullptr;
    auto mths = static_cast<jobjectArray>(env->CallObjectMethod(dif_cls, get_mths));
    if (!clear_exc(env) && mths != nullptr) {
        jsize mlen = env->GetArrayLength(mths);
        for (jsize i = 0; i < mlen; ++i) {
            jobject m = env->GetObjectArrayElement(mths, i);
            if (m == nullptr) continue;
            jint mods = env->CallIntMethod(m, m_mods);
            jint pcnt = env->CallIntMethod(m, m_pcount);
            jobject rt = env->CallObjectMethod(m, m_rtype);
            jboolean st = env->CallStaticBooleanMethod(mod_cls, is_static, mods);
            if (!clear_exc(env) && st == JNI_TRUE && pcnt == 0 && rt != nullptr &&
                env->IsSameObject(rt, dif_cls)) {
                env->CallVoidMethod(m, m_set_acc, JNI_TRUE);
                clear_exc(env);
                dif_obj = env->CallObjectMethod(m, m_invoke, nullptr, nullptr);
                clear_exc(env);
                env->DeleteLocalRef(rt);
                env->DeleteLocalRef(m);
                if (dif_obj != nullptr) break;
                continue;
            }
            if (rt) env->DeleteLocalRef(rt);
            env->DeleteLocalRef(m);
        }
    }
    if (dif_obj == nullptr) {
        return false;
    }

    auto flds = static_cast<jobjectArray>(env->CallObjectMethod(dif_cls, get_flds));
    if (clear_exc(env) || flds == nullptr) {
        return false;
    }
    jsize flen = env->GetArrayLength(flds);
    for (jsize i = 0; i < flen; ++i) {
        jobject f = env->GetObjectArrayElement(flds, i);
        if (f == nullptr) continue;
        jint mods = env->CallIntMethod(f, f_mods);
        jobject ft = env->CallObjectMethod(f, f_type);
        jboolean st = env->CallStaticBooleanMethod(mod_cls, is_static, mods);
        if (!clear_exc(env) && st == JNI_FALSE && ft != nullptr && env->IsSameObject(ft, common_cls)) {
            env->CallVoidMethod(f, f_set_acc, JNI_TRUE);
            clear_exc(env);
            jobject cur = env->CallObjectMethod(f, f_get, dif_obj);
            if (!clear_exc(env) && cur != nullptr && env->IsInstanceOf(cur, odin17u_cls)) {
                env->DeleteLocalRef(cur);
                env->DeleteLocalRef(ft);
                env->DeleteLocalRef(f);
                return true;
            }
            if (cur) env->DeleteLocalRef(cur);
            env->CallVoidMethod(f, f_set, dif_obj, new_dev);
            bool ok = !clear_exc(env);
            env->DeleteLocalRef(ft);
            env->DeleteLocalRef(f);
            return ok;
        }
        if (ft) env->DeleteLocalRef(ft);
        env->DeleteLocalRef(f);
    }
    return false;
}

static void apply_camera_17u_bridge(JNIEnv *env) noexcept {
    jobject bridge_cl = g_bridge_loader.load(std::memory_order_acquire);
    jobject app = get_current_application(env);
    jobject app_cl = get_app_classloader(env, app);
    if (bridge_cl == nullptr || app == nullptr || app_cl == nullptr) {
        return;
    }

    // Primary target: official Xiaomi 13 Ultra (ishtar) Android 13 Leica 5.0.000970.1 host APK
    if (apply_leica50_camera_bridge(env, app, app_cl, bridge_cl, /*with_theme=*/true)) {
        return;
    }

    // Legacy fallback: stock MIX 4 V14.0.8.0.TKMCNXM MiuiCamera 4.5
    jclass odin_base_cls = load_app_class(env, app_cl, "com.mi.device.Odin");
    jclass common_cls = load_app_class(env, app_cl, "com.mi.device.Common");
    if (odin_base_cls == nullptr || common_cls == nullptr) {
        return;
    }

    jclass cv_theme_cls = load_app_class(
        env, app_cl, "com.android.camera2.compat.theme.custom.cv.MiThemeCompatImpl");
    jboolean has_cv_theme = (cv_theme_cls != nullptr) ? JNI_TRUE : JNI_FALSE;

    jclass odin17u_cls = load_app_class(env, bridge_cl, "com.mi.device.Odin17U");
    if (odin17u_cls == nullptr) {
        return;
    }
    jfieldID cv_fid = env->GetStaticFieldID(odin17u_cls, "sEnableCvType", "Z");
    if (!clear_exc(env) && cv_fid != nullptr) {
        env->SetStaticBooleanField(odin17u_cls, cv_fid, has_cv_theme);
        clear_exc(env);
    }

    jmethodID ctor_mid = env->GetMethodID(odin17u_cls, "<init>", "()V");
    if (clear_exc(env) || ctor_mid == nullptr) {
        return;
    }
    jobject new_dev = env->NewObject(odin17u_cls, ctor_mid);
    if (clear_exc(env) || new_dev == nullptr) {
        return;
    }

    if (jclass dif_cls = load_app_class(env, app_cl, "OooO0O0.OooO0Oo.OooO00o.OooO00o")) {
        jmethodID dif_inst_mid = env->GetStaticMethodID(
            dif_cls, "o0OOOOoo", "()LOooO0O0/OooO0Oo/OooO00o/OooO00o;");
        jfieldID dev_fid = env->GetFieldID(dif_cls, "OooO0O0", "Lcom/mi/device/Common;");
        if (!clear_exc(env) && dif_inst_mid != nullptr && dev_fid != nullptr) {
            jobject dif_obj = env->CallStaticObjectMethod(dif_cls, dif_inst_mid);
            if (!clear_exc(env) && dif_obj != nullptr) {
                jobject cur_dev = env->GetObjectField(dif_obj, dev_fid);
                if (!clear_exc(env) && cur_dev != nullptr && env->IsInstanceOf(cur_dev, odin17u_cls)) {
                    return;
                }
                env->SetObjectField(dif_obj, dev_fid, new_dev);
                if (!clear_exc(env)) {
                    return;
                }
            }
        }
        (void)swap_dif_common_reflect(env, dif_cls, common_cls, odin17u_cls, new_dev);
    }
}

static void set_static_bool_if_exists(JNIEnv *env, jclass cls, const char *name, jboolean val) noexcept {
    jfieldID fid = env->GetStaticFieldID(cls, name, "Z");
    if (!clear_exc(env) && fid != nullptr) {
        env->SetStaticBooleanField(cls, fid, val);
        clear_exc(env);
    }
}

static void set_static_float_if_exists(JNIEnv *env, jclass cls, const char *name, jfloat val) noexcept {
    jfieldID fid = env->GetStaticFieldID(cls, name, "F");
    if (!clear_exc(env) && fid != nullptr) {
        env->SetStaticFloatField(cls, fid, val);
        clear_exc(env);
    }
}

static void set_obj_float_field(JNIEnv *env, jobject obj, const char *fname, jfloat val) noexcept {
    if (obj == nullptr) return;
    jclass c = env->GetObjectClass(obj);
    if (clear_exc(env) || c == nullptr) return;
    jfieldID fid = env->GetFieldID(c, fname, "F");
    if (!clear_exc(env) && fid != nullptr) {
        env->SetFloatField(obj, fid, val);
        clear_exc(env);
    }
    env->DeleteLocalRef(c);
}

static std::atomic<bool> g_prewarm_done{false};
static std::atomic<bool> g_home_inited{false};
static std::atomic<bool> g_home_idle_done{false};

static void apply_home_hyperspring_bridge(JNIEnv *env) noexcept {
    jobject app = get_current_application(env);
    jobject app_cl = get_app_classloader(env, app);
    if (app_cl == nullptr) {
        return;
    }

    if (jclass dlu_cls = load_app_class(env, app_cl, "com.miui.home.launcher.common.DeviceLevelUtils")) {
        // [Stage A] 0.98f = 0.82f slowed ~19.5% (within 15-25%): RectFSpringAnim period
        // moves toward the 0.38..0.46s sweet spot; still near-critical damping, no overshoot.
        // Aligns window-transition duration to avoid truncation; first frame stays responsive.
        set_static_int_if_exists(env, dlu_cls, "sDeviceLevel", 2);
        set_static_int_if_exists(env, dlu_cls, "sDeviceLevelFromFolme", 2);
        set_static_int_if_exists(env, dlu_cls, "sCpuLevel", 2);
        set_static_int_if_exists(env, dlu_cls, "sGpuLevel", 2);
        set_static_int_if_exists(env, dlu_cls, "sCurrentAnimationRate", 0);  /* 0=flagship full/elegant (RectFSpringAnim 0.45/0.41s); 2=short/snappy (0.32/0.20s) */
        set_static_bool_if_exists(env, dlu_cls, "sAnimationRateUpdated", JNI_TRUE);
        set_static_float_if_exists(env, dlu_cls, "sDeviceLevelTransitionAnimRatio", 0.98f);
        set_static_bool_if_exists(env, dlu_cls, "sChangeTaskViewLayerType", JNI_TRUE);
    }

    if (jclass tadh_cls = load_app_class(env, app_cl, "com.miui.home.recents.TransitionAnimDurationHelper")) {
        jmethodID gi_mid = env->GetStaticMethodID(
            tadh_cls, "getInstance", "()Lcom/miui/home/recents/TransitionAnimDurationHelper;");
        if (!clear_exc(env) && gi_mid != nullptr) {
            jobject tadh_inst = env->CallStaticObjectMethod(tadh_cls, gi_mid);
            if (!clear_exc(env) && tadh_inst != nullptr) {
                set_obj_float_field(env, tadh_inst, "mAnimDurationRatio", 1.0f);  /* final=mAnim*ratio(1.0*0.98); set after getInstance's ctor update to avoid override */
                env->DeleteLocalRef(tadh_inst);
            }
        }
    }
}

static void JNICALL native_on_main_tick(JNIEnv *env, jclass, jint mode) {
    if (env->PushLocalFrame(128) < 0) {
        clear_exc(env);
        return;
    }
    if (mode == static_cast<jint>(TargetApp::CAMERA)) {
        apply_camera_17u_bridge(env);
    } else if (mode == static_cast<jint>(TargetApp::HOME)) {
        apply_home_hyperspring_bridge(env);
    }
    env->PopLocalFrame(nullptr);
}

// One-shot 64x64 offscreen Skia/HWUI pipeline warm-up. Public Bitmap/Canvas/Paint
// path exercising blur + round-rect clip + alpha cross-blend + shadow shaders.
// Executes at most once per process (g_prewarm_done); releases all refs -> 0 KB resident.
static jclass odin_f_cls(JNIEnv *env, const char *name) noexcept {
    jclass c = env->FindClass(name);
    clear_exc(env);
    return c;
}
static jmethodID odin_m_id(JNIEnv *env, jclass cls, const char *name, const char *sig) noexcept {
    jmethodID m = env->GetMethodID(cls, name, sig);
    clear_exc(env);
    return m;
}
static jmethodID odin_sm_id(JNIEnv *env, jclass cls, const char *name, const char *sig) noexcept {
    jmethodID m = env->GetStaticMethodID(cls, name, sig);
    clear_exc(env);
    return m;
}
static jfieldID odin_sf_id(JNIEnv *env, jclass cls, const char *name, const char *sig) noexcept {
    jfieldID f = env->GetStaticFieldID(cls, name, sig);
    clear_exc(env);
    return f;
}

// One-shot real GPU/HWUI warm-up: two-level RenderNode (root + card with Outline,
// elevation/shadow, RenderEffect blur, round-rect clip + alpha blend) driven through
// HardwareRenderer::syncAndDraw so libhwui compiles the 4 animation shader pipelines.
static void JNICALL native_on_idle_prewarm(JNIEnv *env, jclass, jint mode) {
    (void)mode;
    bool expected = false;
    if (!g_prewarm_done.compare_exchange_strong(expected, true)) {
        return;
    }
    if (env->PushLocalFrame(160) < 0) {
        clear_exc(env);
        return;
    }
    jobject root_node = nullptr, card_node = nullptr, surface = nullptr, image_reader = nullptr, hw_renderer = nullptr;
    jmethodID m_rn_end = nullptr, m_discard = nullptr, m_hr_destroy = nullptr, m_surf_release = nullptr, m_ir_close = nullptr;
    bool card_open = false, root_open = false;
    do {
        jclass rn_cls = odin_f_cls(env, "android/graphics/RenderNode");
        jclass cv_cls = odin_f_cls(env, "android/graphics/Canvas");
        jclass paint_cls = odin_f_cls(env, "android/graphics/Paint");
        jclass path_cls = odin_f_cls(env, "android/graphics/Path");
        jclass pdir_cls = odin_f_cls(env, "android/graphics/Path$Direction");
        jclass rectf_cls = odin_f_cls(env, "android/graphics/RectF");
        jclass ol_cls = odin_f_cls(env, "android/graphics/Outline");
        jclass re_cls = odin_f_cls(env, "android/graphics/RenderEffect");
        jclass tile_cls = odin_f_cls(env, "android/graphics/Shader$TileMode");
        jclass ir_cls = odin_f_cls(env, "android/media/ImageReader");
        jclass surf_cls = odin_f_cls(env, "android/view/Surface");
        jclass hr_cls = odin_f_cls(env, "android/graphics/HardwareRenderer");
        jclass req_cls = odin_f_cls(env, "android/graphics/HardwareRenderer$FrameRenderRequest");
        if (clear_exc(env)) break;
        if (!rn_cls || !cv_cls || !paint_cls || !path_cls || !pdir_cls || !rectf_cls || !ol_cls || !re_cls ||
            !tile_cls || !ir_cls || !surf_cls || !hr_cls || !req_cls) break;
        jmethodID rn_ctor = odin_m_id(env, rn_cls, "<init>", "(Ljava/lang/String;)V");
        jmethodID rn_setpos = odin_m_id(env, rn_cls, "setPosition", "(IIII)Z");
        jmethodID rn_setoutline = odin_m_id(env, rn_cls, "setOutline", "(Landroid/graphics/Outline;)Z");
        jmethodID rn_setclipout = odin_m_id(env, rn_cls, "setClipToOutline", "(Z)Z");
        jmethodID rn_setelev = odin_m_id(env, rn_cls, "setElevation", "(F)Z");
        jmethodID rn_setalpha = odin_m_id(env, rn_cls, "setAlpha", "(F)Z");
        jmethodID rn_seteffect = odin_m_id(env, rn_cls, "setRenderEffect", "(Landroid/graphics/RenderEffect;)Z");
        jmethodID rn_begin = odin_m_id(env, rn_cls, "beginRecording", "(II)Landroid/graphics/RecordingCanvas;");
        jmethodID rn_end = odin_m_id(env, rn_cls, "endRecording", "()V");
        jmethodID rn_discard = odin_m_id(env, rn_cls, "discardDisplayList", "()V");
        jmethodID cv_enablez = odin_m_id(env, cv_cls, "enableZ", "()V");
        jmethodID cv_disablez = odin_m_id(env, cv_cls, "disableZ", "()V");
        jmethodID cv_drawrn = odin_m_id(env, cv_cls, "drawRenderNode", "(Landroid/graphics/RenderNode;)V");
        jmethodID cv_clippath = odin_m_id(env, cv_cls, "clipPath", "(Landroid/graphics/Path;)Z");
        jmethodID cv_drawrrect = odin_m_id(env, cv_cls, "drawRoundRect", "(Landroid/graphics/RectF;FFLandroid/graphics/Paint;)V");
        jmethodID cv_drawrect = odin_m_id(env, cv_cls, "drawRect", "(FFFFLandroid/graphics/Paint;)V");
        jmethodID paint_ctor = odin_m_id(env, paint_cls, "<init>", "()V");
        jmethodID p_setaa = odin_m_id(env, paint_cls, "setAntiAlias", "(Z)V");
        jmethodID p_setcolor = odin_m_id(env, paint_cls, "setColor", "(I)V");
        jmethodID p_setalpha = odin_m_id(env, paint_cls, "setAlpha", "(I)V");
        jmethodID path_ctor = odin_m_id(env, path_cls, "<init>", "()V");
        jmethodID path_addrrect = odin_m_id(env, path_cls, "addRoundRect", "(Landroid/graphics/RectF;FFLandroid/graphics/Path$Direction;)V");
        jfieldID pdir_cw = odin_sf_id(env, pdir_cls, "CW", "Landroid/graphics/Path$Direction;");
        jmethodID rectf_ctor = odin_m_id(env, rectf_cls, "<init>", "(FFFF)V");
        jmethodID ol_ctor = odin_m_id(env, ol_cls, "<init>", "()V");
        jmethodID ol_setrrect = odin_m_id(env, ol_cls, "setRoundRect", "(IIIIF)V");
        jmethodID re_blur = odin_sm_id(env, re_cls, "createBlurEffect", "(FFLandroid/graphics/Shader$TileMode;)Landroid/graphics/RenderEffect;");
        jfieldID tile_clamp = odin_sf_id(env, tile_cls, "CLAMP", "Landroid/graphics/Shader$TileMode;");
        jmethodID ir_new = odin_sm_id(env, ir_cls, "newInstance", "(IIII)Landroid/media/ImageReader;");
        jmethodID ir_surf = odin_m_id(env, ir_cls, "getSurface", "()Landroid/view/Surface;");
        jmethodID ir_close = odin_m_id(env, ir_cls, "close", "()V");
        jmethodID surf_release = odin_m_id(env, surf_cls, "release", "()V");
        jmethodID hr_ctor = odin_m_id(env, hr_cls, "<init>", "()V");
        jmethodID hr_setsurf = odin_m_id(env, hr_cls, "setSurface", "(Landroid/view/Surface;)V");
        jmethodID hr_setroot = odin_m_id(env, hr_cls, "setContentRoot", "(Landroid/graphics/RenderNode;)V");
        jmethodID hr_setla = odin_m_id(env, hr_cls, "setLightSourceAlpha", "(FF)V");
        jmethodID hr_setlg = odin_m_id(env, hr_cls, "setLightSourceGeometry", "(FFFF)V");
        jmethodID hr_createreq = odin_m_id(env, hr_cls, "createRenderRequest", "()Landroid/graphics/HardwareRenderer$FrameRenderRequest;");
        jmethodID hr_destroy = odin_m_id(env, hr_cls, "destroy", "()V");
        jmethodID req_wait = odin_m_id(env, req_cls, "setWaitForPresent", "(Z)Landroid/graphics/HardwareRenderer$FrameRenderRequest;");
        jmethodID req_draw = odin_m_id(env, req_cls, "syncAndDraw", "()I");
        if (clear_exc(env)) break;
        if (!rn_ctor || !rn_setpos || !rn_setoutline || !rn_setclipout || !rn_setelev || !rn_setalpha || !rn_seteffect ||
            !rn_begin || !rn_end || !rn_discard || !cv_enablez || !cv_disablez || !cv_drawrn || !cv_clippath ||
            !cv_drawrrect || !cv_drawrect || !paint_ctor || !p_setaa || !p_setcolor || !p_setalpha || !path_ctor ||
            !path_addrrect || !pdir_cw || !rectf_ctor || !ol_ctor || !ol_setrrect || !re_blur || !tile_clamp ||
            !ir_new || !ir_surf || !ir_close || !surf_release || !hr_ctor || !hr_setsurf || !hr_setroot || !hr_setla ||
            !hr_setlg || !hr_createreq || !hr_destroy || !req_wait || !req_draw) break;
        m_rn_end = rn_end; m_discard = rn_discard; m_ir_close = ir_close; m_surf_release = surf_release; m_hr_destroy = hr_destroy;

        jobject paint = env->NewObject(paint_cls, paint_ctor);
        if (clear_exc(env) || !paint) break;
        env->CallVoidMethod(paint, p_setaa, JNI_TRUE);
        if (clear_exc(env)) break;
        jobject path = env->NewObject(path_cls, path_ctor);
        if (clear_exc(env) || !path) break;
        jobject rectf_card = env->NewObject(rectf_cls, rectf_ctor, 0.0f, 0.0f, 48.0f, 48.0f);
        if (clear_exc(env) || !rectf_card) break;
        jobject pdir = env->GetStaticObjectField(pdir_cls, pdir_cw);
        if (clear_exc(env) || !pdir) break;
        jobject outline = env->NewObject(ol_cls, ol_ctor);
        if (clear_exc(env) || !outline) break;
        env->CallVoidMethod(outline, ol_setrrect, 0, 0, 48, 48, 12.0f);
        if (clear_exc(env)) break;
        jobject tile = env->GetStaticObjectField(tile_cls, tile_clamp);
        if (clear_exc(env) || !tile) break;
        jobject blur_effect = env->CallStaticObjectMethod(re_cls, re_blur, 8.0f, 8.0f, tile);
        if (clear_exc(env) || !blur_effect) break;

        jstring nm_root = env->NewStringUTF("odinRoot");
        root_node = env->NewObject(rn_cls, rn_ctor, nm_root);
        if (nm_root) env->DeleteLocalRef(nm_root);
        if (clear_exc(env) || !root_node) break;
        (void)env->CallBooleanMethod(root_node, rn_setpos, 0, 0, 64, 64);
        if (clear_exc(env)) break;
        jstring nm_card = env->NewStringUTF("odinCard");
        card_node = env->NewObject(rn_cls, rn_ctor, nm_card);
        if (nm_card) env->DeleteLocalRef(nm_card);
        if (clear_exc(env) || !card_node) break;
        (void)env->CallBooleanMethod(card_node, rn_setpos, 8, 8, 56, 56);
        if (clear_exc(env)) break;
        (void)env->CallBooleanMethod(card_node, rn_setoutline, outline);
        if (clear_exc(env)) break;
        (void)env->CallBooleanMethod(card_node, rn_setclipout, JNI_TRUE);
        if (clear_exc(env)) break;
        (void)env->CallBooleanMethod(card_node, rn_setelev, 8.0f);
        if (clear_exc(env)) break;
        (void)env->CallBooleanMethod(card_node, rn_setalpha, 0.85f);
        if (clear_exc(env)) break;
        (void)env->CallBooleanMethod(card_node, rn_seteffect, blur_effect);
        if (clear_exc(env)) break;

        jobject ccanvas = env->CallObjectMethod(card_node, rn_begin, 48, 48);
        if (clear_exc(env) || !ccanvas) break;
        card_open = true;
        env->CallVoidMethod(paint, p_setcolor, static_cast<jint>(0x80FFFFFF));
        if (clear_exc(env)) break;
        env->CallVoidMethod(path, path_addrrect, rectf_card, 12.0f, 12.0f, pdir);
        if (clear_exc(env)) break;
        (void)env->CallBooleanMethod(ccanvas, cv_clippath, path);
        if (clear_exc(env)) break;
        env->CallVoidMethod(ccanvas, cv_drawrrect, rectf_card, 12.0f, 12.0f, paint);
        if (clear_exc(env)) break;
        env->CallVoidMethod(paint, p_setalpha, static_cast<jint>(0x80));
        if (clear_exc(env)) break;
        env->CallVoidMethod(ccanvas, cv_drawrect, 2.0f, 2.0f, 46.0f, 46.0f, paint);
        if (clear_exc(env)) break;
        env->CallVoidMethod(card_node, rn_end);
        if (clear_exc(env)) break;
        card_open = false;

        jobject rcanvas = env->CallObjectMethod(root_node, rn_begin, 64, 64);
        if (clear_exc(env) || !rcanvas) break;
        root_open = true;
        env->CallVoidMethod(rcanvas, cv_enablez);
        if (clear_exc(env)) break;
        env->CallVoidMethod(rcanvas, cv_drawrn, card_node);
        if (clear_exc(env)) break;
        env->CallVoidMethod(rcanvas, cv_disablez);
        if (clear_exc(env)) break;
        env->CallVoidMethod(root_node, rn_end);
        if (clear_exc(env)) break;
        root_open = false;

        image_reader = env->CallStaticObjectMethod(ir_cls, ir_new, 64, 64, 1, 1);
        if (clear_exc(env) || !image_reader) break;
        surface = env->CallObjectMethod(image_reader, ir_surf);
        if (clear_exc(env) || !surface) break;
        hw_renderer = env->NewObject(hr_cls, hr_ctor);
        if (clear_exc(env) || !hw_renderer) break;
        env->CallVoidMethod(hw_renderer, hr_setsurf, surface);
        if (clear_exc(env)) break;
        env->CallVoidMethod(hw_renderer, hr_setroot, root_node);
        if (clear_exc(env)) break;
        env->CallVoidMethod(hw_renderer, hr_setla, 0.039f, 0.19f);
        if (clear_exc(env)) break;
        env->CallVoidMethod(hw_renderer, hr_setlg, 0.0f, 0.0f, 20.0f, 800.0f);
        if (clear_exc(env)) break;
        jobject req = env->CallObjectMethod(hw_renderer, hr_createreq);
        if (clear_exc(env) || !req) break;
        (void)env->CallObjectMethod(req, req_wait, JNI_TRUE);
        if (clear_exc(env)) break;
        (void)env->CallIntMethod(req, req_draw);
        if (clear_exc(env)) break;
    } while (false);
    clear_exc(env);
    if (card_open && card_node && m_rn_end) { env->CallVoidMethod(card_node, m_rn_end); clear_exc(env); }
    if (root_open && root_node && m_rn_end) { env->CallVoidMethod(root_node, m_rn_end); clear_exc(env); }
    if (card_node && m_discard) { env->CallVoidMethod(card_node, m_discard); clear_exc(env); }
    if (root_node && m_discard) { env->CallVoidMethod(root_node, m_discard); clear_exc(env); }
    if (hw_renderer && m_hr_destroy) { env->CallVoidMethod(hw_renderer, m_hr_destroy); clear_exc(env); }
    if (surface && m_surf_release) { env->CallVoidMethod(surface, m_surf_release); clear_exc(env); }
    if (image_reader && m_ir_close) { env->CallVoidMethod(image_reader, m_ir_close); clear_exc(env); }
    clear_exc(env);
    env->PopLocalFrame(nullptr);
}

static bool install_idle_prewarm(JNIEnv *env, jobject loader, jobject main_looper, jint mode) noexcept {
    jclass idle_cls = load_app_class(env, loader, "odin.bridge.IdlePrewarmHandler");
    if (clear_exc(env) || idle_cls == nullptr) return false;
    static const JNINativeMethod kIdleMethods[] = {
        {"onIdlePrewarm", "(I)V", reinterpret_cast<void *>(&native_on_idle_prewarm)},
    };
    if (env->RegisterNatives(idle_cls, kIdleMethods, 1) != JNI_OK || clear_exc(env)) {
        env->DeleteLocalRef(idle_cls);
        return false;
    }
    jmethodID ctor = env->GetMethodID(idle_cls, "<init>", "(I)V");
    if (clear_exc(env) || ctor == nullptr) { env->DeleteLocalRef(idle_cls); return false; }
    jobject handler_obj = env->NewObject(idle_cls, ctor, mode);
    if (clear_exc(env) || handler_obj == nullptr) { env->DeleteLocalRef(idle_cls); return false; }
    jclass looper_cls = env->FindClass("android/os/Looper");
    if (clear_exc(env) || looper_cls == nullptr) { env->DeleteLocalRef(handler_obj); env->DeleteLocalRef(idle_cls); return false; }
    jclass mq_cls = env->FindClass("android/os/MessageQueue");
    if (clear_exc(env) || mq_cls == nullptr) { env->DeleteLocalRef(looper_cls); env->DeleteLocalRef(handler_obj); env->DeleteLocalRef(idle_cls); return false; }
    jmethodID getq = env->GetMethodID(looper_cls, "getQueue", "()Landroid/os/MessageQueue;");
    if (clear_exc(env)) { env->DeleteLocalRef(mq_cls); env->DeleteLocalRef(looper_cls); env->DeleteLocalRef(handler_obj); env->DeleteLocalRef(idle_cls); return false; }
    jmethodID addih = env->GetMethodID(mq_cls, "addIdleHandler", "(Landroid/os/MessageQueue$IdleHandler;)V");
    if (clear_exc(env)) { env->DeleteLocalRef(mq_cls); env->DeleteLocalRef(looper_cls); env->DeleteLocalRef(handler_obj); env->DeleteLocalRef(idle_cls); return false; }
    bool added = false;
    if (getq != nullptr && addih != nullptr) {
        jobject queue = env->CallObjectMethod(main_looper, getq);
        if (clear_exc(env) || queue == nullptr) {
            env->DeleteLocalRef(mq_cls); env->DeleteLocalRef(looper_cls); env->DeleteLocalRef(handler_obj); env->DeleteLocalRef(idle_cls);
            return false;
        }
        env->CallVoidMethod(queue, addih, handler_obj);
        added = !clear_exc(env);
        env->DeleteLocalRef(queue);
    }
    env->DeleteLocalRef(mq_cls);
    env->DeleteLocalRef(looper_cls);
    env->DeleteLocalRef(handler_obj);
    env->DeleteLocalRef(idle_cls);
    return added;
}

static bool install_main_looper_runners(JNIEnv *env, TargetApp target) noexcept {
    jclass looper_cls = env->FindClass("android/os/Looper");
    if (clear_exc(env) || looper_cls == nullptr) {
        return false;
    }
    jmethodID gml_mid = env->GetStaticMethodID(looper_cls, "getMainLooper", "()Landroid/os/Looper;");
    if (clear_exc(env) || gml_mid == nullptr) {
        return false;
    }
    jobject main_looper = env->CallStaticObjectMethod(looper_cls, gml_mid);
    if (clear_exc(env) || main_looper == nullptr) {
        return false;
    }
    if (target == TargetApp::HOME && g_home_inited.load(std::memory_order_acquire)) {
        jobject reuse = g_bridge_loader.load(std::memory_order_acquire);
        if (reuse != nullptr && !g_home_idle_done.load(std::memory_order_acquire)) {
            if (install_idle_prewarm(env, reuse, main_looper, static_cast<jint>(target))) {
                g_home_idle_done.store(true, std::memory_order_release);
                return true;
            }
        }
        return g_home_idle_done.load(std::memory_order_acquire);
    }

    jobject app = get_current_application(env);
    jobject app_cl = get_app_classloader(env, app);
    if (app == nullptr || app_cl == nullptr) {
        return false;
    }

    jobject dex_buf = env->NewDirectByteBuffer(
        const_cast<uint8_t *>(kBridgeDexBytes), static_cast<jlong>(kBridgeDexSize));
    if (clear_exc(env) || dex_buf == nullptr) {
        return false;
    }

    jclass imd_cls = env->FindClass("dalvik/system/InMemoryDexClassLoader");
    if (clear_exc(env) || imd_cls == nullptr) {
        return false;
    }
    jmethodID imd_ctor = env->GetMethodID(
        imd_cls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V");
    if (clear_exc(env) || imd_ctor == nullptr) {
        return false;
    }
    jobject loader_local = env->NewObject(imd_cls, imd_ctor, dex_buf, app_cl);
    if (clear_exc(env) || loader_local == nullptr) {
        return false;
    }

    if (target == TargetApp::SYSTEMUI) {
        jobject sysui_lg = env->NewGlobalRef(loader_local);
        if (sysui_lg != nullptr) {
            jobject prev = g_bridge_loader.exchange(sysui_lg, std::memory_order_acq_rel);
            if (prev != nullptr) env->DeleteGlobalRef(prev);
        }
        if (sysui_lg == nullptr) {
            return false;
        }
        return install_idle_prewarm(env, loader_local, main_looper, static_cast<jint>(target));
    }

    jclass runner_cls = load_app_class(env, loader_local, "odin.bridge.BridgeRunner");
    if (runner_cls == nullptr) {
        return false;
    }

    static const JNINativeMethod kMethods[] = {
        {"onMainTick", "(I)V", reinterpret_cast<void *>(&native_on_main_tick)},
    };
    if (env->RegisterNatives(runner_cls, kMethods, 1) != JNI_OK || clear_exc(env)) {
        return false;
    }

    jobject loader_global = env->NewGlobalRef(loader_local);
    if (loader_global == nullptr) {
        return false;
    }
    jobject prev = g_bridge_loader.exchange(loader_global, std::memory_order_acq_rel);
    if (prev != nullptr) {
        env->DeleteGlobalRef(prev);
    }

    // Eagerly swap OdinLeica50 & restore Build.DEVICE = "odin" before Application.onCreate() continues
    if (target == TargetApp::CAMERA) {
        (void)apply_leica50_camera_bridge(env, app, app_cl, loader_local, /*with_theme=*/false);
    }

    if (jmethodID myl_mid = env->GetStaticMethodID(looper_cls, "myLooper", "()Landroid/os/Looper;")) {
        jobject cur_looper = env->CallStaticObjectMethod(looper_cls, myl_mid);
        if (!clear_exc(env) && cur_looper != nullptr && env->IsSameObject(cur_looper, main_looper)) {
            native_on_main_tick(env, runner_cls, static_cast<jint>(target));
        }
    } else {
        clear_exc(env);
    }

    jmethodID run_ctor = env->GetMethodID(runner_cls, "<init>", "(I)V");
    if (clear_exc(env) || run_ctor == nullptr) return false;
    jclass handler_cls = env->FindClass("android/os/Handler");
    if (clear_exc(env) || handler_cls == nullptr) return false;
    jmethodID h_ctor = env->GetMethodID(handler_cls, "<init>", "(Landroid/os/Looper;)V");
    if (clear_exc(env) || h_ctor == nullptr) return false;
    jmethodID post_front_mid = env->GetMethodID(handler_cls, "postAtFrontOfQueue", "(Ljava/lang/Runnable;)Z");
    if (clear_exc(env)) return false;
    jmethodID post_mid = env->GetMethodID(handler_cls, "post", "(Ljava/lang/Runnable;)Z");
    if (clear_exc(env)) return false;
    jmethodID post_del_mid = env->GetMethodID(handler_cls, "postDelayed", "(Ljava/lang/Runnable;J)Z");
    if (clear_exc(env) || post_mid == nullptr || post_del_mid == nullptr) return false;
    jobject handler = env->NewObject(handler_cls, h_ctor, main_looper);
    if (clear_exc(env) || handler == nullptr) return false;
    jobject runner_obj = env->NewObject(runner_cls, run_ctor, static_cast<jint>(target));
    if (clear_exc(env) || runner_obj == nullptr) return false;
    jmethodID first_post = (post_front_mid != nullptr) ? post_front_mid : post_mid;
    jboolean posted = env->CallBooleanMethod(handler, first_post, runner_obj);
    if (clear_exc(env) || posted != JNI_TRUE) return false;
    (void)env->CallBooleanMethod(handler, post_del_mid, runner_obj, static_cast<jlong>(400));
    if (clear_exc(env)) return false;
    if (target == TargetApp::HOME) {
        g_home_inited.store(true, std::memory_order_release);
        if (g_home_idle_done.load(std::memory_order_acquire)) return true;
        if (!install_idle_prewarm(env, loader_local, main_looper, static_cast<jint>(target))) return false;
        g_home_idle_done.store(true, std::memory_order_release);
    }
    return true;
}

static void *oneshot_init_worker(void *arg) noexcept {
    const TargetApp target = static_cast<TargetApp>(reinterpret_cast<intptr_t>(arg));
    if (g_jvm == nullptr) {
        return nullptr;
    }

    JNIEnv *env = nullptr;
    JavaVMAttachArgs aargs{JNI_VERSION_1_6, "odin_bridge_init", nullptr};
    if (g_jvm->AttachCurrentThreadAsDaemon(&env, &aargs) != JNI_OK || env == nullptr) {
        return nullptr;
    }

    // Bounded one-shot handoff (<= 1.5s during app bind, then exits permanently; zero daemon).
    for (int attempt = 0; attempt < 750; ++attempt) {
        bool done = false;
        if (env->PushLocalFrame(128) >= 0) {
            done = install_main_looper_runners(env, target);
            env->PopLocalFrame(nullptr);
        } else {
            clear_exc(env);
        }
        if (done) {
            break;
        }
        ::usleep(2000);
    }

    g_jvm->DetachCurrentThread();
    return nullptr;
}

static void spawn_oneshot_handoff(JNIEnv *env, TargetApp target) noexcept {
    if (env->GetJavaVM(&g_jvm) != JNI_OK || g_jvm == nullptr) {
        return;
    }
    pthread_attr_t attr;
    if (::pthread_attr_init(&attr) != 0) {
        return;
    }
    ::pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t tid{};
    (void)::pthread_create(
        &tid, &attr, &oneshot_init_worker, reinterpret_cast<void *>(static_cast<intptr_t>(target)));
    ::pthread_attr_destroy(&attr);
}

class Odin17UBridgeModule final : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override {
        api_ = api;
        env_ = env;
    }

    void preServerSpecialize(zygisk::ServerSpecializeArgs *) override {
        // Red-Line #1/#3: 100% zero injection into system_server.
        api_->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        target_ = TargetApp::NONE;
        if (args != nullptr && args->nice_name != nullptr) {
            const char *nice = env_->GetStringUTFChars(args->nice_name, nullptr);
            if (clear_exc(env_)) {
                // GetStringUTFChars raised; skip target detection safely (no pending-exception JNI calls).
            } else if (nice != nullptr) {
                if (std::strcmp(nice, "com.android.camera") == 0) {
                    target_ = TargetApp::CAMERA;
                } else if (std::strcmp(nice, "com.miui.home") == 0) {
                    target_ = TargetApp::HOME;
                } else if (std::strcmp(nice, "com.android.systemui") == 0) {
                    target_ = TargetApp::SYSTEMUI;
                }
                env_->ReleaseStringUTFChars(args->nice_name, nice);
            }
        }
        if (target_ == TargetApp::NONE) {
            // Unload immediately from GMS, banking, games, and all other apps (/proc/self/maps zero residue).
            api_->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
        }
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs *) override {
        if (target_ == TargetApp::NONE) {
            return;
        }
        if (target_ == TargetApp::CAMERA) {
            // ishtar's pruned ClassDeobfuscator map only retains "com.mi.device.Common" & "Ishtar";
            // use "common" during attachBaseContext() init, then swap in OdinLeica50 and restore "odin".
            set_build_device_prop(env_, "common");
            register_camera_asset_hooks(api_);
        }
        spawn_oneshot_handoff(env_, target_);
    }

private:
    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    TargetApp target_ = TargetApp::NONE;
};

} // namespace

REGISTER_ZYGISK_MODULE(Odin17UBridgeModule)
