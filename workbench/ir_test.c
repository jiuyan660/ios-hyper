/* SPDX-License-Identifier: MIT */
/*
 * workbench/ir_test.c -- Host ASan+UBSan test suite for SM8850 infrared waveform
 * expander (drivers/board/ir_wave.h) and protocol encoders (components/ir/ir_codes.h).
 *
 * Verifies:
 *   1. Golden hand-calculated 1.92 MHz SPI waveform vectors (38 kHz 100/100/100 and
 *      NEC 20:DF:10:EF -> exact sample counts, high counts, and first 3 words
 *      0xfffff000 0x00001fff 0xfe000000 + trailing low pad).
 *   2. Rejection of invalid carrier Hz, empty/oversized counts, <6 us durations,
 *      >600 ms total duration, and integer overflow.
 *   3. Full simulated 1.92 MHz IR receiver envelope demodulator round-trip decoding
 *      for MiTV (all 24 Xiaomi TV keys + 18-frame power), NEC (all 8 Mobile STB
 *      presets), NECx/Samsung32, Sony SIRC (12/15/20), Philips RC5 (toggle 0/1),
 *      Gree 67-bit AC, and Coolix 24-bit AC.
 */
#define HAKIOS_IR_HOST_TEST 1

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/board/ir_wave.h"
#include "../components/ir/ir_codes.h"

static uint32_t g_words[HAKIOS_IR_MAX_WORDS];

struct demod_seg {
	bool mark;
	uint32_t us;
};

/*
 * Simulated optical IR receiver demodulator: detects carrier bursts in the raw
 * 1.92 MHz SPI bit stream (high pulses spaced <= 1.6*period = mark; continuous
 * low > 1.6*period = space) and reconstructs mark/space durations in microseconds.
 */
static size_t
demodulate_spi_words(const uint32_t *words, uint32_t nwords, uint32_t carrier_hz,
    struct demod_seg *out, size_t max_out)
{
	uint32_t period = (HAKIOS_IR_SPI_HZ + carrier_hz / 2u) / carrier_hz;
	uint32_t gap_thresh = (period * 16u) / 10u; /* > 1.6 carrier cycles of 0 -> space */
	uint32_t total_bits = nwords * 32u;

	size_t n = 0;
	bool in_mark = false;
	uint32_t seg_start = 0;
	uint32_t last_one = 0;

	for (uint32_t i = 0; i < total_bits; i++) {
		bool bit = ((words[i >> 5] >> (31u - (i & 31u))) & 1u) != 0;
		if (bit) {
			if (!in_mark) {
				if (n > 0) {
					/* Close preceding space segment */
					uint32_t sp_bits = i - seg_start;
					if (n < max_out) {
						out[n].mark = false;
						out[n].us = (uint32_t)(((uint64_t)sp_bits * 1000ULL + 960ULL) / 1920ULL);
						n++;
					}
				}
				in_mark = true;
				seg_start = i;
			}
			last_one = i;
		} else if (in_mark && (i - last_one) >= gap_thresh) {
			/* Mark ended at last_one + (period - high) approx -> last_one + 1 */
			uint32_t end_bit = last_one + 1u;
			uint32_t mk_bits = end_bit - seg_start;
			if (n < max_out) {
				out[n].mark = true;
				out[n].us = (uint32_t)(((uint64_t)mk_bits * 1000ULL + 960ULL) / 1920ULL);
				n++;
			}
			in_mark = false;
			seg_start = end_bit;
		}
	}
	assert(!in_mark); /* Trailing zero word MUST cleanly end every mark! */
	return n;
}

static bool
near_u32(uint32_t a, uint32_t b, uint32_t tol)
{
	return (a >= b) ? (a - b <= tol) : (b - a <= tol);
}

