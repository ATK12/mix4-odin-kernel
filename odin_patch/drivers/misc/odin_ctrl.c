// SPDX-License-Identifier: GPL-2.0-only
/*
 * Project Odin — odin_ctrl private supercall dispatcher (Stage 3 Batch 1)
 *
 * This file implements the kernel half of #01.  It is *not* a device driver:
 * it never registers a char device, misc device, sysfs attribute, proc entry
 * or debugfs node.  The only entry point is msm_reboot_cmd_hook(), which
 * kernel/reboot.c calls AFTER the CAP_SYS_BOOT check has already passed.
 *
 * Locking contract: odin_ctrl_lock protects odin_state.  Every command
 * handler acquires and releases it itself; the dispatcher does not hold it;
 * copy_{from,to}_user() are only ever called in process context, never
 * under a spinlock.
 *
 * Hard rules honoured here:
 *   - No file/attribute is created anywhere under /sys, /proc or /dev.
 *   - Every rejection path (bad magic, bad abi, unauthorised caller, bad
 *     bounds, non-zero reserved, wrong flags) returns -EINVAL/-EFAULT with
 *     ZERO printk output.  There is no pr_* call in this file at all.
 *   - All user-supplied values are validated against hard-coded constants
 *     (see include/linux/odin_ctrl.h) after being range-checked as signed;
 *     no 64->32 bit truncation can reach the state machine.
 *
 * Batch 1 wired up GET_STATUS and the *state machine skeleton* for the
 * mutating commands.  Batch 2A attached the cpufreq / devfreq / kgsl / zram
 * actuators; Batch 2B attached the f2fs GC pacing (#31) and the de-shelled
 * wakelock blocker (#45).  Every actuator reads the state published here
 * through the odin_tune_* atomic accessors; the battery and
 * charge-bypass hooks remain Batch 3 work (#18-#22).
 */

#include <linux/odin_ctrl.h>
#include <linux/odin_tune.h>
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/cred.h>
#include <linux/capability.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/pid_namespace.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/stddef.h>
#include <linux/build_bug.h>
#include <linux/string.h>
#include <linux/power_supply.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/cpufreq.h>
#include <linux/thermal.h>

/*
 * Wire-format lock.  Sizes and every field offset must match the userspace
 * stub in odin_webui_module/src/odin_cli.c bit for bit.  These are
 * BUILD_BUG_ON() statements, so they live inside the entry point below.
 */

/* Charge-bypass valid values. */
#define ODIN_BYPASS_OFF     0U
#define ODIN_BYPASS_ON      1U

/* flags values reused as a per-command selector (see odin_ctrl.h). */
#define ODIN_FLAGS_DEFAULT      0U
#define ODIN_FLAGS_TTL_APPLY    1U

/* ------------------------------------------------------------------ */
/* In-kernel state: published here, acted upon by the Batch 2A/2B hook */
/* sites in cpufreq / devfreq / kgsl / zram / f2fs / wakeup.c.         */
/* ------------------------------------------------------------------ */
static DEFINE_MUTEX(odin_ctrl_lock);
/* Serializes ON/OFF transitions of ODIN_CMD_SET_APEX.  Strict lock order:
 * odin_apex_op_lock -> odin_ctrl_lock (never the reverse); odin_ctrl_lock
 * is always released before calling odin_tune_apex_enter()/leave(). */
static DEFINE_MUTEX(odin_apex_op_lock);

static struct odin_status_resp odin_state = {
	.abi_version      = ODIN_CTRL_ABI_VERSION,
	.profile          = 1,          /* 0=省电 1=均衡(默认) 2=性能 */
	.clamps_mask      = ODIN_CLAMP_DEFAULT,
	.bypass_chg       = ODIN_BYPASS_OFF,
	.charge_limit     = ODIN_CHARGE_LIMIT_MAX,
	.fastchg_watt     = ODIN_FASTCHG_WATT_67,
	.batt_custom_mode = 0,
	.real_fcc_mah     = 0,
	.chem_profile     = 0,
	.dcir_mohm        = 0,
	.f2fs_gc_mode     = 0,
	.min_ttl_ms       = 1000,
	.batt_temp_mc     = 0,
	.wakelock_ctl     = 0,
};

/*
 * Wakelock blocker enable flag.  The authoritative copy lives outside
 * odin_state because the slot is written by ODIN_CMD_WAKELOCK_CTL only;
 * the GET_STATUS handler mirrors it into resp.wakelock_ctl
 * (offset 52).
 *
 * Batch 2B (#45) makes this flag real: odin_cmd_wakelock_ctl() publishes it
 * to odin_tune, whose atomic is read by odin_wl_blocker_should_block() in
 * drivers/base/power/wakeup.c.  When the flag is 1 that matcher suppresses a
 * fixed, audited set of pure-telemetry wakeup sources; it never holds a
 * wakelock reference itself and never touches modem/BT/display/charger
 * sources.
 */
static u32 odin_wakelock_state;

/* Stage C.1: pre-Apex profile/clamps saved by ODIN_CMD_SET_APEX so "off"
 * restores the exact pre-Apex control state. */
static u32 odin_apex_old_profile;
static u32 odin_apex_old_clamps;
static bool odin_apex_old_valid;

/*
 * Stage C charge-control state.  odin_charge_sync_lock serializes plan +
 * restrict_cur/restrict_chg writes so concurrent supercalls and the
 * background worker can never interleave the two sysfs writes.
 */
static DEFINE_MUTEX(odin_charge_sync_lock);
static bool odin_charge_is_stopped;
static bool odin_temp_clamp_latched;
static s32 odin_temp_clamp_limit_mc;
static bool odin_temp_stop_latched;
/* auto-bypass was armed by the learn_done edge, not by the user */
static bool odin_auto_bypass_latched;
/* lock-free mirror of "background charge control has work" */
static atomic_t odin_bg_need_flag = ATOMIC_INIT(1);
/* last CONSTANT_CHARGE_CURRENT target applied by the background worker */
static atomic_t odin_bg_target_valid = ATOMIC_INIT(0);
static atomic_t odin_bg_target_ua = ATOMIC_INIT(0);
/* pre-stop CONSTANT_CHARGE_CURRENT snapshot so leaving bypass/stop restores
 * charging cleanly (qti_battery_charger keeps FCC=0 after restrict_chg=0). */
#define ODIN_CCC_RESTORE_FALLBACK_UA 5850000
static s32 odin_pre_stop_ccc_ua;

#define ODIN_BATTNODE_CUR "/sys/class/qcom-battery/restrict_cur"
#define ODIN_BATTNODE_CHG "/sys/class/qcom-battery/restrict_chg"
#define ODIN_SYSFS_SCONFIG \
	"/sys/class/thermal/thermal_message/sconfig"


/* ------------------------------------------------------------------ */
/* Authorisation: real root in the initial pid namespace with           */
/* CAP_SYS_ADMIN.  Nothing else is trusted.                             */
/* ------------------------------------------------------------------ */
static bool odin_ctrl_authorized(void)
{
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID))
		return false;
	if (!uid_eq(current_euid(), GLOBAL_ROOT_UID))
		return false;
	if (!capable(CAP_SYS_ADMIN))
		return false;
	if (task_active_pid_ns(current) != &init_pid_ns)
		return false;
	return true;
}

/* ------------------------------------------------------------------ */
/* Bounds helpers.  All inputs arrive as __s32, so the signed test below */
/* happens before any cast to unsigned -- a negative value can never be */
/* reinterpreted as a huge in-range number.                             */
/* ------------------------------------------------------------------ */
static bool odin_s32_in(s32 v, s32 lo, s32 hi)
{
	return v >= lo && v <= hi;
}

static bool odin_watt_allowed(s32 w)
{
	return w == ODIN_FASTCHG_WATT_33 || w == ODIN_FASTCHG_WATT_50 ||
	       w == ODIN_FASTCHG_WATT_67 || w == ODIN_FASTCHG_WATT_120;
}

/* Reject any non-zero reserved word. */
static bool odin_reserved_zero(const struct odin_ctrl_req *r)
{
	return (r->reserved[0] | r->reserved[1] |
		r->reserved[2] | r->reserved[3]) == 0U;
}

