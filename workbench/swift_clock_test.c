/* components/clock/swift_clock.h: the constant's arithmetic; prints the new words, for a disassembler. */
#include <stdio.h>
#include "../components/clock/swift_clock.h"

int
main(void)
{
	static const uint32_t tb[][2] = { { 625, 12 }, { 1000000000, 19200000 }, { 125, 6 }, { 1000, 26 } };
	uint32_t w[SWIFT_CLOCK_WORDS], bad = 0;

	bad += swift_clock_words(125, 3, w) || swift_clock_words(1000, 24, w) || swift_clock_words(1, 1, w) || swift_clock_words(0, 1, w);
	for (unsigned t = 0; t < sizeof(tb) / sizeof(tb[0]); t++) {
		uint64_t k = 0, x = 88172645463325252ULL;

		bad += !swift_clock_words(tb[t][0], tb[t][1], w);
		for (unsigned i = 0; i < 4; i++) {
			k |= (uint64_t)(w[i] >> 5 & 0xffff) << 16 * i;
		}
		for (unsigned i = 0; i < 1000000; i++) {
			uint64_t ns = x >> (1 + i % 50), got, want;

			got = (uint64_t)((unsigned __int128)ns * k >> 64);
			want = (uint64_t)((unsigned __int128)ns * tb[t][1] / tb[t][0]);
			bad += got != want && got != want + 1;
			x ^= x << 13, x ^= x >> 7, x ^= x << 17;
		}
	}
	(void)swift_clock_words(625, 12, w);
	for (unsigned i = 0; i < SWIFT_CLOCK_WORDS; i++) {
		printf("%08x ", w[i]);
	}
	printf("\n%s\n", bad ? "FAILED" : "ok");
	return bad != 0;
}
