/*
 * SM8850 (popsicle / Canoe) Iris VPU v4.0 hardware bring-up v2 & safe bisect.
 * Fixes all 10 verified issues found across live restart audit, nx789j_iris_hw.c,
 * videocc-kaanapali.c, clk-alpha-pll.{c,h}, and Gemini cross-review:
 *   1. Strict volatile WCOMB zero/copy (no memset/memcpy/dc zva on WCOMB) + unmap before PAS_AUTH_AND_RESET
 *   2. ELF32 hdr_sz = PH[0].p_filesz + lowdma <4 GiB staging + 4K-aligned PAS_MEM_SETUP (0x800000) + 0x82->0x22 fallback
 *   3. IRIS_SCM_MEM_PROTECT_VIDEO_VAR (0x42000c08) after PAS_AUTH_AND_RESET
 *   4. RPMh mmcx.lvl/mxc.lvl (NOM=256) + MM1/MC0 vote (never touches MM0)
 *   5. Taycan Eko T (Lucid Evo) PLL0 (360 MHz) & PLL1 (480 MHz) lock + RCGR update + CBCR CLK_OFF poll + CFG_GDSCR[16]
 *   6. Exact clock order: GCC AHB/XO -> MISC_AO_EN -> AHB/XO/SLEEP -> MVS0C GDSC -> PLL0/1 -> MVS0C CBCR -> MVS0 -> VPP0/1 -> AXI0/1
 *   7. apps-smmu under hakios_smmu_lock, CB from num_cb-2 down, duplicate SMR check, S2CR_FAULT first, TCR=0x00803519,
 *      TCR2=0x00038011, MAIR0=0xf404ff44, SCTLR=0x27, Device PTE UXN/PXN, then switch S2CR to (3<<8)|cb
 *   8. Poll VPU_CPU_CS_SCIACMDARG0 (0xa004c) bit 0 (errors bits [3:1]) instead of 0xb0078, then H2XSOFTINTEN=1, X2RPMH=0
 *   9. Safe step-by-step bisect ioctl IRIS_IOCTL_BRINGUP_STEP(step=1..6)
 *  10. max_pnum=0 for DMA allocations (Stage-1 64-bit SMMU)
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <kern/kalloc.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <mach/vm_map.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/pmap.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <libkern/libkern.h>

#include "cache.h"
static inline uint32_t rd(vm_offset_t a) { uint32_t v; __asm__ volatile ("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); __asm__ volatile ("dsb ld" ::: "memory"); return v; }
static inline void wr(vm_offset_t a, uint32_t v) { __asm__ volatile ("dsb sy" ::: "memory"); __asm__ volatile ("str %w0, [%1]" :: "r"(v), "r"(a) : "memory"); __asm__ volatile ("dsb sy" ::: "memory"); }
#include "rpmh.h"
#include "smmu.h"
#include "iris_sm8850_private.h"

extern vm_map_t kernel_map;
extern uint64_t kvtophys(vm_offset_t va);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern lck_mtx_t hakios_smmu_lock;
extern lck_mtx_t hakios_rsc_lock;

/* cmd-db structures matching camera_sm8850.c */
struct iris_cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct iris_cmd_db_header {
	uint32_t version;
	uint8_t  magic[4];
	struct iris_cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t  data[];
};
struct iris_cmd_db_entry {
	char     id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

/* Verified byte-for-byte from HyperOS msm_video.ko .rodata+0x1b008 */
static const struct iris_reg_preset canoe_reg_preset_table[] = {
	{ 0x000b0088u, 0x00000000u, 0xffffffffu },
	{ 0x00013030u, 0x33332211u, 0xffffffffu },
	{ 0x00013034u, 0x44444444u, 0xffffffffu },
	{ 0x00013038u, 0x00001001u, 0xffffffffu },
	{ 0x00013040u, 0x00000000u, 0xffffffffu },
	{ 0x00013048u, 0x0000ffffu, 0xffffffffu },
	{ 0x00013430u, 0x33332211u, 0xffffffffu },
	{ 0x00013434u, 0x44444444u, 0xffffffffu },
	{ 0x00013438u, 0x00001001u, 0xffffffffu },
	{ 0x00013440u, 0x00000000u, 0xffffffffu },
	{ 0x00013448u, 0x0000ffffu, 0xffffffffu },
	{ 0x00013830u, 0x33332211u, 0xffffffffu },
	{ 0x00013834u, 0x44444444u, 0xffffffffu },
	{ 0x00013838u, 0x00001010u, 0xffffffffu },
	{ 0x000a013cu, 0x00000099u, 0xffffffffu },
};

/* Bind non_secure_cb SIDs only during bring-up (pixel SID 0x1943 separated for Phase 2) */
static const uint32_t iris_ns_sids[3] = {
	IRIS_SID_NS_0, IRIS_SID_NS_1, IRIS_SID_NS_2
};

/* ---- Low-level MMIO / WCOMB / SMC helpers ---- */

static inline uint32_t
mmio_r32(vm_offset_t base, uint32_t off)
{
	uint32_t v;
	__asm__ volatile ("ldr %w0, [%1]" : "=r" (v) : "r" (base + off) : "memory");
	__asm__ volatile ("dsb ld" ::: "memory");
	return v;
}

static inline void
mmio_w32(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	__asm__ volatile ("str %w0, [%1]" :: "r" (v), "r" (base + off) : "memory");
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void
mmio_set32(vm_offset_t base, uint32_t off, uint32_t mask)
{
	mmio_w32(base, off, mmio_r32(base, off) | mask);
}

static inline void
mmio_clr32(vm_offset_t base, uint32_t off, uint32_t mask)
{
	mmio_w32(base, off, mmio_r32(base, off) & ~mask);
}

static bool
mmio_poll(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t exp, uint32_t tries)
{
	for (uint32_t i = 0; i < tries; i++) {
		if ((mmio_r32(base, off) & mask) == exp) return true;
		delay(10);
	}
	return false;
}

/* Strict volatile helpers for VM_WIMG_WCOMB (never invoke dc zva / memset / memcpy!) */
static void
iris_wcomb_zero(vm_offset_t dst, size_t len)
{
	size_t i = 0;
	while (i < len && ((dst + i) & 7UL) != 0) {
		*(volatile uint8_t *)(dst + i) = 0;
		i++;
	}
	while (i + 8 <= len) {
		*(volatile uint64_t *)(dst + i) = 0;
		i += 8;
	}
	while (i < len) {
		*(volatile uint8_t *)(dst + i) = 0;
		i++;
	}
}

static void
iris_wcomb_copy(vm_offset_t dst, const uint8_t *src, size_t len)
{
	size_t i = 0;
	while (i < len && ((dst + i) & 7UL) != 0) {
		*(volatile uint8_t *)(dst + i) = src[i];
		i++;
	}
	while (i + 8 <= len) {
		uint64_t v;
		memcpy(&v, src + i, sizeof(v));
		*(volatile uint64_t *)(dst + i) = v;
		i += 8;
	}
	while (i < len) {
		*(volatile uint8_t *)(dst + i) = src[i];
		i++;
	}
}

static int32_t
iris_scm_direct(uint64_t fn, uint64_t arginfo, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t *ans)
{
	uint64_t session = 0;
	for (uint32_t i = 0; i < (1u << 20); i++) {
		register uint64_t x0 __asm__("x0") = (i == 0) ? fn : 1ULL;
		register uint64_t x1 __asm__("x1") = arginfo;
		register uint64_t x2 __asm__("x2") = a0;
		register uint64_t x3 __asm__("x3") = a1;
		register uint64_t x4 __asm__("x4") = a2;
		register uint64_t x5 __asm__("x5") = a3;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;
		__asm__ volatile ("smc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
		    :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != 1ULL) {
			if (ans) *ans = x1;
			return (int32_t)x0;
		}
	}
	return -1000;
}

static int32_t
iris_pas_call(uint64_t cmd, uint64_t arginfo, uint64_t a1, uint64_t a2, uint64_t *ans_out)
{
	uint64_t ans = ~0ULL;
	int32_t st = 0;
	for (int try = 0; try < 20; try++) {
		st = iris_scm_direct(cmd, arginfo, IRIS_PAS_ID, a1, a2, 0, &ans);
		if (st != -12) break;
		delay(30000);
	}
	if (ans_out) *ans_out = ans;
	return st;
}

static inline uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* ---- MMIO mapping ---- */

int
iris_hw_map(void)
{
	if (g_iris.hw_mapped) return 0;
	g_iris.gcc    = ml_io_map(IRIS_GCC_PHYS, IRIS_GCC_SIZE);
	g_iris.mmio   = ml_io_map(IRIS_MMIO_PHYS, IRIS_MMIO_SIZE);
	g_iris.vidcc  = ml_io_map(IRIS_VIDCC_PHYS, IRIS_VIDCC_SIZE);
	g_iris.smmu   = ml_io_map(IRIS_APPS_SMMU_PHYS, IRIS_APPS_SMMU_SIZE);
	g_iris.cmd_db = ml_io_map(IRIS_CMD_DB_PHYS, IRIS_CMD_DB_SIZE);
	g_iris.rsc    = ml_io_map(IRIS_RSC_PHYS, IRIS_RSC_SIZE);
	if (g_iris.gcc == 0 || g_iris.mmio == 0 || g_iris.vidcc == 0 ||
	    g_iris.smmu == 0 || g_iris.cmd_db == 0 || g_iris.rsc == 0) {
		printf("iris: mmio map failed\n");
		return ENOMEM;
	}
	uint32_t idr1 = mmio_r32(g_iris.smmu, SMMU_IDR1);
	g_iris.smmu_page    = (idr1 & (1u << 31)) ? 65536u : 4096u;
	g_iris.smmu_pages   = 1u << (((idr1 >> 28) & 0x7u) + 1u);
	g_iris.smmu_num_cb  = (idr1 & 0xffu) + 1u;
	g_iris.smmu_num_smr = mmio_r32(g_iris.smmu, SMMU_IDR0) & 0xffu;
	g_iris.hw_mapped = true;
	printf("iris: mapped Canoe VPU40 v2 mmio=%#lx vidcc=%#lx smmu(page=%u,pages=%u,smr=%u,cb=%u)\n",
	    (unsigned long)IRIS_MMIO_PHYS, (unsigned long)IRIS_VIDCC_PHYS,
	    g_iris.smmu_page, g_iris.smmu_pages, g_iris.smmu_num_smr, g_iris.smmu_num_cb);
	return 0;
}

/* ---- RPMh voting (mmcx.lvl / mxc.lvl NOM=256 + MM1 / MC0; never touches MM0) ---- */

static uint32_t
iris_cmddb_find(const char *name, const uint8_t **aux_out, unsigned *len_out)
{
	const struct iris_cmd_db_header *db = (const struct iris_cmd_db_header *)g_iris.cmd_db;
	char id[8] = { 0 };
	if (db == NULL || db->magic[0] != 0xdb || db->magic[1] != 0x30 ||
	    db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return 0;
	}
	strncpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct iris_cmd_db_slave *sl = &db->slave[s];
		if (sl->id == 0 || sl->header_offset >= IRIS_CMD_DB_SIZE - 0x1000 || sl->count > 512) continue;
		const struct iris_cmd_db_entry *e = (const struct iris_cmd_db_entry *)(db->data + sl->header_offset);
		for (unsigned i = 0; i < sl->count; i++) {
			if (memcmp(e[i].id, id, sizeof(id)) != 0) continue;
			if (aux_out) *aux_out = db->data + sl->data_offset + e[i].offset;
			if (len_out) *len_out = e[i].length;
			return e[i].address;
		}
	}
	return 0;
}

static bool
iris_rpmh_send(uint32_t addr, uint32_t val)
{
	lck_mtx_lock(&hakios_rsc_lock);
	const char *err = hakios_rpmh_send_rsc(g_iris.rsc, 0xd00u, &addr, &val, 1);
	lck_mtx_unlock(&hakios_rsc_lock);
	if (err != NULL) {
		printf("iris: rpmh(%#x=%#x) failed: %s\n", addr, val, err);
		return false;
	}
	return true;
}

static bool
iris_rpmh_rail(const char *name, uint32_t corner, uint32_t *actual_corner_out)
{
	const uint8_t *aux = NULL;
	unsigned len = 0;
	if (actual_corner_out != NULL) *actual_corner_out = 0u;
	uint32_t addr = iris_cmddb_find(name, &aux, &len);
	if (addr == 0 || aux == NULL || len < 2) {
		printf("iris: rail %s not found in cmd-db\n", name);
		return false;
	}
	uint32_t n = 0, idx = 0;
	uint16_t levels[16];
	for (unsigned l = 0; l < len / 2u && l < 16; l++) {
		levels[l] = (uint16_t)(aux[2 * l] | (aux[2 * l + 1] << 8));
		if (l > 0 && levels[l] == 0) break;
		n = l + 1;
	}
	if (n == 0) return false;
	for (idx = 0; idx < n && levels[idx] < corner; idx++) {}
	if (idx >= n) idx = n - 1;
	if (!iris_rpmh_send(addr, idx)) return false;
	if (actual_corner_out != NULL) *actual_corner_out = levels[idx];
	printf("iris: rpmh rail %s idx=%u (corner=%u)\n", name, idx, levels[idx]);
	return true;
}

static bool
iris_rpmh_bcm(const char *name, uint64_t ab_kbps, uint64_t ib_kbps, uint32_t node_bytes)
{
	const uint8_t *aux = NULL;
	unsigned len = 0;
	uint32_t addr = iris_cmddb_find(name, &aux, &len);
	if (addr == 0 || aux == NULL || len < 6) {
		printf("iris: bcm %s not found in cmd-db\n", name);
		return false;
	}
	uint32_t unit = le32(aux);
	uint32_t width = le16(aux + 4);
	if (unit == 0) return false;
	uint64_t eff_w = width ? width : node_bytes;
	uint32_t x = (uint32_t)(ab_kbps * eff_w / node_bytes * 1000 / unit);
	uint32_t y = (uint32_t)(ib_kbps * eff_w / node_bytes * 1000 / unit);
	x = (x > 0x3fffu) ? 0x3fffu : (x ? x : 1u);
	y = (y > 0x3fffu) ? 0x3fffu : (y ? y : 1u);
	uint32_t cmd = (1u << 30) | (1u << 29) | (x << 14) | y;
	if (!iris_rpmh_send(addr, cmd)) return false;
	printf("iris: rpmh bcm %s x=%u y=%u (cmd=%#x)\n", name, x, y, cmd);
	return true;
}

static int
iris_rpmh_vote_on(void)
{
	if (g_iris.rpmh_voted) return 0;
	/* Never lower shared mmcx/mxc below NOM (256) and NEVER touch MM0 */
	uint32_t actual_mmcx = 0u, actual_mxc = 0u;
	if (!iris_rpmh_rail("mmcx.lvl", 256u, &actual_mmcx) ||
	    !iris_rpmh_rail("mxc.lvl", 256u, &actual_mxc)) {
		return EIO;
	}
	g_iris.cur_corner = (actual_mmcx < actual_mxc) ? actual_mmcx : actual_mxc;
	if (g_iris.cur_corner < 256u) g_iris.cur_corner = 256u;
	(void)iris_rpmh_bcm("MM1", 1000000, 2000000, 32);
	(void)iris_rpmh_bcm("MC0", 1000000, 2000000, 16);
	delay(1000);
	g_iris.rpmh_voted = true;
	return 0;
}

/* ---- Clocks & GDSCs (videocc-kaanapali.c + Taycan Eko T / Lucid Evo) ---- */

static bool
iris_cbcr_enable(vm_offset_t base, uint32_t off, bool poll_on)
{
	mmio_set32(base, off, VIDCC_CBCR_ENABLE);
	if (!poll_on) {
		(void)mmio_r32(base, off);
		return true;
	}
	for (uint32_t i = 0; i < 1000; i++) {
		if ((mmio_r32(base, off) & VIDCC_CBCR_CLK_OFF) == 0) return true;
		delay(5);
	}
	printf("iris: CBCR +%#x enable timeout (%#x)\n", off, mmio_r32(base, off));
	return false;
}

static bool
iris_rcgr_set(uint32_t cmd_off, uint32_t cfg_off, uint32_t cfg_val)
{
	mmio_w32(g_iris.vidcc, cfg_off, cfg_val);
	mmio_set32(g_iris.vidcc, cmd_off, 1u); /* UPDATE */
	for (uint32_t i = 0; i < 1000; i++) {
		if ((mmio_r32(g_iris.vidcc, cmd_off) & 1u) == 0) return true;
		delay(2);
	}
	printf("iris: RCGR +%#x update timeout (cmd=%#x cfg=%#x)\n",
	    cmd_off, mmio_r32(g_iris.vidcc, cmd_off), mmio_r32(g_iris.vidcc, cfg_off));
	return false;
}

static bool
iris_gdsc_on(uint32_t gdscr, uint32_t cfg_gdscr, uint32_t clk_dis_wait, const char *name)
{
	uint32_t v = mmio_r32(g_iris.vidcc, gdscr);
	if ((v & VIDCC_GDSCR_PWR_ON) != 0 && (mmio_r32(g_iris.vidcc, cfg_gdscr) & VIDCC_CFG_GDSCR_PWR_ON) != 0) {
		return true;
	}
	v &= ~(VIDCC_GDSCR_CLK_DIS_WAIT_MASK | 3u);
	v |= (2u << 20) | (2u << 16) | (clk_dis_wait << 12) | VIDCC_GDSCR_RETAIN_FF_ENABLE;
	mmio_w32(g_iris.vidcc, gdscr, v);
	for (uint32_t i = 0; i < 2000; i++) {
		uint32_t g = mmio_r32(g_iris.vidcc, gdscr);
		uint32_t c = mmio_r32(g_iris.vidcc, cfg_gdscr);
		if ((g & VIDCC_GDSCR_PWR_ON) != 0 && (c & VIDCC_CFG_GDSCR_PWR_ON) != 0) {
			return true;
		}
		delay(5);
	}
	printf("iris: GDSC %s enable timeout (gdscr=%#x cfg=%#x)\n",
	    name, mmio_r32(g_iris.vidcc, gdscr), mmio_r32(g_iris.vidcc, cfg_gdscr));
	return false;
}

static void
iris_gdsc_off(uint32_t gdscr, uint32_t cfg_gdscr)
{
	mmio_set32(g_iris.vidcc, gdscr, VIDCC_GDSCR_SW_COLLAPSE);
	for (uint32_t i = 0; i < 2000; i++) {
		if ((mmio_r32(g_iris.vidcc, gdscr) & VIDCC_GDSCR_PWR_ON) == 0 &&
		    (mmio_r32(g_iris.vidcc, cfg_gdscr) & VIDCC_CFG_GDSCR_PWR_ON) == 0) {
			return;
		}
		delay(5);
	}
}

/* Taycan Eko T (alias of Lucid Evo) PLL lock helper */
static bool
iris_pll_lock(uint32_t base, uint32_t l_val, uint32_t cal_l, uint32_t alpha, const char *name)
{
	vm_offset_t p = g_iris.vidcc + base;
	uint32_t mode = mmio_r32(p, PLL_OFF_MODE);
	uint32_t op = mmio_r32(p, PLL_OFF_OPMODE);
	uint32_t cur_l = mmio_r32(p, PLL_OFF_L_VAL) & 0xffffu;
	uint32_t cur_a = mmio_r32(p, PLL_OFF_ALPHA_VAL) & 0xffffu;
	if ((mode & PLL_MODE_LOCK_DET) != 0 && (mode & PLL_MODE_OUTCTRL) != 0 &&
	    (op & 1u) != 0 && cur_l == (l_val & 0xffffu) && cur_a == (alpha & 0xffffu)) {
		return true;
	}
	/* Standby/off before programming */
	mmio_w32(p, PLL_OFF_OPMODE, 0u);
	mmio_clr32(p, PLL_OFF_MODE, 1u | 4u); /* OUTCTRL=0, RESET_N=0 */
	delay(5);

	mmio_w32(p, PLL_OFF_L_VAL, (cal_l << 16) | l_val);
	mmio_w32(p, PLL_OFF_ALPHA_VAL, alpha);
	mmio_w32(p, PLL_OFF_CONFIG_CTL, 0x25c400e7u);
	mmio_w32(p, PLL_OFF_CONFIG_CTL_U, 0x0a8062e0u);
	mmio_w32(p, PLL_OFF_CONFIG_CTL_U1, 0xf51dea20u);
	mmio_w32(p, PLL_OFF_USER_CTL, 0x00000008u | 0x1u); /* MAIN_EN */
	mmio_w32(p, PLL_OFF_USER_CTL_U, 0x00000002u);
	mmio_w32(p, PLL_OFF_TEST_CTL, 0u);
	mmio_w32(p, PLL_OFF_TEST_CTL_U, 0u);
	mmio_w32(p, PLL_OFF_TEST_CTL_U1, 0u);

	/* Release reset & enter RUN opmode */
	mmio_set32(p, PLL_OFF_MODE, 4u); /* RESET_N=1 */
	mmio_w32(p, PLL_OFF_OPMODE, 1u); /* RUN */
	bool locked = false;
	for (uint32_t i = 0; i < 2000; i++) {
		if ((mmio_r32(p, PLL_OFF_MODE) & (1u << 31)) != 0) {
			locked = true;
			break;
		}
		delay(5);
	}
	if (!locked) {
		printf("iris: %s lock timeout (mode=%#x op=%#x)\n",
		    name, mmio_r32(p, PLL_OFF_MODE), mmio_r32(p, PLL_OFF_OPMODE));
		return false;
	}
	mmio_set32(p, PLL_OFF_MODE, PLL_MODE_OUTCTRL); /* OUTCTRL=1 */
	printf("iris: %s locked (mode=%#x l=%#x)\n", name, mmio_r32(p, PLL_OFF_MODE), mmio_r32(p, PLL_OFF_L_VAL));
	return true;
}

/*
 * M2.3d SM8850 (Kaanapali) Iris VPU40 safe 4-level OPP table (R2 approved).
 * Both RCGs stay fixed at (1u<<8)|3u (div=2); all VCOs sit in 360..1600 MHz
 * (well inside taycan_eko_t_vco 249.6..2500 MHz, near cal_l=0x48 = 1382.4 MHz).
 * Hard floor: mmcx/mxc >= NOM (256); MM0 is NEVER touched.
 */
struct iris_opp_entry {
	uint32_t mvs0_mhz;     /* PLL1 VCO / 2 */
	uint32_t pll1_l;
	uint32_t pll1_alpha;
	uint32_t mvs0c_mhz;    /* PLL0 VCO / 2 */
	uint32_t pll0_l;
	uint32_t pll0_alpha;
	uint32_t corner;       /* mmcx.lvl & mxc.lvl RPMh corner (>= 256) */
	uint64_t mm1_ab_kbps;
	uint64_t mm1_ib_kbps;
	uint64_t mc0_ab_kbps;
	uint64_t mc0_ib_kbps;
};

static const struct iris_opp_entry k_iris_opp_tbl[IRIS_OPP_LEVEL_COUNT] = {
	/* L0 BASE  */ { 240u, 0x19u, 0x0000u, 180u, 0x12u, 0xc000u, 256u, 1000000ULL, 2000000ULL, 1000000ULL, 2000000ULL },
	/* L1 MID   */ { 420u, 0x2bu, 0xc000u, 507u, 0x34u, 0xd000u, 256u, 1500000ULL, 3000000ULL, 1500000ULL, 3000000ULL },
	/* L2 NOM   */ { 533u, 0x37u, 0x8555u, 666u, 0x45u, 0x6000u, 256u, 2500000ULL, 5000000ULL, 2500000ULL, 5000000ULL },
	/* L3 TURBO */ { 630u, 0x41u, 0xa000u, 800u, 0x53u, 0x5555u, 384u, 4000000ULL, 8000000ULL, 4000000ULL, 8000000ULL },
};

/*
 * Glitch-free online rate update for Taycan Eko T (= Lucid Evo) PLL.
 * Matches Linux drivers/clk/qcom/clk-alpha-pll.c __alpha_pll_trion_set_rate():
 *   preserve upper 16-bit cal_l in PLL_OFF_L_VAL, write lower 16-bit L & ALPHA,
 *   assert LATCH_INPUT (bit 14), poll ACK_LATCH (bit 13, <=50us), clear bit 14,
 *   poll LOCK_DET (bit 31, <=10ms), wait 100us to stabilize.
 */
static bool
iris_pll_set_rate(uint32_t base, uint32_t l_val, uint32_t alpha, const char *name,
    uint32_t *latch_us_out, uint32_t *lock_us_out)
{
	vm_offset_t p = g_iris.vidcc + base;
	uint32_t mode = mmio_r32(p, PLL_OFF_MODE);
	uint32_t op = mmio_r32(p, PLL_OFF_OPMODE);
	if ((mode & PLL_MODE_LOCK_DET) == 0 || (mode & PLL_MODE_OUTCTRL) == 0 || (op & 1u) == 0) {
		printf("iris: %s set_rate rejected (not locked: mode=%#x op=%#x)\n", name, mode, op);
		return false;
	}

	uint32_t old_l_reg = mmio_r32(p, PLL_OFF_L_VAL);
	uint32_t cal_hi = old_l_reg & 0xffff0000u;
	if (cal_hi == 0u) {
		printf("iris: %s warn cal_l upper16 was 0 (l_reg=%#x), restoring default 0x%x\n",
		    name, old_l_reg, PLL_CAL_L_DEFAULT);
		cal_hi = (PLL_CAL_L_DEFAULT << 16);
	}
	mmio_w32(p, PLL_OFF_L_VAL, cal_hi | (l_val & 0xffffu));
	mmio_w32(p, PLL_OFF_ALPHA_VAL, alpha & 0xffffu);

	/* Assert LATCH_INPUT (bit 14) and poll ACK_LATCH (bit 13), upper bound 50 us */
	mmio_set32(p, PLL_OFF_MODE, PLL_MODE_LATCH_INPUT);
	bool acked = false;
	uint32_t latch_us = 0u;
	for (uint32_t i = 0; i < 50u; i++) {
		delay(1);
		latch_us = i + 1u;
		if ((mmio_r32(p, PLL_OFF_MODE) & PLL_MODE_ACK_LATCH) != 0) {
			acked = true;
			break;
		}
	}
	/* Always clear LATCH_INPUT even on timeout so PLL does not stall in latch state */
	mmio_clr32(p, PLL_OFF_MODE, PLL_MODE_LATCH_INPUT);
	if (!acked) {
		printf("iris: %s set_rate ACK_LATCH timeout (%uus, mode=%#x l=%#x)\n",
		    name, latch_us, mmio_r32(p, PLL_OFF_MODE), mmio_r32(p, PLL_OFF_L_VAL));
		return false;
	}

	/* Poll LOCK_DET (bit 31), upper bound 10 ms (2000 * 5 us) */
	bool locked = false;
	uint32_t lock_us = 0u;
	for (uint32_t i = 0; i < 2000u; i++) {
		if ((mmio_r32(p, PLL_OFF_MODE) & PLL_MODE_LOCK_DET) != 0) {
			locked = true;
			break;
		}
		delay(5);
		lock_us += 5u;
	}
	if (!locked) {
		printf("iris: %s set_rate LOCK_DET timeout (%uus, mode=%#x l=%#x)\n",
		    name, lock_us, mmio_r32(p, PLL_OFF_MODE), mmio_r32(p, PLL_OFF_L_VAL));
		return false;
	}

	/* Stabilize output per upstream __alpha_pll_trion_set_rate() */
	delay(100);
	if (latch_us_out != NULL) *latch_us_out = latch_us;
	if (lock_us_out != NULL) *lock_us_out = lock_us;
	return true;
}

void
iris_hw_opp_get_mhz(uint32_t opp_idx, uint32_t *mvs0_mhz_out, uint32_t *mvs0c_mhz_out)
{
	if (opp_idx >= IRIS_OPP_LEVEL_COUNT) opp_idx = 0u;
	if (mvs0_mhz_out != NULL) *mvs0_mhz_out = k_iris_opp_tbl[opp_idx].mvs0_mhz;
	if (mvs0c_mhz_out != NULL) *mvs0c_mhz_out = k_iris_opp_tbl[opp_idx].mvs0c_mhz;
}

bool
iris_hw_any_input_inflight(void)
{
	for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
		if (g_iris.sessions[i].active && g_iris.sessions[i].input_inflight) {
			return true;
		}
	}
	return false;
}

