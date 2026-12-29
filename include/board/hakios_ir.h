/* SPDX-License-Identifier: MIT */
/*
 * hakios_ir.h -- Fixed-width kernel/userland ABI for /dev/hakios-ir
 * (SM8850 popsicle QUP1 SE0 SPI infrared transmitter).
 *
 * Protocol encoding lives in userland (irtool / apps); the kernel validates
 * carrier frequency, duration count, and the 600 ms hard cap before expanding
 * to 1.92 MHz SPI words and driving the IR emitter.
 */
#ifndef _HAKIOS_IR_H
#define _HAKIOS_IR_H

#include <stdint.h>
#ifndef HAKIOS_IR_HOST_TEST
#include <sys/ioccom.h>
#endif

#define HAKIOS_IR_DEV_PATH        "/dev/hakios-ir"
#define HAKIOS_IR_SPI_HZ          1920000u
#define HAKIOS_IR_MIN_CARRIER_HZ  20000u
#define HAKIOS_IR_MAX_CARRIER_HZ  60000u
#define HAKIOS_IR_MIN_DURATION_US 6u
#define HAKIOS_IR_MAX_DURATIONS   1024u
#define HAKIOS_IR_MAX_TOTAL_US    600000u /* 600 ms hard cap (covers 18-frame MiTV power) */
#define HAKIOS_IR_MAX_WORDS       36096u  /* ceil(600000 * 1920 / 1000 / 32) + trailing low pad */

enum hakios_ir_state {
	HAKIOS_IR_STATE_OFF       = 0,
	HAKIOS_IR_STATE_PREPARING = 1,
	HAKIOS_IR_STATE_SENDING   = 2,
	HAKIOS_IR_STATE_CANCELING = 3,
	HAKIOS_IR_STATE_FAULT     = 4,
};

enum hakios_ir_tx_mode {
	HAKIOS_IR_TX_NONE   = 0,
	HAKIOS_IR_TX_FIFO   = 1,
	HAKIOS_IR_TX_SE_DMA = 2,
};

struct hakios_ir_frame {
	uint32_t carrier_hz;                          /* 20000..60000 Hz */
	uint32_t count;                               /* 1..HAKIOS_IR_MAX_DURATIONS (even=mark, odd=space) */
	uint32_t durations_us[HAKIOS_IR_MAX_DURATIONS];
};

struct hakios_ir_probe {
	uint32_t step;        /* 1 = hardware ready; >1 = diagnostic failure stage */
	uint32_t fw_rev;      /* GENI_FW_REVISION_RO (+0x068) */
	uint32_t if_disable;  /* GENI_IF_DISABLE_RO (+0x064); bit0=FIFO_IF_DISABLE */
	uint32_t dma_if_en;   /* DMA_IF_EN_RO (+0xe20) */
	uint32_t hw_param_0;  /* SE_HW_PARAM_0 (+0xe24) */
	uint32_t qup_hw_ver;  /* QUP1 wrapper +0x004 */
	uint32_t clk_hz;      /* Selected GCC QUP1 SE0 source Hz */
	uint32_t clk_div;     /* GENI SER_M divider */
	uint32_t clk_sel;     /* GENI_CLK_SEL DFS index */
	uint32_t tx_mode;     /* enum hakios_ir_tx_mode */
	uint32_t smmu_ok;     /* 1 = Stream 0xa3 attached to shared Stage-1 SMMU bank */
	uint32_t smmu_bank;   /* Shared SMMU bank index */
	uint32_t gpio83_cfg;  /* Pre-send TLMM GPIO_CFG(83) */
	uint32_t gpio173_cfg; /* Pre-send TLMM GPIO_CFG(173) */
	uint32_t gpio173_io;  /* Pre-send TLMM GPIO_IO(173) */
	int32_t  last_errno;
};

struct hakios_ir_status {
	uint32_t state;           /* enum hakios_ir_state */
	uint32_t tx_mode;         /* enum hakios_ir_tx_mode */
	uint32_t frames_sent;
	uint32_t errors;
	uint32_t last_carrier_hz;
	uint32_t last_samples;
	uint32_t last_words;
	uint32_t last_tx_us;
	uint32_t last_irq_stat;
	int32_t  last_errno;
};

#ifndef HAKIOS_IR_HOST_TEST
#define HAKIOS_IR_IOC_SEND       _IOW('I', 1, struct hakios_ir_frame)
#define HAKIOS_IR_IOC_PROBE      _IOR('I', 2, struct hakios_ir_probe)
#define HAKIOS_IR_IOC_GET_STATUS _IOR('I', 3, struct hakios_ir_status)
#endif

#endif /* _HAKIOS_IR_H */
