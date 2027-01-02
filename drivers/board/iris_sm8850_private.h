/*
 * Internal hardware constants & state for SM8850 (popsicle / Canoe / Kaanapali) Iris VPU v4.0.
 * Every address, table, and HFI constant is verified against:
 *   - HyperOS fdt.dtb / /proc/iomem / /proc/interrupts (soc_id=660, rev=2.0)
 *   - HyperOS msm_video.ko (unstripped) disassembly & canoe_* tables
 *   - torvalds/linux drivers/clk/qcom/{videocc,gcc}-kaanapali.c & clk-alpha-pll.{c,h}
 *   - nx789j_iris_{hw,hfi,private}.* (HFI Gen2 framing verified 100% identical on VPU40)
 */
#ifndef _HAKIOS_IRIS_SM8850_PRIVATE_H_
#define _HAKIOS_IRIS_SM8850_PRIVATE_H_

#include <sys/types.h>
#include <stdint.h>
#include <stdbool.h>
#include <kern/locks.h>
#include "iris_sm8850.h"

/* Physical MMIO & reserved memory (HyperOS fdt.dtb / camera_sm8850.c) */
#define IRIS_GCC_PHYS                   0x00100000UL
#define IRIS_GCC_SIZE                   0x000b0000UL
#define IRIS_MMIO_PHYS                  0x02000000UL
#define IRIS_MMIO_SIZE                  0x000f0000UL
#define IRIS_VIDCC_PHYS                 0x020f0000UL
#define IRIS_VIDCC_SIZE                 0x00010000UL
#define IRIS_APPS_SMMU_PHYS             0x15000000UL
#define IRIS_APPS_SMMU_SIZE             0x00100000UL
#define IRIS_CMD_DB_PHYS                0x81c60000UL
#define IRIS_CMD_DB_SIZE                0x00020000UL
#define IRIS_RSC_PHYS                   0x18920000UL
#define IRIS_RSC_SIZE                   0x00010000UL

#define IRIS_VIDEO_MEM_PHYS             0x9a600000ULL
#define IRIS_VIDEO_MEM_SIZE             0x00800000ULL   /* 8 MiB video_region@9a600000 */

#define IRIS_GIC_IRQ                    206u            /* DT <0 0xae 4>, level high */
#define IRIS_PAS_ID                     9u              /* msm_video.ko canoe_data+0xc8 */
#define IRIS_FW_PATH                    "/fw/vpu40_2v.mbn"
#define IRIS_MAX_SESSIONS               4u

/* Direct SCM calls */
#define IRIS_SCM_PAS_INIT_IMAGE         0x42000201ULL
#define IRIS_SCM_PAS_MEM_SETUP          0x42000202ULL
#define IRIS_SCM_PAS_AUTH_AND_RESET     0x42000205ULL
#define IRIS_SCM_PAS_SHUTDOWN           0x42000206ULL
#define IRIS_SCM_PAS_IS_SUPPORTED       0x42000207ULL
#define IRIS_SCM_MEM_PROTECT_VIDEO_VAR  0x42000c08ULL

/* Non-secure SMMU stream IDs (HyperOS fdt.dtb non_secure_cb & non_secure_pixel_cb) */
#define IRIS_SID_NS_0                   0x1940u
#define IRIS_SID_NS_1                   0x1a20u
#define IRIS_SID_NS_2                   0x1944u
#define IRIS_SID_NS_PIXEL               0x1943u

/* GCC video clocks & resets (torvalds/linux gcc-kaanapali.c) */
#define GCC_VIDEO_BCR                   0x32000u
#define GCC_QMIP_VIDEO_CVP_AHB_CBCR     0x32008u
#define GCC_QMIP_VIDEO_VCODEC_AHB_CBCR  0x3200cu
#define GCC_QMIP_VIDEO_V_CPU_AHB_CBCR   0x32010u
#define GCC_QMIP_VIDEO_CV_CPU_AHB_CBCR  0x32014u
#define GCC_VIDEO_AXI0_CBCR             0x32018u
#define GCC_VIDEO_AXI1_CBCR             0x3202cu
#define GCC_VIDEO_XO_CBCR               0x32040u