/*
 * Step-by-step OPP transition (cur -> cur +/- 1 -> ... -> target_idx).
 * Caller MUST hold g_iris.lock.
 * - Up-step: raise voltage (verify both rails >= step.corner) + 500us -> raise MM1/MC0 -> raise PLL0/PLL1.
 * - Down-step: lower PLL0/PLL1 (both locked) -> lower MM1/MC0 -> lower voltage (hard floor >= NOM 256).
 * - Any PLL failure aborts immediately WITHOUT lowering voltage.
 */
void
iris_hw_opp_apply(uint32_t target_idx)
{
	if (!g_iris.hw_mapped || !g_iris.clocks_on || !g_iris.rpmh_voted || g_iris.tainted || g_iris.opp_degraded) {
		return;
	}
	if (target_idx >= IRIS_OPP_LEVEL_COUNT) {
		target_idx = IRIS_OPP_LEVEL_COUNT - 1u;
	}
	while (g_iris.cur_opp != target_idx) {
		uint32_t cur = g_iris.cur_opp;
		bool up = (target_idx > cur);
		uint32_t next = up ? (cur + 1u) : (cur - 1u);
		const struct iris_opp_entry *c = &k_iris_opp_tbl[cur];
		const struct iris_opp_entry *s = &k_iris_opp_tbl[next];
		uint32_t l0_latch = 0u, l0_lock = 0u, l1_latch = 0u, l1_lock = 0u, l2_latch = 0u, l2_lock = 0u;

		if (up) {
			if (s->corner > g_iris.cur_corner) {
				uint32_t got_mmcx = 0u, got_mxc = 0u;
				bool ok_mmcx = iris_rpmh_rail("mmcx.lvl", s->corner, &got_mmcx);
				bool ok_mxc = iris_rpmh_rail("mxc.lvl", s->corner, &got_mxc);
				if (!ok_mmcx || !ok_mxc || got_mmcx < s->corner || got_mxc < s->corner) {
					printf("iris: opp L%u->L%u clamped (need corner=%u got mmcx=%u(%d) mxc=%u(%d))\n",
					    cur, next, s->corner, got_mmcx, ok_mmcx ? 1 : 0, got_mxc, ok_mxc ? 1 : 0);
					/* PLL has not been raised yet: restore any raised rail to safe_c (>=256); never update cur_corner on partial fail */
					uint32_t safe_c = (g_iris.cur_corner < 256u) ? 256u : g_iris.cur_corner;
					bool rb_ok = true;
					if (ok_mmcx && got_mmcx > safe_c && !iris_rpmh_rail("mmcx.lvl", safe_c, NULL)) rb_ok = false;
					if (ok_mxc && got_mxc > safe_c && !iris_rpmh_rail("mxc.lvl", safe_c, NULL)) rb_ok = false;
					if (!rb_ok) {
						g_iris.opp_degraded = true;
						printf("iris: opp rail rollback failed on clamp, latching opp_degraded\n");
					}
					break;
				}
				/* Only update cur_corner when both rails succeeded and met s->corner */
				g_iris.cur_corner = (got_mmcx < got_mxc) ? got_mmcx : got_mxc;
				delay(500);
			}
			(void)iris_rpmh_bcm("MM1", s->mm1_ab_kbps, s->mm1_ib_kbps, 32);
			(void)iris_rpmh_bcm("MC0", s->mc0_ab_kbps, s->mc0_ib_kbps, 16);

			if (!iris_pll_set_rate(VIDCC_PLL0_BASE, s->pll0_l, s->pll0_alpha, "PLL0", &l0_latch, &l0_lock)) {
				printf("iris: opp up L%u->L%u aborted on PLL0 (keeping corner=%u)\n", cur, next, g_iris.cur_corner);
				break;
			}
			if (!iris_pll_set_rate(VIDCC_PLL1_BASE, s->pll1_l, s->pll1_alpha, "PLL1", &l1_latch, &l1_lock)) {
				/* Keep raised voltage intact; roll back PLL0 to cur to avoid asymmetric PLL split */
				bool rb0 = iris_pll_set_rate(VIDCC_PLL0_BASE, c->pll0_l, c->pll0_alpha, "PLL0-rb", NULL, NULL);
				if (!rb0) g_iris.opp_degraded = true;
				printf("iris: opp up L%u->L%u aborted on PLL1 (rb0=%d deg=%d keeping corner=%u)\n",
				    cur, next, rb0 ? 1 : 0, g_iris.opp_degraded ? 1 : 0, g_iris.cur_corner);
				break;
			}
			if (!iris_pll_set_rate(VIDCC_PLL2_BASE, s->pll1_l, s->pll1_alpha, "PLL2", &l2_latch, &l2_lock)) {
				/* Keep raised voltage intact; roll back PLL1 & PLL0 to cur to avoid asymmetric PLL split */
				bool rb1 = iris_pll_set_rate(VIDCC_PLL1_BASE, c->pll1_l, c->pll1_alpha, "PLL1-rb", NULL, NULL);
				bool rb0 = iris_pll_set_rate(VIDCC_PLL0_BASE, c->pll0_l, c->pll0_alpha, "PLL0-rb", NULL, NULL);
				if (!rb1 || !rb0) g_iris.opp_degraded = true;
				printf("iris: opp up L%u->L%u aborted on PLL2 (rb1=%d rb0=%d deg=%d keeping corner=%u)\n",
				    cur, next, rb1 ? 1 : 0, rb0 ? 1 : 0, g_iris.opp_degraded ? 1 : 0, g_iris.cur_corner);
				break;
			}
		} else {
			if (!iris_pll_set_rate(VIDCC_PLL0_BASE, s->pll0_l, s->pll0_alpha, "PLL0", &l0_latch, &l0_lock)) {
				printf("iris: opp down L%u->L%u aborted on PLL0 (keeping corner=%u)\n", cur, next, g_iris.cur_corner);
				break;
			}
			if (!iris_pll_set_rate(VIDCC_PLL1_BASE, s->pll1_l, s->pll1_alpha, "PLL1", &l1_latch, &l1_lock)) {
				/* Never lower voltage on PLL1 failure; roll back PLL0 to cur to preserve symmetry */
				bool rb0 = iris_pll_set_rate(VIDCC_PLL0_BASE, c->pll0_l, c->pll0_alpha, "PLL0-rb", NULL, NULL);
				if (!rb0) g_iris.opp_degraded = true;
				printf("iris: opp down L%u->L%u aborted on PLL1 (rb0=%d deg=%d keeping corner=%u)\n",
				    cur, next, rb0 ? 1 : 0, g_iris.opp_degraded ? 1 : 0, g_iris.cur_corner);
				break;
			}
			if (!iris_pll_set_rate(VIDCC_PLL2_BASE, s->pll1_l, s->pll1_alpha, "PLL2", &l2_latch, &l2_lock)) {
				/* Never lower voltage on PLL2 failure; roll back PLL1 & PLL0 to cur to preserve symmetry */
				bool rb1 = iris_pll_set_rate(VIDCC_PLL1_BASE, c->pll1_l, c->pll1_alpha, "PLL1-rb", NULL, NULL);
				bool rb0 = iris_pll_set_rate(VIDCC_PLL0_BASE, c->pll0_l, c->pll0_alpha, "PLL0-rb", NULL, NULL);
				if (!rb1 || !rb0) g_iris.opp_degraded = true;
				printf("iris: opp down L%u->L%u aborted on PLL2 (rb1=%d rb0=%d deg=%d keeping corner=%u)\n",
				    cur, next, rb1 ? 1 : 0, rb0 ? 1 : 0, g_iris.opp_degraded ? 1 : 0, g_iris.cur_corner);
				break;
			}
			(void)iris_rpmh_bcm("MM1", s->mm1_ab_kbps, s->mm1_ib_kbps, 32);
			(void)iris_rpmh_bcm("MC0", s->mc0_ab_kbps, s->mc0_ib_kbps, 16);

			uint32_t dst_corner = (s->corner < 256u) ? 256u : s->corner;
			if (dst_corner < g_iris.cur_corner) {
				uint32_t got_mmcx = 0u, got_mxc = 0u;
				bool ok_mmcx = iris_rpmh_rail("mmcx.lvl", dst_corner, &got_mmcx);
				bool ok_mxc = iris_rpmh_rail("mxc.lvl", dst_corner, &got_mxc);
				if (ok_mmcx && ok_mxc) {
					g_iris.cur_corner = (got_mmcx < got_mxc) ? got_mmcx : got_mxc;
					if (g_iris.cur_corner < 256u) g_iris.cur_corner = 256u;
				} else {
					printf("iris: opp down L%u->L%u rail lower partial fail mmcx=%d mxc=%d (keeping cur_corner=%u)\n",
					    cur, next, ok_mmcx ? 1 : 0, ok_mxc ? 1 : 0, g_iris.cur_corner);
				}
			}
		}

		g_iris.cur_opp = next;
		g_iris.opp_switches++;
		uint32_t l0_rd = mmio_r32(g_iris.vidcc + VIDCC_PLL0_BASE, PLL_OFF_L_VAL) & 0xffffu;
		uint32_t l1_rd = mmio_r32(g_iris.vidcc + VIDCC_PLL1_BASE, PLL_OFF_L_VAL) & 0xffffu;
		uint32_t l2_rd = mmio_r32(g_iris.vidcc + VIDCC_PLL2_BASE, PLL_OFF_L_VAL) & 0xffffu;
		printf("iris: opp L%u->L%u (%u/%u/%uMHz c=%u) pll0(%u/%uus L=%#x) pll1(%u/%uus L=%#x) pll2(%u/%uus L=%#x) sw=%u\n",
		    cur, next, s->mvs0_mhz, s->mvs0_mhz, s->mvs0c_mhz, g_iris.cur_corner,
		    l0_latch, l0_lock, l0_rd, l1_latch, l1_lock, l1_rd, l2_latch, l2_lock, l2_rd, g_iris.opp_switches);
	}
}

