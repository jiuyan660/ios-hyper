/* SPDX-License-Identifier: MIT */
/*
 * qtee_sm8850.c -- SM8850 (popsicle) read-only QTEE / SMCInvoke client and
 * CQSEEComCompatAppLoader (UID 0x7a) probe for goodix_us2 / gfus_v1 bring-up.
 *
 * Opt-in via boot-arg:
 *   gfus_probe=0 (default): returns immediately, zero memory allocation, zero SMCs.
 *   gfus_probe=1:           enables ShmBridge, opens root clientEnv, registers
 *                           hard-blocked read-only listeners (RPMB/FS/GPFS) + TIME,
 *                           and checks CQSEEComCompatAppLoader (UID 0x7a).
 *   gfus_probe=2:           same as 1, plus assembles /fw/gfus_v1.{mdt,b00..b08} (or
 *                           RAM-disk fw/gfus_v1.*) into a ShmBridge region, calls
 *                           loadFromRegion("gfus_v1"), prints handle, and cleanly
 *                           unloads it. ZERO RPMB ops, ZERO /persist writes, and
 *                           NEVER touches shared rail pmh0101_l9.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "board.h"
#include "fp_goodix_us2.h"
#include "kernel.h"
#include "log.h"
#include "qtee_sm8850_core.h"

extern const uint8_t *hakios_image_file(const char *dir, const char *name,
    uint64_t *size, int *disk_out);

struct qtee8_shm {
	uint8_t *va;
	uint64_t pa;
	size_t   size;
	uint64_t bridge_handle;
	bool     registered;
};

struct qtee8_listener {
	uint32_t lid;
	const char *name;
	struct qtee8_shm shm;
	uint32_t reg_obj;
	uint32_t cbo_handle;
	uint32_t mem_rgn_handle;
	uint32_t mem_map_handle;
	bool active;
};

struct qtee8_dyn_region {
	bool             used;
	char             fw_base[32];
	uint32_t         arch_type;
	size_t           image_len;
	struct qtee8_shm shm;
	uint32_t         mem_rgn_handle;
	uint32_t         mem_map_handle;
};

struct qtee8_compat_app {
	uint32_t obj;
	uint32_t arch_type;
	uint16_t rgn_slot;
	bool     is_external;
};

static LCK_GRP_DECLARE(qtee8_lck_grp, "hakios-qtee8");
static LCK_MTX_DECLARE(qtee8_lock, &qtee8_lck_grp);

static int qtee8_ready;
static int qtee8_probe_level;
static int qtee8_shm_mode; /* 0=unprobed, 1=hyp-self-owner, 2=hlos-vmid */
static bool qtee8_shm_enabled;
static uint64_t qtee8_invoke_smc_id = QTEE8_SMC_INVOKE;
static uint64_t qtee8_scm_woken[8];

static struct qtee8_shm qtee8_in_shm;
static struct qtee8_shm qtee8_out_shm;
static uint32_t qtee8_client_env;
static uint32_t qtee8_compat_loader;
static struct qtee8_dyn_region qtee8_dyn_regions[QTEE8_COMPAT_MAX_SLOTS];

static struct qtee8_listener qtee8_listeners[QTEE8_NUM_LISTENERS] = {
	{ .lid = QTEE8_LID_RPMB, .name = "rpmb" },
	{ .lid = QTEE8_LID_FS,   .name = "fs"   },
	{ .lid = QTEE8_LID_TIME, .name = "time" },
	{ .lid = QTEE8_LID_GPFS, .name = "gpfs" },
};

static struct qtee8_ro_stats qtee8_stats;
static uint32_t qtee8_last_ta_obj;
static uint32_t qtee8_gf_seq;
static uint32_t qtee8_gf_start_err = 0xffffffffu;
static char qtee8_gfus_summary[512] = "pending";
static int32_t qtee8_gf_start_res = -9999, qtee8_gf_ver_res = -9999, qtee8_gf_spi_res = -9999;
static int32_t qtee8_gf_load_res = -9999;
static int qtee8_gf_load_e = -9999;
static uint32_t qtee8_last_cb_iters;
static uint32_t qtee8_gf_load_cb, qtee8_gf_start_cb;
static uint32_t qtee8_gf_dir_err = 0xffffffffu;
static uint32_t qtee8_gf_dir_cb;
static uint32_t qtee8_gf_dirb_err = 0xffffffffu;
static uint32_t qtee8_gf_dirb_cb;
static uint32_t qtee8_gf_lmask, qtee8_gf_arch;
static uint32_t qtee8_gf_ld_mask, qtee8_gf_sk_mask;
static uint32_t qtee8_gf_lreg;
static int qtee8_gf_ret_e = -9999;
static int32_t qtee8_gf_ret_res = -9999;
static int32_t qtee8_gf_ures = -9999;
static int32_t qtee8_fpapp_res = -9999, qtee8_gf_lk2_res = -9999;
static uint32_t qtee8_cb_rgn_h, qtee8_cb_rgn_sz;
static uint64_t qtee8_cb_rgn_pa;
static uint64_t qtee8_last_r3;
static int qtee8_km_e = -9999;
static int32_t qtee8_km_res = -9999;
static int32_t qtee8_km_ret_res = -9999;
static int32_t qtee8_gf_alt_ld = -9999;
static uint32_t qtee8_gf_alt_se = 0xffffffffu;
static int32_t qtee8_gf_lk_post = -9999, qtee8_gf_lk_after = -9999;
static uint32_t qtee8_gf_lk_arch;
static uint32_t qtee8_po_se1 = 0xffffffffu, qtee8_po_se0 = 0xffffffffu, qtee8_po_mod = 0xffffffffu;
static int32_t qtee8_fa_ld = -9999;
static uint32_t qtee8_fa_se = 0xffffffffu;
static uint32_t qtee8_fa_r0, qtee8_fa_r1;
static uint32_t qtee8_fg_se = 0xffffffffu, qtee8_fg_found;
static uint64_t qtee8_fg_id;
static int32_t qtee8_fal_load = -9999, qtee8_fal_get = -9999;
static int32_t qtee8_al_os = -9999;
static uint32_t qtee8_k1_err = 0xffffffffu, qtee8_k1_cb;
static uint64_t qtee8_gf_r3;
static int32_t qtee8_al_open = -9999, qtee8_al_load = -9999, qtee8_al_get = -9999;
static uint32_t qtee8_km_arch, qtee8_km_cb, qtee8_km_send_err = 0xffffffffu;
static int qtee8_lk_e = -9999;
static int32_t qtee8_lk_res = -9999;
static uint32_t qtee8_ucb_h, qtee8_ucb_op, qtee8_ucb_cnt;
static uint32_t qtee8_gf_ver_cb;
static uint32_t qtee8_last_cb_h, qtee8_last_cb_op, qtee8_last_cb_counts;
static int32_t qtee8_last_cb_res;
static uint32_t qtee8_scb_h, qtee8_scb_op, qtee8_scb_counts;
static int32_t qtee8_scb_res;
static uint32_t qtee8_gf_ver_err = 0xffffffffu;
static uint32_t qtee8_gf_spi_err = 0xffffffffu;
static uint32_t qtee8_gf_spi_val;
static struct qtee8_dyn_region qtee8_gf_cmd_rgn;

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, qtee_ready, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_ready, 0, "SM8850 read-only QTEE client ready state");
SYSCTL_INT(_kern_hakios, OID_AUTO, qtee_shm_mode, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_shm_mode, 0, "SM8850 ShmBridge mode (0=none, 1=hyp, 2=hlos)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, qtee_last_ta_obj, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_last_ta_obj, 0, "Last loaded gfus_v1 compat TA object handle");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gfus_start_err, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_gf_start_err, 0, "Stage 3 gfus_v1 startTap (1000/10) gf_error");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gfus_ver_err, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_gf_ver_err, 0, "Stage 3 gfus_v1 getVersion (1010/105) gf_error");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gfus_spi_err, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_gf_spi_err, 0, "Stage 3 gfus_v1 spiTest (1003/3) gf_error");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gfus_spi_val, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_gf_spi_val, 0, "Stage 3 gfus_v1 spiTest result word (+0x20)");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, qtee_time_ops, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_stats.time_ops, "QTEE TIME listener calls served");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, qtee_rpmb_blocked, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_stats.rpmb_blocked, "QTEE RPMB listener calls hard-blocked (Stage 2b)");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, qtee_fs_blocked, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_stats.fs_blocked, "QTEE FS listener calls hard-blocked (Stage 2b)");
SYSCTL_QUAD(_kern_hakios, OID_AUTO, qtee_gpfs_blocked, CTLFLAG_RD | CTLFLAG_LOCKED,
    &qtee8_stats.gpfs_blocked, "QTEE GPFS listener calls hard-blocked (Stage 2b)");

/* ---- Low-level SMC64 + TrustZone waitq support ---- */

static void
qtee8_waitq_woken(uint32_t queue)
{
	for (size_t i = 0; i < sizeof(qtee8_scm_woken) / sizeof(qtee8_scm_woken[0]); i++) {
		if (__sync_bool_compare_and_swap(&qtee8_scm_woken[i], 0ULL, (uint64_t)queue + 1ULL)) {
			return;
		}
	}
}

static bool
qtee8_waitq_ask(void)
{
#if defined(__arm64__) || defined(__aarch64__)
	uint64_t more = 0;
	do {
		register uint64_t x0 __asm__("x0") = QTEE8_SMC_WAITQ_GET_FAST;
		register uint64_t x1 __asm__("x1") = 0;
		register uint64_t x2 __asm__("x2") = 0;
		register uint64_t x3 __asm__("x3") = 0;
		__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :
		    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
		      "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		if (x0 != 0) {
			return false;
		}
		more = x3;
		if (x2 == 0) {
			break;
		}
		qtee8_waitq_woken((uint32_t)x1);
	} while (more != 0);
	return true;
#else
	return false;
#endif
}

