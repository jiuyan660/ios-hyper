/* SPDX-License-Identifier: MIT */
/*
 * qtee_sm8850_core.h -- Host-testable SM8850 (popsicle) QTEE / SMCInvoke transport core
 * and read-only listener / gfus_v1 envelope / split-MBN assembler for goodix_us2 bring-up.
 *
 * All SMC64 function IDs, arginfo encodings, CQSEEComCompatAppLoader UID, and waitq
 * opcodes were verified directly by offline disassembly of popsicle's vendor_boot_a.img
 * (qcom-scm.ko, si_core_module.ko, smcinvoke_dlkm.ko). The gfus_v1 64-byte modified-cmd
 * envelope matches offline disassembly of libgf_hal.so (goodix::CaEntry::sendCommand).
 *
 * Safety policy (Stage 2b):
 *   - Default-OFF (boot-arg gfus_probe=1|2).
 *   - Read-only listeners: RPMB (0x2000) and persistent FS writes (0x000a / 0x7000)
 *     are HARD-BLOCKED and counted. Zero UFS RPMB commands, zero /persist writes.
 *   - Contains NO vendor firmware, NO calibration payloads, and NO device UIDs.
 */
#ifndef _HAKIOS_QTEE_SM8850_CORE_H
#define _HAKIOS_QTEE_SM8850_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- SMCCC / QCOM SCM64 constants (verified in popsicle qcom-scm.ko) ---- */

#define QTEE8_SMC_SHM_ENABLE            0x42000c1cULL /* arginfo = 0x0 */
#define QTEE8_SMC_SHM_DELETE            0x42000c1dULL /* arginfo = 0x1 */
#define QTEE8_SMC_SHM_CREATE            0x42000c1eULL /* arginfo = 0x4 */

#define QTEE8_SMC_REGISTER_LOG_BUF      0x72000106ULL /* arginfo = 0x22 */
#define QTEE8_SMC_QSEOS_DEREG_LID       0x72000202ULL /* arginfo = 0x1 */
#define QTEE8_SMC_INVOKE_LEGACY         0x72000600ULL /* arginfo = 0x224 */
#define QTEE8_SMC_CB_RSP                0x72000601ULL /* arginfo = 0x22 */
#define QTEE8_SMC_INVOKE                0x72000602ULL /* arginfo = 0x224 */
#define QTEE8_SMC_INVOKE_ACK_DB         0x72000606ULL /* arginfo = 0x2 */

/* Wait queue SCM calls (verified in popsicle qcom-scm.ko: scm_get_wq_ctx) */
#define QTEE8_SCM_WAITQ_SLEEP           2
#define QTEE8_SCM_WAITQ_WAKE            3
#define QTEE8_SMC_WAITQ_ACK             0x42002401ULL
#define QTEE8_SMC_WAITQ_RESUME          0x42002402ULL
#define QTEE8_SMC_WAITQ_GET             0x42002403ULL
#define QTEE8_SMC_WAITQ_GET_FAST        0xc2002403ULL

#define QTEE8_INVOKE_PARAM_ID           0x224ULL /* 4 args: RW, VAL, RW, VAL */
#define QTEE8_CB_RSP_PARAM_ID           0x22ULL  /* 2 args: RW, VAL */

#define QTEE8_PERM_RW                   6u
#define QTEE8_VMID_HLOS                 3u
#define QTEE8_SHM_NOT_SUPPORTED         4LL
#define QTEE8_RESULT_INBOUND_REQ        3ULL

/* ---- SMCInvoke object handles & operations ---- */

#define QTEE8_OBJ_NULL                  0u
#define QTEE8_OBJ_ROOT                  1u
#define QTEE8_OP_RETAIN                 0xfffeu
#define QTEE8_OP_RELEASE                0xffffu

#define QTEE8_ROOT_OP_REG_LEGACY        2u
#define QTEE8_ROOT_OP_REG_CRED          5u
#define QTEE8_CLIENTENV_OP_OPEN         0u

#define QTEE8_UID_APPLOADER             3u   /* CAppLoader_UID */
#define QTEE8_UID_REG_LISTENER          87u
#define QTEE8_UID_COMPAT_APPLOADER      122u /* 0x7a (smcinvoke_dlkm.ko .rodata+0xe68) */

