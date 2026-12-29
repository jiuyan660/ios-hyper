/* SPDX-License-Identifier: MIT */
/*
 * ir.c -- SM8850 (Xiaomi 17 Pro Max / popsicle) QUP1 SE0 SPI infrared transmitter.
 *
 * Hardware facts verified against popsicle-hyperos.dtb, Linux gcc-kaanapali.c,
 * pinctrl-kaanapali.c, and drivers/board/synaptics.c:
 *   - QUP1 wrapper: 0x00ac0000 (size 0x2000), shared with audio (SE3) and charger (SE5).
 *   - GENI SE0:     0x00a80000 (ONLY first page 0x1000 mapped; never read +0x2000+).
 *   - MOSI pin:     GPIO 83, TLMM 0x0f100000, function 1 (qup1_se0_l1), 6 mA active,
 *                   function 0 input 2 mA sleep.
 *   - Level shift:  GPIO 173 (ls_gpio_active), output-high 2 mA; carries EGPIO_PRESENT
 *                   (bit 11) on SM8850 so EGPIO_ENABLE (bit 12) must be set when taking
 *                   ownership from the sensor island.
 *   - GCC clocks:   GCC 0x00100000, vote register +0x52008:
 *                   BIT(18) wrap1_core_2x (CBCR 0x2315c), BIT(19) wrap1_core (0x23148),
 *                   BIT(20) wrap1_m_axi (0x23140), BIT(21) wrap1_s_ahb (0x23144),
 *                   BIT(22) wrap1_s0 (CBCR 0x18004, CMD_RCGR 0x18014, DFSR 0x18028).
 *   - Apps SMMU:    0x15000000, QUP1 SE stream 0xa3; reuses synaptics.c Stage-1 bank via
 *                   hakios_touch_smmu_share() at reserved 2 MB slot IR_IOVA = 0x10800000.
 *
 * Safety invariants:
 *   - Boot-arg ir=0 disables node creation completely.
 *   - Zero hardware MMIO access, clock votes, or DMA allocation during boot.
 *   - HAKIOS_IR_IOC_PROBE is strictly read-only on GPIO 83 / GPIO 173 (never emits IR).
 *   - Never clears shared QUP1 wrapper votes BIT(18..21) and never touches pmh0101_l9.
 *   - On every send completion, timeout, or error, immediately restores GPIO 83 to sleep
 *     (LED OFF) and restores GPIO 173.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/board/hakios_ir.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "board.h"
#include "ir_wave.h"
#include "log.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern bool hakios_touch_smmu_share(uint64_t iova, uint64_t l3, uint32_t *bank);

/* ---- SM8850 popsicle hardware addresses --------------------------------------------------------- */

#define IR_TLMM_PHYS          0x0f100000UL
#define IR_TLMM_SIZE          0x00100000UL
#define IR_PIN_MOSI           83u
#define IR_PIN_MOSI_FUNC      1u              /* qup1_se0_l1 */
#define IR_PIN_LS_EN          173u            /* ls_gpio_active (has EGPIO_PRESENT bit 11) */

#define IR_GCC_PHYS           0x00100000UL
#define IR_GCC_SIZE           0x000b0000UL
#define IR_GCC_VOTE           0x52008UL
#define IR_VOTE_CORE_2X       (1u << 18)
#define IR_VOTE_CORE          (1u << 19)
#define IR_VOTE_M_AXI         (1u << 20)
#define IR_VOTE_S_AHB         (1u << 21)
#define IR_VOTE_SE0           (1u << 22)
#define IR_CBCR_M_AXI         0x23140UL
#define IR_CBCR_S_AHB         0x23144UL
#define IR_CBCR_CORE          0x23148UL
#define IR_CBCR_CORE_2X       0x2315cUL
#define IR_CBCR_SE0           0x18004UL
#define IR_SE0_CMD_RCGR       0x18014UL
#define IR_SE0_CFG_RCGR       0x18018UL
#define IR_SE0_DFSR           0x18028UL
#define IR_SE0_PERF_CFG(l)    (0x18030UL + 4UL * (l))
#define IR_SE0_PERF_M(l)      (0x18070UL + 4UL * (l))
#define IR_SE0_PERF_N(l)      (0x180b0UL + 4UL * (l))
#define IR_CLOCK_OFF          (1u << 31)
#define IR_XO_HZ              19200000u

#define IR_QUP1_PHYS          0x00ac0000UL
#define IR_QUP1_SIZE          0x00002000UL
#define IR_QUP_HW_VER         0x0004UL

