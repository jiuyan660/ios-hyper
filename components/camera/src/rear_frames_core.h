/*
 * The sums of rear_frames.c, without Apple's frameworks, so that tools/ and a PC can try them: an 8-bit NV12 picture, turned,
 * mirrored, cut to the proportions asked for around its middle, and made smaller, to BGRA.
 */
#ifndef REAR_FRAMES_CORE_H
#define REAR_FRAMES_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RF_MAX  1024

struct rf_picture {
	const uint8_t   *luma, *chroma;
	size_t          luma_stride, chroma_stride;
	int             w, h;
	bool            full_range;
	int             degrees;
	bool            flip_h, flip_v;         /* after the turn */
};

static inline uint8_t
rf_clamp(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

/* out: ow x oh, mirrored left to right. Three luma samples each way a pixel, one of chroma. */
static bool
rf_make(const struct rf_picture *p, uint32_t *out, int ow, int oh)
{
	static _Thread_local int along[RF_MAX * 3], across[RF_MAX * 3];
	bool quarter = p->degrees == 90 || p->degrees == 270;
	int tw = quarter ? p->h : p->w, th = quarter ? p->w : p->h, cw = tw, ch = th;

	if (p->w < 16 || p->h < 16 || ow < 1 || oh < 1 || ow > RF_MAX || oh > RF_MAX || p->luma == NULL || p->chroma == NULL) {
		return false;
	}
	if ((int64_t)tw * oh > (int64_t)th * ow) {              /* too wide: its middle */
		cw = (int)((int64_t)th * ow / oh);
	} else {
		ch = (int)((int64_t)tw * oh / ow);
	}
	/* where each third of an output column (across) and row (along) is in the upright picture, then in the buffer */
	for (int i = 0; i < ow * 3; i++) {
		int a = (tw - cw) / 2 + (int)(((int64_t)(2 * i + 1) * cw) / (6 * ow));

		a = tw - 1 - a;                                 /* the mirror */
		if (p->flip_h) { a = tw - 1 - a; }
		if (p->degrees == 90 || p->degrees == 180) { a = tw - 1 - a; }
		across[i] = a;
	}
	for (int i = 0; i < oh * 3; i++) {
		int b = (th - ch) / 2 + (int)(((int64_t)(2 * i + 1) * ch) / (6 * oh));

		if (p->flip_v) { b = th - 1 - b; }
		if (p->degrees == 180 || p->degrees == 270) { b = th - 1 - b; }
		along[i] = b;
	}
	/* the buffer's rows from the outside in: a quarter turn makes them the output's columns */
	int n = quarter ? ow : oh, m = quarter ? oh : ow;
	const int *rows = quarter ? across : along, *cols = quarter ? along : across;
	size_t step = quarter ? (size_t)ow : 1, start = quarter ? 1 : (size_t)ow;
	int y_low = p->full_range ? 0 : 16, y_scale = p->full_range ? 256 : 298;
	int rv = p->full_range ? 403 : 459, gu = p->full_range ? 48 : 55, gv = p->full_range ? 120 : 136, bu = p->full_range ? 475 : 541;

	for (int i = 0; i < n; i++) {
		const uint8_t *l0 = p->luma + (size_t)rows[3 * i] * p->luma_stride, *l1 = p->luma + (size_t)rows[3 * i + 1] * p->luma_stride,
		    *l2 = p->luma + (size_t)rows[3 * i + 2] * p->luma_stride;
		const uint8_t *c = p->chroma + (size_t)(rows[3 * i + 1] / 2) * p->chroma_stride;
		uint32_t *d = out + (size_t)i * start;

		for (int j = 0; j < m; j++, d += step) {
			int x0 = cols[3 * j], x1 = cols[3 * j + 1], x2 = cols[3 * j + 2];
			int sum = l0[x0] + l0[x1] + l0[x2] + l1[x0] + l1[x1] + l1[x2] + l2[x0] + l2[x1] + l2[x2];
			int y = ((sum * 7282 >> 16) - y_low) * y_scale + 128;
			int u = c[x1 & ~1] - 128, v = c[x1 | 1] - 128;

			*d = 0xff000000u | (uint32_t)rf_clamp((y + rv * v) >> 8) << 16 | (uint32_t)rf_clamp((y - gu * u - gv * v) >> 8) << 8 |
			    rf_clamp((y + bu * u) >> 8);
		}
	}
	return true;
}
#endif
