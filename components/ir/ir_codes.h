/* SPDX-License-Identifier: MIT */
/*
 * ir_codes.h -- Clean-room IR protocol encoders (MiTV, NEC, NECx/Samsung32,
 * Sony SIRC 12/15/20, Philips RC5, Gree 67-bit AC, Coolix 24-bit AC) plus
 * Xiaomi TV and Mobile STB preset tables (irext MIT / Flipper-IRDB CC0-1.0).
 */
#ifndef _HAKIOS_IR_CODES_H
#define _HAKIOS_IR_CODES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef HAKIOS_IR_HOST_TEST
#include "../../include/board/hakios_ir.h"
#else
#include "../../include/board/hakios_ir.h"
#endif

static inline bool
ir_frame_push(struct hakios_ir_frame *f, uint32_t us)
{
	if (f->count >= HAKIOS_IR_MAX_DURATIONS) {
		return false;
	}
	f->durations_us[f->count++] = us;
	return true;
}

static inline bool
ir_frame_push_pair(struct hakios_ir_frame *f, uint32_t mark_us, uint32_t space_us)
{
	return ir_frame_push(f, mark_us) && ir_frame_push(f, space_us);
}

/* ---- 1. Xiaomi TV (MiTV / MSSP2) 36 kHz --------------------------------------------------------- */
/* {36k,290,msb}<2,-2|2,-3|2,-4|2,-5>(1000u,-2,D:8,F:8,C:4,2,^30m)*  C = nibble XOR of D and F */

static inline uint8_t
ir_mitv_checksum(uint8_t addr, uint8_t cmd)
{
	return (uint8_t)(((addr >> 4) ^ (addr & 0xfu) ^ (cmd >> 4) ^ (cmd & 0xfu)) & 0xfu);
}

static inline bool
ir_encode_mitv(struct hakios_ir_frame *f, uint8_t addr, uint8_t cmd, uint32_t repeats)
{
	if (repeats == 0u || repeats > 18u) {
		return false;
	}
	memset(f, 0, sizeof(*f));
	f->carrier_hz = 36000u;

	uint32_t data20 = ((uint32_t)addr << 12) | ((uint32_t)cmd << 4) | ir_mitv_checksum(addr, cmd);
	static const uint32_t sym_space[4] = { 580u, 870u, 1160u, 1450u };

	for (uint32_t r = 0; r < repeats; r++) {
		uint32_t frame_us = 0;
		if (!ir_frame_push_pair(f, 1000u, 580u)) {
			return false;
		}
		frame_us += 1580u;
		for (int s = 9; s >= 0; s--) {
			uint32_t dibit = (data20 >> (s * 2)) & 3u;
			uint32_t sp = sym_space[dibit];
			if (!ir_frame_push_pair(f, 580u, sp)) {
				return false;
			}
			frame_us += 580u + sp;
		}
		if (!ir_frame_push(f, 580u)) {
			return false;
		}
		frame_us += 580u;
		if (r + 1u < repeats) {
			uint32_t gap = (frame_us < 31660u) ? (31660u - frame_us) : 12000u;
			if (!ir_frame_push(f, gap)) {
				return false;
			}
		}
	}
	return true;
}

/* ---- 2. NEC (38 kHz, LSB first, 4 bytes) -------------------------------------------------------- */

static inline bool
ir_encode_nec4(struct hakios_ir_frame *f, uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3, uint32_t repeats)
{
	if (repeats == 0u || repeats > 5u) {
		return false;
	}
	memset(f, 0, sizeof(*f));
	f->carrier_hz = 38000u;

	uint8_t bytes[4] = { b0, b1, b2, b3 };
	if (!ir_frame_push_pair(f, 9000u, 4500u)) {
		return false;
	}
	uint32_t frame_us = 13500u;
	for (int i = 0; i < 4; i++) {
		for (int bit = 0; bit < 8; bit++) {
			uint32_t sp = ((bytes[i] >> bit) & 1u) ? 1690u : 560u;
			if (!ir_frame_push_pair(f, 560u, sp)) {
				return false;
			}
			frame_us += 560u + sp;
		}
	}
	if (!ir_frame_push(f, 560u)) {
		return false;
	}
	frame_us += 560u;

	/* Standard NEC repeat frames (108 ms period): 9000 mark, 2250 space, 560 mark */
	for (uint32_t r = 1; r < repeats; r++) {
		uint32_t gap = (r == 1u && frame_us < 108000u) ? (108000u - frame_us) : 96190u;
		if (!ir_frame_push(f, gap)) {
			return false;
		}
		if (!ir_frame_push_pair(f, 9000u, 2250u)) {
			return false;
		}
		if (!ir_frame_push(f, 560u)) {
			return false;
		}
	}
	return true;
}