/* VIDEO_CC offsets (torvalds/linux videocc-kaanapali.c, base 0x020f0000) */
#define VIDCC_PLL0_BASE                 0x0000u         /* 360 MHz (mvs0c parent) */
#define VIDCC_PLL1_BASE                 0x1000u         /* 480 MHz (mvs0 parent) */
#define VIDCC_PLL2_BASE                 0x2000u         /* 480 MHz (mvs0b / BSE parent) */

/* Taycan Eko T == Lucid Evo register offsets (clk-alpha-pll.{c,h}) */
#define PLL_OFF_MODE                    0x00u
#define PLL_OFF_OPMODE                  0x04u
#define PLL_OFF_STATUS                  0x0cu
#define PLL_OFF_L_VAL                   0x10u
#define PLL_OFF_ALPHA_VAL               0x14u
#define PLL_OFF_USER_CTL                0x18u
#define PLL_OFF_USER_CTL_U              0x1cu
#define PLL_OFF_CONFIG_CTL              0x20u
#define PLL_OFF_CONFIG_CTL_U            0x24u
#define PLL_OFF_CONFIG_CTL_U1           0x28u
#define PLL_OFF_TEST_CTL                0x2cu
#define PLL_OFF_TEST_CTL_U              0x30u
#define PLL_OFF_TEST_CTL_U1             0x34u

/* Taycan Eko T (= Lucid Evo) PLL_MODE bits (verified vs Linux clk-alpha-pll.c/.h) */
#define PLL_MODE_OUTCTRL                (1u << 0)
#define PLL_MODE_RESET_N                (1u << 2)
#define PLL_MODE_ACK_LATCH              (1u << 13)
#define PLL_MODE_LATCH_INPUT            (1u << 14)
#define PLL_MODE_LOCK_DET               (1u << 31)
#define PLL_CAL_L_DEFAULT               0x48u

/* M2.3d OPP control modes (boot-arg iris_opp / sysctl kern.hakios.iris_opp) */
#define IRIS_OPP_MODE_OFF               0u  /* L0 240/180 MHz @ NOM 256 (default, bit-exact v27) */
#define IRIS_OPP_MODE_AUTO              1u  /* dynamic per-session pixel/10-bit/AV1 scaling */
#define IRIS_OPP_MODE_FORCE_L1          2u  /* L1 420/507 MHz @ NOM 256 */
#define IRIS_OPP_MODE_FORCE_L2          3u  /* L2 533/666 MHz @ NOM 256 */
#define IRIS_OPP_MODE_FORCE_L3          4u  /* L3 630/800 MHz @ TURBO 384 (clamped to L2 if <384) */
#define IRIS_OPP_LEVEL_COUNT            4u

