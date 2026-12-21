// SPDX-License-Identifier: GPL-2.0-only
/*
 * Project Odin — tuning hooks (Stage 3 Batch 2A + 2B + 3)
 *
 * This header is the *internal* contract between the odin_ctrl supercall
 * state machine and the built-in kernel subsystems it tunes:
 *
 *   Batch 2A:
 *   #12  cpufreq    — dismantle perfd's light-load high scaling_min_freq floor
 *   #13  cpufreq    — 3-profile atomic ceilings over discrete SM8350 OPPs
 *   #14  devfreq    — bwmon / memlat sampling parameters (applied at runtime)
 *   #16  kgsl       — Adreno 660 wake-up power-level bias
 *   #26  zram       — lock compressor to lz4 and block runtime writeback
 *   #27  mm / vfs   — vm micro-jitter defaults (mm/, fs/dcache.c and
 *                    the wq Kconfig in lahaina-qgki_defconfig)
 *   #40  net        — BBR + FQ (defconfig only)
 *
 *   Batch 2B:
 *   #31  f2fs       — background-GC sleep-window pacing (never GC_URGENT)
 *   #45  wakelock   — enable flag for the de-shelled wakelock blocker in
 *                    drivers/base/power/wakeup.c
 *
 *   Batch 3:
 *   #18  battery    — live battery temperature publication + 43 degC cap
 *   #20  battery    — transplanted/host cell capacity learning
 *   #21  battery    — coulomb SOC remap + hardware UVP soft-shutdown guard,
 *                    applied at the power_supply sysfs readout boundary
 *   #22  battery    — DCIR (internal resistance) estimation
 *
 * The battery knobs are read from drivers/power/supply/power_supply_sysfs.c,
 * which is built-in (=y) on this tree.  qti_battery_charger is a VENDOR .ko
 * that we do not build, so nothing here is ever called from a module.
 *
 * IMPORTANT: every consumer of this header is built-in (=y).  Nothing here is
 * EXPORT_SYMBOL'd, so Module.symvers stays byte-identical and no external .ko
 * ever links against these helpers.
 *
 * All odin_tune_* accessors are plain atomic_read()s of one packed word, so
 * they are safe from any context: process context (cpufreq policy work, zram
 * sysfs stores) AND atomic context.  In particular odin_tune_bwmon_tight() is
 * called from governor_bw_hwmon's get_bw_and_set_irq(), which runs under
 * spin_lock_irqsave(); there is no sleeping primitive anywhere in these
 * helpers.
 *
 * The whole interface is wrapped in CONFIG_ODIN_CTRL so a build with the
 * supercall disabled still links: every entry point degrades to a static
 * inline that reports "clamp off / stock behaviour", which is exactly what the
 * callers in cpufreq / zram / bwmon / kgsl should do when the control channel
 * is absent.
 */
#ifndef _LINUX_ODIN_TUNE_H
#define _LINUX_ODIN_TUNE_H

#include <linux/types.h>
#include <linux/bits.h>
#include <linux/compiler_types.h>
#include <linux/errno.h>
#include <linux/stddef.h>
#include <linux/cpumask.h>

/* ------------------------------------------------------------------ */
/* Clamp bits carried in struct odin_status_resp.clamps_mask.           */
/* Seven bits are available (ODIN_CLAMPS_MASK_MAX == 0x7F).              */
/* ------------------------------------------------------------------ */
#define ODIN_CLAMP_PERFD_MINFREQ  BIT(0)   /* clamp userspace min_freq floor  */
#define ODIN_CLAMP_ZRAM_NO_WB     BIT(1)   /* block zram backing_dev/writeback */
#define ODIN_CLAMP_LZ4_LOCK       BIT(2)   /* lock zram compressor to lz4      */
#define ODIN_CLAMP_BWMON_TIGHT    BIT(3)   /* tighter bwmon up-hysteresis      */
#define ODIN_CLAMP_DSI_120HZ      BIT(4)   /* #61: bright-screen 120Hz DDIC guard */
#define ODIN_CLAMP_CUP_HBM_GUARD  BIT(5)   /* #63: CUP micro-drill HBM saver      */
#define ODIN_CLAMP_BENCH_APEX     BIT(6)   /* Stage C.1: one-shot Apex bench state */