/* Strictly map ONLY page 0 (0x1000 bytes); never touch +0x2000+ (ESR hazard). */
#define IR_SE0_PHYS           0x00a80000UL
#define IR_SE0_SIZE           0x00001000UL

/* GENI SE registers (page 0) */
#define SE_FORCE_DEFAULT      0x020UL
#define SE_OUTPUT_CTRL        0x024UL
#define SE_CGC_CTRL           0x028UL
#define SE_STATUS             0x040UL
#define SE_SER_M_CLK_CFG      0x048UL
#define SE_IF_DISABLE_RO      0x064UL
#define SE_FW_REVISION_RO     0x068UL
#define SE_CLK_SEL            0x07cUL
#define SE_SPI_CPHA           0x224UL
#define SE_SPI_LOOPBACK       0x22cUL
#define SE_SPI_CPOL           0x230UL
#define SE_SPI_DEMUX_OUT_INV  0x24cUL
#define SE_SPI_DEMUX_SEL      0x250UL
#define SE_BYTE_GRAN          0x254UL
#define SE_DMA_MODE_EN        0x258UL
#define SE_SPI_TRANS_CFG      0x25cUL
#define SE_TX_PACKING_CFG0    0x260UL
#define SE_TX_PACKING_CFG1    0x264UL
#define SE_SPI_WORD_LEN       0x268UL
#define SE_SPI_TX_TRANS_LEN   0x26cUL
#define SE_SPI_DELAY_COUNTERS 0x278UL
#define SE_M_CMD0             0x600UL
#define SE_M_CMD_CTRL         0x604UL
#define SE_M_IRQ_STATUS       0x610UL
#define SE_M_IRQ_EN           0x614UL
#define SE_M_IRQ_CLEAR        0x618UL
#define SE_S_IRQ_CLEAR        0x648UL
#define SE_TX_FIFO            0x700UL
#define SE_TX_FIFO_STATUS     0x800UL
#define SE_TX_WATERMARK       0x80cUL
#define SE_DMA_TX_PTR_L       0xc30UL
#define SE_DMA_TX_PTR_H       0xc34UL
#define SE_DMA_TX_ATTR        0xc38UL
#define SE_DMA_TX_LEN         0xc3cUL
#define SE_DMA_TX_IRQ_STAT    0xc40UL
#define SE_DMA_TX_IRQ_CLR     0xc44UL
#define SE_DMA_TX_IRQ_EN_SET  0xc4cUL
#define SE_DMA_TX_IRQ_EN_CLR  0xc50UL
#define SE_DMA_TX_FSM_RST     0xc58UL
#define SE_GSI_EVENT_EN       0xe18UL
#define SE_IRQ_EN             0xe1cUL
#define SE_DMA_IF_EN_RO       0xe20UL
#define SE_HW_PARAM_0         0xe24UL
#define SE_DMA_GENERAL_CFG    0xe30UL

#define SE_M_CMD_DONE         (1u << 0)
#define SE_M_CMD_CANCEL       (1u << 4)
#define SE_M_CMD_ABORT        (1u << 5)
#define SE_M_ERRORS           ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 24) | (1u << 25) | (1u << 28) | (1u << 29))
#define SE_SPI_TX_ONLY        (1u << 27)
#define SE_DMA_TX_DONE        (1u << 0)
#define SE_DMA_TX_EOT         (1u << 1)
#define SE_DMA_TX_AHB_ERR     (1u << 2)
#define SE_DMA_TX_RST_DONE    (1u << 3)
#define SE_DMA_EOT_BUF        (1u << 0)

/* Apps SMMU (shared Stage-1 bank from synaptics.c) */
#define IR_SMMU_PHYS          0x15000000UL
#define IR_SMMU_STREAM        0x00a3u         /* qcom,qupv3_1_geni_se@ac0000 iommus */
#define IR_IOVA               0x10800000ULL   /* unused 2 MB slot 0x84 in touch's 1 GB table */
#define IR_DMA_BYTES          (160u * 1024u)  /* >= HAKIOS_IR_MAX_WORDS * 4 (144384 B), 4 KB aligned */

/* ---- MMIO & TLMM helpers ------------------------------------------------------------------------ */

static LCK_GRP_DECLARE(ir_lck_grp, "hakios-ir");
static LCK_MTX_DECLARE(ir_lock, &ir_lck_grp);

static vm_offset_t ir_tlmm, ir_gcc, ir_qup, ir_se;
static bool ir_mapped;

static vm_offset_t ir_buf_va;        /* physically contiguous 160 KB waveform buffer */
static uint64_t ir_buf_pa;
static vm_offset_t ir_l3_va;         /* 4 KB Stage-1 L3 page table for IR_IOVA */
static bool ir_smmu_attached;
static uint32_t ir_smmu_bank;
static uint32_t ir_fifo_depth;

