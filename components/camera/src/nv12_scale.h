/*
 * An NV12 picture's rows made larger or smaller, bilinear, in whole numbers and many pixels at a time: the moving picture of the
 * camera, thirty times a second. Weights are of 256. A row is made in two steps: two lines of the source brought to the width of the
 * picture (nv12_line_y / nv12_line_c), then the row between them (nv12_between).
 */
#pragma once
#include <stdint.h>
#include <string.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

struct nv12_at {
	uint16_t        from;   /* the left (upper) one of the two samples */
	uint16_t        part;   /* 0..256: how much of the other */
};

/* the two samples around `at` of `count` (2 or more), and how much of each */
static inline struct nv12_at
nv12_place(float at, uint32_t count)
{
	struct nv12_at p;

	at = at < 0 ? 0 : at > (float)(count - 1) ? (float)(count - 1) : at;
	p.from = (uint16_t)at;
	if (p.from > count - 2) {
		p.from = (uint16_t)(count - 2);
	}
	p.part = (uint16_t)((at - (float)p.from) * 256 + 0.5f);
	return p;
}

/* a line of single bytes at n places: 256 times the value */
static inline void
nv12_line_y(uint16_t *restrict out, const uint8_t *restrict line, const struct nv12_at *restrict at, uint32_t n)
{
	uint32_t i = 0;

#ifdef __ARM_NEON
	for (; i + 8 <= n; i += 8) {
		uint16x8x2_t p = vld2q_u16((const uint16_t *)(at + i));
		uint16x8_t two = vdupq_n_u16(0);
		uint16_t pair[8];

		for (int k = 0; k < 8; k++) {
			memcpy(&pair[k], line + at[i + k].from, 2);
		}
		two = vld1q_u16(pair);
		uint16x8_t left = vandq_u16(two, vdupq_n_u16(255)), right = vshrq_n_u16(two, 8);

		vst1q_u16(out + i, vmlaq_u16(vmulq_u16(left, vsubq_u16(vdupq_n_u16(256), p.val[1])), right, p.val[1]));
	}
#endif
	for (; i < n; i++) {
		const uint8_t *p = line + at[i].from;

		out[i] = (uint16_t)(p[0] * (256 - at[i].part) + p[1] * at[i].part);
	}
}

/* a line of Cb Cr pairs at n places */
static inline void
nv12_line_c(uint16_t *restrict cb, uint16_t *restrict cr, const uint8_t *restrict line, const struct nv12_at *restrict at, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *p = line + 2 * at[i].from;
		uint32_t part = at[i].part;

		cb[i] = (uint16_t)(p[0] * (256 - part) + p[2] * part);
		cr[i] = (uint16_t)(p[1] * (256 - part) + p[3] * part);
	}
}

/* between two such lines: whole values, rounded */
static inline void
nv12_between(uint8_t *restrict out, const uint16_t *restrict a, const uint16_t *restrict b, uint32_t part, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		out[i] = (uint8_t)((a[i] * (256 - part) + b[i] * part + 32768) >> 16);
	}
}

/* the same as numbers with a fraction, for the colours' matrix */
static inline void
nv12_between_f(float *restrict out, const uint16_t *restrict a, const uint16_t *restrict b, uint32_t part, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		out[i] = (float)(a[i] * (256 - part) + b[i] * part) * (1.0f / 65536);
	}
}

/* out = m[0] * y + m[1] * cb + m[2] * cr + m[3], every second byte of `out` */
static inline void
nv12_colour(uint8_t *restrict out, const float *restrict y, const float *restrict cb, const float *restrict cr, const float m[4], uint32_t n)
{
	const float m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3] + 0.5f;

	for (uint32_t i = 0; i < n; i++) {
		float v = m0 * y[i] + m1 * cb[i] + m2 * cr[i] + m3;

		v = v < 0 ? 0 : v;
		v = v > 255 ? 255 : v;
		out[2 * i] = (uint8_t)(int32_t)v;
	}
}