/* Default clamp set: the safety-oriented batch-2A baseline. */
#define ODIN_CLAMP_DEFAULT        (ODIN_CLAMP_PERFD_MINFREQ | \
				   ODIN_CLAMP_ZRAM_NO_WB    | \
				   ODIN_CLAMP_LZ4_LOCK       | \
				   ODIN_CLAMP_BWMON_TIGHT    | \
				   ODIN_CLAMP_DSI_120HZ)

/* ------------------------------------------------------------------ */
/* Profile ids (mirror of enum in odin_ctrl.h).                         */
/* ------------------------------------------------------------------ */
#define ODIN_PROFILE_POWERSAVE   0
#define ODIN_PROFILE_BALANCED    1
#define ODIN_PROFILE_PERFORMANCE 2

/* ------------------------------------------------------------------ */
/* #31: f2fs background-GC pacing levels (ODIN_CMD_STORAGE_GC arg0).    */
/*                                                                      */
/* These only ever *lengthen* the background GC sleep window.  None of   */
/* them sets sbi->gc_mode = GC_URGENT; urgent GC stays purely             */
/* userspace-driven via the stock /sys/fs/f2fs/ interface.                */
/*                                                                      */
/* Defined OUTSIDE the CONFIG_ODIN_CTRL guard on purpose: the =n stubs    */
/* below return ODIN_F2FS_GC_CONSERVATIVE, so the macros must be visible */
/* to both branches of the #ifdef.                                       */
/* ------------------------------------------------------------------ */
#define ODIN_F2FS_GC_CONSERVATIVE 0
#define ODIN_F2FS_GC_BALANCED     1
#define ODIN_F2FS_GC_IDLE         2
#define ODIN_F2FS_GC_LAZY         3

/* ------------------------------------------------------------------ */
/* #18-#22: battery / cell constants.                                   */
/*                                                                      */
/* Defined OUTSIDE the CONFIG_ODIN_CTRL guard for the same reason as    */
/* ODIN_F2FS_GC_*: the =n stubs below reference them.                   */
/*                                                                      */
/* Voltage scale was measured on the real device (target device):            */
/*   cell1_volt = 4441 mV, cell2_volt = 4445 mV, voltage_now = 8890000 uV */
/* i.e. MIX 4 BP43 is a 2S dual-cell pack, NOT 1S.  All pack-level       */
/* thresholds below are therefore 2S figures and the per-cell value is   */
/* obtained by dividing by ODIN_BATT_CELLS.                              */
/* ------------------------------------------------------------------ */
#define ODIN_BATT_CELLS            2

/*
 * Unified scale note (TURN 528 §0 binary forensics on
 * qti_battery_charger_main_k8.ko):
 *   - battery_psy_get_prop() passes POWER_SUPPLY_PROP_CURRENT_NOW,
 *     CHARGE_COUNTER and CHARGE_FULL straight through the pmic_glink
 *     message (no x2 / /2 anywhere in the module); restrict_chg_store()
 *     and restrict_cur_store() likewise forward the raw uA value to
 *     pmic_glink with no scaling.
 *   - CURRENT_NOW / CHARGE_COUNTER / CHARGE_FULL are therefore kept in
 *     the raw pack-level units reported by the ADSP (2S pack); the
 *     software coulomb integrator (uA * ms / 3.6e9 = mAh) and the
 *     learned FCC remap use them directly without applying
 *     ODIN_BATT_CELLS.
 *   - restrict_cur is a raw pack current in uA; the power-limit formula
 *     watt * 1e6 / 8 converts watts at the ~8 V 2S pack voltage to that
 *     same unit.
 *   - ODIN_BATT_CELLS is only the per-cell divisor for the 2S pack
 *     voltage thresholds (UVP/CV voltage comparisons are in pack uV).
 * Do not multiply learned mAh or CURRENT_NOW by ODIN_BATT_CELLS.
 */

