/* The words of Swift's deadline conversion (24A437), as they are and as they are to be: see swift_clock.c. */
#ifndef SWIFT_CLOCK_H
#define SWIFT_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

#define SWIFT_CLOCK_CACHE       0x180000000ULL  /* the shared cache as linked */
#define SWIFT_CLOCK_ADDRESS     0x181c1fca4ULL  /* in _swift_dispatchEnqueueWithDeadline: x8 = nanoseconds, x21 = ticks */
#define SWIFT_CLOCK_WORDS       6

/* the whole of the conversion, to the branch back, so that no other build passes for this one */
static const uint32_t swift_clock_was[13] = {
	0xb200f3e9, 0xeb09011f, 0x540006a3, 0xd297cee9, 0xf2a353e9, 0xf2dba5e9, 0xf2e0c489,
	0x9bc97d09, 0xcb090108, 0x8b480528, 0xd346fd08, 0x8b080515, 0x17ffffb7,
};

/* x21 = x8 * denom / numer, as the high half of x8 * (2^64 * denom / numer); false: nothing to do, or not possible */
static inline bool
swift_clock_words(uint32_t numer, uint32_t denom, uint32_t words[SWIFT_CLOCK_WORDS])
{
	uint64_t k;

	if (numer == 0 || denom == 0 || denom >= numer || (uint64_t)numer * 3 == (uint64_t)denom * 125) {
		return false;
	}
	k = (uint64_t)((((unsigned __int128)denom << 64) + numer - 1) / numer);
	words[0] = 0xd2800009u | (uint32_t)(k & 0xffff) << 5;           /* movz x9, #k */
	words[1] = 0xf2a00009u | (uint32_t)(k >> 16 & 0xffff) << 5;     /* movk x9, #k, lsl #16 */
	words[2] = 0xf2c00009u | (uint32_t)(k >> 32 & 0xffff) << 5;     /* movk x9, #k, lsl #32 */
	words[3] = 0xf2e00009u | (uint32_t)(k >> 48) << 5;              /* movk x9, #k, lsl #48 */
	words[4] = 0x9bc97d15u;                                         /* umulh x21, x8, x9 */
	words[5] = 0x17ffffbeu;                                         /* b, to where both of its ways went on */
	return true;
}

#endif
