/* SPDX-License-Identifier: MIT */
/*
 * rear_motion.h -- Clean-room, zero-dependency C motion & color primitives
 * for the popsicle rear OLED daemon (reard.m) targeting 60-120 Hz.
 *
 * Implements standard textbook physics and signal-processing formulas:
 *   - Analytical second-order damped harmonic oscillator (under/critical/overdamped)
 *     with velocity inheritance on retargeting (frame-rate independent).
 *   - Interval-adaptive spring stiffness & exit catch-up time warp.
 *   - Three-dot interlude breathing envelope (exponential in, sine pulse, ease-in-back out).
 *   - Rec.709 luminance-aware tanh highlight knee & hyper-saturated red roll-off
 *     (runs once per cover change in 96x60 preprocessing -> 0 ms/frame).
 *   - Fixed-point BGRA horizontal feathered sweep blender (zero transparency layer).
 */
#ifndef _HAKIOS_REAR_MOTION_H
#define _HAKIOS_REAR_MOTION_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 1. Three-branch analytical damped spring ---- */

typedef struct {
	double pos;
	double vel;
	double target;
	double stiffness; /* k */
	double damping;   /* c */
	bool   settled;
} hk_spring_t;

static inline double
hk_clampd(double v, double lo, double hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static inline void
hk_spring_init(hk_spring_t *s, double initial, double stiffness, double damping)
{
	if (!s) {
		return;
	}
	s->pos = initial;
	s->vel = 0.0;
	s->target = initial;
	s->stiffness = stiffness > 1.0 ? stiffness : 180.0;
	s->damping = damping > 0.1 ? damping : (2.0 * sqrt(s->stiffness));
	s->settled = true;
}

static inline double
hk_lyric_stiffness(double interval_s)
{
	/* Adapt spring stiffness across 100..800 ms phrase gaps: snappy on fast songs, relaxed on ballads. */
	double r = hk_clampd((interval_s - 0.10) / 0.70, 0.0, 1.0);
	return 220.0 - r * 50.0; /* 220 (fast) .. 170 (slow) */
}

static inline void
hk_spring_retarget(hk_spring_t *s, double new_target, double stiffness, double damping_ratio)
{
	if (!s) {
		return;
	}
	s->target = new_target;
	if (stiffness > 1.0) {
		s->stiffness = stiffness;
	}
	double zeta = damping_ratio > 0.1 ? damping_ratio : 0.92;
	s->damping = 2.0 * zeta * sqrt(s->stiffness);
	s->settled = (fabs(s->pos - s->target) < 0.05 && fabs(s->vel) < 0.5);
}

static inline double
hk_spring_step(hk_spring_t *s, double dt_s)
{
	if (!s || s->settled || dt_s <= 0.0) {
		return s ? s->pos : 0.0;
	}
	if (dt_s > 0.05) {
		dt_s = 0.05;
	}
	double x0 = s->pos - s->target;
	double v0 = s->vel;
	double w0 = sqrt(s->stiffness);
	double zeta = s->damping / (2.0 * w0);
	double x = 0.0, v = 0.0;

	if (zeta < 0.999) {
		/* Underdamped: subtle organic overshoot */
		double wd = w0 * sqrt(1.0 - zeta * zeta);
		double e = exp(-zeta * w0 * dt_s);
		double c = cos(wd * dt_s);
		double sn = sin(wd * dt_s);
		double b = (v0 + zeta * w0 * x0) / wd;
		x = e * (x0 * c + b * sn);
		v = e * ((b * wd - zeta * w0 * x0) * c - (x0 * wd + zeta * w0 * b) * sn);
	} else if (zeta <= 1.001) {
		/* Critically damped */
		double e = exp(-w0 * dt_s);
		double c2 = v0 + w0 * x0;
		x = e * (x0 + c2 * dt_s);
		v = e * (c2 - w0 * (x0 + c2 * dt_s));
	} else {
		/* Overdamped */
		double sq = sqrt(zeta * zeta - 1.0);
		double r1 = -w0 * (zeta - sq);
		double r2 = -w0 * (zeta + sq);
		double c2 = (v0 - r1 * x0) / (r2 - r1);
		double c1 = x0 - c2;
		double e1 = exp(r1 * dt_s);
		double e2 = exp(r2 * dt_s);
		x = c1 * e1 + c2 * e2;
		v = c1 * r1 * e1 + c2 * r2 * e2;
	}

	s->pos = s->target + x;
	s->vel = v;
	if (fabs(x) < 0.15 && fabs(v) < 1.5) {
		s->pos = s->target;
		s->vel = 0.0;
		s->settled = true;
	}
	return s->pos;
}

/* ---- 2. Exit catch-up time warp ---- */

static inline double
hk_exit_catchup_time(double elapsed_in_exit, double exit_dur, double remaining_sweep)
{
	if (exit_dur <= 0.0) {
		return elapsed_in_exit;
	}
	double u = hk_clampd(elapsed_in_exit / exit_dur, 0.0, 1.0);
	double extra = remaining_sweep > exit_dur ? (remaining_sweep - exit_dur) : 0.0;
	return elapsed_in_exit + extra * u * u;
}

/* ---- 3. Three-dot interlude breathing sample ---- */

typedef struct {
	bool   visible;
	double scale;
	double opacity;
	double dot_alpha[3];
} hk_interlude_t;

static inline hk_interlude_t
hk_interlude_sample(double t_in_gap, double gap_dur)
{
	hk_interlude_t out = { .visible = false, .scale = 0.0, .opacity = 0.0, .dot_alpha = { 0.25, 0.25, 0.25 } };
	if (gap_dur < 3.0 || t_in_gap < 0.0 || t_in_gap > gap_dur) {
		return out;
	}
	out.visible = true;
	double enter_d = 0.55;
	double exit_d = 0.45;
	double env = 1.0;
	if (t_in_gap < enter_d) {
		double u = t_in_gap / enter_d;
		env = 1.0 - pow(2.0, -10.0 * u);
	} else if (t_in_gap > gap_dur - exit_d) {
		double u = hk_clampd((gap_dur - t_in_gap) / exit_d, 0.0, 1.0);
		double s = 1.70158;
		/* Smooth ease-out-to-zero exit */
		double k = 1.0 - u;
		env = 1.0 - k * k * ((s + 1.0) * k - s);
		env = hk_clampd(env, 0.0, 1.0);
	}
	double breath = 0.92 + 0.08 * sin(t_in_gap * 2.4);
	out.scale = hk_clampd(env * breath, 0.0, 1.12);
	out.opacity = hk_clampd(env, 0.0, 1.0);

	/* Three-dot stepped luminance walk across the gap */
	double walk_phase = fmod(t_in_gap * 1.15, 3.0);
	for (int i = 0; i < 3; i++) {
		double d = fabs(walk_phase - (double)i);
		if (d > 1.5) {
			d = 3.0 - d;
		}
		double pulse = hk_clampd(1.0 - d / 1.15, 0.0, 1.0);
		out.dot_alpha[i] = 0.25 + 0.75 * (pulse * pulse * (3.0 - 2.0 * pulse));
	}
	return out;
}

/* ---- 4. Cover highlight soft knee & hyper-saturated red roll-off (0 ms/frame in 96x60 preprocessing) ---- */

static inline void
hk_tame_gamut_rgb(uint8_t *r_io, uint8_t *g_io, uint8_t *b_io)
{
	if (!r_io || !g_io || !b_io) {
		return;
	}
	double r = (double)(*r_io) / 255.0;
	double g = (double)(*g_io) / 255.0;
	double b = (double)(*b_io) / 255.0;

	/* Gentle hyper-saturated orange/red roll-off so lyrics stay crisp on scarlet covers. */
	double mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
	double mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
	double sat = mx > 1e-4 ? (mx - mn) / mx : 0.0;
	if (r > g * 1.18 && r > b * 1.25 && sat > 0.55) {
		double pull = hk_clampd((sat - 0.55) * 0.42, 0.0, 0.22);
		double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
		r = r + (lum - r) * pull;
		g = g + (lum - g) * pull;
		b = b + (lum - b) * pull;
	}

	/* Soft tanh highlight knee above Rec.709 luminance 0.68 so white covers never glare on OLED. */
	double y = 0.2126 * r + 0.7152 * g + 0.0722 * b;
	if (y > 0.68) {
		double knee = 0.68 + 0.24 * tanh((y - 0.68) / 0.24);
		double sc = knee / y;
		r *= sc;
		g *= sc;
		b *= sc;
	}

	*r_io = (uint8_t)lround(hk_clampd(r * 255.0, 0.0, 255.0));
	*g_io = (uint8_t)lround(hk_clampd(g * 255.0, 0.0, 255.0));
	*b_io = (uint8_t)lround(hk_clampd(b * 255.0, 0.0, 255.0));
}

/* ---- 5. Fast integer feathered blend between pre-rendered lit & unlit BGRA rows ---- */

static inline void
hk_blend_bgra_sweep_row(uint8_t *dst, const uint8_t *lit, const uint8_t *unlit,
    int width, int sweep_x, int edge_px)
{
	if (!dst || !lit || !unlit || width <= 0) {
		return;
	}
	if (edge_px < 1) {
		edge_px = 1;
	}
	int x0 = sweep_x - edge_px;
	int x1 = sweep_x + edge_px;
	int span = x1 - x0;

	for (int x = 0; x < width; x++) {
		const uint8_t *src;
		uint32_t w; /* 0..256 weight of lit */
		if (x <= x0) {
			src = lit + (size_t)x * 4;
			w = 256u;
		} else if (x >= x1) {
			src = unlit + (size_t)x * 4;
			w = 0u;
		} else {
			/* Smoothstep approximation in fixed point */
			int u = ((x1 - x) * 256) / span; /* 256 at x0 -> 0 at x1 */
			uint32_t t = (uint32_t)(u < 0 ? 0 : (u > 256 ? 256 : u));
			w = (t * t * (768u - 2u * t)) >> 16; /* smoothstep * 256 */
			const uint8_t *pl = lit + (size_t)x * 4;
			const uint8_t *pu = unlit + (size_t)x * 4;
			uint32_t iw = 256u - w;
			uint32_t sb = ((uint32_t)pl[0] * w + (uint32_t)pu[0] * iw) >> 8;
			uint32_t sg = ((uint32_t)pl[1] * w + (uint32_t)pu[1] * iw) >> 8;
			uint32_t sr = ((uint32_t)pl[2] * w + (uint32_t)pu[2] * iw) >> 8;
			uint32_t sa = ((uint32_t)pl[3] * w + (uint32_t)pu[3] * iw) >> 8;
			uint8_t *pd = dst + (size_t)x * 4;
			/* Premultiplied alpha-over onto dst BGRA */
			if (sa == 0u) {
				continue;
			}
			if (sa >= 255u) {
				pd[0] = (uint8_t)sb; pd[1] = (uint8_t)sg; pd[2] = (uint8_t)sr; pd[3] = 255u;
			} else {
				uint32_t inv_a = 255u - sa;
				pd[0] = (uint8_t)(sb + ((pd[0] * inv_a) >> 8));
				pd[1] = (uint8_t)(sg + ((pd[1] * inv_a) >> 8));
				pd[2] = (uint8_t)(sr + ((pd[2] * inv_a) >> 8));
				pd[3] = (uint8_t)(sa + ((pd[3] * inv_a) >> 8));
			}
			continue;
		}
		uint8_t *pd = dst + (size_t)x * 4;
		uint32_t sa = src[3];
		if (sa == 0u) {
			continue;
		}
		if (sa >= 255u) {
			pd[0] = src[0]; pd[1] = src[1]; pd[2] = src[2]; pd[3] = 255u;
		} else {
			uint32_t inv_a = 255u - sa;
			uint32_t ob = (uint32_t)src[0] + (((uint32_t)pd[0] * inv_a) >> 8);
			uint32_t og = (uint32_t)src[1] + (((uint32_t)pd[1] * inv_a) >> 8);
			uint32_t or_ = (uint32_t)src[2] + (((uint32_t)pd[2] * inv_a) >> 8);
			uint32_t oa = sa + (((uint32_t)pd[3] * inv_a) >> 8);
			pd[0] = (uint8_t)(ob > 255u ? 255u : ob);
			pd[1] = (uint8_t)(og > 255u ? 255u : og);
			pd[2] = (uint8_t)(or_ > 255u ? 255u : or_);
			pd[3] = (uint8_t)(oa > 255u ? 255u : oa);
		}
		(void)w;
	}
}

/* ---- 6. Per-word emphasis envelope (lift, scale, glow, shared 2.4 s fall) ---- */

typedef struct {
	double scale;
	double float_y_px;   /* negative = float upward */
	double glow_opacity; /* 0..1 */
} hk_emphasis_t;

static inline double
hk_ease_std(double u)
{
	u = hk_clampd(u, 0.0, 1.0);
	/* Smooth cubic ease-out close to standard UI motion curves */
	double k = 1.0 - u;
	return 1.0 - k * k * k;
}

static inline hk_emphasis_t
hk_emphasis_sample(double t, double w_start, double w_dur, double line_end,
    double font_px, bool is_last)
{
	hk_emphasis_t out = { .scale = 1.0, .float_y_px = 0.0, .glow_opacity = 0.0 };
	if (font_px <= 1.0) {
		return out;
	}
	double du = w_dur > 0.12 ? w_dur : 0.12;
	double end = line_end > w_start ? line_end : (w_start + du);
	double elapsed = t - w_start;
	if (elapsed <= -0.04) {
		return out;
	}

	/* Long-syllable & phrase-final words swell and glow noticeably more than quick syllables */
	double strength = (du >= 0.65) ? hk_clampd(sqrt(du / 1.4) * 0.85, 0.35, 1.15)
	                               : hk_clampd(0.28 + (du / 0.65) * 0.25, 0.28, 0.55);
	double glow_str = (du >= 0.55) ? hk_clampd(sqrt(du / 1.8) * 0.72, 0.20, 0.85) : 0.16;
	if (is_last && du >= 0.40) {
		strength = hk_clampd(strength * 1.35, 0.45, 1.25);
		glow_str = hk_clampd(glow_str * 1.25, 0.25, 0.90);
	}

	/* Rise curve peaks near half-duration; shared 2.4 s descent keeps the line settling together */
	double rise_d = du > 0.28 ? (du * 0.55) : 0.16;
	double pulse = 0.0;
	if (elapsed <= rise_d) {
		double u = hk_clampd((elapsed + 0.04) / (rise_d + 0.04), 0.0, 1.0);
		pulse = sin(u * 1.5707963267948966);
	} else {
		double rel_d = (du * 1.1 > 1.35 ? du * 1.1 : 1.35);
		double u = hk_clampd((elapsed - rise_d) / rel_d, 0.0, 1.0);
		pulse = 1.0 - hk_ease_std(u);
	}
	double fall = 1.0;
	if (t > end) {
		fall = 1.0 - hk_ease_std((t - end) / 2.4);
	}
	pulse = hk_clampd(pulse * fall, 0.0, 1.0);

	/* Subtle organic lift + swell + soft glow */
	out.scale = 1.0 + pulse * (0.045 + 0.085 * strength);
	out.float_y_px = -pulse * font_px * (0.042 + 0.048 * strength);
	out.glow_opacity = hk_clampd(pulse * glow_str, 0.0, 0.90);
	return out;
}

/* ---- 7. Play/Pause & Skip button spring rebound impulses ---- */

static inline double
hk_skip_rebound_px(double elapsed_s, double dir)
{
	/* Underdamped lateral kick that settles within ~260 ms (dir = -1 prev, +1 next). */
	if (elapsed_s < 0.0 || elapsed_s > 0.35) {
		return 0.0;
	}
	double e = exp(-elapsed_s * 14.0);
	return dir * 14.0 * e * sin(elapsed_s * 26.0);
}

static inline double
hk_press_scale_rebound(double elapsed_s)
{
	/* Quick dip to 0.84 -> gentle overshoot to 1.05 -> settle 1.0 within ~220 ms. */
	if (elapsed_s < 0.0 || elapsed_s > 0.30) {
		return 1.0;
	}
	double e = exp(-elapsed_s * 15.0);
	return hk_clampd(1.0 - 0.16 * e * cos(elapsed_s * 28.0), 0.82, 1.08);
}

/* ---- 8. Fluid multi-layer rotating color-pool backdrop (low-res 96x60 -> 0.25 ms/frame) ---- */

static inline void
hk_fluid_sample_bilinear(const uint8_t *src, int sw, int sh, float u, float v,
    int *b_out, int *g_out, int *r_out)
{
	/* Clamp-to-edge normalized UV sampling in BGRA */
	if (u < 0.0f) u = 0.0f; else if (u > 1.0f) u = 1.0f;
	if (v < 0.0f) v = 0.0f; else if (v > 1.0f) v = 1.0f;
	float fx = u * (float)(sw - 1);
	float fy = v * (float)(sh - 1);
	int x0 = (int)fx, y0 = (int)fy;
	int x1 = (x0 + 1 < sw) ? (x0 + 1) : x0;
	int y1 = (y0 + 1 < sh) ? (y0 + 1) : y0;
	int tx = (int)((fx - (float)x0) * 256.0f);
	int ty = (int)((fy - (float)y0) * 256.0f);
	int itx = 256 - tx, ity = 256 - ty;
	const uint8_t *p00 = src + ((size_t)y0 * sw + x0) * 4;
	const uint8_t *p10 = src + ((size_t)y0 * sw + x1) * 4;
	const uint8_t *p01 = src + ((size_t)y1 * sw + x0) * 4;
	const uint8_t *p11 = src + ((size_t)y1 * sw + x1) * 4;
	int w00 = itx * ity, w10 = tx * ity, w01 = itx * ty, w11 = tx * ty;
	*b_out = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) >> 16;
	*g_out = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11) >> 16;
	*r_out = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11) >> 16;
}