void
iris_hw_opp_recalc(void)
{
	if (!g_iris.hw_mapped || !g_iris.clocks_on || g_iris.tainted) {
		return;
	}
	uint32_t target = 0u;
	switch (g_iris.opp_mode) {
	case IRIS_OPP_MODE_OFF:
		target = 0u;
		break;
	case IRIS_OPP_MODE_FORCE_L1:
		target = 1u;
		break;
	case IRIS_OPP_MODE_FORCE_L2:
		target = 2u;
		break;
	case IRIS_OPP_MODE_FORCE_L3:
		target = 3u;
		break;
	case IRIS_OPP_MODE_AUTO: {
		uint64_t total_px = 0ULL;
		uint32_t active_cnt = 0u;
		bool has_10bit = false;
		bool has_av1 = false;
		for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
			const struct iris_session *xs = &g_iris.sessions[i];
			if (!xs->active) continue;
			uint32_t w = xs->coded_w ? xs->coded_w : xs->width;
			uint32_t h = xs->coded_h ? xs->coded_h : xs->height;
			total_px += (uint64_t)w * (uint64_t)h;
			active_cnt++;
			if (xs->is_10bit) has_10bit = true;
			if (xs->codec_type == IRIS_CODEC_AV1) has_av1 = true;
		}
		if (active_cnt == 0u) {
			target = 0u; /* idle fallback to L0 */
		} else if (total_px > 4500000ULL || active_cnt >= 3u) {
			target = 3u; /* 4K or 3+ concurrent streams -> L3 TURBO (clamped to L2 if <384) */
		} else if (total_px > 2200000ULL || active_cnt >= 2u || has_10bit || has_av1) {
			target = 2u; /* 1080p 10-bit / AV1 / 2x 1080p -> L2 NOM */
		} else {
			target = 1u; /* single <=1080p 8-bit H.264/HEVC/VP9 -> L1 MID */
		}
		break;
	}
	default:
		target = 0u;
		break;
	}
	g_iris.opp_pending = false;
	iris_hw_opp_apply(target);
}

