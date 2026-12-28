/* SPDX-License-Identifier: MIT */
/*
 * hakios_usbmux.c: SM8850 DWC3 Apple USB Mode 1 (0x05AC:0x12A8) /dev/hakios-usbmux bridge.
 *
 * Opt-in via boot-arg usb_apple=1 (or qcom-usb-debug=1). Strictly inherited-state on SM8850
 * (no unverified canoe-gcc clock/reset writes, zero PMIC writes). Exposes /dev/hakios-usbmux
 * for userland hakios_usbmuxd to multiplex TCP connections (lockdownd 62078, AFC, install, etc.).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/board/input.h>

#include "board.h"
#include "usbcdc/include/QcomXnuUsbDebug.h"

extern void RedwoodUSBMuxStart(void);
extern void RedwoodUSBMuxNotifyHost(bool connected);
extern int RedwoodUSBMuxIsHostNotified(void);
extern int hakios_cable_seen(void);     /* board/vbat.c: 1 in, 0 out, -1 not known */

static LCK_GRP_DECLARE(usbmux_lck_grp, "hakios-usbmux");
static LCK_MTX_DECLARE(usbmux_lock, &usbmux_lck_grp);
static LCK_MTX_DECLARE(usbmux_worker_lock, &usbmux_lck_grp);

static int usbmux_major = -1;
static bool usbmux_started;
static bool usbmux_opened;
static volatile uint32_t usbmux_io_seq;
static volatile uint32_t usbmux_worker_kick;
static volatile uint32_t usbmux_manual_recover_req;
static uint8_t usbmux_rx_bounce[16384];
static uint8_t usbmux_tx_bounce[16384];

/* ---- Wave-68 USB self-healing & 4 s enumeration stall watchdog (integer-only) ---- */
#define HAKIOS_USB_W68_STALL_TIMEOUT_MS    4000u
#define HAKIOS_USB_W68_RECOVER_COOLDOWN_MS 4000u
#define HAKIOS_USB_W68_MAX_RECOVER_PLUG    2u
#define HAKIOS_USB_W68_MAX_IOFAIL_STREAK   8u
#define HAKIOS_USB_W68_DISCONNECT_HOLD_MS  120u

struct hakios_usb_stall_wd {
	uint32_t last_bus_resets;
	uint32_t last_ep0_activity;
	uint32_t stall_ms;
	uint32_t cooldown_ms;
	uint32_t recover_this_plug;
	uint32_t iofail_streak;
	bool     saw_bus_activity;
	bool     initialized;
};