/* ------------------------------------------------------------------ */
/* Command handlers.                                                   */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Stage C.1 — kernel-side file I/O helpers.                            */
/*                                                                     */
/* The reboot(2) supercall runs in the root caller's process context,  */
/* so filp_open()/kernel_read()/kernel_write() on the existing vendor   */
/* sysfs nodes are safe here (and MUST run synchronously in this        */
/* context, never from a kworker, so SELinux sees the caller domain).   */
/* ------------------------------------------------------------------ */
static int odin_kread(const char *path, char *buf, size_t cap)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;

	if (!cap)
		return -EINVAL;
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return (int)PTR_ERR(f);
	n = kernel_read(f, buf, cap - 1, &pos);
	filp_close(f, NULL);
	if (n < 0)
		return (int)n;
	buf[n] = 0;
	return (int)n;
}

static int odin_kwrite(const char *path, const char *buf, size_t len)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;

	f = filp_open(path, O_WRONLY, 0);
	if (IS_ERR(f))
		return (int)PTR_ERR(f);
	n = kernel_write(f, buf, len, &pos);
	filp_close(f, NULL);
	if (n < 0)
		return (int)n;
	return ((size_t)n == len) ? 0 : -EIO;
}

static bool odin_kread_int(const char *path, s32 *out)
{
	char b[64];
	char *p, *e;
	long v = 0;
	bool neg = false;
	int n;

	n = odin_kread(path, b, sizeof(b));
	if (n < 0)
		return false;
	p = b;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p == '-') {
		neg = true;
		p++;
	} else if (*p == '+') {
		p++;
	}
	e = p;
	while (*e >= '0' && *e <= '9') {
		v = v * 10 + (*e - '0');
		if (v > (neg ? 2147483648L : 2147483647L))
			return false;
		e++;
	}
	if (e == p)
		return false;
	while (*e == ' ' || *e == '\t' || *e == '\n' || *e == '\r')
		e++;
	if (*e)
		return false;
	if (neg)
		v = -v;
	if (out)
		*out = (s32)v;
	return true;
}

static void odin_charge_write(const char *path, const char *val)
{
	(void)odin_kwrite(path, val, strlen(val));
}

static bool odin_restrict_read(s32 *chg, s32 *cur)
{
	if (!odin_kread_int(ODIN_BATTNODE_CHG, chg))
		return false;
	if (!odin_kread_int(ODIN_BATTNODE_CUR, cur))
		return false;
	return true;
}

/*
 * Stage C.1 charge-control planner (TURN 528 K4).
 *
 * Pure decision logic, called under odin_charge_sync_lock.  It never touches
 * the filesystem or sleeps; odin_charge_sync() performs the process-context
 * restrict_cur/restrict_chg writes and odin_charge_bg_apply() mirrors the
 * current clamp through power_supply_set_property() from the kworker.
 *
 * Inputs: user request (limit, bypass, req_watt), live temperature
 * (temp_valid/temp_mc, wired 43 C / wireless 42 C / wireless Si-C 41 C,
 * hard stop 45 C with 2 C hysteresis), live SOC (cap_valid/cap).
 */
struct odin_charge_plan {
	bool apply_fcc;   /* a restriction decision exists                    */
	bool hold;        /* fail-safe: leave restrict_cur/restrict_chg alone */
	bool stop;        /* stop charge: restrict_cur=0 + restrict_chg=1     */
	bool unrestrict;  /* 120 W: no power cap -> restrict_chg=0            */
	bool bypass_on;
	u32 effective_watt;
	s32 restrict_cur_ua;
};

static bool odin_is_wireless_online(void);
static bool odin_is_usb_online(void);
static void odin_charge_bg_flag_update_locked(void);

static void odin_charge_plan_compute(u32 limit, u32 bypass, u32 req_watt,
				     bool temp_valid, s32 temp_mc, bool wls_on,
				     bool cap_valid, s32 cap,
				     u32 custom_mode, u32 chem,
				     struct odin_charge_plan *p)
{
	s32 limit_mc;
	bool over_limit, hot;
	u32 eff_watt = req_watt;

	memset(p, 0, sizeof(*p));

	limit_mc = ODIN_TEMP_MC_LIMIT;
	if (wls_on)
		limit_mc = (custom_mode != 0U && chem != 0U) ? 41000 : 42000;

	over_limit = (!temp_valid || temp_mc >= limit_mc);
	hot = temp_valid && temp_mc >= 45000;

	/* 2 degC recovery hysteresis for the hard 45 degC stop latch */
	if (hot)
		odin_temp_stop_latched = true;
	else if (!temp_valid || temp_mc <= 43000)
		odin_temp_stop_latched = false;

	/* 2 degC recovery hysteresis for the over-limit 33 W clamp latch */
	if (over_limit) {
		odin_temp_clamp_latched = true;
		odin_temp_clamp_limit_mc = limit_mc;
	} else if (odin_temp_clamp_latched &&
		   (!temp_valid ||
		    temp_mc < odin_temp_clamp_limit_mc - 2000 ||
		    temp_mc < limit_mc - 2000)) {
		odin_temp_clamp_latched = false;
	}

	/* K4.1: a TRUE bypass is always honoured (it stops the pack current,
	 * so high temperature must never invert it into 33 W charging). */
	if (bypass == ODIN_BYPASS_ON) {
		p->bypass_on = true;
		p->apply_fcc = true;
		p->stop = true;
		p->effective_watt = req_watt;
		p->restrict_cur_ua = 0;
		return;
	}

	if (odin_temp_stop_latched) {
		p->apply_fcc = true;
		p->stop = true;
		p->effective_watt = req_watt;
		p->restrict_cur_ua = 0;
		return;
	}

	/* Over the temperature ceiling (or invalid NTC): clamp to 33 W. */
	if (odin_temp_clamp_latched && eff_watt > ODIN_FASTCHG_WATT_33)
		eff_watt = ODIN_FASTCHG_WATT_33;

	if (limit < ODIN_CHARGE_LIMIT_MAX) {
		if (!cap_valid) {
			/* fail-safe: never fail-open while charging to a cap */
			if (!odin_temp_clamp_latched &&
			    !odin_temp_stop_latched) {
				p->hold = true;
				return;
			}
		} else if (cap >= 0) {
			if ((u32)cap >= limit) {
				p->apply_fcc = true;
				p->stop = true;
				p->restrict_cur_ua = 0;
				return;
			}
			if ((u32)cap > limit - 3U && (u32)cap < limit &&
			    odin_charge_is_stopped) {
				p->apply_fcc = true;
				p->stop = true;
				p->restrict_cur_ua = 0;
				return;
			}
		}
	}

	/* CV tail taper is computed from the REQUESTED wattage, never stored
	 * back into odin_state.fastchg_watt. */
	if (!over_limit && !odin_temp_clamp_latched && cap_valid &&
	    req_watt > ODIN_FASTCHG_WATT_33 && limit <= 100U) {
		int taper1_soc = min(92, max(55, (int)limit - 5));
		int taper2_soc = min(96, max(58, (int)limit - 2));

		if (cap >= taper2_soc)
			eff_watt = ODIN_FASTCHG_WATT_33;
		else if (cap >= taper1_soc)
			eff_watt = (req_watt > ODIN_FASTCHG_WATT_50) ?
				   ODIN_FASTCHG_WATT_50 : ODIN_FASTCHG_WATT_33;
	}

	p->effective_watt = eff_watt;
	p->apply_fcc = true;
	if (eff_watt > 0U && eff_watt < ODIN_FASTCHG_WATT_120) {
		p->restrict_cur_ua =
			(s32)((u64)eff_watt * 1000000ULL / 8ULL);
	} else {
		p->unrestrict = true;
		p->restrict_cur_ua = 0;
	}
}

/*
 * Stage C.1: migrated verbatim from odin_cli.c charge_reassert().
 * Order is load-bearing: enabling restrict_chg pushes the cached current
 * immediately, so a stop must write restrict_cur="0" BEFORE restrict_chg="1".
 * Runs ONLY in process context (reboot(2) supercall), never in a kworker.
 */