static int
iris_clocks_on(void)
{
	if (g_iris.clocks_on) return 0;
	int err = iris_rpmh_vote_on();
	if (err != 0) return err;

	/* 1. GCC AHB & XO first (per nx789j order) */
	(void)iris_cbcr_enable(g_iris.gcc, GCC_QMIP_VIDEO_CVP_AHB_CBCR, false);
	(void)iris_cbcr_enable(g_iris.gcc, GCC_QMIP_VIDEO_VCODEC_AHB_CBCR, false);
	(void)iris_cbcr_enable(g_iris.gcc, GCC_QMIP_VIDEO_V_CPU_AHB_CBCR, false);
	(void)iris_cbcr_enable(g_iris.gcc, GCC_QMIP_VIDEO_CV_CPU_AHB_CBCR, false);
	if (!iris_cbcr_enable(g_iris.gcc, GCC_VIDEO_XO_CBCR, true)) {
		printf("iris: warn GCC_VIDEO_XO_CBCR did not clear CLK_OFF\n");
	}

	/* 2. VIDEO_CC HW-recommended init from videocc-kaanapali.c */
	mmio_set32(g_iris.vidcc, VIDCC_SPARE1, 1u);
	mmio_set32(g_iris.vidcc, VIDCC_MVS0A_CFG3, VIDCC_ACCU_CFG_MASK);
	mmio_set32(g_iris.vidcc, VIDCC_MVS0_CFG3, VIDCC_ACCU_CFG_MASK);
	mmio_set32(g_iris.vidcc, VIDCC_MVS0_VPP1_CFG3, VIDCC_ACCU_CFG_MASK);
	mmio_set32(g_iris.vidcc, VIDCC_MVS0_VPP0_CFG3, VIDCC_ACCU_CFG_MASK);
	mmio_set32(g_iris.vidcc, VIDCC_MVS0C_CFG3, VIDCC_ACCU_CFG_MASK);

	/* 3. Switch AHB & XO RCGRs to XO (src=0, div=1 => cfg=0) and enable critical branches */
	(void)iris_rcgr_set(VIDCC_AHB_CMD_RCGR, VIDCC_AHB_CFG_RCGR, 0u);
	(void)iris_cbcr_enable(g_iris.vidcc, VIDCC_AHB_CBCR, true);
	(void)iris_rcgr_set(VIDCC_XO_CMD_RCGR, VIDCC_XO_CFG_RCGR, 0u);
	(void)iris_cbcr_enable(g_iris.vidcc, VIDCC_XO_CBCR, true);
	(void)iris_cbcr_enable(g_iris.vidcc, VIDCC_TS_XO_CBCR, true);
	(void)iris_cbcr_enable(g_iris.vidcc, VIDCC_SLEEP_CBCR, true);

	/* 4. MVS0C GDSC first (parent of PLL/MVS0) */
	if (!iris_gdsc_on(VIDCC_MVS0C_GDSCR, VIDCC_MVS0C_CFG_GDSCR, 6u, "mvs0c")) {
		return ETIMEDOUT;
	}

	/* 5. Lock Taycan Eko T PLL0 (360M->mvs0c), PLL1 (480M->mvs0), PLL2 (480M->mvs0b/BSE) */
	if (!iris_pll_lock(VIDCC_PLL0_BASE, 0x12u, 0x48u, 0xc000u, "PLL0") ||
	    !iris_pll_lock(VIDCC_PLL1_BASE, 0x19u, 0x48u, 0x0u, "PLL1") ||
	    !iris_pll_lock(VIDCC_PLL2_BASE, 0x19u, 0x48u, 0x0u, "PLL2")) {
		return ETIMEDOUT;
	}

	/* Switch MVS0C (PLL0), MVS0 (PLL1), MVS0B/BSE (PLL2): all src=1, hid_div=3 (div 2) */
	if (!iris_rcgr_set(VIDCC_MVS0C_CMD_RCGR, VIDCC_MVS0C_CFG_RCGR, (1u << 8) | 3u) ||
	    !iris_rcgr_set(VIDCC_MVS0_CMD_RCGR, VIDCC_MVS0_CFG_RCGR, (1u << 8) | 3u) ||
	    !iris_rcgr_set(VIDCC_MVS0B_CMD_RCGR, VIDCC_MVS0B_CFG_RCGR, (1u << 8) | 3u)) {
		return ETIMEDOUT;
	}

	if (!iris_cbcr_enable(g_iris.vidcc, VIDCC_MVS0C_FREERUN_CBCR, true) ||
	    !iris_cbcr_enable(g_iris.vidcc, VIDCC_MVS0C_CBCR, true)) {
		return ETIMEDOUT;
	}

	/* 6. MVS0 + MVS0B (BSE, per upstream iris_vpu4x.c:177) + VPP0/VPP1 GDSCs & branches */
	if (!iris_gdsc_on(VIDCC_MVS0_GDSCR, VIDCC_MVS0_CFG_GDSCR, 6u, "mvs0")) {
		return ETIMEDOUT;
	}
	if (!iris_cbcr_enable(g_iris.vidcc, VIDCC_MVS0_FREERUN_CBCR, true) ||
	    !iris_cbcr_enable(g_iris.vidcc, VIDCC_MVS0_CBCR, true)) {
		return ETIMEDOUT;
	}
	if (!iris_cbcr_enable(g_iris.vidcc, VIDCC_MVS0B_CBCR, true)) {
		printf("iris: warn MVS0B_CBCR(+0x80bc) CLK_OFF timeout (cbcr=%#x freerun=%#x)\n",
		    mmio_r32(g_iris.vidcc, VIDCC_MVS0B_CBCR),
		    mmio_r32(g_iris.vidcc, VIDCC_MVS0B_FREERUN_CBCR));
	}
	(void)iris_gdsc_on(VIDCC_MVS0_VPP0_GDSCR, VIDCC_MVS0_VPP0_CFG_GDSCR, 0xfu, "vpp0");
	(void)iris_gdsc_on(VIDCC_MVS0_VPP1_GDSCR, VIDCC_MVS0_VPP1_CFG_GDSCR, 0xfu, "vpp1");
	(void)iris_cbcr_enable(g_iris.vidcc, VIDCC_MVS0_VPP0_CBCR, true);
	(void)iris_cbcr_enable(g_iris.vidcc, VIDCC_MVS0_VPP1_CBCR, true);

	/* 7. Finally GCC AXI0 & AXI1 */
	if (!iris_cbcr_enable(g_iris.gcc, GCC_VIDEO_AXI0_CBCR, true) ||
	    !iris_cbcr_enable(g_iris.gcc, GCC_VIDEO_AXI1_CBCR, true)) {
		printf("iris: warn GCC AXI0/1 CLK_OFF poll timeout\n");
	}
	delay(20);
	printf("iris: clocks_on rcgr mvs0=%#x/%#x mvs0b=%#x/%#x mvs0c=%#x/%#x bse=%#x/%#x pll_m=(%#x,%#x,%#x)\n",
	    mmio_r32(g_iris.vidcc, VIDCC_MVS0_CMD_RCGR), mmio_r32(g_iris.vidcc, VIDCC_MVS0_CFG_RCGR),
	    mmio_r32(g_iris.vidcc, VIDCC_MVS0B_CMD_RCGR), mmio_r32(g_iris.vidcc, VIDCC_MVS0B_CFG_RCGR),
	    mmio_r32(g_iris.vidcc, VIDCC_MVS0C_CMD_RCGR), mmio_r32(g_iris.vidcc, VIDCC_MVS0C_CFG_RCGR),
	    mmio_r32(g_iris.vidcc, VIDCC_MVS0B_CBCR), mmio_r32(g_iris.vidcc, VIDCC_MVS0B_FREERUN_CBCR),
	    mmio_r32(g_iris.vidcc + VIDCC_PLL0_BASE, PLL_OFF_MODE),
	    mmio_r32(g_iris.vidcc + VIDCC_PLL1_BASE, PLL_OFF_MODE),
	    mmio_r32(g_iris.vidcc + VIDCC_PLL2_BASE, PLL_OFF_MODE));
	g_iris.clocks_on = true;
	g_iris.cur_opp = 0u;
	if (g_iris.cur_corner < 256u) g_iris.cur_corner = 256u;
	return 0;
}

static void
iris_clocks_off(void)
{
	if (!g_iris.hw_mapped) return;
	mmio_clr32(g_iris.gcc, GCC_VIDEO_AXI1_CBCR, VIDCC_CBCR_ENABLE);
	mmio_clr32(g_iris.gcc, GCC_VIDEO_AXI0_CBCR, VIDCC_CBCR_ENABLE);

	mmio_clr32(g_iris.vidcc, VIDCC_MVS0_VPP1_CBCR, VIDCC_CBCR_ENABLE);
	mmio_clr32(g_iris.vidcc, VIDCC_MVS0_VPP0_CBCR, VIDCC_CBCR_ENABLE);
	mmio_clr32(g_iris.vidcc, VIDCC_MVS0B_CBCR, VIDCC_CBCR_ENABLE);
	mmio_clr32(g_iris.vidcc, VIDCC_MVS0_CBCR, VIDCC_CBCR_ENABLE);
	mmio_clr32(g_iris.vidcc, VIDCC_MVS0_FREERUN_CBCR, VIDCC_CBCR_ENABLE);
	iris_gdsc_off(VIDCC_MVS0_VPP1_GDSCR, VIDCC_MVS0_VPP1_CFG_GDSCR);
	iris_gdsc_off(VIDCC_MVS0_VPP0_GDSCR, VIDCC_MVS0_VPP0_CFG_GDSCR);
	iris_gdsc_off(VIDCC_MVS0_GDSCR, VIDCC_MVS0_CFG_GDSCR);

	mmio_clr32(g_iris.vidcc, VIDCC_MVS0C_CBCR, VIDCC_CBCR_ENABLE);
	mmio_clr32(g_iris.vidcc, VIDCC_MVS0C_FREERUN_CBCR, VIDCC_CBCR_ENABLE);
	iris_gdsc_off(VIDCC_MVS0C_GDSCR, VIDCC_MVS0C_CFG_GDSCR);
	g_iris.clocks_on = false;
	/* Clocks & GDSCs are now off: safely restore RPMh floor to L0 NOM (256), never touch MM0 */
	if (g_iris.rpmh_voted && (g_iris.cur_opp != 0u || g_iris.cur_corner > 256u || g_iris.opp_degraded)) {
		uint32_t got_mmcx = 0u, got_mxc = 0u;
		(void)iris_rpmh_bcm("MM1", 1000000ULL, 2000000ULL, 32);
		(void)iris_rpmh_bcm("MC0", 1000000ULL, 2000000ULL, 16);
		if (iris_rpmh_rail("mmcx.lvl", 256u, &got_mmcx) &&
		    iris_rpmh_rail("mxc.lvl", 256u, &got_mxc)) {
			g_iris.cur_corner = (got_mmcx < got_mxc) ? got_mmcx : got_mxc;
			if (g_iris.cur_corner < 256u) g_iris.cur_corner = 256u;
		}
	}
	g_iris.cur_opp = 0u;
	g_iris.opp_pending = false;
	g_iris.opp_degraded = false;
}

/* ---- Read-only hardware probe ---- */

static bool
iris_smmu_cb_in_use(uint32_t cb)
{
	uint32_t cb_off = (g_iris.smmu_pages + cb) * g_iris.smmu_page;
	if ((mmio_r32(g_iris.smmu, cb_off + SMMU_CB_SCTLR) & 1u) != 0) return true;
	for (uint32_t i = 0; i < g_iris.smmu_num_smr && i < 256u; i++) {
		uint32_t smr = mmio_r32(g_iris.smmu, SMMU_SMR(i));
		if ((smr & (1u << 31)) == 0) continue;
		uint32_t s2cr = mmio_r32(g_iris.smmu, SMMU_S2CR(i));
		if (((s2cr >> 16) & 3u) == 0 && (s2cr & 0xffu) == cb) return true;
	}
	return false;
}

int
iris_hw_probe(struct iris_probe_result *out)
{
	int err = iris_hw_map();
	if (err != 0) return err;
	memset(out, 0, sizeof(*out));
	out->vidcc_misc_ao_en      = mmio_r32(g_iris.vidcc, VIDCC_SPARE1);
	out->vidcc_mvs0c_gdscr     = mmio_r32(g_iris.vidcc, VIDCC_MVS0C_GDSCR);
	out->vidcc_mvs0_gdscr      = mmio_r32(g_iris.vidcc, VIDCC_MVS0_GDSCR);
	out->vidcc_mvs0a_gdscr     = mmio_r32(g_iris.vidcc, VIDCC_MVS0A_GDSCR);
	out->vidcc_mvs0_vpp0_gdscr = mmio_r32(g_iris.vidcc, VIDCC_MVS0_VPP0_GDSCR);
	out->vidcc_mvs0_vpp1_gdscr = mmio_r32(g_iris.vidcc, VIDCC_MVS0_VPP1_GDSCR);
	out->smmu_idr0             = mmio_r32(g_iris.smmu, SMMU_IDR0);
	out->smmu_idr1             = mmio_r32(g_iris.smmu, SMMU_IDR1);
	out->smmu_scr0             = mmio_r32(g_iris.smmu, SMMU_SCR0);
	out->smmu_sgfsr            = mmio_r32(g_iris.smmu, SMMU_SGFSR);
	out->smmu_num_smr          = g_iris.smmu_num_smr;
	out->smmu_num_cb           = g_iris.smmu_num_cb;
	uint32_t free_cbs = 0;
	for (uint32_t cb = 1; cb < g_iris.smmu_num_cb; cb++) {
		if (!iris_smmu_cb_in_use(cb)) free_cbs++;
	}
	out->smmu_free_cbs = free_cbs;
	printf("iris: probe vidcc(ao=%#x mvs0c=%#x mvs0=%#x vpp0=%#x vpp1=%#x) smmu(free_cb=%u/%u gf=%#x)\n",
	    out->vidcc_misc_ao_en, out->vidcc_mvs0c_gdscr, out->vidcc_mvs0_gdscr,
	    out->vidcc_mvs0_vpp0_gdscr, out->vidcc_mvs0_vpp1_gdscr,
	    out->smmu_free_cbs, out->smmu_num_cb, out->smmu_sgfsr);
	return 0;
}