static struct hakios_ir_probe ir_last_probe;
static struct hakios_ir_status ir_status;

static inline uint32_t
rd(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
wr(vm_offset_t addr, uint32_t val)
{
	*(volatile uint32_t *)addr = val;
}

#define HAKIOS_TLMM ir_tlmm
#define HAKIOS_TLMM_EGPIO 1
#include "tlmm.h"

static void
ir_sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static uint64_t
ir_now_us(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ULL;
}

/* ---- Clock & SMMU setup ------------------------------------------------------------------------- */

static uint32_t
ir_rcg_rate(uint32_t cfg, uint32_t m, uint32_t not_n_minus_m)
{
	static const uint32_t parent[8] = { IR_XO_HZ, 600000000u, 0, 0, 0, 0, 300000000u, 0 };
	uint64_t hz = parent[(cfg >> 8) & 7u];
	uint32_t div = cfg & 0x1fu;
	uint32_t mode = (cfg >> 12) & 3u;

	if (hz == 0) {
		return 0;
	}
	if (div != 0) {
		hz = (hz * 2ULL) / (div + 1u);
	}
	if (mode != 0) {
		uint32_t mv = m & 0xffffu;
		uint32_t nv = (~not_n_minus_m & 0xffffu) + mv;
		if (nv != 0) {
			hz = (hz * mv) / nv;
		}
	}
	return (uint32_t)hz;
}

static bool
ir_map_mmio(void)
{
	if (ir_mapped) {
		return true;
	}
	ir_tlmm = ml_io_map(IR_TLMM_PHYS, IR_TLMM_SIZE);
	ir_gcc  = ml_io_map(IR_GCC_PHYS, IR_GCC_SIZE);
	ir_qup  = ml_io_map(IR_QUP1_PHYS, IR_QUP1_SIZE);
	ir_se   = ml_io_map(IR_SE0_PHYS, IR_SE0_SIZE);
	if (!ir_tlmm || !ir_gcc || !ir_qup || !ir_se) {
		return false;
	}
	ir_mapped = true;
	return true;
}

static bool
ir_clocks_on(uint32_t *out_hz, uint32_t *out_sel, uint32_t *out_div)
{
	/* Vote QUP1 wrapper clocks (never clear shared BIT 18..21) + SE0 (BIT 22). */
	uint32_t vote = rd(ir_gcc + IR_GCC_VOTE);
	wr(ir_gcc + IR_GCC_VOTE, vote | IR_VOTE_CORE_2X | IR_VOTE_CORE | IR_VOTE_M_AXI | IR_VOTE_S_AHB);

	uint32_t qup_ver = rd(ir_qup + IR_QUP_HW_VER);
	uint32_t major = (qup_ver >> 28) & 0xfu;
	uint32_t minor = (qup_ver >> 16) & 0xfffu;
	uint32_t oversample = (major == 1u && minor == 0u) ? 2u : 1u;
	uint32_t target = HAKIOS_IR_SPI_HZ * oversample;

	uint32_t best_hz = 0, best_sel = 0, best_div = 0;
	if (rd(ir_gcc + IR_SE0_DFSR) & 1u) {
		for (uint32_t lvl = 0; lvl < 8u; lvl++) {
			uint32_t hz = ir_rcg_rate(rd(ir_gcc + IR_SE0_PERF_CFG(lvl)),
			    rd(ir_gcc + IR_SE0_PERF_M(lvl)), rd(ir_gcc + IR_SE0_PERF_N(lvl)));
			if (hz >= target && (hz % target) == 0) {
				uint32_t d = hz / target;
				if (d >= 1u && d <= 4095u && (best_hz == 0 || hz < best_hz)) {
					best_hz = hz;
					best_sel = lvl;
					best_div = d;
				}
			}
		}
		if (best_hz == 0) {
			/* Fallback: pick lowest preset >= target even if non-exact */
			for (uint32_t lvl = 0; lvl < 8u; lvl++) {
				uint32_t hz = ir_rcg_rate(rd(ir_gcc + IR_SE0_PERF_CFG(lvl)),
				    rd(ir_gcc + IR_SE0_PERF_M(lvl)), rd(ir_gcc + IR_SE0_PERF_N(lvl)));
				if (hz >= target && (best_hz == 0 || hz < best_hz)) {
					uint32_t d = (hz + target / 2u) / target;
					if (d >= 1u && d <= 4095u) {
						best_hz = hz;
						best_sel = lvl;
						best_div = d;
					}
				}
			}
		}
	} else {
		/* Non-DFS: select undivided 19.2 MHz TCXO (src=0, div=1, mode=0). */
		uint32_t cfg = (rd(ir_gcc + IR_SE0_CFG_RCGR) & ~0x371fu) | 1u;
		wr(ir_gcc + IR_SE0_CFG_RCGR, cfg);
		wr(ir_gcc + IR_SE0_CMD_RCGR, rd(ir_gcc + IR_SE0_CMD_RCGR) | 1u);
		for (int i = 0; i < 500 && (rd(ir_gcc + IR_SE0_CMD_RCGR) & 1u); i++) {
			ir_sleep_us(10);
		}
		if (rd(ir_gcc + IR_SE0_CMD_RCGR) & 1u) {
			return false;
		}
		best_hz = IR_XO_HZ;
		best_sel = 0;
		best_div = IR_XO_HZ / target;
	}

	if (best_hz == 0 || best_div == 0) {
		return false;
	}

	wr(ir_gcc + IR_GCC_VOTE, rd(ir_gcc + IR_GCC_VOTE) | IR_VOTE_SE0);
	for (int i = 0; i < 1000; i++) {
		uint32_t halted = (rd(ir_gcc + IR_CBCR_M_AXI) | rd(ir_gcc + IR_CBCR_S_AHB) |
		    rd(ir_gcc + IR_CBCR_CORE) | rd(ir_gcc + IR_CBCR_CORE_2X) |
		    rd(ir_gcc + IR_CBCR_SE0)) & IR_CLOCK_OFF;
		if (halted == 0) {
			*out_hz = best_hz;
			*out_sel = best_sel;
			*out_div = best_div;
			return true;
		}
		ir_sleep_us(10);
	}
	return false;
}

static bool
ir_alloc_buffer(void)
{
	if (ir_buf_va != 0) {
		return true;
	}
	if (kmem_alloc_contig(kernel_map, &ir_buf_va, IR_DMA_BYTES, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		ir_buf_va = 0;
		return false;
	}
	ir_buf_pa = kvtophys(ir_buf_va);
	flush_dcache64((addr64_t)ir_buf_va, IR_DMA_BYTES, FALSE);
	return true;
}

static bool
ir_smmu_attach_stream(void)
{
	if (ir_smmu_attached) {
		return true;
	}
	if (!ir_alloc_buffer()) {
		return false;
	}
	if (ir_l3_va == 0) {
		if (kmem_alloc(kernel_map, &ir_l3_va, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			ir_l3_va = 0;
			return false;
		}
		flush_dcache64((addr64_t)ir_l3_va, PAGE_SIZE, FALSE);
	}

	uint64_t l3_pa = kvtophys(ir_l3_va);
	volatile uint64_t *l3 = (volatile uint64_t *)ml_io_map_wcomb((vm_offset_t)l3_pa, PAGE_SIZE);
	if (!l3) {
		return false;
	}
	for (uint32_t i = 0; i < 512u; i++) {
		l3[i] = 0;
	}
	for (uint32_t off = 0; off < IR_DMA_BYTES; off += 0x1000u) {
		/* Stage-1 4 KB page: AttrIndx 0 (uncached normal), AP 01 (RW), ISH, AF */
		uint32_t idx = (uint32_t)(((IR_IOVA + off) >> 12) & 0x1ffu);
		l3[idx] = (ir_buf_pa + off) | 3ULL | (1ULL << 6) | (3ULL << 8) | (1ULL << 10);
	}
	__asm__ volatile ("dsb sy" ::: "memory");

	uint32_t bank = 0;
	bool shared = false;
	for (unsigned tries = 0; tries < 50 && !(shared = hakios_touch_smmu_share(IR_IOVA, l3_pa, &bank)); tries++) {
		ir_sleep_us(2000);
	}
	if (!shared) {
		return false;
	}

	/* Route Stream 0xa3 (QUP1 SE) to touch's shared Stage-1 context bank. */
	vm_offset_t smmu = ml_io_map(IR_SMMU_PHYS, 0x2000);
	if (!smmu) {
		(void)hakios_touch_smmu_share(IR_IOVA, 0, &bank);
		return false;
	}
	uint32_t groups = rd(smmu + 0x20) & 0xffu;
	uint32_t grp = groups;
	for (uint32_t n = 0; n < groups; n++) {
		uint32_t smr = rd(smmu + 0x800 + 4u * n);
		if ((smr >> 31) && (((smr ^ IR_SMMU_STREAM) & ~(smr >> 16) & 0x7fffu) == 0)) {
			grp = n;
			break;
		}
	}
	if (grp == groups) {
		for (uint32_t n = groups; n-- > 6u;) {
			if (rd(smmu + 0x800 + 4u * n) == 0 && ((rd(smmu + 0xc00 + 4u * n) >> 16) & 3u) == 2u) {
				grp = n;
				break;
			}
		}
	}
	if (grp == groups) {
		(void)hakios_touch_smmu_share(IR_IOVA, 0, &bank);
		return false;
	}

	wr(smmu + 0xc00 + 4u * grp, bank);
	wr(smmu + 0x800 + 4u * grp, (1u << 31) | IR_SMMU_STREAM);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t s2cr = rd(smmu + 0xc00 + 4u * grp);
	if (((s2cr >> 16) & 3u) != 0 || (s2cr & 0xffu) != bank) {
		(void)hakios_touch_smmu_share(IR_IOVA, 0, &bank);
		return false;
	}

	ir_smmu_bank = bank;
	ir_smmu_attached = true;
	hakios_say("hakios-ir: SMMU stream %#x attached to group %u -> shared bank %u (IOVA %#llx -> PA %#llx)\n",
	    IR_SMMU_STREAM, grp, bank, (unsigned long long)IR_IOVA, (unsigned long long)ir_buf_pa);
	return true;
}

/* ---- Probe (strictly read-only on GPIO pins, zero IR emission) ---------------------------------- */

static int
ir_do_probe(struct hakios_ir_probe *out)
{
	memset(out, 0, sizeof(*out));
	if (!ir_map_mmio()) {
		out->step = 2;
		out->last_errno = ENXIO;
		return ENXIO;
	}

	out->gpio83_cfg  = rd(GPIO_CFG(IR_PIN_MOSI));
	out->gpio173_cfg = rd(GPIO_CFG(IR_PIN_LS_EN));
	out->gpio173_io  = rd(GPIO_IO(IR_PIN_LS_EN));

	uint32_t clk_hz = 0, clk_sel = 0, clk_div = 0;
	if (!ir_clocks_on(&clk_hz, &clk_sel, &clk_div)) {
		out->step = 3;
		out->last_errno = ETIMEDOUT;
		return ETIMEDOUT;
	}
	out->clk_hz = clk_hz;
	out->clk_sel = clk_sel;
	out->clk_div = clk_div;

	out->qup_hw_ver = rd(ir_qup + IR_QUP_HW_VER);
	out->fw_rev     = rd(ir_se + SE_FW_REVISION_RO);
	out->if_disable = rd(ir_se + SE_IF_DISABLE_RO);
	out->dma_if_en  = rd(ir_se + SE_DMA_IF_EN_RO);
	out->hw_param_0 = rd(ir_se + SE_HW_PARAM_0);

	if (((out->fw_rev >> 8) & 0xffu) != 1u) {
		out->step = 4; /* not SPI protocol */
		out->last_errno = ENODEV;
		return ENODEV;
	}

	uint32_t major = (out->qup_hw_ver >> 28) & 0xfu;
	uint32_t minor = (out->qup_hw_ver >> 16) & 0xfffu;
	uint32_t depth_mask = (major > 3u || (major == 3u && minor >= 10u)) ? 0xffu : 0x3fu;
	ir_fifo_depth = (out->hw_param_0 >> 16) & depth_mask;

	if ((out->if_disable & 1u) == 0u) {
		out->tx_mode = HAKIOS_IR_TX_FIFO;
		out->step = 1;
	} else {
		/* FIFO disabled by firmware (like K90 SE15): prepare SE DMA + shared SMMU bank. */
		if (ir_smmu_attach_stream()) {
			out->smmu_ok = 1;
			out->smmu_bank = ir_smmu_bank;
			out->tx_mode = HAKIOS_IR_TX_SE_DMA;
			out->step = 1;
		} else {
			out->step = 5; /* SMMU attach failed */
			out->last_errno = ENOTSUP;
			return ENOTSUP;
		}
	}

	ir_last_probe = *out;
	ir_status.tx_mode = out->tx_mode;
	hakios_say("hakios-ir: probe step=%u mode=%u fw=%#x ifdis=%#x dmaid=%#x hw0=%#x clk=%u/%u gpio83=%#x gpio173=%#x/%#x\n",
	    out->step, out->tx_mode, out->fw_rev, out->if_disable, out->dma_if_en, out->hw_param_0,
	    out->clk_hz, out->clk_div, out->gpio83_cfg, out->gpio173_cfg, out->gpio173_io);
	return 0;
}

/* ---- SE cancel/abort & pin safety helpers ------------------------------------------------------- */

static void
ir_se_cancel_abort(bool dma_mode)
{
	ir_status.state = HAKIOS_IR_STATE_CANCELING;
	wr(ir_se + SE_M_CMD_CTRL, (1u << 2)); /* CANCEL */
	for (int i = 0; i < 100 && !(rd(ir_se + SE_M_IRQ_STATUS) & SE_M_CMD_CANCEL); i++) {
		ir_sleep_us(100);
	}
	if (rd(ir_se + SE_STATUS) & 1u) {
		wr(ir_se + SE_M_CMD_CTRL, (1u << 1)); /* ABORT */
		for (int i = 0; i < 100 && !(rd(ir_se + SE_M_IRQ_STATUS) & SE_M_CMD_ABORT); i++) {
			ir_sleep_us(100);
		}
	}
	if (dma_mode) {
		wr(ir_se + SE_DMA_TX_FSM_RST, 1u);
		for (int i = 0; i < 100 && !(rd(ir_se + SE_DMA_TX_IRQ_STAT) & SE_DMA_TX_RST_DONE); i++) {
			ir_sleep_us(100);
		}
		wr(ir_se + SE_DMA_TX_IRQ_CLR, 0xffffffffu);
	}
	wr(ir_se + SE_M_IRQ_CLEAR, 0xffffffffu);
	wr(ir_se + SE_S_IRQ_CLEAR, 0xffffffffu);
}

static void
ir_pins_restore(uint32_t saved_ls_cfg, uint32_t saved_ls_io)
{
	/* Always drop GPIO 83 (MOSI) to sleep input first so IR LED turns off immediately. */
	gpio_configure(IR_PIN_MOSI, 0, PULL_NONE, 2, false);
	/* Restore level shifter pin GPIO 173 to its pre-send state. */
	wr(GPIO_IO(IR_PIN_LS_EN), saved_ls_io & 2u);
	wr(GPIO_CFG(IR_PIN_LS_EN), saved_ls_cfg);
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* ---- Send implementation (FIFO or SE DMA) ------------------------------------------------------- */

static int
ir_do_send(const struct hakios_ir_frame *frame)
{
	if (ir_status.state == HAKIOS_IR_STATE_FAULT) {
		return EIO;
	}
	if (ir_last_probe.step != 1) {
		struct hakios_ir_probe p;
		int pe = ir_do_probe(&p);
		if (pe != 0) {
			return pe;
		}
	}
	if (!ir_alloc_buffer()) {
		return ENOMEM;
	}

	uint32_t *words_buf = (uint32_t *)ir_buf_va;
	struct hakios_ir_wave_info winfo;
	int werr = hakios_ir_expand_waveform(frame->carrier_hz, frame->durations_us, frame->count,
	    words_buf, IR_DMA_BYTES / sizeof(uint32_t), &winfo);
	if (werr != 0) {
		return -werr; /* positive errno for BSD ioctl */
	}

	uint32_t bytes = winfo.words * (uint32_t)sizeof(uint32_t);
	uint32_t saved_ls_cfg = rd(GPIO_CFG(IR_PIN_LS_EN));
	uint32_t saved_ls_io  = rd(GPIO_IO(IR_PIN_LS_EN));
	bool use_dma = (ir_last_probe.tx_mode == HAKIOS_IR_TX_SE_DMA);
	int rc = 0;

	ir_status.state = HAKIOS_IR_STATE_PREPARING;

	/* Verify engine is idle before touching registers. */
	if (rd(ir_se + SE_STATUS) & 1u) {
		ir_status.state = HAKIOS_IR_STATE_OFF;
		return EBUSY;
	}

	/* Configure SE0 SPI: 32-bit MSB-first TX-only, mode 0 (CPOL=0, CPHA=0), 1.92 MHz. */
	wr(ir_se + SE_GSI_EVENT_EN, 0);
	wr(ir_se + SE_M_IRQ_EN, 0);
	wr(ir_se + SE_M_IRQ_CLEAR, 0xffffffffu);
	wr(ir_se + SE_S_IRQ_CLEAR, 0xffffffffu);
	wr(ir_se + SE_DMA_TX_IRQ_EN_CLR, 0xffffffffu);
	wr(ir_se + SE_DMA_TX_IRQ_CLR, 0xffffffffu);

	wr(ir_se + SE_CGC_CTRL, 0x7fu);
	wr(ir_se + SE_OUTPUT_CTRL, 0x7fu);
	wr(ir_se + SE_FORCE_DEFAULT, 1u);
	wr(ir_se + SE_IRQ_EN, 0);

	wr(ir_se + SE_CLK_SEL, ir_last_probe.clk_sel);
	wr(ir_se + SE_SER_M_CLK_CFG, (ir_last_probe.clk_div << 4) | 1u);
	wr(ir_se + SE_SPI_CPHA, 0);
	wr(ir_se + SE_SPI_CPOL, 0);
	wr(ir_se + SE_SPI_LOOPBACK, 0);
	wr(ir_se + SE_SPI_DEMUX_SEL, 0);
	wr(ir_se + SE_SPI_DEMUX_OUT_INV, 0);
	wr(ir_se + SE_SPI_TRANS_CFG, 0);
	wr(ir_se + SE_SPI_DELAY_COUNTERS, 0);
	wr(ir_se + SE_BYTE_GRAN, 2u);            /* 32-bit packing granularity */
	wr(ir_se + SE_SPI_WORD_LEN, 28u);        /* 32 - 4 = 28 -> 32-bit SPI word */
	wr(ir_se + SE_TX_PACKING_CFG0, 0x000bfbfeu);
	wr(ir_se + SE_TX_PACKING_CFG1, 0x0003fdfeu);
	wr(ir_se + SE_DMA_MODE_EN, use_dma ? 1u : 0u);
	wr(ir_se + SE_SPI_TX_TRANS_LEN, winfo.words);

	/* Enable level shifter (GPIO 173 HIGH with EGPIO_ENABLE) then route MOSI (GPIO 83). */
	gpio_output(IR_PIN_LS_EN, true, PULL_NONE, 2);
	gpio_configure(IR_PIN_MOSI, IR_PIN_MOSI_FUNC, PULL_NONE, 6, false);
	__asm__ volatile ("dsb sy" ::: "memory");

	uint64_t t0 = ir_now_us();
	uint64_t expected_us = ((uint64_t)bytes * 8ULL * 1000000ULL) / HAKIOS_IR_SPI_HZ;
	uint64_t deadline = t0 + expected_us + 150000ULL; /* +150 ms margin */
	uint32_t irq_stat = 0;

	ir_status.state = HAKIOS_IR_STATE_SENDING;

	if (use_dma) {
		flush_dcache64((addr64_t)ir_buf_va, (unsigned)((bytes + 63u) & ~63u), FALSE);
		__asm__ volatile ("dsb sy" ::: "memory");

		wr(ir_se + SE_M_CMD0, SE_SPI_TX_ONLY);
		wr(ir_se + SE_DMA_TX_IRQ_EN_SET, SE_DMA_TX_DONE | SE_DMA_TX_EOT | SE_DMA_TX_AHB_ERR);
		wr(ir_se + SE_DMA_TX_PTR_L, (uint32_t)(IR_IOVA & 0xffffffffULL));
		wr(ir_se + SE_DMA_TX_PTR_H, (uint32_t)(IR_IOVA >> 32));
		wr(ir_se + SE_DMA_TX_ATTR, SE_DMA_EOT_BUF);
		wr(ir_se + SE_DMA_TX_LEN, bytes);

		/* Sleep for most of the expected transmission, then poll for DMA + M_CMD done. */
		if (expected_us > 2000ULL) {
			ir_sleep_us((uint32_t)(expected_us - 1000ULL));
		}
		bool done = false;
		while (ir_now_us() < deadline) {
			uint32_t dstat = rd(ir_se + SE_DMA_TX_IRQ_STAT);
			uint32_t mstat = rd(ir_se + SE_M_IRQ_STATUS);
			irq_stat = (dstat << 16) | (mstat & 0xffffu);
			if ((dstat & SE_DMA_TX_AHB_ERR) || (mstat & SE_M_ERRORS)) {
				rc = EIO;
				break;
			}
			if ((dstat & SE_DMA_TX_DONE) && (mstat & SE_M_CMD_DONE)) {
				done = true;
				break;
			}
			ir_sleep_us(200);
		}
		if (rc == 0 && !done) {
			rc = ETIMEDOUT;
		}
		wr(ir_se + SE_DMA_TX_IRQ_CLR, 0xffffffffu);
	} else {
		uint32_t depth = ir_fifo_depth >= 4u ? ir_fifo_depth : 16u;
		uint32_t idx = 0;

		wr(ir_se + SE_M_CMD0, SE_SPI_TX_ONLY);
		while (idx < winfo.words) {
			uint32_t mstat = rd(ir_se + SE_M_IRQ_STATUS);
			if (mstat & SE_M_ERRORS) {
				irq_stat = mstat;
				rc = EIO;
				break;
			}
			uint32_t used = rd(ir_se + SE_TX_FIFO_STATUS) & 0x0fffffffu;
			if (used < depth) {
				uint32_t avail = depth - used;
				while (avail-- > 0 && idx < winfo.words) {
					wr(ir_se + SE_TX_FIFO, words_buf[idx++]);
				}
			} else if (ir_now_us() >= deadline) {
				irq_stat = mstat;
				rc = ETIMEDOUT;
				break;
			}
		}
		if (rc == 0) {
			bool done = false;
			while (ir_now_us() < deadline) {
				uint32_t mstat = rd(ir_se + SE_M_IRQ_STATUS);
				irq_stat = mstat;
				if (mstat & SE_M_ERRORS) {
					rc = EIO;
					break;
				}
				if (mstat & SE_M_CMD_DONE) {
					done = true;
					break;
				}
				ir_sleep_us(100);
			}
			if (rc == 0 && !done) {
				rc = ETIMEDOUT;
			}
		}
	}

	uint64_t elapsed = ir_now_us() - t0;

	/* Always ensure MOSI is turned off and pins restored BEFORE handling errors. */
	ir_pins_restore(saved_ls_cfg, saved_ls_io);

	if (rc != 0 || (rd(ir_se + SE_STATUS) & 1u)) {
		ir_se_cancel_abort(use_dma);
		if (rd(ir_se + SE_STATUS) & 1u) {
			ir_status.state = HAKIOS_IR_STATE_FAULT;
		} else {
			ir_status.state = HAKIOS_IR_STATE_OFF;
		}
		ir_status.errors++;
	} else {
		wr(ir_se + SE_M_IRQ_CLEAR, 0xffffffffu);
		ir_status.state = HAKIOS_IR_STATE_OFF;
		ir_status.frames_sent++;
	}

	ir_status.last_carrier_hz = frame->carrier_hz;
	ir_status.last_samples = winfo.samples;
	ir_status.last_words = winfo.words;
	ir_status.last_tx_us = (uint32_t)elapsed;
	ir_status.last_irq_stat = irq_stat;
	ir_status.last_errno = rc;
	hakios_say("hakios-ir: tx %s mode=%u carrier=%u dur=%u us words=%u irq=%#x g83=%#x g173=%#x/%#x\n",
	    rc == 0 ? "ok" : "err", ir_status.tx_mode, frame->carrier_hz, (uint32_t)elapsed,
	    winfo.words, irq_stat, rd(GPIO_CFG(IR_PIN_MOSI)),
	    rd(GPIO_CFG(IR_PIN_LS_EN)), rd(GPIO_IO(IR_PIN_LS_EN)));
	return rc;
}

/* ---- Character device interface (/dev/hakios-ir) ------------------------------------------------ */

static int
ir_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
ir_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
ir_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flags, __unused struct proc *p)
{
	int rc = 0;

	lck_mtx_lock(&ir_lock);
	switch (cmd) {
	case HAKIOS_IR_IOC_PROBE:
		rc = ir_do_probe((struct hakios_ir_probe *)data);
		break;
	case HAKIOS_IR_IOC_SEND:
		rc = ir_do_send((const struct hakios_ir_frame *)data);
		break;
	case HAKIOS_IR_IOC_GET_STATUS:
		memcpy(data, &ir_status, sizeof(ir_status));
		rc = 0;
		break;
	default:
		rc = ENOTTY;
		break;
	}
	lck_mtx_unlock(&ir_lock);
	return rc;
}

static const struct cdevsw ir_cdevsw = {
	.d_open     = ir_open,
	.d_close    = ir_close,
	.d_read     = eno_rdwrt,
	.d_write    = eno_rdwrt,
	.d_ioctl    = ir_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_select   = eno_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_type     = 0,
};

void
hakios_ir_init(void)
{
	int32_t ir_arg = 1;

	/* Only on SM8850 popsicle (identified by its board features). */
	if (!hakios_board_has(HAKIOS_HAS_TOUCH_S3910) || !hakios_board_has(HAKIOS_HAS_MODEM_SM8850)) {
		return;
	}
	if (PE_parse_boot_argn("ir", &ir_arg, sizeof(ir_arg)) && ir_arg == 0) {
		hakios_say("hakios-ir: disabled by boot-arg ir=0\n");
		return;
	}

	int major = cdevsw_add(-1, &ir_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-ir") == NULL) {
		hakios_say("hakios-ir: failed to create /dev/hakios-ir\n");
		return;
	}
	hakios_say("hakios-ir: registered /dev/hakios-ir (lazy QUP1 SE0 @ 0xa80000, GPIO83/173)\n");
}