static s32 odin_psy_ccc_read(void)
{
	struct power_supply *psy;
	union power_supply_propval v;
	s32 cur = -1;

	psy = power_supply_get_by_name("battery");
	if (!psy)
		return -1;
	if (!power_supply_get_property(psy,
			POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT, &v))
		cur = (s32)v.intval;
	power_supply_put(psy);
	return cur;
}

static void odin_psy_ccc_write(s32 ua)
{
	struct power_supply *psy;
	union power_supply_propval cv;

	if (ua < 0)
		ua = 0;
	psy = power_supply_get_by_name("battery");
	if (!psy)
		return;
	cv.intval = ua;
	(void)power_supply_set_property(psy,
		POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT, &cv);
	power_supply_put(psy);
}

static void odin_charge_sync(u32 limit, u32 bypass, u32 req_watt,
			     bool temp_valid, s32 temp_mc, bool wls_on,
			     bool cap_valid, s32 cap)
{
	struct odin_charge_plan p;
	char b[24];
	u32 custom_mode = 0, chem = 0, fcc = 0;
	bool was_stopped;
	s32 cur_ccc;

	odin_tune_read_batt_telemetry(&custom_mode, &chem, &fcc);

	mutex_lock(&odin_charge_sync_lock);
	odin_charge_plan_compute(limit, bypass, req_watt, temp_valid, temp_mc,
				 wls_on, cap_valid, cap, custom_mode, chem,
				 &p);
	if (p.hold || !p.apply_fcc) {
		mutex_unlock(&odin_charge_sync_lock);
		return;
	}
	was_stopped = odin_charge_is_stopped;
	cur_ccc = odin_psy_ccc_read();
	if (p.stop) {
		if (!was_stopped && cur_ccc > 0)
			odin_pre_stop_ccc_ua = cur_ccc;
		odin_charge_write(ODIN_BATTNODE_CUR, "0");
		odin_charge_write(ODIN_BATTNODE_CHG, "1");
		odin_charge_is_stopped = true;
		atomic_set(&odin_bg_target_ua, 0);
		atomic_set(&odin_bg_target_valid, 1);
	} else if (p.unrestrict) {
		odin_charge_write(ODIN_BATTNODE_CHG, "0");
		atomic_set(&odin_bg_target_valid, 0);
		if (was_stopped || cur_ccc == 0) {
			s32 restore = odin_pre_stop_ccc_ua > 0 ?
				      odin_pre_stop_ccc_ua :
				      ODIN_CCC_RESTORE_FALLBACK_UA;

			odin_psy_ccc_write(restore);
			odin_pre_stop_ccc_ua = 0;
		}
		odin_charge_is_stopped = false;
	} else {
		int wret;
		s32 rb_cur = -1;

		snprintf(b, sizeof(b), "%d", p.restrict_cur_ua);
		wret = odin_kwrite(ODIN_BATTNODE_CUR, b, strlen(b));
		if (wret == 0 && odin_kread_int(ODIN_BATTNODE_CUR, &rb_cur) &&
		    rb_cur == p.restrict_cur_ua) {
			odin_charge_write(ODIN_BATTNODE_CHG, "1");
		} else {
			/* Vendor restrict_cur_store() rejects values exceeding
			 * the charger's cached max (e.g. SDP/18W/thermal cap).
			 * Never leave restrict_chg=1 latched on a stale
			 * restrict_cur=0 (0 mA stall on bypass/cap resume). */
			odin_charge_write(ODIN_BATTNODE_CHG, "0");
		}
		atomic_set(&odin_bg_target_ua, (int)p.restrict_cur_ua);
		atomic_set(&odin_bg_target_valid, 1);
		if (was_stopped || cur_ccc == 0) {
			odin_psy_ccc_write(p.restrict_cur_ua);
			odin_pre_stop_ccc_ua = 0;
		}
		odin_charge_is_stopped = false;
	}
	mutex_unlock(&odin_charge_sync_lock);
}

bool odin_charge_bg_need(void)
{
	return atomic_read(&odin_bg_need_flag) != 0;
}

bool odin_charge_bg_target_ua(s32 *ua)
{
	if (!atomic_read(&odin_bg_target_valid))
		return false;
	if (ua)
		*ua = (s32)atomic_read(&odin_bg_target_ua);
	return true;
}

static void odin_charge_bg_flag_update_locked(void)
{
	bool need = odin_state.charge_limit < ODIN_CHARGE_LIMIT_MAX ||
		    odin_state.bypass_chg == ODIN_BYPASS_ON ||
		    odin_state.fastchg_watt < ODIN_FASTCHG_WATT_120 ||
		    odin_tune_auto_bypass() != 0U;

	atomic_set(&odin_bg_need_flag, need ? 1 : 0);
}

/*
 * K4.5 background enforcement from odin_tune.c's kworker.
 * ZERO filp_open()/kernel_write() here: only the native power_supply
 * property path is used.  Forensics on qti_battery_charger_main_k8.ko show
 * POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT (prop 29) accepts any raw uA
 * value (negative clamped to 0, 0 stops the pack current) and forwards it
 * through pmic_glink, so it is used only as a background mirror of the
 * current clamp; restrict_cur/restrict_chg remain process-context only.
 */
void odin_charge_bg_apply(void)
{
	struct odin_charge_plan p;
	struct power_supply *psy;
	union power_supply_propval v;
	u32 limit, bypass, req_watt;
	u32 custom_mode = 0, chem = 0, fcc = 0;
	bool temp_valid, wls_on = false, cap_valid = false;
	s32 temp_mc, cap = -1;

	mutex_lock(&odin_charge_sync_lock);

	mutex_lock(&odin_ctrl_lock);
	limit = odin_state.charge_limit;
	bypass = odin_state.bypass_chg;
	req_watt = odin_state.fastchg_watt;
	odin_tune_read_batt_telemetry(&custom_mode, &chem, &fcc);
	mutex_unlock(&odin_ctrl_lock);

	temp_valid = odin_tune_batt_temp_valid();
	temp_mc = odin_tune_batt_temp_mc();
	wls_on = odin_is_wireless_online();

	psy = power_supply_get_by_name("battery");
	if (psy) {
		if (!power_supply_get_property(psy,
				POWER_SUPPLY_PROP_CAPACITY, &v) &&
		    v.intval >= 0 && v.intval <= 100) {
			cap = (s32)v.intval;
			cap_valid = true;
		}
		power_supply_put(psy);
	}

	odin_charge_plan_compute(limit, bypass, req_watt, temp_valid, temp_mc,
				 wls_on, cap_valid, cap, custom_mode, chem,
				 &p);

	if (p.apply_fcc && !p.hold) {
		bool was_stopped = odin_charge_is_stopped;
		s32 cur_ccc = odin_psy_ccc_read();

		if (p.stop) {
			if (!was_stopped && cur_ccc > 0)
				odin_pre_stop_ccc_ua = cur_ccc;
			atomic_set(&odin_bg_target_ua, 0);
			atomic_set(&odin_bg_target_valid, 1);
			odin_psy_ccc_write(0);
			odin_charge_is_stopped = true;
		} else if (p.unrestrict) {
			atomic_set(&odin_bg_target_valid, 0);
			if (was_stopped || cur_ccc == 0) {
				s32 restore = odin_pre_stop_ccc_ua > 0 ?
					      odin_pre_stop_ccc_ua :
					      ODIN_CCC_RESTORE_FALLBACK_UA;

				odin_psy_ccc_write(restore);
				odin_pre_stop_ccc_ua = 0;
			}
			odin_charge_is_stopped = false;
		} else {
			atomic_set(&odin_bg_target_ua, (int)p.restrict_cur_ua);
			atomic_set(&odin_bg_target_valid, 1);
			odin_psy_ccc_write(p.restrict_cur_ua);
			if (was_stopped || cur_ccc == 0)
				odin_pre_stop_ccc_ua = 0;
			odin_charge_is_stopped = false;
		}
	}

	mutex_unlock(&odin_charge_sync_lock);
}

/* ------------------------------------------------------------------ */
/* #18/#20/#21/#22 + Stage C.1: one battery probe that feeds the same  */
/* tuner sampling edges as the power_supply battery read path.         */
/* ------------------------------------------------------------------ */
struct odin_batt_live {
	s32 temp_mc;
	bool temp_valid;
	u32 uv;
	bool uv_valid;
	s32 ua;
	bool ua_valid;
	u32 raw_cap;
	bool raw_cap_valid;
	u32 cap;
	bool cap_valid;
};