static uint32_t
hakios_usb_wd_step(struct hakios_usb_stall_wd *wd, uint32_t phase, bool configured,
    uint32_t bus_resets, uint32_t ep0_activity, bool manual_req, uint32_t elapsed_ms)
{
	if (!wd->initialized) {
		wd->last_bus_resets = bus_resets;
		wd->last_ep0_activity = ep0_activity;
		wd->initialized = true;
	}
	if (wd->cooldown_ms > 0u) {
		wd->cooldown_ms = (elapsed_ms >= wd->cooldown_ms) ? 0u : (wd->cooldown_ms - elapsed_ms);
	}
	if (manual_req) {
		wd->stall_ms = 0u;
		wd->cooldown_ms = HAKIOS_USB_W68_RECOVER_COOLDOWN_MS;
		wd->saw_bus_activity = false;
		wd->last_bus_resets = bus_resets;
		wd->last_ep0_activity = ep0_activity;
		return QCOM_USB_RECOVER_REASON_MANUAL;
	}
	if (phase == QCOM_USB_DEBUG_IO_FAILED) {
		if (wd->cooldown_ms == 0u && wd->iofail_streak < HAKIOS_USB_W68_MAX_IOFAIL_STREAK) {
			wd->iofail_streak++;
			wd->stall_ms = 0u;
			wd->cooldown_ms = HAKIOS_USB_W68_RECOVER_COOLDOWN_MS;
			wd->saw_bus_activity = false;
			return QCOM_USB_RECOVER_REASON_IOFAIL;
		}
		return QCOM_USB_RECOVER_REASON_NONE;
	}
	if (phase != QCOM_USB_DEBUG_ACTIVE) {
		return QCOM_USB_RECOVER_REASON_NONE;
	}
	if (configured) {
		wd->stall_ms = 0u;
		wd->recover_this_plug = 0u;
		wd->iofail_streak = 0u;
		wd->saw_bus_activity = false;
		wd->last_bus_resets = bus_resets;
		wd->last_ep0_activity = ep0_activity;
		return QCOM_USB_RECOVER_REASON_NONE;
	}
	if (bus_resets != wd->last_bus_resets || ep0_activity != wd->last_ep0_activity) {
		wd->last_bus_resets = bus_resets;
		wd->last_ep0_activity = ep0_activity;
		wd->saw_bus_activity = true;
		wd->stall_ms = 0u;
		return QCOM_USB_RECOVER_REASON_NONE;
	}
	if (wd->saw_bus_activity && wd->recover_this_plug < HAKIOS_USB_W68_MAX_RECOVER_PLUG) {
		uint32_t next_ms = wd->stall_ms + elapsed_ms;
		wd->stall_ms = (next_ms < wd->stall_ms) ? HAKIOS_USB_W68_STALL_TIMEOUT_MS : next_ms;
		if (wd->stall_ms >= HAKIOS_USB_W68_STALL_TIMEOUT_MS && wd->cooldown_ms == 0u) {
			wd->recover_this_plug++;
			wd->stall_ms = 0u;
			wd->cooldown_ms = HAKIOS_USB_W68_RECOVER_COOLDOWN_MS;
			wd->saw_bus_activity = false;
			return QCOM_USB_RECOVER_REASON_STALL;
		}
	}
	return QCOM_USB_RECOVER_REASON_NONE;
}

static void
usbmux_on_io(void)
{
	__atomic_fetch_add(&usbmux_io_seq, 1u, __ATOMIC_RELEASE);
	wakeup((void *)&usbmux_io_seq);
}

static void
usbmux_wake_worker(void)
{
	__atomic_store_n(&usbmux_worker_kick, 1u, __ATOMIC_RELEASE);
	wakeup((void *)&usbmux_worker_kick);
}

