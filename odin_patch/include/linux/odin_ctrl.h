// SPDX-License-Identifier: GPL-2.0-only
/*
 * Project Odin — private control channel ABI (Stage 3 Batch 1)
 *
 * OdinCtrl rides on the reboot(2) syscall as a *private supercall*: the
 * caller passes ODIN_CTRL_MAGIC as magic1 and ODIN_CTRL_ABI_VERSION as
 * magic2.  The dispatcher lives in kernel/reboot.c immediately AFTER the
 * CAP_SYS_BOOT check, so an unprivileged probe of the magic never observes
 * anything other than the stock -EPERM -- the channel does not advertise
 * itself.  The dispatcher then re-applies its own
 * root + CAP_SYS_ADMIN + init-pidns check before touching any state.
 *
 * Design constraints (see orders/DSH_ORDER_05B_STAGE3_B1_FIX.md):
 *   - No /sys, /proc or /dev node is created.
 *   - Any unauthorised caller / bad magic / out-of-range argument returns
 *     -EINVAL (or -EFAULT on a genuine copy fault) with ZERO printk output.
 *   - Fixed-width types only, natural alignment, NO __attribute__((packed))
 *     so that the kernel and the userspace stub agree bit for bit.
 *
 * This header is mirrored verbatim on the userspace side
 * (odin_webui_module/src/odin_cli.c).  Keep both copies in sync.
 */
#ifndef _LINUX_ODIN_CTRL_H
#define _LINUX_ODIN_CTRL_H

#include <linux/types.h>
#include <linux/compiler_types.h>

/* "ODIN" in ASCII big-endian order. */
#define ODIN_CTRL_MAGIC        0x4F44494EU
#define ODIN_CTRL_ABI_VERSION  1U

/* ------------------------------------------------------------------ */
/* Command ids — normative per the project charter §3.1.               */
/* 0x01 is read-only; 0x02..0x07 mutate the in-kernel state machine;   */
/* 0x08 carries the TTL experiment in Batch 1.                          */
/* ------------------------------------------------------------------ */
enum odin_cmd_id {
	ODIN_CMD_GET_STATUS       = 0x01,
	ODIN_CMD_SET_PROFILE      = 0x02,
	ODIN_CMD_SET_CLAMPS       = 0x03,
	ODIN_CMD_SET_CHARGE_CTL   = 0x04,
	ODIN_CMD_BATTERY_CAL      = 0x05,
	ODIN_CMD_WAKELOCK_CTL     = 0x06,
	ODIN_CMD_STORAGE_GC       = 0x07,
	ODIN_CMD_EXT_EXPERIMENTAL = 0x08,
	ODIN_CMD_BATT_CFG        = 0x09,
	ODIN_CMD_GET_TELEMETRY   = 0x0A,
	ODIN_CMD_SET_APEX        = 0x0B,
	ODIN_CMD_GET_BATT_DIAG   = 0x0C,
};

/* 0x0B SET_APEX flags: 0 = off, 1 = on, 2 = query (returns 0/1). */
#define ODIN_APEX_OFF            0U
#define ODIN_APEX_ON             1U
#define ODIN_APEX_QUERY          2U

/* ------------------------------------------------------------------ */
/* Hard-coded validation bounds (never derived from user input).       */
/* ------------------------------------------------------------------ */
#define ODIN_PROFILE_MIN                 0
#define ODIN_PROFILE_MAX                 2   /* 0=省电 1=均衡 2=性能 */

#define ODIN_CHARGE_LIMIT_MIN            60
#define ODIN_CHARGE_LIMIT_MAX            100

/* Fast-charge wattages that the PMIC on odin is actually wired for. */
#define ODIN_FASTCHG_WATT_33             33
#define ODIN_FASTCHG_WATT_50             50
#define ODIN_FASTCHG_WATT_67             67
#define ODIN_FASTCHG_WATT_120            120

/* 43.0 degC expressed in milli-Celsius.  Any fast-charge request >= 67 W is
 * refused once the live battery temperature reaches this value. */
#define ODIN_BATT_TEMP_HARD_LIMIT_MC     43000
/* Kept for source compatibility with the Stage-2 decicelsius constant. */
#define ODIN_BATT_TEMP_HARD_LIMIT_DECIC  430
#define ODIN_TEMP_MC_LIMIT               ODIN_BATT_TEMP_HARD_LIMIT_MC

#define ODIN_MIN_TTL_MS_MIN              200
#define ODIN_MIN_TTL_MS_MAX              3000

#define ODIN_CLAMPS_MASK_MAX             0x0000007FU  /* seven clamp bits */
/* Bits userspace may control through ODIN_CMD_SET_CLAMPS (bits 0..5).
 * BIT(6) (ODIN_CLAMP_BENCH_APEX, defined in <linux/odin_tune.h>) is owned
 * exclusively by ODIN_CMD_SET_APEX. */