static void odin_read_live_batt(struct odin_batt_live *o)
{
	struct power_supply *psy;
	union power_supply_propval v;
	s64 counter = 0;
	bool counter_valid = false;
	bool is_full = false;
	bool charging = false;

	memset(o, 0, sizeof(*o));
	o->temp_mc = ODIN_BATT_TEMP_INVALID;
	psy = power_supply_get_by_name("battery");
	if (!psy) {
		odin_tune_notify_batt_temp_invalid();
		return;
	}

	if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_TEMP, &v) &&
	    v.intval >= -400 && v.intval <= 1200) {
		o->temp_mc = (s32)v.intval * 100;
		o->temp_valid = true;
		odin_tune_notify_batt_temp_mc(o->temp_mc);
	} else {
		odin_tune_notify_batt_temp_invalid();
	}

	if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &v) &&
	    v.intval > 0) {
		o->uv = (u32)v.intval;
		o->uv_valid = true;
	}
	if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_NOW, &v)) {
		o->ua = (s32)v.intval;
		o->ua_valid = true;
	}
	if (o->uv_valid && o->ua_valid)
		odin_tune_notify_batt_vi(o->uv, o->ua);

	if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_STATUS, &v)) {
		is_full = (v.intval == POWER_SUPPLY_STATUS_FULL);
		charging = (v.intval == POWER_SUPPLY_STATUS_CHARGING) ||
			   is_full;
		odin_tune_notify_batt_full(is_full ||
			v.intval == POWER_SUPPLY_STATUS_NOT_CHARGING);
		odin_tune_chg_status(v.intval ==
				     POWER_SUPPLY_STATUS_CHARGING);
	}

	if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_CHARGE_COUNTER,
				       &v) && v.intval >= 0) {
		counter = (s64)v.intval;
		counter_valid = true;
	}

	if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_CAPACITY, &v) &&
	    v.intval >= 0 && v.intval <= 100) {
		o->raw_cap = (u32)v.intval;
		o->raw_cap_valid = true;
	}

	if (o->raw_cap_valid && odin_tune_batt_hooks_active()) {
		bool learn_full = is_full;

		/* K1: the physical trend endpoint is ONLY meaningful while
		 * learning (mode 2); in normal mode 1 it must never rewrite
		 * the remap's is_full flag. */
		if (odin_tune_fcc_is_learning() && odin_tune_trend_full())
			learn_full = true;
		odin_tune_fcc_sample(counter, counter_valid, charging,
				     learn_full, o->raw_cap);
	}

	/* K5.4: only claim a valid remapped capacity when the raw reading
	 * exists or an unclamped coulomb counter is usable -- never report a
	 * fake 0 % from a failed read. */
	if (o->raw_cap_valid ||
	    (counter_valid && !odin_tune_counter_clamped())) {
		o->cap = odin_tune_remap_capacity(counter, counter_valid,
						  o->raw_cap, o->uv, is_full);
		o->cap_valid = true;
	}
	power_supply_put(psy);
}

/* W3-3 (#64): wireless-charging presence via the "wireless" power_supply. */
static bool odin_is_wireless_online(void)
{
	struct power_supply *psy;
	union power_supply_propval val;
	int ret;

	psy = power_supply_get_by_name("wireless");
	if (!psy)
		return false;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val);
	power_supply_put(psy);
	return (ret == 0 && val.intval > 0);
}

static bool odin_is_usb_online(void)
{
	struct power_supply *psy;
	union power_supply_propval val;
	int ret;

	psy = power_supply_get_by_name("usb");
	if (!psy)
		return false;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val);
	power_supply_put(psy);
	return (ret == 0 && val.intval > 0);
}

/* K4.6: clear the auto-triggered bypass latch only on a real unplug
 * (both usb and wireless offline); a manual bypass session stays untouched. */
static void odin_auto_bypass_unplug_locked(bool unplugged)
{
	if (unplugged && odin_auto_bypass_latched) {
		odin_auto_bypass_latched = false;
		if (odin_state.bypass_chg == ODIN_BYPASS_ON)
			odin_state.bypass_chg = ODIN_BYPASS_OFF;
		odin_charge_bg_flag_update_locked();
	}
}

/* 0x01 — read-only.  flags/arg0/arg1 must be 0; user_buf must be a full
 * sized response buffer. */
static long odin_cmd_get_status(const struct odin_ctrl_req *req)
{
	struct odin_status_resp snap;
	void __user *dst;
	struct odin_batt_live bl;
	u32 sync_limit, sync_bypass, sync_watt;
	s32 sync_cap;
	bool wls_on, unplugged;

	if (req->flags != ODIN_FLAGS_DEFAULT)
		return -EINVAL;
	if (req->arg0 != 0 || req->arg1 != 0)
		return -EINVAL;
	if (req->user_buf == 0ULL)
		return -EINVAL;
	if (req->buf_len != (u32)sizeof(struct odin_status_resp))
		return -EINVAL;

	dst = (void __user *)(uintptr_t)req->user_buf;
	if (!access_ok(dst, sizeof(struct odin_status_resp)))
		return -EINVAL;

	/* Resolve the cached cpu cgroup IDs once, outside odin_ctrl_lock. */
	if (!odin_tune_cgroups_ready())
		odin_tune_resolve_cgroups();

	/* Probe live battery outside odin_ctrl_lock so we never hold our
	 * mutex across a vendor power_supply get_property() call. */
	odin_read_live_batt(&bl);
	wls_on = odin_is_wireless_online();
	unplugged = !odin_is_usb_online() && !wls_on;

	mutex_lock(&odin_ctrl_lock);
	odin_auto_bypass_unplug_locked(unplugged);
	snap = odin_state;
	snap.wakelock_ctl = odin_wakelock_state ? 1U : 0U;

	/* Batch 3 (#18 #20 #21 #22): same contract as the GET_STATUS handler --
	 * one telemetry read, inside the lock, so GET_STATUS can never return a
	 * mode that disagrees with the chemistry or capacity beside it. */
	odin_tune_read_batt_telemetry(&snap.batt_custom_mode,
				      &snap.chem_profile,
				      &snap.real_fcc_mah);
	snap.batt_temp_mc = bl.temp_valid ? bl.temp_mc : odin_tune_batt_temp_mc();
	snap.dcir_mohm    = odin_tune_dcir_mohm();
	snap.reserved[0]  = odin_tune_design_mah();
	snap.reserved[1]  = odin_tune_auto_bypass();
	snap.reserved[2]  = odin_tune_take_learn_done();

	/* Stage C.1: auto-bypass on the just-learned edge is decided here,
	 * atomically with the status snapshot.  Mark it as an auto latch so a
	 * real unplug can clear it; manual ON remains session-only. */
	if (snap.reserved[2] && snap.reserved[1]) {
		odin_state.bypass_chg = ODIN_BYPASS_ON;
		odin_auto_bypass_latched = true;
		snap.bypass_chg = ODIN_BYPASS_ON;
	}
	snap.bypass_chg = odin_state.bypass_chg;
	odin_charge_bg_flag_update_locked();
	sync_limit  = odin_state.charge_limit;
	sync_bypass = odin_state.bypass_chg;
	sync_watt   = odin_state.fastchg_watt;
	mutex_unlock(&odin_ctrl_lock);

	/* Re-assert the charger decision on every status read, exactly like the
	 * old userspace charge_reassert() did (survives replug / PD reneg). */
	sync_cap = bl.cap_valid ? (s32)bl.cap : -1;
	odin_charge_sync(sync_limit, sync_bypass, sync_watt, bl.temp_valid,
			 bl.temp_valid ? bl.temp_mc : 0, wls_on, bl.cap_valid,
			 sync_cap);

	snap.abi_version = ODIN_CTRL_ABI_VERSION;
	if (copy_to_user(dst, &snap, sizeof(snap)))
		return -EFAULT;
	return 0;
}

