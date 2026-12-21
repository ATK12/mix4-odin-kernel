// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Project Odin — odin_cli (Stage 3 Batch 1, #02)
 *
 * A deliberately tiny, dependency-free control CLI for the odin_ctrl
 * private supercall.  This binary is linked with -nostdlib: it has no libc,
 * no dynamic loader, no fork/exec, no shell.  Every hardware control and
 * telemetry read goes through the odin_ctrl private supercall; the only file
 * accesses are the Android persistent property store for
 * persist.miui.extm.enable and the CLI's own state files under
 * /data/adb/odin_ctrl.
 *
 * Subcommands (all single-shot):
 *   status                                   kernel state + telemetry, one
 *                                            compact JSON line
 *   set-profile <0|1|2>
 *   set-clamps <0..63>                       (user 6-bit mask, 0x3F)
 *   set-charge <bypass 0|1> <limit 60..100> <watt 33|50|67|120>
 *   battery-cal <custom 0..2> <chem 0..2>
 *   wakelock <0|1>
 *   storage-gc <0..3>
 *   set-ttl <200..3000>
 *   set-apex <0|1>                           one-shot kernel Apex tuning
 *   get-conf <key>                           read one config.conf key
 *   cal-export                               base64 of batt/awb calibration
 *   cal-import <b64>                         validate + atomic 0600 write
 *   apply-conf [path]                        default
 *                                            /data/adb/odin_ctrl/config.conf
 *   save-conf <key> <val>                    atomically persist one key
 *
 * Exit codes:
 *   0  success
 *   2  bad usage, or invalid key/value
 *   3  the kernel rejected the supercall (-EINVAL / -EFAULT)
 *   4  config file unreadable/oversize (apply-conf) or oversize (save-conf)
 *   5  I/O failure while persisting config.conf (save-conf)
 *
 * ABI: natural alignment, NO packed attribute.  Sizes and every field offset
 * are locked with _Static_assert() so this file only compiles when it agrees
 * with include/linux/odin_ctrl.h bit for bit (charter §3.1).
 *
 * Constraints honoured:
 *   - No fork(), no exec(), no shell, no dynamic library.
 *   - No kernel filesystem nodes are read or written from userspace.
 *   - Missing telemetry degrades to JSON null, never abort.
 *   - apply-conf prints exactly ONE JSON line, whatever happens.
 */

/* ------------------------------------------------------------------ */
/* Fixed-width types without any standard header.                      */
/* ------------------------------------------------------------------ */
typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef signed int         s32;
typedef unsigned long long u64;
typedef unsigned long      ulong;

#define OFFSETOF(t, m)  __builtin_offsetof(t, m)

/* ------------------------------------------------------------------ */
/* OdinCtrl ABI — mirror of include/linux/odin_ctrl.h (charter §3.1).   */
/* ------------------------------------------------------------------ */
#define ODIN_CTRL_MAGIC        0x4F44494EU
#define ODIN_CTRL_ABI_VERSION  1U

#define ODIN_CMD_GET_STATUS       0x01
#define ODIN_CMD_SET_PROFILE      0x02
#define ODIN_CMD_SET_CLAMPS       0x03
#define ODIN_CMD_SET_CHARGE_CTL   0x04
#define ODIN_CMD_BATTERY_CAL      0x05
#define ODIN_CMD_WAKELOCK_CTL     0x06
#define ODIN_CMD_STORAGE_GC       0x07
#define ODIN_CMD_EXT_EXPERIMENTAL 0x08
#define ODIN_CMD_BATT_CFG        0x09
#define ODIN_CMD_GET_TELEMETRY   0x0A
#define ODIN_CMD_SET_APEX        0x0B
#define ODIN_CMD_GET_BATT_DIAG  0x0C

#define ODIN_APEX_OFF            0U
#define ODIN_APEX_ON             1U
#define ODIN_APEX_QUERY          2U

#define ODIN_TELEM_V_TZ_CPU      (1U << 0)
#define ODIN_TELEM_V_TZ_BATT     (1U << 1)
#define ODIN_TELEM_V_BATT_UV     (1U << 2)
#define ODIN_TELEM_V_BATT_UA     (1U << 3)
#define ODIN_TELEM_V_BATT_CAP    (1U << 4)
#define ODIN_TELEM_V_UFS         (1U << 5)
#define ODIN_TELEM_V_ZRAM        (1U << 6)
#define ODIN_TELEM_V_GPU         (1U << 7)
#define ODIN_TELEM_V_RESTRICT    (1U << 8)
#define ODIN_TELEM_V_SCONFIG     (1U << 9)
#define ODIN_TELEM_V_CPU0        (1U << 10)
#define ODIN_TELEM_V_CPU4        (1U << 11)
#define ODIN_TELEM_V_CPU7        (1U << 12)

#define ODIN_PROFILE_MIN          0
#define ODIN_PROFILE_MAX          2
#define ODIN_CHARGE_LIMIT_MIN     60
#define ODIN_CHARGE_LIMIT_MAX     100
#define ODIN_MIN_TTL_MS_MIN       200
#define ODIN_MIN_TTL_MS_MAX       3000
#define ODIN_CLAMPS_MASK_MAX      0x7FU
#define ODIN_CLAMP_USER_MASK      0x3FU  /* bits 0..5; BIT(6) is Apex-only */
#define ODIN_BATT_CUSTOM_MIN      0
#define ODIN_BATT_CUSTOM_MAX      2
#define ODIN_CHEM_PROFILE_MIN     0
#define ODIN_CHEM_PROFILE_MAX     2
#define ODIN_WAKELOCK_MIN         0
#define ODIN_WAKELOCK_MAX         1
#define ODIN_STORAGE_GC_MIN       0
#define ODIN_STORAGE_GC_MAX       3
#define ODIN_FCC_MIN_MAH          2000
#define ODIN_FCC_MAX_MAH          10000

/* Fast-charge wattages the PMIC on odin is wired for (mirror of the header). */
#define ODIN_FASTCHG_WATT_33      33
#define ODIN_FASTCHG_WATT_50      50
#define ODIN_FASTCHG_WATT_67      67
#define ODIN_FASTCHG_WATT_120     120

#define ODIN_FLAGS_DEFAULT        0U
#define ODIN_FLAGS_TTL_APPLY      1U

#define ODIN_CONF_DIR   "/data/adb/odin_ctrl"
#define ODIN_CONF_FILE  "/data/adb/odin_ctrl/config.conf"
#define ODIN_CONF_TMP   "/data/adb/odin_ctrl/.config.conf.tmp"
#define ODIN_CAL_FILE   "/data/adb/odin_ctrl/batt_cal.conf"
#define ODIN_CAL_TMP    "/data/adb/odin_ctrl/.batt_cal.conf.tmp"
#define ODIN_AWB_FILE   "/data/adb/odin_ctrl/awb_cal.conf"
#define ODIN_AWB_TMP    "/data/adb/odin_ctrl/.awb_cal.conf.tmp"
#define ODIN_CAL_LOCK   "/data/adb/odin_ctrl/.cal.lock"
#define ODIN_CONF_LOCK  "/data/adb/odin_ctrl/.conf.lock"
#define ODIN_CAL_MAX    256

struct odin_ctrl_req {
	u32 magic;
	u32 abi_version;
	u32 cmd;
	u32 flags;
	s32 arg0;
	s32 arg1;
	u64 user_buf;
	u32 buf_len;
	u32 reserved[4];
};

struct odin_status_resp {
	u32 abi_version;
	u32 profile;
	u32 clamps_mask;
	u32 bypass_chg;
	u32 charge_limit;
	u32 fastchg_watt;
	u32 batt_custom_mode;
	u32 real_fcc_mah;
	u32 chem_profile;
	u32 dcir_mohm;
	u32 f2fs_gc_mode;
	u32 min_ttl_ms;
	s32 batt_temp_mc;
	u32 wakelock_ctl;
	u32 reserved[3];
};

struct odin_telem_resp {
	u32 abi_version;
	u32 profile;
	u32 clamps_mask;
	u32 bypass_chg;
	u32 charge_limit;
	u32 fastchg_watt;
	u32 batt_custom_mode;
	u32 real_fcc_mah;
	u32 chem_profile;
	u32 dcir_mohm;
	u32 f2fs_gc_mode;
	u32 min_ttl_ms;
	s32 batt_temp_mc;
	u32 wakelock_ctl;
	u32 design_mah;
	u32 auto_bypass;
	u32 learn_done;
	u32 cal_ready;
	u32 apex_active;
	u32 restrict_chg;
	s32 restrict_cur_ua;
	s32 sconfig_cur;
	u32 cpu0_khz;
	u32 cpu4_khz;
	u32 cpu7_khz;
	u32 gpu_hz;
	s32 tz_cpu_mc;
	s32 tz_batt_mc;
	u32 batt_uv;
	s32 batt_ua;
	u32 batt_cap;
	u32 ufs_life_a;
	u32 ufs_life_b;
	u32 ufs_eol;
	u32 valid_mask;
	u8  zram_algo[16];
	u32 reserved[2];
};

struct odin_batt_diag_resp {
	u32 abi_version;
	u32 learning;
	u32 low_valid;
	u32 start_raw;
	u32 peak_raw;
	u32 int_mah;
	u32 elapsed_sec;
	u32 cv_hold_sec;
	u32 trend_full;
	u32 chg_active;
	u32 counter_clamped;
	u32 last_event;
	s32 peak_chg_ua;
	s32 last_chg_ua;
	u32 last_uv;
	u32 last_commit_mah;
};