static bool
qtee8_waitq_wait(uint32_t queue)
{
	for (unsigned ms = 0; ms < 5000u && qtee8_waitq_ask(); ms++) {
		for (size_t i = 0; i < sizeof(qtee8_scm_woken) / sizeof(qtee8_scm_woken[0]); i++) {
			if (__sync_bool_compare_and_swap(&qtee8_scm_woken[i], (uint64_t)queue + 1ULL, 0ULL)) {
				return true;
			}
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	hakios_say("qtee8: waitq %#x timed out\n", queue);
	return false;
}

static int64_t
qtee8_smc64(uint64_t smc_id, uint64_t arginfo, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t *r1_out, uint64_t *r2_out, uint64_t *r3_out)
{
#if defined(__arm64__) || defined(__aarch64__)
	uint64_t x0 = smc_id, x1 = arginfo, x2 = a0, x3 = a1, x4 = a2, x5 = a3, x6 = 0;
	unsigned busy_tries = 0;

	for (unsigned tries = 0; tries < 2000u; tries++) {
		register uint64_t rx0 __asm__("x0") = x0;
		register uint64_t rx1 __asm__("x1") = x1;
		register uint64_t rx2 __asm__("x2") = x2;
		register uint64_t rx3 __asm__("x3") = x3;
		register uint64_t rx4 __asm__("x4") = x4;
		register uint64_t rx5 __asm__("x5") = x5;
		register uint64_t rx6 __asm__("x6") = x6;
		register uint64_t rx7 __asm__("x7") = 0;

		__asm__ volatile("smc #0"
		    : "+r"(rx0), "+r"(rx1), "+r"(rx2), "+r"(rx3),
		      "+r"(rx4), "+r"(rx5), "+r"(rx6), "+r"(rx7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");

		if (rx0 == 1ULL) {
			x0 = 1ULL;
			x6 = rx6;
			delay_for_interval(1, NSEC_PER_MSEC);
			continue;
		}
		int64_t sr0 = (rx0 >> 32) == 0 ? (int64_t)(int32_t)rx0 : (int64_t)rx0;
		if (sr0 == QTEE8_SCM_WAITQ_WAKE) {
			qtee8_waitq_woken((uint32_t)rx1);
			x0 = QTEE8_SMC_WAITQ_ACK;
			x1 = 1u;
			x2 = rx2;
			x3 = x4 = x5 = x6 = 0;
			continue;
		}
		if (sr0 == QTEE8_SCM_WAITQ_SLEEP && qtee8_waitq_wait((uint32_t)rx1)) {
			x0 = QTEE8_SMC_WAITQ_RESUME;
			x1 = 1u;
			x2 = rx2;
			x3 = x4 = x5 = x6 = 0;
			continue;
		}
		if ((sr0 == -12 || sr0 == -3145800) && busy_tries < 200u) {
			busy_tries++;
			x0 = smc_id;
			x1 = arginfo;
			x2 = a0;
			x3 = a1;
			x4 = a2;
			x5 = a3;
			x6 = 0;
			IOSleep(20);
			continue;
		}
		if (r1_out != NULL) {
			*r1_out = rx1;
		}
		if (r2_out != NULL) {
			*r2_out = rx2;
		}
		if (r3_out != NULL) {
			*r3_out = rx3;
		}
		return sr0;
	}
	return -ETIMEDOUT;
#else
	(void)smc_id; (void)arginfo; (void)a0; (void)a1; (void)a2; (void)a3;
	(void)r1_out; (void)r2_out; (void)r3_out;
	return -ENOTSUP;
#endif
}

/* ---- ShmBridge management ---- */

static void
qtee8_shm_enable(void)
{
	uint64_t r1 = 0;
	int64_t sr = qtee8_smc64(QTEE8_SMC_SHM_ENABLE, 0, 0, 0, 0, 0, &r1, NULL, NULL);
	int64_t st = (sr != 0) ? sr : (int64_t)(int32_t)r1;

	if (st == 0 || st == 15) {
		qtee8_shm_enabled = true;
	} else if (st == QTEE8_SHM_NOT_SUPPORTED) {
		qtee8_shm_enabled = false;
	} else {
		qtee8_shm_enabled = true;
	}
	hakios_say("qtee8: shmbridge enable sr=%lld r1=%lld -> enabled=%u\n",
	    (long long)sr, (long long)r1, qtee8_shm_enabled ? 1u : 0u);
}

static int
qtee8_shm_create_try(uint64_t pa, size_t size, int mode, uint64_t *handle_out)
{
	uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0, r1 = 0, r2 = 0;
	qtee8_shm_pack_create(pa, size, mode, &a0, &a1, &a2, &a3);

	int64_t sr = qtee8_smc64(QTEE8_SMC_SHM_CREATE, 4ULL, a0, a1, a2, a3, &r1, &r2, NULL);
	if (sr == 0 && (int32_t)r1 == 0) {
		*handle_out = r2;
		return 0;
	}
	hakios_say("qtee8: shmbridge create mode=%d pa=%#llx sz=%zu failed (sr=%lld r1=%lld)\n",
	    mode, (unsigned long long)pa, size, (long long)sr, (long long)(int32_t)r1);
	return EIO;
}

static int
qtee8_shm_alloc(struct qtee8_shm *shm, size_t size)
{
	vm_offset_t va = 0;
	size_t alloc_sz = round_page(size);

	bzero(shm, sizeof(*shm));
	if (kmem_alloc_contig(kernel_map, &va, alloc_sz, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return ENOMEM;
	}
	uint64_t pa = kvtophys(va);
	if (pa == 0) {
		kmem_free(kernel_map, va, alloc_sz);
		return EFAULT;
	}
	FlushPoC_DcacheRegion(va, alloc_sz);

	shm->va = (uint8_t *)va;
	shm->pa = pa;
	shm->size = alloc_sz;

	if (qtee8_shm_enabled) {
		int e = EIO;
		if (qtee8_shm_mode != 0) {
			e = qtee8_shm_create_try(pa, alloc_sz, qtee8_shm_mode, &shm->bridge_handle);
		} else if (qtee8_shm_create_try(pa, alloc_sz, 1, &shm->bridge_handle) == 0) {
			qtee8_shm_mode = 1;
			e = 0;
		} else if (qtee8_shm_create_try(pa, alloc_sz, 2, &shm->bridge_handle) == 0) {
			qtee8_shm_mode = 2;
			e = 0;
		}
		if (e == 0) {
			shm->registered = true;
		} else {
			/* Retry once after a short sleep in case TrustZone returned waitq sleep (sr=2). */
			IOSleep(100);
			int retry_mode = qtee8_shm_mode != 0 ? qtee8_shm_mode : 1;
			if (qtee8_shm_create_try(pa, alloc_sz, retry_mode, &shm->bridge_handle) == 0) {
				shm->registered = true;
			} else {
				hakios_say("qtee8: shmbridge create retry failed; leaving shm_enabled intact for later calls\n");
			}
		}
	}
	return 0;
}

/* ---- Inbound callback dispatcher (strictly read-only Stage 2b listeners) ---- */

static struct qtee8_dyn_region *
qtee8_dyn_region_by_objid(uint16_t objid)
{
	if (objid < QTEE8_DYN_RGN_OBJID_BASE) {
		return NULL;
	}
	uint32_t slot = (uint32_t)(objid - QTEE8_DYN_RGN_OBJID_BASE);
	if (slot >= QTEE8_COMPAT_MAX_SLOTS || !qtee8_dyn_regions[slot].used) {
		return NULL;
	}
	return &qtee8_dyn_regions[slot];
}

static void
qtee8_listener_dispatch(struct qtee8_listener *l)
{
	switch (l->lid) {
	case QTEE8_LID_TIME: {
		clock_sec_t sec = 0;
		clock_nsec_t nsec = 0;
		clock_get_calendar_nanotime(&sec, &nsec);
		qtee8_dispatch_time_ro(l->shm.va, l->shm.size, (uint64_t)sec, (uint32_t)nsec, &qtee8_stats);
		return;
	}
	case QTEE8_LID_RPMB:
		qtee8_dispatch_rpmb_ro_block(l->shm.va, l->shm.size, &qtee8_stats);
		return;
	case QTEE8_LID_FS:
		qtee8_dispatch_fs_ro_block(l->shm.va, l->shm.size, false, &qtee8_stats);
		return;
	case QTEE8_LID_GPFS:
		qtee8_dispatch_fs_ro_block(l->shm.va, l->shm.size, true, &qtee8_stats);
		return;
	default:
		return;
	}
}

static void
qtee8_handle_inbound_cb(void)
{
	struct qtee8_cb_req *cb = (struct qtee8_cb_req *)qtee8_out_shm.va;
	if (qtee8_out_shm.size < sizeof(*cb) + QTEE8_MAX_ARGS * sizeof(union qtee8_tz_arg)) {
		return;
	}
	uint32_t h = cb->hdr.tzhandle;
	uint32_t op = cb->hdr.op & 0xffffu;
	uint32_t counts = cb->hdr.counts;
	qtee8_last_cb_h = h;
	qtee8_last_cb_op = op;
	qtee8_last_cb_counts = counts;
	qtee8_last_cb_res = -9999;

	if (!QTEE8_HANDLE_IS_LOCAL(h)) {
		cb->result = QTEE8_OBJ_ERR_BADOBJ;
		return;
	}
	uint16_t srvr = QTEE8_HANDLE_SRVR(h);
	uint16_t objid = QTEE8_HANDLE_OBJID(h);

	if (srvr == QTEE8_KRNL_SRVR_ID) {
		switch (op) {
		case 0u: { /* MAP_REGION */
			if (counts != QTEE8_COUNTS_PACK(0, 1, 1, 1) ||
			    cb->args[0].b.offset > qtee8_out_shm.size ||
			    sizeof(struct qtee8_map_info) > qtee8_out_shm.size - cb->args[0].b.offset) {
				cb->result = QTEE8_OBJ_ERR_INVALID;
				return;
			}
			uint32_t rgn_h = (uint32_t)cb->args[1].handle;
			uint16_t rgn_idx = QTEE8_HANDLE_OBJID(rgn_h);
			if (!QTEE8_HANDLE_IS_LOCAL(rgn_h) || QTEE8_HANDLE_SRVR(rgn_h) != QTEE8_MEM_RGN_SRVR_ID ||
			    rgn_idx < 1u) {
				cb->result = QTEE8_OBJ_ERR_BADOBJ;
				return;
			}
			uint64_t rgn_pa = 0, rgn_len = 0;
			uint32_t map_h = 0;
			if (rgn_idx <= QTEE8_NUM_LISTENERS) {
				struct qtee8_listener *l = &qtee8_listeners[rgn_idx - 1u];
				rgn_pa = l->shm.pa;
				rgn_len = l->shm.size;
				map_h = l->mem_map_handle;
			} else {
				struct qtee8_dyn_region *dr = qtee8_dyn_region_by_objid(rgn_idx);
				if (dr == NULL) {
					cb->result = QTEE8_OBJ_ERR_BADOBJ;
					return;
				}
				rgn_pa = dr->shm.pa;
				rgn_len = dr->shm.size;
				map_h = dr->mem_map_handle;
			}
			struct qtee8_map_info info = { .paddr = rgn_pa, .len = rgn_len, .perms = QTEE8_PERM_RW };
			qtee8_cb_rgn_h = rgn_h;
			qtee8_cb_rgn_pa = rgn_pa;
			qtee8_cb_rgn_sz = (uint32_t)rgn_len;
			memcpy(qtee8_out_shm.va + cb->args[0].b.offset, &info, sizeof(info));
			cb->args[2].handle = (int32_t)map_h;
			cb->result = QTEE8_OBJ_OK;
			return;
		}
		case 1u: /* YIELD */
			cb->result = QTEE8_OBJ_OK;
			return;
		case 2u: { /* SLEEP */
			if (counts == QTEE8_COUNTS_PACK(1, 0, 0, 0) &&
			    cb->args[0].b.size >= sizeof(uint32_t) &&
			    cb->args[0].b.offset <= qtee8_out_shm.size &&
			    sizeof(uint32_t) <= qtee8_out_shm.size - cb->args[0].b.offset) {
				uint32_t ms = qtee8_rd_u32(qtee8_out_shm.va + cb->args[0].b.offset);
				IOSleep(MIN(ms, 5000u));
				cb->result = QTEE8_OBJ_OK;
			} else {
				cb->result = QTEE8_OBJ_ERR_INVALID;
			}
			return;
		}
		default:
			cb->result = QTEE8_OBJ_ERR_INVALID;
			return;
		}
	}

	if (srvr == QTEE8_MEM_MAP_SRVR_ID || srvr == QTEE8_MEM_RGN_SRVR_ID) {
		cb->result = (op == QTEE8_OP_RELEASE || op == QTEE8_OP_RETAIN) ? QTEE8_OBJ_OK : QTEE8_OBJ_ERR_INVALID;
		return;
	}

	if (srvr == QTEE8_CBOBJ_SRVR_ID && objid >= 1u && objid <= QTEE8_NUM_LISTENERS) {
		struct qtee8_listener *l = &qtee8_listeners[objid - 1u];
		if (op == 0u) {
			FlushPoC_DcacheRegion((vm_offset_t)l->shm.va, l->shm.size);
			qtee8_listener_dispatch(l);
			FlushPoC_DcacheRegion((vm_offset_t)l->shm.va, l->shm.size);
			if (counts == 0x4020u) {
				cb->args[0].b.size &= ~3u;
				if (cb->args[1].b.size >= 4u &&
				    cb->args[1].b.offset <= qtee8_out_shm.size &&
				    4u <= qtee8_out_shm.size - cb->args[1].b.offset) {
					qtee8_wr_u32(qtee8_out_shm.va + cb->args[1].b.offset, 0);
				}
				for (int i = 2; i < 6; i++) {
					cb->args[i].handle = 0;
				}
			}
			cb->result = QTEE8_OBJ_OK;
			return;
		}
		if (op == 1u || op == QTEE8_OP_RETAIN || op == QTEE8_OP_RELEASE) {
			cb->result = QTEE8_OBJ_OK;
			return;
		}
		cb->result = QTEE8_OBJ_ERR_INVALID;
		return;
	}
	qtee8_ucb_h = h;
	qtee8_ucb_op = op;
	qtee8_ucb_cnt = counts;
	cb->result = QTEE8_OBJ_ERR_BADOBJ;
}

/* ---- SMCInvoke object invocation ---- */

struct qtee8_buf_arg {
	void  *ptr;
	size_t size;
	size_t out_len;
	size_t raw_len;
};

static int
qtee8_invoke(uint32_t obj, uint32_t op,
    struct qtee8_buf_arg *bi, uint32_t n_bi,
    struct qtee8_buf_arg *bo, uint32_t n_bo,
    const uint32_t *oi, uint32_t n_oi,
    uint32_t *oo, uint32_t n_oo,
    int32_t *obj_result_out)
{
	uint32_t n_total = n_bi + n_bo + n_oi + n_oo;
	if (n_total > QTEE8_MAX_ARGS || qtee8_in_shm.va == NULL || qtee8_out_shm.va == NULL) {
		return EINVAL;
	}

	bzero(qtee8_in_shm.va, qtee8_in_shm.size);
	bzero(qtee8_out_shm.va, qtee8_out_shm.size);

	struct qtee8_msg_hdr *hdr = (struct qtee8_msg_hdr *)qtee8_in_shm.va;
	union qtee8_tz_arg *args = (union qtee8_tz_arg *)(qtee8_in_shm.va + sizeof(*hdr));
	size_t off = QTEE8_ALIGN8(sizeof(*hdr) + (size_t)n_total * sizeof(*args));
	uint32_t idx = 0;

	hdr->tzhandle = obj;
	hdr->op = op;
	hdr->counts = QTEE8_COUNTS_PACK(n_bi, n_bo, n_oi, n_oo);

	for (uint32_t i = 0; i < n_bi; i++, idx++) {
		if (off + bi[i].size > qtee8_in_shm.size) {
			return E2BIG;
		}
		args[idx].b.offset = (uint32_t)off;
		args[idx].b.size = (uint32_t)bi[i].size;
		if (bi[i].size > 0 && bi[i].ptr != NULL) {
			memcpy(qtee8_in_shm.va + off, bi[i].ptr, bi[i].size);
		}
		off += QTEE8_ALIGN8(bi[i].size);
	}
	for (uint32_t i = 0; i < n_bo; i++, idx++) {
		if (off + bo[i].size > qtee8_in_shm.size) {
			return E2BIG;
		}
		bo[i].out_len = 0;
		bo[i].raw_len = 0;
		args[idx].b.offset = (uint32_t)off;
		args[idx].b.size = (uint32_t)bo[i].size;
		off += QTEE8_ALIGN8(bo[i].size);
	}
	for (uint32_t i = 0; i < n_oi; i++, idx++) {
		args[idx].handle = (int32_t)oi[i];
	}
	for (uint32_t i = 0; i < n_oo; i++, idx++) {
		args[idx].handle = 0;
	}

	FlushPoC_DcacheRegion((vm_offset_t)qtee8_in_shm.va, qtee8_in_shm.size);
	FlushPoC_DcacheRegion((vm_offset_t)qtee8_out_shm.va, qtee8_out_shm.size);

	uint64_t resp_type = 0, r2 = 0, r3 = 0;
	int64_t sr = qtee8_smc64(qtee8_invoke_smc_id, QTEE8_INVOKE_PARAM_ID,
	    qtee8_in_shm.pa, qtee8_in_shm.size, qtee8_out_shm.pa, qtee8_out_shm.size,
	    &resp_type, &r2, &r3);
	if (sr == -1 && qtee8_invoke_smc_id == QTEE8_SMC_INVOKE) {
		qtee8_invoke_smc_id = QTEE8_SMC_INVOKE_LEGACY;
		sr = qtee8_smc64(qtee8_invoke_smc_id, QTEE8_INVOKE_PARAM_ID,
		    qtee8_in_shm.pa, qtee8_in_shm.size, qtee8_out_shm.pa, qtee8_out_shm.size,
		    &resp_type, &r2, &r3);
	}
	if (sr != 0) {
		hakios_say("qtee8: smc invoke obj=%u op=%u failed sr=%lld\n", obj, op, (long long)sr);
		return EIO;
	}

	uint32_t cb_iter = 0;
	qtee8_last_cb_iters = 0;
	while (resp_type == QTEE8_RESULT_INBOUND_REQ) {
		if (++cb_iter > QTEE8_MAX_CALLBACKS) {
			qtee8_last_cb_iters = cb_iter;
			hakios_say("qtee8: exceeded max callbacks (%u)\n", QTEE8_MAX_CALLBACKS);
			return ELOOP;
		}
		FlushPoC_DcacheRegion((vm_offset_t)qtee8_out_shm.va, qtee8_out_shm.size);
		qtee8_handle_inbound_cb();
		qtee8_last_cb_res = ((struct qtee8_cb_req *)qtee8_out_shm.va)->result;
		FlushPoC_DcacheRegion((vm_offset_t)qtee8_out_shm.va, qtee8_out_shm.size);

		sr = qtee8_smc64(QTEE8_SMC_CB_RSP, QTEE8_CB_RSP_PARAM_ID,
		    qtee8_out_shm.pa, qtee8_out_shm.size, 0, 0,
		    &resp_type, &r2, &r3);
		if (sr != 0) {
			qtee8_last_cb_iters = cb_iter;
			hakios_say("qtee8: smc cb_rsp failed sr=%lld\n", (long long)sr);
			return EIO;
		}
	}
	qtee8_last_cb_iters = cb_iter;

	FlushPoC_DcacheRegion((vm_offset_t)qtee8_in_shm.va, qtee8_in_shm.size);
	int32_t obj_res = (int32_t)r2;
	if (obj_result_out != NULL) {
		*obj_result_out = obj_res;
	}
	if (obj_res != QTEE8_OBJ_OK) {
		qtee8_last_r3 = r3;
		hakios_say("qtee8: invoke obj=%u op=%u counts=%#x -> res=%d r3=%#llx cbs=%u\n",
		    obj, op, hdr->counts, obj_res, (unsigned long long)r3, cb_iter);
		return 0;
	}
	for (uint32_t i = 0; i < n_bo; i++) {
		uint32_t ai = n_bi + i;
		uint32_t roff = args[ai].b.offset;
		uint32_t rlen = args[ai].b.size;
		if (roff > qtee8_in_shm.size || rlen > qtee8_in_shm.size - roff) {
			return EPROTO;
		}
		bo[i].raw_len = (size_t)rlen;
		size_t copy_len = MIN((size_t)rlen, bo[i].size);
		if (copy_len > 0 && bo[i].ptr != NULL) {
			memcpy(bo[i].ptr, qtee8_in_shm.va + roff, copy_len);
		}
		bo[i].out_len = copy_len;
	}
	for (uint32_t i = 0; i < n_oo; i++) {
		oo[i] = (uint32_t)args[n_bi + n_bo + n_oi + i].handle;
	}
	return 0;
}

static int
qtee8_client_env_open(uint32_t uid, uint32_t *obj_out)
{
	uint32_t uid_le = uid;
	struct qtee8_buf_arg bi = { .ptr = &uid_le, .size = sizeof(uid_le) };
	int32_t res = -1;
	int e = qtee8_invoke(qtee8_client_env, QTEE8_CLIENTENV_OP_OPEN,
	    &bi, 1, NULL, 0, NULL, 0, obj_out, 1, &res);
	if (e != 0 || res != QTEE8_OBJ_OK || *obj_out == QTEE8_OBJ_NULL) {
		hakios_say("qtee8: IClientEnv_open(uid=%#x) failed (e=%d res=%d obj=%u)\n",
		    uid, e, res, *obj_out);
		return e != 0 ? e : EIO;
	}
	return 0;
}

/* ---- Firmware reader (RAM disk fw/ first, then /fw/ on root volume) ---- */

static bool
qtee8_fw_read_alloc(const char *name, uint8_t **buf_out, uint64_t *size_out, bool *owned_out)
{
	uint64_t size = 0;
	const uint8_t *img = hakios_image_file("fw", name, &size, NULL);
	if (img != NULL && size > 0 && size <= QTEE8_COMPAT_MAX_MBN_SIZE) {
		*buf_out = __DECONST(uint8_t *, img);
		*size_out = size;
		*owned_out = false;
		return true;
	}
	if (rootvnode == NULLVP) {
		return false;
	}
	char path[96];
	snprintf(path, sizeof(path), "/fw/%s", name);
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	if (vnode_lookup(path, 0, &vp, ctx) != 0) {
		return false;
	}
	struct vnode_attr attr;
	VATTR_INIT(&attr);
	VATTR_WANTED(&attr, va_data_size);
	if (vnode_getattr(vp, &attr, ctx) != 0 || attr.va_data_size == 0 ||
	    attr.va_data_size > QTEE8_COMPAT_MAX_MBN_SIZE) {
		vnode_put(vp);
		return false;
	}
	uint8_t *data = kalloc_data((size_t)attr.va_data_size, Z_WAITOK);
	if (data == NULL) {
		vnode_put(vp);
		return false;
	}
	int left = 0;
	int error = vn_rdwr(UIO_READ, vp, (caddr_t)data, (int)attr.va_data_size, 0,
	    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &left, vfs_context_proc(ctx));
	vnode_put(vp);
	if (error != 0 || left != 0) {
		kfree_data(data, (size_t)attr.va_data_size);
		return false;
	}
	*buf_out = data;
	*size_out = attr.va_data_size;
	*owned_out = true;
	return true;
}

static bool
qtee8_read_seg_cb(void *ctx, uint32_t seg_index, uint64_t *size_out, void *dst, uint64_t cap)
{
	const char *fw_base = (const char *)ctx;
	char seg_name[64];
	uint8_t *buf = NULL;
	uint64_t sz = 0;
	bool owned = false;

	snprintf(seg_name, sizeof(seg_name), "%s.b%02u", fw_base, (unsigned)seg_index);
	if (!qtee8_fw_read_alloc(seg_name, &buf, &sz, &owned)) {
		return false;
	}
	*size_out = sz;
	bool ok = (sz <= cap);
	if (ok && dst != NULL) {
		memcpy(dst, buf, (size_t)sz);
	}
	if (owned) {
		kfree_data(buf, (size_t)sz);
	}
	return ok;
}

static int
qtee8_setup_transport_locked(void)
{
	if (qtee8_ready) {
		return 0;
	}
	if (qtee8_in_shm.va == NULL && qtee8_out_shm.va == NULL) {
		qtee8_shm_enable();
	}
	if (qtee8_in_shm.va == NULL && qtee8_shm_alloc(&qtee8_in_shm, QTEE8_MSG_BUF_SIZE) != 0) {
		return ENOMEM;
	}
	if (qtee8_out_shm.va == NULL && qtee8_shm_alloc(&qtee8_out_shm, QTEE8_MSG_BUF_SIZE) != 0) {
		return ENOMEM;
	}
	if (qtee8_client_env == QTEE8_OBJ_NULL) {
		uint32_t cred = QTEE8_OBJ_NULL;
		int32_t res = -1;
		int e = qtee8_invoke(QTEE8_OBJ_ROOT, QTEE8_ROOT_OP_REG_CRED,
		    NULL, 0, NULL, 0, &cred, 1, &qtee8_client_env, 1, &res);
		if (e == 0 && res == QTEE8_OBJ_ERR_INVALID) {
			e = qtee8_invoke(QTEE8_OBJ_ROOT, QTEE8_ROOT_OP_REG_LEGACY,
			    NULL, 0, NULL, 0, &cred, 1, &qtee8_client_env, 1, &res);
		}
		if (e != 0 || res != QTEE8_OBJ_OK || qtee8_client_env == QTEE8_OBJ_NULL) {
			hakios_say("qtee8: root clientEnv open failed (e=%d res=%d)\n", e, res);
			return e != 0 ? e : EIO;
		}
		hakios_say("qtee8: clientEnv opened (handle=%u shm_mode=%d)\n",
		    qtee8_client_env, qtee8_shm_mode);
	}

	/* Register strictly read-only Stage 2b listeners (TIME live; RPMB/FS/GPFS hard-blocked). */
	for (uint32_t i = 0; i < QTEE8_NUM_LISTENERS; i++) {
		struct qtee8_listener *l = &qtee8_listeners[i];
		if (l->active) {
			continue;
		}
		if (l->shm.va == NULL && qtee8_shm_alloc(&l->shm, QTEE8_LISTENER_BUF_SIZE) != 0) {
			return ENOMEM;
		}
		l->cbo_handle = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_CBOBJ_SRVR_ID, i + 1u);
		l->mem_rgn_handle = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_RGN_SRVR_ID, i + 1u);
		l->mem_map_handle = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_MAP_SRVR_ID, i + 1u);

		if (qtee8_client_env_open(QTEE8_UID_REG_LISTENER, &l->reg_obj) != 0) {
			continue;
		}
		uint32_t lid = l->lid;
		struct qtee8_buf_arg bi = { .ptr = &lid, .size = sizeof(lid) };
		uint32_t oi[2] = { l->cbo_handle, l->mem_rgn_handle };
		int32_t res = -1;
		int e = qtee8_invoke(l->reg_obj, 0u, &bi, 1, NULL, 0, oi, 2, NULL, 0, &res);
		if (e == 0 && res == QTEE8_OBJ_ERR_BUSY) {
			uint64_t dr1 = 0;
			(void)qtee8_smc64(QTEE8_SMC_QSEOS_DEREG_LID, 1ULL, lid, 0, 0, 0, &dr1, NULL, NULL);
			res = -1;
			e = qtee8_invoke(l->reg_obj, 0u, &bi, 1, NULL, 0, oi, 2, NULL, 0, &res);
		}
		if (e == 0 && res == QTEE8_OBJ_OK) {
			l->active = true;
			qtee8_gf_lmask |= (1u << i);
			hakios_say("qtee8: listener %s (lid=%#x) registered (read-only)\n", l->name, l->lid);
		} else {
			hakios_say("qtee8: listener %s (lid=%#x) failed (e=%d res=%d)\n", l->name, l->lid, e, res);
		}
	}

	if (qtee8_compat_loader == QTEE8_OBJ_NULL &&
	    qtee8_client_env_open(QTEE8_UID_COMPAT_APPLOADER, &qtee8_compat_loader) == 0) {
		hakios_say("qtee8: CQSEEComCompatAppLoader (uid=0x7a) opened (handle=%u)\n",
		    qtee8_compat_loader);
	}
	/* NOTE: Do NOT call QTEE8_SMC_REGISTER_LOG_BUF (0x72000106) on popsicle: caused reboot in r24. */
	qtee8_ready = 1;
	return 0;
}

/* A/B check: test builtin keymaster64 OP_LOOKUP + read-only 0x220e over OP_SEND. */
static void
qtee8_probe_km_locked(void)
{
	if (qtee8_compat_loader == QTEE8_OBJ_NULL) {
		return;
	}
	const char *km_name = "keymaster64";
	uint32_t arch_type = 0;
	uint32_t km_obj = QTEE8_OBJ_NULL;
	struct qtee8_buf_arg bi = { .ptr = __DECONST(char *, km_name), .size = strlen(km_name) };
	struct qtee8_buf_arg bo = { .ptr = &arch_type, .size = sizeof(arch_type) };
	int32_t res = -1;
	int e = qtee8_invoke(qtee8_compat_loader, QTEE8_COMPAT_LOADER_OP_LOOKUP,
	    &bi, 1, &bo, 1, NULL, 0, &km_obj, 1, &res);
	qtee8_km_e = e;
	qtee8_km_res = res;
	qtee8_km_arch = arch_type;
	if (e != 0 || res != QTEE8_OBJ_OK || km_obj == QTEE8_OBJ_NULL) {
		hakios_say("qtee8: km lookup failed e=%d res=%d\n", e, res);
		return;
	}
	uint8_t req[4] = { 0x0e, 0x22, 0x00, 0x00 }; /* 0x220e KM_NEW_GET_HMAC_SHARING_PARAMS (RO) */
	uint8_t req_echo[4] = { 0 };
	uint8_t rsp[256];
	uint8_t rsp_out[256];
	bzero(rsp, sizeof(rsp));
	bzero(rsp_out, sizeof(rsp_out));
	uint32_t is64 = (arch_type == 1u) ? 0u : 1u;
	struct qtee8_buf_arg sbi[4] = {
		{ .ptr = req, .size = sizeof(req) },
		{ .ptr = rsp, .size = sizeof(rsp) },
		{ .ptr = NULL, .size = 0 },
		{ .ptr = &is64, .size = sizeof(is64) },
	};
	struct qtee8_buf_arg sbo[2] = {
		{ .ptr = req_echo, .size = sizeof(req_echo) },
		{ .ptr = rsp_out, .size = sizeof(rsp_out) },
	};
	uint32_t soi[4] = { QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL };
	int32_t sres = -1;
	int se = qtee8_invoke(km_obj, QTEE8_COMPAT_APP_OP_SEND, sbi, 4, sbo, 2, soi, 4, NULL, 0, &sres);
	qtee8_km_cb = qtee8_last_cb_iters;
	qtee8_km_send_err = (((uint32_t)se & 0xffffu) << 16) | ((uint32_t)sres & 0xffffu);
	hakios_say("qtee8: km 0x220e se=%d sres=%d st=%d clen=%u cb=%u\n",
	    se, sres, (int32_t)qtee8_rd_u32(rsp_out), qtee8_rd_u32(rsp_out + 4), qtee8_km_cb);
	/* Control check: compare OP_RETAIN on live keymaster64 handle vs gfus_v1 (-92). */
	int32_t km_rres = -1;
	int km_re = qtee8_invoke(km_obj, QTEE8_OP_RETAIN, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &km_rres);
	qtee8_km_ret_res = (km_re == 0) ? km_rres : -km_re;
	if (km_re == 0 && km_rres == QTEE8_OBJ_OK) {
		int32_t krel = 0;
		(void)qtee8_invoke(km_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &krel);
	}
	int32_t cres = 0;
	(void)qtee8_invoke(km_obj, QTEE8_COMPAT_APP_OP_DISCONNECT, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &cres);
	(void)qtee8_invoke(km_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &cres);
}

static int
qtee8_send_gf_cmd_locked(uint32_t app_obj, uint32_t arch_type,
    uint8_t *cmd_buf, uint32_t cmd_len, uint32_t *env_err_out, uint32_t *cmd_err_out)
{
	if (app_obj == QTEE8_OBJ_NULL || cmd_buf == NULL || cmd_len < sizeof(struct gf_cmd_hdr) ||
	    cmd_len > GF_QSEE_SHARED_BUF_SIZE) {
		return EINVAL;
	}
	if (!qtee8_gf_cmd_rgn.used) {
		if (qtee8_shm_alloc(&qtee8_gf_cmd_rgn.shm, GF_QSEE_SHARED_BUF_SIZE) != 0) {
			return ENOMEM;
		}
		qtee8_dyn_regions[1].used = true;
		qtee8_dyn_regions[1].shm = qtee8_gf_cmd_rgn.shm;
		qtee8_dyn_regions[1].mem_rgn_handle =
		    QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_RGN_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE + 1u);
		qtee8_dyn_regions[1].mem_map_handle =
		    QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_MAP_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE + 1u);
		qtee8_gf_cmd_rgn = qtee8_dyn_regions[1];
	}

	bzero(qtee8_gf_cmd_rgn.shm.va, qtee8_gf_cmd_rgn.shm.size);
	memcpy(qtee8_gf_cmd_rgn.shm.va, cmd_buf, cmd_len);
	FlushPoC_DcacheRegion((vm_offset_t)qtee8_gf_cmd_rgn.shm.va, qtee8_gf_cmd_rgn.shm.size);

	uint8_t req[GF_QSEE_ENVELOPE_SIZE];
	uint8_t req_echo[GF_QSEE_ENVELOPE_SIZE];
	uint8_t resp[GF_QSEE_ENVELOPE_SIZE];
	uint8_t resp_out[GF_QSEE_ENVELOPE_SIZE];
	clock_sec_t sec = 0;
	clock_nsec_t nsec = 0;
	clock_get_calendar_nanotime(&sec, &nsec);
	uint32_t seq = ++qtee8_gf_seq;
	qtee8_gf_envelope_encode(req, cmd_len, seq, (uint64_t)sec * 1000ULL,
	    0u, 0u, GF_QSEE_SHARED_BUF_SIZE);
	bzero(req_echo, sizeof(req_echo));
	bzero(resp, sizeof(resp));
	bzero(resp_out, sizeof(resp_out));

	/* Verified from libQSEEComAPI.so QSEECom_send_modified_cmd (OP_SEND, counts=0x0424)
	 * with separate output buffers matching annibale_qtee_compat_send() (no input/output aliasing). */
	uint32_t offsets[4] = { GF_QSEE_CMD_BUF_OFFSET, 0u, 0u, 0u };
	uint32_t is64 = (arch_type == 2u) ? 1u : 0u;
	struct qtee8_buf_arg bi[4] = {
		{ .ptr = req, .size = sizeof(req) },
		{ .ptr = resp, .size = sizeof(resp) },
		{ .ptr = offsets, .size = sizeof(offsets) },
		{ .ptr = &is64, .size = sizeof(is64) },
	};
	struct qtee8_buf_arg bo[2] = {
		{ .ptr = req_echo, .size = sizeof(req_echo) },
		{ .ptr = resp_out, .size = sizeof(resp_out) },
	};
	uint32_t oi[4] = { qtee8_gf_cmd_rgn.mem_rgn_handle, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL };
	int32_t res = -1;
	int e = qtee8_invoke(app_obj, QTEE8_COMPAT_APP_OP_SEND, bi, 4, bo, 2, oi, 4, NULL, 0, &res);

	FlushPoC_DcacheRegion((vm_offset_t)qtee8_gf_cmd_rgn.shm.va, qtee8_gf_cmd_rgn.shm.size);
	memcpy(cmd_buf, qtee8_gf_cmd_rgn.shm.va, cmd_len);

	if (env_err_out != NULL) {
		*env_err_out = qtee8_gf_envelope_error(resp_out);
	}
	if (cmd_err_out != NULL) {
		*cmd_err_out = qtee8_gf_cmd_error(cmd_buf, cmd_len);
	}
	if (e != 0 || res != QTEE8_OBJ_OK) {
		hakios_say("qtee8: gfus send(t=%u id=%u len=%u) invoke failed e=%d res=%d\n",
		    qtee8_rd_u32(cmd_buf + 4), qtee8_rd_u32(cmd_buf + 8), cmd_len, e, res);
		if (cmd_err_out != NULL) {
			*cmd_err_out = (((uint32_t)e & 0xffffu) << 16) | ((uint32_t)res & 0xffffu);
		}
		return e != 0 ? e : EIO;
	}
	return 0;
}