static inline void
hk_fluid_render(const uint8_t *src96, const uint8_t *prev96, int sw, int sh,
    uint8_t *dst, int dw, int dh, double t_sec, double pause_relax, double xfade_t, bool dark_scrim)
{
	if (!src96 || !dst || sw < 2 || sh < 2 || dw < 2 || dh < 2) {
		return;
	}
	float xf = (float)hk_clampd(xfade_t, 0.0, 1.0);
	float relax = (float)hk_clampd(pause_relax, 0.0, 1.0);
	float pulse = 1.0f + 0.04f * (float)sin(t_sec * 0.65);
	float scale0 = (1.38f + 0.22f * relax) * pulse;
	float a0 = (float)(t_sec * (2.0 * 3.141592653589793 / 78.0));
	float a1 = (float)(-t_sec * (2.0 * 3.141592653589793 / 49.0) + 1.15);
	float a2 = (float)(t_sec * (2.0 * 3.141592653589793 / 62.0) + 2.35);
	float c0 = cosf(a0), s0 = sinf(a0);
	float c1 = cosf(a1), s1 = sinf(a1);
	float c2 = cosf(a2), s2 = sinf(a2);
	float ox1 = -0.24f + 0.08f * sinf((float)t_sec * 0.23f);
	float oy1 =  0.16f + 0.06f * cosf((float)t_sec * 0.19f);
	float ox2 =  0.30f * c0 - 0.26f * s0;
	float oy2 =  0.30f * s0 + 0.26f * c0;
	float inv0 = 1.0f / scale0;
	float inv1 = 1.0f / (0.92f * pulse);
	float inv2 = 1.0f / (0.88f * pulse);
	int xfade_q = (int)(xf * 256.0f);
	int ixfade_q = 256 - xfade_q;

	for (int y = 0; y < dh; y++) {
		float ny = ((float)y / (float)(dh - 1)) * 2.0f - 1.0f;
		for (int x = 0; x < dw; x++) {
			float nx = ((float)x / (float)(dw - 1)) * 2.0f - 1.0f;
			/* Layer 0: full-bleed slow rotating base */
			float u0 = (nx * c0 + ny * s0) * inv0 * 0.5f + 0.5f;
			float v0 = (-nx * s0 + ny * c0) * inv0 * 0.5f + 0.5f;
			/* Layer 1: counter-rotating color pool A */
			float lx1 = nx - ox1, ly1 = ny - oy1;
			float u1 = (lx1 * c1 + ly1 * s1) * inv1 * 0.5f + 0.5f;
			float v1 = (-lx1 * s1 + ly1 * c1) * inv1 * 0.5f + 0.5f;
			/* Layer 2: orbiting color pool B */
			float lx2 = nx - ox2, ly2 = ny - oy2;
			float u2 = (lx2 * c2 + ly2 * s2) * inv2 * 0.5f + 0.5f;
			float v2 = (-lx2 * s2 + ly2 * c2) * inv2 * 0.5f + 0.5f;

			int b0, g0, r0, b1, g1, r1, b2, g2, r2;
			hk_fluid_sample_bilinear(src96, sw, sh, u0, v0, &b0, &g0, &r0);
			hk_fluid_sample_bilinear(src96, sw, sh, u1, v1, &b1, &g1, &r1);
			hk_fluid_sample_bilinear(src96, sw, sh, u2, v2, &b2, &g2, &r2);

			/* Rich jewel-toned blend: 50% base + 28% pool A + 22% pool B */
			int b = (b0 * 128 + b1 * 72 + b2 * 56) >> 8;
			int g = (g0 * 128 + g1 * 72 + g2 * 56) >> 8;
			int r = (r0 * 128 + r1 * 72 + r2 * 56) >> 8;

			if (prev96 && xfade_q < 256) {
				int pb, pg, pr;
				hk_fluid_sample_bilinear(prev96, sw, sh, u0, v0, &pb, &pg, &pr);
				b = (b * xfade_q + pb * ixfade_q) >> 8;
				g = (g * xfade_q + pg * ixfade_q) >> 8;
				r = (r * xfade_q + pr * ixfade_q) >> 8;
			}

			/* Subtle saturation boost + readability scrim (stronger on right lyric side) */
			int luma = (r * 54 + g * 183 + b * 19) >> 8;
			r = luma + (((r - luma) * 142) >> 7);
			g = luma + (((g - luma) * 142) >> 7);
			b = luma + (((b - luma) * 142) >> 7);
			if (r < 0) r = 0; else if (r > 255) r = 255;
			if (g < 0) g = 0; else if (g > 255) g = 255;
			if (b < 0) b = 0; else if (b > 255) b = 255;

			int scrim = 36 + (int)(((float)x / (float)(dw - 1)) * 62.0f); /* 14%..38% */
			int iscrim = 256 - scrim;
			if (dark_scrim) {
				b = (b * iscrim) >> 8;
				g = (g * iscrim) >> 8;
				r = (r * iscrim) >> 8;
			} else {
				b = (b * iscrim + 255 * scrim) >> 8;
				g = (g * iscrim + 255 * scrim) >> 8;
				r = (r * iscrim + 255 * scrim) >> 8;
			}

			uint8_t *o = dst + ((size_t)y * dw + x) * 4;
			o[0] = (uint8_t)b; o[1] = (uint8_t)g; o[2] = (uint8_t)r; o[3] = 255;
		}
	}
}

#ifdef __cplusplus
}
#endif

#endif /* _HAKIOS_REAR_MOTION_H */