#define ODIN_CLAMP_USER_MASK             (ODIN_CLAMPS_MASK_MAX & ~ODIN_CLAMP_BENCH_APEX)

#define ODIN_BATT_CUSTOM_MIN             0
#define ODIN_BATT_CUSTOM_MAX             2
#define ODIN_CHEM_PROFILE_MIN            0
#define ODIN_CHEM_PROFILE_MAX            2
#define ODIN_WAKELOCK_MIN                0
#define ODIN_WAKELOCK_MAX                1
#define ODIN_STORAGE_GC_MIN              0
#define ODIN_STORAGE_GC_MAX              3

/* ------------------------------------------------------------------ */
/* Request block — natural alignment, exactly 56 bytes.                */
/*                                                                     */
/*   magic        @  0   __u32                                         */
/*   abi_version  @  4   __u32                                         */
/*   cmd          @  8   __u32                                         */
/*   flags        @ 12   __u32  (per-command selector, see below)       */
/*   arg0         @ 16   __s32                                         */
/*   arg1         @ 20   __s32                                         */
/*   user_buf     @ 24   __u64  (naturally aligned: 24 % 8 == 0)        */
/*   buf_len      @ 32   __u32                                         */
/*   reserved[4]  @ 36   __u32 x4  -> 52, padded to 56 by __u64 align   */
/*                                                                     */
/* flags is reused as a command-specific selector because §3.1 defines  */
/* it as the per-command flag word:                                     */
/*   0x04 SET_CHARGE_CTL : flags = bypass (0/1), arg0 = limit,          */
/*                         arg1 = watt                                  */
/*   0x08 EXT_EXPERIMENTAL: flags = 1, arg0 = min_ttl_ms                */
/*   all others         : flags = 0                                     */
/* ------------------------------------------------------------------ */
struct odin_ctrl_req {
	__u32 magic;          /* must equal ODIN_CTRL_MAGIC               */
	__u32 abi_version;    /* must equal ODIN_CTRL_ABI_VERSION          */
	__u32 cmd;            /* enum odin_cmd_id                          */
	__u32 flags;          /* per-command selector, 0 unless stated     */
	__s32 arg0;           /* command-specific scalar #0                */
	__s32 arg1;           /* command-specific scalar #1                */
	__u64 user_buf;       /* userspace output pointer (status only)    */
	__u32 buf_len;        /* must equal sizeof(struct odin_status_resp) */
	__u32 reserved[4];    /* must be zero                               */
};

/* ------------------------------------------------------------------ */
/* Status response block (read-only, ODIN_CMD_GET_STATUS).             */
/* 14 x 4 = 56 bytes of payload + reserved[3] x 4 = 12 -> 68 bytes,    */
/* 4-byte alignment.  Offsets: batt_temp_mc @48, wakelock_ctl @52,     */
/* reserved @56.  Total size is unchanged at 68.                       */
/* ------------------------------------------------------------------ */
struct odin_status_resp {
	__u32 abi_version;
	__u32 profile;            /* 0..2                                    */
	__u32 clamps_mask;        /* six clamp bits                          */
	__u32 bypass_chg;         /* 0/1 charge bypass                       */
	__u32 charge_limit;       /* 60..100 percent                         */
	__u32 fastchg_watt;       /* 33/50/67/120                            */
	__u32 batt_custom_mode;   /* 0..2                                    */
	__u32 real_fcc_mah;       /* real full-charge capacity, mAh          */
	__u32 chem_profile;       /* 0..2                                    */
	__u32 dcir_mohm;          /* DC internal resistance, milliohm        */
	__u32 f2fs_gc_mode;       /* f2fs gc_urgent mode                     */
	__u32 min_ttl_ms;         /* 200..3000                               */
	__s32 batt_temp_mc;       /* live battery temperature, milli-degC    */
	__u32 wakelock_ctl;       /* 0=off 1=filter active                   */
	/* Kernel-internal mirror: [0]=design_mah, [1]=auto_bypass setting,
	 * [2]=one-shot learn_done edge (consumed only by GET_STATUS). */
	__u32 reserved[3];
};