/* ---- 3. NECx / Samsung32 (38 kHz, 4500/4500 leader, LSB first) ---------------------------------- */

static inline bool
ir_encode_necx(struct hakios_ir_frame *f, uint16_t addr, uint8_t cmd, uint32_t repeats)
{
	if (repeats == 0u || repeats > 5u) {
		return false;
	}
	memset(f, 0, sizeof(*f));
	f->carrier_hz = 38000u;

	uint8_t bytes[4] = {
		(uint8_t)(addr & 0xffu),
		(uint8_t)((addr >> 8) & 0xffu),
		cmd,
		(uint8_t)(~cmd)
	};
	for (uint32_t r = 0; r < repeats; r++) {
		if (!ir_frame_push_pair(f, 4500u, 4500u)) {
			return false;
		}
		for (int i = 0; i < 4; i++) {
			for (int bit = 0; bit < 8; bit++) {
				uint32_t sp = ((bytes[i] >> bit) & 1u) ? 1690u : 560u;
				if (!ir_frame_push_pair(f, 560u, sp)) {
					return false;
				}
			}
		}
		if (!ir_frame_push(f, 560u)) {
			return false;
		}
		if (r + 1u < repeats && !ir_frame_push(f, 46000u)) {
			return false;
		}
	}
	return true;
}

/* ---- 4. Sony SIRC 12/15/20-bit (40 kHz, LSB first) ---------------------------------------------- */

static inline bool
ir_encode_sirc(struct hakios_ir_frame *f, uint32_t bits, uint32_t addr, uint8_t cmd, uint32_t repeats)
{
	if ((bits != 12u && bits != 15u && bits != 20u) || repeats == 0u || repeats > 8u) {
		return false;
	}
	memset(f, 0, sizeof(*f));
	f->carrier_hz = 40000u;

	uint32_t payload = (uint32_t)(cmd & 0x7fu) | (addr << 7);
	for (uint32_t r = 0; r < repeats; r++) {
		uint32_t frame_us = 2400u;
		if (!ir_frame_push(f, 2400u)) {
			return false;
		}
		for (uint32_t b = 0; b < bits; b++) {
			uint32_t mk = ((payload >> b) & 1u) ? 1200u : 600u;
			if (!ir_frame_push_pair(f, 600u, mk)) { /* note: pair is space then mark! */
				return false;
			}
			frame_us += 600u + mk;
		}
		if (r + 1u < repeats) {
			uint32_t gap = (frame_us < 45000u) ? (45000u - frame_us) : 20000u;
			if (!ir_frame_push(f, gap)) {
				return false;
			}
		}
	}
	return true;
}

/* ---- 5. Philips RC5 (36 kHz, Manchester bi-phase, 14 bits MSB first) ---------------------------- */