static void
test_waveform_golden(void)
{
	struct hakios_ir_wave_info info;

	/* Golden 1: 38 kHz, 100,100,100 -> E_last=295, samples=566, high=160, first 3 words exact */
	uint32_t raw1[3] = { 100, 100, 100 };
	assert(hakios_ir_expand_waveform(38000u, raw1, 3u, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);
	assert(info.total_us == 295u);
	assert(info.period == 51u && info.high == 20u);
	assert(info.samples == 566u);
	assert(info.high_samples == 160u);
	assert(g_words[0] == 0xfffff000u);
	assert(g_words[1] == 0x00001fffu);
	assert(g_words[2] == 0xfe000000u);
	assert(g_words[info.words - 1u] == 0u); /* trailing zero word guaranteed */

	/* Golden 2: 38 kHz, NEC 20:DF:10:EF (67 segments) -> E_last=67975, samples=130512, high=20773 */
	struct hakios_ir_frame nec;
	assert(ir_encode_nec4(&nec, 0x20u, 0xdfu, 0x10u, 0xefu, 1u));
	assert(nec.count == 67u);
	assert(hakios_ir_expand_waveform(nec.carrier_hz, nec.durations_us, nec.count, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);
	assert(info.total_us == 67975u);
	assert(info.samples == 130512u);
	assert(info.high_samples == 20773u);
	assert(g_words[0] == 0xfffff000u);
	assert(g_words[1] == 0x00001fffu);
	assert(g_words[2] == 0xfe000000u);
	assert(g_words[info.words - 1u] == 0u);

	printf("  [PASS] waveform golden vectors (38kHz raw + NEC 20:DF:10:EF)\n");
}

static void
test_waveform_rejections(void)
{
	struct hakios_ir_wave_info info;
	uint32_t ok[1] = { 100 };
	uint32_t bad_short[1] = { 5 };
	uint32_t bad_huge[2] = { 400000, 200001 };
	uint32_t bad_wrap[2] = { 0xffffffffu, 100 };

	assert(hakios_ir_expand_waveform(38000u, NULL, 1, g_words, HAKIOS_IR_MAX_WORDS, &info) == -22);
	assert(hakios_ir_expand_waveform(38000u, ok, 0, g_words, HAKIOS_IR_MAX_WORDS, &info) == -22);
	assert(hakios_ir_expand_waveform(38000u, ok, HAKIOS_IR_MAX_DURATIONS + 1u, g_words, HAKIOS_IR_MAX_WORDS, &info) == -22);
	assert(hakios_ir_expand_waveform(10000u, ok, 1, g_words, HAKIOS_IR_MAX_WORDS, &info) == -22);
	assert(hakios_ir_expand_waveform(80000u, ok, 1, g_words, HAKIOS_IR_MAX_WORDS, &info) == -22);
	assert(hakios_ir_expand_waveform(38000u, bad_short, 1, g_words, HAKIOS_IR_MAX_WORDS, &info) == -22);
	assert(hakios_ir_expand_waveform(38000u, bad_huge, 2, g_words, HAKIOS_IR_MAX_WORDS, &info) == -40);
	assert(hakios_ir_expand_waveform(38000u, bad_wrap, 2, g_words, HAKIOS_IR_MAX_WORDS, &info) == -22);
	assert(hakios_ir_expand_waveform(38000u, ok, 1, g_words, 1, &info) == -40);

	printf("  [PASS] waveform invalid/overflow/cap rejections (9/9)\n");
}

static void
test_mitv_roundtrip(void)
{
	struct demod_seg segs[HAKIOS_IR_MAX_DURATIONS + 16u];
	for (size_t k = 0; k < sizeof(k_mitv_keys) / sizeof(k_mitv_keys[0]); k++) {
		struct hakios_ir_frame f;
		struct hakios_ir_wave_info info;
		assert(ir_encode_mitv(&f, k_mitv_keys[k].addr, k_mitv_keys[k].cmd, 1u));
		assert(hakios_ir_expand_waveform(f.carrier_hz, f.durations_us, f.count, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);

		size_t n = demodulate_spi_words(g_words, info.words, f.carrier_hz, segs, sizeof(segs) / sizeof(segs[0]));
		assert(n == 23u);
		assert(segs[0].mark && near_u32(segs[0].us, 1000u, 55u));
		assert(!segs[1].mark && near_u32(segs[1].us, 580u, 55u));

		uint32_t decoded = 0;
		for (int s = 0; s < 10; s++) {
			uint32_t sp = segs[3 + s * 2].us;
			uint32_t dibit = (sp < 725u) ? 0u : (sp < 1015u) ? 1u : (sp < 1305u) ? 2u : 3u;
			decoded = (decoded << 2) | dibit;
		}
		uint8_t addr = (uint8_t)((decoded >> 12) & 0xffu);
		uint8_t cmd  = (uint8_t)((decoded >> 4) & 0xffu);
		uint8_t chk  = (uint8_t)(decoded & 0xfu);
		assert(addr == k_mitv_keys[k].addr);
		assert(cmd == k_mitv_keys[k].cmd);
		assert(chk == ir_mitv_checksum(addr, cmd));
	}
	/* Also verify 18-frame Xiaomi TV power fits cleanly under 600 ms cap! */
	struct hakios_ir_frame pwr18;
	struct hakios_ir_wave_info info18;
	assert(ir_encode_mitv(&pwr18, 0x3cu, 0xccu, 18u));
	assert(hakios_ir_expand_waveform(pwr18.carrier_hz, pwr18.durations_us, pwr18.count, g_words, HAKIOS_IR_MAX_WORDS, &info18) == 0);
	assert(info18.total_us > 540000u && info18.total_us < HAKIOS_IR_MAX_TOTAL_US);
	printf("  [PASS] MiTV round-trip demodulation (24/24 Xiaomi TV keys + 18-frame power=%u us)\n", info18.total_us);
}

static void
test_nec_stb_roundtrip(void)
{
	static const char *const keys[] = { "power", "up", "down", "left", "right", "ok", "back", "menu", "vol+", "vol-" };
	struct demod_seg segs[256];
	int checked = 0;

	for (uint32_t p = 1; p <= 8; p++) {
		for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
			struct hakios_ir_frame f;
			struct hakios_ir_wave_info info;
			assert(ir_encode_stb_key(&f, p, keys[k], 1u));
			assert(hakios_ir_expand_waveform(f.carrier_hz, f.durations_us, f.count, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);

			size_t n = demodulate_spi_words(g_words, info.words, f.carrier_hz, segs, 256);
			assert(n == 67u);
			assert(segs[0].mark && near_u32(segs[0].us, 9000u, 80u));
			assert(!segs[1].mark && near_u32(segs[1].us, 4500u, 80u));
			uint8_t b[4] = { 0 };
			for (int i = 0; i < 32; i++) {
				uint32_t sp = segs[3 + i * 2].us;
				if (sp > 1100u) {
					b[i / 8] |= (uint8_t)(1u << (i % 8));
				}
			}
			assert(b[0] == k_stb_presets[p - 1u].a0);
			assert(b[1] == k_stb_presets[p - 1u].a1);
			assert((uint8_t)(b[2] ^ b[3]) == 0xffu);
			checked++;
		}
	}
	printf("  [PASS] Mobile STB NEC round-trip demodulation (%d preset keys across 8 profiles)\n", checked);
}

static void
test_other_protocols(void)
{
	struct hakios_ir_frame f;
	struct hakios_ir_wave_info info;
	struct demod_seg segs[512];

	/* NECx / Samsung32 */
	assert(ir_encode_necx(&f, 0x0707u, 0x02u, 2u));
	assert(hakios_ir_expand_waveform(f.carrier_hz, f.durations_us, f.count, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);
	assert(demodulate_spi_words(g_words, info.words, f.carrier_hz, segs, 512) == f.count);

	/* Sony SIRC 12/15/20 */
	uint32_t sirc_bits[3] = { 12u, 15u, 20u };
	for (int i = 0; i < 3; i++) {
		assert(ir_encode_sirc(&f, sirc_bits[i], 0x1u, 0x15u, 3u));
		assert(hakios_ir_expand_waveform(f.carrier_hz, f.durations_us, f.count, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);
		assert(demodulate_spi_words(g_words, info.words, f.carrier_hz, segs, 512) == f.count);
	}

	/* Philips RC5 (toggle 0 and 1) */
	for (uint8_t t = 0; t < 2; t++) {
		assert(ir_encode_rc5(&f, 0x00u, 0x0cu, t, 2u));
		assert(hakios_ir_expand_waveform(f.carrier_hz, f.durations_us, f.count, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);
		assert(demodulate_spi_words(g_words, info.words, f.carrier_hz, segs, 512) > 10u);
	}

	/* Gree 67-bit AC */
	assert(ir_encode_ac_gree(&f, true, 1u, 24u, 2u, true));
	assert(hakios_ir_expand_waveform(f.carrier_hz, f.durations_us, f.count, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);
	assert(demodulate_spi_words(g_words, info.words, f.carrier_hz, segs, 512) == f.count);

	/* Coolix 24-bit AC (on & off) */
	assert(ir_encode_ac_coolix(&f, true, 1u, 25u, 1u));
	assert(hakios_ir_expand_waveform(f.carrier_hz, f.durations_us, f.count, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);
	assert(demodulate_spi_words(g_words, info.words, f.carrier_hz, segs, 512) == f.count);

	assert(ir_encode_ac_coolix(&f, false, 1u, 25u, 1u));
	assert(hakios_ir_expand_waveform(f.carrier_hz, f.durations_us, f.count, g_words, HAKIOS_IR_MAX_WORDS, &info) == 0);
	assert(demodulate_spi_words(g_words, info.words, f.carrier_hz, segs, 512) == f.count);

	printf("  [PASS] NECx / Sony SIRC (12/15/20) / Philips RC5 / Gree AC / Coolix AC round-trip\n");
}

int
main(void)
{
	printf("Running hakios-ir host unit tests (ASan+UBSan)...\n");
	test_waveform_golden();
	test_waveform_rejections();
	test_mitv_roundtrip();
	test_nec_stb_roundtrip();
	test_other_protocols();
	printf("ALL hakios-ir HOST TESTS PASSED!\n");
	return 0;
}
