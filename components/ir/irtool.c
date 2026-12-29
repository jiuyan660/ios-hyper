/* SPDX-License-Identifier: MIT */
/*
 * irtool.c -- CLI for /dev/hakios-ir on SM8850 (popsicle).
 *
 * Subcommands:
 *   irtool probe
 *   irtool status
 *   irtool raw <hz> <d0> <d1> ...
 *   irtool tv <key> [repeats]
 *   irtool box <1..8> <key> [repeats]
 *   irtool mitv <addr_hex> <cmd_hex> [repeats]
 *   irtool nec <b0> <b1> <b2> <b3> [repeats]
 *   irtool necx <addr16_hex> <cmd_hex> [repeats]
 *   irtool sirc <12|15|20> <addr_hex> <cmd_hex> [repeats]
 *   irtool rc5 <addr_hex> <cmd_hex> [toggle] [repeats]
 *   irtool ac gree <on|off> <auto|cool|dry|fan|heat> <temp> <fan 0..3> [swing 0|1]
 *   irtool ac coolix <on|off> <auto|cool|dry|fan|heat> <temp> <fan 0..3>
 *   irtool encode <any send subcommand above>  (offline waveform preview, does not open device)
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define HAKIOS_IR_HOST_TEST 1
#undef HAKIOS_IR_HOST_TEST
#include "../../include/board/hakios_ir.h"
#include "ir_codes.h"

/* Reuse exact kernel waveform expander for offline `irtool encode` preview. */
static inline int
expand_preview(const struct hakios_ir_frame *f, uint32_t *words, uint32_t cap,
    uint32_t *out_total_us, uint32_t *out_samples, uint32_t *out_high, uint32_t *out_words)
{
	if (f->carrier_hz < HAKIOS_IR_MIN_CARRIER_HZ || f->carrier_hz > HAKIOS_IR_MAX_CARRIER_HZ ||
	    f->count == 0u || f->count > HAKIOS_IR_MAX_DURATIONS) {
		return -EINVAL;
	}
	uint64_t sum = 0;
	for (uint32_t i = 0; i < f->count; i++) {
		if (f->durations_us[i] < HAKIOS_IR_MIN_DURATION_US || f->durations_us[i] > HAKIOS_IR_MAX_TOTAL_US) {
			return -EINVAL;
		}
		sum += f->durations_us[i];
		if (sum > HAKIOS_IR_MAX_TOTAL_US) {
			return -EMSGSIZE;
		}
	}
	uint64_t e_last = sum - 5u;
	uint32_t period = (HAKIOS_IR_SPI_HZ + (f->carrier_hz / 2u)) / f->carrier_hz;
	uint32_t high = (10u * period) / 25u;
	uint32_t samples = (uint32_t)((e_last * 1920ULL) / 1000ULL);
	uint32_t nw = ((samples + 31u) / 32u) + 4u;
	if (nw > cap) {
		return -EMSGSIZE;
	}
	memset(words, 0, (size_t)nw * sizeof(uint32_t));
	uint32_t seg = 0, phase = 0, hc = 0;
	uint64_t seg_end = (uint64_t)f->durations_us[0] - 5u;
	for (uint32_t i = 0; i < samples; i++) {
		uint64_t t = ((uint64_t)i * 1000ULL) / 1920ULL;
		while (seg + 1u < f->count && seg_end < t) {
			seg++;
			seg_end += f->durations_us[seg];
		}
		if ((seg & 1u) == 0u) {
			if (phase < high) {
				words[i >> 5] |= (1u << (31u - (i & 31u)));
				hc++;
			}
			if (++phase >= period) {
				phase = 0;
			}
		} else {
			phase = 0;
		}
	}
	*out_total_us = (uint32_t)e_last;
	*out_samples = samples;
	*out_high = hc;
	*out_words = nw;
	return 0;
}

static bool
parse_u32(const char *s, int base, uint32_t *out)
{
	char *end = NULL;
	errno = 0;
	unsigned long v = strtoul(s, &end, base);
	if (errno != 0 || end == s || *end != '\0' || v > 0xffffffffUL) {
		return false;
	}
	*out = (uint32_t)v;
	return true;
}

static int
parse_ac_mode(const char *s)
{
	if (strcmp(s, "auto") == 0) return 0;
	if (strcmp(s, "cool") == 0) return 1;
	if (strcmp(s, "dry") == 0)  return 2;
	if (strcmp(s, "fan") == 0)  return 3;
	if (strcmp(s, "heat") == 0) return 4;
	return -1;
}

