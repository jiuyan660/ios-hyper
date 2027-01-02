/*
 * Where the kernel's drivers are started: one list, in the order they start.
 *
 * bsd_init() calls hakios_drivers_init() once, when /dev is there. Every driver's start function is
 * called from here and from nowhere else, whatever the board: a driver decides for itself whether it
 * has anything to do -- its boot argument asks for it, the board lists its feature
 * (hakios_board_has()), the SoC file says where its blocks are -- and returns at once if not. So the
 * list has no conditions but one: which touch controller's driver feeds /dev/hakios-touch, since a
 * board has one.
 *
 * A new driver is one more line here, after what it needs: the board first, then the processor, then
 * what a person touches and sees, then what talks to the other processors -- and a symbol of its own in
 * drivers/board/Kconfig, which the kernel's configuration chooses (Documentation/kconfig.md): a driver
 * not chosen is compiled all the same, and never started.
 */
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/board/apfs_check.h>
#include <sys/board/audio.h>
#include <sys/board/input.h>
#include <sys/board/sparse.h>
#include <sys/board/virtio_blk.h>

#include "board.h"
#include "kconfig.h"                    /* (the configuration: CONFIG_NAME 1 or 0, tools/gen_headers.py) */
#include "log.h"
#include "scm.h"                        /* read-only Stage 2a smcinvoke availability probe (opt-in smci_probe=1) */

extern void hakios_bt_uart_init(void);
extern void hakios_scmi_perf_init(void);
extern void hakios_prof_start(void);            /* osfmk/arm64/prof.c */
extern void hakios_rear_init(void);             /* bsd/dev/board/rear.c */
extern void hakios_backlight_init(void);        /* bsd/dev/board/backlight.c */
extern void hakios_thermal_init(void);          /* bsd/dev/board/thermal.c */
extern void hakios_imu_init(void);              /* bsd/dev/board/imu.c */
extern void hakios_rtc_init(void);              /* bsd/dev/board/rtc.c */
extern void hakios_peach_init(void);            /* bsd/dev/board/nw.c */
extern void hakios_cam8_init(void);             /* bsd/dev/board/camera_sm8850.c */
extern void hakios_haptic_cs40l26_init(void);   /* bsd/dev/board/haptic_cs40l26.c */
extern void hakios_ir_init(void);               /* bsd/dev/board/ir.c */
extern void hakios_iris_init(void);             /* bsd/dev/board/iris_sm8850.c */

/* The touch screen: the driver of the controller this board has, if it lists one. */
static void
touch_controller_init(void)
{
	int32_t asked = 0;

	if (hakios_board_has(HAKIOS_HAS_TOUCH_FT3658U)) {
		if (CONFIG_TOUCH_FTS) {
			hakios_fts_init();
		} else {
			hakios_say("touch: this board's FocalTech FT3658U has no driver in this kernel (CONFIG_TOUCH_FTS)\n");
		}
	} else if (hakios_board_has(HAKIOS_HAS_TOUCH_S3910)) {
		if (CONFIG_TOUCH_SYNAPTICS) {
			hakios_synaptics_init();
		} else {
			hakios_say("touch: this board's Synaptics S3910P has no driver in this kernel (CONFIG_TOUCH_SYNAPTICS)\n");
		}
	} else if (hakios_board_has(HAKIOS_HAS_TOUCH_FT5X06)) {
		if (CONFIG_TOUCH_FT5X06) {
			hakios_ft5x06_init();
		} else {
			hakios_say("touch: this board's FocalTech FT5x06-family touch screen has no driver in this kernel (CONFIG_TOUCH_FT5X06)\n");
		}
	} else if (hakios_board_has(HAKIOS_HAS_TOUCH_GOODIX)) {
		if (CONFIG_TOUCH_GOODIX) {
			hakios_goodix_init();
		} else {
			hakios_say("touch: this board's Goodix touch screen has no driver in this kernel (CONFIG_TOUCH_GOODIX)\n");
		}
	} else if (PE_parse_boot_argn("touchscreen", &asked, sizeof(asked)) && asked != 0) {
		/* boot-arg touchscreen=1 asks for the touch screen; read here only to say that this board has none */
		hakios_say("touch: touchscreen=%d, but this board's board.dts lists no touch controller (\"touch-...\")\n", asked);
	}
}