#define QTEE8_APPLOADER_OP_REGION       1u   /* counts = 0x1100 (oi=1, oo=1) */
#define QTEE8_APPCTRL_OP_UNLOAD         1u   /* counts = 0x0000 */
#define QTEE8_APPCTRL_OP_GET_OBJ        2u   /* counts = 0x1000 (oo=1) */

#define QTEE8_COMPAT_LOADER_OP_REGION   0u   /* counts = 0x1101 */
#define QTEE8_COMPAT_LOADER_OP_BUFFER   1u
#define QTEE8_COMPAT_LOADER_OP_LOOKUP   2u   /* counts = 0x1011 */

#define QTEE8_COMPAT_APP_OP_SEND        0u   /* counts = 0x0424 */
#define QTEE8_COMPAT_APP_OP_DISCONNECT  1u
#define QTEE8_COMPAT_APP_OP_UNLOAD      2u

#define QTEE8_OBJ_OK                    0
#define QTEE8_OBJ_ERR_INVALID           2
#define QTEE8_OBJ_ERR_BADOBJ            (-2)
#define QTEE8_OBJ_ERR_BUSY              (-99)

#define QTEE8_KRNL_SRVR_ID              0u
#define QTEE8_MEM_RGN_SRVR_ID           1u
#define QTEE8_MEM_MAP_SRVR_ID           2u
#define QTEE8_CBOBJ_SRVR_ID             0x10u

#define QTEE8_LID_FS                    0x000au
#define QTEE8_LID_TIME                  0x000bu
#define QTEE8_LID_RPMB                  0x2000u
#define QTEE8_LID_GPFS                  0x7000u

#define QTEE8_HANDLE_MAKE_LOCAL(srvr, objid) \
	((uint32_t)((((0x8000u | ((objid) & 0x7fffu)) << 16) | ((srvr) & 0xffffu))))
#define QTEE8_HANDLE_IS_LOCAL(h)        (((h) & 0x80000000u) != 0)
#define QTEE8_HANDLE_SRVR(h)            ((uint16_t)((h) & 0xffffu))
#define QTEE8_HANDLE_OBJID(h)           ((uint16_t)(((h) >> 16) & 0x7fffu))

#define QTEE8_COUNTS_PACK(bi, bo, oi, oo) \
	(((uint32_t)(bi) & 0xfu) | (((uint32_t)(bo) & 0xfu) << 4) | \
	(((uint32_t)(oi) & 0xfu) << 8) | (((uint32_t)(oo) & 0xfu) << 12))

#define QTEE8_ALIGN8(x)                 (((x) + 7u) & ~7u)

/* Shared buffer sizes (multiples of 4 KB and 16 KB pages) */
#define QTEE8_MSG_BUF_SIZE              131072u
#define QTEE8_LISTENER_BUF_SIZE         65536u
#define QTEE8_NUM_LISTENERS             4u
#define QTEE8_MAX_CALLBACKS             4096u
#define QTEE8_MAX_ARGS                  16u
#define QTEE8_DYN_RGN_OBJID_BASE        16u
#define QTEE8_COMPAT_MAX_SLOTS          4u
#define QTEE8_COMPAT_MAX_MBN_SIZE       (24u * 1024u * 1024u)
#define QTEE8_COMPAT_MAX_PHDRS          32u

/* ---- Wire structures ---- */

struct qtee8_msg_hdr {
	uint32_t tzhandle;
	uint32_t op;
	uint32_t counts;
};

union qtee8_tz_arg {
	struct {
		uint32_t offset;
		uint32_t size;
	} b;
	int32_t  handle;
	uint64_t raw;
} __attribute__((packed, aligned(4)));

struct qtee8_cb_req {
	int32_t              result;
	struct qtee8_msg_hdr hdr;
	union qtee8_tz_arg   args[];
};

struct qtee8_map_info {
	uint64_t paddr;
	uint64_t len;
	uint32_t perms;
} __attribute__((packed));

/* ---- ShmBridge create argument packing ---- */

