/* SPDX-License-Identifier: MIT */
/*
 * Host unit test for SM8850 (popsicle) read-only QTEE / SMCInvoke core:
 *   - Verified SMC64 function IDs, counts packing, and ShmBridge arg packing
 *   - goodix_us2 / gfus_v1 64-byte QSEECom_send_modified_cmd envelope
 *   - Read-only TIME listener (0x302..0x306) & hard-blocked RPMB/FS/GPFS listeners
 *   - Split-MBN ELF64 measurement & assembly (including overlapping PT_DYNAMIC / PT_GNU_RELRO)
 *   - Optional live-file offline check: pass --gfus-dir <path-to-image-dir>
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/board/qtee_sm8850_core.h"

static void
test_constants_and_shm_pack(void)
{
	/* Verified against popsicle qcom-scm.ko & smcinvoke_dlkm.ko */
	assert(QTEE8_SMC_SHM_ENABLE == 0x42000c1cULL);
	assert(QTEE8_SMC_SHM_DELETE == 0x42000c1dULL);
	assert(QTEE8_SMC_SHM_CREATE == 0x42000c1eULL);
	assert(QTEE8_SMC_REGISTER_LOG_BUF == 0x72000106ULL);
	assert(QTEE8_SMC_INVOKE_LEGACY == 0x72000600ULL);
	assert(QTEE8_SMC_CB_RSP == 0x72000601ULL);
	assert(QTEE8_SMC_INVOKE == 0x72000602ULL);
	assert(QTEE8_SMC_INVOKE_ACK_DB == 0x72000606ULL);
	assert(QTEE8_SMC_WAITQ_GET == 0x42002403ULL);
	assert(QTEE8_SMC_WAITQ_GET_FAST == 0xc2002403ULL);
	assert(QTEE8_UID_COMPAT_APPLOADER == 0x7au);

	assert(QTEE8_COUNTS_PACK(1, 0, 1, 1) == 0x1101u);
	assert(QTEE8_COUNTS_PACK(1, 1, 0, 1) == 0x1011u);
	assert(QTEE8_COUNTS_PACK(4, 2, 4, 0) == 0x0424u);

	uint32_t lh = QTEE8_HANDLE_MAKE_LOCAL(QTEE8_CBOBJ_SRVR_ID, 3u);
	assert(QTEE8_HANDLE_IS_LOCAL(lh));
	assert(QTEE8_HANDLE_SRVR(lh) == QTEE8_CBOBJ_SRVR_ID);
	assert(QTEE8_HANDLE_OBJID(lh) == 3u);

	uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0;
	qtee8_shm_pack_create(0x88000000ULL, 0x20000u, 1, &a0, &a1, &a2, &a3);
	assert(a0 == 0x88000000ULL && a1 == 0x88000006ULL);
	assert(a2 == (0x20000ULL | 0x2ULL | (6ULL << 2)) && a3 == 0ULL);

	qtee8_shm_pack_create(0x88000000ULL, 0x20000u, 2, &a0, &a1, &a2, &a3);
	assert(a0 == 0x88000006ULL && a1 == 0x88000006ULL);
	assert(a2 == (0x20000ULL | (1ULL << 9)) && a3 == QTEE8_VMID_HLOS);
}

static void
test_gf_envelope(void)
{
	uint8_t env[GF_QSEE_ENVELOPE_SIZE];
	assert(sizeof(struct gf_qsee_envelope) == GF_QSEE_ENVELOPE_SIZE);
	assert(sizeof(struct gf_cmd_hdr) == 12u);

	qtee8_gf_envelope_encode(env, 64u, 7u, 1798424000000ULL, 0u, 0xdeadbeefu, 4096u);
	assert(qtee8_rd_u32(env + 0x00) == 0u);
	assert(qtee8_rd_u32(env + 0x04) == 0u);
	assert(qtee8_rd_u32(env + 0x08) == 64u);
	assert(qtee8_rd_u32(env + 0x0c) == 7u);
	assert(qtee8_rd_u64(env + 0x10) == 1798424000000ULL);
	assert(qtee8_rd_u32(env + 0x18) == 0u);
	assert(qtee8_rd_u32(env + 0x20) == 0xdeadbeefu);
	assert(qtee8_rd_u32(env + 0x28) == 4096u);

	/* Simulate TA writing GF_ERROR_MODULE_NOT_INITED (1003) at +0x1c */
	qtee8_wr_u32(env + 0x1c, GF_ERROR_MODULE_NOT_INITED);
	assert(qtee8_gf_envelope_error(env) == 1003u);

	assert(qtee8_gf_envelope_valid(12u, 4096u, 0u));
	assert(!qtee8_gf_envelope_valid(8u, 4096u, 0u));
	assert(!qtee8_gf_envelope_valid(5000u, 4096u, 0u));
	assert(!qtee8_gf_envelope_valid(1024u, 4096u, 1u));
	assert(qtee8_gf_envelope_valid(1024u, 1024u + 0x8000u, 1u));
}