static bool
build_frame_from_args(int argc, char **argv, struct hakios_ir_frame *f)
{
	if (argc < 1) {
		return false;
	}
	const char *cmd = argv[0];
	if (strcmp(cmd, "raw") == 0) {
		if (argc < 3) return false;
		memset(f, 0, sizeof(*f));
		if (!parse_u32(argv[1], 10, &f->carrier_hz)) return false;
		for (int i = 2; i < argc; i++) {
			uint32_t d = 0;
			if (!parse_u32(argv[i], 10, &d) || !ir_frame_push(f, d)) return false;
		}
		return f->count > 0;
	}
	if (strcmp(cmd, "tv") == 0) {
		if (argc < 2) return false;
		const struct ir_mitv_key *k = ir_find_mitv_key(argv[1]);
		if (!k) return false;
		uint32_t rep = k->default_repeats;
		if (argc >= 3 && !parse_u32(argv[2], 10, &rep)) return false;
		return ir_encode_mitv(f, k->addr, k->cmd, rep);
	}
	if (strcmp(cmd, "box") == 0) {
		if (argc < 3) return false;
		uint32_t preset = 0, rep = 1;
		if (!parse_u32(argv[1], 10, &preset)) return false;
		if (argc >= 4 && !parse_u32(argv[3], 10, &rep)) return false;
		return ir_encode_stb_key(f, preset, argv[2], rep);
	}
	if (strcmp(cmd, "mitv") == 0) {
		if (argc < 3) return false;
		uint32_t a = 0, c = 0, rep = 6;
		if (!parse_u32(argv[1], 16, &a) || !parse_u32(argv[2], 16, &c)) return false;
		if (argc >= 4 && !parse_u32(argv[3], 10, &rep)) return false;
		return ir_encode_mitv(f, (uint8_t)a, (uint8_t)c, rep);
	}
	if (strcmp(cmd, "nec") == 0) {
		if (argc < 5) return false;
		uint32_t b[4], rep = 1;
		for (int i = 0; i < 4; i++) {
			if (!parse_u32(argv[1 + i], 16, &b[i]) || b[i] > 0xffu) return false;
		}
		if (argc >= 6 && !parse_u32(argv[5], 10, &rep)) return false;
		return ir_encode_nec4(f, (uint8_t)b[0], (uint8_t)b[1], (uint8_t)b[2], (uint8_t)b[3], rep);
	}
	if (strcmp(cmd, "necx") == 0) {
		if (argc < 3) return false;
		uint32_t a = 0, c = 0, rep = 1;
		if (!parse_u32(argv[1], 16, &a) || !parse_u32(argv[2], 16, &c) || a > 0xffffu || c > 0xffu) return false;
		if (argc >= 4 && !parse_u32(argv[3], 10, &rep)) return false;
		return ir_encode_necx(f, (uint16_t)a, (uint8_t)c, rep);
	}
	if (strcmp(cmd, "sirc") == 0) {
		if (argc < 4) return false;
		uint32_t bits = 0, a = 0, c = 0, rep = 3;
		if (!parse_u32(argv[1], 10, &bits) || !parse_u32(argv[2], 16, &a) || !parse_u32(argv[3], 16, &c)) return false;
		if (argc >= 5 && !parse_u32(argv[4], 10, &rep)) return false;
		return ir_encode_sirc(f, bits, a, (uint8_t)c, rep);
	}
	if (strcmp(cmd, "rc5") == 0) {
		if (argc < 3) return false;
		uint32_t a = 0, c = 0, tog = 0, rep = 2;
		if (!parse_u32(argv[1], 16, &a) || !parse_u32(argv[2], 16, &c)) return false;
		if (argc >= 4 && !parse_u32(argv[3], 10, &tog)) return false;
		if (argc >= 5 && !parse_u32(argv[4], 10, &rep)) return false;
		return ir_encode_rc5(f, (uint8_t)a, (uint8_t)c, (uint8_t)tog, rep);
	}
	if (strcmp(cmd, "ac") == 0) {
		if (argc < 6) return false;
		bool pwr = (strcmp(argv[2], "on") == 0);
		if (!pwr && strcmp(argv[2], "off") != 0) return false;
		int mode = parse_ac_mode(argv[3]);
		uint32_t temp = 0, fan = 0, swing = 0;
		if (mode < 0 || !parse_u32(argv[4], 10, &temp) || !parse_u32(argv[5], 10, &fan)) return false;
		if (strcmp(argv[1], "gree") == 0) {
			if (argc >= 7 && !parse_u32(argv[6], 10, &swing)) return false;
			return ir_encode_ac_gree(f, pwr, (uint8_t)mode, (uint8_t)temp, (uint8_t)fan, swing != 0);
		}
		if (strcmp(argv[1], "coolix") == 0) {
			return ir_encode_ac_coolix(f, pwr, (uint8_t)mode, (uint8_t)temp, (uint8_t)fan);
		}
		return false;
	}
	return false;
}