static inline void
qtee8_shm_pack_create(uint64_t pa, size_t size, int mode,
    uint64_t *a0, uint64_t *a1, uint64_t *a2, uint64_t *a3)
{
	if (mode == 1) {
		/* Gunyah/Hypervisor self-owner format (support_hyp=true). */
		*a0 = pa;
		*a1 = pa | QTEE8_PERM_RW;
		*a2 = (uint64_t)size | (1ULL << 1) | ((uint64_t)QTEE8_PERM_RW << 2);
		*a3 = 0ULL;
	} else {
		/* Direct HLOS VMID format (support_hyp=false). */
		*a0 = pa | QTEE8_PERM_RW;
		*a1 = pa | QTEE8_PERM_RW;
		*a2 = (uint64_t)size | (1ULL << 9);
		*a3 = QTEE8_VMID_HLOS;
	}
}

/* ---- Little-endian helpers ---- */

static inline uint32_t
qtee8_rd_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
qtee8_rd_u64(const uint8_t *p)
{
	return (uint64_t)qtee8_rd_u32(p) | ((uint64_t)qtee8_rd_u32(p + 4) << 32);
}

static inline void
qtee8_wr_u32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void
qtee8_wr_i32(uint8_t *p, int32_t v)
{
	qtee8_wr_u32(p, (uint32_t)v);
}

static inline void
qtee8_wr_u64(uint8_t *p, uint64_t v)
{
	qtee8_wr_u32(p, (uint32_t)(v & 0xffffffffu));
	qtee8_wr_u32(p + 4, (uint32_t)(v >> 32));
}

/* ---- goodix_us2 / gfus_v1 64-byte QSEECom_send_modified_cmd envelope ---- */

#define GF_QSEE_ENVELOPE_SIZE           0x40u
#define GF_QSEE_CMD_BUF_OFFSET          0x20u
#define GF_QSEE_SHARED_BUF_SIZE         0x1000u

#define GF_TARGET_BASE                  1000u /* 0x3e8 */
#define GF_TARGET_ALGO                  1001u /* 0x3e9 */
#define GF_TARGET_SENSOR                1002u /* 0x3ea */
#define GF_TARGET_TEST                  1003u /* 0x3eb */
#define GF_TARGET_DEBUG                 1010u /* 0x3f2 */

#define GF_CMD_START_TAP                10u   /* target=1000, len=0x120 */
#define GF_CMD_ALGO_INIT                0u    /* target=1001, len=0x28 */
#define GF_CMD_SENSOR_DETECT            0u    /* target=1002, len=0x28 */
#define GF_CMD_SPI_TEST                 3u    /* target=1003, len=0xbc, result u32 at +0x20 */
#define GF_CMD_GET_VERSION              105u  /* target=1010, len=0x1f0 */

#define GF_START_TAP_SIZE               0x120u
#define GF_ALGO_INIT_SIZE               0x28u
#define GF_SENSOR_DETECT_SIZE           0x28u
#define GF_SPI_TEST_SIZE                0xbcu
#define GF_GET_VERSION_SIZE             0x1f0u
#define GF_SPI_TEST_RESULT_OFF          0x20u

#define GF_ERROR_SUCCESS                0u
#define GF_ERROR_BASE                   1000u
#define GF_ERROR_OUT_OF_MEMORY          1001u
#define GF_ERROR_OPEN_TA_FAILED         1002u
#define GF_ERROR_MODULE_NOT_INITED      1003u
#define GF_ERROR_BAD_PARAMS             1004u
#define GF_ERROR_NO_SPACE               1005u
#define GF_ERROR_TEE_NOT_READY          1051u

struct gf_qsee_envelope {
	uint32_t reserved_00;     /* +0x00: cleared to 0 */
	uint32_t reserved_04;     /* +0x04: cleared to 0 */
	uint32_t cmd_len;         /* +0x08: inner gf_cmd length in DMA buffer */
	uint32_t seq;             /* +0x0c: monotonically increasing sequence */
	uint64_t timestamp_ms;    /* +0x10: local epoch seconds * 1000 */
	uint32_t dump_level;      /* +0x18: TA log dump level (0 in prod) */
	uint32_t err;             /* +0x1c: [resp] gf_error */
	uint32_t cmd_buf_addr;    /* +0x20: patched by QSEECom (offset 0x20) */
	uint32_t reserved_24;     /* +0x24 */
	uint32_t ion_buf_len;     /* +0x28: total DMA buffer length */
	uint8_t  pad[0x40 - 0x2c];
};