/* ------------------------------------------------------------------ */
/* Telemetry response block (ODIN_CMD_GET_TELEMETRY = 0x0A).           */
/*                                                                     */
/* One atomic kernel-side snapshot: the complete control state plus    */
/* the hardware telemetry that used to be scraped from sysfs.  Natural */
/* alignment, no __packed.  Offsets:                                    */
/*   abi_version @0, batt_temp_mc @48, wakelock_ctl @52,               */
/*   valid_mask @136, zram_algo @140, reserved @156; sizeof == 164.    */
/*                                                                     */
/* Any field whose valid_mask bit is clear must be treated as "no      */
/* reading" by userspace (serialised as JSON null).                     */
/* ------------------------------------------------------------------ */
#define ODIN_TELEM_V_TZ_CPU     (1U << 0)
#define ODIN_TELEM_V_TZ_BATT    (1U << 1)
#define ODIN_TELEM_V_BATT_UV    (1U << 2)
#define ODIN_TELEM_V_BATT_UA    (1U << 3)
#define ODIN_TELEM_V_BATT_CAP   (1U << 4)
#define ODIN_TELEM_V_UFS        (1U << 5)
#define ODIN_TELEM_V_ZRAM       (1U << 6)
#define ODIN_TELEM_V_GPU        (1U << 7)
#define ODIN_TELEM_V_RESTRICT   (1U << 8)
#define ODIN_TELEM_V_SCONFIG    (1U << 9)
#define ODIN_TELEM_V_CPU0       (1U << 10)
#define ODIN_TELEM_V_CPU4       (1U << 11)
#define ODIN_TELEM_V_CPU7       (1U << 12)

struct odin_telem_resp {
	__u32 abi_version;
	__u32 profile;
	__u32 clamps_mask;
	__u32 bypass_chg;
	__u32 charge_limit;
	__u32 fastchg_watt;
	__u32 batt_custom_mode;
	__u32 real_fcc_mah;
	__u32 chem_profile;
	__u32 dcir_mohm;
	__u32 f2fs_gc_mode;
	__u32 min_ttl_ms;
	__s32 batt_temp_mc;
	__u32 wakelock_ctl;
	__u32 design_mah;
	__u32 auto_bypass;
	__u32 learn_done;
	__u32 cal_ready;
	__u32 apex_active;
	__u32 restrict_chg;
	__s32 restrict_cur_ua;
	__s32 sconfig_cur;
	__u32 cpu0_khz;
	__u32 cpu4_khz;
	__u32 cpu7_khz;
	__u32 gpu_hz;
	__s32 tz_cpu_mc;
	__s32 tz_batt_mc;
	__u32 batt_uv;
	__s32 batt_ua;
	__u32 batt_cap;
	__u32 ufs_life_a;
	__u32 ufs_life_b;
	__u32 ufs_eol;
	__u32 valid_mask;
	__u8  zram_algo[16];
	__u32 reserved[2];
};

/* ------------------------------------------------------------------ */
/* Battery-learning diagnostic block (ODIN_CMD_GET_BATT_DIAG = 0x0C).  */
/* Read-only, fixed-size, natural alignment, no __packed.  16 x __u32  */
/* = 64 bytes.  Offsets: peak_chg_ua @48, last_chg_ua @52,             */
/* last_uv @56, last_commit_mah @60.                                   */
/* ------------------------------------------------------------------ */
enum odin_batt_learn_event {
	ODIN_BATT_EV_IDLE = 0,
	ODIN_BATT_EV_ARMED = 1,
	ODIN_BATT_EV_WAITING_LOW_SOC = 2,
	ODIN_BATT_EV_INTEGRATING = 3,
	ODIN_BATT_EV_CV_HOLD = 4,
	ODIN_BATT_EV_SHORT_SPAN_RESET = 5,
	ODIN_BATT_EV_DISCHARGE_RESET = 6,
	ODIN_BATT_EV_GAP_REANCHOR = 7,
	ODIN_BATT_EV_COUNTER_JUMP_RESET = 8,
	ODIN_BATT_EV_COMMITTED = 9,
	ODIN_BATT_EV_REJECTED_RANGE = 10,
	ODIN_BATT_EV_RESTORED = 11,
	ODIN_BATT_EV_UNPLUGGED = 12,
};

struct odin_batt_diag_resp {
	__u32 abi_version;
	__u32 learning;
	__u32 low_valid;
	__u32 start_raw;
	__u32 peak_raw;
	__u32 int_mah;
	__u32 elapsed_sec;
	__u32 cv_hold_sec;
	__u32 trend_full;
	__u32 chg_active;
	__u32 counter_clamped;
	__u32 last_event;
	__s32 peak_chg_ua;
	__s32 last_chg_ua;
	__u32 last_uv;
	__u32 last_commit_mah;
};

/* Entry point used by kernel/reboot.c. */
long msm_reboot_cmd_hook(int magic1, int magic2, unsigned int cmd,
			 void __user *arg);

/* Stage C background charge-control helpers implemented in odin_ctrl.c and
 * called from odin_tune.c's kworker.  odin_charge_bg_apply() never calls
 * filp_open(); it only uses the native power_supply property path. */
bool odin_charge_bg_need(void);
void odin_charge_bg_apply(void);
bool odin_charge_bg_target_ua(s32 *ua);

#endif /* _LINUX_ODIN_CTRL_H */