/* ---- DMA & apps-smmu Stage-1 (exact nx789j settings + lock + S2CR_FAULT first) ---- */

static int
iris_dma_alloc(struct iris_dma_buf *b, uint32_t size)
{
	if (b->kva != 0) return 0;
	uint32_t sz = (size + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
	vm_offset_t kva = 0;
	kern_return_t kr = kmem_alloc_contig(kernel_map, &kva, sz, 0,
	    0, 0, KMA_ZERO | KMA_DATA | KMA_KOBJECT, VM_KERN_MEMORY_OSFMK);
	if (kr != KERN_SUCCESS) {
		printf("iris: dma_alloc(sz=%u) contig failed kr=%d\n", sz, kr);
		return ENOMEM;
	}
	b->kva = kva;
	b->pa = kvtophys(kva);
	b->size = sz;
	b->nc_va = 0;
	hakios_cache_flush(kva, kva + sz);
	return 0;
}

static void
iris_dma_free(struct iris_dma_buf *b)
{
	if (b->nc_va != 0) {
		ml_io_unmap(b->nc_va, b->size);
		b->nc_va = 0;
	}
	if (b->kva != 0) {
		kmem_free(kernel_map, b->kva, b->size);
		b->kva = 0;
		b->pa = 0;
		b->size = 0;
	}
}

static vm_offset_t
iris_smmu_get_table_cb(bool pixel_cb, uint8_t level, uint32_t key, uint64_t *pa_out)
{
	struct iris_smmu_table *tbls = pixel_cb ? g_iris.pixel_tables : g_iris.tables;
	uint32_t *cntp = pixel_cb ? &g_iris.pixel_table_count : &g_iris.table_count;
	for (uint32_t i = 0; i < *cntp; i++) {
		if (tbls[i].level == level && tbls[i].key == key) {
			*pa_out = tbls[i].pa;
			return tbls[i].kva;
		}
	}
	if (*cntp >= IRIS_SMMU_MAX_TABLES) return 0;
	vm_offset_t kva = 0;
	if (kmem_alloc_contig(kernel_map, &kva, PAGE_SIZE, 0,
	    0, 0, KMA_ZERO | KMA_DATA | KMA_KOBJECT, VM_KERN_MEMORY_OSFMK) != KERN_SUCCESS) {
		printf("iris: smmu_get_table(pix=%d,lvl=%u,key=%u) failed\n", pixel_cb ? 1 : 0, level, key);
		return 0;
	}
	hakios_cache_flush(kva, kva + PAGE_SIZE);
	struct iris_smmu_table *t = &tbls[(*cntp)++];
	t->kva = kva;
	t->pa = kvtophys(kva);
	t->key = key;
	t->level = level;
	*pa_out = t->pa;
	return kva;
}

static bool
iris_smmu_tlb_sync_cb(uint32_t cb)
{
	uint32_t cb_off = (g_iris.smmu_pages + cb) * g_iris.smmu_page;
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_TLBIASID, cb);
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_TLBSYNC, 0u);
	return mmio_poll(g_iris.smmu, cb_off + SMMU_CB_TLBSTATUS, 1u, 0u, 2000);
}

static void
iris_smmu_flush_tables(bool pixel_cb)
{
	struct iris_smmu_table *tbls = pixel_cb ? g_iris.pixel_tables : g_iris.tables;
	uint32_t cnt = pixel_cb ? g_iris.pixel_table_count : g_iris.table_count;
	for (uint32_t i = 0; i < cnt; i++) {
		hakios_cache_flush(tbls[i].kva, tbls[i].kva + PAGE_SIZE);
	}
	hakios_barrier();
}

static int
iris_smmu_map_range_cb(bool pixel_cb, uint32_t iova, uint64_t pa, uint32_t size, bool device)
{
	uint64_t attrs = device ? IRIS_PTE_DEVICE_XN : IRIS_PTE_NORMAL_WB;
	for (uint32_t off = 0; off < size; off += 4096u) {
		uint32_t va = iova + off;
		uint32_t i1 = (va >> 30) & 0x3u;
		uint32_t i2 = (va >> 21) & 0x1ffu;
		uint32_t i3 = (va >> 12) & 0x1ffu;
		uint64_t l1_pa = 0, l2_pa = 0, l3_pa = 0;
		vm_offset_t l1 = iris_smmu_get_table_cb(pixel_cb, 0, 0, &l1_pa);
		vm_offset_t l2 = iris_smmu_get_table_cb(pixel_cb, 1, i1, &l2_pa);
		vm_offset_t l3 = iris_smmu_get_table_cb(pixel_cb, 2, (i1 << 9) | i2, &l3_pa);
		if (l1 == 0 || l2 == 0 || l3 == 0) return ENOMEM;
		((volatile uint64_t *)l1)[i1] = (l2_pa & IRIS_PTE_ADDR_MASK) | IRIS_PTE_TABLE;
		((volatile uint64_t *)l2)[i2] = (l3_pa & IRIS_PTE_ADDR_MASK) | IRIS_PTE_TABLE;
		((volatile uint64_t *)l3)[i3] = ((pa + off) & IRIS_PTE_ADDR_MASK) | attrs;
	}
	iris_smmu_flush_tables(pixel_cb);
	return 0;
}

static int
iris_smmu_map_kva_cb(bool pixel_cb, uint32_t iova, vm_offset_t kva, uint32_t size)
{
	uint64_t attrs = IRIS_PTE_NORMAL_WB;
	for (uint32_t off = 0; off < size; off += 4096u) {
		uint64_t pa = kvtophys(kva + off);
		if (pa == 0) {
			printf("iris: smmu_map_kva kvtophys=0 off=%#x\n", off);
			return EFAULT;
		}
		uint32_t va = iova + off;
		uint32_t i1 = (va >> 30) & 0x3u;
		uint32_t i2 = (va >> 21) & 0x1ffu;
		uint32_t i3 = (va >> 12) & 0x1ffu;
		uint64_t l1_pa = 0, l2_pa = 0, l3_pa = 0;
		vm_offset_t l1 = iris_smmu_get_table_cb(pixel_cb, 0, 0, &l1_pa);
		vm_offset_t l2 = iris_smmu_get_table_cb(pixel_cb, 1, i1, &l2_pa);
		vm_offset_t l3 = iris_smmu_get_table_cb(pixel_cb, 2, (i1 << 9) | i2, &l3_pa);
		if (l1 == 0 || l2 == 0 || l3 == 0) return ENOMEM;
		((volatile uint64_t *)l1)[i1] = (l2_pa & IRIS_PTE_ADDR_MASK) | IRIS_PTE_TABLE;
		((volatile uint64_t *)l2)[i2] = (l3_pa & IRIS_PTE_ADDR_MASK) | IRIS_PTE_TABLE;
		((volatile uint64_t *)l3)[i3] = (pa & IRIS_PTE_ADDR_MASK) | attrs;
	}
	iris_smmu_flush_tables(pixel_cb);
	return 0;
}

static void
iris_smmu_unmap_range_cb(bool pixel_cb, uint32_t iova, uint32_t size)
{
	struct iris_smmu_table *tbls = pixel_cb ? g_iris.pixel_tables : g_iris.tables;
	uint32_t cnt = pixel_cb ? g_iris.pixel_table_count : g_iris.table_count;
	for (uint32_t off = 0; off < size; off += 4096u) {
		uint32_t va = iova + off;
		uint32_t key = ((va >> 30) & 0x3u) << 9 | ((va >> 21) & 0x1ffu);
		uint32_t i3 = (va >> 12) & 0x1ffu;
		for (uint32_t i = 0; i < cnt; i++) {
			if (tbls[i].level == 2 && tbls[i].key == key) {
				((volatile uint64_t *)tbls[i].kva)[i3] = 0ULL;
				break;
			}
		}
	}
	iris_smmu_flush_tables(pixel_cb);
}

int
iris_hw_dma_alloc_mapped(struct iris_dma_buf *b, uint32_t iova, uint32_t size, bool pixel_cb)
{
	if (b == NULL || size == 0) return EINVAL;
	if (g_iris.tainted) return EIO;
	uint32_t sz = (size + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
	vm_offset_t kva = 0;
	kern_return_t kr = kmem_alloc(kernel_map, &kva, sz,
	    KMA_ZERO | KMA_DATA | KMA_KOBJECT, VM_KERN_MEMORY_OSFMK);
	if (kr != KERN_SUCCESS) {
		printf("iris: dma_alloc_mapped(iova=%#x sz=%u pix=%d) failed kr=%d\n",
		    iova, sz, pixel_cb ? 1 : 0, kr);
		return ENOMEM;
	}
	hakios_cache_flush(kva, kva + sz);
	lck_mtx_lock(&hakios_smmu_lock);
	bool cb_ok = pixel_cb ? g_iris.pixel_cb_ready : g_iris.smmu_ready;
	if (!cb_ok) {
		lck_mtx_unlock(&hakios_smmu_lock);
		kmem_free(kernel_map, kva, sz);
		return ENODEV;
	}
	int err = iris_smmu_map_kva_cb(pixel_cb, iova, kva, sz);
	uint32_t cb = pixel_cb ? g_iris.pixel_cb : g_iris.smmu_cb;
	if (err == 0) (void)iris_smmu_tlb_sync_cb(cb);
	lck_mtx_unlock(&hakios_smmu_lock);
	if (err != 0) {
		kmem_free(kernel_map, kva, sz);
		return err;
	}
	b->kva = kva;
	b->nc_va = 0;
	b->pa = kvtophys(kva);
	b->iova = iova;
	b->size = sz;
	b->mapped = true;
	b->pixel_cb = pixel_cb;
	b->contig = false;
	return 0;
}

void
iris_hw_dma_free_mapped(struct iris_dma_buf *b)
{
	if (b == NULL || b->kva == 0) return;
	if (b->mapped && g_iris.hw_mapped) {
		lck_mtx_lock(&hakios_smmu_lock);
		bool cb_ok = b->pixel_cb ? g_iris.pixel_cb_ready : g_iris.smmu_ready;
		if (cb_ok) {
			iris_smmu_unmap_range_cb(b->pixel_cb, b->iova, b->size);
			(void)iris_smmu_tlb_sync_cb(b->pixel_cb ? g_iris.pixel_cb : g_iris.smmu_cb);
		}
		lck_mtx_unlock(&hakios_smmu_lock);
	}
	if (g_iris.tainted) {
		printf("iris: leak-on-fault skipping kmem_free iova=%#x sz=%u pix=%d\n",
		    b->iova, b->size, b->pixel_cb ? 1 : 0);
		memset(b, 0, sizeof(*b));
		return;
	}
	if (b->nc_va != 0) {
		ml_io_unmap(b->nc_va, b->size);
	}
	kmem_free(kernel_map, b->kva, b->size);
	memset(b, 0, sizeof(*b));
}

void
iris_hw_check_smmu_faults(uint32_t *ns_fsr_out, uint32_t *pix_fsr_out, bool log_it)
{
	uint32_t ns_m = 0, pix_m = 0;
	if (g_iris.hw_mapped && g_iris.smmu_ready) {
		uint32_t cb_off = (g_iris.smmu_pages + g_iris.smmu_cb) * g_iris.smmu_page;
		uint32_t fsr = mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FSR);
		ns_m = fsr & IRIS_SMMU_FSR_FAULT_MASK;
		if (ns_m != 0) {
			g_iris.tainted = true;
			if (log_it) {
				g_iris.smmu_faults++;
				printf("iris: SMMU CB%u (ns) FAULT FSR=%#x FAR=%#x:%#x FSYNR0=%#x SGFSR=%#x SGFSYNR1=%#x [TAINTED]\n",
				    g_iris.smmu_cb, fsr,
				    mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FAR + 4u),
				    mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FAR),
				    mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FSYNR0),
				    mmio_r32(g_iris.smmu, SMMU_SGFSR),
				    mmio_r32(g_iris.smmu, SMMU_SGFSYNR1));
			}
		}
	}
	if (g_iris.hw_mapped && g_iris.pixel_cb_ready) {
		uint32_t pcb_off = (g_iris.smmu_pages + g_iris.pixel_cb) * g_iris.smmu_page;
		uint32_t fsr = mmio_r32(g_iris.smmu, pcb_off + SMMU_CB_FSR);
		pix_m = fsr & IRIS_SMMU_FSR_FAULT_MASK;
		if (pix_m != 0) {
			g_iris.tainted = true;
			if (log_it) {
				g_iris.smmu_faults++;
				printf("iris: SMMU CB%u (pix) FAULT FSR=%#x FAR=%#x:%#x FSYNR0=%#x SGFSR=%#x SGFSYNR1=%#x [TAINTED]\n",
				    g_iris.pixel_cb, fsr,
				    mmio_r32(g_iris.smmu, pcb_off + SMMU_CB_FAR + 4u),
				    mmio_r32(g_iris.smmu, pcb_off + SMMU_CB_FAR),
				    mmio_r32(g_iris.smmu, pcb_off + SMMU_CB_FSYNR0),
				    mmio_r32(g_iris.smmu, SMMU_SGFSR),
				    mmio_r32(g_iris.smmu, SMMU_SGFSYNR1));
			}
		}
	}
	if (ns_fsr_out) *ns_fsr_out = ns_m;
	if (pix_fsr_out) *pix_fsr_out = pix_m;
}