struct gf_cmd_hdr {
	uint32_t err;             /* +0x00: written by TA */
	uint32_t target;          /* +0x04: module target (e.g. 1000) */
	uint32_t cmd_id;          /* +0x08: command ID */
};

static inline void
qtee8_gf_envelope_encode(uint8_t out[GF_QSEE_ENVELOPE_SIZE],
    uint32_t cmd_len, uint32_t seq, uint64_t timestamp_ms,
    uint32_t dump_level, uint32_t cmd_buf_addr, uint32_t ion_buf_len)
{
	memset(out, 0, GF_QSEE_ENVELOPE_SIZE);
	qtee8_wr_u32(out + 0x08u, cmd_len);
	qtee8_wr_u32(out + 0x0cu, seq);
	qtee8_wr_u64(out + 0x10u, timestamp_ms);
	qtee8_wr_u32(out + 0x18u, dump_level);
	qtee8_wr_u32(out + 0x20u, cmd_buf_addr);
	qtee8_wr_u32(out + 0x28u, ion_buf_len);
}

static inline uint32_t
qtee8_gf_envelope_error(const uint8_t in[GF_QSEE_ENVELOPE_SIZE])
{
	return qtee8_rd_u32(in + 0x1cu);
}

static inline bool
qtee8_gf_envelope_valid(uint32_t cmd_len, uint32_t ion_buf_len, uint32_t dump_level)
{
	if (cmd_len < sizeof(struct gf_cmd_hdr) || ion_buf_len < cmd_len) {
		return false;
	}
	if (dump_level != 0 && (ion_buf_len - cmd_len) < 0x8000u) {
		return false;
	}
	return true;
}

static inline void
qtee8_gf_cmd_encode(uint8_t *buf, size_t buf_len, uint32_t target, uint32_t cmd_id)
{
	if (buf == NULL || buf_len < sizeof(struct gf_cmd_hdr)) {
		return;
	}
	memset(buf, 0, buf_len);
	qtee8_wr_u32(buf + 0x04u, target);
	qtee8_wr_u32(buf + 0x08u, cmd_id);
}

static inline uint32_t
qtee8_gf_cmd_error(const uint8_t *buf, size_t buf_len)
{
	if (buf == NULL || buf_len < sizeof(struct gf_cmd_hdr)) {
		return GF_ERROR_BAD_PARAMS;
	}
	return qtee8_rd_u32(buf + 0x00u);
}

static inline uint32_t
qtee8_gf_spi_test_result(const uint8_t *buf, size_t buf_len)
{
	if (buf == NULL || buf_len < GF_SPI_TEST_RESULT_OFF + 4u) {
		return 0u;
	}
	return qtee8_rd_u32(buf + GF_SPI_TEST_RESULT_OFF);
}

/* ---- Read-only Stage 2b listener policy ---- */

struct qtee8_ro_stats {
	uint64_t time_ops;
	uint64_t rpmb_blocked;
	uint64_t fs_blocked;
	uint64_t gpfs_blocked;
};

static inline void
qtee8_unix_to_tm(uint64_t sec, int32_t tm_out[9])
{
	int64_t days = (int64_t)(sec / 86400ULL);
	int32_t rem = (int32_t)(sec % 86400ULL);
	int64_t z = days + 719468LL;
	int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
	uint32_t doe = (uint32_t)(z - era * 146097LL);
	uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
	int64_t y = (int64_t)yoe + era * 400LL;
	uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
	uint32_t mp = (5u * doy + 2u) / 153u;
	uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
	uint32_t m = mp < 10u ? mp + 3u : mp - 9u;
	if (m <= 2u) {
		y++;
	}
	bool leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
	uint32_t yday = (m >= 3u) ? (doy + (leap ? 60u : 59u)) : (doy - 306u);

	tm_out[0] = rem % 60;
	tm_out[1] = (rem / 60) % 60;
	tm_out[2] = rem / 3600;
	tm_out[3] = (int32_t)d;
	tm_out[4] = (int32_t)(m - 1u);
	tm_out[5] = (int32_t)(y - 1900);
	tm_out[6] = (int32_t)((days + 4LL) % 7LL);
	tm_out[7] = (int32_t)yday;
	tm_out[8] = 0;
}