#define VIDCC_MVS0A_CMD_RCGR            0x8000u
#define VIDCC_MVS0A_CFG_RCGR            0x8004u
#define VIDCC_MVS0B_CMD_RCGR            0x8018u
#define VIDCC_MVS0B_CFG_RCGR            0x801cu
#define VIDCC_MVS0_CMD_RCGR             0x8030u
#define VIDCC_MVS0_CFG_RCGR             0x8034u
#define VIDCC_MVS0C_CMD_RCGR            0x8048u
#define VIDCC_MVS0C_CFG_RCGR            0x804cu
#define VIDCC_AHB_CMD_RCGR              0x8060u
#define VIDCC_AHB_CFG_RCGR              0x8064u
#define VIDCC_MVS0A_BCR                 0x8078u
#define VIDCC_MVS0A_GDSCR               0x807cu
#define VIDCC_MVS0A_CFG_GDSCR           0x8080u
#define VIDCC_MVS0A_CFG3                0x8088u
#define VIDCC_MVS0A_CBCR                0x8090u
#define VIDCC_MVS0_BCR                  0x80a4u
#define VIDCC_MVS0_GDSCR                0x80a8u
#define VIDCC_MVS0_CFG_GDSCR            0x80acu
#define VIDCC_MVS0_CFG3                 0x80b4u
#define VIDCC_MVS0B_CBCR                0x80bcu
#define VIDCC_MVS0B_FREERUN_CBCR        0x80ccu         /* read-only diag; upstream enables 0x80bc only */
#define VIDCC_MVS0_CBCR                 0x80d0u
#define VIDCC_MVS0_FREERUN_CBCR         0x80e0u
#define VIDCC_MVS0_VPP1_BCR             0x80f0u
#define VIDCC_MVS0_VPP1_GDSCR           0x80f4u
#define VIDCC_MVS0_VPP1_CFG_GDSCR       0x80f8u
#define VIDCC_MVS0_VPP1_CFG3            0x8100u
#define VIDCC_MVS0_VPP1_CBCR            0x8108u
#define VIDCC_MVS0_VPP0_BCR             0x811cu
#define VIDCC_MVS0_VPP0_GDSCR           0x8120u
#define VIDCC_MVS0_VPP0_CFG_GDSCR       0x8124u
#define VIDCC_MVS0_VPP0_CFG3            0x812cu
#define VIDCC_MVS0_VPP0_CBCR            0x8134u
#define VIDCC_MVS0C_BCR                 0x8148u
#define VIDCC_MVS0C_GDSCR               0x814cu
#define VIDCC_MVS0C_CFG_GDSCR           0x8150u
#define VIDCC_MVS0C_CFG3                0x8158u
#define VIDCC_MVS0C_CBCR                0x8164u
#define VIDCC_MVS0C_FREERUN_CBCR        0x8174u
#define VIDCC_INTERFACE_BCR             0x8178u
#define VIDCC_AHB_CBCR                  0x817cu
#define VIDCC_XO_CMD_RCGR               0x8194u
#define VIDCC_XO_CFG_RCGR               0x8198u
#define VIDCC_XO_CBCR                   0x81acu
#define VIDCC_TS_XO_CBCR                0x81b0u
#define VIDCC_SLEEP_CBCR                0x81bcu
#define VIDCC_SPARE1                    0x9f24u
#define VIDCC_ACCU_CFG_MASK             (0x1fu << 21)

#define VIDCC_GDSCR_SW_COLLAPSE         (1u << 0)
#define VIDCC_GDSCR_CLK_DIS_WAIT_MASK   (0xfffu << 12)
#define VIDCC_GDSCR_RETAIN_FF_ENABLE    (1u << 11)
#define VIDCC_GDSCR_PWR_ON              (1u << 31)
#define VIDCC_CFG_GDSCR_PWR_ON          (1u << 16)
#define VIDCC_CBCR_ENABLE               (1u << 0)
#define VIDCC_CBCR_CLK_OFF              (1u << 31)

/* VPU40 MMIO offsets (verified against HyperOS msm_video.ko disassembly) */
#define VPU_NOC_IDLE_FLAG               0x00008u
#define VPU_NOC_PWR_CTRL                0x001f4u
#define VPU_WRAPPER_INTR_CLEAR          0xa001cu
#define VPU_CPU_CS_VCICMDARG0           0xa0024u
#define VPU_CPU_CS_VCICMDARG1           0xa0028u
#define VPU_CPU_CS_SCIACMD              0xa0048u
#define VPU_CPU_CS_SCIACMDARG0          0xa004cu
#define VPU_CPU_CS_SCIACMDARG1          0xa0050u
#define VPU_CPU_CS_SCIACMDARG2          0xa0054u
#define VPU_CPU_CS_SFR_ADDR             0xa005cu
#define VPU_CPU_CS_MMAP_ADDR            0xa0060u
#define VPU_CPU_CS_UC_REGION_ADDR       0xa0064u
#define VPU_CPU_CS_UC_REGION_SIZE       0xa0068u
#define VPU_CPU_CS_H2XSOFTINTEN         0xa0148u
#define VPU_HOST2XTENSA_INTR            0xa0150u
#define VPU_AHB_BRIDGE_RESET            0xa0160u
#define VPU_CPU_CS_X2RPMH               0xa0168u
#define VPU_WRAPPER_CORE_POWER_STATUS   0xb0008u
#define VPU_WRAPPER_INTR_STATUS         0xb000cu
#define VPU_WRAPPER_INTR_MASK           0xb0010u
#define VPU_WRAPPER_CPU_CLOCK_CONFIG    0xb005cu
#define VPU_WRAPPER_CPU_STATUS          0xb0078u
#define VPU_WRAPPER_TZ_CPU_STATUS       0xb0088u
#define VPU4_PC_READY_AUX               0xc0010u
#define VPU4_AON_MVP_NOC_LPI_CTRL       0xe0000u
#define VPU4_AON_MVP_NOC_LPI_STATUS     0xe0004u
#define VPU4_VIDEO_CTL_NOC_LPI_CTRL     0xe002cu
#define VPU4_MVP_NOC_RESET_REQ          0x1f000u
#define VPU4_MVP_NOC_RESET_ACK          0x1f004u

