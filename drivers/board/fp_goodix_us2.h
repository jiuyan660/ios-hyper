/* SPDX-License-Identifier: MIT */
/*
 * fp_goodix_us2.h -- Hardware & FOD geometry spec for Xiaomi 17 Pro Max (popsicle / SM8850)
 * Goodix Ultrasonic 2 (goodix_us2 / QTech module / gfus_v1 TA).
 *
 * Verified read-only from popsicle-hyperos.dtb, devcfg_a.img, mi_fp.ko,
 * synaptics_tcm2.ko, xiaomi_touch.ko, and root fp-audit/fp-goodix-pack.
 * Contains NO vendor firmware blobs, NO calibration payload, and NO device UID.
 *
 * Note: k90-annibale targets Qualcomm Ontario (QFS4008 / fp_qcom), which is NOT
 * protocol-compatible with this unit's goodix_us2 / gfus_v1 TA or SM8850 Rust
 * onekeymint (kmr-common). This header is strictly descriptive + hitbox math
 * for the opt-in read-only fod_probe=1 diagnostic in synaptics.c.
 */
#ifndef _HAKIOS_FP_GOODIX_US2_H
#define _HAKIOS_FP_GOODIX_US2_H

#include <stdbool.h>
#include <stdint.h>

#define POPSICLE_FP_VENDOR_NAME         "goodix_us2"
#define POPSICLE_FP_MODULE_NAME         "QTech"
#define POPSICLE_FP_TA_NAME             "gfus_v1"
#define POPSICLE_FP_CALI_PATH           "/mnt/vendor/persist/fingerprint/cali_data_0.so"
#define POPSICLE_FP_CALI_SIZE           198048u
#define POPSICLE_FP_CALI_MAGIC_LE       0x0003056cu

/* TrustZone SPI bus & GPIO/rail mapping (popsicle-hyperos.dtb + devcfg_a.img) */
#define POPSICLE_FP_QUP_SE              "TOP_QUP_1_SE_2"
#define POPSICLE_FP_VDD_1V8_GPIO        56u
#define POPSICLE_FP_INTR2_GPIO          78u
#define POPSICLE_FP_DETECT_GPIO         79u
#define POPSICLE_FP_IPC_GPIO            99u
/* pmh0101_l9 (3.3 V) is shared with sdhci@8804000 -- do not cut blindly. */
#define POPSICLE_FP_VDD_3V3_SHARED_RAIL 1
#define POPSICLE_FP_NETLINK_EVENT       0x19u

/* Synaptics S3910 (1200x2608 native panel space) FOD hitbox & icon geometry */
#define POPSICLE_FP_PANEL_W             1200u
#define POPSICLE_FP_PANEL_H             2608u
#define POPSICLE_FP_US_TARGET_LEFT      514u
#define POPSICLE_FP_US_TARGET_TOP       1894u
#define POPSICLE_FP_US_TARGET_RIGHT     678u
#define POPSICLE_FP_US_TARGET_BOTTOM    2074u
#define POPSICLE_FP_FOD_ICON_X          522u
#define POPSICLE_FP_FOD_ICON_Y          1910u
#define POPSICLE_FP_FOD_ICON_W          148u
#define POPSICLE_FP_FOD_ICON_H          148u
#define POPSICLE_FP_FOD_DELAY_MS        20u

/* DT sensor bounding box (slightly wider than us.target) */
#define POPSICLE_FP_DT_BOX_LEFT         480u
#define POPSICLE_FP_DT_BOX_TOP          1906u
#define POPSICLE_FP_DT_BOX_RIGHT        719u
#define POPSICLE_FP_DT_BOX_BOTTOM       2165u

/* HyperOS synaptics_tcm2.ko FOD notification modes (not yet issued by ios-hyper) */
#define POPSICLE_FP_SYNA_MODE_FOD_DOWNUP 1001u
#define POPSICLE_FP_SYNA_MODE_1011       1011u
#define POPSICLE_FP_MI_FP_CMD_BLANK      2u
#define POPSICLE_FP_MI_FP_CMD_UNBLANK    3u

static inline bool
popsicle_fp_in_us_target(uint32_t raw_x, uint32_t raw_y)
{
	return raw_x >= POPSICLE_FP_US_TARGET_LEFT &&
	       raw_x <= POPSICLE_FP_US_TARGET_RIGHT &&
	       raw_y >= POPSICLE_FP_US_TARGET_TOP &&
	       raw_y <= POPSICLE_FP_US_TARGET_BOTTOM;
}

#endif /* _HAKIOS_FP_GOODIX_US2_H */