static inline void
qtee8_dispatch_time_ro(uint8_t *buf, size_t buf_len, uint64_t sec, uint32_t nsec,
    struct qtee8_ro_stats *stats)
{
	if (buf == NULL || buf_len < 64u) {
		return;
	}
	uint32_t cmd = qtee8_rd_u32(buf);
	if (stats != NULL) {
		stats->time_ops++;
	}
	switch (cmd) {
	case 0x302u: /* get_utc_seconds */
		qtee8_wr_u32(buf + 0, 0);
		qtee8_wr_u32(buf + 4, (uint32_t)sec);
		qtee8_wr_u32(buf + 8, 0);
		qtee8_wr_i32(buf + 12, 0);
		return;
	case 0x303u: { /* getsystime */
		int32_t tm[9];
		qtee8_unix_to_tm(sec, tm);
		qtee8_wr_u32(buf + 0, 0);
		for (int i = 0; i < 9; i++) {
			qtee8_wr_i32(buf + 4 + i * 4, tm[i]);
		}
		qtee8_wr_i32(buf + 40, 0);
		return;
	}
	case 0x304u: /* gettimems */
		qtee8_wr_u32(buf + 0, 0);
		qtee8_wr_u64(buf + 4, sec * 1000ULL + (uint64_t)(nsec / 1000000u));
		return;
	case 0x305u: /* gettime_spec */
		qtee8_wr_u32(buf + 0, 0);
		qtee8_wr_u32(buf + 4, (uint32_t)sec);
		qtee8_wr_u32(buf + 8, nsec);
		qtee8_wr_i32(buf + 12, 0);
		return;
	case 0x306u: /* time_is_tz_synced */
		qtee8_wr_u32(buf + 0, 0);
		qtee8_wr_i32(buf + 4, 0);
		return;
	default:
		qtee8_wr_u32(buf + 0, 0);
		qtee8_wr_i32(buf + 4, -1);
		return;
	}
}

/*
 * Stage 2b HARD-BLOCK RPMB listener: zero UFS RPMB commands are issued in Stage 2b.
 * Returns -EPERM (-1) in the listener response status slot so TAs fall back cleanly
 * or report why RPMB is unavailable without mutating replay counters or keys.
 */
static inline void
qtee8_dispatch_rpmb_ro_block(uint8_t *buf, size_t buf_len, struct qtee8_ro_stats *stats)
{
	if (buf == NULL || buf_len < 24u) {
		return;
	}
	uint32_t cmd = qtee8_rd_u32(buf);
	if (stats != NULL) {
		stats->rpmb_blocked++;
	}
	if (cmd == 257u) { /* RPMB_INIT: cmd, version, status, sectors, max_rw, dev_type */
		qtee8_wr_u32(buf + 0, cmd);
		qtee8_wr_u32(buf + 4, 2u);
		qtee8_wr_i32(buf + 8, -1);
		qtee8_wr_u32(buf + 12, 0u);
		qtee8_wr_u32(buf + 16, 0u);
		qtee8_wr_u32(buf + 20, 0u);
	} else {
		qtee8_wr_u32(buf + 0, cmd);
		qtee8_wr_i32(buf + 4, -1);
		qtee8_wr_u32(buf + 8, 0u);
		qtee8_wr_u32(buf + 12, 0u);
	}
}

/*
 * Stage 2b HARD-BLOCK FS / GPFS listener: blocks every /persist, /mnt/vendor/persist,
 * SFS, and fpdump mutation until Stage 3 read-only cali_data_0.so wiring.
 */