/* The 43.0 degC hard ceiling lives in include/linux/odin_ctrl.h as
 * ODIN_TEMP_MC_LIMIT (== ODIN_BATT_TEMP_HARD_LIMIT_MC) and is the single
 * source of truth; this header deliberately does not redefine it.
 *
 * Sentinel for an unavailable or out-of-range battery temperature reading
 * (strictly outside the valid -40,000 .. +120,000 mdegC sensor band). */
#define ODIN_BATT_TEMP_INVALID     (-1000000)

/* Pack-voltage guard bands for #21 (micro-volt, 2S pack).
 *
 * Measured on the real device (target device): cell1_volt 4441 mV + cell2_volt
 * 4445 mV == voltage_now 8.890 V, confirming a 2S series pack.
 *
 * Each chemistry gets its own (soft, floor) pair because they have different
 * usable low-voltage floors at the same state of charge:
 *
 *   chem 0  OEM LCO      : 6.40 V soft / 6.30 V floor  (~3.20 / 3.15 V/cell)
 *   chem 1  Si-C HV      : 6.30 V soft / 6.10 V floor  (~3.15 / 3.05 V/cell)
 *   chem 2  aged high-IR : 6.60 V soft / 6.45 V floor  (~3.30 / 3.225 V/cell)
 *                          raised because a high-IR pack sags much further
 *                          under load, so the reported SOC must reach 0 %
 *                          earlier to keep the hardware above cutoff.
 *
 * These are the only place the numbers live.  They sit outside the
 * CONFIG_ODIN_CTRL guard so both branches can reference them. */
#define ODIN_UVP_LCO_SOFT_UV      6400000
#define ODIN_UVP_LCO_FLOOR_UV     6300000
#define ODIN_UVP_SIC_SOFT_UV      6300000
#define ODIN_UVP_SIC_FLOOR_UV     6100000
#define ODIN_UVP_AGED_SOFT_UV     6600000
#define ODIN_UVP_AGED_FLOOR_UV    6450000

/* SOC remap only engages for a plausible learned capacity (mAh). */
#define ODIN_FCC_MIN_MAH           2000
#define ODIN_FCC_MAX_MAH          10000

/* #22 DCIR: only sample when the current step is big enough to be real. */
#define ODIN_DCIR_MIN_STEP_MA      300
/* Report clamp so a bogus transient cannot publish nonsense. */
#define ODIN_DCIR_MAX_MOHM        1000

/* ------------------------------------------------------------------ */
/* #20/#21: packed (batt_custom_mode, chem_profile) word.               */
/*                                                                      */
/* These two values always change together (they are set by the same     */
/* ODIN_CMD_BATTERY_CAL call) but used to live in two separate atomics,  */
/* so a reader could observe a new mode paired with a stale chemistry.   */
/* Packing them into one 32-bit word makes the pair update atomic.      */
/*                                                                      */
/* Byte layout:							    */
/*   bits  0..7   mode   (0 = off, 1 = active, 2 = learning)            */
/*   bits  8..15  chem   (0 = OEM LCO, 1 = Si-C, 2 = aged high-IR)      */
/* ------------------------------------------------------------------ */
#define ODIN_PACK_BATT_MODE(mode, chem) \
	((int)(((u32)(mode) & 0xFFU) | (((u32)(chem) & 0xFFU) << 8)))
#define ODIN_UNPACK_BATT_MODE(v)        ((u32)(v) & 0xFFU)
#define ODIN_UNPACK_CHEM_PROFILE(v)     (((u32)(v) >> 8) & 0xFFU)

/* ------------------------------------------------------------------ */
/* Discrete SM8350 frequency ceilings per profile, in kHz.             */
/* Exact OPP steps from docs/stage0_baseline.txt.                      */
/* ------------------------------------------------------------------ */
struct odin_cpu_ceiling {
	u32 silver_khz;
	u32 gold_khz;
	u32 prime_khz;
};

