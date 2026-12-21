// SPDX-License-Identifier: GPL-2.0-only
/*
 * Project Odin — tuning actuator (Stage 3 Batch 2A + 2B + 3)
 *
 * Implements include/linux/odin_tune.h:
 *
 *   #12/#13  per-profile discrete SM8350 OPP ceilings + the perfd min-freq
 *            floor collapse, both enforced inside cpufreq_set_policy() (see
 *            drivers/cpufreq/cpufreq.c), re-evaluated by a one-shot work item
 *   #14      bwmon / memlat sampling parameters (applied dynamically at
 *            runtime by governor_bw_hwmon.c, gated on odin_tune_bwmon_tight())
 *   #16      Adreno 660 wake-up power-level bias (gated on odin_tune_profile())
 *   #26      zram lz4 lock + writeback block (gated on odin_tune_zram_no_wb()
 *            and odin_tune_lz4_locked())
 *   #31      f2fs background-GC pacing level 0..3, read once per GC cycle by
 *            fs/f2fs/gc.c via odin_tune_f2fs_gc_mode(); it can only lengthen
 *            the sleep window and never selects GC_URGENT
 *   #45      wakelock blocker enable flag, read by the matcher in
 *            drivers/base/power/wakeup.c via odin_tune_wakelock_active()
 *
 *   Batch 3 adds the battery block (#18 #20 #21 #22).  Everything there is
 *   integer-only and lock-free at the read boundary: the power_supply sysfs
 *   read path calls odin_tune_remap_capacity() on every CAPACITY get, so it
 *   must never sleep, allocate or take a mutex.
 *
 * State model: ONE packed atomic.
 *
 *   bits  0..3  profile (0..2)
 *   bits  4..9  clamps  (ODIN_CLAMP_*, 6 bits)
 *
 * Packing into a single word is what makes (profile, clamps) *coherent*: a
 * reader that does one atomic_read() can never observe a new profile paired
 * with an old clamp mask, which two independent atomics would allow.
 *
 * There is NO polling loop anywhere: odin_ctrl calls odin_tune_notify_profile()
 * once per ODIN_CMD_SET_PROFILE / ODIN_CMD_SET_CLAMPS while still holding its
 * own mutex, so the published pair is always the one that was just committed
 * and two concurrent supercalls cannot interleave into a mixed pair.
 *
 * Nothing in this file is EXPORT_SYMBOL'd.  Every consumer is built-in (=y).
 */

#include <linux/odin_ctrl.h>
#include <linux/odin_tune.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>
#include <linux/spinlock.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/power_supply.h>

/* 2S pack CV clamp region: >= 8.65 V == 4.325 V/cell taper. */
#define ODIN_DCIR_CV_UV 8650000U
#include <linux/math64.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cpu.h>
#include <linux/sched.h>
#include <linux/err.h>
#include <linux/string.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/interrupt.h>
#include <linux/irqnr.h>
#include <linux/mm.h>
#include <linux/topology.h>
#include <linux/nodemask.h>
#include <linux/memory_hotplug.h>
#include <linux/ctype.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/syscalls.h>
#include <linux/compaction.h>
#include <linux/jump_label.h>
#include <linux/sched/signal.h>
#include <linux/sched/sysctl.h>
#include <linux/cgroup.h>
#include <linux/rcupdate.h>
#include <linux/sched/task.h>
#include <linux/sched/rt.h>
#if IS_ENABLED(CONFIG_PM_SLEEP)
#include <linux/pm_wakeup.h>
#endif

/* Serializes Apex IRQ/RCU affinity state and the saved Apex globals.
 * Lock order: odin_apex_aff_lock -> cpus_read_lock -> irq_lock_sparse()
 * -> desc->lock.  Must never be taken while holding cpus_read_lock() or
 * any scheduler rq->lock. */
static DEFINE_MUTEX(odin_apex_aff_lock);

/* ------------------------------------------------------------------ */
/* Packed published state.                                             */
/* ------------------------------------------------------------------ */
#define ODIN_PUB_PROFILE_MASK  0xFU
#define ODIN_PUB_CLAMPS_MASK   0x7FU
#define ODIN_PUB_CLAMPS_SHIFT  4

#define ODIN_PUB_PACK(p, c) \
	((((u32)(c)) & ODIN_PUB_CLAMPS_MASK) << ODIN_PUB_CLAMPS_SHIFT | \
	 (((u32)(p)) & ODIN_PUB_PROFILE_MASK))

static atomic_t odin_pub_state = ATOMIC_INIT(
	ODIN_PUB_PACK(1, ODIN_CLAMP_DEFAULT));

/*
 * #45: wakelock blocker arm state, published separately from the packed
 * profile/clamps word because ODIN_CMD_WAKELOCK_CTL is an independent
 * command.  Default off: the blocker only ever engages when userspace asks.
 */
static atomic_t odin_pub_wakelock = ATOMIC_INIT(0);

/* #31: f2fs background-GC pacing level, published by ODIN_CMD_STORAGE_GC. */
static atomic_t odin_pub_f2fs_gc = ATOMIC_INIT(ODIN_F2FS_GC_CONSERVATIVE);

void odin_tune_read_state(u32 *profile, u32 *clamps)
{
	u32 v = (u32)atomic_read(&odin_pub_state);

	if (profile)
		*profile = v & ODIN_PUB_PROFILE_MASK;
	if (clamps)
		*clamps = (v >> ODIN_PUB_CLAMPS_SHIFT) & ODIN_PUB_CLAMPS_MASK;
}

u32 odin_tune_profile(void)
{
	return (u32)atomic_read(&odin_pub_state) & ODIN_PUB_PROFILE_MASK;
}

u32 odin_tune_clamps(void)
{
	return ((u32)atomic_read(&odin_pub_state) >> ODIN_PUB_CLAMPS_SHIFT) &
		   ODIN_PUB_CLAMPS_MASK;
}

/*
 * W4-1 (#61/#63): one packed snapshot (bits0..1 profile, bits8..13 clamp
 * mask) consumed by the out-of-tree msm_drm.ko display policy.  Exported
 * GPL so the module can read the live policy with no sysfs/proc/dev node
 * and no structure-layout change.
 */
u32 msm_dsi_panel_policy_state(void)
{
	return (odin_tune_profile() & 0x3U) | ((odin_tune_clamps() & 0x7FU) << 8);
}
EXPORT_SYMBOL_GPL(msm_dsi_panel_policy_state);

bool odin_tune_zram_no_wb(void)
{
	return (odin_tune_clamps() & ODIN_CLAMP_ZRAM_NO_WB) != 0;
}

bool odin_tune_lz4_locked(void)
{
	return (odin_tune_clamps() & ODIN_CLAMP_LZ4_LOCK) != 0;
}

bool odin_tune_bwmon_tight(void)
{
	return (odin_tune_clamps() & ODIN_CLAMP_BWMON_TIGHT) != 0;
}

bool odin_tune_apex(void)
{
	return (odin_tune_clamps() & ODIN_CLAMP_BENCH_APEX) != 0;
}

bool odin_tune_wakelock_active(void)
{
	return atomic_read(&odin_pub_wakelock) != 0;
}

u32 odin_tune_f2fs_gc_mode(void)
{
	return (u32)atomic_read(&odin_pub_f2fs_gc);
}

/* ------------------------------------------------------------------ */
/* W2-2 (#57): panel state for the LPM deep-sleep gate.                */
/*                                                                     */
/* Updated only from the built-in backlight class (brightness/power    */
/* transitions).  The initial value is the conservative "screen on"    */
/* state; a device whose panel driver never reaches the class simply    */
/* keeps the stock LPM behaviour.                                      */
/* ------------------------------------------------------------------ */
static atomic_t odin_pub_screen_on = ATOMIC_INIT(1);

bool odin_tune_screen_on(void)
{
	return atomic_read(&odin_pub_screen_on) != 0;
}

void odin_tune_notify_screen_on(bool on)
{
	atomic_set(&odin_pub_screen_on, on ? 1 : 0);
}

/* ------------------------------------------------------------------ */
/* W2-3 (#58): mask helper for background reclaimer kthreads.         */
/*                                                                    */
/* Under the powersave/balanced profiles narrow @node_mask to the A55  */
/* cluster (CPU0-3), intersected with the online, non-isolated CPUs;   */
/* under performance, or when that intersection is empty, copy         */
/* @node_mask unchanged.                                              */
/* ------------------------------------------------------------------ */
void odin_tune_mask_bg_kthread(struct cpumask *dst,
							   const struct cpumask *node_mask)
{
	cpumask_t little, lo;

	if (!dst || !node_mask)
		return;

	if (odin_tune_profile() == 2) {
		/* Performance profile: keep background reclaimer kthreads OFF the
		 * X1 (cpu7) so the prime core is not disturbed by background
		 * compaction/writeback, while still allowing them on the other
		 * active CPUs.  If the node only names cpu7 we honour it. */
		cpumask_t perfmask;

		cpumask_and(&perfmask, node_mask, cpu_active_mask);
		if (cpumask_test_cpu(7, &perfmask) &&
		    cpumask_weight(&perfmask) > 1)
			cpumask_clear_cpu(7, &perfmask);
		if (!cpumask_empty(&perfmask))
			cpumask_copy(dst, &perfmask);
		else
			cpumask_copy(dst, node_mask);
		return;
	}

	cpumask_clear(&lo);
	cpumask_set_cpu(0, &lo);
	cpumask_set_cpu(1, &lo);
	cpumask_set_cpu(2, &lo);
	cpumask_set_cpu(3, &lo);

	cpumask_copy(&little, node_mask);
	cpumask_and(&little, &little, cpu_active_mask);
#ifdef CONFIG_SCHED_WALT
	cpumask_andnot(&little, &little, cpu_isolated_mask);
#endif
	cpumask_and(&little, &little, &lo);

	if (!cpumask_empty(&little))
		cpumask_copy(dst, &little);
	else
		cpumask_copy(dst, node_mask);
}

/* ------------------------------------------------------------------ */
/* W2-3 (#58): one-shot IRQ affinity pass (workfn, process context).   */
/* ------------------------------------------------------------------ */
#ifdef CONFIG_SMP
static void odin_apex_irq_off_cpu7(void);
static void odin_apex_irq_restore(void);
static void odin_apex_rcu_off_cpu7(void);
static void odin_apex_rcu_restore(void);

enum odin_irq_kind {
	ODIN_IRQ_OTHER = 0,
	ODIN_IRQ_UFS,
	ODIN_IRQ_TOUCH,
	ODIN_IRQ_WIFI,
	ODIN_IRQ_SKIP,
};

/* kernel/irq/chip.c: same object irq_desc_is_chained() compares against
 * (a private helper odin_tune.c cannot include). */
extern struct irqaction chained_action;

static bool odin_name_has(const char *name, const char *sub)
{
	size_t n, i;
	const char *p;

	if (!name || !sub || !*sub)
		return false;
	n = strlen(sub);
	for (p = name; *p; p++) {
		for (i = 0; i < n; i++) {
			if (!p[i] || tolower(p[i]) != tolower(sub[i]))
				break;
		}
		if (i == n)
			return true;
	}
	return false;
}

static enum odin_irq_kind odin_irq_classify(const char *name)
{
	if (!name)
		return ODIN_IRQ_SKIP;
	if (odin_name_has(name, "arch_timer") || odin_name_has(name, "timer") ||
		odin_name_has(name, "ipi") || odin_name_has(name, "gic"))
		return ODIN_IRQ_SKIP;
	if (odin_name_has(name, "ufshcd"))
		return ODIN_IRQ_UFS;
	if (odin_name_has(name, "fts") || odin_name_has(name, "xiaomi_touch") ||
		odin_name_has(name, "goodix"))
		return ODIN_IRQ_TOUCH;
	if (odin_name_has(name, "mhi") || odin_name_has(name, "pci"))
		return ODIN_IRQ_WIFI;
	return ODIN_IRQ_OTHER;
}

static bool odin_cpu_usable(int cpu)
{
	if (!cpu_online(cpu) || !cpu_active(cpu))
		return false;
#ifdef CONFIG_SCHED_WALT
	if (cpu_isolated(cpu))
		return false;
#endif
	return true;
}