static inline bool
ir_encode_rc5(struct hakios_ir_frame *f, uint8_t addr, uint8_t cmd, uint8_t toggle, uint32_t repeats)
{
	if (addr > 31u || cmd > 63u || repeats == 0u || repeats > 4u) {
		return false;
	}
	memset(f, 0, sizeof(*f));
	f->carrier_hz = 36000u;

	/* S1=1, S2=1, T=toggle&1, A4..A0, C5..C0 */
	uint16_t word = (uint16_t)((1u << 13) | (1u << 12) | ((toggle & 1u) << 11) |
	    ((addr & 0x1fu) << 6) | (cmd & 0x3fu));

	for (uint32_t r = 0; r < repeats; r++) {
		/* Convert half-bit stream (1 -> space+mark, 0 -> mark+space) skipping leading space of S1=1 */
		bool prev_mark = true;
		uint32_t run_us = 889u; /* second half of S1=1 is mark */
		uint32_t frame_us = 889u;
		for (int bit = 12; bit >= 0; bit--) {
			bool v = ((word >> bit) & 1u) != 0;
			bool halves[2] = { !v, v }; /* bit 1: space then mark; bit 0: mark then space */
			for (int h = 0; h < 2; h++) {
				if (halves[h] == prev_mark) {
					run_us += 889u;
				} else {
					if (!ir_frame_push(f, run_us)) {
						return false;
					}
					prev_mark = halves[h];
					run_us = 889u;
				}
				frame_us += 889u;
			}
		}
		if (prev_mark) {
			if (!ir_frame_push(f, run_us)) {
				return false;
			}
		}
		if (r + 1u < repeats) {
			uint32_t gap = (frame_us < 114000u) ? (114000u - frame_us) : 89000u;
			if ((f->count & 1u) == 0u) {
				f->durations_us[f->count - 1u] += gap;
			} else if (!ir_frame_push(f, gap)) {
				return false;
			}
		}
	}
	return true;
}

/* ---- 6. Gree 67-bit AC (YAW1F / YBOFB, 38 kHz) -------------------------------------------------- */
/* mode: 0=auto, 1=cool, 2=dry, 3=fan, 4=heat; fan: 0=auto, 1=low, 2=med, 3=high; temp: 16..30 */

static inline bool
ir_encode_ac_gree(struct hakios_ir_frame *f, bool power, uint8_t mode, uint8_t temp_c, uint8_t fan, bool swing)
{
	if (mode > 4u || fan > 3u || temp_c < 16u || temp_c > 30u) {
		return false;
	}
	memset(f, 0, sizeof(*f));
	f->carrier_hz = 38000u;

	uint8_t b[8] = { 0 };
	b[0] = (uint8_t)((mode & 0x7u) | (power ? 0x08u : 0x00u) | ((fan & 0x3u) << 4) | (swing ? 0x40u : 0x00u));
	b[1] = (uint8_t)((temp_c - 16u) & 0x0fu);
	b[2] = 0x20u; /* light on default */
	b[3] = 0x50u; /* fixed Gree marker */
	b[4] = swing ? 0x01u : 0x00u;
	b[5] = 0x00u;
	b[6] = 0x00u;
	/* Checksum in upper nibble of b[7] */
	uint8_t sum = (uint8_t)(((b[0] & 0xfu) + (b[1] & 0xfu) + (b[2] & 0xfu) + (b[3] & 0xfu) +
	    ((b[4] >> 4) & 0xfu) + ((b[5] >> 4) & 0xfu) + ((b[6] >> 4) & 0xfu) + 10u) & 0xfu);
	b[7] = (uint8_t)(sum << 4);

	/* Part 1: 9000/4500 + 35 bits (b[0..3] LSB + 3 bits '010') + 620/19980 gap */
	if (!ir_frame_push_pair(f, 9000u, 4500u)) {
		return false;
	}
	for (int i = 0; i < 4; i++) {
		for (int bit = 0; bit < 8; bit++) {
			uint32_t sp = ((b[i] >> bit) & 1u) ? 1660u : 540u;
			if (!ir_frame_push_pair(f, 620u, sp)) {
				return false;
			}
		}
	}
	/* 3-bit footer 0, 1, 0 */
	static const uint8_t ft3[3] = { 0, 1, 0 };
	for (int i = 0; i < 3; i++) {
		if (!ir_frame_push_pair(f, 620u, ft3[i] ? 1660u : 540u)) {
			return false;
		}
	}
	if (!ir_frame_push_pair(f, 620u, 19980u)) {
		return false;
	}
	/* Part 2: 32 bits (b[4..7] LSB) + final 620 mark */
	for (int i = 4; i < 8; i++) {
		for (int bit = 0; bit < 8; bit++) {
			uint32_t sp = ((b[i] >> bit) & 1u) ? 1660u : 540u;
			if (!ir_frame_push_pair(f, 620u, sp)) {
				return false;
			}
		}
	}
	return ir_frame_push(f, 620u);
}