/*
 * (popsicle Stage 2a) Opt-in, strictly read-only SCM_IS_CALL_AVAILABLE probe for
 * SM8850 QTEE/SMCInvoke calls required by goodix_us2 (gfus_v1). Zero state writes,
 * zero ShmBridge creation, zero TA loads, zero RPMB access. Enabled only by smci_probe=1.
 */
static void
hakios_smci_probe(void)
{
	uint32_t arg = 0;

	if (!PE_parse_boot_argn("smci_probe", &arg, sizeof(arg)) || arg == 0) {
		return;
	}
	uint64_t answer = 0;
	uint64_t how = SCM_FAST | SCM_64 | SCM_SIP;
	int base_rc = hakios_scm_call(how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
	    SCM_SIP | SCM_IS_CALL_AVAILABLE, 0, 0, &answer);
	if (base_rc != 0) {
		how = SCM_FAST | SCM_SIP;
		base_rc = hakios_scm_call(how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
		    SCM_SIP | SCM_IS_CALL_AVAILABLE, 0, 0, &answer);
	}
	hakios_say("smci-probe: IS_CALL_AVAILABLE base how=%#llx rc=%d ans=%#llx\n",
	    (unsigned long long)how, base_rc, (unsigned long long)answer);
	if (base_rc != 0) {
		return;
	}
	static const struct {
		const char *name;
		uint64_t fn;
	} calls[] = {
		{ "PAS_INIT_IMAGE",    SCM_SIP | SCM_PAS_INIT_IMAGE },
		{ "PAS_AUTH_RESET",    SCM_SIP | SCM_PAS_AUTH_AND_RESET },
		{ "SHM_ENABLE",        SCM_SIP | SCM_CALL(0x0c, 0x1c) },
		{ "SHM_DELETE",        SCM_SIP | SCM_CALL(0x0c, 0x1d) },
		{ "SHM_CREATE",        SCM_SIP | SCM_CALL(0x0c, 0x1e) },
		{ "WAITQ_GET",         SCM_SIP | SCM_CALL(0x24, 0x03) },
		{ "WAITQ_GET_64",      SCM_64 | SCM_SIP | SCM_CALL(0x24, 0x03) },
		{ "WAITQ_GET_FAST",    SCM_FAST | SCM_64 | SCM_SIP | SCM_CALL(0x24, 0x03) },
		{ "QSEOS_DEREG_LID",   (0x32ull << 24) | SCM_CALL(0x02, 0x02) },
		{ "SMCINVOKE_LEGACY",  (0x32ull << 24) | SCM_CALL(0x06, 0x00) },
		{ "SMCINVOKE_CB_RSP",  (0x32ull << 24) | SCM_CALL(0x06, 0x01) },
		{ "SMCINVOKE",         (0x32ull << 24) | SCM_CALL(0x06, 0x02) },
		{ "INVOKE_ACK_DB",     (0x32ull << 24) | SCM_CALL(0x06, 0x06) },
		{ "SIP_INVOKE_6_2",    SCM_SIP | SCM_CALL(0x06, 0x02) },
	};
	for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
		answer = 0;
		int rc = hakios_scm_call(how | SCM_IS_CALL_AVAILABLE, SCM_ONE_VALUE,
		    calls[i].fn, 0, 0, &answer);
		hakios_say("smci-probe: %-16s fn=%#010llx rc=%d avail=%#llx\n",
		    calls[i].name, (unsigned long long)calls[i].fn, rc, (unsigned long long)answer);
	}
}