static void odin_w2_irq_affinity(void)
{
	static const int odin_ufs_order[3] = { 4, 5, 6 };
	static const int odin_touch_order[3] = { 5, 4, 6 };
	static const int odin_wifi_order[3] = { 6, 5, 4 };
	unsigned int prof = odin_tune_profile();
	unsigned int irq;

	if (odin_tune_apex()) {
		odin_apex_irq_off_cpu7();
		odin_apex_rcu_off_cpu7();
		return;
	}
	odin_apex_irq_restore();
	odin_apex_rcu_restore();

	/* Same lock order as sched_isolate_cpu(): cpus_read_lock (already held
	 * by the workfn) -> irq_lock_sparse() -> desc->lock. */
	irq_lock_sparse();
	for (irq = 0; irq < (unsigned int)nr_irqs; irq++) {
		struct irq_desc *desc;
		struct irqaction *act;
		enum odin_irq_kind kind = ODIN_IRQ_OTHER;
		bool has_touch = false, has_ufs = false, has_wifi = false;
		bool has_skip = false, any = false;
		int target = -1;
		cpumask_t mask;
		unsigned long flags;

		desc = irq_to_desc(irq);
		if (!desc)
			continue;

		raw_spin_lock_irqsave(&desc->lock, flags);
		if (!desc->action || desc->action == &chained_action ||
			!desc->irq_data.common ||
			irqd_is_per_cpu(&desc->irq_data) ||
			irqd_affinity_is_managed(&desc->irq_data) ||
			!irqd_can_balance(&desc->irq_data) ||
			!desc->irq_data.chip ||
			!desc->irq_data.chip->irq_set_affinity ||
			desc->irq_data.chip->irq_bus_lock ||
			desc->irq_data.chip->irq_bus_sync_unlock) {
			raw_spin_unlock_irqrestore(&desc->lock, flags);
			continue;
		}
		for (act = desc->action; act; act = act->next) {
			if (!act->name)
				continue;
			any = true;
			switch (odin_irq_classify(act->name)) {
			case ODIN_IRQ_UFS:
				has_ufs = true;
				break;
			case ODIN_IRQ_TOUCH:
				has_touch = true;
				break;
			case ODIN_IRQ_WIFI:
				has_wifi = true;
				break;
			case ODIN_IRQ_SKIP:
				has_skip = true;
				break;
			default:
				break;
			}
		}
		if (!any) {
			raw_spin_unlock_irqrestore(&desc->lock, flags);
			continue;
		}
		if (has_skip)
			kind = ODIN_IRQ_SKIP;
		else if (has_touch)
			kind = ODIN_IRQ_TOUCH;
		else if (has_ufs)
			kind = ODIN_IRQ_UFS;
		else if (has_wifi)
			kind = ODIN_IRQ_WIFI;
		else
			kind = ODIN_IRQ_OTHER;

		if (kind == ODIN_IRQ_OTHER) {
			/*
			 * Only rescue an "other" IRQ pinned solely to the prime core
			 * while it is meant to stay quiet (powersave/balanced).
			 */
			if (prof <= 1) {
				struct cpumask *cur =
					irq_data_get_affinity_mask(&desc->irq_data);

				if (cur && cpumask_weight(cur) == 1 &&
					cpumask_test_cpu(7, cur)) {
					int c;

					for (c = 0; c <= 3; c++) {
						if (odin_cpu_usable(c)) {
							target = c;
							break;
						}
					}
				}
			}
		} else if (kind != ODIN_IRQ_SKIP) {
			/* Staggered single-core target per class on EVERY profile;
			 * GICv3 would collapse a multi-core mask to its lowest CPU. */
			const int *order;
			int i;

			if (kind == ODIN_IRQ_TOUCH)
				order = odin_touch_order;
			else if (kind == ODIN_IRQ_UFS)
				order = odin_ufs_order;
			else
				order = odin_wifi_order;
			for (i = 0; i < 3; i++) {
				if (odin_cpu_usable(order[i])) {
					target = order[i];
					break;
				}
			}
		}

		if (target >= 0) {
			cpumask_clear(&mask);
			cpumask_set_cpu(target, &mask);
			(void)irq_set_affinity_locked(
				irq_desc_get_irq_data(desc), &mask, false);
		}
		raw_spin_unlock_irqrestore(&desc->lock, flags);
	}
	irq_unlock_sparse();
}
#else
static void odin_w2_irq_affinity(void) { }
#endif

/* ------------------------------------------------------------------ */
/* Discrete OPP ceiling table (#13).                                   */
/*                                                                     */
/* Every number is an exact OPP step from docs/stage0_baseline.txt:     */
/*   silver cpu0: ... 1401600 1497600 1612800 1708800 1804800           */
/*   gold   cpu4: ... 1996800 2112000 2227200 2342400 2419200           */
/*   prime  cpu7: ... 2265600 2380800 2496000 2592000 2688000 2764800   */
/*                2841600 (2995200 is the fused/slider maximum)         */
/* ------------------------------------------------------------------ */
static const struct odin_cpu_ceiling odin_ceiling_table[3] = {
	[0] = {
		.silver_khz = 1804800,
		.gold_khz   = 1996800,
		.prime_khz  = 2265600,
	},
	[1] = {
		.silver_khz = 1804800,
		.gold_khz   = 2342400,
		.prime_khz  = 2688000,
	},
	[2] = {
		.silver_khz = 1804800,
		.gold_khz   = 2419200,
		.prime_khz  = 2995200,
	},
};

const struct odin_cpu_ceiling *odin_tune_ceiling(u32 profile)
{
	if (profile > 2)
		profile = 1;
	return &odin_ceiling_table[profile];
}

/* ------------------------------------------------------------------ */
/* One-shot actuation work item.                                       */
/*                                                                     */
/* SM8350 has three cpufreq policies, one per cluster:                      */
/*   cluster 0 = silver, CPUs 0-3                                          */
/*   cluster 1 = gold,   CPUs 4-6                                          */
/*   cluster 2 = prime,  CPU  7                                            */
/* cpufreq_update_policy(cpu) re-evaluates the whole policy of whichever   */
/* cluster that CPU belongs to, so ONE call per cluster is enough.         */
/*                                                                         */
/* We deliberately do NOT pick a fixed leader per cluster: thermal /        */
/* core_ctl may offline CPU 4 while 5 and 6 stay online, and a fixed        */
/* leaders[] = {0,4,7} would then silently skip the entire gold policy.     */
/* Instead each cluster is scanned for its first ONLINE member.            */
/*                                                                         */
/* DECLARE_WORK() statically initialises the work item, so no runtime       */
/* INIT_WORK()/initcall is needed at all.                                  */
/* ------------------------------------------------------------------ */
static void odin_w2_rebind_bg_kthreads(void)
{
	int nid;

	for_each_online_node(nid) {
		pg_data_t *pgdat = NODE_DATA(nid);
		const struct cpumask *nm = cpumask_of_node(nid);
		cpumask_t m;
#ifdef CONFIG_MULTIPLE_KSWAPD
		int hid;
#endif

		if (!pgdat || cpumask_empty(nm))
			continue;

		if (!IS_ERR_OR_NULL(pgdat->kswapd)) {
			odin_tune_mask_bg_kthread(&m, nm);
			set_cpus_allowed_ptr(pgdat->kswapd, &m);
		}
#ifdef CONFIG_MULTIPLE_KSWAPD
		for (hid = 1; hid < MAX_KSWAPD_THREADS; hid++) {
			if (!IS_ERR_OR_NULL(pgdat->mkswapd[hid])) {
				odin_tune_mask_bg_kthread(&m, nm);
				set_cpus_allowed_ptr(pgdat->mkswapd[hid], &m);
			}
		}
#endif
#ifdef CONFIG_COMPACTION
		if (!IS_ERR_OR_NULL(pgdat->kcompactd)) {
			odin_tune_mask_bg_kthread(&m, nm);
			set_cpus_allowed_ptr(pgdat->kcompactd, &m);
		}
#endif
	}
}

static void odin_tune_workfn(struct work_struct *work)
{
	static const int clusters[3][2] = { { 0, 3 }, { 4, 6 }, { 7, 7 } };
	int i, c;

	(void)work;

	/* Resolve cached cgroup IDs outside cpus_read_lock() and before any
	 * scheduler/affinity lock is taken (process context only). */
	if (!odin_tune_cgroups_ready())
		odin_tune_resolve_cgroups();

	mutex_lock(&odin_apex_aff_lock);

	/* cpufreq_update_policy() walks per-CPU policy state; take the CPU
	 * hotplug read lock so a concurrent hotplug cannot free it underneath. */
	cpus_read_lock();
	for (i = 0; i < ARRAY_SIZE(clusters); i++) {
		for (c = clusters[i][0]; c <= clusters[i][1]; c++) {
			if (cpu_online(c)) {
				cpufreq_update_policy(c);
				break;
			}
		}
	}
	/* IRQ re-placement stays under the CPU hotplug read lock and
	 * odin_apex_aff_lock. */
	odin_w2_irq_affinity();
	cpus_read_unlock();

	/* pgdat->kswapd / mkswapd / kcompactd are guarded by the memory hotplug
	 * lock, which itself takes cpus_read_lock() -- so this must run AFTER
	 * cpus_read_unlock() to avoid a nested acquisition. */
	mem_hotplug_begin();
	odin_w2_rebind_bg_kthreads();
	mem_hotplug_done();

	mutex_unlock(&odin_apex_aff_lock);
}

static DECLARE_WORK(odin_tune_work, odin_tune_workfn);

void odin_tune_notify_profile(u32 profile, u32 clamps)
{
	/* One atomic store publishes both halves; a concurrent reader either
	 * sees the complete old pair or the complete new one. */
	atomic_set(&odin_pub_state, (int)ODIN_PUB_PACK(profile, clamps));
	schedule_work(&odin_tune_work);
}

/*
 * #45: ODIN_CMD_WAKELOCK_CTL publishes here.  Kept separate from
 * odin_tune_notify_profile() because a wakelock-filter change must not
 * trigger a cpufreq policy walk.
 */
void odin_tune_notify_wakelock(u32 active)
{
	atomic_set(&odin_pub_wakelock, active ? 1 : 0);
}

/* #31: ODIN_CMD_STORAGE_GC publishes here.  f2fs picks the new pacing up on
 * its next GC cycle; nothing is scheduled and no sysfs node is involved. */
void odin_tune_notify_f2fs_gc(u32 mode)
{
	atomic_set(&odin_pub_f2fs_gc, (int)mode);
}

/* ================================================================== */
/* Batch 3 — battery block (#18 #20 #21 #22)                           */
/*                                                                     */
/* All state below is published with atomic_t and read lock-free from  */
/* the power_supply sysfs read path.  No allocation, no sleeping, no   */
/* mutex, and no floating point anywhere.                              */
/* ================================================================== */

/* #18: live battery temperature, milli-degC.  Signed because a pack in a
 * cold car reports well below zero.  Initialised to ODIN_BATT_TEMP_INVALID
 * so an unread or broken NTC never looks like 0 degC to callers. */
static atomic_t odin_pub_batt_temp_mc = ATOMIC_INIT(ODIN_BATT_TEMP_INVALID);

/* #22: published DCIR estimate, milliohm.  Only this single value is atomic;
 * the anchor state that feeds it is a multi-field tuple and therefore lives
 * under odin_dcir_lock instead (see below). */
static atomic_t odin_pub_dcir_mohm = ATOMIC_INIT(0);
static atomic_t odin_pub_fcc_mah = ATOMIC_INIT(0);

/*
 * #20/#21: (batt_custom_mode, chem_profile) packed into ONE atomic word.
 *
 * The two values are always written together by a single
 * ODIN_CMD_BATTERY_CAL call, but they used to be separate atomics -- so a
 * reader could pair a fresh mode with a stale chemistry.  Packing them makes
 * the pair update indivisibly.  See ODIN_PACK_BATT_MODE() in odin_tune.h.
 */
static atomic_t odin_pub_batt_mode = ATOMIC_INIT(0);

/*
 * #22 — DCIR (internal resistance) anchor state.
 *
 * dV and dI are only meaningful as a PAIR taken at the same instant, so they
 * cannot be published independently through atomics: a reader racing two
 * separate loads could combine an old voltage with a new current.  The whole
 * tuple is therefore guarded by one spinlock, and the sysfs read path only
 * ever takes it for a few instructions (never sleeps).
 */
static DEFINE_SPINLOCK(odin_dcir_lock);
static u32 odin_dcir_prev_uv;
static s32 odin_dcir_prev_ua;
static u64 odin_dcir_prev_ns;
static bool odin_dcir_armed;
static bool odin_dcir_cv_frozen;   /* latched by the STATUS observer */