/*
 * IOVA layout (verified against canoe_context_bank_table_v2 & v10 FAR=0x10000000 proof):
 *   CB79 non_secure_cb (0x1940, 0x1a20, 0x1944) [0x25800000, 0xffc00000):
 *     UC_REGION  : 0x25800000 (3 MiB)
 *     MMAP       : 0x25b00000 (4 KiB)
 *     SFR_REGION : 0x25c00000 (4 KiB)
 *     QTIMER     : 0x25e00000 (4 KiB -> 0x1781b000)
 *     BITSTREAM  : 0x26000000 (stride 0x02000000 = 32 MiB/sess)
 *     INTERNAL   : 0x30000000 (stride 0x14000000 = 320 MiB/sess: BIN/COMV/NON_COMV/LINE/PERSIST/DPB)
 *     RAW (NV12) : 0x80000000 (stride 0x18000000 = 384 MiB/sess; v10 proved FW writes RAW via CB79!)
 *
 *   CB78 non_secure_pixel_cb (0x1943, dma-coherent) kept armed & monitored for zero faults.
 */
#define IRIS_IOVA_UC_BASE               0x25800000u
#define IRIS_IOVA_UC_SIZE               0x00300000u
#define IRIS_IOVA_MMAP_BASE             0x25b00000u
#define IRIS_IOVA_MMAP_SIZE             0x00001000u
#define IRIS_IOVA_SFR_BASE              0x25c00000u
#define IRIS_IOVA_SFR_SIZE              0x00001000u
#define IRIS_IOVA_DEV_QTIMER            0x25e00000u
#define IRIS_PHYS_DEV_QTIMER            0x1781b000ULL   /* SM8850 fdt.dtb gh-qtimer@1781b000 */
#define IRIS_IOVA_BITSTREAM_BASE        0x26000000u
#define IRIS_IOVA_BITSTREAM_STRIDE      0x02000000u
#define IRIS_IOVA_INTERNAL_BASE         0x30000000u
#define IRIS_IOVA_SESSION_STRIDE        0x14000000u
#define IRIS_IOVA_RAW_BASE              0x80000000u
#define IRIS_IOVA_RAW_SESSION_STRIDE    0x18000000u

/* SMMU Stage-1 PTE flags (MAIR0 = 0xf404ff44: idx0=NC, idx1=WBWA, idx2=Device-nGnRE) */
#define IRIS_PTE_TABLE                  3ULL
#define IRIS_PTE_ADDR_MASK              0x0000fffffffff000ULL
#define IRIS_PTE_NORMAL_NC              (3ULL | (1ULL << 6) | (0ULL << 2) | (3ULL << 8) | (1ULL << 10) | (1ULL << 11))
#define IRIS_PTE_NORMAL_WB              (3ULL | (1ULL << 6) | (1ULL << 2) | (3ULL << 8) | (1ULL << 10) | (1ULL << 11))
#define IRIS_PTE_DEVICE_XN              (3ULL | (2ULL << 2) | (1ULL << 10) | (1ULL << 11) | (3ULL << 53))
#define IRIS_SMMU_FSR_FAULT_MASK        0xc00001feu

