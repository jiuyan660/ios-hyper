/*
 * SM8850 (popsicle / Canoe) Iris VPU v4.0 character device (/dev/hakios-iris).
 * Phase 1: bisect bring-up (step 1..6), probe, power up/down/cycle.
 * Phase 2 M2.1: HFI Gen2 decode ioctls (H.264/HEVC -> Linear NV12 via CB78 pixel_cb).
 * Opt-in strictly via boot-arg iris=1 (zero impact on default boot).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <kern/locks.h>
#include <libkern/libkern.h>

#include "board.h"
#include "iris_sm8850_private.h"

SYSCTL_DECL(_kern_hakios);

struct iris_state g_iris;
static lck_grp_t *g_iris_lck_grp;

static int
sysctl_iris_info(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char buf[256];
	uint32_t mvs0_mhz = 240u, mvs0c_mhz = 180u;
	uint32_t cur_opp = g_iris.cur_opp;
	uint32_t cur_corner = g_iris.cur_corner ? g_iris.cur_corner : 256u;
	iris_hw_opp_get_mhz(cur_opp, &mvs0_mhz, &mvs0c_mhz);
	snprintf(buf, sizeof(buf),
	    "enabled=%d hw_ready=%d powered=%d fw_authed=%d tainted=%d cb=%u pix_cb=%u sess=%u cycles=%u faults=%u err=%d opp=%u(%u/%uMHz,c=%u,m=%u,sw=%u%s) fw=%s",
	    g_iris.enabled ? 1 : 0,
	    g_iris.hfi_ready ? 1 : 0,
	    g_iris.powered ? 1 : 0,
	    g_iris.fw_authed ? 1 : 0,
	    g_iris.tainted ? 1 : 0,
	    g_iris.smmu_cb,
	    g_iris.pixel_cb,
	    g_iris.active_sessions,
	    g_iris.power_cycles,
	    g_iris.smmu_faults,
	    g_iris.last_err,
	    cur_opp, mvs0_mhz, mvs0c_mhz, cur_corner, g_iris.opp_mode, g_iris.opp_switches,
	    g_iris.opp_degraded ? ",deg=1" : "",
	    g_iris.fw_version[0] ? g_iris.fw_version : "none");
	return sysctl_handle_string(oidp, buf, (int)sizeof(buf), req);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, iris_info,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_iris_info, "A", "SM8850 Iris VPU v4.0 status");

static int
sysctl_iris_perf(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char buf[224];
	snprintf(buf, sizeof(buf),
	    "frames=%llu f10=%llu raw_bytes=%llu bs_clean_us=%llu vpu_us=%llu raw_flush_us=%llu copyout_us=%llu",
	    (unsigned long long)g_iris.perf_frames,
	    (unsigned long long)g_iris.perf_frames_10b,
	    (unsigned long long)g_iris.perf_raw_bytes,
	    (unsigned long long)g_iris.perf_bs_clean_us,
	    (unsigned long long)g_iris.perf_vpu_us,
	    (unsigned long long)g_iris.perf_raw_flush_us,
	    (unsigned long long)g_iris.perf_copyout_us);
	return sysctl_handle_string(oidp, buf, (int)sizeof(buf), req);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, iris_perf,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_iris_perf, "A", "SM8850 Iris VPU v4.0 decode timing counters");

static int
sysctl_iris_opp(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int val = 0;
	if (g_iris.enabled && g_iris.lock != NULL) {
		lck_mtx_lock(g_iris.lock);
		val = (int)g_iris.opp_mode;
		lck_mtx_unlock(g_iris.lock);
	}
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (!g_iris.enabled || g_iris.lock == NULL) {
		return ENODEV;
	}
	if (val < 0 || val > (int)IRIS_OPP_MODE_FORCE_L3) {
		return EINVAL;
	}
	lck_mtx_lock(g_iris.lock);
	g_iris.opp_mode = (uint32_t)val;
	if (g_iris.clocks_on && !g_iris.tainted) {
		if (iris_hw_any_input_inflight()) {
			g_iris.opp_pending = true;
			printf("iris: opp mode=%u deferred (input inflight)\n", g_iris.opp_mode);
		} else {
			iris_hw_opp_recalc();
		}
	} else {
		g_iris.opp_pending = false;
	}
	lck_mtx_unlock(g_iris.lock);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, iris_opp,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_iris_opp, "I", "SM8850 Iris VPU40 OPP mode (0=off/L0 1=auto 2=L1 3=L2 4=L3)");

static int
iris_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return g_iris.enabled ? 0 : ENODEV;
}

static int
iris_close(__unused dev_t dev, __unused int flags, __unused int devtype, struct proc *p)
{
	if (!g_iris.enabled || g_iris.lock == NULL) return 0;
	lck_mtx_lock(g_iris.lock);
	int pid = (p != NULL) ? proc_pid(p) : -1;
	iris_hfi_reclaim_owner(pid);
	/* Keep VPU40 & SMMU powered warm between sessions (M2.2 ready); explicit POWER_DOWN powers off. */
	lck_mtx_unlock(g_iris.lock);
	return 0;
}