/*
 * #20 — capacity-learning state.
 *
 * low_ctr / peak_ctr / last_ctr only make sense together (the learned
 * capacity is peak - low), so they are guarded by odin_fcc_lock rather than
 * individual atomics.  odin_fcc_learning_flag mirrors "a cycle is in flight"
 * as a plain atomic so the read path can skip all work with one load.
 *
 *   low_ctr   lowest coulomb counter seen since the cycle began
 *   peak_ctr  highest counter seen since that low point
 *   last_ctr  most recent counter (used to detect gauge re-init)
 */
static DEFINE_SPINLOCK(odin_fcc_lock);
static s64 odin_fcc_low_ctr;
static s64 odin_fcc_peak_ctr;
static s64 odin_fcc_last_ctr;
static bool odin_fcc_low_valid;
static bool odin_fcc_learning;
static atomic_t odin_fcc_learning_flag = ATOMIC_INIT(0);

/*
 * Stage C (Task C-4): software trapezoidal coulomb integration.
 *
 * The stock k8_4500mah BMS clamps POWER_SUPPLY_PROP_CHARGE_COUNTER around
 * 4500-4600 mAh, so peak-low can never learn a larger transplanted cell.
 * Integrating CURRENT_NOW (uA, charge positive) over ktime_get_boottime_ns()
 * (which keeps counting across suspend) removes that ceiling.  The
 * accumulator is uA*ms and only whole ms are consumed per step, so the
 * sub-ms remainder stays in the anchor and nothing is lost to truncation.
 */
static s64 odin_fcc_int_ua_ms;
static u64 odin_fcc_last_ns;
static s32 odin_fcc_last_ua;
static bool odin_fcc_int_armed;
/* accumulated net-discharge time in the current window (ms) */
static u64 odin_fcc_dis_ms;
/* true when the gauge counter saturated well before the integrated charge:
 * the SOC remap must then ignore the counter entirely. */
static bool odin_counter_clamped = true;
/* Stage C (A): user-configured nominal equivalent design capacity (mAh).
 * 0 = disabled (stock behaviour).  Never hardcoded. */
static atomic_t odin_design_mah = ATOMIC_INIT(0);
static atomic_t odin_auto_bypass = ATOMIC_INIT(0);
/* 1 while the pack reports CHARGING (set from the STATUS observer).  The
 * vendor gauge reports CURRENT_NOW negative while charging (raw ADSP value,
 * no x2 / /2 in qti_battery_charger_main_k8.ko).  The integrator treats
 * -CURRENT_NOW as SIGNED net charge current: positive while charging,
 * negative while discharging. */
static atomic_t odin_chg_active = ATOMIC_INIT(0);
/* set when a learning cycle commits a plausible FCC; consumed by userspace */
static atomic_t odin_learn_done = ATOMIC_INIT(0);
/* Stage C (A): physical trend endpoint.  OCV is restored with the
 * temperature-bucketed R_dcir; a decaying current together with an OCV rate
 * far below its own running average marks the CV taper plateau.  All
 * comparisons are relative to the instance's own history — no fixed voltage,
 * current or percentage threshold. */
static atomic_t odin_trend_full = ATOMIC_INIT(0);
static s32 odin_trend_last_ua;
static u32 odin_trend_last_uv;
static u64 odin_trend_cv_ns;
static u64 odin_trend_last_ns;
static u32 odin_trend_rate_ema;
static u32 odin_trend_decay_streak;
static s32 odin_trend_peak_ua;
static u32 odin_trend_low_streak;
/* last remapped SOC (0..100), used to derive the shadow CHARGE_COUNTER */
static atomic_t odin_shadow_soc = ATOMIC_INIT(-1);
/* R_dcir(T): index = clamp(temp_mc / 10000, 0, 7) — 10 degC bins derived from
 * the temperature itself, no fixed temperature policy thresholds. */
static int odin_rdcir_tb[8];

static void odin_chg_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(odin_chg_work, odin_chg_work_fn);
static DEFINE_SPINLOCK(odin_chg_lock);
static bool odin_chg_work_on;
static s32 odin_chg_last_ua;

/* raw SOC observed at the moment the window opened; used to project the
 * integrated partial charge onto the full capacity with confidence weighting
 * (no fixed start-SOC threshold is imposed). */
static u32 odin_fcc_start_raw;
/* highest raw SOC seen in the current window (detects unplug + drain) */
static u32 odin_fcc_peak_raw;
/* Stage C UX: window-open boottime anchor + diagnostic event/commit state. */
static u64 odin_fcc_start_ns;
static u32 odin_fcc_last_event = ODIN_BATT_EV_IDLE;
static u32 odin_fcc_last_commit_mah;

/*
 * Stage C UX: lightweight wakeup source keeping the CPU awake while a
 * learning window is integrating during charging.  Gated strictly on
 * odin_fcc_learning && odin_chg_active; relaxed immediately on unplug,
 * non-learning transitions and commit.  When CONFIG_PM_SLEEP is disabled
 * this degrades to a no-op (boottime still counts across absence of
 * suspend support).
 */
#if IS_ENABLED(CONFIG_PM_SLEEP)
static struct wakeup_source *odin_fcc_ws;
static bool odin_fcc_ws_held;
#endif

#define ODIN_MSEC_NS        1000000ULL
#define ODIN_SEC_NS         1000000000ULL
#define ODIN_FCC_MAX_GAP_NS (1800ULL * 1000ULL * 1000000ULL) /* 1800 s: bounded suspend */
#define ODIN_UA_MS_PER_MAH  3600000000ULL

/* Caller holds odin_fcc_lock. */
static void odin_fcc_ws_sync_locked(void)
{
#if IS_ENABLED(CONFIG_PM_SLEEP)
	bool want = odin_fcc_learning && atomic_read(&odin_chg_active);

	if (want && !odin_fcc_ws_held) {
		odin_fcc_ws_held = true;
		if (odin_fcc_ws)
			__pm_stay_awake(odin_fcc_ws);
	} else if (!want && odin_fcc_ws_held) {
		odin_fcc_ws_held = false;
		if (odin_fcc_ws)
			__pm_relax(odin_fcc_ws);
	}
#endif
}

static void odin_fcc_ws_sync(void)
{
#if IS_ENABLED(CONFIG_PM_SLEEP)
	unsigned long flags;

	spin_lock_irqsave(&odin_fcc_lock, flags);
	odin_fcc_ws_sync_locked();
	spin_unlock_irqrestore(&odin_fcc_lock, flags);
#endif
}

#if IS_ENABLED(CONFIG_PM_SLEEP)
static int __init odin_tune_init(void)
{
	odin_fcc_ws = wakeup_source_register(NULL, "batt_learn");
	return 0;
}
late_initcall(odin_tune_init);
#endif

/* #21: debounce streak for the UVP ramp.  A single spurious low voltage read
 * must not force the reported SOC to 0 %, so the ramp only engages after
 * three consecutive samples below the soft threshold. */
static atomic_t odin_uvp_low_streak = ATOMIC_INIT(0);
/* minimum sampling interval for the UVP streak (boottime ns) */
static atomic64_t odin_uvp_last_ns = ATOMIC64_INIT(0);

/* K1: clear every physical CV-tail trend field.  Caller must hold
 * odin_fcc_lock.  Invoked on unplug, counter reset, and entering/exiting
 * learning so a stale plateau can never leak into another cycle/mode. */
static void odin_trend_reset_locked(void)
{
	atomic_set(&odin_trend_full, 0);
	odin_trend_peak_ua = 0;
	odin_trend_rate_ema = 0;
	odin_trend_last_ns = 0;
	odin_trend_last_ua = 0;
	odin_trend_last_uv = 0;
	odin_trend_decay_streak = 0;
	odin_trend_low_streak = 0;
	odin_trend_cv_ns = 0;
}

/* K2/K3: discard ONLY the current measurement window (never the learned
 * capacity and never the learning armed/chem state).  Caller holds
 * odin_fcc_lock.  Clears the integrator anchors, counter span, window
 * start/peak SOC, net-discharge time and every CV-tail trend field. */
static void odin_fcc_window_reset_locked(void)
{
	odin_fcc_low_valid = false;
	odin_fcc_start_raw = 0;
	odin_fcc_peak_raw = 0;
	odin_fcc_low_ctr = 0;
	odin_fcc_peak_ctr = 0;
	odin_fcc_last_ctr = 0;
	odin_fcc_int_ua_ms = 0;
	odin_fcc_last_ns = 0;
	odin_fcc_last_ua = 0;
	odin_fcc_int_armed = false;
	odin_fcc_dis_ms = 0;
	odin_fcc_start_ns = 0;
	odin_trend_reset_locked();
}

void odin_tune_notify_batt_temp_mc(s32 mc)
{
	atomic_set(&odin_pub_batt_temp_mc, (int)mc);
}

void odin_tune_notify_batt_temp_invalid(void)
{
	atomic_set(&odin_pub_batt_temp_mc, ODIN_BATT_TEMP_INVALID);
}

s32 odin_tune_batt_temp_mc(void)
{
	int raw = atomic_read(&odin_pub_batt_temp_mc);

	return raw == ODIN_BATT_TEMP_INVALID ? 0 : (s32)raw;
}

bool odin_tune_batt_temp_valid(void)
{
	return atomic_read(&odin_pub_batt_temp_mc) != ODIN_BATT_TEMP_INVALID;
}

bool odin_tune_counter_clamped(void)
{
	return READ_ONCE(odin_counter_clamped);
}

u32 odin_tune_dcir_mohm(void)
{
	return (u32)atomic_read(&odin_pub_dcir_mohm);
}

u32 odin_tune_real_fcc_mah(void)
{
	return (u32)atomic_read(&odin_pub_fcc_mah);
}

/*
 * Stage C-0: freeze the DCIR anchor during the constant-voltage tail.
 *
 * In CV the charger holds the pack voltage and the current decays, so dV/dI
 * is dominated by the taper, not by internal resistance; any estimate taken
 * there would drift upward every sample.  Dropping the anchor (rather than
 * zeroing the published value) keeps the last good DCIR visible and makes the
 * next non-CV step establish a fresh pair.
 */
void odin_tune_notify_batt_full(bool frozen)
{
	unsigned long flags;

	spin_lock_irqsave(&odin_dcir_lock, flags);
	odin_dcir_cv_frozen = frozen;
	if (frozen)
		odin_dcir_armed = false;
	spin_unlock_irqrestore(&odin_dcir_lock, flags);
}

static void odin_fcc_integrate(s32 ua);