static void
usbmux_worker_thread(__unused void *arg, __unused wait_result_t wr)
{
	struct hakios_usb_stall_wd wd;
	uint64_t last_ns = 0;
	int last_active = -1;

	bzero(&wd, sizeof(wd));
	absolutetime_to_nanoseconds(mach_absolute_time(), &last_ns);

	for (;;) {
		struct qcom_usb_debug_status ds;
		struct qcom_usb_recover_stats rs;
		uint64_t now_ns = 0;
		uint32_t elapsed_ms = 0;
		bool manual_req = __atomic_exchange_n(&usbmux_manual_recover_req, 0u, __ATOMIC_ACQ_REL) != 0u;
		int active = qcom_usb_mux_active();
		int busy = active || qcom_usb_mux_rx_pending() > 0 || qcom_usb_mux_tx_pending() > 0 ||
		    qcom_usb_debug_poll_active();

		qcom_usb_debug_poll();
		active = qcom_usb_mux_active();
		if (active != last_active) {
			last_active = active;
			RedwoodUSBMuxNotifyHost(active != 0);
		}

		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		if (now_ns > last_ns) {
			uint64_t diff_ms = (now_ns - last_ns) / 1000000ULL;
			elapsed_ms = diff_ms > 60000ULL ? 60000u : (uint32_t)diff_ms;
		}
		last_ns = now_ns;

		qcom_usb_debug_get_status(&ds);
		qcom_usb_debug_get_recover_stats(&rs);
		uint32_t reason = hakios_usb_wd_step(&wd, ds.phase, rs.configured != 0u,
		    rs.bus_resets, rs.ep0_activity, manual_req, elapsed_ms);
		if (reason != QCOM_USB_RECOVER_REASON_NONE) {
			qcom_usb_debug_note_recover_reason(reason);
			printf("usb: Wave-68 self-heal triggered (reason=%u phase=%u resets=%u ep0=%u)\n",
			    reason, ds.phase, rs.bus_resets, rs.ep0_activity);
			if (qcom_usb_debug_recover_begin() == 1) {
				lck_mtx_lock(&usbmux_worker_lock);
				struct timespec hold = { .tv_sec = 0, .tv_nsec = HAKIOS_USB_W68_DISCONNECT_HOLD_MS * 1000 * 1000 };
				(void)msleep((void *)&usbmux_manual_recover_req, &usbmux_worker_lock, PZERO, "hkusb_hold", &hold);
				lck_mtx_unlock(&usbmux_worker_lock);
				int ok = qcom_usb_debug_recover_finish();
				printf("usb: Wave-68 self-heal finish ok=%d\n", ok);
				absolutetime_to_nanoseconds(mach_absolute_time(), &last_ns);
				continue;
			}
		}

		if (__atomic_exchange_n(&usbmux_worker_kick, 0u, __ATOMIC_ACQ_REL) != 0u) {
			continue;
		}
		/* Active USB traffic: 1 ms pacing; idle: 20 ms; the cable out: 250 ms (a computer waits seconds for a first answer) */
		lck_mtx_lock(&usbmux_worker_lock);
		if (__atomic_exchange_n(&usbmux_worker_kick, 0u, __ATOMIC_ACQ_REL) == 0u) {
			struct timespec ts = { .tv_sec = 0, .tv_nsec = (busy ? 1 : hakios_cable_seen() == 0 ? 250 : 20) * 1000 * 1000 };
			(void)msleep((void *)&usbmux_worker_kick, &usbmux_worker_lock, PZERO, "hkusbmux_wk", &ts);
		}
		lck_mtx_unlock(&usbmux_worker_lock);
	}
}

static int
usbmux_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&usbmux_lock);
	if (usbmux_opened) {
		lck_mtx_unlock(&usbmux_lock);
		return EBUSY;
	}
	usbmux_opened = true;
	lck_mtx_unlock(&usbmux_lock);
	usbmux_wake_worker();
	return 0;
}

static int
usbmux_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&usbmux_lock);
	usbmux_opened = false;
	lck_mtx_unlock(&usbmux_lock);
	return 0;
}

static int
usbmux_read(__unused dev_t dev, struct uio *uio, int ioflag)
{
	user_ssize_t resid = uio_resid(uio);
	size_t want, got;
	int error = 0;

	if (resid <= 0) {
		return 0;
	}
	want = (size_t)resid;
	if (want > sizeof(usbmux_rx_bounce)) {
		want = sizeof(usbmux_rx_bounce);
	}
	lck_mtx_lock(&usbmux_lock);
	for (;;) {
		uint32_t seq = __atomic_load_n(&usbmux_io_seq, __ATOMIC_ACQUIRE);

		got = qcom_usb_mux_read(usbmux_rx_bounce, want);
		if (got > 0) {
			break;
		}
		if (ioflag & IO_NDELAY) {
			lck_mtx_unlock(&usbmux_lock);
			return EAGAIN;
		}
		if (__atomic_load_n(&usbmux_io_seq, __ATOMIC_ACQUIRE) != seq) {
			continue;
		}
		/* (usbmux_on_io() wakes it; the time is for a wake-up lost between the look above and the sleep) */
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 250 * 1000 * 1000 };
		error = msleep((void *)&usbmux_io_seq, &usbmux_lock, PCATCH | PZERO, "hkusbmux_rx", &ts);
		if (error == EINTR || error == ERESTART) {
			lck_mtx_unlock(&usbmux_lock);
			return error;
		}
	}
	error = uiomove((caddr_t)usbmux_rx_bounce, (int)got, uio);
	lck_mtx_unlock(&usbmux_lock);
	usbmux_wake_worker();
	return error;
}