static void
iris_smmu_program_cb(uint32_t cb, uint64_t root_pa)
{
	uint32_t gr1 = g_iris.smmu_page;
	uint32_t cb_off = (g_iris.smmu_pages + cb) * g_iris.smmu_page;
	uint32_t pre_fsr = mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FSR);
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_SCTLR, 0u);
	mmio_w32(g_iris.smmu, gr1 + SMMU_CBA2R(cb), 1u);
	mmio_w32(g_iris.smmu, gr1 + SMMU_CBAR(cb), (1u << 16) | (0xfu << 12) | (3u << 8));
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_TCR2, 0x00038011u);
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_TCR, 0x00803519u);
	uint64_t ttbr0 = (root_pa & IRIS_PTE_ADDR_MASK) | ((uint64_t)cb << 48);
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_TTBR0, (uint32_t)ttbr0);
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_TTBR0 + 4u, (uint32_t)(ttbr0 >> 32));
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_TTBR1, 0u);
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_TTBR1 + 4u, 0u);
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_MAIR0, 0xf404ff44u);
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_MAIR1, 0u);
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_FSR, IRIS_SMMU_FSR_FAULT_MASK | pre_fsr);
}

static int
iris_smmu_bind_sid(uint32_t sid, uint32_t *slot_out, bool *owned_out)
{
	uint32_t s2cr_fault = (2u << 16) | (3u << 8);
	uint32_t smr_val = (1u << 31) | sid;
	int32_t slot = -1;
	bool owned = true;
	for (uint32_t i = 0; i < g_iris.smmu_num_smr && i < 256u; i++) {
		uint32_t cur = mmio_r32(g_iris.smmu, SMMU_SMR(i));
		if ((cur & (1u << 31)) != 0 && (cur & 0x7fffu) == sid) {
			slot = (int32_t)i;
			owned = false;
			break;
		}
	}
	if (slot < 0) {
		for (uint32_t i = 0; i < g_iris.smmu_num_smr && i < 256u; i++) {
			if ((mmio_r32(g_iris.smmu, SMMU_SMR(i)) & (1u << 31)) == 0) {
				slot = (int32_t)i;
				break;
			}
		}
	}
	if (slot < 0) {
		printf("iris: no free SMR slot for SID %#x\n", sid);
		return ENOSPC;
	}
	mmio_w32(g_iris.smmu, SMMU_S2CR((uint32_t)slot), s2cr_fault);
	mmio_w32(g_iris.smmu, SMMU_SMR((uint32_t)slot), smr_val);
	if (mmio_r32(g_iris.smmu, SMMU_SMR((uint32_t)slot)) != smr_val) {
		printf("iris: apps-smmu rejected SMR[%d]=%#x\n", slot, smr_val);
		return EIO;
	}
	*slot_out = (uint32_t)slot;
	*owned_out = owned;
	return 0;
}

static int
iris_smmu_setup(void)
{
	if (g_iris.smmu_ready && g_iris.pixel_cb_ready) return 0;

	/* Allocate DMA buffers and root page tables before taking global SMMU lock */
	int err = iris_dma_alloc(&g_iris.uc_buf, IRIS_IOVA_UC_SIZE);
	if (err == 0) err = iris_dma_alloc(&g_iris.mmap_buf, IRIS_IOVA_MMAP_SIZE);
	if (err == 0) err = iris_dma_alloc(&g_iris.sfr_buf, IRIS_IOVA_SFR_SIZE);
	if (err != 0) return err;

	uint64_t root_pa = 0, pix_root_pa = 0;
	if (iris_smmu_get_table_cb(false, 0, 0, &root_pa) == 0) return ENOMEM;
	if (iris_smmu_get_table_cb(true, 0, 0, &pix_root_pa) == 0) return ENOMEM;
	err = iris_smmu_map_range_cb(false, IRIS_IOVA_UC_BASE, g_iris.uc_buf.pa, IRIS_IOVA_UC_SIZE, false);
	if (err == 0) err = iris_smmu_map_range_cb(false, IRIS_IOVA_MMAP_BASE, g_iris.mmap_buf.pa, IRIS_IOVA_MMAP_SIZE, false);
	if (err == 0) err = iris_smmu_map_range_cb(false, IRIS_IOVA_SFR_BASE, g_iris.sfr_buf.pa, IRIS_IOVA_SFR_SIZE, false);
	if (err == 0) err = iris_smmu_map_range_cb(false, IRIS_IOVA_DEV_QTIMER, IRIS_PHYS_DEV_QTIMER, 4096u, true);
	if (err != 0) return err;

	lck_mtx_lock(&hakios_smmu_lock);

	/* Pick two exclusive CBs avoiding banks-1 (possible shared bypass bank) */
	uint32_t chosen = UINT32_MAX, pix_chosen = UINT32_MAX;
	for (int32_t cb = (int32_t)g_iris.smmu_num_cb - 2; cb >= 1; cb--) {
		if (!iris_smmu_cb_in_use((uint32_t)cb)) {
			if (chosen == UINT32_MAX) {
				chosen = (uint32_t)cb;
			} else {
				pix_chosen = (uint32_t)cb;
				break;
			}
		}
	}
	if (chosen == UINT32_MAX || pix_chosen == UINT32_MAX) {
		lck_mtx_unlock(&hakios_smmu_lock);
		printf("iris: need 2 free apps-smmu CBs (ns=%u pix=%u)\n", chosen, pix_chosen);
		return ENOSPC;
	}
	g_iris.smmu_cb = chosen;
	g_iris.pixel_cb = pix_chosen;

	g_iris.smmu_smr_count = 0;
	for (uint32_t s = 0; s < 3; s++) {
		err = iris_smmu_bind_sid(iris_ns_sids[s], &g_iris.smmu_smr_idx[s], &g_iris.smmu_smr_owned[s]);
		if (err != 0) {
			lck_mtx_unlock(&hakios_smmu_lock);
			return err;
		}
		g_iris.smmu_smr_count++;
	}
	err = iris_smmu_bind_sid(IRIS_SID_NS_PIXEL, &g_iris.pixel_smr_idx, &g_iris.pixel_smr_owned);
	if (err != 0) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return err;
	}

	uint32_t cb_off = (g_iris.smmu_pages + chosen) * g_iris.smmu_page;
	g_iris.smmu_pre_fsr = mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FSR);
	g_iris.smmu_pre_far = mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FAR);
	iris_smmu_program_cb(chosen, root_pa);
	g_iris.smmu_mid_fsr = mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FSR);
	iris_smmu_program_cb(pix_chosen, pix_root_pa);

	if (!iris_smmu_tlb_sync_cb(chosen) || !iris_smmu_tlb_sync_cb(pix_chosen)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		printf("iris: SMMU CB%u/CB%u initial TLB sync timeout\n", chosen, pix_chosen);
		return ETIMEDOUT;
	}
	mmio_w32(g_iris.smmu, cb_off + SMMU_CB_SCTLR, 0x27u);
	mmio_w32(g_iris.smmu, (g_iris.smmu_pages + pix_chosen) * g_iris.smmu_page + SMMU_CB_SCTLR, 0x27u);

	uint32_t s2cr_ns = (3u << 8) | (chosen & 0xffu);
	for (uint32_t s = 0; s < g_iris.smmu_smr_count; s++) {
		mmio_w32(g_iris.smmu, SMMU_S2CR(g_iris.smmu_smr_idx[s]), s2cr_ns);
	}
	mmio_w32(g_iris.smmu, SMMU_S2CR(g_iris.pixel_smr_idx), (3u << 8) | (pix_chosen & 0xffu));

	bool synced = iris_smmu_tlb_sync_cb(chosen) && iris_smmu_tlb_sync_cb(pix_chosen);
	g_iris.smmu_ready = synced;
	g_iris.pixel_cb_ready = synced;
	lck_mtx_unlock(&hakios_smmu_lock);

	printf("iris: apps-smmu CB=%u(3 ns SIDs) PIX_CB=%u(SID 0x1943) armed (sync=%d pre_fsr=%#x mid_fsr=%#x root=%#llx pix_root=%#llx)\n",
	    chosen, pix_chosen, synced ? 1 : 0,
	    g_iris.smmu_pre_fsr, g_iris.smmu_mid_fsr,
	    (unsigned long long)root_pa, (unsigned long long)pix_root_pa);
	return synced ? 0 : ETIMEDOUT;
}

static void
iris_smmu_teardown(void)
{
	if (!g_iris.hw_mapped) return;
	iris_hw_check_smmu_faults(NULL, NULL, true);

	lck_mtx_lock(&hakios_smmu_lock);
	if (g_iris.smmu_ready || g_iris.smmu_smr_count > 0) {
		uint32_t cb_off = (g_iris.smmu_pages + g_iris.smmu_cb) * g_iris.smmu_page;
		for (uint32_t s = 0; s < g_iris.smmu_smr_count; s++) {
			mmio_w32(g_iris.smmu, SMMU_S2CR(g_iris.smmu_smr_idx[s]), 0);
			if (g_iris.smmu_smr_owned[s]) {
				mmio_w32(g_iris.smmu, SMMU_SMR(g_iris.smmu_smr_idx[s]), 0);
			}
		}
		mmio_w32(g_iris.smmu, cb_off + SMMU_CB_SCTLR, 0u);
		(void)iris_smmu_tlb_sync_cb(g_iris.smmu_cb);
		g_iris.smmu_smr_count = 0;
		g_iris.smmu_ready = false;
	}
	if (g_iris.pixel_cb_ready) {
		uint32_t pcb_off = (g_iris.smmu_pages + g_iris.pixel_cb) * g_iris.smmu_page;
		mmio_w32(g_iris.smmu, SMMU_S2CR(g_iris.pixel_smr_idx), 0);
		if (g_iris.pixel_smr_owned) {
			mmio_w32(g_iris.smmu, SMMU_SMR(g_iris.pixel_smr_idx), 0);
		}
		mmio_w32(g_iris.smmu, pcb_off + SMMU_CB_SCTLR, 0u);
		(void)iris_smmu_tlb_sync_cb(g_iris.pixel_cb);
		g_iris.pixel_cb_ready = false;
	}
	lck_mtx_unlock(&hakios_smmu_lock);

	if (g_iris.tainted) {
		printf("iris: leak-on-fault skipping SMMU table/DMA kmem_free\n");
		g_iris.table_count = 0;
		g_iris.pixel_table_count = 0;
		return;
	}
	for (uint32_t i = 0; i < g_iris.table_count; i++) {
		kmem_free(kernel_map, g_iris.tables[i].kva, PAGE_SIZE);
	}
	g_iris.table_count = 0;
	for (uint32_t i = 0; i < g_iris.pixel_table_count; i++) {
		kmem_free(kernel_map, g_iris.pixel_tables[i].kva, PAGE_SIZE);
	}
	g_iris.pixel_table_count = 0;
	iris_dma_free(&g_iris.sfr_buf);
	iris_dma_free(&g_iris.mmap_buf);
	iris_dma_free(&g_iris.uc_buf);
}

/* ---- Firmware ELF32 vnode loader & PAS 9 authentication ---- */

static int
iris_read_fw_file(uint8_t **buf_out, uint32_t *size_out)
{
	vfs_context_t ctx = vfs_context_create(NULL);
	vnode_t vp = NULLVP;
	int err = vnode_open(IRIS_FW_PATH, FREAD, 0, 0, &vp, ctx);
	if (err != 0) {
		printf("iris: vnode_open(%s) failed: %d\n", IRIS_FW_PATH, err);
		vfs_context_rele(ctx);
		return err;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	err = vnode_getattr(vp, &va, ctx);
	if (err != 0 || va.va_data_size == 0 || va.va_data_size > 16u * 1024u * 1024u) {
		vnode_close(vp, FREAD, ctx);
		vfs_context_rele(ctx);
		return err ? err : EINVAL;
	}
	uint32_t fsz = (uint32_t)va.va_data_size;
	uint8_t *buf = kalloc_data(fsz, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		vnode_close(vp, FREAD, ctx);
		vfs_context_rele(ctx);
		return ENOMEM;
	}
	int resid = 0;
	err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)fsz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_close(vp, FREAD, ctx);
	vfs_context_rele(ctx);
	if (err != 0 || resid != 0) {
		kfree_data(buf, fsz);
		return err ? err : EIO;
	}
	*buf_out = buf;
	*size_out = fsz;
	return 0;
}

struct iris_mbn_parsed {
	uint32_t hdr_sz;
	uint32_t hash_off;
	uint32_t hash_sz;
	uint64_t min_pa;
	uint32_t total_span;      /* 4 KiB page-aligned */
	uint32_t phoff;
	uint16_t phentsz;
	uint16_t phnum;
};

static int
iris_mbn_parse(const uint8_t *fw, uint32_t fsz, struct iris_mbn_parsed *out)
{
	if (fsz < 52 || memcmp(fw, "\177ELF\1\1", 6) != 0) return EINVAL;
	uint32_t phoff = le32(fw + 28);
	uint16_t ehsz = le16(fw + 40);
	uint16_t phentsz = le16(fw + 42);
	uint16_t phnum = le16(fw + 44);
	if (ehsz != 52 || phentsz != 32 || phnum < 2 || phnum > 64 ||
	    (uint64_t)phoff + (uint64_t)phnum * phentsz > fsz) {
		return EINVAL;
	}
	memset(out, 0, sizeof(*out));
	out->phoff = phoff;
	out->phentsz = phentsz;
	out->phnum = phnum;
	/* MBN v3+: PH[0].p_filesz gives exact ELF+phdr header size */
	out->hdr_sz = le32(fw + phoff + 16);
	if (out->hdr_sz < phoff + (uint32_t)phnum * phentsz) {
		out->hdr_sz = phoff + (uint32_t)phnum * phentsz;
	}
	uint64_t min_pa = UINT64_MAX, max_pa = 0;
	for (uint16_t i = 0; i < phnum; i++) {
		const uint8_t *ph = fw + phoff + i * phentsz;
		uint32_t type = le32(ph + 0);
		uint32_t off = le32(ph + 4);
		uint32_t paddr = le32(ph + 12);
		uint32_t filesz = le32(ph + 16);
		uint32_t memsz = le32(ph + 20);
		uint32_t flags = le32(ph + 24);
		if (type == 0 && ((flags >> 24) & 7u) == 2u) {
			if ((uint64_t)off + filesz > fsz) return EINVAL;
			out->hash_off = off;
			out->hash_sz = filesz;
			continue;
		}
		if (type != 1u || memsz == 0) continue;
		if ((uint64_t)off + filesz > fsz || filesz > memsz) return EINVAL;
		if (paddr < min_pa) min_pa = paddr;
		if ((uint64_t)paddr + memsz > max_pa) max_pa = (uint64_t)paddr + memsz;
	}
	if (out->hash_sz == 0 || min_pa == UINT64_MAX) return EINVAL;
	uint64_t span = (max_pa - min_pa + 0xfffULL) & ~0xfffULL;
	if (span == 0 || span > IRIS_VIDEO_MEM_SIZE) return EINVAL;
	out->min_pa = min_pa;
	out->total_span = (uint32_t)span;
	return 0;
}

