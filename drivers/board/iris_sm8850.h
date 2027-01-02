/*
 * Public ioctl ABI for SM8850 (popsicle / Canoe) Iris VPU v4.0 (/dev/hakios-iris).
 * Phase 1 (v2/v3): safe bisect bring-up (step 1..6), probe, power up/down/cycle.
 * Phase 2 M2.1 (v4): HFI Gen2 hardware decode session (H.264/HEVC -> Linear NV12).
 * Opt-in via boot-arg iris=1.
 */
#ifndef _HAKIOS_IRIS_SM8850_H_
#define _HAKIOS_IRIS_SM8850_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define IRIS_ABI_VERSION                4u

#define IRIS_INFO_DEV_PRESENT           0x01u
#define IRIS_INFO_FW_PRESENT            0x02u
#define IRIS_INFO_HW_READY              0x04u
#define IRIS_INFO_ENCODER               0x08u
#define IRIS_INFO_HEVC_MAIN10           0x10u
#define IRIS_INFO_DECODER               0x20u
#define IRIS_INFO_VP9_DEC               0x40u
#define IRIS_INFO_AV1_DEC               0x80u

#define IRIS_CODEC_H264                 1u
#define IRIS_CODEC_HEVC                 3u
#define IRIS_CODEC_VP9                  5u
#define IRIS_CODEC_AV1                  7u

#define IRIS_DEC_FLAG_DRAIN             0x01u
#define IRIS_DEC_FLAG_POLL              0x02u
#define IRIS_DEC_FLAG_EOS               0x04u
#define IRIS_DEC_FLAG_SYNC_WAIT         0x08u

struct iris_info {
	uint32_t abi_version;
	uint32_t flags;
	uint32_t max_sessions;
	uint32_t active_sessions;
	uint32_t smmu_cb;
	uint32_t fw_size;
	uint32_t power_cycles;
	uint32_t smmu_faults;
	int32_t  last_err;
	uint32_t pixel_cb;
	char     fw_version[64];
};

struct iris_probe_result {
	uint32_t vidcc_misc_ao_en;
	uint32_t vidcc_mvs0c_gdscr;
	uint32_t vidcc_mvs0_gdscr;
	uint32_t vidcc_mvs0a_gdscr;
	uint32_t vidcc_mvs0_vpp0_gdscr;
	uint32_t vidcc_mvs0_vpp1_gdscr;
	uint32_t smmu_idr0;
	uint32_t smmu_idr1;
	uint32_t smmu_scr0;
	uint32_t smmu_sgfsr;
	uint32_t smmu_free_cbs;
	uint32_t smmu_num_smr;
	uint32_t smmu_num_cb;
	uint32_t reserved;
};

struct iris_step_result {
	uint32_t step;          /* input: 1..6 */
	int32_t  err;           /* output: 0 or errno */
	uint32_t stage_reached; /* output: bitmask of passed sub-stages */
	uint32_t reg0;          /* step-specific readback */
	uint32_t reg1;
	uint32_t reg2;
	uint32_t reg3;
	uint32_t sgfsr;
	uint32_t cb_fsr;
	uint32_t smmu_cb;
	char     msg[96];
};

struct iris_session_open {
	uint32_t session_id;    /* output */
	uint32_t codec_type;    /* input: IRIS_CODEC_H264 / IRIS_CODEC_HEVC */
	uint32_t width;         /* input hint (e.g. 1920) */
	uint32_t height;        /* input hint (e.g. 1080) */
	uint32_t flags;         /* input: reserved (0) */
	int32_t  err;           /* output: 0 or errno */
};

struct iris_decode_frame {
	uint32_t session_id;        /* input */
	uint32_t flags;             /* input: IRIS_DEC_FLAG_* */
	uint64_t bitstream_ptr;     /* input: userland Annex-B pointer */
	uint32_t bitstream_len;     /* input: bytes (0 when polling/draining) */
	uint32_t reserved0;
	uint64_t pts_us;            /* in/out */
	uint64_t out_ptr;           /* input: userland linear NV12/P010 buffer */
	uint32_t out_cap;           /* input: output buffer capacity bytes */
	uint32_t out_bytes;         /* output: bytes copied */
	uint32_t width;             /* output: display width */
	uint32_t height;            /* output: display height */
	uint32_t y_stride;          /* output: bytes per Y row */
	uint32_t y_scanlines;       /* output: Y plane height */
	uint32_t uv_stride;         /* output: bytes per UV row */
	uint32_t uv_scanlines;      /* output: UV plane height */
	uint32_t pic_type;          /* output: HFI_GEN2_PICTURE_* */
	uint32_t color_info;        /* output: packed HFI_PROP_SIGNAL_COLOR_INFO */
	uint32_t frame_ready;       /* output: 1 if a frame was copied */
	uint32_t is_10bit;          /* output: 1 for P010, 0 for NV12 */
	uint32_t cb_fsr;            /* output: non_secure_cb FSR masked */
	uint32_t pixel_cb_fsr;      /* output: non_secure_pixel_cb FSR masked */
	int32_t  err;               /* output: 0 or errno */
	uint32_t reserved1;
};

#define IRIS_IOCTL_GET_INFO             _IOR('I', 1, struct iris_info)
#define IRIS_IOCTL_PROBE_HW             _IOR('I', 2, struct iris_probe_result)
#define IRIS_IOCTL_POWER_UP             _IO('I', 3)
#define IRIS_IOCTL_POWER_DOWN           _IO('I', 4)
#define IRIS_IOCTL_POWER_CYCLE          _IOWR('I', 5, uint32_t)
#define IRIS_IOCTL_BRINGUP_STEP         _IOWR('I', 6, struct iris_step_result)
#define IRIS_IOCTL_SESSION_OPEN         _IOWR('I', 7, struct iris_session_open)
#define IRIS_IOCTL_DECODE_FRAME         _IOWR('I', 8, struct iris_decode_frame)
#define IRIS_IOCTL_SESSION_FLUSH        _IOW('I', 9, uint32_t)
#define IRIS_IOCTL_SESSION_CLOSE        _IOW('I', 10, uint32_t)

#endif /* _HAKIOS_IRIS_SM8850_H_ */