static void
test_ro_listeners(void)
{
	uint8_t buf[512];
	struct qtee8_ro_stats st;
	memset(&st, 0, sizeof(st));

	/* TIME 0x302..0x306 */
	uint64_t sec = 1798416000ULL; /* 2026-12-28 00:00:00 UTC */
	uint32_t nsec = 456000000u;

	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 0x302u);
	qtee8_dispatch_time_ro(buf, sizeof(buf), sec, nsec, &st);
	assert(qtee8_rd_u32(buf + 4) == (uint32_t)sec && (int32_t)qtee8_rd_u32(buf + 12) == 0);

	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 0x303u);
	qtee8_dispatch_time_ro(buf, sizeof(buf), sec, nsec, &st);
	assert((int32_t)qtee8_rd_u32(buf + 24) == 126); /* 2026 - 1900 */
	assert((int32_t)qtee8_rd_u32(buf + 20) == 11);  /* December */
	assert((int32_t)qtee8_rd_u32(buf + 16) == 28);  /* day 28 */
	assert((int32_t)qtee8_rd_u32(buf + 40) == 0);

	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 0x304u);
	qtee8_dispatch_time_ro(buf, sizeof(buf), sec, nsec, &st);
	assert(qtee8_rd_u64(buf + 4) == sec * 1000ULL + 456ULL);

	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 0x305u);
	qtee8_dispatch_time_ro(buf, sizeof(buf), sec, nsec, &st);
	assert(qtee8_rd_u32(buf + 4) == (uint32_t)sec && qtee8_rd_u32(buf + 8) == nsec);

	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 0x306u);
	qtee8_dispatch_time_ro(buf, sizeof(buf), sec, nsec, &st);
	assert((int32_t)qtee8_rd_u32(buf + 4) == 0);
	assert(st.time_ops == 5u);

	/* RPMB: INIT(257), READ(258), WRITE(259) all hard-blocked */
	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 257u);
	qtee8_dispatch_rpmb_ro_block(buf, sizeof(buf), &st);
	assert((int32_t)qtee8_rd_u32(buf + 8) == -1 && qtee8_rd_u32(buf + 12) == 0u);

	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 259u);
	qtee8_dispatch_rpmb_ro_block(buf, sizeof(buf), &st);
	assert((int32_t)qtee8_rd_u32(buf + 4) == -1);
	assert(st.rpmb_blocked == 2u);

	/* FS & GPFS: open(514), fstat(526), opendir(537), readdir(538) all hard-blocked */
	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 514u);
	qtee8_dispatch_fs_ro_block(buf, sizeof(buf), false, &st);
	assert((int32_t)qtee8_rd_u32(buf + 4) == -1);

	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 526u);
	qtee8_dispatch_fs_ro_block(buf, sizeof(buf), false, &st);
	assert((int32_t)qtee8_rd_u32(buf + 100) == -1);

	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 537u);
	qtee8_dispatch_fs_ro_block(buf, sizeof(buf), true, &st);
	assert(qtee8_rd_u64(buf + 4) == 0u && (int32_t)qtee8_rd_u32(buf + 12) == -1);

	memset(buf, 0, sizeof(buf));
	qtee8_wr_u32(buf, 538u);
	qtee8_dispatch_fs_ro_block(buf, sizeof(buf), true, &st);
	assert(qtee8_rd_u64(buf + 4) == 0u && (int32_t)qtee8_rd_u32(buf + 279) == -1);
	assert(st.fs_blocked == 2u && st.gpfs_blocked == 2u);
}

struct syn_ctx {
	uint8_t segs[4][64];
	uint64_t sizes[4];
};

static bool
syn_read(void *ctx, uint32_t idx, uint64_t *size_out, void *dst, uint64_t cap)
{
	struct syn_ctx *s = (struct syn_ctx *)ctx;
	if (idx >= 4u || s->sizes[idx] == 0) {
		return false;
	}
	*size_out = s->sizes[idx];
	if (s->sizes[idx] > cap) {
		return false;
	}
	memcpy(dst, s->segs[idx], (size_t)s->sizes[idx]);
	return true;
}