static inline void
qtee8_dispatch_fs_ro_block(uint8_t *buf, size_t buf_len, bool is_gpfs,
    struct qtee8_ro_stats *stats)
{
	if (buf == NULL || buf_len < 300u) {
		return;
	}
	uint32_t cmd = qtee8_rd_u32(buf);
	if (stats != NULL) {
		if (is_gpfs) {
			stats->gpfs_blocked++;
		} else {
			stats->fs_blocked++;
		}
	}
	switch (cmd) {
	case 526u: /* fstat: status at +100 */
		qtee8_wr_i32(buf + 100, -1);
		return;
	case 537u: /* opendir: handle at +4, status at +12 */
		qtee8_wr_u64(buf + 4, 0u);
		qtee8_wr_i32(buf + 12, -1);
		return;
	case 538u: /* readdir: d_ino at +4, status at +279 */
		qtee8_wr_u64(buf + 4, 0u);
		qtee8_wr_i32(buf + 279, -1);
		return;
	default:
		qtee8_wr_u32(buf + 0, cmd);
		qtee8_wr_i32(buf + 4, -1);
		return;
	}
}

/* ---- ELF64 split-MBN assembler (safe against overlapping PT_DYNAMIC / PT_GNU_RELRO) ---- */

struct qtee8_elf64_ehdr {
	uint8_t  e_ident[16];
	uint16_t e_type;
	uint16_t e_machine;
	uint32_t e_version;
	uint64_t e_entry;
	uint64_t e_phoff;
	uint64_t e_shoff;
	uint32_t e_flags;
	uint16_t e_ehsize;
	uint16_t e_phentsize;
	uint16_t e_phnum;
	uint16_t e_shentsize;
	uint16_t e_shnum;
	uint16_t e_shstrndx;
} __attribute__((packed));

struct qtee8_elf64_phdr {
	uint32_t p_type;
	uint32_t p_flags;
	uint64_t p_offset;
	uint64_t p_vaddr;
	uint64_t p_paddr;
	uint64_t p_filesz;
	uint64_t p_memsz;
	uint64_t p_align;
} __attribute__((packed));

#define QTEE8_PT_LOAD                   1u
#define QTEE8_PF_OS_HASH                0x02000000u
#define QTEE8_PF_OS_MASK                0x07000000u

/*
 * Return true for segments whose bytes belong in the contiguous MBN buffer.
 * Real popsicle gfus_v1.mdt has PT_DYNAMIC (b05, 0x150 B) overlapping PT_LOAD (b06, 0x319f4 B)
 * at offset 0xbae000 and PT_GNU_RELRO (b07, 0x8a0 B) overlapping PT_LOAD (b03, 0x8a0 B) at
 * 0x480000; skipping non-LOAD/non-hash/non-hdr segments prevents clobbering PT_LOAD bytes.
 */
static inline bool
qtee8_phdr_is_mbn_segment(const struct qtee8_elf64_phdr *ph)
{
	if (ph->p_filesz == 0) {
		return false;
	}
	if (ph->p_type == QTEE8_PT_LOAD) {
		return true;
	}
	if ((ph->p_flags & QTEE8_PF_OS_MASK) == QTEE8_PF_OS_HASH) {
		return true;
	}
	if (ph->p_type == 0u && ph->p_offset == 0u) {
		return true;
	}
	return false;
}

typedef bool (*qtee8_seg_reader_fn)(void *ctx, uint32_t seg_index, uint64_t *size_out,
    void *dst, uint64_t cap);