struct task_struct;

#ifdef CONFIG_ODIN_CTRL

/* ------------------------------------------------------------------ */
/* Coherent (profile, clamps) snapshot.                                 */
/*                                                                      */
/* Performs exactly ONE atomic read of the packed state word, so the    */
/* returned pair can never be a mix of an old profile and a new clamp   */
/* mask (or vice versa).  Either pointer may be NULL.                   */
/* ------------------------------------------------------------------ */
void odin_tune_read_state(u32 *profile, u32 *clamps);

/* Current profile (0..2). */
u32  odin_tune_profile(void);

/* Current clamp mask (ODIN_CLAMP_* bits). */
u32  odin_tune_clamps(void);

/* True while the one-shot Apex benchmark clamp is armed (bit 6). */
bool odin_tune_apex(void);

/* W4-1 (#61/#63): packed (profile | clamps<<8) snapshot for the out-of-tree
 * msm_drm.ko display policy.  Exported GPL symbol (see odin_tune.c). */
u32  msm_dsi_panel_policy_state(void);

/* True when zram writeback must be refused (bit 1). */
bool odin_tune_zram_no_wb(void);

/* True when the zram compressor must stay "lz4" (bit 2). */
bool odin_tune_lz4_locked(void);

/* True when bwmon should use the tighter up-hysteresis (bit 3). */
bool odin_tune_bwmon_tight(void);

/* Current f2fs GC pacing level (0..3).  Safe from process context. */
u32 odin_tune_f2fs_gc_mode(void);

/* #45: true when the de-shelled wakelock blocker is armed.
 *
 * Deliberately separate from the clamp bits: wakelock filtering is driven by
 * ODIN_CMD_WAKELOCK_CTL (odin_wakelock_state), not by clamps_mask, because it
 * is a suspend-behaviour switch rather than a performance hint.
 *
 * Must be safe in atomic context: it is called from wakeup_source_report_event()
 * under ws->lock and from IRQ context. */
bool odin_tune_wakelock_active(void);

/* Per-profile ceilings, indexed by ODIN_PROFILE_* (0..2).  Out-of-range
 * profiles fall back to the balanced row. */
const struct odin_cpu_ceiling *odin_tune_ceiling(u32 profile);

/* ------------------------------------------------------------------ */
/* Profile-change notification.                                         */
/*                                                                      */
/* odin_ctrl calls this from the reboot(2) supercall path while holding  */
/* its own mutex, after committing the new profile/clamp pair.  It does  */
/* one atomic publish plus a non-blocking schedule_work(); the work item */
/* re-evaluates the three cluster-leader cpufreq policies and exits.     */
/* No polling.                                                          */
/* ------------------------------------------------------------------ */
void odin_tune_notify_profile(u32 profile, u32 clamps);

/* #45: publish the wakelock-blocker arm state. */
void odin_tune_notify_wakelock(u32 active);

/* W2-2 (#57): panel state observed from the built-in backlight class.
 * Single atomic, 1 = on / 0 = off.  Defaults to 1 so a device whose panel
 * driver never reaches the class keeps the stock (ungated) LPM behaviour. */
bool odin_tune_screen_on(void);
void odin_tune_notify_screen_on(bool on);

/* W2 (order 15B): true when @p carries a positive effective uclamp.min
 * (i.e. the task is in a boosted/top-app cgroup).  Shared by fair.c and
 * binder.c so both agree on what "latency sensitive" means. */
bool odin_tune_task_uclamp_boosted(struct task_struct *p);

/* W2 (order 15B): derive a set_cpus_allowed_ptr() mask for a background
 * reclaimer kthread.  Under powersave/balanced it narrows @node_mask to
 * the A55 cluster (CPU0-3); under performance, or when that intersection
 * is empty, it is a plain copy of @node_mask. */
void odin_tune_mask_bg_kthread(struct cpumask *dst,
							   const struct cpumask *node_mask);