/* HFI Gen2 queue layout inside UC_REGION (verified against msm_video.ko venus_hfi_queue_init) */
#define IRIS_HFI_Q_COUNT                3u
#define IRIS_HFI_QHDR_OFF               0x00000120u
#define IRIS_HFI_Q_DWORDS               0x00032000u     /* 800 KiB each (0xc8000 bytes) */
#define IRIS_HFI_Q_SIZE_BYTES           (IRIS_HFI_Q_DWORDS * 4u)
#define IRIS_HFI_CMDQ_OFF               0x000001c8u
#define IRIS_HFI_MSGQ_OFF               0x000c81c8u
#define IRIS_HFI_DBGQ_OFF               0x001901c8u

/* HFI Gen2 commands */
#define HFI_CMD_INIT                    0x01000001u
#define HFI_CMD_POWER_COLLAPSE          0x01000002u
#define HFI_CMD_OPEN                    0x01000003u
#define HFI_CMD_CLOSE                   0x01000004u
#define HFI_CMD_START                   0x01000005u
#define HFI_CMD_STOP                    0x01000006u
#define HFI_CMD_DRAIN                   0x01000007u
#define HFI_CMD_RESUME                  0x01000008u
#define HFI_CMD_BUFFER                  0x01000009u
#define HFI_CMD_SUBSCRIBE_MODE          0x0100000bu
#define HFI_CMD_SETTINGS_CHANGE         0x0100000cu

/* HFI Gen2 errors & info */
#define HFI_SESSION_ERROR_BEGIN         0x04000000u
#define HFI_SESSION_ERROR_END           0x04ffffffu
#define HFI_SYSTEM_ERROR_BEGIN          0x05000000u
#define HFI_SYSTEM_ERROR_END            0x05ffffffu
#define HFI_FW_FLAGS_SUCCESS            0x00000001u
#define HFI_FW_FLAGS_INFORMATION        0x00000002u
#define HFI_FW_FLAGS_SESSION_ERROR      0x00000004u
#define HFI_FW_FLAGS_SYSTEM_ERROR       0x00000008u
#define HFI_INFO_DATA_CORRUPT           0x06000002u
#define HFI_INFO_BUFFER_OVERFLOW        0x06000004u
#define HFI_INFO_HFI_FLAG_DRAIN_LAST    0x06000006u
#define HFI_INFO_HFI_FLAG_PSC_LAST      0x06000007u

/* HFI Gen2 system properties (verified against msm_video.ko hfi_packet_image_version / sys_init) */
#define HFI_PROP_SYS_IMAGE_VERSION      0x03000001u
#define HFI_PROP_UBWC_MAX_CHANNELS      0x03000003u
#define HFI_PROP_UBWC_MAL_LENGTH        0x03000004u
#define HFI_PROP_UBWC_HBB               0x03000005u
#define HFI_PROP_UBWC_BANK_SWZL_LEVEL1  0x03000006u
#define HFI_PROP_UBWC_BANK_SWZL_LEVEL2  0x03000007u
#define HFI_PROP_UBWC_BANK_SWZL_LEVEL3  0x03000008u
#define HFI_PROP_UBWC_BANK_SPREADING    0x03000009u

