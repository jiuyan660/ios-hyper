/* SPDX-License-Identifier: MIT */
/* Host unit test for popsicle goodix_us2 FOD target geometry helper. */
#include <assert.h>
#include <stdio.h>
#include "../drivers/board/fp_goodix_us2.h"

int
main(void)
{
	/* Corners inclusive */
	assert(popsicle_fp_in_us_target(POPSICLE_FP_US_TARGET_LEFT, POPSICLE_FP_US_TARGET_TOP));
	assert(popsicle_fp_in_us_target(POPSICLE_FP_US_TARGET_RIGHT, POPSICLE_FP_US_TARGET_TOP));
	assert(popsicle_fp_in_us_target(POPSICLE_FP_US_TARGET_LEFT, POPSICLE_FP_US_TARGET_BOTTOM));
	assert(popsicle_fp_in_us_target(POPSICLE_FP_US_TARGET_RIGHT, POPSICLE_FP_US_TARGET_BOTTOM));

	/* Icon center sits inside ultrasonic target */
	uint32_t cx = POPSICLE_FP_FOD_ICON_X + POPSICLE_FP_FOD_ICON_W / 2;
	uint32_t cy = POPSICLE_FP_FOD_ICON_Y + POPSICLE_FP_FOD_ICON_H / 2;
	assert(popsicle_fp_in_us_target(cx, cy));

	/* 1 px outside each edge */
	assert(!popsicle_fp_in_us_target(POPSICLE_FP_US_TARGET_LEFT - 1, cy));
	assert(!popsicle_fp_in_us_target(POPSICLE_FP_US_TARGET_RIGHT + 1, cy));
	assert(!popsicle_fp_in_us_target(cx, POPSICLE_FP_US_TARGET_TOP - 1));
	assert(!popsicle_fp_in_us_target(cx, POPSICLE_FP_US_TARGET_BOTTOM + 1));

	/* Extremes */
	assert(!popsicle_fp_in_us_target(0, 0));
	assert(!popsicle_fp_in_us_target(POPSICLE_FP_PANEL_W - 1, POPSICLE_FP_PANEL_H - 1));
	assert(!popsicle_fp_in_us_target(UINT32_MAX, UINT32_MAX));

	/* Geometry sanity: target sits inside panel */
	assert(POPSICLE_FP_US_TARGET_RIGHT < POPSICLE_FP_PANEL_W);
	assert(POPSICLE_FP_US_TARGET_BOTTOM < POPSICLE_FP_PANEL_H);
	assert(POPSICLE_FP_DT_BOX_LEFT <= POPSICLE_FP_US_TARGET_LEFT);
	assert(POPSICLE_FP_DT_BOX_RIGHT >= POPSICLE_FP_US_TARGET_RIGHT);

	printf("PASS: fp_goodix_us2_test (center=%u,%u)\n", cx, cy);
	return 0;
}