static void
test_synthetic_overlap_mbn(void)
{
	/* Simulate gfus_v1 overlapping PT_DYNAMIC over PT_LOAD at offset 0x200 */
	struct qtee8_elf64_ehdr eh;
	struct qtee8_elf64_phdr ph[4];
	uint8_t mdt[sizeof(eh) + sizeof(ph)];
	memset(&eh, 0, sizeof(eh));
	memset(ph, 0, sizeof(ph));

	eh.e_ident[0] = 0x7fu; eh.e_ident[1] = 'E'; eh.e_ident[2] = 'L'; eh.e_ident[3] = 'F';
	eh.e_ident[4] = 2u;
	eh.e_phoff = sizeof(eh);
	eh.e_phentsize = sizeof(struct qtee8_elf64_phdr);
	eh.e_phnum = 4u;

	ph[0].p_type = 0u; ph[0].p_flags = 0x07000000u; ph[0].p_offset = 0u; ph[0].p_filesz = 64u;
	ph[1].p_type = QTEE8_PT_LOAD; ph[1].p_flags = 6u; ph[1].p_offset = 0x200u; ph[1].p_filesz = 32u;
	/* Overlapping PT_DYNAMIC that would overwrite ph[1] if not filtered */
	ph[2].p_type = 2u; ph[2].p_flags = 6u; ph[2].p_offset = 0x200u; ph[2].p_filesz = 8u;
	ph[3].p_type = 0u; ph[3].p_flags = QTEE8_PF_OS_HASH; ph[3].p_offset = 0x300u; ph[3].p_filesz = 16u;

	memcpy(mdt, &eh, sizeof(eh));
	memcpy(mdt + sizeof(eh), ph, sizeof(ph));

	struct syn_ctx sc;
	memset(&sc, 0, sizeof(sc));
	memset(sc.segs[1], 0xaa, 32); sc.sizes[1] = 32;
	memset(sc.segs[2], 0xee, 8);  sc.sizes[2] = 8; /* MUST be skipped */
	memset(sc.segs[3], 0x55, 16); sc.sizes[3] = 16;

	size_t total = 0;
	assert(qtee8_mbn_measure(mdt, sizeof(mdt), NULL, NULL, &total) == 0);
	assert(total == 0x310u);

	uint8_t out[0x400];
	uint32_t loaded = 0, skipped = 0;
	assert(qtee8_mbn_populate(mdt, sizeof(mdt), out, sizeof(out), syn_read, &sc, &loaded, &skipped) == 0);
	assert(loaded == 0x0bu && skipped == 0x04u);
	assert(out[0x200] == 0xaa && out[0x21f] == 0xaa);
	assert(out[0x300] == 0x55 && out[0x30f] == 0x55);

	/* Bad ELF magic rejected */
	mdt[0] = 'X';
	assert(qtee8_mbn_measure(mdt, sizeof(mdt), NULL, NULL, &total) == -2);
}

struct dir_ctx {
	const char *dir;
};

static uint8_t *
slurp(const char *path, uint64_t *sz_out)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (len <= 0) {
		fclose(f);
		return NULL;
	}
	uint8_t *b = (uint8_t *)malloc((size_t)len);
	assert(b != NULL);
	assert(fread(b, 1, (size_t)len, f) == (size_t)len);
	fclose(f);
	*sz_out = (uint64_t)len;
	return b;
}

static bool
dir_read(void *ctx, uint32_t idx, uint64_t *size_out, void *dst, uint64_t cap)
{
	struct dir_ctx *dc = (struct dir_ctx *)ctx;
	char p[512];
	snprintf(p, sizeof(p), "%s/gfus_v1.b%02u", dc->dir, (unsigned)idx);
	uint64_t sz = 0;
	uint8_t *b = slurp(p, &sz);
	if (!b) {
		return false;
	}
	*size_out = sz;
	bool ok = (sz <= cap);
	if (ok) {
		memcpy(dst, b, (size_t)sz);
	}
	free(b);
	return ok;
}