/* Wire-format lock — identical set to the kernel BUILD_BUG_ON() checks. */
_Static_assert(sizeof(struct odin_ctrl_req) == 56, "odin_ctrl_req must be 56 bytes");
_Static_assert(sizeof(struct odin_status_resp) == 68, "odin_status_resp must be 68 bytes");
_Static_assert(sizeof(struct odin_telem_resp) == 164, "odin_telem_resp must be 164 bytes");
_Static_assert(sizeof(struct odin_batt_diag_resp) == 64, "odin_batt_diag_resp must be 64 bytes");
_Static_assert(OFFSETOF(struct odin_batt_diag_resp, peak_chg_ua) == 48, "diag peak offset");
_Static_assert(OFFSETOF(struct odin_batt_diag_resp, last_chg_ua) == 52, "diag last ua offset");
_Static_assert(OFFSETOF(struct odin_batt_diag_resp, last_uv) == 56, "diag uv offset");
_Static_assert(OFFSETOF(struct odin_batt_diag_resp, last_commit_mah) == 60, "diag commit offset");
_Static_assert(OFFSETOF(struct odin_ctrl_req, magic)       == 0,  "magic offset");
_Static_assert(OFFSETOF(struct odin_ctrl_req, abi_version) == 4,  "abi_version offset");
_Static_assert(OFFSETOF(struct odin_ctrl_req, cmd)         == 8,  "cmd offset");
_Static_assert(OFFSETOF(struct odin_ctrl_req, flags)       == 12, "flags offset");
_Static_assert(OFFSETOF(struct odin_ctrl_req, arg0)        == 16, "arg0 offset");
_Static_assert(OFFSETOF(struct odin_ctrl_req, arg1)        == 20, "arg1 offset");
_Static_assert(OFFSETOF(struct odin_ctrl_req, user_buf)    == 24, "user_buf offset");
_Static_assert(OFFSETOF(struct odin_ctrl_req, buf_len)     == 32, "buf_len offset");
_Static_assert(OFFSETOF(struct odin_ctrl_req, reserved)    == 36, "reserved offset");
_Static_assert(OFFSETOF(struct odin_status_resp, batt_temp_mc) == 48, "batt_temp_mc offset");
_Static_assert(OFFSETOF(struct odin_status_resp, wakelock_ctl) == 52, "wakelock_ctl offset");
_Static_assert(OFFSETOF(struct odin_status_resp, reserved)     == 56, "resp reserved offset");
_Static_assert(OFFSETOF(struct odin_telem_resp, abi_version) == 0,   "telem abi offset");
_Static_assert(OFFSETOF(struct odin_telem_resp, batt_temp_mc) == 48, "telem temp offset");
_Static_assert(OFFSETOF(struct odin_telem_resp, wakelock_ctl) == 52, "telem wl offset");
_Static_assert(OFFSETOF(struct odin_telem_resp, valid_mask)   == 136, "telem mask offset");
_Static_assert(OFFSETOF(struct odin_telem_resp, zram_algo)    == 140, "telem zram offset");
_Static_assert(OFFSETOF(struct odin_telem_resp, reserved)     == 156, "telem reserved offset");

/* ------------------------------------------------------------------ */
/* aarch64 syscall numbers (generic ABI).                              */
/* ------------------------------------------------------------------ */
#define SYS_openat     56
#define SYS_close      57
#define SYS_read       63
#define SYS_write      64
#define SYS_exit       93
#define SYS_reboot     142
#define SYS_getdents64 61
#define SYS_mkdirat    34
#define SYS_renameat   38
#define SYS_unlinkat   35
#define SYS_fsync      82
#define SYS_flock      32
#define SYS_getpid     172
#define LOCK_EX        2
#define ERR_ENOENT     (-2)

#define AT_FDCWD       (-100)
#define O_RDONLY       0
#define O_WRONLY       1
#define O_CREAT        0100
#define O_TRUNC        01000

static inline long sys4(long n, long a, long b, long c, long d)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	__asm__ volatile("svc #0"
			 : "+r"(x0)
			 : "r"(x8), "r"(x1), "r"(x2), "r"(x3)
			 : "memory");
	return x0;
}

/* ------------------------------------------------------------------ */
/* Minimal string / memory helpers.                                    */
/* ------------------------------------------------------------------ */
static ulong s_len(const char *s)
{
	ulong n = 0;
	while (s[n])
		n++;
	return n;
}

static int s_eq(const char *a, const char *b)
{
	while (*a && *b) {
		if (*a != *b)
			return 0;
		a++;
		b++;
	}
	return *a == *b;
}

static int s_starts(const char *s, const char *p)
{
	while (*p) {
		if (*s != *p)
			return 0;
		s++;
		p++;
	}
	return 1;
}

static void s_copy(char *d, const char *s, ulong cap)
{
	ulong i = 0;
	if (!cap)
		return;
	while (s[i] && i + 1 < cap) {
		d[i] = s[i];
		i++;
	}
	d[i] = 0;
}

static void mem_zero(void *p, ulong n)
{
	u8 *b = (u8 *)p;
	ulong i;
	for (i = 0; i < n; i++)
		b[i] = 0;
}

static int is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * Parse a decimal integer, or a 0x/0X-prefixed hexadecimal one.
 * Returns 1 on success, 0 on failure.
 * Rejects empty input, stray trailing characters, and anything that would
 * overflow a signed 32-bit value.
 */
static int s_to_i(const char *s, long *out)
{
	long v = 0;
	int neg = 0;
	int any = 0;
	int hex = 0;

	while (is_space(*s))
		s++;
	if (*s == '-') {
		neg = 1;
		s++;
	} else if (*s == '+') {
		s++;
	}
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		hex = 1;
		s += 2;
	}
	for (;;) {
		char c = *s;
		int d;
		if (hex) {
			if (c >= '0' && c <= '9')
				d = c - '0';
			else if (c >= 'a' && c <= 'f')
				d = c - 'a' + 10;
			else if (c >= 'A' && c <= 'F')
				d = c - 'A' + 10;
			else
				break;
			if (v > 0x7FFFFFFFL / 16)
				return 0;
			v = v * 16 + d;
		} else {
			if (c < '0' || c > '9')
				break;
			d = c - '0';
			if (v > (0x7FFFFFFFL - d) / 10)
				return 0;
			v = v * 10 + d;
		}
		any = 1;
		s++;
	}
	while (is_space(*s))
		s++;
	if (!any || *s)
		return 0;
	*out = neg ? -v : v;
	return 1;
}

/* ------------------------------------------------------------------ */
/* File helpers (read-only).                                           */
/* ------------------------------------------------------------------ */
#define ERR_EINTR   (-4)

/*
 * Read up to `loops` chunks, stopping at EOF or when the buffer is full.
 *
 * Returns the number of bytes stored (>= 0), or -1 if the open failed or any
 * read() returned a real error.  A failed read must NEVER be reported as a
 * zero-length file: callers treat 0 as "file is empty" and that would silently
 * turn a permission/IO fault into a bogus "no data" answer.
 */
static long f_read_loop_ex(const char *path, char *buf, ulong cap, int loops,
			   int *trunc)
{
	long fd;
	long total = 0;
	int eintr = 8;
	int hit_eof = 0;

	if (trunc)
		*trunc = 0;
	if (!cap || loops <= 0)
		return -1;
	fd = sys4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY, 0);
	if (fd < 0)
		return fd;                   /* negative errno, e.g. -ENOENT */
	while (loops > 0) {
		long n = sys4(SYS_read, fd, (long)(buf + total),
			      (long)(cap - 1 - (ulong)total), 0);
		if (n < 0) {
			if (n == ERR_EINTR && eintr-- > 0)
				continue;            /* interrupted: retry same slot */
			sys4(SYS_close, fd, 0, 0, 0);
			return n;                    /* real error: mask nothing */
		}
		if (n == 0) {
			hit_eof = 1;
			break;                       /* EOF */
		}
		total += n;
		loops--;
		if ((ulong)total >= cap - 1)
			break;
	}
	if (trunc && !hit_eof) {
		char probe;
		long pr;
		int pe = 4;
		do {
			pr = sys4(SYS_read, fd, (long)&probe, 1, 0);
		} while (pr == ERR_EINTR && pe-- > 0);
		if (pr != 0)
			*trunc = 1;                  /* extra bytes or read fault */
	}
	sys4(SYS_close, fd, 0, 0, 0);
	buf[total] = 0;
	return total;
}

static long f_read(const char *path, char *buf, ulong cap)
{
	return f_read_loop_ex(path, buf, cap, 1, 0);
}

/* ------------------------------------------------------------------ */
/* JSON output buffer (single line, no allocation).                    */
/* ------------------------------------------------------------------ */
static char obuf[3072];
static u32  olen;

/*
 * Always leave two spare bytes so the terminating "}\n" (or any two-byte
 * tail) can never be truncated by a full buffer.  Without this reservation a
 * long zram_algo string could consume the last slot and produce invalid JSON.
 */
static void o_ch(char c)
{
	if (olen + 2 < (u32)sizeof(obuf))
		obuf[olen++] = c;
}

static void o_end(void)
{
	if (olen + 2 <= (u32)sizeof(obuf)) {
		obuf[olen++] = '}';
		obuf[olen++] = '\n';
	}
}

static void o_str(const char *s)
{
	while (*s)
		o_ch(*s++);
}

static void o_num(long v)
{
	char t[24];
	int i = 0;
	ulong u;

	if (v < 0) {
		o_ch('-');
		u = (ulong)(-(v + 1)) + 1UL;
	} else {
		u = (ulong)v;
	}
	if (u == 0) {
		o_ch('0');
		return;
	}
	while (u && i < (int)sizeof(t)) {
		t[i++] = (char)('0' + (u % 10));
		u /= 10;
	}
	while (i > 0)
		o_ch(t[--i]);
}

/* JSON string body with mandatory escaping of ", \ and control chars. */
static void o_esc(const char *s)
{
	static const char hexd[] = "0123456789abcdef";
	while (*s) {
		unsigned char c = (unsigned char)*s++;
		if (c == '"' || c == '\\') {
			o_ch('\\');
			o_ch((char)c);
		} else if (c < 0x20) {
			o_ch('\\');
			o_ch('u');
			o_ch('0');
			o_ch('0');
			o_ch(hexd[(c >> 4) & 0xF]);
			o_ch(hexd[c & 0xF]);
		} else {
			o_ch((char)c);
		}
	}
}

static void o_key(const char *k)
{
	o_ch('"');
	o_esc(k);
	o_str("\":");
}

static void o_kv_num(const char *k, int valid, long v)
{
	o_key(k);
	if (valid)
		o_num(v);
	else
		o_str("null");
	o_ch(',');
}

static void o_kv_str(const char *k, int valid, const char *v)
{
	o_key(k);
	if (valid && v && v[0]) {
		o_ch('"');
		o_esc(v);
		o_ch('"');
	} else {
		o_str("null");
	}
	o_ch(',');
}