/* #31: publish the f2fs background-GC pacing level. */
void odin_tune_notify_f2fs_gc(u32 mode);

/* ------------------------------------------------------------------ */
/* Stage C.1 — kernel-side telemetry sources (ODIN_CMD_GET_TELEMETRY).  */
/* ------------------------------------------------------------------ */
void odin_tune_notify_gpu_hz(u32 hz);
u32  odin_tune_gpu_hz(void);

void odin_tune_notify_ufs_health(u8 eol, u8 life_a, u8 life_b);
bool odin_tune_ufs_health(u32 *life_a, u32 *life_b, u32 *eol);

void odin_tune_notify_zram_algo(const char *algo);
bool odin_tune_zram_algo(char out[16]);

/* Stage C.1 — Apex enter/leave.  Both run synchronously in the reboot(2)
 * supercall caller's process context (root, init pidns).  enter() saves the
 * pre-Apex WALT/sched/VM globals, applies the Apex values, saves+writes the
 * thermal sconfig node and queues asynchronous jobs; leave() restores every
 * saved value.  Return 0 or a negative errno (file I/O failures are never
 * swallowed).  Kernel-only: no userspace ABI implications. */
int  odin_tune_apex_enter(void);
int  odin_tune_apex_leave(void);

/* Stage C.1 — scheduler-side effective uclamp.min replacement for the old
 * userspace /dev/cpuctl writes.  Returns the injected minimum util (0..1024)
 * for @p (top-app: Apex 80%, profile 1/2 = 12%/25%; foreground: 4%/10%).
 * Safe from any context: O(1) integer compare against cached cgroup IDs
 * under RCU (never calls cgroup_name()/kernfs on the scheduler hot path). */
u32  odin_tune_task_uclamp_min(struct task_struct *p);
/* Apex top-app latency_sensitive=1 equivalent. */
bool odin_tune_task_apex_ls(struct task_struct *p);

/* Resolve the cpu cgroup "top-app"/"foreground" css IDs once and cache
 * them.  Must only run in non-scheduler process/workqueue context (never
 * under rq->lock); this is the only place cgroup_name() may be called. */
void odin_tune_resolve_cgroups(void);
/* True once both cached cgroup IDs have been resolved. */
bool odin_tune_cgroups_ready(void);

/* ------------------------------------------------------------------ */
/* Batch 3 battery hooks (#18-#22).                                     */
/*                                                                      */
/* Consumers are all built-in power_supply code, so these are plain      */
/* kernel functions -- nothing here is EXPORT_SYMBOL'd and no .ko ever   */
/* links against them.                                                  */
/* ------------------------------------------------------------------ */

/* #18: publish the live battery temperature (milli-degC, may be negative). */
void odin_tune_notify_batt_temp_mc(s32 mc);

/* #18: mark the cached battery temperature as unavailable / out-of-range. */
void odin_tune_notify_batt_temp_invalid(void);

/* #18/#22: publish live pack voltage (uV) and current (uA).  The DCIR
 * estimator anchors on this pair and only updates on a genuine current step
 * (>= ODIN_DCIR_MIN_STEP_MA with matching dV sign) within 5 s of the previous
 * sample.  Its anchor state is protected by an internal spinlock, so this is
 * safe from the sysfs read path and from interrupt context alike. */
void odin_tune_notify_batt_vi(u32 uV, s32 uA);
void odin_tune_notify_batt_full(bool full);

/* Read the live battery temperature (milli-degC, may be negative). */
s32 odin_tune_batt_temp_mc(void);
/* Raw scale note: true when a valid temperature sample is cached (false on
 * the ODIN_BATT_TEMP_INVALID sentinel). */
bool odin_tune_batt_temp_valid(void);
/* True while the gauge counter was observed saturated (remap ignores it). */
bool odin_tune_counter_clamped(void);

/* Read the last estimated DCIR (milliohm). */
u32 odin_tune_dcir_mohm(void);

/* Read the last learned real full-charge capacity (mAh); 0 when unknown. */
u32 odin_tune_real_fcc_mah(void);