/* ---- 7. Coolix 24-bit AC (Midea/Toshiba OEM, 38 kHz, MSB first, 2x repeated) -------------------- */

static inline bool
ir_encode_ac_coolix(struct hakios_ir_frame *f, bool power, uint8_t mode, uint8_t temp_c, uint8_t fan)
{
	if (mode > 4u || fan > 3u || temp_c < 17u || temp_c > 30u) {
		return false;
	}
	memset(f, 0, sizeof(*f));
	f->carrier_hz = 38000u;

	uint8_t b0 = 0xb2u, b1, b2;
	if (!power) {
		b1 = 0x7bu;
		b2 = 0xe0u;
	} else {
		static const uint8_t fan_map[4] = { 0xb0u, 0x90u, 0x50u, 0x30u };
		static const uint8_t temp_map[14] = {
			0x0u, 0x1u, 0x3u, 0x2u, 0x6u, 0x7u, 0x5u,
			0x4u, 0xcu, 0xdu, 0x9u, 0x8u, 0xau, 0xbu
		};
		static const uint8_t mode_map[5] = { 0x8u, 0x0u, 0x4u, 0x4u, 0xcu }; /* auto, cool, dry, fan, heat */
		b1 = (uint8_t)(fan_map[fan] | 0x0fu);
		b2 = (uint8_t)((temp_map[temp_c - 17u] << 4) | mode_map[mode]);
	}
	uint8_t seq[6] = { b0, (uint8_t)~b0, b1, (uint8_t)~b1, b2, (uint8_t)~b2 };

	for (int r = 0; r < 2; r++) {
		if (!ir_frame_push_pair(f, 4700u, 4400u)) {
			return false;
		}
		for (int i = 0; i < 6; i++) {
			for (int bit = 7; bit >= 0; bit--) {
				uint32_t sp = ((seq[i] >> bit) & 1u) ? 1600u : 560u;
				if (!ir_frame_push_pair(f, 560u, sp)) {
					return false;
				}
			}
		}
		if (!ir_frame_push(f, 560u)) {
			return false;
		}
		if (r == 0 && !ir_frame_push(f, 5200u)) {
			return false;
		}
	}
	return true;
}

/* ---- 8. Preset Key Tables (Xiaomi TV & Mobile STB 1..8) ----------------------------------------- */

struct ir_mitv_key {
	const char *name;
	uint8_t addr;
	uint8_t cmd;
	uint8_t default_repeats;
};

static const struct ir_mitv_key k_mitv_keys[] = {
	{ "power",    0x3cu, 0xccu, 8u },
	{ "up",       0x86u, 0x05u, 6u },
	{ "down",     0x86u, 0x06u, 6u },
	{ "left",     0x86u, 0x0bu, 6u },
	{ "right",    0x86u, 0x0cu, 6u },
	{ "ok",       0x86u, 0x0du, 6u },
	{ "back",     0x86u, 0x07u, 6u },
	{ "home",     0x86u, 0x08u, 6u },
	{ "menu",     0x86u, 0x04u, 6u },
	{ "vol+",     0x86u, 0x0eu, 6u },
	{ "vol-",     0x86u, 0x0fu, 6u },
	{ "mute",     0x86u, 0xa1u, 6u },
	{ "source",   0x86u, 0x01u, 6u },
	{ "settings", 0x86u, 0xa4u, 6u },
	{ "0",        0x86u, 0xcau, 6u },
	{ "1",        0x86u, 0xc1u, 6u },
	{ "2",        0x86u, 0xc2u, 6u },
	{ "3",        0x86u, 0xc3u, 6u },
	{ "4",        0x86u, 0xc4u, 6u },
	{ "5",        0x86u, 0xc5u, 6u },
	{ "6",        0x86u, 0xc6u, 6u },
	{ "7",        0x86u, 0xc7u, 6u },
	{ "8",        0x86u, 0xc8u, 6u },
	{ "9",        0x86u, 0xc9u, 6u },
};