/* HFI Gen2 session properties */
#define HFI_PROP_CODEC                          0x03000100u
#define HFI_PROP_COLOR_FORMAT                   0x03000101u
#define HFI_PROP_BITSTREAM_RESOLUTION           0x03000103u
#define HFI_PROP_LINEAR_STRIDE_SCANLINE         0x03000104u
#define HFI_PROP_CROP_OFFSETS                   0x03000105u
#define HFI_PROP_PROFILE                        0x03000107u
#define HFI_PROP_LEVEL                          0x03000108u
#define HFI_PROP_TIER                           0x03000109u
#define HFI_PROP_STAGE                          0x0300010au
#define HFI_PROP_PIPE                           0x0300010bu
#define HFI_PROP_LUMA_CHROMA_BIT_DEPTH          0x0300010fu
#define HFI_PROP_CODED_FRAMES                   0x03000120u
#define HFI_PROP_CABAC_SESSION                  0x03000121u
#define HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT     0x03000124u
#define HFI_PROP_PIC_ORDER_CNT_TYPE             0x03000128u
#define HFI_PROP_SIGNAL_COLOR_INFO              0x03000155u
#define HFI_PROP_DECODE_ORDER_OUTPUT            0x0300015bu
#define HFI_PROP_PICTURE_TYPE                   0x03000162u
#define HFI_PROP_DEC_DEFAULT_HEADER             0x03000168u
#define HFI_PROP_NO_OUTPUT                      0x0300016au
#define HFI_PROP_AV1_FILM_GRAIN_PRESENT         0x03000180u
#define HFI_PROP_AV1_SUPER_BLOCK_ENABLED        0x03000181u
#define HFI_PROP_AV1_OP_POINT                   0x03000182u
#define HFI_PROP_OPB_ENABLE                     0x03000184u
#define HFI_PROP_AV1_DRAP_CONFIG                0x03000189u
#define HFI_PROP_COMV_BUFFER_COUNT              0x03000193u

#define HFI_HOST_FLAGS_NONE              0u
#define HFI_HOST_FLAGS_INTR_REQUIRED     1u
#define HFI_HOST_FLAGS_RESPONSE_REQUIRED 2u
#define HFI_HOST_FLAGS_NON_DISCARDABLE   4u

#define HFI_PAYLOAD_NONE                 0u
#define HFI_PAYLOAD_U32                  1u
#define HFI_PAYLOAD_U64                  3u
#define HFI_PAYLOAD_STRUCTURE            5u
#define HFI_PAYLOAD_U32_ENUM             9u
#define HFI_PAYLOAD_32_PACKED            10u
#define HFI_PAYLOAD_U32_ARRAY            11u
#define HFI_PAYLOAD_64_PACKED            13u

#define HFI_MODE_PORT_SETTINGS_CHANGE    1u
#define HFI_MODE_PROPERTY                2u

#define HFI_PORT_NONE                    0u
#define HFI_PORT_BITSTREAM               1u
#define HFI_PORT_RAW                     2u

#define HFI_BUFFER_BITSTREAM             1u
#define HFI_BUFFER_RAW                   2u
#define HFI_BUFFER_PARTIAL_DATA          5u
#define HFI_BUFFER_DPB                   6u
#define HFI_BUFFER_BIN                   7u
#define HFI_BUFFER_LINE                  8u
#define HFI_BUFFER_ARP                   9u
#define HFI_BUFFER_COMV                  10u
#define HFI_BUFFER_NON_COMV              11u
#define HFI_BUFFER_PERSIST               12u

#define HFI_BUF_HOST_FLAGS_CB_NON_SECURE 0x00000200u
#define HFI_BUF_FW_FLAG_READONLY         0x00000010u
#define HFI_BUF_FW_FLAG_LAST             0x00000080u

#define HFI_COLOR_FMT_NV12               1u
#define HFI_COLOR_FMT_P010               3u

#define HFI_GEN2_PICTURE_IDR             0x00000001u
#define HFI_GEN2_PICTURE_P               0x00000002u
#define HFI_GEN2_PICTURE_B               0x00000004u
#define HFI_GEN2_PICTURE_I               0x00000008u

#define IRIS_RAW_POOL_COUNT              8u
#define IRIS_HFI_RX_BUF_SIZE             4096u
#define IRIS_HFI_TX_BUF_SIZE             1024u

struct hfi_queue_table_header {
	uint32_t version;
	uint32_t size;
	uint32_t qhdr0_offset;
	uint32_t qhdr_size;
	uint32_t num_q;
	uint32_t num_active_q;
	uint8_t  reserved[264];
} __attribute__((packed));

struct hfi_queue_header {
	uint32_t status;
	uint32_t start_addr;
	uint32_t type;
	uint32_t q_size;
	uint32_t pkt_size;
	uint32_t pkt_drop_cnt;
	uint32_t rx_wm;
	uint32_t tx_wm;
	uint32_t rx_req;
	uint32_t tx_req;
	uint32_t rx_irq_status;
	uint32_t tx_irq_status;
	uint32_t read_idx;
	uint32_t write_idx;
} __attribute__((packed));