/* 0x02 — profile 0..2 */
static long odin_cmd_set_profile(const struct odin_ctrl_req *req)
{
	u32 profile;

	if (req->flags != ODIN_FLAGS_DEFAULT)
		return -EINVAL;
	if (req->arg1 != 0 || req->user_buf != 0ULL || req->buf_len != 0)
		return -EINVAL;
	if (!odin_s32_in(req->arg0, ODIN_PROFILE_MIN, ODIN_PROFILE_MAX))
		return -EINVAL;

	profile = (u32)req->arg0;

	/* Event-driven actuation (#13): publish the new pair and queue one work
	 * item.  The work item refreshes the cpufreq policies (one per cluster);
	 * bwmon and kgsl do NOT get called from it -- they read the packed
	 * odin_pub_state on their own next evaluation, so a profile switch
	 * reaches them without any extra wakeup.
	 *
	 * The notify happens INSIDE the lock, next to the state mutation.  That
	 * makes "what odin_state says" and "what odin_tune publishes" one single
	 * atomic-looking transition: two concurrent supercalls can no longer
	 * interleave into a pair where the published profile belongs to call A
	 * and the published clamps to call B.  odin_tune_notify_profile() is
	 * non-blocking (one atomic_set + schedule_work), so holding the mutex
	 * across it cannot stall a waiter on a workqueue. */
	mutex_lock(&odin_ctrl_lock);
	odin_state.profile = profile;
	odin_tune_notify_profile(odin_state.profile, odin_state.clamps_mask);
	mutex_unlock(&odin_ctrl_lock);

	return 0;
}

/* 0x03 — clamps mask, user bits 0..5 only (BIT(6) is Apex-owned) */
static long odin_cmd_set_clamps(const struct odin_ctrl_req *req)
{
	if (req->flags != ODIN_FLAGS_DEFAULT)
		return -EINVAL;
	if (req->arg1 != 0 || req->user_buf != 0ULL || req->buf_len != 0)
		return -EINVAL;
	if (req->arg0 < 0)
		return -EINVAL;
	/* ODIN_CLAMP_BENCH_APEX (BIT(6)) is reserved: only ODIN_CMD_SET_APEX
	 * may set or clear it.  Any attempt to pass it here is rejected. */
	if ((u32)req->arg0 & ~ODIN_CLAMP_USER_MASK)
		return -EINVAL;

	/* Clamp changes are live too: clearing ODIN_CLAMP_PERFD_MINFREQ must
	 * release the cpufreq floor immediately, and setting it must re-apply
	 * without waiting for a poll.  Same lock-held publish as set_profile(). */
	mutex_lock(&odin_ctrl_lock);
	odin_state.clamps_mask =
		(odin_state.clamps_mask & ODIN_CLAMP_BENCH_APEX) |
		((u32)req->arg0 & ODIN_CLAMP_USER_MASK);
	odin_tune_notify_profile(odin_state.profile, odin_state.clamps_mask);
	mutex_unlock(&odin_ctrl_lock);

	return 0;
}

/* 0x04 — flags = bypass, arg0 = limit, arg1 = watt */
static long odin_cmd_set_charge_ctl(const struct odin_ctrl_req *req)
{
	u32 bypass;
	struct odin_batt_live bl;
	bool temp_ok, cap_ok, wls_on, unplugged;
	s32 temp_mc, sync_cap;
	u32 sync_limit, sync_bypass, sync_watt;

	if (req->user_buf != 0ULL || req->buf_len != 0)
		return -EINVAL;
	/* flags is an unsigned word: compare it directly against the two legal
	 * bypass values.  Any value above ODIN_BYPASS_ON is rejected without a
	 * cast, so no signed/unsigned reinterpretation can slip through. */
	if (req->flags > ODIN_BYPASS_ON)
		return -EINVAL;
	bypass = req->flags;
	if (!odin_s32_in(req->arg0, ODIN_CHARGE_LIMIT_MIN,
			 ODIN_CHARGE_LIMIT_MAX))
		return -EINVAL;
	if (!odin_watt_allowed(req->arg1))
		return -EINVAL;

	/*
	 * K4: temperature is no longer a reason to reject a request.  The
	 * dynamic policy runs inside odin_charge_sync():
	 *   - bypass == ODIN_BYPASS_ON is ALWAYS honoured (never inverted to
	 *     33 W charging, never -EINVAL);
	 *   - non-bypass over the ceiling is dynamically clamped to 33 W;
	 *   - >= 45 C stops charging (restrict_cur=0, restrict_chg=1) with
	 *     2 C recovery hysteresis.
	 * odin_state.fastchg_watt always stores the USER-REQUESTED wattage.
	 */
	odin_read_live_batt(&bl);
	temp_ok = bl.temp_valid;
	temp_mc = temp_ok ? bl.temp_mc : 0;
	cap_ok = bl.cap_valid;
	wls_on = odin_is_wireless_online();
	unplugged = !odin_is_usb_online() && !wls_on;

	mutex_lock(&odin_ctrl_lock);
	odin_auto_bypass_unplug_locked(unplugged);
	odin_state.bypass_chg = bypass;
	/* An explicit SET_CHARGE_CTL supersedes any pending auto-bypass
	 * latch, whether it turns bypass on (manual session bypass) or off. */
	odin_auto_bypass_latched = false;
	odin_state.charge_limit = (__u32)req->arg0;
	odin_state.fastchg_watt = (__u32)req->arg1;
	odin_state.batt_temp_mc = temp_ok ? temp_mc : 0;
	odin_charge_bg_flag_update_locked();
	sync_limit  = odin_state.charge_limit;
	sync_bypass = odin_state.bypass_chg;
	sync_watt   = odin_state.fastchg_watt;
	mutex_unlock(&odin_ctrl_lock);

	/* Stage C.1: push the decision to the charger synchronously in the
	 * root caller's context (restrict_cur first, then restrict_chg). */
	sync_cap = cap_ok ? (s32)bl.cap : -1;
	odin_charge_sync(sync_limit, sync_bypass, sync_watt, temp_ok, temp_mc,
			 wls_on, cap_ok, sync_cap);
	return 0;
}

/* 0x05 — arg0 = batt_custom_mode 0..2, arg1 = chem_profile 0..2 */
static long odin_cmd_battery_cal(const struct odin_ctrl_req *req)
{
	if (req->flags != ODIN_FLAGS_DEFAULT)
		return -EINVAL;
	if (req->user_buf != 0ULL || req->buf_len != 0)
		return -EINVAL;
	if (!odin_s32_in(req->arg0, ODIN_BATT_CUSTOM_MIN, ODIN_BATT_CUSTOM_MAX))
		return -EINVAL;
	if (!odin_s32_in(req->arg1, ODIN_CHEM_PROFILE_MIN, ODIN_CHEM_PROFILE_MAX))
		return -EINVAL;

	/*
	 * #20 — three modes, dispatched straight onto the tuner's state machine:
	 *
	 *   arg0 = 0  off       -> fcc_reset()    drop cycle, forget fcc, mode 0
	 *   arg0 = 1  active    -> fcc_activate() stop learning, keep fcc, mode 1
	 *   arg0 = 2  learn     -> fcc_begin()    arm a cycle, mode 2
	 *
	 * Contract:
	 *   . fcc_begin() is IDEMPOTENT: calling arg0=2 again while a cycle is
	 *     already running keeps the charge data already collected, so a
	 *     userspace retry can never wipe a measurement in progress.
	 *   . The cycle commits ITSELF when the driver reports is_full -- there
	 *     is no separate "commit" call.  Callers poll ODIN_CMD_GET_STATUS:
	 *     when batt_custom_mode flips from 2 to 1 the value in real_fcc_mah
	 *     is the measured capacity; a flip to 0 with real_fcc_mah == 0 means
	 *     the cycle was rejected as implausible.
	 *   . This call never blocks on a charge.  It arms and returns 0.
	 *
	 * Every odin_tune_fcc_* call and every read/write of odin_state happens
	 * under odin_ctrl_lock: battery_cal is the only writer of
	 * batt_custom_mode, and touching it outside the lock races a concurrent
	 * BATTERY_CAL from another caller.  The fcc_* helpers take their own
	 * spinlock internally and never sleep, so holding this mutex across them
	 * is safe.
	 */
	mutex_lock(&odin_ctrl_lock);

	switch ((u32)req->arg0) {
	case 0:
		odin_tune_fcc_reset((__u32)req->arg1);
		break;
	case 1:
		odin_tune_fcc_activate((__u32)req->arg1);
		break;
	case 2:
	default:
		odin_tune_fcc_begin((__u32)req->arg1);
		break;
	}

	/* Mirror the authoritative (mode, chem, fcc) triple back into odin_state
	 * so the wire response can never disagree with the tuner. */
	odin_tune_read_batt_telemetry(&odin_state.batt_custom_mode,
				      &odin_state.chem_profile,
				      &odin_state.real_fcc_mah);
	odin_charge_bg_flag_update_locked();
	mutex_unlock(&odin_ctrl_lock);
	/* A new learning cycle may start the background sampler if charging. */
	odin_tune_chg_kick();
	return 0;
}