void odin_tune_notify_batt_vi(u32 uV, s32 uA)
{
	unsigned long flags;
	u64 now;
	s64 d_uv, d_ua, abs_duv, abs_dua, mohm;

	/* A 2S pack lives between ~6 V empty and ~8.9 V full.  Anything far
	 * outside that window is a failed or mid-init read and must not feed
	 * the estimator, or a single 0 V sample would produce a huge dV. */
	if (uV < 4000000U || uV > 10000000U)
		return;

	/* Stage C: integrate charge from CURRENT_NOW for the software FCC
	 * learner.  Done BEFORE the CV freeze gate below, because the cycle
	 * must keep integrating through the constant-voltage tail until the
	 * pack reports Full. */
	odin_fcc_integrate(uA);

	spin_lock_irqsave(&odin_dcir_lock, flags);

	/* Stage C-0: NEVER update DCIR in the CV tail.  Two independent
	 * signals: the latched freeze from the STATUS observer, and the direct
	 * 2S high-voltage clamp region (>= 8.65 V == 4.325 V/cell taper).
	 * Either one clears the anchor and returns WITHOUT touching
	 * odin_pub_dcir_mohm, so the last good value stays visible and the
	 * next sample cannot immediately re-arm the estimator. */
	if (odin_dcir_cv_frozen || uV >= ODIN_DCIR_CV_UV) {
		odin_dcir_armed = false;
		spin_unlock_irqrestore(&odin_dcir_lock, flags);
		return;
	}

	/* Sample the clock INSIDE the lock.  Taking it before the lock would
	 * let two concurrent callers commit timestamps in the opposite order
	 * from their anchors, so a later sample could carry an earlier
	 * anchor and the 5 s window check would compare against the wrong
	 * instant.  boottime is the only clock that keeps counting across
	 * suspend: jiffies stops while the SoC sleeps, so two samples that
	 * straddle a screen-off window would look milliseconds apart and
	 * fold a whole suspend's load change into dV. */
	now = ktime_get_boottime_ns();

	/* Only compare against an anchor that is recent enough to describe the
	 * same operating point; a sample from minutes ago would fold unrelated
	 * load changes into dV. */
	if (odin_dcir_armed && now >= odin_dcir_prev_ns &&
	    now - odin_dcir_prev_ns <= 5ULL * NSEC_PER_SEC) {
		d_uv = (s64)uV - (s64)odin_dcir_prev_uv;
		d_ua = (s64)uA - (s64)odin_dcir_prev_ua;

		abs_duv = d_uv < 0 ? -d_uv : d_uv;
		abs_dua = d_ua < 0 ? -d_ua : d_ua;

		/*
		 * Linux power_supply convention on this pack: charging is
		 * NEGATIVE current, discharging POSITIVE.  With
		 * V = OCV - I_disch * R, a discharge-current increase (d_ua > 0)
		 * must DROP the terminal voltage (d_uv < 0), and a
		 * charge-current increase (d_ua < 0) must RAISE it (d_uv > 0).
		 * So a real ohmic event makes dV and dI move in OPPOSITE
		 * directions.  Same-sign pairs are two unrelated events and are
		 * skipped.  (The old test required the same sign and therefore
		 * rejected every genuine step on this gauge.)
		 */
		if (abs_dua >= (s64)ODIN_DCIR_MIN_STEP_MA * 1000LL &&
		    ((d_uv > 0 && d_ua < 0) || (d_uv < 0 && d_ua > 0))) {
			mohm = div64_s64(abs_duv * 1000LL, abs_dua);

			if (mohm >= 10 && mohm <= ODIN_DCIR_MAX_MOHM) {
				int cur = atomic_read(&odin_pub_dcir_mohm);
				/* 1/4-weight IIR: individual steps are noisy, so
				 * smooth instead of jumping to each new value. */
				int next = (cur > 0) ?
					(int)((cur * 3 + (int)mohm) / 4) :
					(int)mohm;
				int traw = atomic_read(&odin_pub_batt_temp_mc);

				/* K5: never file an invalid NTC sample into
				 * tb[0]; skip the bucket update only. */
				if (traw != ODIN_BATT_TEMP_INVALID) {
					int tb = traw / 10000;
					int old;

					if (tb < 0)
						tb = 0;
					if (tb > 7)
						tb = 7;
					old = READ_ONCE(odin_rdcir_tb[tb]);
					WRITE_ONCE(odin_rdcir_tb[tb],
						   (old <= 0) ? (int)mohm :
						   (old * 3 + (int)mohm) / 4);
				}

				atomic_set(&odin_pub_dcir_mohm, next);
			}
		}
	}

	odin_dcir_prev_uv = uV;
	odin_dcir_prev_ua = uA;
	odin_dcir_prev_ns = now;
	odin_dcir_armed = true;

	spin_unlock_irqrestore(&odin_dcir_lock, flags);
}

/*
 * #20 — capacity learning.
 *
 * Every entry point takes odin_fcc_lock with spin_lock_irqsave and never
 * sleeps, so the whole lifecycle is safe from the power_supply sysfs read
 * path (which may run with interrupts disabled).
 *
 * The learned capacity is the charge accepted between the lowest coulomb
 * counter seen in the cycle and the highest counter reached at full:
 *
 *     real_fcc = peak_ctr - low_ctr
 *
 * Using peak rather than last matters: a pack can hit 100 %, sag below it,
 * and recover, and the last sample would then under-report the capacity.
 *
 * State machine (all transitions under odin_fcc_lock):
 *
 *   mode 0  off        stock pack; remap disabled; fcc forgotten
 *   mode 1  active     remap enabled using the learned fcc
 *   mode 2  learning   accumulating; remap DISABLED while learning
 *
 *   0 --reset--> 0       1 --activate--> 1      2 --is_full--> 1 (or 0)
 *   any --begin--> 2
 */
void odin_tune_fcc_begin(u32 chem_profile)
{
	unsigned long flags;

	chem_profile &= 0xFFU;

	spin_lock_irqsave(&odin_fcc_lock, flags);

	/*
	 * IDEMPOTENT ARM.  If a cycle is already running, keep every counter
	 * it has collected and only refresh the chemistry.  Arming twice in a
	 * row (e.g. a userspace retry) must never wipe a measurement that is
	 * half way through a charge.
	 */
	if (odin_fcc_learning) {
		atomic_set_release(&odin_pub_batt_mode,
				   ODIN_PACK_BATT_MODE(2U, chem_profile));
		odin_fcc_ws_sync_locked();
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}

	/* Reset only this cycle's accumulators.  The previously learned
	 * odin_pub_fcc_mah is deliberately PRESERVED: cancelling learning by
	 * switching back to activate (mode 1) must never lose a good value. */
	odin_fcc_window_reset_locked();
	odin_fcc_learning = true;
	atomic_set(&odin_fcc_learning_flag, 1);
	atomic_set(&odin_learn_done, 0);
	odin_trend_reset_locked();
	odin_fcc_last_event = ODIN_BATT_EV_ARMED;
	atomic_set_release(&odin_pub_batt_mode,
			   ODIN_PACK_BATT_MODE(2U, chem_profile));
	atomic_set(&odin_uvp_low_streak, 0);
	odin_fcc_ws_sync_locked();

	spin_unlock_irqrestore(&odin_fcc_lock, flags);
}

/*
 * Stop learning, keep the learned capacity, and put the remap in the "use
 * it" state (mode 1).  This is what ODIN_CMD_BATTERY_CAL arg0=1 does.
 */
void odin_tune_fcc_activate(u32 chem_profile)
{
	unsigned long flags;

	chem_profile &= 0xFFU;

	spin_lock_irqsave(&odin_fcc_lock, flags);
	odin_fcc_window_reset_locked();
	odin_fcc_learning = false;
	atomic_set(&odin_fcc_learning_flag, 0);
	odin_fcc_last_event = ODIN_BATT_EV_IDLE;
	/* odin_pub_fcc_mah is deliberately PRESERVED here. */
	atomic_set_release(&odin_pub_batt_mode,
			   ODIN_PACK_BATT_MODE(1U, chem_profile));
	odin_fcc_ws_sync_locked();
	spin_unlock_irqrestore(&odin_fcc_lock, flags);
}

/*
 * Drop the cycle AND forget the learned capacity (mode 0).  Used when
 * userspace puts BATTERY_CAL back to 0, so a stale half-finished cycle can
 * never surprise the next user with a value derived from old data.
 */
void odin_tune_fcc_reset(u32 chem_profile)
{
	unsigned long flags;

	chem_profile &= 0xFFU;

	spin_lock_irqsave(&odin_fcc_lock, flags);
	odin_fcc_window_reset_locked();
	odin_fcc_learning = false;
	atomic_set(&odin_fcc_learning_flag, 0);
	atomic_set(&odin_pub_fcc_mah, 0);
	atomic_set(&odin_uvp_low_streak, 0);
	atomic_set(&odin_learn_done, 0);
	odin_fcc_last_event = ODIN_BATT_EV_IDLE;
	odin_fcc_last_commit_mah = 0;
	atomic_set_release(&odin_pub_batt_mode,
			   ODIN_PACK_BATT_MODE(0U, chem_profile));
	odin_fcc_ws_sync_locked();
	spin_unlock_irqrestore(&odin_fcc_lock, flags);
}

/* #20: true while a learning cycle is in flight. */
bool odin_tune_fcc_is_learning(void)
{
	return atomic_read(&odin_fcc_learning_flag) != 0;
}

/*
 * #20/#21: read the (mode, chem, learned capacity) triple under ONE lock
 * acquisition.  A caller can therefore never observe a mode that disagrees
 * with the chemistry or the capacity next to it.
 */
void odin_tune_read_batt_telemetry(u32 *custom_mode, u32 *chem_profile,
				   u32 *fcc_mah)
{
	unsigned long flags;
	int packed;
	u32 fcc;

	spin_lock_irqsave(&odin_fcc_lock, flags);
	packed = atomic_read(&odin_pub_batt_mode);
	fcc = (u32)atomic_read(&odin_pub_fcc_mah);
	spin_unlock_irqrestore(&odin_fcc_lock, flags);

	if (custom_mode)
		*custom_mode = ODIN_UNPACK_BATT_MODE(packed);
	if (chem_profile)
		*chem_profile = ODIN_UNPACK_CHEM_PROFILE(packed);
	if (fcc_mah)
		*fcc_mah = fcc;
}

/* Stage C UX: fixed-size battery-learning diagnostic snapshot. */
void odin_tune_read_batt_diag(struct odin_batt_diag_resp *out)
{
	unsigned long flags;
	u64 now;

	if (!out)
		return;

	memset(out, 0, sizeof(*out));
	spin_lock_irqsave(&odin_fcc_lock, flags);
	now = ktime_get_boottime_ns();
	out->abi_version = ODIN_CTRL_ABI_VERSION;
	out->learning = odin_fcc_learning ? 1U : 0U;
	out->low_valid = odin_fcc_low_valid ? 1U : 0U;
	out->start_raw = odin_fcc_start_raw;
	out->peak_raw = odin_fcc_peak_raw;
	if (odin_fcc_int_ua_ms > 0)
		out->int_mah = (u32)div64_u64((u64)odin_fcc_int_ua_ms,
					      ODIN_UA_MS_PER_MAH);
	out->elapsed_sec = (odin_fcc_low_valid && odin_fcc_start_ns &&
			    now > odin_fcc_start_ns) ?
		(u32)div64_u64(now - odin_fcc_start_ns, ODIN_SEC_NS) : 0U;
	out->cv_hold_sec = (odin_trend_cv_ns && now > odin_trend_cv_ns) ?
		(u32)div64_u64(now - odin_trend_cv_ns, ODIN_SEC_NS) : 0U;
	out->trend_full = atomic_read(&odin_trend_full) ? 1U : 0U;
	out->chg_active = atomic_read(&odin_chg_active) ? 1U : 0U;
	out->counter_clamped = READ_ONCE(odin_counter_clamped) ? 1U : 0U;
	out->last_event = odin_fcc_last_event;
	out->peak_chg_ua = odin_trend_peak_ua;
	out->last_chg_ua = odin_trend_last_ua;
	out->last_uv = odin_trend_last_uv;
	out->last_commit_mah = odin_fcc_last_commit_mah;
	spin_unlock_irqrestore(&odin_fcc_lock, flags);
}

/*
 * #20 — feed one observation.  Called from the power_supply sysfs read path,
 * hence the lock-free fast path: one atomic load decides whether any work is
 * needed at all, which is the case 100 % of the time on a stock pack.
 *
 * @counter_uah    live POWER_SUPPLY_PROP_CHARGE_COUNTER (uAh)
 * @counter_valid  false when that read failed.  Genuine 0 uAh must be
 *                 distinguishable from "we could not read the gauge".
 * @charging       pack is taking charge
 * @is_full        driver reported STATUS == Full (or, ONLY while learning,
 *                 the strictly validated physical CV-tail endpoint)
 * @raw_capacity   raw driver CAPACITY, 0..100
 *
 * Auto-commit happens ONLY on is_full.  A raw capacity >= 100 is NOT enough:
 * it is a rounded display value that can be reached before the pack is
 * actually full, which would latch a cycle at the wrong moment.
 */