static uint32_t
qtee8_fresh_load_gfus_locked(struct qtee8_dyn_region *r, uint32_t prev_obj)
{
	if (prev_obj != QTEE8_OBJ_NULL) {
		int32_t ures = 0;
		(void)qtee8_invoke(prev_obj, QTEE8_COMPAT_APP_OP_UNLOAD, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ures);
		(void)qtee8_invoke(prev_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ures);
	}
	const char *ta_name = "fingerprint"; /* gfus_v1.b02 metadata: n=fingerprint */
	uint32_t app_obj = QTEE8_OBJ_NULL;
	struct qtee8_buf_arg bi = { .ptr = __DECONST(char *, ta_name), .size = strlen(ta_name) };
	uint32_t oi = r->mem_rgn_handle;
	int32_t res = -1;
	int e = qtee8_invoke(qtee8_compat_loader, QTEE8_COMPAT_LOADER_OP_REGION,
	    &bi, 1, NULL, 0, &oi, 1, &app_obj, 1, &res);
	if (e == 0 && res == QTEE8_OBJ_OK && app_obj != QTEE8_OBJ_NULL) {
		qtee8_last_ta_obj = app_obj;
		return app_obj;
	}
	return QTEE8_OBJ_NULL;
}

static uint32_t
qtee8_probe_gfus_ro_cmds_locked(struct qtee8_dyn_region *r, uint32_t app_obj, uint32_t arch_type)
{
	uint8_t cmd[GF_GET_VERSION_SIZE];
	uint32_t env_err = 0, cmd_err = 0;
	uint32_t is64 = (arch_type == 2u) ? 1u : 0u;

	qtee8_gf_arch = arch_type;

	/* Exp A (fresh obj): Direct OP_SEND 64B envelope (K90 annibale_qtee_compat.inc layout, no MAP_REGION). */
	{
		uint8_t dreq[GF_QSEE_ENVELOPE_SIZE], drsp[GF_QSEE_ENVELOPE_SIZE];
		uint8_t decho[GF_QSEE_ENVELOPE_SIZE], drsp_out[GF_QSEE_ENVELOPE_SIZE];
		clock_sec_t sec = 0; clock_nsec_t nsec = 0;
		clock_get_calendar_nanotime(&sec, &nsec);
		qtee8_gf_envelope_encode(dreq, GF_START_TAP_SIZE, ++qtee8_gf_seq,
		    (uint64_t)sec * 1000ULL, 0u, 0u, GF_QSEE_ENVELOPE_SIZE);
		bzero(drsp, sizeof(drsp));
		bzero(decho, sizeof(decho));
		bzero(drsp_out, sizeof(drsp_out));
		struct qtee8_buf_arg dbi[4] = {
			{ .ptr = dreq, .size = sizeof(dreq) },
			{ .ptr = drsp, .size = sizeof(drsp) },
			{ .ptr = NULL, .size = 0 },
			{ .ptr = &is64, .size = sizeof(is64) },
		};
		struct qtee8_buf_arg dbo[2] = {
			{ .ptr = decho, .size = sizeof(decho) },
			{ .ptr = drsp_out, .size = sizeof(drsp_out) },
		};
		uint32_t doi[4] = { QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL };
		int32_t dres = -1;
		int de = qtee8_invoke(app_obj, QTEE8_COMPAT_APP_OP_SEND, dbi, 4, dbo, 2, doi, 4, NULL, 0, &dres);
		qtee8_gf_dir_cb = qtee8_last_cb_iters;
		qtee8_gf_dir_err = (((uint32_t)de & 0xffffu) << 16) | ((uint32_t)dres & 0xffffu);
		if (dres != QTEE8_OBJ_OK) {
			qtee8_gf_r3 = qtee8_last_r3;
		}
		if (de == 0 && dres == QTEE8_OBJ_OK) {
			hakios_say("qtee8: gfus expA direct64 OK env_err=%u cb=%u\n",
			    qtee8_gf_envelope_error(drsp_out), qtee8_gf_dir_cb);
		}
	}

	/* Exp B (fresh obj if Exp A failed): Direct OP_SEND 288B inner startTap cmd (no modified fd). */
	if (qtee8_gf_dir_err != 0u) {
		app_obj = qtee8_fresh_load_gfus_locked(r, app_obj);
		if (app_obj != QTEE8_OBJ_NULL) {
			uint8_t breq[GF_START_TAP_SIZE], brsp[GF_START_TAP_SIZE];
			uint8_t becho[GF_START_TAP_SIZE], brsp_out[GF_START_TAP_SIZE];
			qtee8_gf_cmd_encode(breq, sizeof(breq), GF_TARGET_BASE, GF_CMD_START_TAP);
			bzero(brsp, sizeof(brsp));
			bzero(becho, sizeof(becho));
			bzero(brsp_out, sizeof(brsp_out));
			struct qtee8_buf_arg dbi[4] = {
				{ .ptr = breq, .size = sizeof(breq) },
				{ .ptr = brsp, .size = sizeof(brsp) },
				{ .ptr = NULL, .size = 0 },
				{ .ptr = &is64, .size = sizeof(is64) },
			};
			struct qtee8_buf_arg dbo[2] = {
				{ .ptr = becho, .size = sizeof(becho) },
				{ .ptr = brsp_out, .size = sizeof(brsp_out) },
			};
			uint32_t doi[4] = { QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL };
			int32_t dres = -1;
			int de = qtee8_invoke(app_obj, QTEE8_COMPAT_APP_OP_SEND, dbi, 4, dbo, 2, doi, 4, NULL, 0, &dres);
			qtee8_gf_dirb_cb = qtee8_last_cb_iters;
			qtee8_gf_dirb_err = (((uint32_t)de & 0xffffu) << 16) | ((uint32_t)dres & 0xffffu);
			if (de == 0 && dres == QTEE8_OBJ_OK) {
				hakios_say("qtee8: gfus expB direct288 OK cmd_err=%u cb=%u\n",
				    qtee8_gf_cmd_error(brsp_out, sizeof(brsp_out)), qtee8_gf_dirb_cb);
			}
		}
	}

	/* Exp C (fresh obj): Modified getVersion (1010/105) with ion_buf_len=0x1000. */
	if (qtee8_gf_dir_err != 0u && qtee8_gf_dirb_err != 0u) {
		app_obj = qtee8_fresh_load_gfus_locked(r, app_obj);
	}
	if (app_obj == QTEE8_OBJ_NULL) {
		return QTEE8_OBJ_NULL;
	}
	qtee8_gf_cmd_encode(cmd, GF_GET_VERSION_SIZE, GF_TARGET_DEBUG, GF_CMD_GET_VERSION);
	if (qtee8_send_gf_cmd_locked(app_obj, arch_type, cmd, GF_GET_VERSION_SIZE, &env_err, &cmd_err) == 0) {
		qtee8_gf_ver_res = 0;
		qtee8_gf_ver_err = cmd_err;
		qtee8_gf_ver_cb = qtee8_last_cb_iters;
		qtee8_scb_h = qtee8_last_cb_h;
		qtee8_scb_op = qtee8_last_cb_op;
		qtee8_scb_counts = qtee8_last_cb_counts;
		qtee8_scb_res = qtee8_last_cb_res;
		hakios_say("qtee8: gfus getVersion(1010/105) env_err=%u cmd_err=%u cb=%u w0=%#x w1=%#x w2=%#x w3=%#x\n",
		    env_err, cmd_err, qtee8_last_cb_iters,
		    qtee8_rd_u32(cmd + 0x0c), qtee8_rd_u32(cmd + 0x10),
		    qtee8_rd_u32(cmd + 0x14), qtee8_rd_u32(cmd + 0x18));
	} else {
		qtee8_gf_ver_res = -1;
		qtee8_gf_ver_err = cmd_err;
		qtee8_gf_ver_cb = qtee8_last_cb_iters;
		qtee8_scb_h = qtee8_last_cb_h;
		qtee8_scb_op = qtee8_last_cb_op;
		qtee8_scb_counts = qtee8_last_cb_counts;
		qtee8_scb_res = qtee8_last_cb_res;
	}

	/* Exp D: spiTest (1003/3) + startTap (1000/10) only if Exp C did not defunct or on fresh obj. */
	if (qtee8_gf_ver_res != 0) {
		app_obj = qtee8_fresh_load_gfus_locked(r, app_obj);
		if (app_obj == QTEE8_OBJ_NULL) {
			return QTEE8_OBJ_NULL;
		}
	}
	qtee8_gf_cmd_encode(cmd, GF_SPI_TEST_SIZE, GF_TARGET_TEST, GF_CMD_SPI_TEST);
	if (qtee8_send_gf_cmd_locked(app_obj, arch_type, cmd, GF_SPI_TEST_SIZE, &env_err, &cmd_err) == 0) {
		qtee8_gf_spi_res = 0;
		qtee8_gf_spi_err = cmd_err;
		qtee8_gf_spi_val = qtee8_gf_spi_test_result(cmd, GF_SPI_TEST_SIZE);
	} else {
		qtee8_gf_spi_res = -1;
		qtee8_gf_spi_err = cmd_err;
	}

	if (qtee8_gf_spi_res != 0 && qtee8_gf_ver_res != 0) {
		app_obj = qtee8_fresh_load_gfus_locked(r, app_obj);
		if (app_obj == QTEE8_OBJ_NULL) {
			return QTEE8_OBJ_NULL;
		}
	}
	qtee8_gf_cmd_encode(cmd, GF_START_TAP_SIZE, GF_TARGET_BASE, GF_CMD_START_TAP);
	if (qtee8_send_gf_cmd_locked(app_obj, arch_type, cmd, GF_START_TAP_SIZE, &env_err, &cmd_err) == 0) {
		qtee8_gf_start_res = 0;
		qtee8_gf_start_err = cmd_err;
		qtee8_gf_start_cb = qtee8_last_cb_iters;
	} else {
		qtee8_gf_start_res = -1;
		qtee8_gf_start_err = cmd_err;
		qtee8_gf_start_cb = qtee8_last_cb_iters;
	}
	return app_obj;
}