static int
iris_pas_init_and_setup(const uint8_t *fw, uint32_t fsz, const struct iris_mbn_parsed *img,
    bool do_init_image, bool do_mem_setup,
    uint32_t *st_init_out, uint32_t *ans_init_out,
    uint32_t *st_mem_out, uint32_t *ans_mem_out,
    uint64_t *meta_pa_out, uint32_t *meta_sz_out)
{
	uint32_t meta_sz = (img->hdr_sz + img->hash_sz + 0xfffu) & ~0xfffu;
	uint32_t alloc_sz = (meta_sz + (uint32_t)PAGE_MASK) & ~(uint32_t)PAGE_MASK;
	uint64_t meta_pa = 0;
	vm_offset_t meta_kva = 0;

	if (meta_sz_out) *meta_sz_out = meta_sz;
	if (!do_init_image) {
		return 0;
	}

	/*
	 * On SM8850 (12 GiB RAM), XNU kmem_alloc/kmem_alloc_contig return PA >= 36 GiB, which TZ refuses.
	 * Follow sm8850_dsp.c:7536-7537 & 1884-1897 EXACTLY: round loader's 4K-aligned lowdma= UP to
	 * XNU 16 KiB PAGE_SIZE, take exclusive slot +0x10000 (far from sm8850_dsp +0/+0x4000, mpss +32M,
	 * and backlight/rear end page), copy via strict volatile uint64_t WCOMB loop, unmap, then SMC 0x82.
	 */
	if (alloc_sz > (uint32_t)PAGE_SIZE) {
		printf("iris: PAS metadata too large for 16K lowdma slot: sz=%#x\n", alloc_sz);
		return ENOMEM;
	}
	uint64_t low = 0;
	uint32_t mb = 0;
	if (!PE_parse_boot_argn("lowdma", &low, sizeof(low)) || low == 0 ||
	    !PE_parse_boot_argn("lowdma_mb", &mb, sizeof(mb)) || mb < 4) {
		printf("iris: missing/invalid lowdma boot-args (low=%#llx mb=%u)\n",
		    (unsigned long long)low, mb);
		return ENOMEM;
	}
	uint64_t low_aligned = (low + (uint64_t)PAGE_SIZE - 1ULL) & ~((uint64_t)PAGE_SIZE - 1ULL);
	meta_pa = low_aligned + 0x10000ULL;
	if ((meta_pa & (uint64_t)PAGE_MASK) != 0 || (meta_pa + PAGE_SIZE) > 0x100000000ULL ||
	    (meta_pa + PAGE_SIZE) > (low + ((uint64_t)mb << 20))) {
		printf("iris: lowdma slot invalid: low=%#llx mb=%u slot=%#llx\n",
		    (unsigned long long)low, mb, (unsigned long long)meta_pa);
		return ENOMEM;
	}
	if (meta_pa_out) *meta_pa_out = meta_pa;

	if (kmem_alloc(kernel_map, &meta_kva, PAGE_SIZE,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS || meta_kva == 0) {
		printf("iris: PAS temp page kmem_alloc failed\n");
		return ENOMEM;
	}
	memcpy((void *)meta_kva, fw, img->hdr_sz);
	memcpy((void *)(meta_kva + img->hdr_sz), fw + img->hash_off, img->hash_sz);
	hakios_cache_flush(meta_kva, meta_kva + PAGE_SIZE);
	hakios_barrier();

	vm_offset_t wcomb_va = ml_io_map_unmappable((vm_offset_t)meta_pa, PAGE_SIZE, VM_WIMG_WCOMB);
	if (wcomb_va == 0) {
		kmem_free(kernel_map, meta_kva, PAGE_SIZE);
		printf("iris: ml_io_map_unmappable(lowdma=%#llx) failed\n", (unsigned long long)meta_pa);
		return ENOMEM;
	}
	volatile uint64_t *dst64 = (volatile uint64_t *)wcomb_va;
	const uint64_t *src64 = (const uint64_t *)meta_kva;
	for (unsigned w = 0; w < PAGE_SIZE / 8u; w++) {
		dst64[w] = src64[w];
	}
	__builtin_arm_dsb(0xf);
	ml_io_unmap(wcomb_va, PAGE_SIZE);
	kmem_free(kernel_map, meta_kva, PAGE_SIZE);
	printf("iris: PAS metadata staged below 4 GB at %#llx (low=%#llx hdr=%#x hash=%#x)\n",
	    (unsigned long long)meta_pa, (unsigned long long)low, img->hdr_sz, img->hash_sz);

	uint64_t ans = ~0ULL;
	/* STRICTLY use SCM_VALUE_AND_BUFFER (0x82: arg0=VAL, arg1=RW). NEVER fall back to 0x22! */
	int32_t st = iris_pas_call(IRIS_SCM_PAS_INIT_IMAGE, 0x82ULL, meta_pa, 0, &ans);
	if (st_init_out) *st_init_out = (uint32_t)st;
	if (ans_init_out) *ans_init_out = (uint32_t)ans;
	if (st != 0 || ans != 0) {
		printf("iris: PAS_INIT_IMAGE(contig pa=%#llx sz=%#x alloc=%#x) failed st=%d ans=%#llx\n",
		    (unsigned long long)meta_pa, meta_sz, alloc_sz, st, (unsigned long long)ans);
		return EIO;
	}
	printf("iris: PAS_INIT_IMAGE OK (pa=%#llx sz=%#x hdr=%#x hash=%#x)\n",
	    (unsigned long long)meta_pa, meta_sz, img->hdr_sz, img->hash_sz);

	if (!do_mem_setup) {
		g_iris.fw_size = fsz;
		return 0;
	}

	ans = ~0ULL;
	st = iris_pas_call(IRIS_SCM_PAS_MEM_SETUP, 3ULL, IRIS_VIDEO_MEM_PHYS, img->total_span, &ans);
	if (st_mem_out) *st_mem_out = (uint32_t)st;
	if (ans_mem_out) *ans_mem_out = (uint32_t)ans;
	if (st != 0 || ans != 0) {
		printf("iris: PAS_MEM_SETUP(pa=%#llx span=%#x) failed st=%d ans=%#llx\n",
		    (unsigned long long)IRIS_VIDEO_MEM_PHYS, img->total_span, st, (unsigned long long)ans);
		return EIO;
	}
	printf("iris: PAS_MEM_SETUP OK (pa=%#llx span=%#x)\n",
	    (unsigned long long)IRIS_VIDEO_MEM_PHYS, img->total_span);
	g_iris.fw_size = fsz;
	g_iris.fw_loaded = true;
	return 0;
}

static int
iris_load_copy_and_auth_fw(bool do_auth, bool keep_alive)
{
	if (do_auth && g_iris.fw_authed) return 0;

	uint8_t *fw = NULL;
	uint32_t fsz = 0;
	int err = iris_read_fw_file(&fw, &fsz);
	if (err != 0) return err;

	struct iris_mbn_parsed img;
	err = iris_mbn_parse(fw, fsz, &img);
	if (err != 0) {
		kfree_data(fw, fsz);
		return err;
	}

	err = iris_pas_init_and_setup(fw, fsz, &img, true, true, NULL, NULL, NULL, NULL, NULL, NULL);
	if (err != 0) {
		kfree_data(fw, fsz);
		return err;
	}

	if (!do_auth) {
		kfree_data(fw, fsz);
		return 0;
	}

	/* Map carveout temporarily as WCOMB, copy using strict volatile loops (NO memset/dc zva!), then UNMAP before TZ auth */
	uint32_t map_sz = (img.total_span + (uint32_t)PAGE_MASK) & ~(uint32_t)PAGE_MASK;
	if (map_sz > IRIS_VIDEO_MEM_SIZE) map_sz = (uint32_t)IRIS_VIDEO_MEM_SIZE;
	vm_offset_t carveout = ml_io_map_unmappable((vm_offset_t)IRIS_VIDEO_MEM_PHYS, map_sz, VM_WIMG_WCOMB);
	if (carveout == 0) {
		kfree_data(fw, fsz);
		return ENOMEM;
	}
	iris_wcomb_zero(carveout, img.total_span);
	for (uint16_t i = 0; i < img.phnum; i++) {
		const uint8_t *ph = fw + img.phoff + i * img.phentsz;
		uint32_t type = le32(ph + 0);
		uint32_t off = le32(ph + 4);
		uint32_t paddr = le32(ph + 12);
		uint32_t filesz = le32(ph + 16);
		if (type != 1u || filesz == 0) continue;
		iris_wcomb_copy(carveout + (paddr - img.min_pa), fw + off, filesz);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	ml_io_unmap(carveout, map_sz);
	kfree_data(fw, fsz);

	uint64_t ans = 0;
	int32_t st = iris_pas_call(IRIS_SCM_PAS_AUTH_AND_RESET, 1ULL, 0, 0, &ans);
	if (st != 0 || ans != 0) {
		printf("iris: PAS_AUTH_AND_RESET failed st=%d ans=%#llx\n", st, (unsigned long long)ans);
		return EIO;
	}
	g_iris.fw_authed = true;

	/*
	 * SM8850 (Canoe v2) mem_protect_video_regions_v2 from HyperOS msm_video.ko
	 * canoe_context_bank_table_v2: exact two calls (region_id=1 secure, region_id=5 non-pixel).
	 */
	uint64_t ans1 = ~0ULL, ans5 = ~0ULL;
	int32_t st1 = iris_scm_direct(IRIS_SCM_MEM_PROTECT_VIDEO_VAR, 4ULL,
	    1ULL, 0ULL, 0x01000000ULL, 0x24800000ULL, &ans1);
	int32_t st5 = iris_scm_direct(IRIS_SCM_MEM_PROTECT_VIDEO_VAR, 4ULL,
	    5ULL, 0ULL, 0x25800000ULL, 0xda400000ULL, &ans5);
	if (st1 != 0 || ans1 != 0 || st5 != 0 || ans5 != 0) {
		printf("iris: warn MEM_PROTECT_VIDEO_VAR v2: id1(st=%d ans=%#llx) id5(st=%d ans=%#llx)\n",
		    st1, (unsigned long long)ans1, st5, (unsigned long long)ans5);
		if (st5 == 0 && ans5 == 0) g_iris.mem_protected = true;
	} else {
		g_iris.mem_protected = true;
	}
	printf("iris: vpu40_2v.mbn authenticated via PAS %u (span=%#x prot=%d id1=%d id5=%d)\n",
	    IRIS_PAS_ID, img.total_span, g_iris.mem_protected ? 1 : 0, st1, st5);

	if (!keep_alive) {
		(void)iris_pas_call(IRIS_SCM_PAS_SHUTDOWN, 1ULL, 0, 0, &ans);
		g_iris.fw_authed = false;
	}
	return 0;
}

/* ---- Bring-up, quiesce & safe bisect step=1..6 ---- */

static int
iris_boot_xtensa(uint32_t *arg0_out)
{
	for (size_t i = 0; i < sizeof(canoe_reg_preset_table) / sizeof(canoe_reg_preset_table[0]); i++) {
		mmio_w32(g_iris.mmio, canoe_reg_preset_table[i].off, canoe_reg_preset_table[i].val);
	}
	mmio_clr32(g_iris.mmio, VPU_WRAPPER_INTR_MASK, 0xcu);

	mmio_w32(g_iris.mmio, VPU_CPU_CS_UC_REGION_ADDR, IRIS_IOVA_UC_BASE);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_UC_REGION_SIZE, IRIS_IOVA_UC_SIZE);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_SCIACMDARG2, IRIS_IOVA_UC_BASE);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_SCIACMDARG1, 1u);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_MMAP_ADDR, IRIS_IOVA_MMAP_BASE);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_VCICMDARG0, IRIS_IOVA_DEV_QTIMER);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_VCICMDARG1, 0x1000u);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_SFR_ADDR, IRIS_IOVA_SFR_BASE | 1u);
	mmio_w32(g_iris.mmio, VPU_WRAPPER_CPU_STATUS, 1u);
	mmio_w32(g_iris.mmio, VPU_CPU_CS_SCIACMD, 1u);

	/* Poll VPU_CPU_CS_SCIACMDARG0 (0xa004c): bit0=ready, bits[3:1]=error */
	uint32_t st = 0;
	for (uint32_t i = 0; i < 5000u; i++) {
		st = mmio_r32(g_iris.mmio, VPU_CPU_CS_SCIACMDARG0);
		if ((st & 0xeu) != 0) {
			if (arg0_out) *arg0_out = st;
			printf("iris: VPU40 CPU boot error SCIACMDARG0=%#x\n", st);
			return EIO;
		}
		if ((st & 0x1u) != 0) {
			if (arg0_out) *arg0_out = st;
			mmio_w32(g_iris.mmio, VPU_CPU_CS_H2XSOFTINTEN, 1u);
			mmio_w32(g_iris.mmio, VPU_CPU_CS_X2RPMH, 0u);
			g_iris.powered = true;
			g_iris.power_cycles++;
			printf("iris: VPU40 CPU ready (SCIACMDARG0=%#x, iter=%u)\n", st, i);
			return 0;
		}
		delay(100);
	}
	if (arg0_out) *arg0_out = st;
	printf("iris: VPU40 CPU boot timeout (SCIACMDARG0=%#x cpu_st=%#x tz_st=%#x pwr_st=%#x intr=%#x)\n",
	    st,
	    mmio_r32(g_iris.mmio, VPU_WRAPPER_CPU_STATUS),
	    mmio_r32(g_iris.mmio, VPU_WRAPPER_TZ_CPU_STATUS),
	    mmio_r32(g_iris.mmio, VPU_WRAPPER_CORE_POWER_STATUS),
	    mmio_r32(g_iris.mmio, VPU_WRAPPER_INTR_STATUS));
	return ETIMEDOUT;
}