static inline const struct ir_mitv_key *
ir_find_mitv_key(const char *name)
{
	for (size_t i = 0; i < sizeof(k_mitv_keys) / sizeof(k_mitv_keys[0]); i++) {
		if (strcmp(k_mitv_keys[i].name, name) == 0) {
			return &k_mitv_keys[i];
		}
	}
	return NULL;
}

struct ir_stb_preset {
	uint8_t a0, a1;
	uint8_t power, up, down, left, right, ok, back, menu, home, vol_up, vol_dn;
};

static const struct ir_stb_preset k_stb_presets[8] = {
	/* 1: 22 DD (ZTE B860AV2.1 / Mobile STB #1) */
	{ 0x22u, 0xddu, 0xdcu, 0xcau, 0xd2u, 0x99u, 0xc1u, 0xceu, 0x95u, 0x82u, 0x88u, 0x80u, 0x81u },
	/* 2: B3 4C */
	{ 0xb3u, 0x4cu, 0xdcu, 0xcau, 0xd2u, 0x99u, 0xc1u, 0xceu, 0xc5u, 0x82u, 0x88u, 0x80u, 0x81u },
	/* 3: B2 4D */
	{ 0xb2u, 0x4du, 0xdcu, 0xcau, 0xd2u, 0x99u, 0xc1u, 0xceu, 0xc5u, 0x88u, 0x00u, 0x80u, 0x81u },
	/* 4: 00 FF */
	{ 0x00u, 0xffu, 0x18u, 0x46u, 0x16u, 0x47u, 0x15u, 0x55u, 0x40u, 0x04u, 0x4eu, 0x14u, 0x10u },
	/* 5..8: additional Mobile STB NEC addresses */
	{ 0x01u, 0xfdu, 0xdcu, 0xcau, 0xd2u, 0x99u, 0xc1u, 0xceu, 0x95u, 0x82u, 0x88u, 0x80u, 0x81u },
	{ 0x00u, 0xffu, 0xdcu, 0xcau, 0xd2u, 0x99u, 0xc1u, 0xceu, 0x95u, 0x82u, 0x88u, 0x80u, 0x81u },
	{ 0xb1u, 0x4eu, 0xdcu, 0xcau, 0xd2u, 0x99u, 0xc1u, 0xceu, 0x95u, 0x82u, 0x88u, 0x80u, 0x81u },
	{ 0x3bu, 0xc4u, 0xdcu, 0xcau, 0xd2u, 0x99u, 0xc1u, 0xceu, 0x95u, 0x82u, 0x88u, 0x80u, 0x81u },
};

static inline bool
ir_encode_stb_key(struct hakios_ir_frame *f, uint32_t preset_1_to_8, const char *key, uint32_t repeats)
{
	if (preset_1_to_8 < 1u || preset_1_to_8 > 8u || key == NULL) {
		return false;
	}
	const struct ir_stb_preset *p = &k_stb_presets[preset_1_to_8 - 1u];
	uint8_t cmd = 0;
	if      (strcmp(key, "power") == 0) cmd = p->power;
	else if (strcmp(key, "up") == 0)    cmd = p->up;
	else if (strcmp(key, "down") == 0)  cmd = p->down;
	else if (strcmp(key, "left") == 0)  cmd = p->left;
	else if (strcmp(key, "right") == 0) cmd = p->right;
	else if (strcmp(key, "ok") == 0)    cmd = p->ok;
	else if (strcmp(key, "back") == 0)  cmd = p->back;
	else if (strcmp(key, "menu") == 0)  cmd = p->menu;
	else if (strcmp(key, "home") == 0)  cmd = p->home;
	else if (strcmp(key, "vol+") == 0)  cmd = p->vol_up;
	else if (strcmp(key, "vol-") == 0)  cmd = p->vol_dn;
	else return false;
	if (cmd == 0u) {
		return false;
	}
	return ir_encode_nec4(f, p->a0, p->a1, cmd, (uint8_t)~cmd, repeats);
}

#endif /* _HAKIOS_IR_CODES_H */