static void o_flush(void)
{
	u32 off = 0;

	while (off < olen) {
		long w = sys4(SYS_write, 1, (long)(obuf + off),
			      (long)(olen - off), 0);
		if (w == ERR_EINTR)
			continue;
		if (w <= 0)
			break;
		off += (u32)w;
	}
	olen = 0;
}

static void o_fail(int code)
{
	olen = 0;
	o_str("{\"ok\":false,\"err\":");
	o_num(code);
	o_str("}\n");
	o_flush();
}

static void o_ok(void)
{
	olen = 0;
	o_str("{\"ok\":true}\n");
	o_flush();
}

/* ------------------------------------------------------------------ */
/* Supercall wrapper.                                                  */
/* ------------------------------------------------------------------ */
static long odin_call(struct odin_ctrl_req *req)
{
	return sys4(SYS_reboot, (long)ODIN_CTRL_MAGIC,
		    (long)ODIN_CTRL_ABI_VERSION, 0, (long)req);
}

static void req_init(struct odin_ctrl_req *r, u32 cmd, u32 flags)
{
	mem_zero(r, sizeof(*r));
	r->magic = ODIN_CTRL_MAGIC;
	r->abi_version = ODIN_CTRL_ABI_VERSION;
	r->cmd = cmd;
	r->flags = flags;
}

/* ------------------------------------------------------------------ */
/* Path building helpers.                                              */
/* ------------------------------------------------------------------ */

/* base += decimal(z), in place.  1 on success. */
static int path_num(char *base, ulong cap, long v)
{
	char tmp[12];
	int t = 0;
	ulong pl;

	if (v == 0) {
		tmp[t++] = '0';
	} else {
		while (v > 0 && t < (int)sizeof(tmp)) {
			tmp[t++] = (char)('0' + (v % 10));
			v /= 10;
		}
	}
	pl = s_len(base);
	while (t > 0) {
		if (pl + 2 >= cap)
			return 0;
		base[pl++] = tmp[--t];
	}
	base[pl] = 0;
	return 1;
}

/* ------------------------------------------------------------------ */
/* persist.miui.extm.enable out of /data/property/persistent_properties */
/*                                                                     */
/* This is the Android user-space property store, not a kernel node.   */
/* keeps `persist.*` in this single protobuf file rather than one file  */
/* per key, so it is the only disk-backed source of truth for the value */
/* that /data was allowed to override at boot time.                     */
/*                                                                     */
/* The file is a protobuf map<string,string>; each entry looks like     */
/*   0x0A <entry_len> 0x0A <key_len> <key…> 0x12 <val_len> <val…>       */
/* so the key must be preceded by an outer 0x0A entry tag and the key's */
/* own length byte, then followed by a 0x12 value tag plus a length     */
/* byte.  Every one of those bounds is checked before dereferencing.    */
/* ------------------------------------------------------------------ */
static char extm_buf[65536];