/* #20/#21: true while any battery hook needs to run.  Lets the sysfs read
 * path skip all of its sampling work when the stock pack is in use. */
bool odin_tune_batt_hooks_active(void);

/* #20: capacity-learning lifecycle.
 *
 *   fcc_begin(chem)    arm a cycle.  IDEMPOTENT: re-arming a cycle that is
 *                      already running preserves the charge data already
 *                      collected, so a repeated BATTERY_CAL arg0=2 can never
 *                      wipe a measurement in progress.
 *   fcc_activate(chem) stop learning, keep the learned capacity, and put the
 *                      remap in the "use it" state (mode 1).
 *   fcc_reset(chem)    drop the cycle AND forget the learned capacity
 *                      (mode 0, the stock-pack default).
 *
 * All three take a private spinlock (spin_lock_irqsave) and never sleep, so
 * they are safe from the power_supply sysfs read path. */
void odin_tune_set_design_mah(u32 mah);
void odin_tune_set_auto_bypass(u32 on);
u32 odin_tune_auto_bypass(void);
u32 odin_tune_take_learn_done(void);
bool odin_tune_trend_full(void);
/* Physical CV-tail endpoint sample (learning cycles only). */
void odin_fcc_trend_sample(u32 uv, s32 ua, u32 raw_capacity);
/* Stage C.1: restore a persisted (chem, learned FCC) pair after reboot. */
void odin_tune_restore_cal(u32 chem, u32 fcc_mah);
u32 odin_tune_design_mah(void);
u32 odin_tune_shadow_fcc_mah(void);
u32 odin_tune_shadow_counter_uah(u32 raw_counter);
s32 odin_tune_dcir_for_temp_mc(s32 temp_mc);
void odin_tune_chg_kick(void);
void odin_tune_chg_stop(void);
/* Charging-edge observer: sets/clears odin_chg_active and (when charging
 * and background charge work exists) arms the adaptive sampler. */
void odin_tune_chg_status(bool charging);

void odin_tune_fcc_begin(u32 chem_profile);
void odin_tune_fcc_activate(u32 chem_profile);
void odin_tune_fcc_reset(u32 chem_profile);

/* #20: true while a learning cycle is in flight. */
bool odin_tune_fcc_is_learning(void);

/* #20/#21: read the (mode, chem, learned capacity) triple.
 *
 * All three values are read under one lock acquisition, so a caller can never
 * observe a mode that disagrees with the chemistry or the capacity beside it.
 * Non-NULL output pointers are filled; the word is published as a single
 * packed atomic, so the triple is always self-consistent. */
void odin_tune_read_batt_telemetry(u32 *custom_mode, u32 *chem_profile,
				   u32 *fcc_mah);

/* Stage C UX: read the fixed-size battery-learning diagnostic snapshot
 * (ODIN_CMD_GET_BATT_DIAG).  All fields are sampled under odin_fcc_lock. */
struct odin_batt_diag_resp;
void odin_tune_read_batt_diag(struct odin_batt_diag_resp *out);

/* #21: snapshot for the SOC remap / UVP guard.  Fills whichever pointers
 * are non-NULL.  Returns true when the remap is allowed to engage (i.e. the
 * triple is in the active state, not merely "custom mode is non-zero"). */
bool odin_tune_soc_remap_state(u32 *custom_mode, u32 *fcc_mah, u32 *chem,
			       s32 *temp_mc);

/* #21: apply the SOC remap + chemistry-specific UVP ramp to a driver-reported
 * capacity.  Returns the value to report (0..100).
 *
 * @counter_uah    live coulomb counter
 * @counter_valid  false when the CHARGE_COUNTER read failed.  Genuine 0 uAh
 *                 (valid == true) must yield 0 %, whereas a failed read must
 *                 fall back to raw_capacity -- hence the separate flag.
 * @is_full        driver reported STATUS == Full
 *
 * Pure integer math (div64_u64, no floating point) and no sleeping locks: it
 * runs inside the power_supply sysfs read path.  The UVP ramp is debounced by
 * a 3-sample streak so a single spurious low reading cannot force a shutdown.
 */