static void
usage(void)
{
	fprintf(stderr,
	    "usage:\n"
	    "  irtool probe\n"
	    "  irtool status\n"
	    "  irtool [encode] raw <hz> <d0> <d1> ...\n"
	    "  irtool [encode] tv <power|up|down|left|right|ok|back|home|menu|vol+|vol-|mute|source|settings|0..9> [repeats]\n"
	    "  irtool [encode] box <1..8> <power|up|down|left|right|ok|back|menu|home|vol+|vol-> [repeats]\n"
	    "  irtool [encode] mitv <addr_hex> <cmd_hex> [repeats]\n"
	    "  irtool [encode] nec <b0> <b1> <b2> <b3> [repeats]\n"
	    "  irtool [encode] necx <addr16_hex> <cmd_hex> [repeats]\n"
	    "  irtool [encode] sirc <12|15|20> <addr_hex> <cmd_hex> [repeats]\n"
	    "  irtool [encode] rc5 <addr_hex> <cmd_hex> [toggle] [repeats]\n"
	    "  irtool [encode] ac gree <on|off> <auto|cool|dry|fan|heat> <16..30> <0..3> [swing 0|1]\n"
	    "  irtool [encode] ac coolix <on|off> <auto|cool|dry|fan|heat> <17..30> <0..3>\n");
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 2;
	}

	if (strcmp(argv[1], "encode") == 0) {
		struct hakios_ir_frame frame;
		if (!build_frame_from_args(argc - 2, argv + 2, &frame)) {
			fprintf(stderr, "irtool: invalid encode arguments\n");
			return 2;
		}
		uint32_t *words = calloc(HAKIOS_IR_MAX_WORDS, sizeof(uint32_t));
		if (!words) return 1;
		uint32_t total_us = 0, samples = 0, high = 0, nw = 0;
		int rc = expand_preview(&frame, words, HAKIOS_IR_MAX_WORDS, &total_us, &samples, &high, &nw);
		if (rc != 0) {
			fprintf(stderr, "irtool: expand failed (%d)\n", rc);
			free(words);
			return 1;
		}
		printf("encode ok: hz=%u segs=%u total_us=%u samples=%u high=%u words=%u bytes=%u first3=%08x %08x %08x\n",
		    frame.carrier_hz, frame.count, total_us, samples, high, nw, nw * 4u,
		    nw > 0 ? words[0] : 0u, nw > 1 ? words[1] : 0u, nw > 2 ? words[2] : 0u);
		free(words);
		return 0;
	}

	int fd = open(HAKIOS_IR_DEV_PATH, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "irtool: open(%s) failed: %s\n", HAKIOS_IR_DEV_PATH, strerror(errno));
		return 1;
	}

	if (strcmp(argv[1], "probe") == 0) {
		struct hakios_ir_probe p;
		memset(&p, 0, sizeof(p));
		int rc = ioctl(fd, HAKIOS_IR_IOC_PROBE, &p);
		close(fd);
		printf("probe: rc=%d step=%u mode=%s(%u) fw=%#x if_disable=%#x dma_if_en=%#x hw_param_0=%#x qup_ver=%#x\n"
		       "       clk_hz=%u clk_div=%u clk_sel=%u smmu_ok=%u bank=%u gpio83_cfg=%#x gpio173_cfg=%#x gpio173_io=%#x err=%d\n",
		    rc, p.step, p.tx_mode == 1 ? "FIFO" : (p.tx_mode == 2 ? "SE_DMA" : "NONE"), p.tx_mode,
		    p.fw_rev, p.if_disable, p.dma_if_en, p.hw_param_0, p.qup_hw_ver,
		    p.clk_hz, p.clk_div, p.clk_sel, p.smmu_ok, p.smmu_bank,
		    p.gpio83_cfg, p.gpio173_cfg, p.gpio173_io, p.last_errno);
		return rc == 0 ? 0 : 1;
	}

	if (strcmp(argv[1], "status") == 0) {
		struct hakios_ir_status st;
		memset(&st, 0, sizeof(st));
		int rc = ioctl(fd, HAKIOS_IR_IOC_GET_STATUS, &st);
		close(fd);
		printf("status: rc=%d state=%u mode=%u sent=%u errors=%u last_hz=%u samples=%u words=%u tx_us=%u irq=%#x err=%d\n",
		    rc, st.state, st.tx_mode, st.frames_sent, st.errors, st.last_carrier_hz,
		    st.last_samples, st.last_words, st.last_tx_us, st.last_irq_stat, st.last_errno);
		return rc == 0 ? 0 : 1;
	}

	struct hakios_ir_frame frame;
	if (!build_frame_from_args(argc - 1, argv + 1, &frame)) {
		close(fd);
		usage();
		return 2;
	}
	int rc = ioctl(fd, HAKIOS_IR_IOC_SEND, &frame);
	int saved_errno = errno;
	struct hakios_ir_status st;
	memset(&st, 0, sizeof(st));
	(void)ioctl(fd, HAKIOS_IR_IOC_GET_STATUS, &st);
	close(fd);

	if (rc != 0) {
		fprintf(stderr, "irtool: send failed: %s (state=%u irq=%#x)\n",
		    strerror(saved_errno), st.state, st.last_irq_stat);
		return 1;
	}
	printf("sent: hz=%u segs=%u words=%u tx_us=%u mode=%u\n",
	    frame.carrier_hz, frame.count, st.last_words, st.last_tx_us, st.tx_mode);
	return 0;
}