/* 0x06 — wakelock_ctl: arg0 = 0 (off) / 1 (filter telemetry sources) */
static long odin_cmd_wakelock_ctl(const struct odin_ctrl_req *req)
{
	u32 active;

	if (req->flags != ODIN_FLAGS_DEFAULT)
		return -EINVAL;
	if (req->arg1 != 0 || req->user_buf != 0ULL || req->buf_len != 0)
		return -EINVAL;
	if (!odin_s32_in(req->arg0, ODIN_WAKELOCK_MIN, ODIN_WAKELOCK_MAX))
		return -EINVAL;

	active = (u32)req->arg0;

	/* Batch 2B (#45): this now arms the de-shelled wakelock blocker that
	 * lives in drivers/base/power/wakeup.c.  The state is published while
	 * holding odin_ctrl_lock, next to the odin_state mutation, for the same
	 * reason as set_profile(): the wire response and the blocker must never
	 * disagree about which mode is in force.
	 *
	 * odin_tune_notify_wakelock() is a single atomic_set -- it does not
	 * schedule work, so it cannot stall a waiter, and it deliberately does
	 * NOT trigger a cpufreq policy walk. */
	mutex_lock(&odin_ctrl_lock);
	odin_wakelock_state = active;
	odin_tune_notify_wakelock(active);
	mutex_unlock(&odin_ctrl_lock);
	return 0;
}

/* 0x07 — storage gc pacing 0..3 (0 = stock, 3 = laziest) */
static long odin_cmd_storage_gc(const struct odin_ctrl_req *req)
{
	u32 mode;

	if (req->flags != ODIN_FLAGS_DEFAULT)
		return -EINVAL;
	if (req->arg1 != 0 || req->user_buf != 0ULL || req->buf_len != 0)
		return -EINVAL;
	if (!odin_s32_in(req->arg0, ODIN_STORAGE_GC_MIN, ODIN_STORAGE_GC_MAX))
		return -EINVAL;

	mode = (u32)req->arg0;

	/* Batch 2B (#31): publish the f2fs background-GC pacing level while
	 * holding the lock, next to the odin_state mutation, so GET_STATUS and
	 * the f2fs kthread can never disagree about which mode is in force.
	 *
	 * odin_tune_notify_f2fs_gc() is a single atomic_set: it does not
	 * schedule work and does not touch cpufreq.  The f2fs kthread reads the
	 * new level on its next GC cycle, so no polling is introduced. */
	mutex_lock(&odin_ctrl_lock);
	odin_state.f2fs_gc_mode = mode;
	odin_tune_notify_f2fs_gc(mode);
	mutex_unlock(&odin_ctrl_lock);
	return 0;
}

/* 0x08 — flags == 1, arg0 = min_ttl_ms 200..3000 */
/* 0x09 — battery tuning parameters (never hardcoded in the driver).
 *   flags = key: 0 = nominal equivalent design capacity (mAh, 0 disables),
 *                1 = auto bypass enable (0/1)
 */
static long odin_cmd_batt_cfg(const struct odin_ctrl_req *req)
{
	if (req->user_buf != 0ULL || req->buf_len != 0)
		return -EINVAL;

	switch (req->flags) {
	case 0:
		/* design_mah: 0 disables; otherwise must be a plausible FCC
		 * so the u32 mAh*1000 multiplication can never wrap negative. */
		if (req->arg0 != 0 &&
		    (req->arg0 < ODIN_FCC_MIN_MAH ||
		     req->arg0 > ODIN_FCC_MAX_MAH))
			return -EINVAL;
		odin_tune_set_design_mah((u32)req->arg0);
		return 0;
	case 1:
		if (req->arg0 != 0 && req->arg0 != 1)
			return -EINVAL;
		mutex_lock(&odin_ctrl_lock);
		odin_tune_set_auto_bypass((u32)req->arg0);
		odin_charge_bg_flag_update_locked();
		mutex_unlock(&odin_ctrl_lock);
		return 0;
	case 2: /* restore persisted calibration: arg0 = chem, arg1 = fcc mAh */
		if (req->arg0 < 0 || req->arg0 > 2 ||
		    req->arg1 < ODIN_FCC_MIN_MAH ||
		    req->arg1 > ODIN_FCC_MAX_MAH)
			return -EINVAL;
		odin_tune_restore_cal((u32)req->arg0, (u32)req->arg1);
		return 0;
	default:
		return -EINVAL;
	}
}

static long odin_cmd_ext_experimental(const struct odin_ctrl_req *req)
{
	if (req->flags != ODIN_FLAGS_TTL_APPLY)
		return -EINVAL;
	if (req->arg1 != 0 || req->user_buf != 0ULL || req->buf_len != 0)
		return -EINVAL;
	if (!odin_s32_in(req->arg0, ODIN_MIN_TTL_MS_MIN, ODIN_MIN_TTL_MS_MAX))
		return -EINVAL;

	mutex_lock(&odin_ctrl_lock);
	odin_state.min_ttl_ms = (__u32)req->arg0;
	mutex_unlock(&odin_ctrl_lock);
	return 0;
}

/* Stage C.1: max valid temperature among the three userspace CPU thermal
 * zones (milli-degC).  thermal_zone_get_zone_by_name() returns either a
 * valid pointer or an ERR_PTR; it takes no reference. */
static bool odin_read_tz_cpu_mc(s32 *out)
{
	static const char * const names[] = {
		"cpu-1-7-usr", "cpu-1-4-usr", "cpu-1-0-usr"
	};
	s32 best = 0;
	bool ok = false;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		struct thermal_zone_device *tz;
		int temp = 0;

		tz = thermal_zone_get_zone_by_name(names[i]);
		if (IS_ERR_OR_NULL(tz))
			continue;
		if (thermal_zone_get_temp(tz, &temp))
			continue;
		if (temp < -40000 || temp > 150000)
			continue;
		if (!ok || temp > best) {
			best = temp;
			ok = true;
		}
	}
	if (ok)
		*out = best;
	return ok;
}