void
hakios_drivers_init(void)
{
	/* (a kernel made without some drivers says so first: a part that does nothing for that is not a fault) */
	if (KCONFIG_OFF[0] != 0) {
		hakios_say("kconfig: made of %s, without %s\n", KCONFIG_MADE_OF, KCONFIG_OFF);
	}
	/* what everything else reads */
	hakios_input_init();           /* /dev/hakios-touch: the queue every source of touches and keys feeds */
	hakios_hid_init();             /* /dev/hakios-hid: the HID devices programs make (board/hid.c, MiniIOHIDResource.cpp) */
	hakios_board_init();            /* which board this is and what it has, in the log (board/board.c) */

	/* the processor */
	if (CONFIG_QCOM_SCMI_PERF) {
		hakios_scmi_perf_init();  /* firmware performance levels and limits */
	}
	if (CONFIG_QCOM_CPUFREQ) {
		hakios_cpufreq_init();  /* boot-arg cpufreq=1: full speed; with it the memory's vote (ddr=) and cpuload=, membench= */
	}

	/* what a person touches and sees */
	if (CONFIG_VIRTIO_INPUT) {
		hakios_virtio_input_init();  /* boot-arg virtio_input=1: QEMU's pointer and keyboard */
	}
	touch_controller_init();        /* boot-arg touchscreen=1: the touch screen, by the driver of the controller the board lists */
	if (CONFIG_TOUCH_GOODIX && hakios_board_has(HAKIOS_HAS_REAR_DISPLAY)) {
		hakios_goodix_rear_init();  /* (2026-12-06) the rear screen's GT9615 (board/goodix.c): on by default, rear_touch=0 off */
	}
	if (CONFIG_PROFILER) {
		hakios_prof_start();  /* boot-arg hakios_prof=NAME: a sampling profiler */
	}
	if (CONFIG_QCOM_BUTTONS) {
		hakios_buttons_init();  /* boot-arg buttons=1: the power and volume keys */
	}
	if (CONFIG_QCOM_RTC) {
		hakios_rtc_init();  /* the PMIC's clock, read once for process 1: hw.rtc_seconds (rtc=0: not read) */
	}
	if (CONFIG_BATTERY_FROM_LOADER) {
		hakios_battery_init();  /* boot-arg battery=1: the charger's state, from the loader */
	}
	if (CONFIG_QCOM_UFS) {
		hakios_ufs_init();  /* the phone's storage, read only */
	}
	hakios_net_init();             /* en0, if something carries its frames */
	if (CONFIG_WIFI_PEACH && hakios_board_has(HAKIOS_HAS_WIFI_PEACH)) {
		hakios_peach_init();  /* (popsicle) nw=1: en0 and Darwin's Wi-Fi now, the radio on PCIe 0 peach_wait s later */
	}
	if (CONFIG_ADRENO_A6XX) {
		hakios_adreno_init();  /* boot-arg adreno=N: the GPU */
	}
	if (CONFIG_ADRENO_GEN8 && hakios_board_has(HAKIOS_HAS_GPU_GEN8)) {
		hakios_gen8_init();     /* (popsicle) gpu=1: the Adreno 840v2 */
	}
	if (CONFIG_BACKLIGHT) {
		hakios_backlight_init();  /* boot-arg backlight=N: the panel's light, hw.backlight.* */
	}
	if (CONFIG_REAR_DISPLAY) {
		hakios_rear_init();  /* (popsicle) rear=0 leaves it: the rear panel off at boot, /dev/hakios-rear for reard */
	}
	if (CONFIG_QCOM_THERMAL) {
		hakios_thermal_init();  /* boot-arg thermal=N: held back when hot, hw.thermal.* */
	}

	/* what talks to the other processors */
	if (CONFIG_WIFI_WCN6750) {
		hakios_wifi_init();  /* boot-arg wifi=1 */
	}
	if (CONFIG_AUDIO_DSP) {
		hakios_adsp_init();  /* boot-arg adsp=1: the audio DSP; sound, the microphones and the battery's details follow it */
	}
	if (CONFIG_MODEM_SM8850 && hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		hakios_sm8850_adsp_mpss_start();  /* (popsicle) mpss=1 / cell=1: the modem, on a thread of its own, first */
		hakios_sm8850_adsp_init();        /* (popsicle) adsp=1: the SM8850 audio DSP (16.5's modem came up only with it) */
	}
	if (CONFIG_MODEM_SM7325) {
		hakios_mpss_init();  /* boot-arg modem=1: the modem started and linked (board feature "modem-sm7325") */
	}

	/* sound, and the parts that are looked at or switched by hand */
	hakios_audio_init();           /* /dev/hakios-audio: what Darwin plays, to a sink */
	if (CONFIG_VIRTIO_SOUND) {
		hakios_virtio_sound_init();  /* boot-arg virtio_sound=1: QEMU's sound device */
	}
	if (CONFIG_SPEAKER_AMPS) {
		hakios_speaker_init();  /* boot-arg speaker_probe=N: a look at the speaker amplifiers */
	}
	if (CONFIG_HAPTIC) {
		hakios_haptic_init();  /* boot-arg haptic=N: the vibration motor */
	}
	if (CONFIG_HAPTIC_CS40L26) {
		hakios_haptic_cs40l26_init();  /* (popsicle) haptic=N: its CS40L26 (feature haptic-cs40l26; it checks the board) */
	}
	if (CONFIG_IMU_LSM6DSO) {
		hakios_imu_init();  /* boot-arg sensors=N: the motion sensor, the phone's orientation */
	}
	if (CONFIG_TORCH) {
		hakios_torch_init();  /* boot-arg torch=N: the flashlight */
	}
	hakios_vbat_init();  /* boot-arg vbat=1: popsicle's battery level from its voltage (after the buttons' SPMI lock exists) */
	hakios_usbmux_init(); /* SM8850 DWC3 Apple Mode 1 (0x05AC:0x12A8) /dev/hakios-usbmux */
	hakios_soccp_init(); /* boot-arg soccp=1: popsicle's SoCCP GLINK/battmgr probe (opt-in) */
	hakios_smci_probe(); /* boot-arg smci_probe=1: read-only SM8850 SMCInvoke availability probe (opt-in) */
	hakios_qtee_sm8850_init(); /* boot-arg gfus_probe=1|2: read-only SM8850 QTEE/gfus_v1 probe (opt-in) */
	hakios_ir_init(); /* SM8850 QUP1 SE0 /dev/hakios-ir (lazy; disable via ir=0) */
	hakios_iris_init(); /* SM8850 Iris VPU v4.0 /dev/hakios-iris (opt-in: iris=1) */
	if (CONFIG_CAMERA_SM7325) {
		hakios_camera_init();  /* boot-arg cam=N: the cameras */
	}
	if (CONFIG_CAMERA_SM8850) {
		hakios_cam8_init();  /* (popsicle) cam=5 or cam8=N: the four cameras (feature camera-sm8850; it checks the board) */
	}
	if (CONFIG_BT_WCN_UART) {
		hakios_bt_uart_init();  /* boot-arg bt=1: Bluetooth UART identification, after RPMh/SPMI users */
	}

	/* storage that is not the phone's own */
	if (CONFIG_VIRTIO_BLK) {
		hakios_virtio_blk_init();  /* /dev/rvblk0: a disk image of the host (QEMU) */
	}
	if (CONFIG_SPARSE_IMAGE) {
		hakios_sparse_init();  /* /dev/rsp0: part of an image too big to hold */
	}
#if APFS
	if (CONFIG_APFS_CHECK) {
		hakios_apfs_check_init();  /* mounts and walks /dev/rvblk0 once userland has /private/var up */
	}
#endif
}