static inline int
qtee8_mbn_measure(const uint8_t *mdt, size_t mdt_len, uint32_t *arch_out,
    uint16_t *phnum_out, size_t *total_out)
{
	struct qtee8_elf64_ehdr eh;

	if (mdt == NULL || mdt_len < sizeof(eh) || total_out == NULL) {
		return -1;
	}
	memcpy(&eh, mdt, sizeof(eh));
	if (eh.e_ident[0] != 0x7fu || eh.e_ident[1] != 'E' ||
	    eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F') {
		return -2;
	}
	if (eh.e_ident[4] != 2u || eh.e_phentsize != sizeof(struct qtee8_elf64_phdr) ||
	    eh.e_phnum == 0 || eh.e_phnum > QTEE8_COMPAT_MAX_PHDRS) {
		return -2;
	}
	uint64_t ph_bytes = (uint64_t)eh.e_phnum * sizeof(struct qtee8_elf64_phdr);
	if (eh.e_phoff > mdt_len || ph_bytes > mdt_len - eh.e_phoff) {
		return -2;
	}

	uint64_t max_end = eh.e_phoff + ph_bytes;
	for (uint16_t i = 0; i < eh.e_phnum; i++) {
		struct qtee8_elf64_phdr ph;
		memcpy(&ph, mdt + eh.e_phoff + (size_t)i * sizeof(ph), sizeof(ph));
		if (ph.p_filesz == 0) {
			continue;
		}
		if (ph.p_offset > QTEE8_COMPAT_MAX_MBN_SIZE ||
		    ph.p_filesz > QTEE8_COMPAT_MAX_MBN_SIZE - ph.p_offset) {
			return -3;
		}
		uint64_t end = ph.p_offset + ph.p_filesz;
		if (end > max_end) {
			max_end = end;
		}
	}
	if (max_end == 0 || max_end > QTEE8_COMPAT_MAX_MBN_SIZE) {
		return -3;
	}
	if (arch_out != NULL) {
		*arch_out = 2u;
	}
	if (phnum_out != NULL) {
		*phnum_out = eh.e_phnum;
	}
	*total_out = (size_t)max_end;
	return 0;
}

static inline int
qtee8_mbn_populate(const uint8_t *mdt, size_t mdt_len,
    uint8_t *dst, size_t dst_cap, qtee8_seg_reader_fn reader, void *ctx,
    uint32_t *loaded_mask_out, uint32_t *skipped_mask_out)
{
	struct qtee8_elf64_ehdr eh;
	uint16_t phnum = 0;
	size_t total = 0;
	uint32_t loaded_mask = 0, skipped_mask = 0;

	if (dst == NULL || reader == NULL) {
		return -1;
	}
	int err = qtee8_mbn_measure(mdt, mdt_len, NULL, &phnum, &total);
	if (err != 0) {
		return err;
	}
	if (total > dst_cap) {
		return -4;
	}
	memset(dst, 0, total);
	memcpy(&eh, mdt, sizeof(eh));

	size_t hdr_copy = (size_t)(eh.e_phoff + (uint64_t)phnum * sizeof(struct qtee8_elf64_phdr));
	memcpy(dst, mdt, hdr_copy);

	size_t mdt_cursor = hdr_copy;
	for (uint16_t i = 0; i < phnum; i++) {
		struct qtee8_elf64_phdr ph;
		uint64_t seg_sz = 0;

		memcpy(&ph, mdt + eh.e_phoff + (size_t)i * sizeof(ph), sizeof(ph));
		if (!qtee8_phdr_is_mbn_segment(&ph)) {
			skipped_mask |= (1u << i);
			continue;
		}
		if (reader(ctx, i, &seg_sz, dst + ph.p_offset, ph.p_filesz)) {
			if (seg_sz != ph.p_filesz) {
				return -5;
			}
			if (mdt_cursor + ph.p_filesz <= mdt_len &&
			    (ph.p_flags & QTEE8_PF_OS_MASK) == QTEE8_PF_OS_HASH) {
				mdt_cursor += (size_t)ph.p_filesz;
			}
			loaded_mask |= (1u << i);
			continue;
		}
		if (ph.p_offset == 0 && ph.p_filesz <= hdr_copy) {
			loaded_mask |= (1u << i);
			continue;
		}
		if (mdt_cursor + ph.p_filesz <= mdt_len) {
			memcpy(dst + ph.p_offset, mdt + mdt_cursor, (size_t)ph.p_filesz);
			mdt_cursor += (size_t)ph.p_filesz;
			loaded_mask |= (1u << i);
			continue;
		}
		return -6;
	}
	if (loaded_mask_out != NULL) {
		*loaded_mask_out = loaded_mask;
	}
	if (skipped_mask_out != NULL) {
		*skipped_mask_out = skipped_mask;
	}
	return 0;
}

#endif /* _HAKIOS_QTEE_SM8850_CORE_H */