u32 odin_tune_remap_capacity(s64 counter_uah, bool counter_valid,
			     u32 raw_capacity, u32 voltage_uv, bool is_full);

/* #20: feed one observation.  Called from the read path (lock-free fast
 * path).  @counter_valid distinguishes "the gauge reported 0" from "we could
 * not read the gauge".  An automatic commit happens when the driver reports
 * is_full, NEVER on a raw capacity >= 100 (which is a rounded display value
 * and would latch a cycle at the wrong moment). */
void odin_tune_fcc_sample(s64 counter_uah, bool counter_valid, bool charging,
			  bool is_full, u32 raw_capacity);

#else /* !CONFIG_ODIN_CTRL */

/* ------------------------------------------------------------------ */
/* Stubs: no supercall, no tuning.  Every accessor reports "off" so the  */
/* call sites keep stock upstream behaviour and the build links without */
/* any odin_tune.c object at all.                                       */
/* ------------------------------------------------------------------ */
static inline void odin_tune_read_state(u32 *profile, u32 *clamps)
{
	if (profile)
		*profile = ODIN_PROFILE_BALANCED;
	if (clamps)
		*clamps = 0;
}

static inline u32 odin_tune_profile(void)
{
	return ODIN_PROFILE_BALANCED;
}

static inline u32 odin_tune_clamps(void)
{
	return 0;
}

static inline bool odin_tune_apex(void)
{
	return false;
}

static inline u32 msm_dsi_panel_policy_state(void)
{
	return 0;
}

static inline bool odin_tune_zram_no_wb(void)
{
	return false;
}

static inline bool odin_tune_lz4_locked(void)
{
	return false;
}

static inline bool odin_tune_bwmon_tight(void)
{
	return false;
}

static inline bool odin_tune_wakelock_active(void)
{
	return false;
}

static inline u32 odin_tune_f2fs_gc_mode(void)
{
	return ODIN_F2FS_GC_CONSERVATIVE;
}

static inline const struct odin_cpu_ceiling *odin_tune_ceiling(u32 profile)
{
	return NULL;
}

static inline void odin_tune_notify_profile(u32 profile, u32 clamps)
{
}

static inline void odin_tune_notify_wakelock(u32 active)
{
}

static inline bool odin_tune_screen_on(void)
{
	return false;
}

static inline void odin_tune_notify_screen_on(bool on)
{
}

static inline bool odin_tune_task_uclamp_boosted(struct task_struct *p)
{
	return false;
}

static inline void odin_tune_mask_bg_kthread(struct cpumask *dst,
											 const struct cpumask *node_mask)
{
	if (dst && node_mask)
		cpumask_copy(dst, node_mask);
}

static inline void odin_tune_notify_f2fs_gc(u32 mode)
{
}

static inline void odin_tune_notify_gpu_hz(u32 hz)
{
	(void)hz;
}

static inline u32 odin_tune_gpu_hz(void)
{
	return 0U;
}

static inline void odin_tune_notify_ufs_health(u8 eol, u8 life_a, u8 life_b)
{
	(void)eol;
	(void)life_a;
	(void)life_b;
}

static inline bool odin_tune_ufs_health(u32 *life_a, u32 *life_b, u32 *eol)
{
	if (life_a)
		*life_a = 0;
	if (life_b)
		*life_b = 0;
	if (eol)
		*eol = 0;
	return false;
}

static inline void odin_tune_notify_zram_algo(const char *algo)
{
	(void)algo;
}

static inline bool odin_tune_zram_algo(char out[16])
{
	if (out)
		out[0] = 0;
	return false;
}

static inline int odin_tune_apex_enter(void)
{
	return 0;
}

static inline int odin_tune_apex_leave(void)
{
	return 0;
}

static inline u32 odin_tune_task_uclamp_min(struct task_struct *p)
{
	(void)p;
	return 0U;
}