void odin_tune_fcc_sample(s64 counter_uah, bool counter_valid, bool charging,
			  bool is_full, u32 raw_capacity)
{
	unsigned long flags;

	/* Stage C: the learning cycle no longer requires a valid gauge
	 * counter -- charge is integrated in software from CURRENT_NOW. */
	if (!atomic_read(&odin_fcc_learning_flag))
		return;

	spin_lock_irqsave(&odin_fcc_lock, flags);

	if (!odin_fcc_learning) {
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}

	/* K3.3: obvious discharge while a window is open -- raw SOC fell
	 * below the window start, or fell >= 5 % from the window peak
	 * (unplug + drain + replug) -- discards the whole window so the
	 * discharge/recharge is never double-counted. */
	if (odin_fcc_low_valid &&
	    (raw_capacity < odin_fcc_start_raw ||
	     (odin_fcc_peak_raw >= 5U &&
	      raw_capacity + 5U <= odin_fcc_peak_raw))) {
		odin_fcc_window_reset_locked();
		odin_fcc_last_event = ODIN_BATT_EV_DISCHARGE_RESET;
	}

	if (!(charging || is_full)) {
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}

	/* Arming while already full has nothing to anchor to: discard any
	 * charge accumulated so far so a floating-current tail can never be
	 * merged into the next window. */
	if (!odin_fcc_low_valid && is_full) {
		odin_fcc_window_reset_locked();
		odin_fcc_last_event = ODIN_BATT_EV_WAITING_LOW_SOC;
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}

	/* A counter that jumps DOWN by more than 0.5 Ah means the gauge was
	 * re-initialised (or the pack swapped): restart both the counter span
	 * and the software integrator instead of comparing two series that
	 * have different origins. */
	if (counter_valid && counter_uah >= 0 && odin_fcc_last_ctr > 0 &&
	    counter_uah + 500LL * 1000LL < odin_fcc_last_ctr) {
		odin_fcc_window_reset_locked();
		odin_fcc_last_event = ODIN_BATT_EV_COUNTER_JUMP_RESET;
	}

	/* The window opens on the first non-full charging sample and then
	 * keeps integrating across 100 % CV until STATUS == Full.  A TRUE
	 * full-capacity cycle must start near empty: learning from 60 % would
	 * otherwise publish "charge from 60 % to full" as the cell capacity. */
	if (!odin_fcc_low_valid) {
		odin_fcc_low_valid = true;
		odin_fcc_start_raw = raw_capacity;
		odin_fcc_peak_raw = raw_capacity;
		odin_fcc_dis_ms = 0;
		odin_fcc_start_ns = ktime_get_boottime_ns();
		odin_fcc_last_event = ODIN_BATT_EV_INTEGRATING;
	}
	if (odin_fcc_low_valid && raw_capacity > odin_fcc_peak_raw)
		odin_fcc_peak_raw = raw_capacity;

	/* Counter tracking is kept ONLY to detect whether the gauge counter
	 * saturates early (the k8_4500mah clamp).  It never derives the
	 * learned capacity anymore. */
	if (counter_valid && counter_uah >= 0) {
		if (odin_fcc_last_ctr == 0 || counter_uah < odin_fcc_low_ctr)
			odin_fcc_low_ctr = counter_uah;
		if (counter_uah > odin_fcc_peak_ctr)
			odin_fcc_peak_ctr = counter_uah;
		odin_fcc_last_ctr = counter_uah;
	}

	/* Stage C.1: the only endpoint is a real full signal (STATUS == Full
	 * or, while learning, the strictly validated physical CV endpoint). */
	if (is_full && odin_fcc_low_valid) {
		u32 chem = ODIN_UNPACK_CHEM_PROFILE(
				atomic_read(&odin_pub_batt_mode));
		u64 mah64 = 0;
		u64 span = 0;
		bool clamped;
		u32 start_raw = odin_fcc_start_raw;
		u32 span_pct = (start_raw < 100U) ? (100U - start_raw) : 0U;
		/* K2.2/K2.3: a window that started above 80 % (span < 20 %)
		 * or spans < 15 % cannot learn a real FCC.  Never wedge
		 * mode=2 with learning=false: keep learning armed, reset
		 * only this window, and preserve the previous learned FCC. */
		bool short_span = (start_raw > 80U) || (start_raw >= 95U) ||
				  (span_pct < 15U);
		int old;

		if (odin_fcc_int_ua_ms > 0)
			mah64 = div64_u64((u64)odin_fcc_int_ua_ms,
					  ODIN_UA_MS_PER_MAH);
		if (odin_fcc_peak_ctr > odin_fcc_low_ctr)
			span = (u64)(odin_fcc_peak_ctr - odin_fcc_low_ctr);

		/* If the gauge sat well below the integrated capacity, the
		 * counter is clamped -> SOC remap must ignore it. */
		clamped = !counter_valid || mah64 == 0 ||
			  span < (mah64 * 100ULL * 95ULL / 100ULL);

		if (short_span) {
			/*
			 * K2: a window that started near full cannot learn a
			 * real FCC.  Never wedge mode=2 with learning=false:
			 * keep learning armed, reset only this window, and
			 * preserve the previous learned odin_pub_fcc_mah.
			 */
			odin_fcc_window_reset_locked();
			odin_fcc_last_event = ODIN_BATT_EV_SHORT_SPAN_RESET;
			atomic_set_release(&odin_pub_batt_mode,
					   ODIN_PACK_BATT_MODE(2U, chem));
			spin_unlock_irqrestore(&odin_fcc_lock, flags);
			return;
		}

		old = atomic_read(&odin_pub_fcc_mah);
		/*
		 * K2.3: extrapolate only when start_raw <= 80 (span >= 20 %).
		 *   - start_raw <= 10  : near-complete 0->100 cycle, use raw
		 *                        integral directly (no amplification of
		 *                        the bottom-of-curve error).
		 *   - 10 < start <= 80 : project to 100 % and, when an old
		 *                        valid FCC exists, blend by span weight.
		 *   - start > 80       : no extrapolation, use raw integral.
		 */
		if (mah64 > 0 && start_raw <= 80U) {
			if (start_raw <= 10U) {
				/* raw integral already covers the whole span */
			} else {
				u64 est = div64_u64(mah64 * 100ULL,
						    (u64)(100U - start_raw));
				if (old >= ODIN_FCC_MIN_MAH &&
				    old <= ODIN_FCC_MAX_MAH)
					est = div64_u64((u64)old *
							(100ULL - span_pct) +
							est * span_pct, 100ULL);
				mah64 = est;
			}
		}

		odin_fcc_learning = false;
		odin_fcc_window_reset_locked();
		atomic_set(&odin_fcc_learning_flag, 0);

		if (mah64 >= ODIN_FCC_MIN_MAH &&
		    mah64 <= ODIN_FCC_MAX_MAH) {
			WRITE_ONCE(odin_counter_clamped, clamped);
			atomic_set(&odin_pub_fcc_mah, (int)(u32)mah64);
			atomic_set(&odin_learn_done, 1);
			odin_fcc_last_commit_mah = (u32)mah64;
			odin_fcc_last_event = ODIN_BATT_EV_COMMITTED;
			atomic_set_release(&odin_pub_batt_mode,
					   ODIN_PACK_BATT_MODE(1U, chem));
		} else {
			WRITE_ONCE(odin_counter_clamped, true);
			atomic_set(&odin_pub_fcc_mah, 0);
			odin_fcc_last_commit_mah = 0;
			odin_fcc_last_event = ODIN_BATT_EV_REJECTED_RANGE;
			atomic_set_release(&odin_pub_batt_mode,
					   ODIN_PACK_BATT_MODE(0U, chem));
		}
		odin_fcc_ws_sync_locked();
	}

	spin_unlock_irqrestore(&odin_fcc_lock, flags);
}

/* Stage C: trapezoidal charge integrator, called from the VI sampling edge.
 * Must run OUTSIDE odin_dcir_lock; it takes odin_fcc_lock and samples the
 * boottime clock INSIDE the lock (never accept a caller timestamp: a stale
 * caller could otherwise rewind odin_fcc_last_ns). */
static void odin_fcc_integrate(s32 ua)
{
	unsigned long flags;
	u64 now, elapsed, ms;
	s64 avg, delta;
	s32 chg_ua;

	if (!atomic_read(&odin_fcc_learning_flag))
		return;

	spin_lock_irqsave(&odin_fcc_lock, flags);
	if (!odin_fcc_learning) {
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}
	if (!odin_fcc_low_valid) {
		odin_fcc_last_event = ODIN_BATT_EV_WAITING_LOW_SOC;
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}

	now = ktime_get_boottime_ns();
	/* Linux power_supply convention: charging is NEGATIVE, discharging
	 * POSITIVE.  chg_ua is signed net charge current: >0 charging, <0
	 * discharging.  It is integrated with its sign so a weak port or an
	 * unplug subtracts from the accumulated window (clamped at 0) instead
	 * of double-counting the same charge on the next plug-in. */
	chg_ua = -ua;

	if (!odin_fcc_int_armed) {
		odin_fcc_int_armed = true;
		odin_fcc_last_ns = now;
		odin_fcc_last_ua = chg_ua;
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}

	/* Clock anomaly / rollback: discard the sample without moving the
	 * anchor backwards. */
	if (now <= odin_fcc_last_ns) {
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}

	elapsed = now - odin_fcc_last_ns;
	/* Screen-off suspend gap: boottime keeps counting.  Up to 1800 s is
	 * integrated with bounded average current; a gap beyond that (or an
	 * unplugged interval) re-anchors and abandons only this segment, it
	 * never clears the whole cycle. */
	if (elapsed > ODIN_FCC_MAX_GAP_NS) {
		odin_fcc_last_ns = now;
		odin_fcc_last_ua = chg_ua;
		odin_fcc_last_event = ODIN_BATT_EV_GAP_REANCHOR;
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}

	ms = elapsed / ODIN_MSEC_NS;
	if (ms == 0) {
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}
	/* consume only whole ms; the sub-ms remainder stays in the anchor */
	odin_fcc_last_ns += ms * ODIN_MSEC_NS;

	avg = ((s64)odin_fcc_last_ua + (s64)chg_ua) / 2;
	delta = avg * (s64)ms;
	if (delta >= 0) {
		odin_fcc_int_ua_ms += delta;
		odin_fcc_dis_ms = 0;
	} else {
		odin_fcc_int_ua_ms += delta;
		if (odin_fcc_int_ua_ms < 0)
			odin_fcc_int_ua_ms = 0;
		odin_fcc_dis_ms += ms;
		/* Sustained net discharge (or full integral regression):
		 * restart the window start so discharge + recharge is never
		 * counted twice.  The next charging sample opens a fresh
		 * window at the then-current raw SOC. */
		if (odin_fcc_int_ua_ms <= 0 || odin_fcc_dis_ms >= 5000ULL) {
			odin_fcc_window_reset_locked();
			odin_fcc_last_event = ODIN_BATT_EV_DISCHARGE_RESET;
		}
	}
	odin_fcc_last_ua = chg_ua;

	spin_unlock_irqrestore(&odin_fcc_lock, flags);
}

/* Stage C background work need: learning or any background charge-control
 * policy (limit / bypass / auto_bypass / watt ceiling). */
static bool odin_chg_bg_needed(void)
{
	return atomic_read(&odin_fcc_learning_flag) != 0 ||
	       odin_charge_bg_need();
}

/* Stage C (A): charging-only active sampler.
 *
 * Runs ONLY while the pack reports CHARGING AND a background need exists.
 * Cadence is derived from the observed |dI| (clamped to 1000..5000 ms) so
 * no fixed operating threshold encodes a battery policy.  On unplug the
 * work is cancelled and never reschedules: zero standby wakeups.
 */
static void odin_chg_work_fn(struct work_struct *work)
{
	struct power_supply *psy;
	union power_supply_propval c, v, st, capv;
	s32 ua = 0, d;
	u32 dma, interval_ms = 0;
	bool charging = false;
	bool again = false;
	unsigned long flags;
	int ret;

	psy = power_supply_get_by_name("battery");
	if (!psy) {
		spin_lock_irqsave(&odin_chg_lock, flags);
		odin_chg_work_on = false;
		spin_unlock_irqrestore(&odin_chg_lock, flags);
		return;
	}

	if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_STATUS, &st))
		charging = (st.intval == POWER_SUPPLY_STATUS_CHARGING);

	atomic_set(&odin_chg_active, charging ? 1 : 0);
	odin_fcc_ws_sync();

	if (charging) {
		/* Native power_supply path only (never filp_open in kworker). */
		if (odin_charge_bg_need()) {
			s32 want_ua = 0;

			/* Confirm the background clamp was not drifted by
			 * mi_thermald/powerkeeper; pull it back natively. */
			if (odin_charge_bg_target_ua(&want_ua)) {
				union power_supply_propval cc;

				if (!power_supply_get_property(psy,
					POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
					&cc) && cc.intval != want_ua) {
					cc.intval = want_ua;
					(void)power_supply_set_property(psy,
						POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
						&cc);
				}
			}
			odin_charge_bg_apply();
		}

		ret = power_supply_get_property(psy,
						POWER_SUPPLY_PROP_CURRENT_NOW,
						&c);
		if (ret == 0)
			ret = power_supply_get_property(psy,
					POWER_SUPPLY_PROP_VOLTAGE_NOW, &v);
		if (ret == 0 && v.intval > 0) {
			u32 raw_cap = 0;
			bool cap_ok = false;

			if (!power_supply_get_property(psy,
					POWER_SUPPLY_PROP_CAPACITY, &capv) &&
			    capv.intval >= 0 && capv.intval <= 100) {
				raw_cap = (u32)capv.intval;
				cap_ok = true;
			}
			ua = c.intval;
			if (cap_ok)
				odin_fcc_trend_sample((u32)v.intval, ua,
						      raw_cap);
			odin_fcc_integrate(ua);
			/* interval shrinks as |dI| grows; unit is ms */
			d = ua - odin_chg_last_ua;
			dma = (u32)((d < 0 ? -d : d) / 1000);
			interval_ms = 2000U / (1U + dma / 100U);
			if (interval_ms < 1000U)
				interval_ms = 1000U;
			if (interval_ms > 5000U)
				interval_ms = 5000U;
			odin_chg_last_ua = ua;
			again = true;
		}
	}
	power_supply_put(psy);

	spin_lock_irqsave(&odin_chg_lock, flags);
	if (again && odin_chg_work_on && odin_chg_bg_needed())
		schedule_delayed_work(&odin_chg_work,
				      msecs_to_jiffies(interval_ms));
	else
		odin_chg_work_on = false;
	spin_unlock_irqrestore(&odin_chg_lock, flags);
}