static void
qtee8_probe_load_gfus_locked(void)
{
	if (qtee8_compat_loader == QTEE8_OBJ_NULL) {
		hakios_say("qtee8: gfus_v1 load skipped (compat loader unavailable)\n");
		return;
	}
	uint8_t *mdt = NULL;
	uint64_t mdt_sz = 0;
	bool mdt_owned = false;
	if (!qtee8_fw_read_alloc(POPSICLE_FP_TA_NAME ".mdt", &mdt, &mdt_sz, &mdt_owned)) {
		hakios_say("qtee8: fw/%s.mdt not found (stage it in /fw/ to test loadFromRegion)\n",
		    POPSICLE_FP_TA_NAME);
		return;
	}
	uint32_t arch = 2u;
	size_t total = 0;
	int merr = qtee8_mbn_measure(mdt, (size_t)mdt_sz, &arch, NULL, &total);
	if (merr != 0) {
		hakios_say("qtee8: %s.mdt invalid (err=%d sz=%llu)\n",
		    POPSICLE_FP_TA_NAME, merr, (unsigned long long)mdt_sz);
		if (mdt_owned) {
			kfree_data(mdt, (size_t)mdt_sz);
		}
		return;
	}
	struct qtee8_dyn_region *r = &qtee8_dyn_regions[0];
	if (!r->used) {
		if (qtee8_shm_alloc(&r->shm, total) != 0) {
			if (mdt_owned) {
				kfree_data(mdt, (size_t)mdt_sz);
			}
			hakios_say("qtee8: gfus_v1 shm alloc (%zu B) failed\n", total);
			return;
		}
		uint32_t loaded_mask = 0, skipped_mask = 0;
		int perr = qtee8_mbn_populate(mdt, (size_t)mdt_sz, r->shm.va, r->shm.size,
		    qtee8_read_seg_cb, __DECONST(char *, POPSICLE_FP_TA_NAME),
		    &loaded_mask, &skipped_mask);
		if (perr != 0) {
			hakios_say("qtee8: gfus_v1 populate failed (err=%d)\n", perr);
			if (mdt_owned) {
				kfree_data(mdt, (size_t)mdt_sz);
			}
			return;
		}
		FlushPoC_DcacheRegion((vm_offset_t)r->shm.va, r->shm.size);
		qtee8_gf_ld_mask = loaded_mask;
		qtee8_gf_sk_mask = skipped_mask;
		r->used = true;
		strlcpy(r->fw_base, POPSICLE_FP_TA_NAME, sizeof(r->fw_base));
		r->arch_type = arch;
		r->image_len = total;
		r->mem_rgn_handle = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_RGN_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE);
		r->mem_map_handle = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_MAP_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE);
		hakios_say("qtee8: assembled %s MBN (%zu B, loaded=%#x skipped=%#x pa=%#llx)\n",
		    POPSICLE_FP_TA_NAME, total, loaded_mask, skipped_mask, (unsigned long long)r->shm.pa);
	}
	if (mdt_owned) {
		kfree_data(mdt, (size_t)mdt_sz);
	}

	/* Pre-allocate gfus command buffer BEFORE loadFromRegion so ShmBridge creation does not race TA runtime. */
	if (qtee8_probe_level >= 3 && !qtee8_gf_cmd_rgn.used) {
		if (qtee8_shm_alloc(&qtee8_gf_cmd_rgn.shm, GF_QSEE_SHARED_BUF_SIZE) == 0) {
			qtee8_dyn_regions[1].used = true;
			qtee8_dyn_regions[1].shm = qtee8_gf_cmd_rgn.shm;
			qtee8_dyn_regions[1].mem_rgn_handle =
			    QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_RGN_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE + 1u);
			qtee8_dyn_regions[1].mem_map_handle =
			    QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_MAP_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE + 1u);
			qtee8_gf_cmd_rgn = qtee8_dyn_regions[1];
			hakios_say("qtee8: pre-allocated gfus cmd rgn pa=%#llx sz=%zu reg=%u\n",
			    (unsigned long long)qtee8_gf_cmd_rgn.shm.pa,
			    qtee8_gf_cmd_rgn.shm.size,
			    qtee8_gf_cmd_rgn.shm.registered ? 1u : 0u);
		}
	}

	/* Exp E: Check if "fingerprint", "fpapp", or "gfus_v1" are known/builtin via OP_LOOKUP. */
	{
		const char *names[3] = { "fingerprint", "fpapp", "gfus_v1" };
		for (int i = 0; i < 3; i++) {
			uint32_t fp_arch = 0, fp_obj = QTEE8_OBJ_NULL;
			struct qtee8_buf_arg lbi = { .ptr = __DECONST(char *, names[i]), .size = strlen(names[i]) };
			struct qtee8_buf_arg lbo = { .ptr = &fp_arch, .size = sizeof(fp_arch) };
			int32_t lres = -1;
			int le = qtee8_invoke(qtee8_compat_loader, QTEE8_COMPAT_LOADER_OP_LOOKUP,
			    &lbi, 1, &lbo, 1, NULL, 0, &fp_obj, 1, &lres);
			if (i == 0) {
				qtee8_lk_e = le;
				qtee8_lk_res = lres;
			} else if (i == 1) {
				qtee8_fpapp_res = (le == 0) ? lres : -le;
			} else {
				qtee8_gf_lk2_res = (le == 0) ? lres : -le;
			}
			if (le == 0 && lres == QTEE8_OBJ_OK && fp_obj != QTEE8_OBJ_NULL) {
				int32_t cres = 0;
				(void)qtee8_invoke(fp_obj, QTEE8_COMPAT_APP_OP_DISCONNECT, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &cres);
				(void)qtee8_invoke(fp_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &cres);
			}
		}
	}
	qtee8_gf_lreg = (r->shm.registered ? 1u : 0u) | (qtee8_gf_cmd_rgn.shm.registered ? 2u : 0u);

	const char *ta_name = "fingerprint"; /* gfus_v1.b02 metadata: n=fingerprint */
	uint32_t app_obj = QTEE8_OBJ_NULL;
	struct qtee8_buf_arg bi = { .ptr = __DECONST(char *, ta_name), .size = strlen(ta_name) };
	uint32_t oi = r->mem_rgn_handle;
	int32_t res = -1;
	int e = qtee8_invoke(qtee8_compat_loader, QTEE8_COMPAT_LOADER_OP_REGION,
	    &bi, 1, NULL, 0, &oi, 1, &app_obj, 1, &res);
	qtee8_gf_load_e = e;
	qtee8_gf_load_res = res;
	qtee8_gf_load_cb = qtee8_last_cb_iters;
	if (e == 0 && res == QTEE8_OBJ_OK && app_obj != QTEE8_OBJ_NULL) {
		qtee8_last_ta_obj = app_obj;
		/* Liveness check BEFORE any OP_SEND: OP_RETAIN distinguishes load-time death vs send-time death. */
		int32_t rres = -1;
		int re = qtee8_invoke(app_obj, QTEE8_OP_RETAIN, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &rres);
		qtee8_gf_ret_e = re;
		qtee8_gf_ret_res = rres;
		if (re == 0 && rres == QTEE8_OBJ_OK) {
			int32_t relres = 0;
			(void)qtee8_invoke(app_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &relres);
		}
		/* Check if TA is alive in QTEE registry immediately AFTER loadFromRegion (before OP_SEND). */
		{
			uint32_t pa = 0, po = QTEE8_OBJ_NULL;
			struct qtee8_buf_arg pbi = { .ptr = __DECONST(char *, ta_name), .size = strlen(ta_name) };
			struct qtee8_buf_arg pbo = { .ptr = &pa, .size = sizeof(pa) };
			int32_t pres = -1;
			int pe = qtee8_invoke(qtee8_compat_loader, QTEE8_COMPAT_LOADER_OP_LOOKUP,
			    &pbi, 1, &pbo, 1, NULL, 0, &po, 1, &pres);
			qtee8_gf_lk_post = (pe == 0) ? pres : -pe;
			qtee8_gf_lk_arch = pa;
			if (pe == 0 && pres == QTEE8_OBJ_OK && po != QTEE8_OBJ_NULL) {
				/* Exp H: Test OP_SEND directly on the OP_LOOKUP handle `po` (both is64 and is64=0 + modified). */
				if (qtee8_probe_level >= 3) {
					uint8_t hreq[GF_QSEE_ENVELOPE_SIZE], hrsp[GF_QSEE_ENVELOPE_SIZE];
					uint8_t hecho[GF_QSEE_ENVELOPE_SIZE], hrsp_out[GF_QSEE_ENVELOPE_SIZE];
					uint32_t hi64 = (pa == 1u) ? 0u : 1u;
					qtee8_gf_envelope_encode(hreq, GF_START_TAP_SIZE, ++qtee8_gf_seq, 0ULL, 0u, 0u, GF_QSEE_ENVELOPE_SIZE);
					bzero(hrsp, sizeof(hrsp)); bzero(hecho, sizeof(hecho)); bzero(hrsp_out, sizeof(hrsp_out));
					struct qtee8_buf_arg hbi[4] = {
						{ .ptr = hreq, .size = sizeof(hreq) },
						{ .ptr = hrsp, .size = sizeof(hrsp) },
						{ .ptr = NULL, .size = 0 },
						{ .ptr = &hi64, .size = sizeof(hi64) },
					};
					struct qtee8_buf_arg hbo[2] = {
						{ .ptr = hecho, .size = sizeof(hecho) },
						{ .ptr = hrsp_out, .size = sizeof(hrsp_out) },
					};
					uint32_t hoi[4] = { QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL };
					int32_t hres = -1;
					int he = qtee8_invoke(po, QTEE8_COMPAT_APP_OP_SEND, hbi, 4, hbo, 2, hoi, 4, NULL, 0, &hres);
					qtee8_po_se1 = (((uint32_t)he & 0xffffu) << 16) | ((uint32_t)hres & 0xffffu);
					if (qtee8_po_se1 != 0u) {
						hi64 = (hi64 == 0u) ? 1u : 0u;
						hres = -1;
						he = qtee8_invoke(po, QTEE8_COMPAT_APP_OP_SEND, hbi, 4, hbo, 2, hoi, 4, NULL, 0, &hres);
						qtee8_po_se0 = (((uint32_t)he & 0xffffu) << 16) | ((uint32_t)hres & 0xffffu);
					}
					uint8_t hcmd[GF_GET_VERSION_SIZE];
					uint32_t henv = 0, hcerr = 0;
					qtee8_gf_cmd_encode(hcmd, GF_GET_VERSION_SIZE, GF_TARGET_DEBUG, GF_CMD_GET_VERSION);
					if (qtee8_send_gf_cmd_locked(po, pa != 0u ? pa : r->arch_type, hcmd, GF_GET_VERSION_SIZE, &henv, &hcerr) == 0) {
						qtee8_po_mod = 0u;
					} else {
						qtee8_po_mod = hcerr;
					}
				}
				int32_t cres = 0;
				(void)qtee8_invoke(po, QTEE8_COMPAT_APP_OP_DISCONNECT, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &cres);
				(void)qtee8_invoke(po, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &cres);
			}
		}
		hakios_say("qtee8: loadFromRegion(%s) SUCCEEDED (obj=%u cb=%u ret=%d/%d rpmb_blk=%llu fs_blk=%llu time=%llu)\n",
		    ta_name, app_obj, qtee8_gf_load_cb, re, rres,
		    (unsigned long long)qtee8_stats.rpmb_blocked,
		    (unsigned long long)qtee8_stats.fs_blocked,
		    (unsigned long long)qtee8_stats.time_ops);
		if (qtee8_probe_level >= 3) {
			app_obj = qtee8_probe_gfus_ro_cmds_locked(r, app_obj, r->arch_type);
			/* Check if TA is still in QTEE registry AFTER OP_SEND attempts (before unload). */
			uint32_t pa = 0, po = QTEE8_OBJ_NULL;
			struct qtee8_buf_arg pbi = { .ptr = __DECONST(char *, ta_name), .size = strlen(ta_name) };
			struct qtee8_buf_arg pbo = { .ptr = &pa, .size = sizeof(pa) };
			int32_t pres = -1;
			int pe = qtee8_invoke(qtee8_compat_loader, QTEE8_COMPAT_LOADER_OP_LOOKUP,
			    &pbi, 1, &pbo, 1, NULL, 0, &po, 1, &pres);
			qtee8_gf_lk_after = (pe == 0) ? pres : -pe;
			if (pe == 0 && pres == QTEE8_OBJ_OK && po != QTEE8_OBJ_NULL) {
				int32_t cres = 0;
				(void)qtee8_invoke(po, QTEE8_COMPAT_APP_OP_DISCONNECT, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &cres);
				(void)qtee8_invoke(po, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &cres);
			}
		}
		/* Immediately unload after probe to stay side-effect free. */
		if (app_obj != QTEE8_OBJ_NULL) {
			int32_t ures = -1;
			(void)qtee8_invoke(app_obj, QTEE8_COMPAT_APP_OP_UNLOAD, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ures);
			qtee8_gf_ures = ures;
			int32_t rel2 = 0;
			(void)qtee8_invoke(app_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &rel2);
			hakios_say("qtee8: unloaded %s probe handle (ures=%d)\n", ta_name, ures);
		}
		/* Exp F: A/B test loadFromRegion("gfus_v1") vs "fingerprint" if primary OP_SEND defuncted. */
		if (qtee8_probe_level >= 3 && qtee8_gf_ver_res != 0) {
			const char *alt_name = POPSICLE_FP_TA_NAME; /* "gfus_v1" */
			uint32_t alt_obj = QTEE8_OBJ_NULL;
			struct qtee8_buf_arg abi = { .ptr = __DECONST(char *, alt_name), .size = strlen(alt_name) };
			uint32_t aoi = r->mem_rgn_handle;
			int32_t ares = -1;
			int ae = qtee8_invoke(qtee8_compat_loader, QTEE8_COMPAT_LOADER_OP_REGION,
			    &abi, 1, NULL, 0, &aoi, 1, &alt_obj, 1, &ares);
			qtee8_gf_alt_ld = (ae == 0) ? ares : -ae;
			if (ae == 0 && ares == QTEE8_OBJ_OK && alt_obj != QTEE8_OBJ_NULL) {
				uint8_t acmd[GF_GET_VERSION_SIZE];
				uint32_t aenv = 0, acerr = 0;
				qtee8_gf_cmd_encode(acmd, GF_GET_VERSION_SIZE, GF_TARGET_DEBUG, GF_CMD_GET_VERSION);
				if (qtee8_send_gf_cmd_locked(alt_obj, r->arch_type, acmd, GF_GET_VERSION_SIZE, &aenv, &acerr) == 0) {
					qtee8_gf_alt_se = 0u;
				} else {
					qtee8_gf_alt_se = acerr;
				}
				int32_t aures = 0;
				(void)qtee8_invoke(alt_obj, QTEE8_COMPAT_APP_OP_UNLOAD, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &aures);
				(void)qtee8_invoke(alt_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &aures);
			}
		}
		/* Exp G: Native CAppLoader (UID 3) loadFromRegion + IAppController_getAppObject to surface raw TA init error. */
		if (qtee8_probe_level >= 3 && qtee8_gf_ver_res != 0) {
			uint32_t al_obj = QTEE8_OBJ_NULL;
			int aoe = qtee8_client_env_open(QTEE8_UID_APPLOADER, &al_obj);
			qtee8_al_open = aoe;
			if (aoe == 0 && al_obj != QTEE8_OBJ_NULL) {
				uint32_t ctrl_obj = QTEE8_OBJ_NULL;
				uint32_t loi = r->mem_rgn_handle;
				int32_t lres = -1;
				int le = qtee8_invoke(al_obj, QTEE8_APPLOADER_OP_REGION,
				    NULL, 0, NULL, 0, &loi, 1, &ctrl_obj, 1, &lres);
				qtee8_al_load = (le == 0) ? lres : -le;
				if (le == 0 && lres == QTEE8_OBJ_OK && ctrl_obj != QTEE8_OBJ_NULL) {
					uint32_t ta_obj = QTEE8_OBJ_NULL;
					int32_t gres = -1;
					int ge = qtee8_invoke(ctrl_obj, QTEE8_APPCTRL_OP_GET_OBJ,
					    NULL, 0, NULL, 0, NULL, 0, &ta_obj, 1, &gres);
					qtee8_al_get = (ge == 0) ? gres : -ge;
					/* Exp L: Probe IAppController_openSession (op=0) on gfus_v1 to surface GP/TA init error. */
					{
						uint32_t cancel = 0, method = 0, cdata = 0, ptypes = 0, ret_orig = 0, sess_obj = QTEE8_OBJ_NULL;
						uint8_t empty[16] = { 0 };
						struct qtee8_buf_arg osbi[6] = {
							{ .ptr = &cancel, .size = sizeof(cancel) },
							{ .ptr = &method, .size = sizeof(method) },
							{ .ptr = &cdata, .size = sizeof(cdata) },
							{ .ptr = &ptypes, .size = sizeof(ptypes) },
							{ .ptr = empty, .size = sizeof(empty) },
							{ .ptr = empty, .size = sizeof(empty) },
						};
						struct qtee8_buf_arg osbo[2] = {
							{ .ptr = empty, .size = sizeof(empty) },
							{ .ptr = &ret_orig, .size = sizeof(ret_orig) },
						};
						int32_t osres = -1;
						int ose = qtee8_invoke(ctrl_obj, 0u, osbi, 6, osbo, 2, NULL, 0, &sess_obj, 1, &osres);
						qtee8_al_os = (ose == 0) ? osres : -ose;
						if (sess_obj != QTEE8_OBJ_NULL) {
							int32_t stmp = 0;
							(void)qtee8_invoke(sess_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &stmp);
						}
					}
					int32_t tmp = 0;
					if (ta_obj != QTEE8_OBJ_NULL) {
						(void)qtee8_invoke(ta_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &tmp);
					}
					(void)qtee8_invoke(ctrl_obj, QTEE8_APPCTRL_OP_UNLOAD, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &tmp);
					(void)qtee8_invoke(ctrl_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &tmp);
				}
				int32_t tmp = 0;
				(void)qtee8_invoke(al_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &tmp);
			}
		}
		/* Exp J: Control test with small Qualcomm TA /fw/fpapp.mdt if staged on root volume. */
		if (qtee8_probe_level >= 3 && qtee8_gf_ver_res != 0) {
			uint8_t *fmdt = NULL;
			uint64_t fmdt_sz = 0;
			bool fmdt_owned = false;
			if (qtee8_fw_read_alloc("fpapp.mdt", &fmdt, &fmdt_sz, &fmdt_owned)) {
				uint32_t farch = 2u;
				size_t ftot = 0;
				if (qtee8_mbn_measure(fmdt, (size_t)fmdt_sz, &farch, NULL, &ftot) == 0) {
					struct qtee8_dyn_region *fr = &qtee8_dyn_regions[2];
					if (!fr->used && qtee8_shm_alloc(&fr->shm, ftot) == 0) {
						if (qtee8_mbn_populate(fmdt, (size_t)fmdt_sz, fr->shm.va, fr->shm.size,
						    qtee8_read_seg_cb, __DECONST(char *, "fpapp"), NULL, NULL) == 0) {
							FlushPoC_DcacheRegion((vm_offset_t)fr->shm.va, fr->shm.size);
							fr->used = true;
							strlcpy(fr->fw_base, "fpapp", sizeof(fr->fw_base));
							fr->arch_type = farch;
							fr->image_len = ftot;
							fr->mem_rgn_handle = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_RGN_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE + 2u);
							fr->mem_map_handle = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_MAP_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE + 2u);
						}
					}
					if (fr->used) {
						const char *fn = "fpapp";
						uint32_t fo = QTEE8_OBJ_NULL;
						struct qtee8_buf_arg fbi = { .ptr = __DECONST(char *, fn), .size = 5u };
						uint32_t foi = fr->mem_rgn_handle;
						int32_t flres = -1;
						int fle = qtee8_invoke(qtee8_compat_loader, QTEE8_COMPAT_LOADER_OP_REGION,
						    &fbi, 1, NULL, 0, &foi, 1, &fo, 1, &flres);
						qtee8_fa_ld = (fle == 0) ? flres : -fle;
						if (fle == 0 && flres == QTEE8_OBJ_OK && fo != QTEE8_OBJ_NULL) {
							uint8_t freq[64] = { 0 }, frsp[64] = { 0 }, fecho[64] = { 0 }, fout[64] = { 0 };
							uint32_t fi64 = 1u;
							qtee8_wr_u64(freq + 8u, 4ULL); /* cmd 4 = read chip id */
							qtee8_wr_u32(freq + 16u, 64u);
							struct qtee8_buf_arg sbi[4] = {
								{ .ptr = freq, .size = sizeof(freq) },
								{ .ptr = frsp, .size = sizeof(frsp) },
								{ .ptr = NULL, .size = 0 },
								{ .ptr = &fi64, .size = sizeof(fi64) },
							};
							struct qtee8_buf_arg sbo[2] = {
								{ .ptr = fecho, .size = sizeof(fecho) },
								{ .ptr = fout, .size = sizeof(fout) },
							};
							uint32_t soi[4] = { QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL };
							int32_t fsres = -1;
							int fse = qtee8_invoke(fo, QTEE8_COMPAT_APP_OP_SEND, sbi, 4, sbo, 2, soi, 4, NULL, 0, &fsres);
							qtee8_fa_se = (((uint32_t)fse & 0xffffu) << 16) | ((uint32_t)fsres & 0xffffu);
							qtee8_fa_r0 = qtee8_rd_u32(fout);
							qtee8_fa_r1 = qtee8_rd_u32(fout + 4u);
							/* Exp J2 (read-only): fpapp cmd=1 (fp_read_chip_id_goodix, byte[0]=4) via QTEE SPI. */
							{
								uint8_t greq[64] = { 0 }, grsp[64] = { 0 }, gecho[64] = { 0 }, gout[64] = { 0 };
								greq[0] = 4u; /* Goodix chip-ID read length (4 bytes) */
								qtee8_wr_u64(greq + 8u, 1ULL); /* cmd 1 = fp_read_chip_id_goodix */
								qtee8_wr_u32(greq + 16u, 64u);
								struct qtee8_buf_arg gbi[4] = {
									{ .ptr = greq, .size = sizeof(greq) },
									{ .ptr = grsp, .size = sizeof(grsp) },
									{ .ptr = NULL, .size = 0 },
									{ .ptr = &fi64, .size = sizeof(fi64) },
								};
								struct qtee8_buf_arg gbo[2] = {
									{ .ptr = gecho, .size = sizeof(gecho) },
									{ .ptr = gout, .size = sizeof(gout) },
								};
								int32_t gsres = -1;
								int gse = qtee8_invoke(fo, QTEE8_COMPAT_APP_OP_SEND, gbi, 4, gbo, 2, soi, 4, NULL, 0, &gsres);
								qtee8_fg_se = (((uint32_t)gse & 0xffffu) << 16) | ((uint32_t)gsres & 0xffffu);
								qtee8_fg_id = qtee8_rd_u64(gout + 24u);
								qtee8_fg_found = qtee8_rd_u32(gout + 32u);
								hakios_say("qtee8: fpapp goodix chip_id: se=%#x found=%u chip_id=%#llx\n",
								    qtee8_fg_se, qtee8_fg_found, (unsigned long long)qtee8_fg_id);
							}
							int32_t tmp = 0;
							(void)qtee8_invoke(fo, QTEE8_COMPAT_APP_OP_UNLOAD, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &tmp);
							(void)qtee8_invoke(fo, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &tmp);
						}
						/* Exp K2: Native CAppLoader (UID 3) control test on fpapp vs gfus_v1 al=0/0/2. */
						{
							uint32_t fal_obj = QTEE8_OBJ_NULL;
							if (qtee8_client_env_open(QTEE8_UID_APPLOADER, &fal_obj) == 0 && fal_obj != QTEE8_OBJ_NULL) {
								uint32_t fctrl = QTEE8_OBJ_NULL;
								uint32_t floi = fr->mem_rgn_handle;
								int32_t flr = -1;
								int fle2 = qtee8_invoke(fal_obj, QTEE8_APPLOADER_OP_REGION,
								    NULL, 0, NULL, 0, &floi, 1, &fctrl, 1, &flr);
								qtee8_fal_load = (fle2 == 0) ? flr : -fle2;
								if (fle2 == 0 && flr == QTEE8_OBJ_OK && fctrl != QTEE8_OBJ_NULL) {
									uint32_t fto = QTEE8_OBJ_NULL;
									int32_t fgr = -1;
									int fge = qtee8_invoke(fctrl, QTEE8_APPCTRL_OP_GET_OBJ,
									    NULL, 0, NULL, 0, NULL, 0, &fto, 1, &fgr);
									qtee8_fal_get = (fge == 0) ? fgr : -fge;
									int32_t ftmp = 0;
									if (fto != QTEE8_OBJ_NULL) {
										(void)qtee8_invoke(fto, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ftmp);
									}
									(void)qtee8_invoke(fctrl, QTEE8_APPCTRL_OP_UNLOAD, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ftmp);
									(void)qtee8_invoke(fctrl, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ftmp);
								}
								int32_t ftmp = 0;
								(void)qtee8_invoke(fal_obj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ftmp);
							}
						}
					}
				}
				if (fmdt_owned) {
					kfree_data(fmdt, (size_t)fmdt_sz);
				}
			}
		}
		/* Exp K1: Test gfus_v1 with a 64 KiB shared command buffer (vs 4 KiB; ta_acceptBufSize=1 MiB). */
		if (qtee8_probe_level >= 3 && qtee8_gf_ver_res != 0) {
			struct qtee8_dyn_region *kr = &qtee8_dyn_regions[3];
			if (!kr->used && qtee8_shm_alloc(&kr->shm, 65536u) == 0) {
				kr->used = true;
				kr->mem_rgn_handle = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_RGN_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE + 3u);
				kr->mem_map_handle = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_MEM_MAP_SRVR_ID, QTEE8_DYN_RGN_OBJID_BASE + 3u);
			}
			if (kr->used) {
				uint32_t kobj = qtee8_fresh_load_gfus_locked(r, QTEE8_OBJ_NULL);
				if (kobj != QTEE8_OBJ_NULL) {
					uint8_t kcmd[GF_GET_VERSION_SIZE];
					qtee8_gf_cmd_encode(kcmd, sizeof(kcmd), GF_TARGET_DEBUG, GF_CMD_GET_VERSION);
					bzero(kr->shm.va, kr->shm.size);
					memcpy(kr->shm.va, kcmd, sizeof(kcmd));
					FlushPoC_DcacheRegion((vm_offset_t)kr->shm.va, kr->shm.size);
					uint8_t kreq[GF_QSEE_ENVELOPE_SIZE], kecho[GF_QSEE_ENVELOPE_SIZE];
					uint8_t krsp[GF_QSEE_ENVELOPE_SIZE], kout[GF_QSEE_ENVELOPE_SIZE];
					qtee8_gf_envelope_encode(kreq, sizeof(kcmd), ++qtee8_gf_seq, 0ULL, 0u, 0u, 65536u);
					bzero(kecho, sizeof(kecho)); bzero(krsp, sizeof(krsp)); bzero(kout, sizeof(kout));
					uint32_t koffs[4] = { GF_QSEE_CMD_BUF_OFFSET, 0u, 0u, 0u };
					uint32_t ki64 = 1u;
					struct qtee8_buf_arg kbi[4] = {
						{ .ptr = kreq, .size = sizeof(kreq) },
						{ .ptr = krsp, .size = sizeof(krsp) },
						{ .ptr = koffs, .size = sizeof(koffs) },
						{ .ptr = &ki64, .size = sizeof(ki64) },
					};
					struct qtee8_buf_arg kbo[2] = {
						{ .ptr = kecho, .size = sizeof(kecho) },
						{ .ptr = kout, .size = sizeof(kout) },
					};
					uint32_t koi[4] = { kr->mem_rgn_handle, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL, QTEE8_OBJ_NULL };
					int32_t kres = -1;
					int ke = qtee8_invoke(kobj, QTEE8_COMPAT_APP_OP_SEND, kbi, 4, kbo, 2, koi, 4, NULL, 0, &kres);
					qtee8_k1_cb = qtee8_last_cb_iters;
					qtee8_k1_err = (((uint32_t)ke & 0xffffu) << 16) | ((uint32_t)kres & 0xffffu);
					int32_t ktmp = 0;
					(void)qtee8_invoke(kobj, QTEE8_COMPAT_APP_OP_UNLOAD, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ktmp);
					(void)qtee8_invoke(kobj, QTEE8_OP_RELEASE, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &ktmp);
				}
			}
		}
	} else {
		hakios_say("qtee8: loadFromRegion(%s) failed (e=%d res=%d obj=%u rpmb_blk=%llu fs_blk=%llu time=%llu)\n",
		    ta_name, e, res, app_obj,
		    (unsigned long long)qtee8_stats.rpmb_blocked,
		    (unsigned long long)qtee8_stats.fs_blocked,
		    (unsigned long long)qtee8_stats.time_ops);
	}
}

