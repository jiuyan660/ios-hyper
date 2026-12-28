/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Parts of the screen's sides that Back gesture leaves alone (Quick ball, Side toolbox): two of 16 bits in
 * rw_edgeback_context.zones. Bit 15: used, bit 14: right side, bits 13-7 and 6-0: first and last part, in 1/127 of the height.
 */
#ifndef _SYS_REDWOOD_EDGEBACK_ZONES_H_
#define _SYS_REDWOOD_EDGEBACK_ZONES_H_

#include <stdint.h>
#include <stdbool.h>

static inline uint32_t
rw_eb_zone_pack(bool right, uint32_t from_permille, uint32_t to_permille)
{
	uint32_t a = from_permille > 1000u ? 1000u : from_permille, b = to_permille > 1000u ? 1000u : to_permille;

	return 0x8000u | (right ? 0x4000u : 0u) | (a * 127u / 1000u) << 7 | b * 127u / 1000u;
}

static inline bool
rw_eb_zone_hit(uint32_t zones, bool right, uint32_t y, uint32_t height)
{
	uint32_t i, z, part = height == 0u ? 0u : (y >= height ? 127u : y * 127u / height);

	for (i = 0u; i < 2u; i++) {
		z = (zones >> (16u * i)) & 0xffffu;
		if ((z & 0x8000u) != 0u && ((z & 0x4000u) != 0u) == right && part >= ((z >> 7) & 0x7fu) && part <= (z & 0x7fu)) {
			return true;
		}
	}
	return false;
}

#endif