void odin_tune_chg_kick(void)
{
	unsigned long flags;

	/* Discharging / unplugged: zero background wakeups.  Only a charging
	 * state with a real background need may arm the sampler. */
	if (!odin_chg_bg_needed() || !atomic_read(&odin_chg_active))
		return;
	spin_lock_irqsave(&odin_chg_lock, flags);
	if (!odin_chg_work_on) {
		odin_chg_work_on = true;
		schedule_delayed_work(&odin_chg_work, 0);
	}
	spin_unlock_irqrestore(&odin_chg_lock, flags);
}

void odin_tune_chg_stop(void)
{
	unsigned long flags, fflags;
	bool pending;

	atomic_set(&odin_chg_active, 0);
	/* K1.2: unplug / non-charging must clear every CV-tail trend field
	 * and drop the integrator anchor so an unplugged gap can never be
	 * interpolated into the next charging session. */
	spin_lock_irqsave(&odin_fcc_lock, fflags);
	odin_trend_reset_locked();
	odin_fcc_last_ns = 0;
	odin_fcc_last_ua = 0;
	odin_fcc_int_armed = false;
	odin_fcc_last_event = ODIN_BATT_EV_UNPLUGGED;
	odin_fcc_ws_sync_locked();
	spin_unlock_irqrestore(&odin_fcc_lock, fflags);
	spin_lock_irqsave(&odin_chg_lock, flags);
	pending = odin_chg_work_on;
	odin_chg_work_on = false;
	spin_unlock_irqrestore(&odin_chg_lock, flags);
	if (pending)
		cancel_delayed_work(&odin_chg_work);
}

void odin_tune_chg_status(bool charging)
{
	if (charging) {
		atomic_set(&odin_chg_active, 1);
		odin_fcc_ws_sync();
		odin_tune_chg_kick();
	} else {
		odin_tune_chg_stop();
	}
}

void odin_tune_restore_cal(u32 chem, u32 fcc_mah)
{
	unsigned long flags;

	if (chem > 2U || fcc_mah < ODIN_FCC_MIN_MAH ||
	    fcc_mah > ODIN_FCC_MAX_MAH)
		return;
	spin_lock_irqsave(&odin_fcc_lock, flags);
	odin_fcc_window_reset_locked();
	odin_fcc_learning = false;
	atomic_set(&odin_fcc_learning_flag, 0);
	atomic_set(&odin_pub_fcc_mah, (int)fcc_mah);
	odin_fcc_last_event = ODIN_BATT_EV_RESTORED;
	atomic_set_release(&odin_pub_batt_mode,
			   ODIN_PACK_BATT_MODE(1U, chem));
	odin_fcc_ws_sync_locked();
	spin_unlock_irqrestore(&odin_fcc_lock, flags);
	/* Never raise odin_learn_done here: it is the one-shot JUST-LEARNED
	 * edge consumed by GET_STATUS auto-bypass.  A boot-time restore must
	 * not look like a fresh learning completion. */
}

void odin_tune_set_design_mah(u32 mah)
{
	atomic_set(&odin_design_mah, (int)mah);
}

u32 odin_tune_design_mah(void)
{
	return (u32)atomic_read(&odin_design_mah);
}

void odin_tune_set_auto_bypass(u32 on)
{
	atomic_set(&odin_auto_bypass, on ? 1 : 0);
}

u32 odin_tune_auto_bypass(void)
{
	return atomic_read(&odin_auto_bypass) ? 1U : 0U;
}

u32 odin_tune_take_learn_done(void)
{
	return (u32)atomic_xchg(&odin_learn_done, 0);
}

bool odin_tune_trend_full(void)
{
	return atomic_xchg(&odin_trend_full, 0) != 0;
}

/*
 * K1: strictly physical CV-tail endpoint detector.
 *
 * Only evaluated while a learning cycle is active; normal mode 1 never uses
 * it to rewrite the SOC remap.  It never triggers on dv == 0 or on a few
 * short current drops: ALL of the following must hold continuously for
 * >= 60 s (boottime clock):
 *   - 2S pack at CV high voltage: chem 1 (Si-C) >= 8.65 V, others >= 8.70 V
 *   - raw_capacity >= 95 %
 *   - true charge current magnitude < 300 mA and < peak / 10
 */
void odin_fcc_trend_sample(u32 uv, s32 ua, u32 raw_capacity)
{
	s32 chg_ua, peak;
	u64 now;
	u32 chem, cv_uv;
	unsigned long flags;

	if (!atomic_read(&odin_fcc_learning_flag))
		return;
	chg_ua = -ua;
	if (chg_ua <= 0)
		return;
	now = ktime_get_boottime_ns();

	spin_lock_irqsave(&odin_fcc_lock, flags);
	if (!odin_fcc_learning) {
		spin_unlock_irqrestore(&odin_fcc_lock, flags);
		return;
	}
	if (chg_ua > odin_trend_peak_ua)
		odin_trend_peak_ua = chg_ua;
	peak = odin_trend_peak_ua;
	chem = ODIN_UNPACK_CHEM_PROFILE(atomic_read(&odin_pub_batt_mode));
	cv_uv = (chem == 1U) ? 8650000U : 8700000U;

	if (uv >= cv_uv && raw_capacity >= 95U &&
	    chg_ua < 300000 && peak > 0 &&
	    (s64)chg_ua * 10LL < (s64)peak) {
		odin_fcc_last_event = ODIN_BATT_EV_CV_HOLD;
		if (odin_trend_cv_ns == 0) {
			odin_trend_cv_ns = now;
		} else if (now > odin_trend_cv_ns &&
			   now - odin_trend_cv_ns >= 60ULL * 1000000000ULL) {
			atomic_set(&odin_trend_full, 1);
		}
	} else {
		odin_trend_cv_ns = 0;
	}

	odin_trend_last_ua = chg_ua;
	odin_trend_last_uv = uv;
	odin_trend_last_ns = now;
	spin_unlock_irqrestore(&odin_fcc_lock, flags);
}

u32 odin_tune_shadow_fcc_mah(void)
{
	return (u32)atomic_read(&odin_pub_fcc_mah);
}

/* Stage C (A): shadow remaining charge.  Returns raw when the custom mode is
 * off or no usable SOC has been produced yet. */
u32 odin_tune_shadow_counter_uah(u32 raw_counter)
{
	u32 fcc = (u32)atomic_read(&odin_pub_fcc_mah);
	int soc = atomic_read(&odin_shadow_soc);

	if (odin_tune_design_mah() == 0U || fcc == 0U || soc < 0)
		return raw_counter;
	return (u32)((u64)fcc * 1000ULL * (u32)soc / 100ULL);
}

/* Temperature-bucketed DCIR lookup; falls back to the global estimate.
 * K5: an invalid NTC sentinel (or out-of-band value) must never enter
 * tb[0]; it bypasses the table entirely. */
s32 odin_tune_dcir_for_temp_mc(s32 temp_mc)
{
	int tb, v;

	if (temp_mc == ODIN_BATT_TEMP_INVALID ||
	    temp_mc < -40000 || temp_mc > 120000)
		return (s32)atomic_read(&odin_pub_dcir_mohm);
	tb = temp_mc / 10000;
	if (tb < 0)
		tb = 0;
	if (tb > 7)
		tb = 7;
	v = READ_ONCE(odin_rdcir_tb[tb]);
	if (v > 0)
		return (s32)v;
	return (s32)atomic_read(&odin_pub_dcir_mohm);
}

/* #20: true while any of the battery hooks has work to do.  Lets the sysfs
 * read path short-circuit with a single atomic load on a stock pack. */
bool odin_tune_batt_hooks_active(void)
{
	return ODIN_UNPACK_BATT_MODE(atomic_read(&odin_pub_batt_mode)) != 0U ||
	       atomic_read(&odin_fcc_learning_flag) != 0;
}

bool odin_tune_soc_remap_state(u32 *custom_mode, u32 *fcc_mah, u32 *chem,
			       s32 *temp_mc)
{
	/*
	 * Mode FIRST, with acquire semantics.  The publishing side writes
	 * fcc and then publishes the mode with release, so an acquiring read
	 * of mode == 1 on ARM64 is guaranteed to pair with the fcc that was
	 * written just before it -- otherwise this could observe mode == 1
	 * together with the previous (or zero) fcc.
	 */
	int packed = atomic_read_acquire(&odin_pub_batt_mode);
	u32 mode = ODIN_UNPACK_BATT_MODE(packed);
	u32 fcc = (u32)atomic_read(&odin_pub_fcc_mah);

	if (custom_mode)
		*custom_mode = mode;
	if (fcc_mah)
		*fcc_mah = fcc;
	if (chem)
		*chem = ODIN_UNPACK_CHEM_PROFILE(packed);
	if (temp_mc)
		*temp_mc = odin_tune_batt_temp_mc();

	/*
	 * mode == 1 ONLY.  While a cycle is learning (mode 2) the remap stays
	 * off, and it switches itself on the moment the auto-commit flips the
	 * mode to 1.  A stock pack is mode 0 and is never touched.
	 */
	return mode == 1U && fcc >= ODIN_FCC_MIN_MAH &&
	       fcc <= ODIN_FCC_MAX_MAH;
}

/*
 * #21 — report a SOC that reaches 0 % before the protection board cuts the
 * pack, so Android performs a clean shutdown instead of being killed by an
 * abrupt UVP event mid-write (which is what corrupts f2fs).
 *
 * Two mechanisms, both integer-only:
 *
 *   1. True coulomb ratio.  When the coulomb counter is available the SOC is
 *      charge / real_fcc rather than whatever the gauge was calibrated for.
 *      This is what removes the "stuck at 1 %" cliff on a transplanted cell.
 *
 *   2. Chemistry-specific voltage ramp, debounced.  Below the soft threshold
 *      the reported value is squashed towards 0 at the floor threshold.  The
 *      thresholds differ per chemistry because the usable low-voltage floor
 *      does, and the ramp only engages after 3 consecutive low samples so a
 *      single spurious read cannot force a shutdown.
 */