static void
qtee8_probe_thread(void *arg __unused, wait_result_t wr __unused)
{
	/*
	 * Wait well past early adsp/mpss TrustZone PAS bringup so an opt-in
	 * gfus_probe can never race with audio DSP or modem boot.
	 */
	IOSleep(15000);
	/* Give init a short window if /fw/ lives on the APFS root volume. */
	if (qtee8_probe_level >= 2) {
		uint64_t sz = 0;
		if (hakios_image_file("fw", POPSICLE_FP_TA_NAME ".mdt", &sz, NULL) == NULL) {
			vfs_context_t ctx = vfs_context_kernel();
			for (unsigned waited = 0; waited < 150u; waited++) {
				vnode_t vp = NULLVP;
				if (rootvnode != NULLVP &&
				    vnode_lookup("/fw/" POPSICLE_FP_TA_NAME ".mdt", 0, &vp, ctx) == 0) {
					vnode_put(vp);
					break;
				}
				IOSleep(200);
			}
		}
	}

	lck_mtx_lock(&qtee8_lock);
	int err = qtee8_setup_transport_locked();
	if (err == 0 && qtee8_probe_level >= 2) {
		qtee8_probe_km_locked();
		qtee8_probe_load_gfus_locked();
	}
	snprintf(qtee8_gfus_summary, sizeof(qtee8_gfus_summary),
	    "lvl=%d lm=%#x km=%d/%d/se=%#x lk=%d/%d/p=%d/a=%d ld=%d/%d/cb%u/r%u da=%#x/r3=%#llx ver=%d/%#x ur=%d al=%d/%d/%d/os=%d fa=%d/%#x fg=%#x/%u/%#llx k1=%#x/cb%u st=%llu/%llu/%llu/%llu",
	    qtee8_probe_level, qtee8_gf_lmask,
	    qtee8_km_e, qtee8_km_res, qtee8_km_send_err,
	    qtee8_lk_e, qtee8_lk_res, qtee8_gf_lk_post, qtee8_gf_lk_after,
	    qtee8_gf_load_e, qtee8_gf_load_res, qtee8_gf_load_cb, qtee8_gf_lreg,
	    qtee8_gf_dir_err, (unsigned long long)qtee8_gf_r3,
	    qtee8_gf_ver_res, qtee8_gf_ver_err,
	    qtee8_gf_ures,
	    qtee8_al_open, qtee8_al_load, qtee8_al_get, qtee8_al_os,
	    qtee8_fa_ld, qtee8_fa_se,
	    qtee8_fg_se, qtee8_fg_found, (unsigned long long)qtee8_fg_id,
	    qtee8_k1_err, qtee8_k1_cb,
	    (unsigned long long)qtee8_stats.time_ops,
	    (unsigned long long)qtee8_stats.rpmb_blocked,
	    (unsigned long long)qtee8_stats.fs_blocked,
	    (unsigned long long)qtee8_stats.gpfs_blocked);
	hakios_say("qtee8: gfus_detail: kmr=%d f=%d g=%d ret=%d/%d cb=%u/%u/%u db=%#x alt=%d/%#x pa=%u po=%#x/%#x/%#x fr=%#x/%#x fal=%d/%d\n",
	    qtee8_km_ret_res, qtee8_fpapp_res, qtee8_gf_lk2_res, qtee8_gf_ret_e, qtee8_gf_ret_res,
	    qtee8_gf_dir_cb, qtee8_gf_dirb_cb, qtee8_gf_ver_cb, qtee8_gf_dirb_err,
	    qtee8_gf_alt_ld, qtee8_gf_alt_se, qtee8_gf_lk_arch, qtee8_po_se1, qtee8_po_se0, qtee8_po_mod,
	    qtee8_fa_r0, qtee8_fa_r1, qtee8_fal_load, qtee8_fal_get);
	lck_mtx_unlock(&qtee8_lock);
	/* Repeat short summary every 30 s so it survives 3 MB console ring and syslog line limits. */
	for (unsigned i = 0; i < 16u; i++) {
		hakios_say("qtee8: gfus_summary[%u]: %s\n", i, qtee8_gfus_summary);
		IOSleep(30000);
	}
	thread_terminate(current_thread());
}

void
hakios_qtee_sm8850_init(void)
{
	uint32_t level = 0;
	if (!PE_parse_boot_argn("gfus_probe", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (level > 3u) {
		level = 3u;
	}
	qtee8_probe_level = (int)level;
	hakios_say("qtee8: opt-in read-only gfus_probe=%u (RPMB/persist writes hard-blocked)\n", level);

	thread_t th = THREAD_NULL;
	if (kernel_thread_start(qtee8_probe_thread, NULL, &th) == KERN_SUCCESS && th != THREAD_NULL) {
		thread_set_thread_name(th, "hakios-qtee8-probe");
		thread_deallocate(th);
	}
}