static int
iris_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, struct proc *p)
{
	int err = 0;
	int pid = (p != NULL) ? proc_pid(p) : -1;
	lck_mtx_lock(g_iris.lock);

	switch (cmd) {
	case IRIS_IOCTL_GET_INFO: {
		struct iris_info *info = (struct iris_info *)data;
		memset(info, 0, sizeof(*info));
		info->abi_version = IRIS_ABI_VERSION;
		info->flags = IRIS_INFO_DEV_PRESENT | IRIS_INFO_DECODER | IRIS_INFO_HEVC_MAIN10 | IRIS_INFO_VP9_DEC | IRIS_INFO_AV1_DEC;
		if (g_iris.fw_loaded) info->flags |= IRIS_INFO_FW_PRESENT;
		if (g_iris.hfi_ready) info->flags |= IRIS_INFO_HW_READY;
		info->max_sessions = IRIS_MAX_SESSIONS;
		info->active_sessions = g_iris.active_sessions;
		info->smmu_cb = g_iris.smmu_cb;
		info->pixel_cb = g_iris.pixel_cb;
		info->fw_size = g_iris.fw_size;
		info->power_cycles = g_iris.power_cycles;
		info->smmu_faults = g_iris.smmu_faults;
		info->last_err = g_iris.last_err;
		strlcpy(info->fw_version, g_iris.fw_version, sizeof(info->fw_version));
		break;
	}
	case IRIS_IOCTL_PROBE_HW:
		err = iris_hw_probe((struct iris_probe_result *)data);
		g_iris.last_err = err;
		break;
	case IRIS_IOCTL_POWER_UP:
		err = iris_hw_power_up();
		if (err == 0) err = iris_hfi_ctrl_init();
		if (err != 0) iris_hw_power_down();
		g_iris.last_err = err;
		break;
	case IRIS_IOCTL_POWER_DOWN:
		if (kauth_cred_getuid(kauth_cred_get()) != 0) {
			err = EPERM;
			break;
		}
		if (g_iris.active_sessions > 0) {
			iris_hfi_reclaim_owner(pid);
		}
		if (g_iris.active_sessions == 0) {
			iris_hw_power_down();
		} else {
			err = EBUSY;
		}
		g_iris.last_err = err;
		break;
	case IRIS_IOCTL_POWER_CYCLE: {
		uint32_t *count = (uint32_t *)data;
		if (g_iris.active_sessions > 0) {
			err = EBUSY;
			*count = 0;
			g_iris.last_err = err;
			break;
		}
		uint32_t n = (*count == 0 || *count > 50u) ? 1u : *count;
		uint32_t ok = 0;
		for (uint32_t i = 0; i < n; i++) {
			err = iris_hw_power_up();
			if (err == 0) err = iris_hfi_ctrl_init();
			iris_hw_power_down();
			if (err != 0) break;
			ok++;
		}
		*count = ok;
		g_iris.last_err = err;
		break;
	}
	case IRIS_IOCTL_BRINGUP_STEP:
		err = iris_hw_bringup_step((struct iris_step_result *)data);
		break;
	case IRIS_IOCTL_SESSION_OPEN: {
		struct iris_session_open *req = (struct iris_session_open *)data;
		err = iris_hfi_session_open(req, pid);
		req->err = err;
		g_iris.last_err = err;
		err = 0; /* always copyout req->err */
		break;
	}
	case IRIS_IOCTL_DECODE_FRAME: {
		struct iris_decode_frame *req = (struct iris_decode_frame *)data;
		err = iris_hfi_decode_frame(req, pid);
		req->err = err;
		g_iris.last_err = err;
		err = 0; /* always copyout req->err & fault FSRs */
		break;
	}
	case IRIS_IOCTL_SESSION_FLUSH: {
		uint32_t *sid = (uint32_t *)data;
		err = iris_hfi_session_flush(*sid, pid);
		g_iris.last_err = err;
		break;
	}
	case IRIS_IOCTL_SESSION_CLOSE: {
		uint32_t *sid = (uint32_t *)data;
		err = iris_hfi_session_close(*sid, pid);
		/* Keep hardware warm across decode sessions; avoids violent teardown/re-up resets. */
		g_iris.last_err = err;
		break;
	}
	default:
		err = ENOTTY;
		break;
	}

	lck_mtx_unlock(g_iris.lock);
	return err;
}

static const struct cdevsw iris_cdevsw = {
	.d_open     = iris_open,
	.d_close    = iris_close,
	.d_read     = eno_rdwrt,
	.d_write    = eno_rdwrt,
	.d_ioctl    = iris_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_ttys     = NULL,
	.d_select   = eno_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_type     = 0,
};

void
hakios_iris_init(void)
{
	int32_t arg = 0;

	if (!hakios_board_has(HAKIOS_HAS_TOUCH_S3910) || !hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		return;
	}
	if (!PE_parse_boot_argn("iris", &arg, sizeof(arg)) || arg != 1) {
		printf("iris: disabled (pass boot-arg iris=1 to enable SM8850 Iris VPU v4.0)\n");
		return;
	}
	g_iris_lck_grp = lck_grp_alloc_init("hakios-iris", LCK_GRP_ATTR_NULL);
	g_iris.lock = lck_mtx_alloc_init(g_iris_lck_grp, LCK_ATTR_NULL);
	g_iris.enabled = true;
	g_iris.opp_mode = IRIS_OPP_MODE_OFF;
	g_iris.cur_opp = 0u;
	g_iris.cur_corner = 256u;
	{
		int32_t opp_arg = 0;
		if (PE_parse_boot_argn("iris_opp", &opp_arg, sizeof(opp_arg)) &&
		    opp_arg >= 0 && opp_arg <= (int32_t)IRIS_OPP_MODE_FORCE_L3) {
			g_iris.opp_mode = (uint32_t)opp_arg;
		}
	}

	int major = cdevsw_add(-1, &iris_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-iris") == NULL) {
		printf("iris: failed to create /dev/hakios-iris\n");
		g_iris.enabled = false;
		return;
	}
	printf("iris: registered /dev/hakios-iris (SM8850 Canoe VPU40 M2.3d-r2, iris=1, iris_opp=%u)\n", g_iris.opp_mode);
}