u32 odin_tune_remap_capacity(s64 counter_uah, bool counter_valid,
			     u32 raw_capacity, u32 voltage_uv, bool is_full)
{
	u32 mode, fcc, chem;
	s32 temp_mc;
	u32 soft_uv, floor_uv;
	u32 out;

	if (raw_capacity > 100U)
		raw_capacity = 100U;

	if (!odin_tune_soc_remap_state(&mode, &fcc, &chem, &temp_mc)) {
		atomic_set(&odin_uvp_low_streak, 0);
		return raw_capacity;
	}

	(void)temp_mc;

	if (is_full) {
		atomic_set(&odin_uvp_low_streak, 0);
		atomic_set(&odin_shadow_soc, 100);
		return 100U;
	}

	switch (chem) {
	case 1:  /* Si-C high-voltage */
		soft_uv  = ODIN_UVP_SIC_SOFT_UV;
		floor_uv = ODIN_UVP_SIC_FLOOR_UV;
		break;
	case 2:  /* aged / high internal resistance */
		soft_uv  = ODIN_UVP_AGED_SOFT_UV;
		floor_uv = ODIN_UVP_AGED_FLOOR_UV;
		break;
	case 0:  /* OEM LCO */
	default:
		soft_uv  = ODIN_UVP_LCO_SOFT_UV;
		floor_uv = ODIN_UVP_LCO_FLOOR_UV;
		break;
	}

	/*
	 * --- (1) true coulomb ratio ---------------------------------------
	 * counter_valid separates "the gauge really reports 0 uAh" (a genuine
	 * empty pack, which must yield 0 %) from "the read failed" (which
	 * must fall back to the driver value).  Without the flag the two were
	 * indistinguishable and a true 0 never produced 0 %.
	 */
	if (counter_valid && counter_uah >= 0 && fcc > 0 &&
	    !READ_ONCE(odin_counter_clamped)) {
		u64 soc64 = div64_u64((u64)counter_uah * 100ULL,
				      (u64)fcc * 1000ULL);

		out = soc64 > 100ULL ? 100U : (u32)soc64;
	} else {
		/* Stage C: when the gauge counter saturates early (the stock
		 * k8_4500mah clamp) or is unavailable, dividing the clamped
		 * counter by the learned capacity would pin SOC at ~4600/fcc
		 * right after every full charge.  Keep the driver value. */
		out = raw_capacity;
	}

	/* --- (2) debounced chemistry-specific UVP ramp ------------------- */
	/* voltage_uv == 0 means the read failed or the driver has no such
	 * property; that must never be mistaken for "the pack is empty". */
	if (voltage_uv >= 4000000U) {
		u64 uvp_now = ktime_get_boottime_ns();
		s64 uvp_prev = atomic64_read(&odin_uvp_last_ns);

		/* K5: minimum 1000 ms between UVP streak updates */
		if (uvp_prev != 0 && uvp_now >= (u64)uvp_prev &&
		    uvp_now - (u64)uvp_prev < 1000000000ULL) {
			atomic_set(&odin_shadow_soc, (int)out);
			return out;
		}
		atomic64_set(&odin_uvp_last_ns, (s64)uvp_now);
		if (voltage_uv <= soft_uv) {
			/* Saturating increment: add 1 only while below 3, so
			 * the counter cannot climb past the threshold (or wrap)
			 * over a long discharge.  Unlike a read-then-increment
			 * pair this is one atomic RMW, so two concurrent readers
			 * cannot both see the same pre-increment value. */
			atomic_add_unless(&odin_uvp_low_streak, 1, 3);

			if (atomic_read(&odin_uvp_low_streak) >= 3) {
				if (voltage_uv <= floor_uv) {
					atomic_set(&odin_shadow_soc, 0);
					return 0U;
				}

				{
					u32 span = soft_uv - floor_uv;
					u32 above = voltage_uv - floor_uv;
					u32 ramp = (u32)div64_u64(
						(u64)out * (u64)above,
						(u64)span);

					/* Only ever pull the value down. */
					if (ramp < out)
						out = ramp;
				}
			}
		} else if (voltage_uv > soft_uv + 100000U) {
			/* Comfortably above the soft threshold: clear the
			 * streak so the next dip needs 3 fresh samples. */
			atomic_set(&odin_uvp_low_streak, 0);
		} else {
			/* Within the +100 mV hysteresis band above soft_uv:
			 * decay the streak by one per sample so a stale count
			 * cannot linger indefinitely across unrelated dips. */
			atomic_add_unless(&odin_uvp_low_streak, -1, 0);
		}
	}

	atomic_set(&odin_shadow_soc, (int)out);
	return out;
}

/* ================================================================== */
/* Stage C.1 — kernel-side telemetry sources + Apex state machine.     */
/* ================================================================== */

/* Helpers implemented in built-in (=y) subsystems; no EXPORT_SYMBOL. */
extern int odin_set_percpu_pagelist_fraction(int frac);
extern int odin_walt_set_ravg_window_ticks(unsigned int ticks);
extern void odin_walt_get_migrate_margins(unsigned int *up,
					  unsigned int *down);
extern int odin_walt_set_migrate_margins_pct(unsigned int up0, unsigned int up1,
					     unsigned int down0,
					     unsigned int down1);
extern int odin_walt_set_migrate_margins_raw(const unsigned int *up,
					     const unsigned int *down);
extern int percpu_pagelist_fraction;
extern struct static_key_false sched_schedstats;

#define ODIN_SYSFS_SCONFIG \
	"/sys/class/thermal/thermal_message/sconfig"

/* ------------------------------------------------------------------ */
/* Telemetry sources published by built-in drivers.                    */
/* ------------------------------------------------------------------ */
static atomic_t odin_pub_gpu_hz = ATOMIC_INIT(0);

void odin_tune_notify_gpu_hz(u32 hz)
{
	atomic_set(&odin_pub_gpu_hz, (int)hz);
}

u32 odin_tune_gpu_hz(void)
{
	return (u32)atomic_read(&odin_pub_gpu_hz);
}

static DEFINE_SPINLOCK(odin_ufs_lock);
static bool odin_ufs_valid;
static u8 odin_ufs_eol;
static u8 odin_ufs_life_a;
static u8 odin_ufs_life_b;

void odin_tune_notify_ufs_health(u8 eol, u8 life_a, u8 life_b)
{
	unsigned long flags;

	spin_lock_irqsave(&odin_ufs_lock, flags);
	odin_ufs_eol = eol;
	odin_ufs_life_a = life_a;
	odin_ufs_life_b = life_b;
	odin_ufs_valid = true;
	spin_unlock_irqrestore(&odin_ufs_lock, flags);
}

bool odin_tune_ufs_health(u32 *life_a, u32 *life_b, u32 *eol)
{
	unsigned long flags;
	bool valid;

	spin_lock_irqsave(&odin_ufs_lock, flags);
	valid = odin_ufs_valid;
	if (valid) {
		if (life_a)
			*life_a = odin_ufs_life_a;
		if (life_b)
			*life_b = odin_ufs_life_b;
		if (eol)
			*eol = odin_ufs_eol;
	}
	spin_unlock_irqrestore(&odin_ufs_lock, flags);
	return valid;
}

static DEFINE_SPINLOCK(odin_zram_lock);
static char odin_zram_algo[16];

void odin_tune_notify_zram_algo(const char *algo)
{
	char tmp[16];
	unsigned long flags;

	if (!algo)
		algo = "";
	strlcpy(tmp, algo, sizeof(tmp));
	spin_lock_irqsave(&odin_zram_lock, flags);
	memcpy(odin_zram_algo, tmp, sizeof(odin_zram_algo));
	spin_unlock_irqrestore(&odin_zram_lock, flags);
}

bool odin_tune_zram_algo(char out[16])
{
	unsigned long flags;

	if (!out)
		return false;
	spin_lock_irqsave(&odin_zram_lock, flags);
	memcpy(out, odin_zram_algo, 16);
	spin_unlock_irqrestore(&odin_zram_lock, flags);
	out[15] = 0;
	return out[0] != 0;
}

/* ------------------------------------------------------------------ */
/* Scheduler-side effective uclamp.min profile floor.                  */
/* Replaces the former userspace writes to /dev/cpuctl/*.              */
/*                                                                     */
/* The cpu cgroup IDs for "top-app" and "foreground" are resolved once */
/* in non-scheduler process context (odin_tune_resolve_cgroups()) and  */
/* cached in atomics.  The scheduler hot path only compares css->id,   */
/* an O(1) integer compare under RCU; it NEVER calls cgroup_name() or  */
/* kernfs_name() (which takes kernfs_rename_lock and can deadlock with */
/* scheduler wakeups -- see fs/kernfs/dir.c).                          */
/* ------------------------------------------------------------------ */
static atomic_t odin_cg_topapp_id = ATOMIC_INIT(-1);
static atomic_t odin_cg_fg_id = ATOMIC_INIT(-1);

bool odin_tune_cgroups_ready(void)
{
	return atomic_read(&odin_cg_topapp_id) >= 0 &&
	       atomic_read(&odin_cg_fg_id) >= 0;
}

void odin_tune_resolve_cgroups(void)
{
#if defined(CONFIG_CGROUPS) && defined(CONFIG_CGROUP_SCHED)
	struct cgroup_subsys_state *root, *pos;
	int top = -1, fg = -1;
	char name[32];

	if (odin_tune_cgroups_ready())
		return;

	/* css->id is subsys-unique, 0 is unused and the root is always 1;
	 * css_from_id() must be called under RCU.  Only this process-context
	 * resolver ever calls cgroup_name(); the hot path never does. */
	rcu_read_lock();
	root = css_from_id(1, &cpu_cgrp_subsys);
	if (root) {
		css_for_each_child(pos, root) {
			if (!pos->cgroup || pos->id <= 0)
				continue;
			name[0] = 0;
			cgroup_name(pos->cgroup, name, sizeof(name));
			if (strcmp(name, "top-app") == 0)
				top = pos->id;
			else if (strcmp(name, "foreground") == 0)
				fg = pos->id;
		}
	}
	rcu_read_unlock();

	if (top > 0)
		atomic_set(&odin_cg_topapp_id, top);
	if (fg > 0)
		atomic_set(&odin_cg_fg_id, fg);
#endif
}

/* Hot path: read the task's cpu css ID under RCU and compare integers. */
static int odin_task_cg_id(struct task_struct *p)
{
#if defined(CONFIG_CGROUPS) && defined(CONFIG_CGROUP_SCHED)
	struct cgroup_subsys_state *css;
	int id = -1;

	if (!p)
		return -1;
	rcu_read_lock();
	css = task_css(p, cpu_cgrp_id);
	if (css)
		id = css->id;
	rcu_read_unlock();
	return id;
#else
	(void)p;
	return -1;
#endif
}

static u32 odin_uclamp_pct_for_id(int id, bool apex, u32 prof)
{
	if (id < 0)
		return 0U;
	if (id == atomic_read(&odin_cg_topapp_id)) {
		if (apex)
			return 80U;
		if (prof == 0U)
			return 8U;
		if (prof == 1U)
			return 18U;
		if (prof == 2U)
			return 25U;
		return 0U;
	}
	if (id == atomic_read(&odin_cg_fg_id)) {
		if (prof == 1U)
			return 6U;
		if (prof == 2U)
			return 10U;
		return 0U;
	}
	return 0U;
}

u32 odin_tune_task_uclamp_min(struct task_struct *p)
{
	bool apex;
	u32 prof, pct;
	int id;

	if (!p)
		return 0U;
	/* Never inject CFS uclamp.min into RT/DL tasks. */
	if (rt_task(p) || p->policy == SCHED_DEADLINE)
		return 0U;
	apex = odin_tune_apex();
	prof = odin_tune_profile();
	if (atomic_read(&odin_cg_topapp_id) < 0 &&
	    atomic_read(&odin_cg_fg_id) < 0)
		return 0U;
	id = odin_task_cg_id(p);
	pct = odin_uclamp_pct_for_id(id, apex, prof);
	if (!pct)
		return 0U;
	return pct * 1024U / 100U;
}

bool odin_tune_task_apex_ls(struct task_struct *p)
{
	int id;

	if (!p || !odin_tune_apex())
		return false;
	if (rt_task(p) || p->policy == SCHED_DEADLINE)
		return false;
	if (atomic_read(&odin_cg_topapp_id) < 0)
		return false;
	id = odin_task_cg_id(p);
	return id >= 0 && id == atomic_read(&odin_cg_topapp_id);
}

/* ------------------------------------------------------------------ */
/* Apex state.                                                         */
/* ------------------------------------------------------------------ */
struct odin_apex_saved_state {
	bool valid;
	unsigned int ravg_ticks;
	unsigned int rotate_big;
	unsigned int min_task_util;
	unsigned int margins_up[2];
	unsigned int margins_down[2];
	bool schedstats_on;
	int pagelist_frac;
	size_t sconfig_len;
	char sconfig[32];
};

static struct odin_apex_saved_state odin_apex_saved;

static int odin_read_sysfs_text(const char *path, char *buf, size_t cap,
				size_t *out_len)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	int ret = 0;

	if (!cap)
		return -EINVAL;
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return (int)PTR_ERR(f);
	n = kernel_read(f, buf, cap - 1, &pos);
	if (n < 0)
		ret = (int)n;
	else
		buf[n] = 0;
	if (out_len && n >= 0)
		*out_len = (size_t)n;
	filp_close(f, NULL);
	return ret;
}

static int odin_write_sysfs_text(const char *path, const char *buf, size_t len)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	int ret = 0;

	f = filp_open(path, O_WRONLY, 0);
	if (IS_ERR(f))
		return (int)PTR_ERR(f);
	n = kernel_write(f, buf, len, &pos);
	if (n < 0)
		ret = (int)n;
	else if ((size_t)n != len)
		ret = -EIO;
	filp_close(f, NULL);
	return ret;
}