struct hfi_header {
	uint32_t size;
	uint32_t session_id;
	uint32_t header_id;
	uint32_t reserved[4];
	uint32_t num_packets;
} __attribute__((packed));

struct hfi_packet {
	uint32_t size;
	uint32_t type;
	uint32_t flags;
	uint32_t payload_info;
	uint32_t port;
	uint32_t packet_id;
	uint32_t reserved[2];
} __attribute__((packed));

struct hfi_buffer {
	uint32_t type;
	uint32_t index;
	uint64_t base_address;
	uint32_t addr_offset;
	uint32_t buffer_size;
	uint32_t data_offset;
	uint32_t data_size;
	uint64_t timestamp;
	uint32_t flags;
	uint32_t reserved[5];
} __attribute__((packed));

struct iris_reg_preset {
	uint32_t off;
	uint32_t val;
	uint32_t mask;
};

struct iris_dma_buf {
	vm_offset_t kva;
	vm_offset_t nc_va;      /* optional WCOMB alias */
	uint64_t    pa;
	uint32_t    iova;
	uint32_t    size;
	bool        mapped;
	bool        pixel_cb;
	bool        contig;
};

#define IRIS_SMMU_MAX_TABLES            1536u

struct iris_smmu_table {
	vm_offset_t kva;
	uint64_t    pa;
	uint32_t    key;
	uint8_t     level;
};

struct iris_ready_out {
	uint32_t raw_idx;
	uint32_t pic_type;
	uint64_t pts_us;
};

struct iris_session {
	bool        active;
	bool        opened;
	bool        in_started;
	bool        out_started;
	bool        out_psc_resume_needed;
	bool        psc_pending;
	bool        psc_seen_last;
	bool        drain_pending;
	bool        drain_last;
	bool        input_inflight;
	bool        is_10bit;
	int         owner_pid;
	int         last_err;

	uint32_t    session_id;
	uint32_t    wire_session_id;
	uint32_t    codec_type;
	uint32_t    width;
	uint32_t    height;
	uint32_t    coded_w;
	uint32_t    coded_h;
	uint32_t    y_stride;
	uint32_t    y_scanlines;
	uint32_t    uv_stride;
	uint32_t    uv_scanlines;
	uint32_t    raw_frame_size;
	uint32_t    dpb_frame_size;
	uint32_t    dpb_count;
	uint32_t    raw_count;
	uint32_t    color_info;

	uint32_t    psc_seen_mask;
	uint32_t    psc_values[16];

	struct iris_dma_buf bitstream;
	struct iris_dma_buf intern_slab;
	struct iris_dma_buf intern_dpb;
	uint32_t            intern_iova[6];
	uint32_t            intern_size[6];
	uint32_t            dpb_iova_base;
	struct iris_dma_buf raw[IRIS_RAW_POOL_COUNT];
	uint8_t             raw_state[IRIS_RAW_POOL_COUNT]; /* 0=host, 1=queued */

	struct iris_ready_out ready_q[IRIS_RAW_POOL_COUNT];
	uint32_t              ready_head;
	uint32_t              ready_tail;
	uint32_t              ready_count;
	uint64_t              last_use_ns;
};

struct iris_state {
	lck_mtx_t  *lock;
	bool        enabled;
	bool        hw_mapped;
	bool        rpmh_voted;
	bool        clocks_on;
	bool        smmu_ready;
	bool        fw_loaded;
	bool        fw_authed;
	bool        mem_protected;
	bool        powered;
	bool        hfi_ready;
	bool        tainted;        /* Melt fuse: latched on SMMU fault / bad teardown, blocks re-power & Leak-on-Fault */

	vm_offset_t gcc;
	vm_offset_t mmio;
	vm_offset_t vidcc;
	vm_offset_t smmu;
	vm_offset_t cmd_db;
	vm_offset_t rsc;