/* 0x0A — one atomic telemetry + full state snapshot. */
static long odin_cmd_get_telemetry(const struct odin_ctrl_req *req)
{
	struct odin_telem_resp t;
	struct odin_batt_live bl;
	void __user *dst;
	s32 tz_cpu = 0;
	bool tz_cpu_ok;
	s32 restr_chg = 0, restr_cur = 0, sconfig = 0;
	bool restr_ok, sconfig_ok;
	u32 sync_limit, sync_bypass, sync_watt;
	s32 sync_cap;
	bool wls_on, unplugged;
	u32 cpu0, cpu4, cpu7, gpu_hz;
	u32 life_a = 0, life_b = 0, eol = 0;
	bool ufs_ok;
	char zram[16];
	bool zram_ok;
	u32 valid = 0;

	if (req->flags != ODIN_FLAGS_DEFAULT)
		return -EINVAL;
	if (req->arg0 != 0 || req->arg1 != 0)
		return -EINVAL;
	if (req->user_buf == 0ULL)
		return -EINVAL;
	if (req->buf_len != (u32)sizeof(struct odin_telem_resp))
		return -EINVAL;
	dst = (void __user *)(uintptr_t)req->user_buf;
	if (!access_ok(dst, sizeof(struct odin_telem_resp)))
		return -EINVAL;

	/* Resolve the cached cpu cgroup IDs once, outside odin_ctrl_lock. */
	if (!odin_tune_cgroups_ready())
		odin_tune_resolve_cgroups();

	/* Everything that may sleep / take vendor locks runs outside
	 * odin_ctrl_lock, in the reboot(2) caller's process context. */
	odin_read_live_batt(&bl);
	tz_cpu_ok = odin_read_tz_cpu_mc(&tz_cpu);
	cpu0 = cpufreq_quick_get(0);
	cpu4 = cpufreq_quick_get(4);
	cpu7 = cpufreq_quick_get(7);
	gpu_hz = odin_tune_gpu_hz();
	ufs_ok = odin_tune_ufs_health(&life_a, &life_b, &eol);
	memset(zram, 0, sizeof(zram));
	zram_ok = odin_tune_zram_algo(zram);
	sconfig_ok = odin_kread_int(ODIN_SYSFS_SCONFIG, &sconfig);
	wls_on = odin_is_wireless_online();
	unplugged = !odin_is_usb_online() && !wls_on;

	/*
	 * Stage C UX: apply the charge decision BEFORE odin_restrict_read()
	 * so the telemetry block never returns restrict_cur/restrict_chg
	 * from the previous decision (read-order lag).  Lock order:
	 * odin_charge_sync_lock is taken OUTSIDE odin_ctrl_lock.
	 */
	mutex_lock(&odin_ctrl_lock);
	odin_auto_bypass_unplug_locked(unplugged);
	sync_limit  = odin_state.charge_limit;
	sync_bypass = odin_state.bypass_chg;
	sync_watt   = odin_state.fastchg_watt;
	mutex_unlock(&odin_ctrl_lock);

	sync_cap = bl.cap_valid ? (s32)bl.cap : -1;
	odin_charge_sync(sync_limit, sync_bypass, sync_watt, bl.temp_valid,
			 bl.temp_valid ? bl.temp_mc : 0, wls_on, bl.cap_valid,
			 sync_cap);

	restr_ok = odin_restrict_read(&restr_chg, &restr_cur);

	memset(&t, 0, sizeof(t));

	mutex_lock(&odin_ctrl_lock);
	odin_auto_bypass_unplug_locked(unplugged);
	t.abi_version = ODIN_CTRL_ABI_VERSION;
	t.profile = odin_state.profile;
	t.clamps_mask = odin_state.clamps_mask;
	t.bypass_chg = odin_state.bypass_chg;
	t.charge_limit = odin_state.charge_limit;
	t.fastchg_watt = odin_state.fastchg_watt;
	t.f2fs_gc_mode = odin_state.f2fs_gc_mode;
	t.min_ttl_ms = odin_state.min_ttl_ms;
	t.wakelock_ctl = odin_wakelock_state ? 1U : 0U;

	odin_tune_read_batt_telemetry(&t.batt_custom_mode,
				      &t.chem_profile,
				      &t.real_fcc_mah);
	t.dcir_mohm = odin_tune_dcir_mohm();
	t.batt_temp_mc = bl.temp_valid ? bl.temp_mc : odin_tune_batt_temp_mc();
	t.design_mah = odin_tune_design_mah();
	t.auto_bypass = odin_tune_auto_bypass();
	/* K5.8: non-destructive calibration view.  Both GET_STATUS and
	 * GET_TELEMETRY observe the same cal_ready + (chem, real_fcc_mah)
	 * without stealing a one-shot flag; only GET_STATUS consumes the
	 * learn_done edge for auto-bypass. */
	t.learn_done = (t.batt_custom_mode == 1U &&
			t.real_fcc_mah >= ODIN_FCC_MIN_MAH &&
			t.real_fcc_mah <= ODIN_FCC_MAX_MAH) ? 1U : 0U;
	t.cal_ready = t.learn_done;
	t.apex_active = (odin_state.clamps_mask & ODIN_CLAMP_BENCH_APEX) ?
			1U : 0U;
	odin_charge_bg_flag_update_locked();
	sync_limit  = t.charge_limit;
	sync_bypass = t.bypass_chg;
	sync_watt   = t.fastchg_watt;
	mutex_unlock(&odin_ctrl_lock);

	if (tz_cpu_ok) {
		t.tz_cpu_mc = tz_cpu;
		valid |= ODIN_TELEM_V_TZ_CPU;
	}
	if (bl.temp_valid) {
		t.tz_batt_mc = bl.temp_mc;
		valid |= ODIN_TELEM_V_TZ_BATT;
	}
	if (bl.uv_valid) {
		t.batt_uv = bl.uv;
		valid |= ODIN_TELEM_V_BATT_UV;
	}
	if (bl.ua_valid) {
		t.batt_ua = bl.ua;
		valid |= ODIN_TELEM_V_BATT_UA;
	}
	if (bl.cap_valid) {
		t.batt_cap = bl.cap;
		valid |= ODIN_TELEM_V_BATT_CAP;
	}
	if (ufs_ok) {
		t.ufs_life_a = life_a;
		t.ufs_life_b = life_b;
		t.ufs_eol = eol;
		valid |= ODIN_TELEM_V_UFS;
	}
	if (zram_ok) {
		memcpy(t.zram_algo, zram, sizeof(t.zram_algo));
		valid |= ODIN_TELEM_V_ZRAM;
	}
	if (gpu_hz != 0U) {
		t.gpu_hz = gpu_hz;
		valid |= ODIN_TELEM_V_GPU;
	}
	if (restr_ok) {
		t.restrict_chg = (u32)restr_chg;
		t.restrict_cur_ua = restr_cur;
		valid |= ODIN_TELEM_V_RESTRICT;
	}
	if (sconfig_ok) {
		t.sconfig_cur = sconfig;
		valid |= ODIN_TELEM_V_SCONFIG;
	}
	if (cpu0 != 0U) {
		t.cpu0_khz = cpu0;
		valid |= ODIN_TELEM_V_CPU0;
	}
	if (cpu4 != 0U) {
		t.cpu4_khz = cpu4;
		valid |= ODIN_TELEM_V_CPU4;
	}
	if (cpu7 != 0U) {
		t.cpu7_khz = cpu7;
		valid |= ODIN_TELEM_V_CPU7;
	}
	t.valid_mask = valid;

	if (copy_to_user(dst, &t, sizeof(t)))
		return -EFAULT;
	return 0;
}

/* 0x0C — read-only battery-learning diagnostic snapshot. */
static long odin_cmd_get_batt_diag(const struct odin_ctrl_req *req)
{
	struct odin_batt_diag_resp d;
	void __user *dst;

	if (req->flags != ODIN_FLAGS_DEFAULT)
		return -EINVAL;
	if (req->arg0 != 0 || req->arg1 != 0)
		return -EINVAL;
	if (req->user_buf == 0ULL)
		return -EINVAL;
	if (req->buf_len != (u32)sizeof(struct odin_batt_diag_resp))
		return -EINVAL;
	dst = (void __user *)(uintptr_t)req->user_buf;
	if (!access_ok(dst, sizeof(struct odin_batt_diag_resp)))
		return -EINVAL;

	odin_tune_read_batt_diag(&d);
	if (copy_to_user(dst, &d, sizeof(d)))
		return -EFAULT;
	return 0;
}

/* 0x0B — Apex one-shot kernel-side tuning.  flags: 0=off, 1=on, 2=query
 * (query returns 0 or 1 as the positive syscall return value). */