static void odin_apex_drop_pagecache_sb(struct super_block *sb, void *unused)
{
	struct inode *inode, *toput_inode = NULL;

	(void)unused;
	spin_lock(&sb->s_inode_list_lock);
	list_for_each_entry(inode, &sb->s_inodes, i_sb_list) {
		spin_lock(&inode->i_lock);
		if ((inode->i_state & (I_FREEING | I_WILL_FREE | I_NEW)) ||
		    (inode->i_mapping->nrpages == 0 && !need_resched())) {
			spin_unlock(&inode->i_lock);
			continue;
		}
		__iget(inode);
		spin_unlock(&inode->i_lock);
		spin_unlock(&sb->s_inode_list_lock);

		invalidate_mapping_pages(inode->i_mapping, 0, -1);
		iput(toput_inode);
		toput_inode = inode;

		cond_resched();
		spin_lock(&sb->s_inode_list_lock);
	}
	spin_unlock(&sb->s_inode_list_lock);
	iput(toput_inode);
}

static void odin_apex_mem_workfn(struct work_struct *w)
{
	(void)w;
	ksys_sync();
	iterate_supers(odin_apex_drop_pagecache_sb, NULL);
	drop_slab();
#ifdef CONFIG_COMPACTION
	(void)sysctl_compaction_handler(NULL, 1, NULL, NULL, NULL);
#endif
}

static DECLARE_WORK(odin_apex_mem_work, odin_apex_mem_workfn);

int odin_tune_apex_enter(void)
{
	struct odin_apex_saved_state saved;
	int ret;
	size_t slen = 0;

	if (!odin_tune_cgroups_ready())
		odin_tune_resolve_cgroups();

	mutex_lock(&odin_apex_aff_lock);
	if (odin_apex_saved.valid) {
		mutex_unlock(&odin_apex_aff_lock);
		return 0;
	}
	mutex_unlock(&odin_apex_aff_lock);

	memset(&saved, 0, sizeof(saved));

	/* Read first: a failure here must leave every global untouched. */
	ret = odin_read_sysfs_text(ODIN_SYSFS_SCONFIG, saved.sconfig,
				   sizeof(saved.sconfig), &slen);
	if (ret)
		return ret;
	saved.sconfig_len = slen;

	saved.ravg_ticks = READ_ONCE(sysctl_sched_ravg_window_nr_ticks);
	saved.rotate_big = READ_ONCE(sysctl_sched_walt_rotate_big_tasks);
	saved.min_task_util = READ_ONCE(sysctl_sched_min_task_util_for_boost);
	odin_walt_get_migrate_margins(saved.margins_up, saved.margins_down);
	saved.schedstats_on = static_branch_likely(&sched_schedstats);
	saved.pagelist_frac = READ_ONCE(percpu_pagelist_fraction);
	saved.valid = true;

	mutex_lock(&odin_apex_aff_lock);
	if (odin_apex_saved.valid) {
		mutex_unlock(&odin_apex_aff_lock);
		return 0;
	}
	odin_apex_saved = saved;
	mutex_unlock(&odin_apex_aff_lock);

	ret = odin_walt_set_ravg_window_ticks(2U);
	if (ret)
		goto fail;
	WRITE_ONCE(sysctl_sched_walt_rotate_big_tasks, 0U);
	WRITE_ONCE(sysctl_sched_min_task_util_for_boost, 0U);
	ret = odin_walt_set_migrate_margins_pct(45U, 55U, 25U, 35U);
	if (ret)
		goto fail;
	if (saved.schedstats_on)
		static_branch_disable(&sched_schedstats);
	ret = odin_set_percpu_pagelist_fraction(16);
	if (ret)
		goto fail;
	ret = odin_write_sysfs_text(ODIN_SYSFS_SCONFIG, "10\n", 3);
	if (ret)
		goto fail;

	schedule_work(&odin_apex_mem_work);
	return 0;

fail:
	(void)odin_tune_apex_leave();
	return ret;
}

int odin_tune_apex_leave(void)
{
	struct odin_apex_saved_state saved;
	bool have_saved;
	int ret = 0;

	/* Converge every asynchronous Apex job before returning: first the
	 * memory reclaim work, then the tuning/affinity work. */
	cancel_work_sync(&odin_apex_mem_work);
	flush_work(&odin_tune_work);

	/* Defensive restore of IRQ/RCU affinity under the lock protecting
	 * odin_apex_irqs[]/odin_apex_tasks[] (only when Apex is truly off). */
	mutex_lock(&odin_apex_aff_lock);
#ifdef CONFIG_SMP
	if (!odin_tune_apex()) {
		cpus_read_lock();
		odin_apex_irq_restore();
		odin_apex_rcu_restore();
		cpus_read_unlock();
	}
#endif
	saved = odin_apex_saved;
	have_saved = saved.valid;
	if (have_saved)
		odin_apex_saved.valid = false;
	mutex_unlock(&odin_apex_aff_lock);

	if (!have_saved)
		return 0;

	(void)odin_walt_set_ravg_window_ticks(saved.ravg_ticks);
	WRITE_ONCE(sysctl_sched_walt_rotate_big_tasks, saved.rotate_big);
	WRITE_ONCE(sysctl_sched_min_task_util_for_boost, saved.min_task_util);
	(void)odin_walt_set_migrate_margins_raw(saved.margins_up,
						saved.margins_down);
	if (saved.schedstats_on)
		static_branch_enable(&sched_schedstats);
	else
		static_branch_disable(&sched_schedstats);
	(void)odin_set_percpu_pagelist_fraction(saved.pagelist_frac);

	if (saved.sconfig_len > 0) {
		int r = odin_write_sysfs_text(ODIN_SYSFS_SCONFIG,
					      saved.sconfig,
					      saved.sconfig_len);
		if (r)
			ret = r;
	}
	return ret;
}

/* ------------------------------------------------------------------ */
/* Apex asynchronous IRQ + RCU thread migration off the prime core.    */
/* Save/restore the original affinity masks so "off" fully reverts.    */
/* ------------------------------------------------------------------ */
#ifdef CONFIG_SMP

#define ODIN_APEX_IRQ_MAX 512
#define ODIN_APEX_RCU_MAX 32

struct odin_saved_irq {
	unsigned int irq;
	cpumask_t mask;
};

struct odin_saved_task {
	struct task_struct *task;
	cpumask_t mask;
};

static struct odin_saved_irq odin_apex_irqs[ODIN_APEX_IRQ_MAX];
static unsigned int odin_apex_nr_irqs;
static struct odin_saved_task odin_apex_tasks[ODIN_APEX_RCU_MAX];
static unsigned int odin_apex_nr_tasks;

static bool odin_apex_irq_eligible(struct irq_desc *desc)
{
	if (!desc->action || desc->action == &chained_action ||
	    !desc->irq_data.common ||
	    irqd_is_per_cpu(&desc->irq_data) ||
	    irqd_affinity_is_managed(&desc->irq_data) ||
	    !irqd_can_balance(&desc->irq_data) ||
	    !desc->irq_data.chip ||
	    !desc->irq_data.chip->irq_set_affinity ||
	    desc->irq_data.chip->irq_bus_lock ||
	    desc->irq_data.chip->irq_bus_sync_unlock)
		return false;
	return true;
}

static void odin_apex_irq_off_cpu7(void)
{
	unsigned int irq;

	/* Caller holds odin_apex_aff_lock. */
	irq_lock_sparse();
	for (irq = 0; irq < (unsigned int)nr_irqs; irq++) {
		struct irq_desc *desc;
		struct cpumask *cur;
		cpumask_t old, mask;
		unsigned long flags;
		unsigned int idx;
		bool seen = false;

		if (odin_apex_nr_irqs >= ODIN_APEX_IRQ_MAX)
			break;
		desc = irq_to_desc(irq);
		if (!desc)
			continue;
		/* Same irq already saved on a previous pass: keep its original
		 * affinity mask and do not append a duplicate entry. */
		for (idx = 0; idx < odin_apex_nr_irqs; idx++) {
			if (odin_apex_irqs[idx].irq == irq) {
				seen = true;
				break;
			}
		}
		if (seen)
			continue;

		raw_spin_lock_irqsave(&desc->lock, flags);
		if (!odin_apex_irq_eligible(desc)) {
			raw_spin_unlock_irqrestore(&desc->lock, flags);
			continue;
		}
		cur = irq_data_get_affinity_mask(&desc->irq_data);
		if (!cur || !cpumask_test_cpu(7, cur) ||
		    cpumask_weight(cur) <= 1) {
			raw_spin_unlock_irqrestore(&desc->lock, flags);
			continue;
		}
		cpumask_copy(&old, cur);
		cpumask_copy(&mask, cur);
		cpumask_clear_cpu(7, &mask);
		if (cpumask_empty(&mask)) {
			raw_spin_unlock_irqrestore(&desc->lock, flags);
			continue;
		}
		if (!irq_set_affinity_locked(irq_desc_get_irq_data(desc),
					     &mask, false)) {
			odin_apex_irqs[odin_apex_nr_irqs].irq = irq;
			cpumask_copy(&odin_apex_irqs[odin_apex_nr_irqs].mask,
				     &old);
			odin_apex_nr_irqs++;
		}
		raw_spin_unlock_irqrestore(&desc->lock, flags);
	}
	irq_unlock_sparse();
}

static void odin_apex_irq_restore(void)
{
	unsigned int i;

	/* Caller holds odin_apex_aff_lock. */
	if (!odin_apex_nr_irqs)
		return;
	irq_lock_sparse();
	for (i = 0; i < odin_apex_nr_irqs; i++) {
		struct irq_desc *desc = irq_to_desc(odin_apex_irqs[i].irq);
		unsigned long flags;

		if (!desc)
			continue;
		raw_spin_lock_irqsave(&desc->lock, flags);
		if (odin_apex_irq_eligible(desc))
			(void)irq_set_affinity_locked(
				irq_desc_get_irq_data(desc),
				&odin_apex_irqs[i].mask, false);
		raw_spin_unlock_irqrestore(&desc->lock, flags);
	}
	irq_unlock_sparse();
	odin_apex_nr_irqs = 0;
}

static bool odin_apex_task_match(const struct task_struct *p)
{
	return strncmp(p->comm, "rcuo", 4) == 0;
}

static void odin_apex_rcu_off_cpu7(void)
{
	struct task_struct *g, *p;
	unsigned int i, n;

	/* Caller holds odin_apex_aff_lock. */
	rcu_read_lock();
	for_each_process_thread(g, p) {
		unsigned int idx;
		bool seen = false;

		if (odin_apex_nr_tasks >= ODIN_APEX_RCU_MAX)
			break;
		if (!odin_apex_task_match(p))
			continue;
		/* rcuo* may be per-CPU smpboot threads with PF_NO_SETAFFINITY
		 * (and rcuc* is always non-migratable); skip them twice. */
		if (p->flags & PF_NO_SETAFFINITY)
			continue;
		if (!cpumask_test_cpu(7, &p->cpus_mask))
			continue;
		for (idx = 0; idx < odin_apex_nr_tasks; idx++) {
			if (odin_apex_tasks[idx].task == p) {
				seen = true;
				break;
			}
		}
		if (seen)
			continue;
		get_task_struct(p);
		odin_apex_tasks[odin_apex_nr_tasks].task = p;
		cpumask_copy(&odin_apex_tasks[odin_apex_nr_tasks].mask,
			     &p->cpus_mask);
		odin_apex_nr_tasks++;
	}
	rcu_read_unlock();

	for (i = 0; i < odin_apex_nr_tasks; i++) {
		struct odin_saved_task *st = &odin_apex_tasks[i];
		cpumask_t mask;
		int c;

		if (!st->task)
			continue;
		cpumask_and(&mask, &st->mask, cpu_active_mask);
		cpumask_clear_cpu(7, &mask);
		if (cpumask_empty(&mask)) {
			for (c = 6; c >= 0; c--) {
				if (cpu_active(c)) {
					cpumask_set_cpu(c, &mask);
					break;
				}
			}
		}
		if (cpumask_empty(&mask) ||
		    set_cpus_allowed_ptr(st->task, &mask)) {
			put_task_struct(st->task);
			st->task = NULL;
		}
	}
	/* Compact the entries with a live task reference. */
	n = 0;
	for (i = 0; i < odin_apex_nr_tasks; i++) {
		if (odin_apex_tasks[i].task) {
			if (n != i)
				odin_apex_tasks[n] = odin_apex_tasks[i];
			n++;
		}
	}
	odin_apex_nr_tasks = n;
}

static void odin_apex_rcu_restore(void)
{
	unsigned int i;

	for (i = 0; i < odin_apex_nr_tasks; i++) {
		struct odin_saved_task *st = &odin_apex_tasks[i];

		if (!st->task)
			continue;
		(void)set_cpus_allowed_ptr(st->task, &st->mask);
		put_task_struct(st->task);
		st->task = NULL;
	}
	odin_apex_nr_tasks = 0;
}

#endif /* CONFIG_SMP */