static int
usbmux_write(__unused dev_t dev, struct uio *uio, int ioflag)
{
	user_ssize_t resid = uio_resid(uio);
	size_t total, off = 0;
	int error = 0;

	if (resid <= 0) {
		return 0;
	}
	total = (size_t)resid;
	if (total > sizeof(usbmux_tx_bounce)) {
		total = sizeof(usbmux_tx_bounce);
	}
	lck_mtx_lock(&usbmux_lock);
	error = uiomove((caddr_t)usbmux_tx_bounce, (int)total, uio);
	if (error != 0) {
		lck_mtx_unlock(&usbmux_lock);
		return error;
	}
	while (off < total) {
		size_t put = qcom_usb_mux_write(usbmux_tx_bounce + off, total - off);
		if (put > 0) {
			off += put;
			usbmux_wake_worker();
			continue;
		}
		if (!qcom_usb_mux_active()) {
			error = ENOTCONN;
			break;
		}
		if (ioflag & IO_NDELAY) {
			error = off > 0 ? 0 : EAGAIN;
			break;
		}
		struct timespec ts = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
		error = msleep((void *)&usbmux_io_seq, &usbmux_lock, PCATCH | PZERO, "hkusbmux_tx", &ts);
		if (error == EINTR || error == ERESTART) {
			break;
		}
		error = 0;
	}
	if (error == 0 && total > 0) {
		uint32_t mps = qcom_usb_mux_max_packet();
		if (mps > 0 && (total % mps) == 0) {
			qcom_usb_mux_request_zlp();
		}
	}
	lck_mtx_unlock(&usbmux_lock);
	usbmux_wake_worker();
	return error;
}