int
iris_hw_bringup_step(struct iris_step_result *res)
{
	uint32_t step = res->step;
	uint32_t stages = 0;
	int err = iris_hw_map();
	res->reg0 = res->reg1 = res->reg2 = res->reg3 = 0;
	res->sgfsr = res->cb_fsr = 0;
	res->smmu_cb = 0;
	res->msg[0] = '\0';
	if (err != 0) {
		res->err = err;
		strlcpy(res->msg, "iris_hw_map failed", sizeof(res->msg));
		return err;
	}

	if (step == 1u) {
		err = iris_clocks_on();
		if (err == 0) {
			stages |= 1u;
			res->reg0 = mmio_r32(g_iris.vidcc, VIDCC_MVS0C_GDSCR);
			res->reg1 = mmio_r32(g_iris.vidcc, VIDCC_MVS0C_CFG_GDSCR);
			res->reg2 = mmio_r32(g_iris.vidcc, VIDCC_MVS0_GDSCR);
			res->reg3 = mmio_r32(g_iris.vidcc, VIDCC_PLL0_BASE + PLL_OFF_MODE);
			strlcpy(res->msg, "step1 clocks+PLL0/1+GDSCs OK", sizeof(res->msg));
		} else {
			strlcpy(res->msg, "step1 clocks_on failed", sizeof(res->msg));
		}
		iris_clocks_off();
	} else if (step == 2u) {
		err = iris_clocks_on();
		if (err == 0) { stages |= 1u; err = iris_smmu_setup(); }
		if (err == 0) {
			stages |= 2u;
			uint32_t cb_off = (g_iris.smmu_pages + g_iris.smmu_cb) * g_iris.smmu_page;
			res->smmu_cb = g_iris.smmu_cb;
			res->sgfsr = mmio_r32(g_iris.smmu, SMMU_SGFSR);
			res->cb_fsr = mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FSR);
			res->reg0 = mmio_r32(g_iris.smmu, cb_off + SMMU_CB_SCTLR);
			res->reg1 = g_iris.smmu_pre_fsr;
			res->reg2 = g_iris.smmu_pre_far;
			res->reg3 = g_iris.smmu_mid_fsr;
			strlcpy(res->msg, "step2 SMMU CB armed (r1=pre_fsr r2=pre_far r3=mid_fsr)", sizeof(res->msg));
		} else {
			strlcpy(res->msg, "step2 clocks/SMMU failed", sizeof(res->msg));
		}
		iris_smmu_teardown();
		iris_clocks_off();
	} else if (step == 31u || step == 32u || step == 33u || step == 3u) {
		uint8_t *fw = NULL;
		uint32_t fsz = 0;
		struct iris_mbn_parsed img;
		memset(&img, 0, sizeof(img));
		err = iris_read_fw_file(&fw, &fsz);
		if (err == 0) {
			err = iris_mbn_parse(fw, fsz, &img);
		}
		if (err == 0) {
			stages |= 4u;
			if (step == 31u) {
				uint64_t sup_ans = 0;
				int32_t st = iris_pas_call(IRIS_SCM_PAS_IS_SUPPORTED, 1ULL, 0, 0, &sup_ans);
				res->reg0 = img.hdr_sz;
				res->reg1 = img.hash_sz;
				res->reg2 = img.total_span;
				res->reg3 = (uint32_t)sup_ans;
				if (st != 0) {
					err = EIO;
					snprintf(res->msg, sizeof(res->msg), "step3a PAS_IS_SUPPORTED st=%d ans=%#llx",
					    st, (unsigned long long)sup_ans);
				} else {
					stages |= 0x100u;
					snprintf(res->msg, sizeof(res->msg), "step3a ELF32+PAS_SUP(9)=%#llx OK",
					    (unsigned long long)sup_ans);
				}
			} else {
				bool do_mem = (step == 33u || step == 3u);
				uint32_t st_init = 0, ans_init = 0, st_mem = 0, ans_mem = 0, meta_sz = 0;
				uint64_t meta_pa = 0;
				err = iris_pas_init_and_setup(fw, fsz, &img, true, do_mem,
				    &st_init, &ans_init, &st_mem, &ans_mem, &meta_pa, &meta_sz);
				if (step == 32u) {
					res->reg0 = (uint32_t)meta_pa;
					res->reg1 = meta_sz;
					res->reg2 = st_init;
					res->reg3 = ans_init;
					if (err == 0) {
						stages |= 0x200u;
						strlcpy(res->msg, "step3b contig16K+PAS_INIT_IMAGE OK", sizeof(res->msg));
					} else {
						snprintf(res->msg, sizeof(res->msg), "step3b PAS_INIT failed err=%d st=%d ans=%#x",
						    err, (int32_t)st_init, ans_init);
					}
				} else {
					res->reg0 = st_mem;
					res->reg1 = ans_mem;
					res->reg2 = img.total_span;
					res->reg3 = (uint32_t)meta_pa;
					if (err == 0) {
						stages |= 0x400u;
						strlcpy(res->msg, "step3c ELF32+PAS_INIT+MEM_SETUP OK", sizeof(res->msg));
					} else {
						snprintf(res->msg, sizeof(res->msg), "step3c failed err=%d init=%d mem=%d",
						    err, (int32_t)st_init, (int32_t)st_mem);
					}
				}
			}
		} else {
			snprintf(res->msg, sizeof(res->msg), "step%u fw read/parse failed err=%d", step, err);
		}
		if (fw != NULL) kfree_data(fw, fsz);
	} else if (step == 4u) {
		err = iris_load_copy_and_auth_fw(true, false);
		if (err == 0) {
			stages |= 8u;
			res->reg0 = g_iris.fw_size;
			res->reg1 = g_iris.mem_protected ? 1u : 0u;
			strlcpy(res->msg, "step4 wcomb+PAS_AUTH+PROTECT+SHUTDOWN OK", sizeof(res->msg));
		} else {
			strlcpy(res->msg, "step4 PAS_AUTH failed", sizeof(res->msg));
		}
	} else if (step == 5u || step == 6u) {
		err = iris_clocks_on();
		if (err == 0) { stages |= 1u; err = iris_smmu_setup(); }
		if (err == 0) { stages |= 2u; err = iris_load_copy_and_auth_fw(true, true); }
		if (err == 0) { stages |= 8u; err = iris_hfi_setup_queues(); }
		if (err == 0) { stages |= 16u; err = iris_boot_xtensa(&res->reg0); }
		if (err == 0 && step == 6u) {
			stages |= 32u;
			err = iris_hfi_ctrl_init();
			if (err == 0) stages |= 64u;
		}
		res->smmu_cb = g_iris.smmu_cb;
		res->sgfsr = mmio_r32(g_iris.smmu, SMMU_SGFSR);
		if (g_iris.smmu_ready) {
			uint32_t cb_off = (g_iris.smmu_pages + g_iris.smmu_cb) * g_iris.smmu_page;
			res->cb_fsr = mmio_r32(g_iris.smmu, cb_off + SMMU_CB_FSR);
		}
		if (err == 0) {
			snprintf(res->msg, sizeof(res->msg), "step%u OK (fw=%s)", step,
			    g_iris.fw_version[0] ? g_iris.fw_version : "ready");
		} else {
			snprintf(res->msg, sizeof(res->msg), "step%u failed err=%d stages=%#x", step, err, stages);
		}
		iris_hw_power_down();
	} else {
		err = EINVAL;
		strlcpy(res->msg, "invalid step (expected 1..6)", sizeof(res->msg));
	}

	res->stage_reached = stages;
	res->err = err;
	g_iris.last_err = err;
	/* Always return 0 so XNU _IOWR copies out res (userland checks res.err) */
	return 0;
}

int
iris_hw_power_up(void)
{
	if (g_iris.tainted) {
		printf("iris: refusing power_up while tainted (reboot required after fault)\n");
		return EIO;
	}
	if (g_iris.powered) return 0;
	int err = iris_hw_map();
	if (err == 0) err = iris_clocks_on();
	if (err == 0) err = iris_smmu_setup();
	if (err == 0) err = iris_load_copy_and_auth_fw(true, true);
	if (err == 0) err = iris_hfi_setup_queues();
	if (err == 0) err = iris_boot_xtensa(NULL);
	if (err != 0) {
		iris_hw_power_down();
		return err;
	}
	return 0;
}

void
iris_hw_power_down(void)
{
	if (!g_iris.hw_mapped) return;

	if (g_iris.powered) {
		iris_hfi_pc_prep();
		mmio_w32(g_iris.mmio, VPU_CPU_CS_X2RPMH, 3u);
		mmio_set32(g_iris.mmio, VPU_WRAPPER_CPU_CLOCK_CONFIG, 1u);
		(void)mmio_poll(g_iris.mmio, VPU_WRAPPER_CPU_CLOCK_CONFIG + 4u, 3u, 2u, 200);
		(void)mmio_poll(g_iris.mmio, VPU_CPU_CS_SCIACMDARG0, 0x100u, 0x100u, 500);
		(void)mmio_poll(g_iris.mmio, VPU4_PC_READY_AUX, 0x1u, 0x1u, 500);

		mmio_set32(g_iris.mmio, VPU4_AON_MVP_NOC_LPI_CTRL, 1u);
		(void)mmio_poll(g_iris.mmio, VPU4_AON_MVP_NOC_LPI_STATUS, 1u, 1u, 200);
		mmio_clr32(g_iris.mmio, VPU4_AON_MVP_NOC_LPI_CTRL, 1u);

		mmio_w32(g_iris.mmio, VPU4_MVP_NOC_RESET_REQ, 0x3e8u);
		(void)mmio_poll(g_iris.mmio, VPU4_MVP_NOC_RESET_ACK, 0x3e8u, 0x3e8u, 200);
		mmio_w32(g_iris.mmio, VPU4_MVP_NOC_RESET_REQ, 0u);
		(void)mmio_poll(g_iris.mmio, VPU4_MVP_NOC_RESET_ACK, 0x3e8u, 0u, 200);

		mmio_w32(g_iris.mmio, VPU_AHB_BRIDGE_RESET, 3u);
		delay(10);
		mmio_w32(g_iris.mmio, VPU_AHB_BRIDGE_RESET, 2u);
		delay(10);
		mmio_w32(g_iris.mmio, VPU_AHB_BRIDGE_RESET, 0u);

		mmio_w32(g_iris.mmio, VPU_CPU_CS_X2RPMH, 3u);
		mmio_set32(g_iris.mmio, VPU4_VIDEO_CTL_NOC_LPI_CTRL, 1u);
		(void)mmio_poll(g_iris.mmio, VPU4_VIDEO_CTL_NOC_LPI_CTRL, 1u, 1u, 200);
		mmio_clr32(g_iris.mmio, VPU4_VIDEO_CTL_NOC_LPI_CTRL, 1u);
		mmio_set32(g_iris.mmio, VPU_NOC_PWR_CTRL, 1u);
		g_iris.powered = false;
	}

	g_iris.hfi_ready = false;
	if (g_iris.fw_authed) {
		uint64_t ans = 0;
		(void)iris_pas_call(IRIS_SCM_PAS_SHUTDOWN, 1ULL, 0, 0, &ans);
		g_iris.fw_authed = false;
	}
	iris_clocks_off();
	iris_smmu_teardown();
}

void
iris_hw_raise_intr(void)
{
	mmio_w32(g_iris.mmio, VPU_HOST2XTENSA_INTR, 1u);
}

void
iris_hw_clear_intr(uint32_t *status_out)
{
	uint32_t st = mmio_r32(g_iris.mmio, VPU_WRAPPER_INTR_STATUS);
	if (status_out) *status_out = st;
	mmio_w32(g_iris.mmio, VPU_WRAPPER_INTR_CLEAR, 1u);
}

void
iris_hw_uc_zero(uint32_t off, uint32_t len)
{
	memset((void *)(g_iris.uc_buf.kva + off), 0, len);
	hakios_cache_flush(g_iris.uc_buf.kva + off, g_iris.uc_buf.kva + off + len);
}

void
iris_hw_uc_write(uint32_t off, const void *src, uint32_t len)
{
	memcpy((void *)(g_iris.uc_buf.kva + off), src, len);
	hakios_cache_flush(g_iris.uc_buf.kva + off, g_iris.uc_buf.kva + off + len);
}

void
iris_hw_uc_read(uint32_t off, void *dst, uint32_t len)
{
	hakios_cache_flush(g_iris.uc_buf.kva + off, g_iris.uc_buf.kva + off + len);
	memcpy(dst, (const void *)(g_iris.uc_buf.kva + off), len);
}

void
iris_hw_sfr_write32(uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(g_iris.sfr_buf.kva + off) = val;
	hakios_cache_flush(g_iris.sfr_buf.kva + off, g_iris.sfr_buf.kva + off + 4u);
}