static void
test_real_gfus_dir(const char *dir)
{
	char mdt_path[512];
	snprintf(mdt_path, sizeof(mdt_path), "%s/gfus_v1.mdt", dir);
	uint64_t mdt_sz = 0;
	uint8_t *mdt = slurp(mdt_path, &mdt_sz);
	assert(mdt != NULL);

	size_t total = 0;
	uint16_t phnum = 0;
	assert(qtee8_mbn_measure(mdt, (size_t)mdt_sz, NULL, &phnum, &total) == 0);
	assert(phnum == 9u && total == 0xbe11c8u);

	uint8_t *dst = (uint8_t *)malloc(total);
	assert(dst != NULL);
	struct dir_ctx dc = { .dir = dir };
	uint32_t loaded = 0, skipped = 0;
	assert(qtee8_mbn_populate(mdt, (size_t)mdt_sz, dst, total, dir_read, &dc, &loaded, &skipped) == 0);
	/* b05 (PT_DYNAMIC) and b07 (PT_GNU_RELRO) skipped; b00..b04, b06, b08 loaded */
	assert(skipped == ((1u << 5) | (1u << 7)));
	assert(loaded == (0x1ffu & ~skipped));

	/* Byte-verify b01, b03, b06, b08 in assembled MBN */
	struct qtee8_elf64_ehdr eh;
	memcpy(&eh, mdt, sizeof(eh));
	static const uint32_t check_segs[] = { 1u, 3u, 6u, 8u };
	for (size_t k = 0; k < sizeof(check_segs) / sizeof(check_segs[0]); k++) {
		uint32_t i = check_segs[k];
		struct qtee8_elf64_phdr ph;
		memcpy(&ph, mdt + eh.e_phoff + (size_t)i * sizeof(ph), sizeof(ph));
		char sp[512];
		snprintf(sp, sizeof(sp), "%s/gfus_v1.b%02u", dir, (unsigned)i);
		uint64_t ssz = 0;
		uint8_t *sb = slurp(sp, &ssz);
		assert(sb != NULL && ssz == ph.p_filesz);
		assert(memcmp(dst + ph.p_offset, sb, (size_t)ssz) == 0);
		free(sb);
	}
	free(dst);
	free(mdt);
	printf("PASS: real gfus_v1 offline MBN assembly (total=0x%zx loaded=%#x skipped=%#x)\n",
	    total, loaded, skipped);
}

static void
test_gf_stage3_cmds(void)
{
	uint8_t cmd[GF_GET_VERSION_SIZE];

	qtee8_gf_cmd_encode(cmd, GF_START_TAP_SIZE, GF_TARGET_BASE, GF_CMD_START_TAP);
	assert(qtee8_rd_u32(cmd + 0x00) == 0u);
	assert(qtee8_rd_u32(cmd + 0x04) == 1000u);
	assert(qtee8_rd_u32(cmd + 0x08) == 10u);

	qtee8_gf_cmd_encode(cmd, GF_GET_VERSION_SIZE, GF_TARGET_DEBUG, GF_CMD_GET_VERSION);
	assert(qtee8_rd_u32(cmd + 0x04) == 1010u);
	assert(qtee8_rd_u32(cmd + 0x08) == 105u);
	qtee8_wr_u32(cmd + 0x00, GF_ERROR_MODULE_NOT_INITED);
	assert(qtee8_gf_cmd_error(cmd, GF_GET_VERSION_SIZE) == 1003u);

	qtee8_gf_cmd_encode(cmd, GF_SPI_TEST_SIZE, GF_TARGET_TEST, GF_CMD_SPI_TEST);
	assert(qtee8_rd_u32(cmd + 0x04) == 1003u);
	assert(qtee8_rd_u32(cmd + 0x08) == 3u);
	qtee8_wr_u32(cmd + GF_SPI_TEST_RESULT_OFF, 0x12345678u);
	assert(qtee8_gf_spi_test_result(cmd, GF_SPI_TEST_SIZE) == 0x12345678u);
	assert(qtee8_gf_spi_test_result(cmd, 8u) == 0u);
	assert(qtee8_gf_cmd_error(cmd, 4u) == GF_ERROR_BAD_PARAMS);
}

int
main(int argc, char **argv)
{
	test_constants_and_shm_pack();
	test_gf_envelope();
	test_gf_stage3_cmds();
	test_ro_listeners();
	test_synthetic_overlap_mbn();
	if (argc >= 3 && strcmp(argv[1], "--gfus-dir") == 0) {
		test_real_gfus_dir(argv[2]);
	}
	printf("PASS: qtee_sm8850_test\n");
	return 0;
}