static inline bool odin_tune_task_apex_ls(struct task_struct *p)
{
	(void)p;
	return false;
}

static inline void odin_tune_resolve_cgroups(void)
{
}

static inline bool odin_tune_cgroups_ready(void)
{
	return true;
}

static inline void odin_tune_notify_batt_temp_mc(s32 mc)
{
}

static inline void odin_tune_notify_batt_temp_invalid(void)
{
}

static inline void odin_tune_notify_batt_vi(u32 uV, s32 uA)
{
}

static inline void odin_tune_notify_batt_full(bool full)
{
	(void)full;
}

static inline s32 odin_tune_batt_temp_mc(void)
{
	return 0;
}

static inline u32 odin_tune_dcir_mohm(void)
{
	return 0;
}

static inline u32 odin_tune_real_fcc_mah(void)
{
	return 0;
}

static inline bool odin_tune_batt_hooks_active(void)
{
	return false;
}

static inline void odin_tune_set_design_mah(u32 mah)
{
	(void)mah;
}

static inline void odin_tune_set_auto_bypass(u32 on)
{
	(void)on;
}

static inline u32 odin_tune_auto_bypass(void)
{
	return 0U;
}

static inline u32 odin_tune_take_learn_done(void)
{
	return 0U;
}

static inline bool odin_tune_trend_full(void)
{
	return false;
}

static inline bool odin_tune_batt_temp_valid(void)
{
	return false;
}

static inline bool odin_tune_counter_clamped(void)
{
	return true;
}

static inline void odin_fcc_trend_sample(u32 uv, s32 ua, u32 raw_capacity)
{
	(void)uv;
	(void)ua;
	(void)raw_capacity;
}

static inline u32 odin_tune_design_mah(void)
{
	return 0U;
}

static inline u32 odin_tune_shadow_fcc_mah(void)
{
	return 0U;
}

static inline u32 odin_tune_shadow_counter_uah(u32 raw_counter)
{
	return raw_counter;
}

static inline s32 odin_tune_dcir_for_temp_mc(s32 temp_mc)
{
	return 0;
}

static inline void odin_tune_chg_kick(void)
{
}

static inline void odin_tune_chg_stop(void)
{
}

static inline void odin_tune_chg_status(bool charging)
{
	(void)charging;
}

static inline void odin_tune_restore_cal(u32 chem, u32 fcc_mah)
{
}

static inline void odin_tune_fcc_begin(u32 chem_profile)
{
}

static inline void odin_tune_fcc_activate(u32 chem_profile)
{
}

static inline void odin_tune_fcc_reset(u32 chem_profile)
{
}

static inline bool odin_tune_fcc_is_learning(void)
{
	return false;
}

static inline void odin_tune_read_batt_telemetry(u32 *custom_mode,
						 u32 *chem_profile,
						 u32 *fcc_mah)
{
	if (custom_mode)
		*custom_mode = 0;
	if (chem_profile)
		*chem_profile = 0;
	if (fcc_mah)
		*fcc_mah = 0;
}

static inline void odin_tune_read_batt_diag(struct odin_batt_diag_resp *out)
{
	(void)out;
}

static inline void odin_tune_fcc_sample(s64 counter_uah, bool counter_valid,
					bool charging, bool is_full,
					u32 raw_capacity)
{
}

static inline bool odin_tune_soc_remap_state(u32 *custom_mode, u32 *fcc_mah,
					     u32 *chem, s32 *temp_mc)
{
	if (custom_mode)
		*custom_mode = 0;
	if (fcc_mah)
		*fcc_mah = 0;
	if (chem)
		*chem = 0;
	if (temp_mc)
		*temp_mc = 0;
	return false;
}

static inline u32 odin_tune_remap_capacity(s64 counter_uah, bool counter_valid,
					   u32 raw_capacity, u32 voltage_uv,
					   bool is_full)
{
	return raw_capacity > 100U ? 100U : raw_capacity;
}

#endif /* CONFIG_ODIN_CTRL */

#endif /* _LINUX_ODIN_TUNE_H */