	uint32_t    smmu_page;
	uint32_t    smmu_pages;
	uint32_t    smmu_num_cb;
	uint32_t    smmu_num_smr;

	/* CB79: non_secure_cb (0x1940, 0x1a20, 0x1944) */
	uint32_t    smmu_cb;
	uint32_t    smmu_smr_idx[3];
	bool        smmu_smr_owned[3];
	uint32_t    smmu_smr_count;
	struct iris_smmu_table tables[IRIS_SMMU_MAX_TABLES];
	uint32_t    table_count;

	/* CB78: non_secure_pixel_cb (0x1943, dma-coherent) */
	uint32_t    pixel_cb;
	uint32_t    pixel_smr_idx;
	bool        pixel_smr_owned;
	bool        pixel_cb_ready;
	struct iris_smmu_table pixel_tables[IRIS_SMMU_MAX_TABLES];
	uint32_t    pixel_table_count;

	struct iris_dma_buf uc_buf;
	struct iris_dma_buf mmap_buf;
	struct iris_dma_buf sfr_buf;

	uint32_t    fw_size;
	uint32_t    power_cycles;
	uint32_t    smmu_faults;
	uint32_t    smmu_pre_fsr;
	uint32_t    smmu_pre_far;
	uint32_t    smmu_mid_fsr;
	int32_t     last_err;
	uint32_t    next_pkt_id;
	uint32_t    active_sessions;
	char        fw_version[64];

	/* M2.3d OPP runtime state (protected by g_iris.lock) */
	uint32_t    opp_mode;
	uint32_t    cur_opp;
	uint32_t    cur_corner;
	uint32_t    opp_switches;
	bool        opp_pending;
	bool        opp_degraded;

	uint64_t    perf_frames;
	uint64_t    perf_frames_10b;
	uint64_t    perf_raw_bytes;
	uint64_t    perf_bs_clean_us;
	uint64_t    perf_vpu_us;
	uint64_t    perf_raw_flush_us;
	uint64_t    perf_copyout_us;
	uint8_t     hfi_rx_buf[IRIS_HFI_RX_BUF_SIZE];
	struct iris_session sessions[IRIS_MAX_SESSIONS];
};

extern struct iris_state g_iris;

int  iris_hw_map(void);
int  iris_hw_probe(struct iris_probe_result *out);
int  iris_hw_bringup_step(struct iris_step_result *res);
int  iris_hw_power_up(void);
void iris_hw_power_down(void);
void iris_hw_raise_intr(void);
void iris_hw_clear_intr(uint32_t *status_out);
void iris_hw_uc_zero(uint32_t off, uint32_t len);
void iris_hw_uc_write(uint32_t off, const void *src, uint32_t len);
void iris_hw_uc_read(uint32_t off, void *dst, uint32_t len);
void iris_hw_sfr_write32(uint32_t off, uint32_t val);

int  iris_hw_dma_alloc_mapped(struct iris_dma_buf *b, uint32_t iova, uint32_t size, bool pixel_cb);
void iris_hw_dma_free_mapped(struct iris_dma_buf *b);
void iris_hw_check_smmu_faults(uint32_t *ns_fsr_out, uint32_t *pix_fsr_out, bool log_it);
void iris_hw_opp_get_mhz(uint32_t opp_idx, uint32_t *mvs0_mhz_out, uint32_t *mvs0c_mhz_out);
bool iris_hw_any_input_inflight(void);
void iris_hw_opp_apply(uint32_t target_idx);
void iris_hw_opp_recalc(void);

int  iris_hfi_setup_queues(void);
int  iris_hfi_ctrl_init(void);
void iris_hfi_pc_prep(void);
int  iris_hfi_session_open(struct iris_session_open *req, int owner_pid);
int  iris_hfi_decode_frame(struct iris_decode_frame *req, int owner_pid);
int  iris_hfi_session_flush(uint32_t session_id, int owner_pid);
int  iris_hfi_session_close(uint32_t session_id, int owner_pid);
void iris_hfi_reclaim_owner(int owner_pid);

#endif /* _HAKIOS_IRIS_SM8850_PRIVATE_H_ */