static int read_extm(int *out)
{
	static const char key[] = "persist.miui.extm.enable";
	const ulong kl = sizeof(key) - 1;
	long n, i;

	n = f_read_loop_ex("/data/property/persistent_properties",
			extm_buf, sizeof(extm_buf), 8, 0);
	if (n <= 0)
		return 0;

	for (i = 0; i + (long)kl + 2 < n; i++) {
		ulong k;
		long p;
		u32 vlen;

		if (extm_buf[i] != key[0])
			continue;
		/* Inner Property.name field = 0x0A <key_len> <key>, so the two bytes
		 * preceding the key are the field tag and the key length. */
		if (i < 2 || (u8)extm_buf[i - 2] != 0x0A)
			continue;
		if ((u8)extm_buf[i - 1] != (u8)kl)
			continue;                    /* key length prefix */
		for (k = 0; k < kl; k++) {
			if (extm_buf[i + k] != key[k])
				break;
		}
		if (k != kl)
			continue;
		p = i + (long)kl;
		if (p + 1 >= n)
			continue;
		if ((u8)extm_buf[p] != 0x12)         /* value tag */
			continue;
		vlen = (u8)extm_buf[p + 1];
		if (vlen != 1 || p + 2 >= n)
			continue;
		if (extm_buf[p + 2] < '0' || extm_buf[p + 2] > '9')
			continue;
		*out = extm_buf[p + 2] - '0';
		return 1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* status                                                              */
/* ------------------------------------------------------------------ */
/* Stage C-0: expose the six clamp bits by NAME, not just as a mask.
 * clamps=31 is the factory default (bits 0..4); bit 5 (CUP HBM guard) is
 * opt-in.  None of these bits touches battery temperature reporting. */
static const char *clamp_bit_name(int b)
{
	switch (b) {
	case 0: return "perfd_minfreq";
	case 1: return "zram_no_wb";
	case 2: return "lz4_lock";
	case 3: return "bwmon_tight";
	case 4: return "dsi_120hz";
	case 5: return "cup_hbm_guard";
	case 6: return "bench_apex";
	}
	return "?";
}

static void o_clamps_bits(u32 mask)
{
	int b, first = 1;

	o_str("[");
	for (b = 0; b < 7; b++) {
		if (!(mask & (1U << b)))
			continue;
		if (!first)
			o_str(",");
		o_str("\"");
		o_str(clamp_bit_name(b));
		o_str("\"");
		first = 0;
	}
	o_str("]");
}

/* service.sh quarantines config.conf to config.conf.bad after three failed
 * boots.  Surfacing it is what stops the user from silently running on a
 * downgraded profile forever. */
static int cfg_bad_present(void)
{
	long fd = sys4(SYS_openat, AT_FDCWD,
		       (long)"/data/adb/odin_ctrl/config.conf.bad", O_RDONLY, 0);

	if (fd < 0)
		return 0;
	sys4(SYS_close, fd, 0, 0, 0);
	return 1;
}

static int cal_save(long chem, long fcc);
static int cmd_set_apex(long v);
static int cmd_get_conf(const char *key);
static int cmd_cal_export(void);
static int cmd_cal_import(const char *b64);
static int cal_apply_file(const char *path);
static int cal_read_file(const char *path, char *buf, ulong cap,
			 ulong *out_len);
static int cal_batt_valid(const char *s, long n);
static void conf_fail(const char *why);

static int cmd_status(void)
{
	struct odin_ctrl_req r;
	struct odin_telem_resp t;
	struct odin_batt_diag_resp bd;
	long rc;
	char zalgo[16];
	int extm = 0, have_extm, i;
	u32 vm;

	req_init(&r, ODIN_CMD_GET_TELEMETRY, ODIN_FLAGS_DEFAULT);
	mem_zero(&t, sizeof(t));
	r.user_buf = (u64)(ulong)&t;
	r.buf_len = (u32)sizeof(t);

	rc = odin_call(&r);
	if (rc != 0) {
		o_fail((int)(-rc));
		return 3;
	}

	mem_zero(&bd, sizeof(bd));
	req_init(&r, ODIN_CMD_GET_BATT_DIAG, ODIN_FLAGS_DEFAULT);
	r.user_buf = (u64)(ulong)&bd;
	r.buf_len = (u32)sizeof(bd);
	if (odin_call(&r) != 0)
		mem_zero(&bd, sizeof(bd));

	/* Stage C.1: idempotently persist a valid learned calibration whenever
	 * cal_ready is set (0600, separate from config.conf).  cal_save()
	 * compares the existing file first and retries on EINTR; it no longer
	 * depends on the one-shot learn_done edge. */
	if (t.cal_ready == 1 &&
	    t.real_fcc_mah >= ODIN_FCC_MIN_MAH &&
	    t.real_fcc_mah <= ODIN_FCC_MAX_MAH)
		(void)cal_save((long)t.chem_profile, (long)t.real_fcc_mah);

	/* Android user-space property store (NOT a kernel node). */
	have_extm = read_extm(&extm);

	vm = t.valid_mask;
	mem_zero(zalgo, sizeof(zalgo));
	for (i = 0; i < 15 && i < (int)sizeof(t.zram_algo); i++)
		zalgo[i] = (char)t.zram_algo[i];
	zalgo[15] = 0;

	olen = 0;
	o_str("{\"ok\":true,\"abi\":"); o_num((long)t.abi_version); o_ch(',');
	o_key("profile");      o_num((long)t.profile);      o_ch(',');
	o_key("clamps");       o_num((long)t.clamps_mask);  o_ch(',');
	o_key("clamps_bits");  o_clamps_bits(t.clamps_mask); o_ch(',');
	o_key("cfg_bad");      o_num((long)cfg_bad_present()); o_ch(',');
	o_key("bypass");       o_num((long)t.bypass_chg);   o_ch(',');
	o_key("charge");       o_num((long)t.charge_limit); o_ch(',');
	o_key("watt");         o_num((long)t.fastchg_watt); o_ch(',');
	o_key("ttl_ms");       o_num((long)t.min_ttl_ms);   o_ch(',');
	o_key("f2fs_gc");      o_num((long)t.f2fs_gc_mode); o_ch(',');
	o_key("batt_custom");  o_num((long)t.batt_custom_mode); o_ch(',');
	o_key("fcc_mah");      o_num((long)t.real_fcc_mah); o_ch(',');
	o_key("chem_profile"); o_num((long)t.chem_profile); o_ch(',');
	o_key("dcir_mohm");    o_num((long)t.dcir_mohm);    o_ch(',');
	o_key("batt_temp_mc"); o_num((long)t.batt_temp_mc); o_ch(',');
	o_key("wakelock_ctl"); o_num((long)t.wakelock_ctl); o_ch(',');
	o_key("design_mah");   o_num((long)t.design_mah);   o_ch(',');
	o_key("auto_bypass");  o_num((long)t.auto_bypass);  o_ch(',');
	o_key("learn_done");   o_num((long)t.learn_done);   o_ch(',');
	o_key("cal_ready");    o_num((long)t.cal_ready);    o_ch(',');
	o_key("apex_active");  o_num((long)t.apex_active);  o_ch(',');
	o_kv_num("restrict_chg", (vm & ODIN_TELEM_V_RESTRICT) != 0,
		 (long)t.restrict_chg);
	o_kv_num("restrict_cur_ua", (vm & ODIN_TELEM_V_RESTRICT) != 0,
		 (long)t.restrict_cur_ua);
	o_kv_num("sconfig_cur", (vm & ODIN_TELEM_V_SCONFIG) != 0,
		 (long)t.sconfig_cur);

	o_kv_num("cpu0_khz", (vm & ODIN_TELEM_V_CPU0) != 0, (long)t.cpu0_khz);
	o_kv_num("cpu4_khz", (vm & ODIN_TELEM_V_CPU4) != 0, (long)t.cpu4_khz);
	o_kv_num("cpu7_khz", (vm & ODIN_TELEM_V_CPU7) != 0, (long)t.cpu7_khz);
	o_kv_num("gpu_hz", (vm & ODIN_TELEM_V_GPU) != 0, (long)t.gpu_hz);
	o_kv_num("tz_cpu_mc", (vm & ODIN_TELEM_V_TZ_CPU) != 0,
		 (long)t.tz_cpu_mc);
	o_kv_num("tz_batt_mc", (vm & ODIN_TELEM_V_TZ_BATT) != 0,
		 (long)t.tz_batt_mc);
	o_kv_num("batt_uv", (vm & ODIN_TELEM_V_BATT_UV) != 0,
		 (long)t.batt_uv);
	o_kv_num("batt_ua", (vm & ODIN_TELEM_V_BATT_UA) != 0,
		 (long)t.batt_ua);
	o_kv_num("batt_cap", (vm & ODIN_TELEM_V_BATT_CAP) != 0,
		 (long)t.batt_cap);
	o_kv_num("ufs_life_a", (vm & ODIN_TELEM_V_UFS) != 0,
		 (long)t.ufs_life_a);
	o_kv_num("ufs_life_b", (vm & ODIN_TELEM_V_UFS) != 0,
		 (long)t.ufs_life_b);
	o_kv_num("ufs_eol", (vm & ODIN_TELEM_V_UFS) != 0,
		 (long)t.ufs_eol);
	o_kv_str("zram_algo",
		 (vm & ODIN_TELEM_V_ZRAM) != 0 && zalgo[0] != 0, zalgo);
	o_kv_num("extm", have_extm, extm);
	o_key("batt_diag");
	o_ch('{');
	o_kv_num("abi_version", 1, (long)bd.abi_version);
	o_kv_num("learning", 1, (long)bd.learning);
	o_kv_num("low_valid", 1, (long)bd.low_valid);
	o_kv_num("start_raw", 1, (long)bd.start_raw);
	o_kv_num("peak_raw", 1, (long)bd.peak_raw);
	o_kv_num("int_mah", 1, (long)bd.int_mah);
	o_kv_num("elapsed_sec", 1, (long)bd.elapsed_sec);
	o_kv_num("cv_hold_sec", 1, (long)bd.cv_hold_sec);
	o_kv_num("trend_full", 1, (long)bd.trend_full);
	o_kv_num("chg_active", 1, (long)bd.chg_active);
	o_kv_num("counter_clamped", 1, (long)bd.counter_clamped);
	o_kv_num("last_event", 1, (long)bd.last_event);
	o_kv_num("peak_chg_ua", 1, (long)bd.peak_chg_ua);
	o_kv_num("last_chg_ua", 1, (long)bd.last_chg_ua);
	o_kv_num("last_uv", 1, (long)bd.last_uv);
	o_key("last_commit_mah");
	o_num((long)bd.last_commit_mah);
	o_ch('}');
	o_ch(',');

	if (olen > 0 && obuf[olen - 1] == ',')
		olen--;
	o_end();
	o_flush();
	return 0;
}

/* ------------------------------------------------------------------ */
/* Mutating commands                                                   */
/* ------------------------------------------------------------------ */

/* Silent variant: writes nothing.  Returns 0 or the negated errno. */
static int do_call_silent(u32 cmd, u32 flags, s32 a0, s32 a1)
{
	struct odin_ctrl_req r;
	long rc;

	req_init(&r, cmd, flags);
	r.arg0 = a0;
	r.arg1 = a1;
	rc = odin_call(&r);
	return rc == 0 ? 0 : (int)(-rc);
}

/* Noisy variant: prints {"ok":true} or {"ok":false,"err":N}. */
static int do_call(u32 cmd, u32 flags, s32 a0, s32 a1)
{
	int err = do_call_silent(cmd, flags, a0, a1);
	if (err == 0) {
		o_ok();
		return 0;
	}
	o_fail(err);
	return 3;
}

/* ------------------------------------------------------------------ */
/* apply-conf                                                          */
/* ------------------------------------------------------------------ */
static char conf_buf[8192];

#define APPLY_SKIP    0     /* unknown key: ignored, not counted      */
#define APPLY_OK      1     /* applied                                */
#define APPLY_BADVAL  2     /* known key, invalid value               */
#define APPLY_REJECT  (-1)  /* kernel rejected                        */

/*
 * Parse `want` comma-separated non-negative integers.
 * Whitespace is tolerated before and after each comma (and at both ends), so
 * "charge = 0, 80, 67" and " 0 ,80, 67 " both parse; empty tokens such as
 * "0,,67" or "0, ,67" are still rejected.
 */
static int parse_list(const char *v, long *out, int want)
{
	int idx = 0;
	long cur = 0;
	int any = 0;
	int after = 0;

	for (;;) {
		char c = *v;
		if (c == ' ' || c == '\t') {
			if (any)
				after = 1;           /* trailing blanks: reject mid-number space */
			v++;
			continue;
		}
		if (c == ',' || c == 0) {
			if (!any || idx >= want)
				return 0;
			out[idx++] = cur;
			cur = 0;
			any = 0;
			after = 0;
			if (c == 0)
				break;
			v++;
		} else if (c >= '0' && c <= '9') {
			if (after)
				return 0;
			if (cur > (0x7FFFFFFFL - (c - '0')) / 10)
				return 0;
			cur = cur * 10 + (c - '0');
			any = 1;
			v++;
		} else {
			return 0;
		}
	}
	return idx == want;
}

/* Single source of truth for the accepted fast-charge wattages. */
static int watt_allowed(long w)
{
	return w == ODIN_FASTCHG_WATT_33 || w == ODIN_FASTCHG_WATT_50 ||
	       w == ODIN_FASTCHG_WATT_67 || w == ODIN_FASTCHG_WATT_120;
}

/*
 * Shared bounds checks.  Both apply_one() and save-conf use these so a value
 * that cannot be applied can never be persisted, and vice versa.
 */
static int parse_battery_cal(const char *val, long *f)
{
	if (!parse_list(val, f, 2))
		return 0;
	if (f[0] < ODIN_BATT_CUSTOM_MIN || f[0] > ODIN_BATT_CUSTOM_MAX)
		return 0;
	if (f[1] < ODIN_CHEM_PROFILE_MIN || f[1] > ODIN_CHEM_PROFILE_MAX)
		return 0;
	return 1;
}

static int parse_charge(const char *val, long *f)
{
	if (!parse_list(val, f, 3))
		return 0;
	if (f[0] != 0 && f[0] != 1)
		return 0;
	if (f[1] < ODIN_CHARGE_LIMIT_MIN || f[1] > ODIN_CHARGE_LIMIT_MAX)
		return 0;
	if (!watt_allowed(f[2]))
		return 0;
	return 1;
}

static int apply_battery_cal(const char *val)
{
	long f[2];
	int rc;

	if (!parse_battery_cal(val, f))
		return APPLY_BADVAL;
	/* Legacy config.conf often carries battery_cal=0,0.  When a valid
	 * batt_cal.conf is present it is the authoritative calibration and is
	 * applied by service.sh AFTER apply-conf, so skip the wipe. */
	if (f[0] == 0 && f[1] == 0) {
		char cb[ODIN_CAL_MAX + 1];
		ulong cl = 0;
		int rb = cal_read_file(ODIN_CAL_FILE, cb, sizeof(cb), &cl);

		if (rb == 1 && cl > 0 && cal_batt_valid(cb, (long)cl))
			return APPLY_SKIP;
	}
	rc = do_call_silent(ODIN_CMD_BATTERY_CAL, ODIN_FLAGS_DEFAULT,
			    (s32)f[0], (s32)f[1]);
	return rc == 0 ? APPLY_OK : APPLY_REJECT;
}

static int apply_charge(const char *val)
{
	long f[3];
	int rc;

	if (!parse_charge(val, f))
		return APPLY_BADVAL;
	/* K4: manual bypass never survives a reboot.  Even if the file says
	 * charge=1,..., restore it with bypass=0 (limit and watt preserved). */
	rc = do_call_silent(ODIN_CMD_SET_CHARGE_CTL, ODIN_FLAGS_DEFAULT,
			    (s32)f[1], (s32)f[2]);
	return rc == 0 ? APPLY_OK : APPLY_REJECT;
}

/* -nostdlib has no snprintf; this is the only formatter needed here. */
static void num_str(char *d, long v)
{
	char t[24];
	int i = 0, j = 0;
	int neg = v < 0;
	unsigned long u = neg ? (unsigned long)(-v) : (unsigned long)v;

	if (u == 0) {
		d[0] = '0';
		d[1] = 0;
		return;
	}
	while (u) {
		t[i++] = (char)('0' + (int)(u % 10));
		u /= 10;
	}
	if (neg)
		d[j++] = '-';
	while (i > 0)
		d[j++] = t[--i];
	d[j] = 0;
}

/* Wall-clock and charge-bypass control now live entirely in the kernel
 * (ODIN_CMD_SET_CHARGE_CTL / GET_STATUS / GET_TELEMETRY); no userspace
 * writes to charger nodes are performed here. */

static int apply_one(const char *key, const char *val)
{
	long v;
	int rc;

	if (s_eq(key, "profile")) {
		if (!s_to_i(val, &v) || v < ODIN_PROFILE_MIN || v > ODIN_PROFILE_MAX)
			return APPLY_BADVAL;
		rc = do_call_silent(ODIN_CMD_SET_PROFILE, ODIN_FLAGS_DEFAULT, (s32)v, 0);
	} else if (s_eq(key, "clamps")) {
		if (!s_to_i(val, &v) || v < 0 || v > (long)ODIN_CLAMPS_MASK_MAX)
			return APPLY_BADVAL;
		/* Old config.conf might carry the Apex-owned BIT(6); mask it
		 * off instead of rejecting the whole config. */
		v &= (long)ODIN_CLAMP_USER_MASK;
		rc = do_call_silent(ODIN_CMD_SET_CLAMPS, ODIN_FLAGS_DEFAULT, (s32)v, 0);
	} else if (s_eq(key, "ttl_ms") || s_eq(key, "min_ttl_ms")) {
		if (!s_to_i(val, &v) || v < ODIN_MIN_TTL_MS_MIN ||
		    v > ODIN_MIN_TTL_MS_MAX)
			return APPLY_BADVAL;
		rc = do_call_silent(ODIN_CMD_EXT_EXPERIMENTAL, ODIN_FLAGS_TTL_APPLY,
				    (s32)v, 0);
	} else if (s_eq(key, "storage_gc") || s_eq(key, "f2fs_gc")) {
		if (!s_to_i(val, &v) || v < ODIN_STORAGE_GC_MIN ||
		    v > ODIN_STORAGE_GC_MAX)
			return APPLY_BADVAL;
		rc = do_call_silent(ODIN_CMD_STORAGE_GC, ODIN_FLAGS_DEFAULT, (s32)v, 0);
	} else if (s_eq(key, "wakelock")) {
		if (!s_to_i(val, &v) || v < ODIN_WAKELOCK_MIN || v > ODIN_WAKELOCK_MAX)
			return APPLY_BADVAL;
		rc = do_call_silent(ODIN_CMD_WAKELOCK_CTL, ODIN_FLAGS_DEFAULT, (s32)v, 0);
	} else if (s_eq(key, "battery_cal")) {
		return apply_battery_cal(val);
	} else if (s_eq(key, "charge")) {
		return apply_charge(val);
	} else if (s_eq(key, "design_mah")) {
		if (!s_to_i(val, &v) || v < 0 || v > 100000)
			return APPLY_BADVAL;
		rc = do_call_silent(ODIN_CMD_BATT_CFG, 0U, (s32)v, 0);
	} else if (s_eq(key, "auto_bypass")) {
		if (!s_to_i(val, &v) || (v != 0 && v != 1))
			return APPLY_BADVAL;
		rc = do_call_silent(ODIN_CMD_BATT_CFG, 1U, (s32)v, 0);
	} else if (s_eq(key, "hwui_vk")) {
		if (!s_to_i(val, &v) || (v != 0 && v != 1))
			return APPLY_BADVAL;
		/* Userspace-only knob: service.sh reads it at boot and runs
		 * resetprop.  The kernel has no such command, so it is skipped
		 * (not counted) rather than rejected as an unknown key. */
		return APPLY_SKIP;
	} else {
		return APPLY_SKIP;
	}

	return rc == 0 ? APPLY_OK : APPLY_REJECT;
}

static int cmd_apply_conf(const char *path)
{
	long n, i;
	int trunc = 0;

	n = f_read_loop_ex(path, conf_buf, sizeof(conf_buf), 16, &trunc);
	if (n < 0 || trunc) {
		olen = 0;
		o_str(trunc ? "{\"ok\":false,\"err\":\"oversize\",\"applied\":0}\n"
			    : "{\"ok\":false,\"err\":\"no_conf\",\"applied\":0}\n");
		o_flush();
		return 4;
	}

	{
		int applied = 0;
		int badval = 0;
		int rejected = 0;

		i = 0;
		while (i < n) {
			char line[256];
			int li = 0;
			int s, e, k, ki;
			char key[96];
			const char *val;
			int r;

			while (i < n && conf_buf[i] != '\n' && li < (int)sizeof(line) - 1)
				line[li++] = conf_buf[i++];
			line[li] = 0;
			if (i < n && conf_buf[i] != '\n') {
				int first = 0;

				/* Overlong line (newline-terminated or unterminated
				 * EOF): skip the remainder, then only a non-blank,
				 * non-comment line counts as a bad value. */
				while (i < n && conf_buf[i] != '\n')
					i++;
				if (i < n)
					i++;
				while (first < li && (line[first] == ' ' ||
						      line[first] == '\t'))
					first++;
				if (first < li && line[first] != '#' &&
				    line[first] != ';')
					badval++;
				continue;
			}
			if (i < n)
				i++;

			s = 0;
			e = li;
			while (s < e && (line[s] == ' ' || line[s] == '\t'))
				s++;
			while (e > s && (line[e - 1] == ' ' || line[e - 1] == '\t' ||
					 line[e - 1] == '\r'))
				e--;
			line[e] = 0;
			if (line[s] == 0 || line[s] == '#' || line[s] == ';')
				continue;

			k = s;
			ki = 0;
			while (k < e && line[k] != '=') {
				if (ki < (int)sizeof(key) - 1)
					key[ki++] = line[k];
				k++;
			}
			key[ki] = 0;
			if (k >= e)
				continue;                /* no '=' -> ignore */
			while (ki > 0 && (key[ki - 1] == ' ' || key[ki - 1] == '\t'))
				key[--ki] = 0;
			if (key[0] == 0)
				continue;

			/* Skip ALL leading whitespace after '=' so that
			 * "charge = 0,80,67" parses correctly. */
			val = line + k + 1;
			while (*val == ' ' || *val == '\t')
				val++;

			r = apply_one(key, val);
			if (r == APPLY_OK) {
				applied++;
			} else if (r == APPLY_BADVAL) {
				badval++;
			} else if (r == APPLY_REJECT) {
				rejected++;
			}
			/* APPLY_SKIP: unknown key -> not counted, not a failure */
		}

		olen = 0;
		if (badval == 0 && rejected == 0) {
			o_str("{\"ok\":true,\"applied\":");
			o_num(applied);
			o_str("}\n");
			o_flush();
			return 0;
		}
		/* Report both failure classes so the caller can tell a malformed
		 * value from a kernel rejection without re-reading the config. */
		o_str("{\"ok\":false,\"err\":\"");
		if (badval && rejected)
			o_str("mixed");
		else
			o_str(rejected ? "rejected" : "badval");
		o_str("\",\"applied\":");
		o_num(applied);
		o_str(",\"badval\":");
		o_num(badval);
		o_str(",\"rejected\":");
		o_num(rejected);
		o_str("}\n");
		o_flush();
		/* Kernel rejection outranks a pure value error. */
		return rejected ? 3 : 2;
	}
}

/* ------------------------------------------------------------------ */
/* save-conf                                                           */
/* ------------------------------------------------------------------ */
/* Stage C.1: learned calibration is kept in its own 0600 file so the
 * boot-loop guard quarantining config.conf never discards it.  Path macros
 * are defined near the top of the file. */

/* Any control character (newline included) would break the line format. */
static int has_ctrl(const char *s)
{
	while (*s) {
		unsigned char c = (unsigned char)*s++;
		if (c < 0x20 || c == 0x7f)
			return 1;
	}
	return 0;
}

/* The exact set of keys save-conf is willing to persist. */
static int conf_key_known(const char *key)
{
	return s_eq(key, "profile") || s_eq(key, "clamps") ||
	       s_eq(key, "charge") || s_eq(key, "battery_cal") ||
	       s_eq(key, "wakelock") || s_eq(key, "storage_gc") ||
	       s_eq(key, "ttl_ms") || s_eq(key, "min_ttl_ms") ||
	       s_eq(key, "f2fs_gc") || s_eq(key, "hwui_vk") ||
	       s_eq(key, "design_mah") || s_eq(key, "auto_bypass");
}

/*
 * Bounds check for save-conf.  Every branch mirrors apply_one() exactly; the
 * only extra key is hwui_vk, which never reaches the kernel.
 */
static int conf_value_valid(const char *key, const char *val)
{
	long v;
	long f[3];

	if (s_eq(key, "profile"))
		return s_to_i(val, &v) && v >= ODIN_PROFILE_MIN &&
		       v <= ODIN_PROFILE_MAX;
	if (s_eq(key, "clamps"))
		return s_to_i(val, &v) && v >= 0 &&
		       v <= (long)ODIN_CLAMP_USER_MASK;
	if (s_eq(key, "ttl_ms") || s_eq(key, "min_ttl_ms"))
		return s_to_i(val, &v) && v >= ODIN_MIN_TTL_MS_MIN &&
		       v <= ODIN_MIN_TTL_MS_MAX;
	if (s_eq(key, "storage_gc") || s_eq(key, "f2fs_gc"))
		return s_to_i(val, &v) && v >= ODIN_STORAGE_GC_MIN &&
		       v <= ODIN_STORAGE_GC_MAX;
	if (s_eq(key, "wakelock"))
		return s_to_i(val, &v) && v >= ODIN_WAKELOCK_MIN &&
		       v <= ODIN_WAKELOCK_MAX;
	if (s_eq(key, "hwui_vk") || s_eq(key, "auto_bypass"))
		return s_to_i(val, &v) && (v == 0 || v == 1);
	if (s_eq(key, "design_mah"))
		return s_to_i(val, &v) && v >= 0 && v <= 100000;
	if (s_eq(key, "battery_cal"))
		return parse_battery_cal(val, f);
	if (s_eq(key, "charge"))
		return parse_charge(val, f);
	return 0;
}

/* Write the whole buffer to fd, retrying on EINTR.  Returns 0 on success. */
static int fd_write_all(long fd, const char *buf, long n)
{
	long off = 0;

	while (off < n) {
		long w = sys4(SYS_write, fd, (long)(buf + off), n - off, 0);
		if (w == ERR_EINTR)
			continue;
		if (w <= 0)
			return -1;
		off += w;
	}
	return 0;
}

static long flock_retry(long fd)
{
	long r;

	do {
		r = sys4(SYS_flock, fd, LOCK_EX, 0, 0);
	} while (r == ERR_EINTR);
	return r;
}

static void fsync_dir(const char *path)
{
	long dfd = sys4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY, 0);

	if (dfd >= 0) {
		sys4(SYS_fsync, dfd, 0, 0, 0);
		sys4(SYS_close, dfd, 0, 0, 0);
	}
}

/* Atomic 0600 write: mkdir, exclusive flock, PID-unique temp file, fsync,
 * rename, then fsync of the directory entry.  Errors are -1 and leave the
 * previous file intact. */
static int cal_write_atomic(const char *target, const char *tmpbase,
			    const char *data, long len)
{
	char tmp[128];
	long fd, lockfd;
	int ok = 0;

	sys4(SYS_mkdirat, AT_FDCWD, (long)ODIN_CONF_DIR, 0700, 0);
	lockfd = sys4(SYS_openat, AT_FDCWD, (long)ODIN_CAL_LOCK,
		      O_WRONLY | O_CREAT, 0600);
	if (lockfd < 0)
		return -1;
	if (flock_retry(lockfd) < 0) {
		sys4(SYS_close, lockfd, 0, 0, 0);
		return -1;
	}
	s_copy(tmp, tmpbase, sizeof(tmp));
	if (!path_num(tmp, sizeof(tmp), sys4(SYS_getpid, 0, 0, 0, 0)))
		goto out;
	fd = sys4(SYS_openat, AT_FDCWD, (long)tmp,
		  O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		goto out;
	if (fd_write_all(fd, data, len) < 0 ||
	    sys4(SYS_fsync, fd, 0, 0, 0) < 0) {
		sys4(SYS_close, fd, 0, 0, 0);
		sys4(SYS_unlinkat, AT_FDCWD, (long)tmp, 0, 0);
		goto out;
	}
	sys4(SYS_close, fd, 0, 0, 0);
	if (sys4(SYS_renameat, AT_FDCWD, (long)tmp,
		 AT_FDCWD, (long)target) < 0) {
		sys4(SYS_unlinkat, AT_FDCWD, (long)tmp, 0, 0);
		goto out;
	}
	fsync_dir(ODIN_CONF_DIR);
	ok = 1;
out:
	sys4(SYS_close, lockfd, 0, 0, 0);
	return ok ? 0 : -1;
}

/* Stage C.1: write the learned FCC into batt_cal.conf (mode 0600) using the
 * shared flock + PID-unique temp + fsync + rename path. */
static int cal_save(long chem, long fcc)
{
	char num[24];
	char buf[96];
	char old[96];
	long n, i;
	int trunc = 0;

	if (chem < 0 || chem > 2 ||
	    fcc < ODIN_FCC_MIN_MAH || fcc > ODIN_FCC_MAX_MAH)
		return -1;
	s_copy(buf, "chem=", sizeof(buf));
	num_str(num, chem);
	s_copy(buf + s_len(buf), num, sizeof(buf) - s_len(buf));
	s_copy(buf + s_len(buf), "\nfcc=", sizeof(buf) - s_len(buf));
	num_str(num, fcc);
	s_copy(buf + s_len(buf), num, sizeof(buf) - s_len(buf));
	s_copy(buf + s_len(buf), "\n", sizeof(buf) - s_len(buf));

	/* Idempotent: skip the rewrite when the on-disk file already matches
	 * (chem, fcc) exactly. */
	n = f_read_loop_ex(ODIN_CAL_FILE, old, sizeof(old), 1, &trunc);
	if (n > 0 && !trunc && n == (long)s_len(buf)) {
		for (i = 0; i < n; i++) {
			if (old[i] != buf[i])
				break;
		}
		if (i == n)
			return 0;
	}
	return cal_write_atomic(ODIN_CAL_FILE, ODIN_CAL_TMP, buf,
				(long)s_len(buf));
}

/* Stage C.1: load batt_cal.conf and restore the calibration into the kernel
 * via ODIN_CMD_BATT_CFG flags=2 (arg0 = chem, arg1 = fcc_mAh). */
static int cal_apply_file(const char *path)
{
	char *p, *end, *nl;
	long n, chem = -1, fcc = -1;

	n = f_read(path, conf_buf, sizeof(conf_buf));
	if (n <= 0)
		return -1;
	p = conf_buf;
	end = conf_buf + n;
	while (p < end) {
		nl = p;
		while (nl < end && *nl != '\n')
			nl++;
		*nl = 0;
		if (s_starts(p, "chem=")) {
			if (!s_to_i(p + 5, &chem))
				chem = -1;
		} else if (s_starts(p, "fcc=")) {
			if (!s_to_i(p + 4, &fcc))
				fcc = -1;
		}
		p = nl + 1;
	}
	if (chem < 0 || chem > 2 ||
	    fcc < ODIN_FCC_MIN_MAH || fcc > ODIN_FCC_MAX_MAH)
		return -1;
	return do_call_silent(ODIN_CMD_BATT_CFG, 2U, (s32)chem, (s32)fcc);
}

static void conf_fail(const char *why)
{
	olen = 0;
	o_str("{\"ok\":false,\"err\":\"");
	o_str(why);
	o_str("\"}\n");
	o_flush();
}

/* ------------------------------------------------------------------ */
/* cal-export / cal-import: strict whitelists + flock + atomic 0600.   */
/* ------------------------------------------------------------------ */
static int parse_uint_tok(const char **pp, const char *end, long *out)
{
	const char *p = *pp;
	long v = 0;
	int any = 0;

	while (p < end && *p >= '0' && *p <= '9') {
		if (v > 1000000L)
			return 0;
		v = v * 10 + (*p - '0');
		any = 1;
		p++;
	}
	if (!any || v > 100000L)
		return 0;
	*pp = p;
	*out = v;
	return 1;
}

/* batt_cal.conf whitelist: exactly "chem=<0..2>\nfcc=<1..100000>\n". */
static int cal_batt_valid(const char *s, long n)
{
	const char *p = s, *end = s + n;
	long chem = 0, fcc = 0;

	if (n <= 0 || n > 64)
		return 0;
	if (end - p < 5 || p[0] != 'c' || p[1] != 'h' || p[2] != 'e' ||
	    p[3] != 'm' || p[4] != '=')
		return 0;
	p += 5;
	if (!parse_uint_tok(&p, end, &chem) || chem > 2)
		return 0;
	if (p >= end || *p != '\n')
		return 0;
	p++;
	if (end - p < 4 || p[0] != 'f' || p[1] != 'c' || p[2] != 'c' ||
	    p[3] != '=')
		return 0;
	p += 4;
	if (!parse_uint_tok(&p, end, &fcc) ||
	    fcc < ODIN_FCC_MIN_MAH || fcc > ODIN_FCC_MAX_MAH)
		return 0;
	if (p < end && *p == '\n')
		p++;
	return p == end;
}

/* awb_cal.conf whitelist: exactly three decimals in [0.80, 1.35]. */
static int cal_awb_valid(const char *s, long n)
{
	const char *p = s, *end = s + n;
	int i;

	if (n <= 0 || n > 96)
		return 0;
	for (i = 0; i < 3; i++) {
		long whole = 0, frac = 0, v1000;
		int wdig = 0, fdig = 0;

		if (i > 0) {
			if (p >= end || (*p != ' ' && *p != '\t'))
				return 0;
			while (p < end && (*p == ' ' || *p == '\t'))
				p++;
		}
		while (p < end && *p >= '0' && *p <= '9') {
			if (whole > 1000L)
				return 0;
			whole = whole * 10 + (*p - '0');
			wdig++;
			p++;
		}
		if (!wdig)
			return 0;
		if (p < end && *p == '.') {
			p++;
			while (p < end && *p >= '0' && *p <= '9') {
				if (fdig < 3) {
					frac = frac * 10 + (*p - '0');
					fdig++;
				}
				p++;
			}
			if (fdig == 0)
				return 0;
		}
		while (fdig < 3) {
			frac *= 10;
			fdig++;
		}
		v1000 = whole * 1000 + frac;
		if (v1000 < 800 || v1000 > 1350)
			return 0;
	}
	if (p < end && *p == '\n')
		p++;
	return p == end;
}

static const char b64_tbl[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_val(int c)
{
	if (c >= 'A' && c <= 'Z')
		return c - 'A';
	if (c >= 'a' && c <= 'z')
		return c - 'a' + 26;
	if (c >= '0' && c <= '9')
		return c - '0' + 52;
	if (c == '+')
		return 62;
	if (c == '/')
		return 63;
	return -1;
}

static void b64_encode(const u8 *in, ulong n, char *out, ulong cap)
{
	ulong i = 0, j = 0;

	while (i < n && j + 5 <= cap) {
		u32 v = (u32)in[i] << 16;
		ulong rem = n - i;
		int have2 = rem > 1, have3 = rem > 2;

		if (have2)
			v |= (u32)in[i + 1] << 8;
		if (have3)
			v |= (u32)in[i + 2];
		out[j++] = b64_tbl[(v >> 18) & 63];
		out[j++] = b64_tbl[(v >> 12) & 63];
		out[j++] = have2 ? b64_tbl[(v >> 6) & 63] : '=';
		out[j++] = have3 ? b64_tbl[v & 63] : '=';
		i += 3;
	}
	out[j] = 0;
}

static long b64_decode(const char *in, char *out, ulong cap, int *ok)
{
	ulong len = s_len(in), i = 0, o = 0;

	if (ok)
		*ok = 0;
	if (len == 0 || (len & 3UL) != 0)
		return 0;
	while (i < len) {
		char c0 = in[i], c1 = in[i + 1], c2 = in[i + 2], c3 = in[i + 3];
		int v0, v1, v2 = 0, v3 = 0, nb;

		v0 = b64_val((unsigned char)c0);
		v1 = b64_val((unsigned char)c1);
		if (v0 < 0 || v1 < 0)
			return 0;
		if (c2 == '=') {
			if (c3 != '=' || i + 4 != len)
				return 0;
			nb = 1;
		} else {
			v2 = b64_val((unsigned char)c2);
			if (v2 < 0)
				return 0;
			if (c3 == '=') {
				if (i + 4 != len)
					return 0;
				nb = 2;
			} else {
				v3 = b64_val((unsigned char)c3);
				if (v3 < 0)
					return 0;
				nb = 3;
			}
		}
		if (o + (ulong)nb > cap)
			return 0;
		out[o++] = (char)((v0 << 2) | (v1 >> 4));
		if (nb >= 2)
			out[o++] = (char)(((v1 & 0xF) << 4) | (v2 >> 2));
		if (nb >= 3)
			out[o++] = (char)(((v2 & 0x3) << 6) | v3);
		i += 4;
	}
	if (ok)
		*ok = 1;
	return (long)o;
}

/* 1 = read, 0 = absent, -1 = I/O or oversize. */
static int cal_read_file(const char *path, char *buf, ulong cap, ulong *out_len)
{
	int trunc = 0;
	long n = f_read_loop_ex(path, buf, cap, 1, &trunc);

	if (n == ERR_ENOENT)
		return 0;
	if (n < 0 || trunc)
		return -1;
	*out_len = (ulong)n;
	return 1;
}

static int cmd_cal_export(void)
{
	char bbuf[ODIN_CAL_MAX + 1], abuf[ODIN_CAL_MAX + 1];
	ulong bl = 0, al = 0;
	char bb64[400], ab64[400];
	int rb, ra;

	rb = cal_read_file(ODIN_CAL_FILE, bbuf, sizeof(bbuf), &bl);
	if (rb < 0) {
		conf_fail("io");
		return 5;
	}
	ra = cal_read_file(ODIN_AWB_FILE, abuf, sizeof(abuf), &al);
	if (ra < 0) {
		conf_fail("io");
		return 5;
	}
	if (rb == 1 && bl > 0 &&
	    !cal_batt_valid(bbuf, (long)bl)) {
		conf_fail("badval");
		return 2;
	}
	if (ra == 1 && al > 0 &&
	    !cal_awb_valid(abuf, (long)al)) {
		conf_fail("badval");
		return 2;
	}
	bb64[0] = 0;
	ab64[0] = 0;
	if (rb == 1 && bl > 0)
		b64_encode((const u8 *)bbuf, bl, bb64, sizeof(bb64));
	if (ra == 1 && al > 0)
		b64_encode((const u8 *)abuf, al, ab64, sizeof(ab64));

	olen = 0;
	o_str("{\"ok\":true,\"batt_cal\":\""); o_str(bb64);
	o_str("\",\"awb_cal\":\""); o_str(ab64); o_str("\"}\n");
	o_flush();
	return 0;
}

static int cmd_cal_import(const char *b64)
{
	char raw[ODIN_CAL_MAX + 44];
	int ok = 0;
	long n;

	n = b64_decode(b64, raw, ODIN_CAL_MAX, &ok);
	if (!ok || n <= 0) {
		conf_fail("badval");
		return 2;
	}
	if (cal_batt_valid(raw, n)) {
		if (cal_write_atomic(ODIN_CAL_FILE, ODIN_CAL_TMP,
				     raw, n) < 0) {
			conf_fail("io");
			return 5;
		}
		/* Apply the imported calibration immediately. */
		(void)cal_apply_file(ODIN_CAL_FILE);
		olen = 0;
		o_str("{\"ok\":true,\"file\":\"batt_cal.conf\"}\n");
		o_flush();
		return 0;
	}
	if (cal_awb_valid(raw, n)) {
		if (cal_write_atomic(ODIN_AWB_FILE, ODIN_AWB_TMP,
				     raw, n) < 0) {
			conf_fail("io");
			return 5;
		}
		olen = 0;
		o_str("{\"ok\":true,\"file\":\"awb_cal.conf\"}\n");
		o_flush();
		return 0;
	}
	conf_fail("badval");
	return 2;
}

/* ------------------------------------------------------------------ */
/* get-conf <key> / set-apex <0|1>                                     */
/* ------------------------------------------------------------------ */
static int cmd_get_conf(const char *key)
{
	char val[256];
	long n, p, end;
	int trunc = 0, have = 0;

	if (has_ctrl(key) || !conf_key_known(key)) {
		conf_fail("badkey");
		return 2;
	}
	val[0] = 0;
	n = f_read_loop_ex(ODIN_CONF_FILE, conf_buf, sizeof(conf_buf), 16, &trunc);
	if (trunc) {
		conf_fail("oversize");
		return 4;
	}
	if (n < 0 && n != ERR_ENOENT) {
		conf_fail("io");
		return 5;
	}
	end = n > 0 ? n : 0;
	p = 0;
	while (p < end) {
		char line[260];
		int li = 0;
		int s, e, k, ki;
		char kbuf[96];
		int vs, ve;

		while (p < end && conf_buf[p] != '\n' && li < 255)
			line[li++] = conf_buf[p++];
		if (p < end && conf_buf[p] != '\n') {
			while (p < end && conf_buf[p] != '\n')
				p++;
		}
		if (p < end)
			p++;
		line[li] = 0;
		s = 0;
		e = li;
		while (s < e && (line[s] == ' ' || line[s] == '\t'))
			s++;
		while (e > s && (line[e - 1] == ' ' || line[e - 1] == '\t' ||
				 line[e - 1] == '\r'))
			e--;
		line[e] = 0;
		if (line[s] == 0 || line[s] == '#' || line[s] == ';')
			continue;
		k = s;
		ki = 0;
		while (k < e && line[k] != '=') {
			if (ki < (int)sizeof(kbuf) - 1)
				kbuf[ki++] = line[k];
			k++;
		}
		kbuf[ki] = 0;
		if (k >= e)
			continue;
		while (ki > 0 && (kbuf[ki - 1] == ' ' ||
				  kbuf[ki - 1] == '\t'))
			kbuf[--ki] = 0;
		if (!s_eq(kbuf, key))
			continue;
		vs = k + 1;
		while (vs < e && (line[vs] == ' ' || line[vs] == '\t'))
			vs++;
		ve = e;
		while (ve > vs && (line[ve - 1] == ' ' ||
				   line[ve - 1] == '\t' ||
				   line[ve - 1] == '\r'))
			ve--;
		{
			int vi, vl = ve - vs;

			if (vl >= (int)sizeof(val))
				vl = (int)sizeof(val) - 1;
			for (vi = 0; vi < vl; vi++)
				val[vi] = line[vs + vi];
			val[vl] = 0;
		}
		have = 1;
	}

	olen = 0;
	o_str("{\"ok\":true,\"key\":\"");
	o_esc(key);
	o_str("\",\"value\":");
	if (have) {
		o_ch('"');
		o_esc(val);
		o_ch('"');
	} else {
		o_str("null");
	}
	o_str("}\n");
	o_flush();
	return 0;
}

static int cmd_set_apex(long v)
{
	struct odin_ctrl_req r;
	long rc;

	req_init(&r, ODIN_CMD_SET_APEX, (u32)v);
	rc = odin_call(&r);
	if (rc != 0) {
		o_fail((int)(-rc));
		return 3;
	}
	olen = 0;
	o_str("{\"ok\":true,\"active\":");
	o_num(v);
	o_str("}\n");
	o_flush();
	return 0;
}

/*
 * save-conf <key> <val>
 *
 * Validate with the same bounds as apply_one(), then rewrite
 * /data/adb/odin_ctrl/config.conf: the matching `key=` line is replaced (or a
 * new line is appended), written to a 0600 temp file, fsync'ed and renamed
 * over the real config.  A crash mid-write can only leave the old config or
 * the .tmp behind -- never a half-written config.conf.
 */
/* Alias keys share one slot: writing ttl_ms must replace/remove any
 * min_ttl_ms line (and vice versa), same for storage_gc / f2fs_gc. */
static int conf_key_same(const char *a, const char *b)
{
	if (s_eq(a, b))
		return 1;
	if ((s_eq(a, "ttl_ms") || s_eq(a, "min_ttl_ms")) &&
	    (s_eq(b, "ttl_ms") || s_eq(b, "min_ttl_ms")))
		return 1;
	if ((s_eq(a, "storage_gc") || s_eq(a, "f2fs_gc")) &&
	    (s_eq(b, "storage_gc") || s_eq(b, "f2fs_gc")))
		return 1;
	return 0;
}

static int cmd_save_conf(const char *key, const char *val)
{
	long n, i, fd = -1, lockfd = -1;
	int trunc = 0;
	int replaced = 0;
	int tmp_created = 0;
	char tmp_path[128];

	if (has_ctrl(key) || !conf_key_known(key)) {
		conf_fail("badkey");
		return 2;
	}
	if (has_ctrl(val) || !conf_value_valid(key, val) ||
	    s_len(key) + 1 + s_len(val) >= 255) {
		conf_fail("badval");
		return 2;
	}

	/* Ensure the state directory exists (0700).  EEXIST is fine. */
	sys4(SYS_mkdirat, AT_FDCWD, (long)ODIN_CONF_DIR, 0700, 0);

	/* Serialise concurrent writers: hold an exclusive flock on .conf.lock
	 * across the whole read-modify-write-fsync-rename sequence. */
	lockfd = sys4(SYS_openat, AT_FDCWD, (long)ODIN_CONF_LOCK,
		      O_WRONLY | O_CREAT, 0600);
	if (lockfd < 0)
		goto io_fail;
	if (flock_retry(lockfd) < 0)
		goto io_fail;

	n = f_read_loop_ex(ODIN_CONF_FILE, conf_buf, sizeof(conf_buf), 16, &trunc);
	if (trunc) {
		sys4(SYS_close, lockfd, 0, 0, 0);
		conf_fail("oversize");
		return 4;
	}
	if (n == ERR_ENOENT)
		n = 0;                       /* absent -> start from empty */
	else if (n < 0)
		goto io_fail;                /* unreadable existing config: do NOT clobber */

	if (n + (long)s_len(key) + (long)s_len(val) + 2 >= (long)sizeof(conf_buf)) {
		sys4(SYS_close, lockfd, 0, 0, 0);
		conf_fail("oversize");
		return 4;
	}

	/* PID-unique temp name so concurrent invocations never share a temp file. */
	s_copy(tmp_path, ODIN_CONF_TMP, sizeof(tmp_path));
	if (!path_num(tmp_path, sizeof(tmp_path),
		      sys4(SYS_getpid, 0, 0, 0, 0)))
		goto io_fail;

	fd = sys4(SYS_openat, AT_FDCWD, (long)tmp_path,
		  O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		goto io_fail;
	tmp_created = 1;

	i = 0;
	while (i < n) {
		long ls = i;
		long le = i;
		long s, e, k;
		int kb;
		char keybuf[96];

		while (le < n && conf_buf[le] != '\n')
			le++;

		/* key parsing only: trim surrounding blanks and any CR */
		s = ls;
		e = le;
		while (e > s && (conf_buf[e - 1] == '\r' ||
				 conf_buf[e - 1] == ' ' ||
				 conf_buf[e - 1] == '\t'))
			e--;
		while (s < e && (conf_buf[s] == ' ' || conf_buf[s] == '\t'))
			s++;

		if (s < e && conf_buf[s] != '#' && conf_buf[s] != ';') {
			kb = 0;
			k = s;
			while (k < e && conf_buf[k] != '=') {
				if (kb < (int)sizeof(keybuf) - 1)
					keybuf[kb++] = conf_buf[k];
				k++;
			}
			keybuf[kb] = 0;
			while (kb > 0 && (keybuf[kb - 1] == ' ' ||
					  keybuf[kb - 1] == '\t'))
				keybuf[--kb] = 0;

			if (k < e && kb > 0 && conf_key_same(keybuf, key)) {
				if (!replaced) {
					if (fd_write_all(fd, key,
							 (long)s_len(key)) ||
					    fd_write_all(fd, "=", 1) ||
					    fd_write_all(fd, val,
							 (long)s_len(val)) ||
					    fd_write_all(fd, "\n", 1))
						goto io_fail;
					replaced = 1;
				}
				i = le + 1;
				continue;
			}
		}

		if (le > ls && fd_write_all(fd, conf_buf + ls, le - ls))
			goto io_fail;
		if (fd_write_all(fd, "\n", 1))
			goto io_fail;
		i = le + 1;
	}

	if (!replaced) {
		if (fd_write_all(fd, key, (long)s_len(key)) ||
		    fd_write_all(fd, "=", 1) ||
		    fd_write_all(fd, val, (long)s_len(val)) ||
		    fd_write_all(fd, "\n", 1))
			goto io_fail;
	}

	if (sys4(SYS_fsync, fd, 0, 0, 0) < 0)
		goto io_fail;
	sys4(SYS_close, fd, 0, 0, 0);
	fd = -1;

	if (sys4(SYS_renameat, AT_FDCWD, (long)tmp_path,
		 AT_FDCWD, (long)ODIN_CONF_FILE) < 0)
		goto io_fail;
	tmp_created = 0;                     /* renamed: no temp file left */
	fsync_dir(ODIN_CONF_DIR);

	sys4(SYS_close, lockfd, 0, 0, 0);
	lockfd = -1;

	olen = 0;
	o_str("{\"ok\":true}\n");
	o_flush();
	return 0;

io_fail:
	if (fd >= 0)
		sys4(SYS_close, fd, 0, 0, 0);
	if (tmp_created)
		sys4(SYS_unlinkat, AT_FDCWD, (long)tmp_path, 0, 0);
	if (lockfd >= 0)
		sys4(SYS_close, lockfd, 0, 0, 0);
	conf_fail("io");
	return 5;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
static int usage(void)
{
	olen = 0;
	o_str("{\"ok\":false,\"err\":\"usage\"}\n");
	o_flush();
	return 2;
}

static void wout(const char *s)
{
	sys4(SYS_write, 1, (long)s, (long)s_len(s), 0);
}

int odin_main(ulong *sp);

int odin_main(ulong *sp)
{
	int argc = (int)sp[0];
	char **argv = (char **)&sp[1];
	long v;

	if (argc < 2)
		return usage();

	if (s_eq(argv[1], "status"))
		return cmd_status();

	if (s_eq(argv[1], "set-profile")) {
		int rc;

		if (argc < 3 || !s_to_i(argv[2], &v))
			return usage();
		if (v < ODIN_PROFILE_MIN || v > ODIN_PROFILE_MAX)
			return usage();
		rc = do_call_silent(ODIN_CMD_SET_PROFILE, ODIN_FLAGS_DEFAULT,
				    (s32)v, 0);
		if (rc == 0) {
			o_ok();
			return 0;
		}
		o_fail(rc);
		return 3;
	}

	if (s_eq(argv[1], "set-clamps")) {
		if (argc < 3 || !s_to_i(argv[2], &v))
			return usage();
		if (v < 0 || v > (long)ODIN_CLAMP_USER_MASK)
			return usage();
		return do_call(ODIN_CMD_SET_CLAMPS, ODIN_FLAGS_DEFAULT, (s32)v, 0);
	}

	if (s_eq(argv[1], "set-design")) {
		if (argc < 3 || !s_to_i(argv[2], &v))
			return usage();
		if (v < 0 || v > 100000)
			return usage();
		return do_call(ODIN_CMD_BATT_CFG, 0U, (s32)v, 0);
	}

	if (s_eq(argv[1], "set-auto-bypass")) {
		if (argc < 3 || !s_to_i(argv[2], &v))
			return usage();
		if (v != 0 && v != 1)
			return usage();
		return do_call(ODIN_CMD_BATT_CFG, 1U, (s32)v, 0);
	}

	if (s_eq(argv[1], "set-ttl")) {
		if (argc < 3 || !s_to_i(argv[2], &v))
			return usage();
		if (v < ODIN_MIN_TTL_MS_MIN || v > ODIN_MIN_TTL_MS_MAX)
			return usage();
		return do_call(ODIN_CMD_EXT_EXPERIMENTAL, ODIN_FLAGS_TTL_APPLY,
			       (s32)v, 0);
	}

	if (s_eq(argv[1], "clear-bad")) {
		long rc = sys4(SYS_unlinkat, AT_FDCWD,
			       (long)"/data/adb/odin_ctrl/config.conf.bad", 0, 0);

		/* ENOENT means there is nothing to clear: still success. */
		if (rc < 0 && rc != ERR_ENOENT) {
			o_fail((int)(-rc));
			return 3;
		}
		o_ok();
		return 0;
	}

	if (s_eq(argv[1], "set-charge")) {
		long by, lim, wt;
		if (argc < 5)
			return usage();
		if (!s_to_i(argv[2], &by) || !s_to_i(argv[3], &lim) ||
		    !s_to_i(argv[4], &wt))
			return usage();
		if (by != 0 && by != 1)
			return usage();
		if (lim < ODIN_CHARGE_LIMIT_MIN || lim > ODIN_CHARGE_LIMIT_MAX)
			return usage();
		if (!watt_allowed(wt))
			return usage();
		return do_call(ODIN_CMD_SET_CHARGE_CTL, (u32)by, (s32)lim, (s32)wt);
	}

	if (s_eq(argv[1], "battery-cal")) {
		long cm, cp;
		if (argc < 4)
			return usage();
		if (!s_to_i(argv[2], &cm) || !s_to_i(argv[3], &cp))
			return usage();
		if (cm < ODIN_BATT_CUSTOM_MIN || cm > ODIN_BATT_CUSTOM_MAX)
			return usage();
		if (cp < ODIN_CHEM_PROFILE_MIN || cp > ODIN_CHEM_PROFILE_MAX)
			return usage();
		return do_call(ODIN_CMD_BATTERY_CAL, ODIN_FLAGS_DEFAULT,
			       (s32)cm, (s32)cp);
	}

	if (s_eq(argv[1], "wakelock")) {
		if (argc < 3 || !s_to_i(argv[2], &v))
			return usage();
		if (v < ODIN_WAKELOCK_MIN || v > ODIN_WAKELOCK_MAX)
			return usage();
		return do_call(ODIN_CMD_WAKELOCK_CTL, ODIN_FLAGS_DEFAULT, (s32)v, 0);
	}

	if (s_eq(argv[1], "storage-gc")) {
		if (argc < 3 || !s_to_i(argv[2], &v))
			return usage();
		if (v < ODIN_STORAGE_GC_MIN || v > ODIN_STORAGE_GC_MAX)
			return usage();
		return do_call(ODIN_CMD_STORAGE_GC, ODIN_FLAGS_DEFAULT, (s32)v, 0);
	}

	if (s_eq(argv[1], "cal-clear")) {
		long rc = sys4(SYS_unlinkat, AT_FDCWD,
			       (long)ODIN_CAL_FILE, 0, 0);

		/* ENOENT means there is nothing to clear: still success. */
		if (rc < 0 && rc != ERR_ENOENT) {
			o_fail((int)(-rc));
			return 3;
		}
		o_ok();
		return 0;
	}

	if (s_eq(argv[1], "apply-cal")) {
		const char *p = (argc > 2 && argv[2] && argv[2][0]) ?
				argv[2] : ODIN_CAL_FILE;
		int r = cal_apply_file(p);
		if (r == 0) {
			o_ok();
			return 0;
		}
		o_fail(r > 0 ? r : 1);
		return 3;
	}
	if (s_eq(argv[1], "apply-conf")) {
		if (argc >= 3)
			return cmd_apply_conf(argv[2]);
		return cmd_apply_conf("/data/adb/odin_ctrl/config.conf");
	}

	if (s_eq(argv[1], "save-conf")) {
		if (argc < 4)
			return usage();
		return cmd_save_conf(argv[2], argv[3]);
	}

	if (s_eq(argv[1], "set-apex")) {
		if (argc < 3 || !s_to_i(argv[2], &v))
			return usage();
		if (v != 0 && v != 1)
			return usage();
		return cmd_set_apex(v);
	}

	if (s_eq(argv[1], "get-conf")) {
		if (argc < 3)
			return usage();
		return cmd_get_conf(argv[2]);
	}

	if (s_eq(argv[1], "cal-export"))
		return cmd_cal_export();

	if (s_eq(argv[1], "cal-import")) {
		if (argc < 3)
			return usage();
		return cmd_cal_import(argv[2]);
	}

	if (s_eq(argv[1], "--help") || s_eq(argv[1], "-h")) {
		wout("odin_cli: status | set-profile <0|1|2> | set-clamps <0..63> | "
		     "set-charge <bypass 0|1> <limit 60..100> <watt 33|50|67|120> | "
		     "battery-cal <custom 0..2> <chem 0..2> | wakelock <0|1> | "
		     "storage-gc <0..3> | set-ttl <200..3000> | clear-bad | "
		     "set-design <mAh> | set-auto-bypass <0|1> | "
		     "set-apex <0|1> | get-conf <key> | cal-export | "
		     "cal-import <b64> | cal-clear | apply-conf [path] | "
		     "save-conf <key> <val> | apply-cal [path]\n");
		return 0;
	}

	return usage();
}

/* ------------------------------------------------------------------ */
/* Entry point: Linux hands us argc/argv at sp.                        */
/* ------------------------------------------------------------------ */
void _start(void) __attribute__((naked, noreturn));
void _start(void)
{
	__asm__ volatile(
		"mov x0, sp\n"
		"bl  odin_main\n"
		"mov x8, #93\n"
		"svc #0\n"
	);
}