static struct cdevsw usbmux_cdevsw = {
	.d_open = usbmux_open,
	.d_close = usbmux_close,
	.d_read = usbmux_read,
	.d_write = usbmux_write,
	.d_ioctl = eno_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_ttys = NULL,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

SYSCTL_DECL(_kern_hakios);

static int
sysctl_usb_stats(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct qcom_usb_debug_status ds;
	struct qcom_usb_mux_stats ms;
	char buf[256];

	qcom_usb_debug_get_status(&ds);
	qcom_usb_mux_get_stats(&ms);
	snprintf(buf, sizeof(buf),
	    "started=%d phase=%u err=%u dma=%u bank=%u vbus=0x%x/%u mode=%u apple=%u active=%u host=%d mps=%u gen=%u rx=%llu tx=%llu resets=%llu drops=%llu",
	    usbmux_started ? 1 : 0, ds.phase, ds.error, ds.dma_mode, ds.domain_bank,
	    ds.vbus_saved, ds.vbus_owned,
	    ms.mode, ms.apple_mode, ms.active, RedwoodUSBMuxIsHostNotified(), ms.max_packet, ms.generation,
	    (unsigned long long)ms.rx_bytes, (unsigned long long)ms.tx_bytes,
	    (unsigned long long)ms.resets, (unsigned long long)ms.drops);
	return sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_usb_stats, "A", "SM8850 DWC3 Apple USBMux status and counters");

static int
sysctl_usb_mode(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int val = (int)qcom_usb_get_mode();
	int err = sysctl_handle_int(oidp, &val, 0, req);

	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (!usbmux_started) {
		return ENXIO;
	}
	if (val != (int)QCOM_USB_MODE_DEBUG && val != (int)QCOM_USB_MODE_APPLE) {
		return EINVAL;
	}
	if (qcom_usb_mode_switch_begin() != 1) {
		return EBUSY;
	}
	if (qcom_usb_mode_switch_finish((uint32_t)val) != 1) {
		return EIO;
	}
	usbmux_wake_worker();
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_usb_mode, "I", "SM8850 USB mode (0=debug, 1=Apple 0x05AC:0x12A8)");

static char usbmux_serial[48] = "000081500000000000000001";

static int
sysctl_usb_serial(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char val[48];
	strlcpy(val, usbmux_serial, sizeof(val));
	int err = sysctl_handle_string(oidp, val, sizeof(val), req);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	strlcpy(usbmux_serial, val, sizeof(usbmux_serial));
	(void)qcom_usb_set_apple_serial(usbmux_serial);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_serial, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_usb_serial, "A", "SM8850 Apple USB iSerialNumber (UDID without hyphens)");

static int
hakios_usbmux_start_hw(bool want_apple)
{
	struct qcom_usb_debug_status ds;
	uint32_t wanted = 1;
	thread_t th;

	if (usbmux_started) {
		return 0;
	}
	/* boot-arg usb=0: iOS leaves the USB controller alone (default 1). The addresses are the SM8850's: no other SoC */
	(void)PE_parse_boot_argn("usb", &wanted, sizeof(wanted));
	if (wanted == 0 || !hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		printf("usb: off (%s)\n", wanted == 0 ? "boot-arg usb=0" : "not an SM8850 board");
		return ENOTSUP;
	}
	if (!qcom_usb_debug_init()) {
		qcom_usb_debug_get_status(&ds);
		printf("usb: SM8850 DWC3 init refused/failed (phase=%u err=%u qcom=%u trace_a=0x%x trace_b=0x%x)\n",
		    ds.phase, ds.error, ds.qcom_result, ds.trace_a, ds.trace_b);
		return EIO;
	}
	usbmux_started = true;
	RedwoodUSBMuxStart();
	qcom_usb_mux_set_callbacks(usbmux_on_io, usbmux_wake_worker);
	(void)qcom_usb_set_apple_serial(usbmux_serial);

	if (want_apple) {
		if (qcom_usb_mode_switch_begin() == 1 && qcom_usb_mode_switch_finish(QCOM_USB_MODE_APPLE) == 1) {
			printf("usb: SM8850 DWC3 active in Apple Mode 1 (0x05AC:0x12A8, serial=%s)\n", usbmux_serial);
		} else {
			printf("usb: SM8850 DWC3 active in Debug Mode (Apple Mode switch deferred)\n");
		}
	} else {
		printf("usb: SM8850 DWC3 active in Debug Mode\n");
	}

	if (usbmux_major < 0) {
		usbmux_major = cdevsw_add(-1, &usbmux_cdevsw);
		if (usbmux_major >= 0) {
			(void)devfs_make_node(makedev(usbmux_major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-usbmux");
			printf("usb: /dev/hakios-usbmux ready (major %d)\n", usbmux_major);
		}
	}
	if (kernel_thread_start(usbmux_worker_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
	return 0;
}

static int
sysctl_usb_enable(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int val = usbmux_started ? 1 : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);

	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (val == 1 || val == 2) {
		return hakios_usbmux_start_hw(val == 2);
	}
	return EINVAL;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_usb_enable, "I", "Bring up SM8850 USB at runtime (1=debug, 2=Apple 0x05AC:0x12A8)");

static int
sysctl_usb_recover(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct qcom_usb_recover_stats rs;
	qcom_usb_debug_get_recover_stats(&rs);
	int val = (int)rs.recoveries;
	int err = sysctl_handle_int(oidp, &val, 0, req);

	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (!usbmux_started) {
		return ENXIO;
	}
	if (val != 0) {
		__atomic_store_n(&usbmux_manual_recover_req, 1u, __ATOMIC_RELEASE);
		usbmux_wake_worker();
	}
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, usb_recover, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sysctl_usb_recover, "I", "Wave-68 DWC3 USB two-phase soft-disconnect recovery (write 1 to trigger)");

void
hakios_usbmux_init(void)
{
	uint32_t apple = 0, dbg = 0;

	(void)PE_parse_boot_argn("usb_apple", &apple, sizeof(apple));
	(void)PE_parse_boot_argn("qcom-usb-debug", &dbg, sizeof(dbg));
	if (apple != 1 && dbg != 1) {
		printf("usb: SM8850 DWC3 deferred (write kern.hakios.usb_enable=2 to start)\n");
		return;
	}
	(void)hakios_usbmux_start_hw(apple == 1);
}
