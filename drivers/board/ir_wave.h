/* SPDX-License-Identifier: MIT */
/*
 * ir_wave.h -- Pure-integer 1.92 MHz SPI carrier waveform expander for /dev/hakios-ir.
 *
 * Matches the Xiaomi ir-spi.ko / consumerir.qcom.so bit-stream contract:
 *   - SPI clock: 1,920,000 Hz, 32-bit MSB-first words (bit 31 shifted out first).
 *   - Cumulative segment boundaries E[j] = sum(d[0..j]) - 5 (us).
 *   - Sample count N = floor(E[last] * 1920 / 1000).
 *   - Period P = floor((1920000 + floor(f / 2)) / f), high samples H = floor(10 * P / 25).
 *   - For sample i, t = floor(i * 1000 / 1920), find first E[j] >= t:
 *     even j (mark) outputs 1 when phase < H and advances phase mod P;
 *     odd j (space) outputs 0 and resets phase = 0.
 *   - Always appends at least one full all-zero 32-bit trailing word so MOSI rests LOW.
 *
 * Shared between kernel drivers/board/ir.c, userland irtool, and host unit tests.
 */
#ifndef _HAKIOS_IR_WAVE_H
#define _HAKIOS_IR_WAVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef HAKIOS_IR_HOST_TEST
#include "../../include/board/hakios_ir.h"
#else
#include <sys/board/hakios_ir.h>
#endif

struct hakios_ir_wave_info {
	uint32_t total_us;      /* E[last] in us */
	uint32_t period;        /* P samples per carrier cycle */
	uint32_t high;          /* H high samples per carrier cycle */
	uint32_t samples;       /* N active samples */
	uint32_t high_samples;  /* Total 1-bits emitted */
	uint32_t words;         /* 32-bit words written (including >= 1 trailing zero word) */
};

/*
 * Returns 0 on success, -EINVAL (22) on bad carrier/count/duration,
 * -EMSGSIZE (40) if total duration exceeds HAKIOS_IR_MAX_TOTAL_US or output buffer is too small.
 */
static inline int
hakios_ir_expand_waveform(
    uint32_t carrier_hz,
    const uint32_t *durations_us,
    uint32_t count,
    uint32_t *out_words,
    uint32_t out_cap_words,
    struct hakios_ir_wave_info *info_out)
{
	if (durations_us == NULL || out_words == NULL) {
		return -22; /* EINVAL */
	}
	if (carrier_hz < HAKIOS_IR_MIN_CARRIER_HZ || carrier_hz > HAKIOS_IR_MAX_CARRIER_HZ) {
		return -22; /* EINVAL */
	}
	if (count == 0u || count > HAKIOS_IR_MAX_DURATIONS) {
		return -22; /* EINVAL */
	}

	uint64_t sum_us = 0;
	for (uint32_t j = 0; j < count; j++) {
		uint32_t d = durations_us[j];
		if (d < HAKIOS_IR_MIN_DURATION_US || d > HAKIOS_IR_MAX_TOTAL_US) {
			return -22; /* EINVAL */
		}
		sum_us += (uint64_t)d;
		if (sum_us > (uint64_t)HAKIOS_IR_MAX_TOTAL_US) {
			return -40; /* EMSGSIZE */
		}
	}
	if (sum_us <= 5u) {
		return -22; /* EINVAL */
	}

	uint64_t e_last = sum_us - 5u;
	uint32_t period = (HAKIOS_IR_SPI_HZ + (carrier_hz / 2u)) / carrier_hz;
	uint32_t high = (10u * period) / 25u;
	if (period < 2u || high == 0u || high >= period) {
		return -22; /* EINVAL */
	}

	uint64_t samples64 = (e_last * 1920ULL) / 1000ULL;
	if (samples64 == 0ULL) {
		return -22; /* EINVAL */
	}
	uint32_t samples = (uint32_t)samples64;
	/* Append 4 trailing zero 32-bit words (128 samples = 66.7 us) so MOSI rests cleanly LOW. */
	uint32_t words = ((samples + 31u) / 32u) + 4u;
	if (words > out_cap_words || words > HAKIOS_IR_MAX_WORDS) {
		return -40; /* EMSGSIZE */
	}

	memset(out_words, 0, (size_t)words * sizeof(uint32_t));

	uint32_t seg = 0;
	uint64_t seg_end = (uint64_t)durations_us[0] - 5u;
	uint32_t phase = 0;
	uint32_t high_cnt = 0;

	for (uint32_t i = 0; i < samples; i++) {
		uint64_t t = ((uint64_t)i * 1000ULL) / 1920ULL;
		while (seg + 1u < count && seg_end < t) {
			seg++;
			seg_end += (uint64_t)durations_us[seg];
		}
		if ((seg & 1u) == 0u) {
			if (phase < high) {
				out_words[i >> 5] |= (1u << (31u - (i & 31u)));
				high_cnt++;
			}
			phase++;
			if (phase >= period) {
				phase = 0;
			}
		} else {
			phase = 0;
		}
	}

	if (info_out != NULL) {
		info_out->total_us = (uint32_t)e_last;
		info_out->period = period;
		info_out->high = high;
		info_out->samples = samples;
		info_out->high_samples = high_cnt;
		info_out->words = words;
	}
	return 0;
}

#endif /* _HAKIOS_IR_WAVE_H */