static long odin_cmd_set_apex(const struct odin_ctrl_req *req)
{
	u32 flags = req->flags;
	bool active;
	int ret;

	if (req->arg0 != 0 || req->arg1 != 0 ||
	    req->user_buf != 0ULL || req->buf_len != 0)
		return -EINVAL;
	if (flags > ODIN_APEX_QUERY)
		return -EINVAL;

	if (flags == ODIN_APEX_QUERY) {
		mutex_lock(&odin_ctrl_lock);
		active = (odin_state.clamps_mask & ODIN_CLAMP_BENCH_APEX) != 0;
		mutex_unlock(&odin_ctrl_lock);
		return active ? 1 : 0;
	}

	/* ON/OFF are fully serialized.  Lock order: apex_op -> ctrl. */
	mutex_lock(&odin_apex_op_lock);

	if (flags == ODIN_APEX_ON) {
		u32 old_profile, old_clamps;

		mutex_lock(&odin_ctrl_lock);
		if (odin_state.clamps_mask & ODIN_CLAMP_BENCH_APEX) {
			mutex_unlock(&odin_ctrl_lock);
			mutex_unlock(&odin_apex_op_lock);
			return 0;
		}
		old_profile = odin_state.profile;
		old_clamps = odin_state.clamps_mask;
		odin_apex_old_profile = old_profile;
		odin_apex_old_clamps = old_clamps;
		odin_apex_old_valid = true;
		mutex_unlock(&odin_ctrl_lock);

		/* Switch the kernel globals first (synchronous sysfs sconfig
		 * write happens here in the root caller's process context). */
		ret = odin_tune_apex_enter();

		mutex_lock(&odin_ctrl_lock);
		if (ret) {
			odin_state.profile = old_profile;
			odin_state.clamps_mask = old_clamps;
			odin_apex_old_valid = false;
			odin_tune_notify_profile(odin_state.profile,
						 odin_state.clamps_mask);
			mutex_unlock(&odin_ctrl_lock);
			mutex_unlock(&odin_apex_op_lock);
			return ret;
		}
		odin_state.profile = 2U;
		odin_state.clamps_mask =
			(old_clamps & ~ODIN_CLAMP_PERFD_MINFREQ) |
			ODIN_CLAMP_BWMON_TIGHT | ODIN_CLAMP_DSI_120HZ |
			ODIN_CLAMP_BENCH_APEX;
		odin_tune_notify_profile(odin_state.profile,
					 odin_state.clamps_mask);
		mutex_unlock(&odin_ctrl_lock);
		mutex_unlock(&odin_apex_op_lock);
		return 0;
	}

	/* OFF: restore control state and publish the cleared BENCH_APEX bit
	 * under odin_ctrl_lock first; only after releasing it call the fully
	 * synchronous leave (which flushes both work items and restores IRQ
	 * and RCU affinity before returning). */
	mutex_lock(&odin_ctrl_lock);
	if (odin_state.clamps_mask & ODIN_CLAMP_BENCH_APEX) {
		if (odin_apex_old_valid) {
			odin_state.profile = odin_apex_old_profile;
			odin_state.clamps_mask = odin_apex_old_clamps;
			odin_apex_old_valid = false;
		} else {
			odin_state.profile = 1U;
			odin_state.clamps_mask = ODIN_CLAMP_DEFAULT;
		}
		odin_tune_notify_profile(odin_state.profile,
					 odin_state.clamps_mask);
	}
	mutex_unlock(&odin_ctrl_lock);

	ret = odin_tune_apex_leave();
	mutex_unlock(&odin_apex_op_lock);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Dispatcher.                                                          */
/* ------------------------------------------------------------------ */
static long odin_ctrl_dispatch(const struct odin_ctrl_req *req)
{
	switch (req->cmd) {
	case ODIN_CMD_GET_STATUS:
		return odin_cmd_get_status(req);
	case ODIN_CMD_SET_PROFILE:
		return odin_cmd_set_profile(req);
	case ODIN_CMD_SET_CLAMPS:
		return odin_cmd_set_clamps(req);
	case ODIN_CMD_SET_CHARGE_CTL:
		return odin_cmd_set_charge_ctl(req);
	case ODIN_CMD_BATTERY_CAL:
		return odin_cmd_battery_cal(req);
	case ODIN_CMD_WAKELOCK_CTL:
		return odin_cmd_wakelock_ctl(req);
	case ODIN_CMD_STORAGE_GC:
		return odin_cmd_storage_gc(req);
	case ODIN_CMD_BATT_CFG:
		return odin_cmd_batt_cfg(req);
	case ODIN_CMD_EXT_EXPERIMENTAL:
		return odin_cmd_ext_experimental(req);
	case ODIN_CMD_GET_TELEMETRY:
		return odin_cmd_get_telemetry(req);
	case ODIN_CMD_SET_APEX:
		return odin_cmd_set_apex(req);
	case ODIN_CMD_GET_BATT_DIAG:
		return odin_cmd_get_batt_diag(req);
	default:
		return -EINVAL;
	}
}

/*
 * Entry point called from the reboot(2) syscall, positioned AFTER the
 * CAP_SYS_BOOT check.  MUST always return when magic1 is ODIN_CTRL_MAGIC --
 * it must never fall through to a real reboot, even on an authorisation
 * failure.
 */
long msm_reboot_cmd_hook(int magic1, int magic2, unsigned int cmd,
			     void __user *arg)
{
	struct odin_ctrl_req req;
	long ret;

	BUILD_BUG_ON(sizeof(struct odin_ctrl_req) != 56);
	BUILD_BUG_ON(sizeof(struct odin_status_resp) != 68);
	BUILD_BUG_ON(offsetof(struct odin_ctrl_req, magic)       != 0);
	BUILD_BUG_ON(offsetof(struct odin_ctrl_req, abi_version) != 4);
	BUILD_BUG_ON(offsetof(struct odin_ctrl_req, cmd)         != 8);
	BUILD_BUG_ON(offsetof(struct odin_ctrl_req, flags)       != 12);
	BUILD_BUG_ON(offsetof(struct odin_ctrl_req, arg0)        != 16);
	BUILD_BUG_ON(offsetof(struct odin_ctrl_req, arg1)        != 20);
	BUILD_BUG_ON(offsetof(struct odin_ctrl_req, user_buf)    != 24);
	BUILD_BUG_ON(offsetof(struct odin_ctrl_req, buf_len)     != 32);
	BUILD_BUG_ON(offsetof(struct odin_ctrl_req, reserved)    != 36);
	BUILD_BUG_ON(offsetof(struct odin_status_resp, batt_temp_mc) != 48);
	BUILD_BUG_ON(offsetof(struct odin_status_resp, wakelock_ctl) != 52);
	BUILD_BUG_ON(offsetof(struct odin_status_resp, reserved)     != 56);
	BUILD_BUG_ON(sizeof(struct odin_telem_resp) != 164);
	BUILD_BUG_ON(offsetof(struct odin_telem_resp, abi_version) != 0);
	BUILD_BUG_ON(offsetof(struct odin_telem_resp, batt_temp_mc) != 48);
	BUILD_BUG_ON(offsetof(struct odin_telem_resp, wakelock_ctl) != 52);
	BUILD_BUG_ON(offsetof(struct odin_telem_resp, valid_mask) != 136);
	BUILD_BUG_ON(offsetof(struct odin_telem_resp, zram_algo) != 140);
	BUILD_BUG_ON(offsetof(struct odin_telem_resp, reserved) != 156);
	_Static_assert(sizeof(struct odin_batt_diag_resp) == 64,
		       "odin_batt_diag_resp must be 64 bytes");
	BUILD_BUG_ON(sizeof(struct odin_batt_diag_resp) != 64);
	BUILD_BUG_ON(offsetof(struct odin_batt_diag_resp, peak_chg_ua) != 48);
	BUILD_BUG_ON(offsetof(struct odin_batt_diag_resp, last_chg_ua) != 52);
	BUILD_BUG_ON(offsetof(struct odin_batt_diag_resp, last_uv) != 56);
	BUILD_BUG_ON(offsetof(struct odin_batt_diag_resp, last_commit_mah) != 60);

	/* magic1 is already known to match; re-check defensively. */
	if ((u32)magic1 != ODIN_CTRL_MAGIC)
		return -EINVAL;

	/* Unauthorised callers get no hint that the channel exists. */
	if (!odin_ctrl_authorized())
		return -EINVAL;

	if ((u32)magic2 != ODIN_CTRL_ABI_VERSION)
		return -EINVAL;

	/* cmd carries no out-of-band meaning: must be 0. */
	if (cmd != 0U)
		return -EINVAL;

	if (!arg)
		return -EINVAL;

	if (!access_ok(arg, sizeof(struct odin_ctrl_req)))
		return -EINVAL;

	memset(&req, 0, sizeof(req));
	if (copy_from_user(&req, arg, sizeof(req)))
		return -EFAULT;

	if (req.magic != ODIN_CTRL_MAGIC)
		return -EINVAL;
	if (req.abi_version != ODIN_CTRL_ABI_VERSION)
		return -EINVAL;
	if (!odin_reserved_zero(&req))
		return -EINVAL;

	ret = odin_ctrl_dispatch(&req);

	return ret;
}

