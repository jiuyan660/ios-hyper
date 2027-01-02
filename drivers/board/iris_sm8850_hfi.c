/*
 * HFI Gen2 queue setup, Canoe VPU40 CTRL_INIT (with 7 UBWC config props),
 * real SYS_IMAGE_VERSION query (0x03000001), DBGQ drain, and Phase 2 M2.1
 * H.264/HEVC hardware decode session -> Linear NV12/P010 via CB78 pixel_cb.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <sys/proc.h>
#include <libkern/libkern.h>

#include "cache.h"
#include "iris_sm8850_private.h"

static uint32_t g_msgq_log_cnt;

static uint64_t
iris_now_ns(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

static void
iris_sleep_step(uint32_t iter)
{
	if (iter < 10u) {
		delay(100);
	} else {
		struct timespec ts = { 0, 2000000L }; /* 2 ms, releases g_iris.lock safely */
		(void)msleep(&g_iris, g_iris.lock, PZERO, "iris_hfi", &ts);
	}
}

struct iris_pkt_buf {
	uint8_t  data[IRIS_HFI_TX_BUF_SIZE];
	uint32_t len;
};

static inline uint32_t
iris_align(uint32_t v, uint32_t a)
{
	return (v + a - 1u) & ~(a - 1u);
}

static uint32_t
iris_qhdr_off(uint32_t idx)
{
	return IRIS_HFI_QHDR_OFF + idx * (uint32_t)sizeof(struct hfi_queue_header);
}

static void
pkt_begin(struct iris_pkt_buf *b, uint32_t session_id)
{
	struct hfi_header *h = (struct hfi_header *)b->data;
	memset(h, 0, sizeof(*h));
	h->size = (uint32_t)sizeof(*h);
	h->session_id = session_id;
	h->header_id = ++g_iris.next_pkt_id;
	b->len = (uint32_t)sizeof(*h);
}

static bool
pkt_add(struct iris_pkt_buf *b, uint32_t type, uint32_t flags, uint32_t info,
    uint32_t port, const void *payload, uint32_t payload_bytes)
{
	uint32_t psize = iris_align((uint32_t)sizeof(struct hfi_packet) + payload_bytes, 4u);
	if (b->len + psize > sizeof(b->data)) return false;
	struct hfi_packet *p = (struct hfi_packet *)(b->data + b->len);
	memset(p, 0, psize);
	p->size = psize;
	p->type = type;
	p->flags = flags;
	p->payload_info = info;
	p->port = port;
	p->packet_id = ++g_iris.next_pkt_id;
	if (payload_bytes > 0 && payload != NULL) {
		memcpy(p + 1, payload, payload_bytes);
	}
	b->len += psize;
	struct hfi_header *h = (struct hfi_header *)b->data;
	h->size = b->len;
	h->num_packets++;
	return true;
}

static bool
pkt_add_u32(struct iris_pkt_buf *b, uint32_t type, uint32_t flags, uint32_t info,
    uint32_t port, uint32_t val)
{
	return pkt_add(b, type, flags, info, port, &val, sizeof(val));
}

int
iris_hfi_setup_queues(void)
{
	iris_hw_uc_zero(0u, 0x400u);
	iris_hw_sfr_write32(0u, IRIS_IOVA_SFR_SIZE);

	struct hfi_queue_table_header thdr;
	memset(&thdr, 0, sizeof(thdr));
	thdr.version = 0u;
	thdr.size = 0x1c8u;
	thdr.qhdr0_offset = IRIS_HFI_QHDR_OFF;
	thdr.qhdr_size = (uint32_t)sizeof(struct hfi_queue_header);
	thdr.num_q = 3u;
	thdr.num_active_q = 3u;
	iris_hw_uc_write(0u, &thdr, (uint32_t)sizeof(thdr));

	const uint32_t qoffs[3] = { IRIS_HFI_CMDQ_OFF, IRIS_HFI_MSGQ_OFF, IRIS_HFI_DBGQ_OFF };
	for (uint32_t i = 0; i < 3u; i++) {
		struct hfi_queue_header q;
		memset(&q, 0, sizeof(q));
		q.status = 1u;
		q.start_addr = IRIS_IOVA_UC_BASE + qoffs[i];
		q.type = 0x01010000u | i;
		q.q_size = IRIS_HFI_Q_DWORDS;
		q.pkt_size = 0u;
		q.rx_wm = 1u;
		q.tx_wm = 1u;
		q.rx_req = (i == 2u) ? 0u : 1u;
		q.tx_req = 0u;
		iris_hw_uc_write(iris_qhdr_off(i), &q, (uint32_t)sizeof(q));
	}
	hakios_barrier();
	return 0;
}

static int
iris_cmdq_write(const struct iris_pkt_buf *b)
{
	struct hfi_queue_header q;
	iris_hw_uc_read(iris_qhdr_off(0), &q, (uint32_t)sizeof(q));
	uint32_t dwords = (b->len + 3u) / 4u;
	if (dwords == 0 || dwords >= q.q_size) return EINVAL;

	uint32_t free_dw = (q.read_idx > q.write_idx) ?
	    (q.read_idx - q.write_idx - 1u) :
	    (q.q_size - q.write_idx + q.read_idx - 1u);
	if (dwords > free_dw) return EAGAIN;

	uint32_t widx = q.write_idx;
	uint32_t remain = q.q_size - widx;
	if (dwords <= remain) {
		iris_hw_uc_write(IRIS_HFI_CMDQ_OFF + widx * 4u, b->data, dwords * 4u);
	} else {
		uint32_t first_bytes = remain * 4u;
		iris_hw_uc_write(IRIS_HFI_CMDQ_OFF + widx * 4u, b->data, first_bytes);
		iris_hw_uc_write(IRIS_HFI_CMDQ_OFF, b->data + first_bytes, dwords * 4u - first_bytes);
	}
	q.write_idx = (widx + dwords) % q.q_size;
	hakios_barrier();
	iris_hw_uc_write(iris_qhdr_off(0), &q, (uint32_t)sizeof(q));
	iris_hw_raise_intr();
	return 0;
}

static uint32_t
iris_q_read_one(uint32_t qidx, uint32_t qoff, uint8_t *dst, uint32_t cap)
{
	struct hfi_queue_header q;
	iris_hw_uc_read(iris_qhdr_off(qidx), &q, (uint32_t)sizeof(q));
	if (q.read_idx == q.write_idx) return 0;

	uint32_t ridx = q.read_idx;
	uint32_t avail = (q.write_idx >= ridx) ? (q.write_idx - ridx) : (q.q_size - ridx + q.write_idx);
	if (avail * 4u < sizeof(struct hfi_header)) return 0;

	struct hfi_header hdr;
	uint32_t first = (q.q_size - ridx) * 4u;
	if (first >= sizeof(hdr)) {
		iris_hw_uc_read(qoff + ridx * 4u, &hdr, (uint32_t)sizeof(hdr));
	} else {
		iris_hw_uc_read(qoff + ridx * 4u, &hdr, first);
		iris_hw_uc_read(qoff, (uint8_t *)&hdr + first, (uint32_t)sizeof(hdr) - first);
	}
	uint32_t total_dwords = (hdr.size + 3u) / 4u;
	if (hdr.size < sizeof(hdr) || total_dwords == 0 || total_dwords > avail) {
		return 0;
	}
	uint32_t copy_bytes = (hdr.size <= cap) ? hdr.size : cap;
	if (first >= copy_bytes) {
		iris_hw_uc_read(qoff + ridx * 4u, dst, copy_bytes);
	} else {
		iris_hw_uc_read(qoff + ridx * 4u, dst, first);
		iris_hw_uc_read(qoff, dst + first, copy_bytes - first);
	}
	q.read_idx = (ridx + total_dwords) % q.q_size;
	iris_hw_uc_write(iris_qhdr_off(qidx), &q, (uint32_t)sizeof(q));
	return copy_bytes;
}

static void
iris_drain_dbgq(void)
{
	uint8_t tmp[512];
	for (uint32_t n = 0; n < 8u; n++) {
		uint32_t len = iris_q_read_one(2u, IRIS_HFI_DBGQ_OFF, tmp, sizeof(tmp) - 1u);
		if (len == 0) break;
		tmp[len] = '\0';
		if (len > sizeof(struct hfi_header) + sizeof(struct hfi_packet)) {
			const char *s = (const char *)(tmp + sizeof(struct hfi_header) + sizeof(struct hfi_packet));
			printf("iris: dbgq: %.120s\n", s);
		}
	}
}

static bool
iris_queue_buffer(uint32_t wire_sid, uint32_t port, uint32_t buf_type, uint32_t idx,
    uint32_t iova, uint32_t buf_size, uint32_t data_size, uint64_t pts_us, uint32_t flags)
{
	struct hfi_buffer hb;
	memset(&hb, 0, sizeof(hb));
	hb.type = buf_type;
	hb.index = idx;
	hb.base_address = (uint64_t)iova;
	hb.buffer_size = buf_size;
	hb.data_size = data_size;
	hb.timestamp = pts_us;
	hb.flags = flags | HFI_BUF_HOST_FLAGS_CB_NON_SECURE;

	struct iris_pkt_buf b;
	pkt_begin(&b, wire_sid);
	return pkt_add(&b, HFI_CMD_BUFFER, HFI_HOST_FLAGS_INTR_REQUIRED, HFI_PAYLOAD_STRUCTURE,
	    port, &hb, (uint32_t)sizeof(hb)) && iris_cmdq_write(&b) == 0;
}

static bool
iris_send_cmd(uint32_t wire_sid, uint32_t type, uint32_t port, uint32_t flags,
    bool has_u32, uint32_t val, uint32_t *pkt_id_out)
{
	struct iris_pkt_buf b;
	pkt_begin(&b, wire_sid);
	bool ok = has_u32 ?
	    pkt_add_u32(&b, type, flags, HFI_PAYLOAD_U32, port, val) :
	    pkt_add(&b, type, flags, HFI_PAYLOAD_NONE, port, NULL, 0);
	if (!ok) return false;
	if (pkt_id_out) *pkt_id_out = ((const struct hfi_packet *)(b.data + sizeof(struct hfi_header)))->packet_id;
	return iris_cmdq_write(&b) == 0;
}

/* ---- CTRL_INIT with exact Canoe ubwc_config_canoe (msm_video.ko verified) ---- */

int
iris_hfi_ctrl_init(void)
{
	if (!g_iris.powered) return ENODEV;

	struct iris_pkt_buf b;
	const uint32_t cmd_flags = HFI_HOST_FLAGS_INTR_REQUIRED |
	    HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_NON_DISCARDABLE;

	pkt_begin(&b, 0u);
	pkt_add_u32(&b, HFI_CMD_INIT, cmd_flags, HFI_PAYLOAD_U32, HFI_PORT_NONE, 1u);
	uint32_t init_pid = g_iris.next_pkt_id;
	/* ubwc_config_canoe: {8, 32, 16, 0, 1, 1, 1} */
	pkt_add_u32(&b, HFI_PROP_UBWC_MAX_CHANNELS, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, 8u);
	pkt_add_u32(&b, HFI_PROP_UBWC_MAL_LENGTH, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, 32u);
	pkt_add_u32(&b, HFI_PROP_UBWC_HBB, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, 16u);
	pkt_add_u32(&b, HFI_PROP_UBWC_BANK_SWZL_LEVEL1, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, 0u);
	pkt_add_u32(&b, HFI_PROP_UBWC_BANK_SWZL_LEVEL2, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, 1u);
	pkt_add_u32(&b, HFI_PROP_UBWC_BANK_SWZL_LEVEL3, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, 1u);
	pkt_add_u32(&b, HFI_PROP_UBWC_BANK_SPREADING, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, 1u);

	int err = iris_cmdq_write(&b);
	if (err != 0) return err;

	uint8_t *msg = g_iris.hfi_rx_buf;
	for (uint32_t i = 0; i < 2000u; i++) {
		uint32_t st = 0;
		iris_hw_clear_intr(&st);
		uint32_t len;
		while ((len = iris_q_read_one(1u, IRIS_HFI_MSGQ_OFF, msg, IRIS_HFI_RX_BUF_SIZE)) >= sizeof(struct hfi_header)) {
			const struct hfi_header *hdr = (const struct hfi_header *)msg;
			uint32_t off = (uint32_t)sizeof(*hdr);
			for (uint32_t p = 0; p < hdr->num_packets && off + sizeof(struct hfi_packet) <= len; p++) {
				const struct hfi_packet *pkt = (const struct hfi_packet *)(msg + off);
				if (pkt->size < sizeof(struct hfi_packet) || off + pkt->size > len) break;
				if ((pkt->flags & (HFI_FW_FLAGS_SYSTEM_ERROR | HFI_FW_FLAGS_SESSION_ERROR)) != 0) {
					printf("iris: HFI_CMD_INIT error type=%#x flags=%#x\n", pkt->type, pkt->flags);
					iris_drain_dbgq();
					return EIO;
				}
				if (pkt->type == HFI_PROP_SYS_IMAGE_VERSION && pkt->size > sizeof(struct hfi_packet)) {
					size_t vlen = pkt->size - sizeof(struct hfi_packet);
					if (vlen >= sizeof(g_iris.fw_version)) vlen = sizeof(g_iris.fw_version) - 1;
					memcpy(g_iris.fw_version, msg + off + sizeof(struct hfi_packet), vlen);
					g_iris.fw_version[vlen] = '\0';
				}
				if (pkt->type == HFI_CMD_INIT && (pkt->packet_id == init_pid || (pkt->flags & HFI_FW_FLAGS_SUCCESS) != 0)) {
					g_iris.hfi_ready = true;
					/* Query real firmware version via HFI_PROP_SYS_IMAGE_VERSION (0x03000001, flags=0xb, HFI_PAYLOAD_NONE) */
					if (g_iris.fw_version[0] == '\0') {
						pkt_begin(&b, 0u);
						pkt_add(&b, HFI_PROP_SYS_IMAGE_VERSION,
						    0xbu, HFI_PAYLOAD_NONE, HFI_PORT_NONE, NULL, 0);
						if (iris_cmdq_write(&b) == 0) {
							for (uint32_t j = 0; j < 200u; j++) {
								uint32_t vlen_msg = iris_q_read_one(1u, IRIS_HFI_MSGQ_OFF, msg, IRIS_HFI_RX_BUF_SIZE);
								if (vlen_msg >= sizeof(struct hfi_header) + sizeof(struct hfi_packet)) {
									const struct hfi_header *vh = (const struct hfi_header *)msg;
									uint32_t voff = (uint32_t)sizeof(*vh);
									for (uint32_t vp = 0; vp < vh->num_packets && voff + sizeof(struct hfi_packet) <= vlen_msg; vp++) {
										const struct hfi_packet *vpkt = (const struct hfi_packet *)(msg + voff);
										if (vpkt->size < sizeof(struct hfi_packet) || voff + vpkt->size > vlen_msg) break;
										printf("iris: init_extra type=%#x flags=%#x info=%#x sz=%u\n",
										    vpkt->type, vpkt->flags, vpkt->payload_info, vpkt->size);
										if (vpkt->type == HFI_PROP_SYS_IMAGE_VERSION && vpkt->size > sizeof(struct hfi_packet)) {
											size_t sl = vpkt->size - sizeof(struct hfi_packet);
											if (sl >= sizeof(g_iris.fw_version)) sl = sizeof(g_iris.fw_version) - 1;
											memcpy(g_iris.fw_version, msg + voff + sizeof(struct hfi_packet), sl);
											g_iris.fw_version[sl] = '\0';
										}
										voff += vpkt->size;
									}
									if (g_iris.fw_version[0] != '\0') break;
								}
								delay(1000);
							}
						}
					}
					if (g_iris.fw_version[0] == '\0') {
						strlcpy(g_iris.fw_version, "vfw-4.0:unknown", sizeof(g_iris.fw_version));
					}
					printf("iris: HFI_CMD_INIT OK (flags=%#x fw=%s)\n", pkt->flags, g_iris.fw_version);
					return 0;
				}
				off += pkt->size;
			}
		}
		delay(1000);
	}
	printf("iris: HFI_CMD_INIT timeout\n");
	iris_drain_dbgq();
	return ETIMEDOUT;
}

/* ---- Phase 2 M2.1 Decoder Session ---- */

enum {
	PSC_RES = 0, PSC_CROP_LT, PSC_DEPTH, PSC_CODED, PSC_MIN_COUNT,
	PSC_POC, PSC_PROFILE, PSC_LEVEL, PSC_TIER, PSC_COLOR, PSC_CROP_RB,
	PSC_AV1_FILM_GRAIN, PSC_AV1_SUPER_BLOCK
};

static const uint32_t iris_avc_psc_props[] = {
	HFI_PROP_BITSTREAM_RESOLUTION, HFI_PROP_CROP_OFFSETS, HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
	HFI_PROP_CODED_FRAMES, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PROP_PIC_ORDER_CNT_TYPE,
	HFI_PROP_PROFILE, HFI_PROP_LEVEL, HFI_PROP_SIGNAL_COLOR_INFO
};
static const uint32_t iris_hevc_psc_props[] = {
	HFI_PROP_BITSTREAM_RESOLUTION, HFI_PROP_CROP_OFFSETS, HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
	HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PROP_PROFILE, HFI_PROP_LEVEL,
	HFI_PROP_TIER, HFI_PROP_SIGNAL_COLOR_INFO
};
static const uint32_t iris_vp9_psc_props[] = {
	HFI_PROP_BITSTREAM_RESOLUTION, HFI_PROP_CROP_OFFSETS, HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
	HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PROP_PROFILE, HFI_PROP_LEVEL,
	HFI_PROP_SIGNAL_COLOR_INFO
};
static const uint32_t iris_av1_psc_props[] = {
	HFI_PROP_BITSTREAM_RESOLUTION, HFI_PROP_CROP_OFFSETS, HFI_PROP_LUMA_CHROMA_BIT_DEPTH,
	HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_PROP_AV1_FILM_GRAIN_PRESENT,
	HFI_PROP_AV1_SUPER_BLOCK_ENABLED, HFI_PROP_PROFILE, HFI_PROP_LEVEL,
	HFI_PROP_TIER, HFI_PROP_SIGNAL_COLOR_INFO
};

static int
iris_psc_idx(uint32_t type)
{
	switch (type) {
	case HFI_PROP_BITSTREAM_RESOLUTION: return PSC_RES;
	case HFI_PROP_CROP_OFFSETS: return PSC_CROP_LT;
	case HFI_PROP_LUMA_CHROMA_BIT_DEPTH: return PSC_DEPTH;
	case HFI_PROP_CODED_FRAMES: return PSC_CODED;
	case HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT: return PSC_MIN_COUNT;
	case HFI_PROP_PIC_ORDER_CNT_TYPE: return PSC_POC;
	case HFI_PROP_PROFILE: return PSC_PROFILE;
	case HFI_PROP_LEVEL: return PSC_LEVEL;
	case HFI_PROP_TIER: return PSC_TIER;
	case HFI_PROP_AV1_FILM_GRAIN_PRESENT: return PSC_AV1_FILM_GRAIN;
	case HFI_PROP_AV1_SUPER_BLOCK_ENABLED: return PSC_AV1_SUPER_BLOCK;
	case HFI_PROP_SIGNAL_COLOR_INFO: return PSC_COLOR;
	default: return -1;
	}
}

static uint32_t
iris_qc08c_size_wh(uint32_t w, uint32_t h)
{
	uint32_t y_stride = iris_align(w, 128u);
	uint32_t y_scan = iris_align(h, 32u);
	uint32_t y_meta_s = iris_align((w + 31u) / 32u, 64u);
	uint32_t y_meta_h = iris_align((h + 7u) / 8u, 16u);
	uint32_t uv_h = (h + 1u) / 2u;
	uint32_t uv_scan = iris_align(uv_h, 32u);
	uint32_t uv_meta_s = iris_align((w + 31u) / 32u, 64u);
	uint32_t uv_meta_h = iris_align((uv_h + 7u) / 8u, 16u);
	return iris_align(y_stride * y_scan, 4096u) + iris_align(y_meta_s * y_meta_h, 4096u) +
	    iris_align(y_stride * uv_scan, 4096u) + iris_align(uv_meta_s * uv_meta_h, 4096u);
}

static void
iris_dec_internal_sizes(uint32_t codec_type, uint32_t w, uint32_t h, uint32_t sizes[7])
{
	uint32_t mw = (w + 15u) / 16u, mh = (h + 15u) / 16u;
	if (codec_type == IRIS_CODEC_VP9) {
		/* VPU4X exact sizing from torvalds/linux qcom/iris iris_vpu_buffer.{c,h} (num_vpp_pipes=4 safe upper bound). */
		const uint32_t pipes = 4u;
		uint32_t pixels = iris_align(w, 16u) * iris_align(h, 16u);
		uint32_t yuv = (pixels < 1280u * 736u ? 1280u * 736u : pixels) * 3u / 2u;
		uint32_t bin_hdr = iris_align(((yuv * 1u / 2u) * 2u) / pipes, 256u);
		uint32_t bin_res = iris_align(((yuv * 3u / 2u) * 2u) / pipes, 256u);
		sizes[0] = (bin_hdr + bin_res) * pipes;
		sizes[1] = 0u; /* VP9 COMV lives inside PERSIST */
		sizes[2] = 0u; /* VP9 NON_COMV unused */
		uint32_t aw = iris_align(iris_align(w, 8u), 64u);
		uint32_t lcu = 64u;
		uint32_t lcu_w = (w + lcu - 1u) / lcu;
		uint32_t lcu_h = (h + lcu - 1u) / lcu;
		uint32_t top = iris_align(((aw >> 6) * 64u * 8u) + 256u, 256u);
		top += iris_align(((w + 15u) >> 4) * 64u, 256u);
		uint32_t pe16 = ((w + 15u) / 16u) * 96u;
		uint32_t pe32 = ((w + 31u) / 32u) * 192u;
		uint32_t pe64 = ((w + 63u) / 64u) * 384u;
		uint32_t pe = pe16 > pe32 ? pe16 : pe32;
		if (pe64 > pe) pe = pe64;
		top = iris_align(top + pe, 256u);
		top += iris_align(256u * lcu_w, 256u) * 3u;
		top += iris_align(256u * 8u * lcu_w, 256u) * 5u;
		uint32_t nlcu_p = (lcu_h / pipes) + (lcu_h % pipes);
		uint32_t fe_left = iris_align(256u * nlcu_p, 256u) * 4u +
		    iris_align(256u * 8u * nlcu_p, 256u) * 2u +
		    iris_align(256u * 3u * nlcu_p, 256u) +
		    iris_align(256u * 4u * nlcu_p, 256u) +
		    iris_align(256u * 24u * nlcu_p, 256u) * 4u;
		fe_left *= pipes;
		uint32_t se16 = ((h + 15u) >> 4) * 16u;
		uint32_t se32 = ((h + 31u) >> 5) * 16u;
		uint32_t se64 = ((h + 63u) >> 6) * 16u;
		uint32_t se = se16 > se32 ? se16 : se32;
		if (se64 > se) se = se64;
		uint32_t se_left = iris_align(se, 256u);
		uint32_t max_th = lcu_h * lcu + 8u;
		uint32_t dpb_opb = iris_align(3u * ((max_th >> 3) * 256u), 256u) * 2u;
		uint32_t qp = iris_align(lcu_w * lcu_h * 128u, 256u);
		sizes[3] = top + fe_left + (se_left * pipes) + (dpb_opb * pipes) * 2u + qp;
		uint32_t vp9_comv = (((8192u + 63u) >> 6) * ((4320u + 63u) >> 6) * 8u * 8u * 2u * 8u);
		sizes[4] = iris_align(36u * 3840u, 256u) +
		    (iris_align(vp9_comv, 256u) * 2u) +
		    iris_align(34u, 256u) +
		    iris_align(3u * 128u, 256u) +
		    iris_align(32u * 512u, 256u) +
		    iris_align(32u * 6400u, 256u) +
		    4096u;
		sizes[5] = 0u; /* PARTIAL_DATA unused for VP9 */
		sizes[6] = iris_align(iris_qc08c_size_wh(w, h) * 8u, 65536u);
		for (uint32_t i = 0; i < 6u; i++) {
			if (sizes[i] > 0) sizes[i] = iris_align(sizes[i], 65536u);
		}
		printf("iris: dec sizes codec=%u %ux%u bin=%#x comv=%#x non_comv=%#x line=%#x persist=%#x\n",
		    codec_type, w, h, sizes[0], sizes[1], sizes[2], sizes[3], sizes[4]);
		return;
	}
	if (codec_type == IRIS_CODEC_AV1) {
		/* Exact formulas from torvalds/linux qcom/iris iris_vpu_buffer.{c,h} (non-DRAP, num_vpp_pipes=4). */
		const uint32_t pipes = 4u;
		uint32_t aw16 = iris_align(w, 16u), ah16 = iris_align(h, 16u);
		uint32_t pixels = aw16 * ah16;
		uint32_t yuv = (pixels < 1280u * 736u ? 1280u * 736u : pixels) * 3u / 2u;
		uint32_t bin_hdr = iris_align((yuv * 2u) / pipes, 256u) * pipes;
		uint32_t bin_res = iris_align((yuv * 2u) / pipes, 256u) * pipes;
		sizes[0] = bin_hdr + bin_res;
		/* Upstream output_min_count(AV1)=11; must match HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT & COMV_BUFFER_COUNT at 4K too. */
		uint32_t comv_cnt = 11u;
		uint32_t n64 = ((w + 63u) / 64u) * ((h + 63u) / 64u) * 512u;
		uint32_t n128 = ((w + 127u) / 128u) * ((h + 127u) / 128u) * 2816u;
		uint32_t lmax = n64 > n128 ? n64 : n128;
		sizes[1] = 2u * iris_align(lmax, 256u) * comv_cnt;
		sizes[2] = 0u; /* NON_COMV unused for AV1 */
		uint32_t aw128 = iris_align(w, 128u), ah128 = iris_align(h, 128u);
		uint32_t fe_td = aw128 * 20u + (aw128 / 2u) * 12u * 2u;
		uint32_t fe_tc = 10u * ((w + 63u) / 64u) * 16u;
		uint32_t fe_ld =
		    32u * (ah128 + ah128 / 64u * 16u) +
		    16u * (ah128 / 2u + ah128 / 64u * 8u) * 2u +
		    24u * (ah128 + ah128 / 64u * 16u) +
		    24u * (ah128 / 2u + ah128 / 64u * 12u) * 2u +
		    24u * (ah128 + ah128 / 64u * 16u) +
		    16u * (ah128 + ah128 / 64u * 16u) +
		    16u * (ah128 / 2u + ah128 / 64u * 12u) * 2u;
		uint32_t fe_lc = 16u * ((ah128 / 16u) + (ah128 / 64u)) + 3u * 16u * (ah128 / 64u);
		uint32_t se_tc = ((w + 7u) / 8u) * 16u;
		uint32_t se16 = ((h + 15u) / 16u) * 16u;
		uint32_t se32 = ((h + 31u) / 32u) * 16u;
		uint32_t se64 = ((h + 63u) / 64u) * 16u;
		uint32_t se_lc = se16 > se32 ? se16 : se32;
		if (se64 > se_lc) se_lc = se64;
		uint32_t pe16 = ((w + 15u) / 16u) * 96u;
		uint32_t pe32 = ((w + 31u) / 32u) * 192u;
		uint32_t pe64 = ((w + 63u) / 64u) * 384u;
		uint32_t pe_td = pe16 > pe32 ? pe16 : pe32;
		if (pe64 > pe_td) pe_td = pe64;
		uint32_t vsp1 = ((w + 63u) / 64u) * 1280u;
		uint32_t vsp2 = ((w + 127u) / 128u) * 2304u;
		uint32_t vsp_t = vsp1 > vsp2 ? vsp1 : vsp2;
		uint32_t rmd = (iris_align(h, 8u) / 2u) * 64u;
		uint32_t qp = ((w + 63u) / 64u) * ((h + 63u) / 64u) * 128u;
		uint32_t opb8 = ((iris_align(w, 128u) + 31u) / 32u + 63u) * 256u;
		uint32_t opb10 = ((iris_align(w, 256u) + 47u) / 48u + 63u) * 256u;
		uint32_t opb = opb8 > opb10 ? opb8 : opb10;
		uint32_t top = iris_align(iris_align(w, 32u) / 32u * 256u, 256u) + 31u * 256u;
		if (top < 32u * iris_align(h, 8u)) top = 32u * iris_align(h, 8u);
		uint32_t vpss = 2u * top + 2u * iris_align(iris_align(h, 8u) / 2u * 64u, 32u);
		uint32_t line = iris_align(fe_td, 256u) + iris_align(fe_tc, 256u) +
		    iris_align(fe_ld, 256u) * pipes + iris_align(fe_lc, 256u) * pipes +
		    iris_align(se_lc, 256u) * pipes + iris_align(se_tc, 256u) +
		    iris_align(pe_td, 256u) + iris_align(vsp_t, 256u) +
		    iris_align(rmd, 256u) * 2u + iris_align(qp, 256u);
		line = iris_align(line + opb, 256u);
		/* VPU4X AV1 line/persist headroom (sized so 1080p/3840x2160/4096x2160 10-bit 11-DPB fit <=320 MiB stride) */
		sizes[3] = iris_align((line + vpss) * 3u, 256u);
		/* persist (non-DRAP base ~1.88 MiB, 6 MiB floor for VPU4X struct growth) */
		uint32_t persist_base = iris_align(768u * 2u + 512u + 16u * (65536u + 3328u) +
		    16u * (1280u + 2u * 22784u) + 4096u + 512u * 16u, 256u) + 65536u;
		sizes[4] = (persist_base < 0x600000u) ? 0x600000u : persist_base;
		/* partial_data = max(ibc_nv12_ubwc, ibc_tp10_ubwc); 192 is not power-of-two */
		uint32_t ibc8 = iris_qc08c_size_wh(w, h);
		uint32_t w192 = ((w + 191u) / 192u) * 192u;
		uint32_t ys10 = iris_align(w192 * 4u / 3u, 256u);
		uint32_t yh10 = iris_align(h, 16u);
		uint32_t uvh10 = iris_align((h + 1u) >> 1, 16u);
		uint32_t ms10 = iris_align((w + 47u) / 48u, 64u);
		uint32_t mh10 = iris_align((h + 3u) / 4u, 16u);
		uint32_t ums10 = iris_align((((w + 1u) >> 1) + 23u) / 24u, 64u);
		uint32_t umh10 = iris_align((((h + 1u) >> 1) + 3u) / 4u, 16u);
		uint32_t ibc10 = iris_align(ys10 * yh10, 4096u) + iris_align(ys10 * uvh10, 4096u) +
		    iris_align(ms10 * mh10, 4096u) + iris_align(ums10 * umh10, 4096u);
		sizes[5] = iris_align(ibc8 > ibc10 ? ibc8 : ibc10, 256u);
		sizes[6] = iris_align(iris_qc08c_size_wh(w, h) * 8u, 65536u);
		for (uint32_t i = 0; i < 6u; i++) {
			if (sizes[i] > 0) sizes[i] = iris_align(sizes[i], 65536u);
		}
		printf("iris: dec sizes codec=%u %ux%u bin=%#x comv=%#x non_comv=%#x line=%#x persist=%#x partial=%#x\n",
		    codec_type, w, h, sizes[0], sizes[1], sizes[2], sizes[3], sizes[4], sizes[5]);
		return;
	}
	uint32_t pixels = iris_align(w, 16u) * iris_align(h, 16u);
	uint32_t yuv = (pixels < 1280u * 736u ? 1280u * 736u : pixels) * 3u / 2u;
	uint32_t hdr_ratio = (codec_type == IRIS_CODEC_HEVC) ? 2u : 1u;
	sizes[0] = (iris_align(yuv * hdr_ratio / 4u, 256u) + iris_align(yuv * (4u - hdr_ratio) / 4u, 256u)) * 4u;
	uint32_t qp = iris_align(((w + 63u) / 64u) * ((h + 63u) / 64u) * 128u, 256u);
	uint32_t meta = iris_align(iris_align(h, 16u) * 32u, 256u);
	uint32_t top = iris_align(iris_align(w, 32u) / 32u * 256u, 256u) + 31u * 256u;
	if (top < 32u * iris_align(h, 8u)) top = 32u * iris_align(h, 8u);
	uint32_t vpss = 2u * top + 2u * iris_align(iris_align(h, 8u) / 2u * 64u, 32u);
	uint32_t comv_cnt = (w <= 1920u && h <= 1088u) ? 16u : 8u;
	if (codec_type == IRIS_CODEC_H264) {
		uint32_t rows = (mh + 1u) / 2u;
		uint32_t zero = iris_align(2u * iris_align(iris_align(mw * 4u, 16u) * rows, 64u), 512u);
		uint32_t mv = iris_align(2u * iris_align(iris_align(mw * 128u, 16u) * rows, 64u), 512u);
		sizes[1] = (zero + mv + 512u) * comv_cnt + 512u;
		uint32_t slices = iris_align(h, 32u) / 16u * 48u;
		if (slices > 1800u) slices = 1800u;
		sizes[2] = iris_align(slices * 128u, 256u) + iris_align(slices * 512u, 256u) + 32u * 2048u;
		sizes[3] = iris_align(640u * iris_align(w, 16u) * 3u, 256u) +
		    iris_align(64u * mw, 256u) + iris_align(64u * mh, 256u) * 4u +
		    iris_align(16u * mw, 256u) + iris_align(16u * mh, 256u) * 4u +
		    iris_align(384u * mw, 256u) + iris_align(128u * mw, 256u) + 2u * meta + qp + vpss;
		sizes[4] = 0xd0000u; /* msm_vidc_decoder_persist_size_iris4 H.264 non-secure = 0xc5a00 */
	} else {
		/* Iris4/Gen2 HEVC exact sizing (verified against msm_vidc_decoder_*_size_iris4 & nx789j). */
		uint32_t lcw = iris_align(w, 64u) / 16u, lch = iris_align(h, 64u) / 16u;
		uint32_t slices = iris_align(lcw * lch * 32u, 256u);
		if (slices > 3601u) slices = 3601u;
		uint32_t vpp = 2u * iris_align(slices, 4u) * 256u;
		if (vpp > 0x100000u) vpp = 0x100000u;
		sizes[1] = iris_align(mw * mh * 256u, 512u) * comv_cnt + 512u;
		sizes[2] = iris_align(2u * slices * 64u, 256u) + iris_align(vpp, 256u) +
		    iris_align(32u * 20u * 22u * 4u, 256u) + iris_align(4u * lcw * lch, 256u) +
		    32u * 2048u + 4096u;
		sizes[3] = iris_align(640u * (iris_align(w, 64u) + 8u) * 2u, 256u) +
		    iris_align(64u * lcw, 256u) + iris_align(64u * lch, 256u) * 4u +
		    iris_align(((h + 63u) / 8u) * 16u, 256u) * 4u + iris_align(128u * mw, 256u) +
		    iris_align(384u * mw, 256u) + iris_align(((w + 63u) / 64u) * 128u, 256u) +
		    iris_align(((h + 63u) / 64u) * 128u, 256u) * 4u + 4u * meta + qp + vpss;
		if (sizes[3] < 0x380000u) sizes[3] = 0x380000u;
		sizes[4] = 0xc0000u; /* msm_vidc_decoder_persist_size_iris4 HEVC non-secure = 0xb3100 */
	}
	sizes[5] = 0u; /* PARTIAL_DATA unused for AVC/HEVC */
	sizes[6] = iris_align(iris_qc08c_size_wh(w, h) * 8u, 65536u);
	for (uint32_t i = 0; i < 6u; i++) {
		if (sizes[i] > 0) sizes[i] = iris_align(sizes[i], 65536u);
	}
	printf("iris: dec sizes codec=%u %ux%u bin=%#x comv=%#x non_comv=%#x line=%#x persist=%#x\n",
	    codec_type, w, h, sizes[0], sizes[1], sizes[2], sizes[3], sizes[4]);
}

static bool
iris_dec_subscribe(struct iris_pkt_buf *b, const struct iris_session *s, uint32_t port)
{
	const uint32_t *props = iris_avc_psc_props;
	uint32_t count = (uint32_t)(sizeof(iris_avc_psc_props) / sizeof(iris_avc_psc_props[0]));
	if (s->codec_type == IRIS_CODEC_HEVC) {
		props = iris_hevc_psc_props;
		count = (uint32_t)(sizeof(iris_hevc_psc_props) / sizeof(iris_hevc_psc_props[0]));
	} else if (s->codec_type == IRIS_CODEC_VP9) {
		props = iris_vp9_psc_props;
		count = (uint32_t)(sizeof(iris_vp9_psc_props) / sizeof(iris_vp9_psc_props[0]));
	} else if (s->codec_type == IRIS_CODEC_AV1) {
		props = iris_av1_psc_props;
		count = (uint32_t)(sizeof(iris_av1_psc_props) / sizeof(iris_av1_psc_props[0]));
	}

	uint32_t payload[16];
	payload[0] = HFI_MODE_PORT_SETTINGS_CHANGE;
	memcpy(payload + 1, props, count * sizeof(uint32_t));
	uint32_t flags = HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_RESPONSE_REQUIRED;
	if (!pkt_add(b, HFI_CMD_SUBSCRIBE_MODE, flags, HFI_PAYLOAD_U32_ARRAY,
	    port, payload, (count + 1u) * (uint32_t)sizeof(uint32_t))) return false;

	if (port == HFI_PORT_BITSTREAM) {
		uint32_t min_out = (s->codec_type == IRIS_CODEC_AV1) ? 11u : 4u;
		if (!pkt_add_u32(b, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_HOST_FLAGS_NONE,
		    HFI_PAYLOAD_U32, port, min_out)) return false;
	} else {
		for (uint32_t i = 0; i < count; i++) {
			int idx = iris_psc_idx(props[i]);
			if (idx < 0) continue;
			uint32_t info = (idx == PSC_CROP_LT) ? HFI_PAYLOAD_64_PACKED : HFI_PAYLOAD_U32;
			uint32_t bytes = (idx == PSC_CROP_LT) ? 8u : 4u;
			uint32_t val[2] = { s->psc_values[idx], (idx == PSC_CROP_LT) ? s->psc_values[PSC_CROP_RB] : 0u };
			if (!pkt_add(b, props[i], HFI_HOST_FLAGS_NONE, info, port, val, bytes)) return false;
		}
	}

	payload[0] = HFI_MODE_PROPERTY;
	payload[1] = (port == HFI_PORT_BITSTREAM) ? HFI_PROP_NO_OUTPUT : HFI_PROP_PICTURE_TYPE;
	uint32_t pcnt = 2u;
	if (port == HFI_PORT_RAW && s->codec_type == IRIS_CODEC_H264) {
		payload[pcnt++] = HFI_PROP_CABAC_SESSION;
	}
	return pkt_add(b, HFI_CMD_SUBSCRIBE_MODE, flags, HFI_PAYLOAD_U32_ARRAY,
	    port, payload, pcnt * (uint32_t)sizeof(uint32_t));
}

static struct iris_session *
iris_find_session(uint32_t sid, int owner_pid)
{
	if (sid == 0 || sid > IRIS_MAX_SESSIONS) return NULL;
	struct iris_session *s = &g_iris.sessions[sid - 1u];
	if (!s->active) return NULL;
	if (owner_pid >= 0 && s->owner_pid != owner_pid) return NULL;
	return s;
}

static int
iris_dec_start_output(struct iris_session *s)
{
	if (s->out_started) {
		s->psc_pending = false;
		s->psc_seen_last = false;
		return 0;
	}
	uint32_t res = s->psc_values[PSC_RES];
	uint32_t cw = (res >> 16) & 0xffffu;
	uint32_t ch = res & 0xffffu;
	if (cw == 0 || ch == 0 || cw > 4096u || ch > 2304u) {
		printf("iris: dec psc bad res=%#x (%ux%u)\n", res, cw, ch);
		return EOPNOTSUPP;
	}
	uint32_t depth = s->psc_values[PSC_DEPTH];
	bool is_10bit = (((depth >> 16) & 0xffu) == 10u) || ((depth & 0xffu) == 10u);
	uint32_t min_cnt = s->psc_values[PSC_MIN_COUNT];
	if (s->codec_type == IRIS_CODEC_AV1 && min_cnt < 11u) min_cnt = 11u;
	if (min_cnt < 4u) min_cnt = 4u;
	if (min_cnt > 16u) min_cnt = 16u;
	uint32_t raw_target = IRIS_RAW_POOL_COUNT;

	uint32_t y_stride = iris_align(is_10bit ? (cw * 2u) : cw, is_10bit ? 256u : 128u);
	uint32_t y_scan = iris_align(ch, 32u);
	uint32_t uv_stride = y_stride;
	uint32_t uv_scan = iris_align((ch + 1u) / 2u, 16u);
	uint32_t raw_sz = iris_align(y_stride * y_scan + uv_stride * uv_scan, (uint32_t)PAGE_SIZE);
	uint32_t dpb_frame = iris_qc08c_size_wh(cw, ch);
	if (is_10bit) dpb_frame = iris_align(dpb_frame * 3u / 2u, 4096u);
	uint32_t dpb_sz = iris_align(dpb_frame * min_cnt, 65536u);
	uint32_t intern_base = IRIS_IOVA_INTERNAL_BASE + (s->session_id - 1u) * IRIS_IOVA_SESSION_STRIDE;
	if ((uint64_t)(s->dpb_iova_base - intern_base) + (uint64_t)dpb_sz > IRIS_IOVA_SESSION_STRIDE) {
		printf("iris: dec psc DPB pool overflow %ux%u (off=%#x dpb=%#x > stride=%#x)\n",
		    min_cnt, dpb_frame, s->dpb_iova_base - intern_base, dpb_sz, IRIS_IOVA_SESSION_STRIDE);
		return ENOMEM;
	}
	if ((uint64_t)raw_target * (uint64_t)raw_sz > IRIS_IOVA_RAW_SESSION_STRIDE) {
		printf("iris: dec psc RAW pool overflow %ux%u (need=%llu > stride=%#x)\n",
		    raw_target, raw_sz, (unsigned long long)raw_target * raw_sz, IRIS_IOVA_RAW_SESSION_STRIDE);
		return ENOMEM;
	}

	uint32_t crop_lt = s->psc_values[PSC_CROP_LT];
	uint32_t crop_rb = s->psc_values[PSC_CROP_RB];
	uint32_t cl = (crop_lt >> 16) & 0xffffu;
	uint32_t ct = crop_lt & 0xffffu;
	uint32_t cr = (crop_rb >> 16) & 0xffffu;
	uint32_t cb = crop_rb & 0xffffu;
	uint32_t dw = (cl + cr < cw) ? (cw - cl - cr) : cw;
	uint32_t dh = (ct + cb < ch) ? (ch - ct - cb) : ch;

	s->coded_w = cw;
	s->coded_h = ch;
	s->width = dw;
	s->height = dh;
	s->is_10bit = is_10bit;
	s->y_stride = y_stride;
	s->y_scanlines = y_scan;
	s->uv_stride = uv_stride;
	s->uv_scanlines = uv_scan;
	s->raw_frame_size = raw_sz;
	s->dpb_frame_size = dpb_frame;
	s->dpb_count = min_cnt;
	s->color_info = s->psc_values[PSC_COLOR];

	/* Allocate DPB on CB79 (non_secure_cb) */
	if (s->intern_dpb.kva != 0) iris_hw_dma_free_mapped(&s->intern_dpb);
	int err = iris_hw_dma_alloc_mapped(&s->intern_dpb, s->dpb_iova_base, dpb_sz, false);
	if (err != 0) return err;

	/* Allocate linear RAW output pool on CB79 (non_secure_cb; v10 proved FAR=0x10000000 hits CB79) */
	uint32_t raw_base = IRIS_IOVA_RAW_BASE + (s->session_id - 1u) * IRIS_IOVA_RAW_SESSION_STRIDE;
	for (uint32_t i = 0; i < s->raw_count; i++) {
		iris_hw_dma_free_mapped(&s->raw[i]);
	}
	s->raw_count = 0;
	for (uint32_t i = 0; i < raw_target; i++) {
		err = iris_hw_dma_alloc_mapped(&s->raw[i], raw_base + i * raw_sz, raw_sz, false);
		if (err != 0) return err;
		s->raw_state[i] = 0;
		s->raw_count++;
	}

	struct iris_pkt_buf b;
	pkt_begin(&b, s->wire_session_id);
	uint32_t hfi_y = is_10bit ? (y_stride / 2u) : y_stride;
	uint32_t hfi_uv = is_10bit ? (uv_stride / 2u) : uv_stride;
	uint32_t ss[2] = { (hfi_y << 16) | y_scan, (hfi_uv << 16) | uv_scan };
	pkt_add_u32(&b, HFI_PROP_OPB_ENABLE, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_RAW, 1u);
	pkt_add_u32(&b, HFI_PROP_COLOR_FORMAT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM,
	    HFI_PORT_RAW, is_10bit ? HFI_COLOR_FMT_P010 : HFI_COLOR_FMT_NV12);
	pkt_add(&b, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_64_PACKED,
	    HFI_PORT_RAW, ss, (uint32_t)sizeof(ss));
	if (iris_cmdq_write(&b) != 0) return EIO;

	/* Firmware is paused at PSC before RESUME: ideal quiet window to apply real WxH/10-bit OPP */
	iris_hw_opp_recalc();

	const uint32_t cflags = HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_RESPONSE_REQUIRED;
	if (!iris_send_cmd(s->wire_session_id, HFI_CMD_RESUME, HFI_PORT_BITSTREAM, cflags,
	    true, HFI_CMD_SETTINGS_CHANGE, NULL)) return EIO;

	pkt_begin(&b, s->wire_session_id);
	if (!iris_dec_subscribe(&b, s, HFI_PORT_RAW) || iris_cmdq_write(&b) != 0) return EIO;
	if (!iris_send_cmd(s->wire_session_id, HFI_CMD_START, HFI_PORT_RAW, cflags, false, 0, NULL)) return EIO;
	s->out_started = true;

	for (uint32_t i = 0; i < min_cnt; i++) {
		if (!iris_queue_buffer(s->wire_session_id, HFI_PORT_RAW, HFI_BUFFER_DPB, i,
		    s->dpb_iova_base + i * dpb_frame, dpb_frame, 0u, 0ULL, 0u)) return EIO;
	}
	for (uint32_t i = 0; i < s->raw_count; i++) {
		if (!iris_queue_buffer(s->wire_session_id, HFI_PORT_RAW, HFI_BUFFER_RAW, i,
		    s->raw[i].iova, s->raw[i].size, 0u, 0ULL, 0u)) return EIO;
		s->raw_state[i] = 1u;
	}
	s->psc_pending = false;
	s->psc_seen_last = false;
	g_msgq_log_cnt = 0;
	printf("iris: dec psc OK sid=%u coded=%ux%u disp=%ux%u crop=(%u,%u,%u,%u) 10bit=%d dpb=%ux%u raw=%ux%u stride=%u scan=%u\n",
	    s->session_id, cw, ch, dw, dh, cl, ct, cr, cb, is_10bit ? 1 : 0, min_cnt, dpb_frame, s->raw_count, raw_sz, y_stride, y_scan);
	return 0;
}

void
iris_hfi_pc_prep(void)
{
	if (!g_iris.powered || !g_iris.hfi_ready) return;
	(void)iris_send_cmd(0u, HFI_CMD_POWER_COLLAPSE, HFI_PORT_NONE,
	    HFI_HOST_FLAGS_INTR_REQUIRED, false, 0, NULL);
	delay(5000);
}

static void
iris_process_msgq(struct iris_session *target, uint32_t wait_cmd, bool *wait_done_out)
{
	uint8_t *msg = g_iris.hfi_rx_buf;
	uint32_t st = 0;
	iris_hw_clear_intr(&st);

	uint32_t len;
	while ((len = iris_q_read_one(1u, IRIS_HFI_MSGQ_OFF, msg, IRIS_HFI_RX_BUF_SIZE)) >= sizeof(struct hfi_header)) {
		const struct hfi_header *hdr = (const struct hfi_header *)msg;
		struct iris_session *s = target;
		if (hdr->session_id != 0) {
			for (uint32_t k = 0; k < IRIS_MAX_SESSIONS; k++) {
				if (g_iris.sessions[k].active && g_iris.sessions[k].wire_session_id == hdr->session_id) {
					s = &g_iris.sessions[k];
					break;
				}
			}
		}
		uint32_t off = (uint32_t)sizeof(*hdr);
		uint32_t pkt_pic_type = 0;
		struct iris_ready_out *last_raw_ro = NULL;
		for (uint32_t p = 0; p < hdr->num_packets && off + sizeof(struct hfi_packet) <= len; p++) {
			const struct hfi_packet *pkt = (const struct hfi_packet *)(msg + off);
			if (pkt->size < sizeof(struct hfi_packet) || off + pkt->size > len) break;
			const uint8_t *pl = msg + off + sizeof(struct hfi_packet);
			uint32_t pl_sz = pkt->size - (uint32_t)sizeof(struct hfi_packet);
			if (g_msgq_log_cnt < 24u) {
				uint32_t pl0 = 0;
				if (pl_sz >= 4u) memcpy(&pl0, pl, 4u);
				g_msgq_log_cnt++;
				printf("iris: msgq[%u] sid=%u type=%#x flags=%#x port=%u pl=%u v0=%#x\n",
				    g_msgq_log_cnt, hdr->session_id, pkt->type, pkt->flags, pkt->port, pl_sz, pl0);
			}

			if ((pkt->flags & (HFI_FW_FLAGS_SYSTEM_ERROR | HFI_FW_FLAGS_SESSION_ERROR)) != 0 ||
			    (pkt->type > HFI_SYSTEM_ERROR_BEGIN && pkt->type < HFI_SYSTEM_ERROR_END) ||
			    (pkt->type > HFI_SESSION_ERROR_BEGIN && pkt->type < HFI_SESSION_ERROR_END)) {
				bool is_sys_err = ((pkt->flags & HFI_FW_FLAGS_SYSTEM_ERROR) != 0) ||
				    (pkt->type > HFI_SYSTEM_ERROR_BEGIN && pkt->type < HFI_SYSTEM_ERROR_END);
				uint32_t e[4] = { 0, 0, 0, 0 };
				for (uint32_t k = 0; k < 4u && (k + 1u) * 4u <= pl_sz; k++) {
					memcpy(&e[k], pl + k * 4u, 4u);
				}
				printf("iris: HFI %s error sid=%u type=%#x flags=%#x port=%u pl=%u v=%#x,%#x,%#x,%#x\n",
				    is_sys_err ? "SYSTEM" : "SESSION", hdr->session_id, pkt->type, pkt->flags,
				    pkt->port, pl_sz, e[0], e[1], e[2], e[3]);
				if (is_sys_err) {
					g_iris.tainted = true;
					g_iris.last_err = EIO;
				}
				if (s) s->last_err = EIO;
				iris_drain_dbgq();
				if (wait_done_out) *wait_done_out = true;
			} else if (pkt->type == HFI_PROP_PICTURE_TYPE && pl_sz >= 4u) {
				memcpy(&pkt_pic_type, pl, 4u);
				if (last_raw_ro != NULL && pkt->port == HFI_PORT_RAW) {
					last_raw_ro->pic_type = pkt_pic_type;
				}
			} else if (pkt->type == HFI_CMD_SETTINGS_CHANGE && s != NULL) {
				if (pkt->port == HFI_PORT_BITSTREAM && !s->out_started) {
					s->psc_pending = true;
				} else if (pkt->port == HFI_PORT_BITSTREAM && s->out_started) {
					/* Mid-stream resolution/config change: fail loudly so userland falls back/reopens cleanly. */
					printf("iris: mid-stream PSC sid=%u unsupported, signaling EOPNOTSUPP\n", s->session_id);
					s->last_err = EOPNOTSUPP;
				} else if (pkt->port == HFI_PORT_RAW && s->out_started) {
					s->out_psc_resume_needed = true;
				}
			} else if (pkt->type == HFI_INFO_HFI_FLAG_PSC_LAST && s != NULL) {
				if (pkt->port == HFI_PORT_BITSTREAM && !s->out_started) {
					s->psc_seen_last = true;
				}
			} else if (pkt->type == HFI_INFO_HFI_FLAG_DRAIN_LAST && s != NULL) {
				s->drain_last = true;
				s->drain_pending = false;
			} else if (pkt->type == HFI_CMD_BUFFER && s != NULL && pl_sz >= sizeof(struct hfi_buffer)) {
				struct hfi_buffer hb;
				memcpy(&hb, pl, sizeof(hb));
				if (hb.type == HFI_BUFFER_BITSTREAM) {
					s->input_inflight = false;
				} else if (hb.type == HFI_BUFFER_RAW && hb.index < s->raw_count) {
					s->raw_state[hb.index] = 0;
					if (hb.flags & HFI_BUF_FW_FLAG_LAST) {
						s->drain_last = true;
						s->drain_pending = false;
					}
					if (hb.data_size > 0 && s->ready_count < IRIS_RAW_POOL_COUNT) {
						struct iris_ready_out *ro = &s->ready_q[s->ready_tail];
						ro->raw_idx = hb.index;
						ro->pic_type = pkt_pic_type;
						ro->pts_us = hb.timestamp;
						last_raw_ro = ro;
						s->ready_tail = (s->ready_tail + 1u) % IRIS_RAW_POOL_COUNT;
						s->ready_count++;
					} else {
						(void)iris_queue_buffer(s->wire_session_id, HFI_PORT_RAW, HFI_BUFFER_RAW,
						    hb.index, s->raw[hb.index].iova, s->raw[hb.index].size, 0u, 0ULL, 0u);
						s->raw_state[hb.index] = 1u;
					}
				}
			} else if (s != NULL) {
				int idx = iris_psc_idx(pkt->type);
				if (idx >= 0 && pl_sz >= 4u && pkt->port == HFI_PORT_BITSTREAM && !s->out_started) {
					uint32_t v = 0;
					memcpy(&v, pl, 4u);
					s->psc_values[idx] = v;
					if (idx == PSC_CROP_LT && pl_sz >= 8u) {
						uint32_t rb = 0;
						memcpy(&rb, pl + 4u, 4u);
						s->psc_values[PSC_CROP_RB] = rb;
					}
					s->psc_seen_mask |= (1u << idx);
				}
			}
			if (wait_cmd != 0 && pkt->type == wait_cmd && wait_done_out != NULL &&
			    (hdr->session_id == 0 || s == target)) {
				*wait_done_out = true;
			}
			off += pkt->size;
		}
	}
}

static bool
iris_wait_cmd(struct iris_session *s, uint32_t cmd, uint32_t timeout_ms)
{
	bool done = false;
	for (uint32_t i = 0; i < timeout_ms; i++) {
		iris_process_msgq(s, cmd, &done);
		if (done) return (s->last_err == 0);
		if (s->last_err != 0) return false;
		delay(1000);
	}
	printf("iris: wait_cmd(%#x) timeout sid=%u\n", cmd, s->session_id);
	iris_drain_dbgq();
	return false;
}

int
iris_hfi_session_open(struct iris_session_open *req, int owner_pid)
{
	if (req->codec_type != IRIS_CODEC_H264 && req->codec_type != IRIS_CODEC_HEVC &&
	    req->codec_type != IRIS_CODEC_VP9 && req->codec_type != IRIS_CODEC_AV1) {
		return EOPNOTSUPP;
	}
	if (!g_iris.powered || !g_iris.hfi_ready) {
		int err = iris_hw_power_up();
		if (err == 0) err = iris_hfi_ctrl_init();
		if (err != 0) {
			iris_hw_power_down();
			return err;
		}
	}

	uint32_t slot = UINT32_MAX;
	for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
		if (!g_iris.sessions[i].active) {
			slot = i;
			break;
		}
	}
	if (slot == UINT32_MAX) {
		uint64_t now = iris_now_ns();
		printf("iris: session pool full (%u/%u):", g_iris.active_sessions, IRIS_MAX_SESSIONS);
		for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
			struct iris_session *xs = &g_iris.sessions[i];
			uint64_t idle_ms = (xs->last_use_ns != 0 && now > xs->last_use_ns) ? (now - xs->last_use_ns) / 1000000ULL : 0ULL;
			printf(" [sid=%u pid=%d c=%u idle=%llums]", xs->session_id, xs->owner_pid, xs->codec_type, (unsigned long long)idle_ms);
		}
		printf("\n");
		return EBUSY;
	}

	struct iris_session *s = &g_iris.sessions[slot];
	memset(s, 0, sizeof(*s));
	s->active = true;
	s->owner_pid = owner_pid;
	s->session_id = slot + 1u;
	s->wire_session_id = slot + 1u;
	s->codec_type = req->codec_type;
	s->width = (req->width >= 64u && req->width <= 4096u) ? req->width : 1920u;
	s->height = (req->height >= 64u && req->height <= 2304u) ? req->height : 1080u;
	s->last_use_ns = iris_now_ns();
	g_iris.active_sessions++;

	uint32_t sizes[7];
	iris_dec_internal_sizes(s->codec_type, s->width, s->height, sizes);
	uint32_t slab_bytes = 0;
	for (uint32_t i = 0; i < 6u; i++) slab_bytes += sizes[i];
	slab_bytes = iris_align(slab_bytes, 65536u);
	if (slab_bytes + sizes[6] > IRIS_IOVA_SESSION_STRIDE) {
		(void)iris_hfi_session_close(s->session_id, owner_pid);
		return ENOMEM;
	}

	uint32_t intern_base = IRIS_IOVA_INTERNAL_BASE + slot * IRIS_IOVA_SESSION_STRIDE;
	int err = iris_hw_dma_alloc_mapped(&s->intern_slab, intern_base, slab_bytes, false);
	if (err == 0) {
		uint32_t bs_base = IRIS_IOVA_BITSTREAM_BASE + slot * IRIS_IOVA_BITSTREAM_STRIDE;
		err = iris_hw_dma_alloc_mapped(&s->bitstream, bs_base, 8u * 1024u * 1024u, false);
	}
	if (err != 0) {
		(void)iris_hfi_session_close(s->session_id, owner_pid);
		return err;
	}
	uint32_t cur = intern_base;
	for (uint32_t i = 0; i < 6u; i++) {
		s->intern_iova[i] = sizes[i] ? cur : 0u;
		s->intern_size[i] = sizes[i];
		cur += sizes[i];
	}
	s->dpb_iova_base = iris_align(cur, 65536u);

	g_msgq_log_cnt = 0;
	struct iris_pkt_buf b;
	const uint32_t cflags = HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_RESPONSE_REQUIRED;
	pkt_begin(&b, 0u);
	pkt_add_u32(&b, HFI_CMD_OPEN, cflags, HFI_PAYLOAD_U32, HFI_PORT_NONE, s->wire_session_id);
	if (iris_cmdq_write(&b) != 0 || !iris_wait_cmd(s, HFI_CMD_OPEN, 500u)) {
		(void)iris_hfi_session_close(s->session_id, owner_pid);
		return EIO;
	}
	s->opened = true;

	uint32_t comv_cnt = (s->codec_type == IRIS_CODEC_AV1) ? 11u :
	    ((s->width <= 1920u && s->height <= 1088u) ? 16u : 8u);
	if (s->codec_type == IRIS_CODEC_AV1) {
		uint32_t aw16 = iris_align(s->width, 16u);
		uint32_t ah16 = iris_align(s->height, 16u);
		uint32_t crop[2] = { 0u, ((aw16 - s->width) << 16) | (ah16 - s->height) };
		uint32_t stage = (s->width >= 1280u || s->height >= 720u) ? 2u : 1u;

		pkt_begin(&b, s->wire_session_id);
		pkt_add_u32(&b, HFI_PROP_CODEC, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM, HFI_PORT_NONE, s->codec_type);
		pkt_add_u32(&b, HFI_PROP_DEC_DEFAULT_HEADER, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0u);
		if (iris_cmdq_write(&b) != 0) {
			(void)iris_hfi_session_close(s->session_id, owner_pid);
			return EIO;
		}

		pkt_begin(&b, s->wire_session_id);
		bool ok = true;
		ok = ok && pkt_add_u32(&b, HFI_PROP_BITSTREAM_RESOLUTION, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, (aw16 << 16) | ah16);
		ok = ok && pkt_add(&b, HFI_PROP_CROP_OFFSETS, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_64_PACKED, HFI_PORT_BITSTREAM, crop, (uint32_t)sizeof(crop));
		/* Matches upstream iris_hfi_gen2_set_bit_depth(): always BIT_DEPTH_8 pre-PSC; 10-bit triggers PSC with 0xa000a. */
		ok = ok && pkt_add_u32(&b, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0x00080008u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 11u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_PROFILE, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, 0u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_LEVEL, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, 17u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_TIER, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, 0u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_AV1_FILM_GRAIN_PRESENT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, 0u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_AV1_SUPER_BLOCK_ENABLED, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM, HFI_PORT_BITSTREAM, 0u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_AV1_DRAP_CONFIG, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_AV1_OP_POINT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_STAGE, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, stage);
		ok = ok && pkt_add_u32(&b, HFI_PROP_PIPE, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, 4u);
		ok = ok && pkt_add_u32(&b, HFI_PROP_COMV_BUFFER_COUNT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, comv_cnt);
		if (!ok || iris_cmdq_write(&b) != 0) {
			(void)iris_hfi_session_close(s->session_id, owner_pid);
			return EIO;
		}
	} else {
		pkt_begin(&b, s->wire_session_id);
		pkt_add_u32(&b, HFI_PROP_CODEC, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32_ENUM, HFI_PORT_NONE, s->codec_type);
		pkt_add_u32(&b, HFI_PROP_DEC_DEFAULT_HEADER, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0u);
		pkt_add_u32(&b, HFI_PROP_BITSTREAM_RESOLUTION, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, (s->width << 16) | s->height);
		pkt_add_u32(&b, HFI_PROP_DECODE_ORDER_OUTPUT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 1u);
		pkt_add_u32(&b, HFI_PROP_STAGE, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_NONE, 1u);
		if (s->codec_type == IRIS_CODEC_H264 || s->codec_type == IRIS_CODEC_HEVC) {
			pkt_add_u32(&b, HFI_PROP_COMV_BUFFER_COUNT, HFI_HOST_FLAGS_NONE, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, comv_cnt);
		}
		if (iris_cmdq_write(&b) != 0) {
			(void)iris_hfi_session_close(s->session_id, owner_pid);
			return EIO;
		}
	}

	const uint32_t qtypes[6] = {
		HFI_BUFFER_BIN, HFI_BUFFER_COMV, HFI_BUFFER_NON_COMV,
		HFI_BUFFER_LINE, HFI_BUFFER_PERSIST, HFI_BUFFER_PARTIAL_DATA
	};
	for (uint32_t i = 0; i < 6u; i++) {
		if (s->intern_size[i] == 0u) continue;
		uint32_t port = (qtypes[i] == HFI_BUFFER_PERSIST) ? HFI_PORT_NONE : HFI_PORT_BITSTREAM;
		if (!iris_queue_buffer(s->wire_session_id, port, qtypes[i], 0u,
		    s->intern_iova[i], s->intern_size[i], 0u, 0ULL, 0u)) {
			(void)iris_hfi_session_close(s->session_id, owner_pid);
			return EIO;
		}
	}

	pkt_begin(&b, s->wire_session_id);
	if (!iris_dec_subscribe(&b, s, HFI_PORT_BITSTREAM) || iris_cmdq_write(&b) != 0 ||
	    !iris_send_cmd(s->wire_session_id, HFI_CMD_START, HFI_PORT_BITSTREAM, cflags, false, 0, NULL) ||
	    !iris_wait_cmd(s, HFI_CMD_START, 500u)) {
		(void)iris_hfi_session_close(s->session_id, owner_pid);
		return EIO;
	}
	s->in_started = true;
	iris_hw_opp_recalc();
	req->session_id = s->session_id;
	g_msgq_log_cnt = 0;
	printf("iris: session_open OK sid=%u codec=%u hint=%ux%u cb=%u(slab=%#x+%#x bs=%#x+%#x) pix_cb=%u\n",
	    s->session_id, s->codec_type, s->width, s->height, g_iris.smmu_cb,
	    s->intern_slab.iova, s->intern_slab.size, s->bitstream.iova, s->bitstream.size, g_iris.pixel_cb);
	return 0;
}

int
iris_hfi_decode_frame(struct iris_decode_frame *req, int owner_pid)
{
	struct iris_session *s = iris_find_session(req->session_id, owner_pid);
	if (s == NULL) return EINVAL;

	req->frame_ready = 0;
	req->out_bytes = 0;

	if (req->bitstream_len > 0) {
		if (req->bitstream_ptr == 0 || req->bitstream_len > s->bitstream.size) {
			return EINVAL;
		}
		/* Wait for previous bitstream input to return if still in-flight */
		for (uint32_t i = 0; i < 100u && s->input_inflight; i++) {
			iris_process_msgq(s, 0, NULL);
			if (s->psc_pending && (s->psc_seen_last ||
			    ((s->psc_seen_mask & (1u << PSC_RES)) && (s->psc_seen_mask & (1u << PSC_MIN_COUNT))))) {
				int pe = iris_dec_start_output(s);
				if (pe != 0) return pe;
			}
			if (s->out_psc_resume_needed) {
				s->out_psc_resume_needed = false;
				(void)iris_send_cmd(s->wire_session_id, HFI_CMD_RESUME, HFI_PORT_RAW,
				    HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_RESPONSE_REQUIRED,
				    true, HFI_CMD_SETTINGS_CHANGE, NULL);
			}
			if (s->last_err != 0) return s->last_err;
			if (s->input_inflight) iris_sleep_step(i);
		}
		if (s->input_inflight) {
			iris_hw_check_smmu_faults(&req->cb_fsr, &req->pixel_cb_fsr, true);
			struct hfi_queue_header cq, mq;
			iris_hw_uc_read(iris_qhdr_off(0), &cq, (uint32_t)sizeof(cq));
			iris_hw_uc_read(iris_qhdr_off(1), &mq, (uint32_t)sizeof(mq));
			printf("iris: input_inflight EBUSY sid=%u cmdq=%u/%u msgq=%u/%u ready=%u out=%d psc=%d\n",
			    s->session_id, cq.read_idx, cq.write_idx, mq.read_idx, mq.write_idx,
			    s->ready_count, s->out_started ? 1 : 0, s->psc_pending ? 1 : 0);
			iris_drain_dbgq();
			return EBUSY;
		}

		int cerr = copyin((user_addr_t)req->bitstream_ptr, (void *)s->bitstream.kva, req->bitstream_len);
		if (cerr != 0) return cerr;
		uint64_t t_bs0 = iris_now_ns();
		hakios_cache_clean(s->bitstream.kva, s->bitstream.kva + iris_align(req->bitstream_len, 64u));
		g_iris.perf_bs_clean_us += (iris_now_ns() - t_bs0) / 1000ULL;
		if (!iris_queue_buffer(s->wire_session_id, HFI_PORT_BITSTREAM, HFI_BUFFER_BITSTREAM, 0u,
		    s->bitstream.iova, s->bitstream.size, req->bitstream_len, req->pts_us,
		    (req->flags & IRIS_DEC_FLAG_EOS) ? HFI_BUF_FW_FLAG_LAST : 0u)) {
			return EIO;
		}
		s->input_inflight = true;
	}

	if ((req->flags & IRIS_DEC_FLAG_DRAIN) && !s->drain_pending) {
		const uint32_t cflags = HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_RESPONSE_REQUIRED;
		if (!iris_send_cmd(s->wire_session_id, HFI_CMD_DRAIN, HFI_PORT_BITSTREAM, cflags, false, 0, NULL)) {
			return EIO;
		}
		s->drain_pending = true;
	}

	s->last_use_ns = iris_now_ns();
	uint64_t t_vpu0 = iris_now_ns();
	uint32_t max_ms = (req->flags & IRIS_DEC_FLAG_POLL) ? 5u : 500u; /* ~1s with 2ms msleep */
	for (uint32_t i = 0; i < max_ms; i++) {
		iris_process_msgq(s, 0, NULL);
		if (s->psc_pending && (s->psc_seen_last || (s->psc_seen_mask & (1u << PSC_RES)))) {
			bool psc_ready = s->psc_seen_last ||
			    ((s->psc_seen_mask & (1u << PSC_MIN_COUNT)) && (s->psc_seen_mask & (1u << PSC_COLOR))) ||
			    i >= 2u;
			if (psc_ready) {
				int pe = iris_dec_start_output(s);
				if (pe != 0) {
					iris_hw_check_smmu_faults(&req->cb_fsr, &req->pixel_cb_fsr, true);
					return pe;
				}
			}
		}
		if (s->out_psc_resume_needed) {
			s->out_psc_resume_needed = false;
			printf("iris: ack port=2 PSC with RESUME sid=%u\n", s->session_id);
			(void)iris_send_cmd(s->wire_session_id, HFI_CMD_RESUME, HFI_PORT_RAW,
			    HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_RESPONSE_REQUIRED,
			    true, HFI_CMD_SETTINGS_CHANGE, NULL);
		}
		if (s->last_err != 0) {
			iris_hw_check_smmu_faults(&req->cb_fsr, &req->pixel_cb_fsr, true);
			return s->last_err;
		}
		if (s->ready_count > 0) break;
		if ((req->flags & IRIS_DEC_FLAG_POLL) && i >= 2u) break;
		if (s->drain_last && !s->input_inflight && s->ready_count == 0) break;
		iris_sleep_step(i);
	}

	g_iris.perf_vpu_us += (iris_now_ns() - t_vpu0) / 1000ULL;
	iris_hw_check_smmu_faults(&req->cb_fsr, &req->pixel_cb_fsr, true);

	if (s->ready_count > 0) {
		struct iris_ready_out ro = s->ready_q[s->ready_head];
		s->ready_head = (s->ready_head + 1u) % IRIS_RAW_POOL_COUNT;
		s->ready_count--;

		uint32_t need = s->y_stride * s->y_scanlines + s->uv_stride * s->uv_scanlines;
		req->width = s->width;
		req->height = s->height;
		req->y_stride = s->y_stride;
		req->y_scanlines = s->y_scanlines;
		req->uv_stride = s->uv_stride;
		req->uv_scanlines = s->uv_scanlines;
		req->pic_type = ro.pic_type;
		req->pts_us = ro.pts_us;
		req->color_info = s->color_info;
		req->is_10bit = s->is_10bit ? 1u : 0u;

		int err = 0;
		if (req->out_ptr != 0 && req->out_cap >= need) {
			uint64_t t_fl0 = iris_now_ns();
			hakios_cache_flush(s->raw[ro.raw_idx].kva, s->raw[ro.raw_idx].kva + need);
			uint64_t t_fl1 = iris_now_ns();
			err = copyout((const void *)s->raw[ro.raw_idx].kva, (user_addr_t)req->out_ptr, need);
			uint64_t t_cp1 = iris_now_ns();
			g_iris.perf_raw_flush_us += (t_fl1 - t_fl0) / 1000ULL;
			g_iris.perf_copyout_us += (t_cp1 - t_fl1) / 1000ULL;
			if (err == 0) {
				req->out_bytes = need;
				req->frame_ready = 1u;
				g_iris.perf_frames++;
				if (s->is_10bit) g_iris.perf_frames_10b++;
				g_iris.perf_raw_bytes += need;
			}
		}
		(void)iris_queue_buffer(s->wire_session_id, HFI_PORT_RAW, HFI_BUFFER_RAW, ro.raw_idx,
		    s->raw[ro.raw_idx].iova, s->raw[ro.raw_idx].size, 0u, 0ULL, 0u);
		s->raw_state[ro.raw_idx] = 1u;
		if (g_iris.opp_pending && !iris_hw_any_input_inflight()) {
			iris_hw_opp_recalc();
		}
		return err;
	}
	if (g_iris.opp_pending && !iris_hw_any_input_inflight()) {
		iris_hw_opp_recalc();
	}
	return 0;
}

int
iris_hfi_session_flush(uint32_t session_id, int owner_pid)
{
	struct iris_session *s = iris_find_session(session_id, owner_pid);
	if (s == NULL) return EINVAL;
	const uint32_t cflags = HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_RESPONSE_REQUIRED;
	if (s->in_started) {
		(void)iris_send_cmd(s->wire_session_id, HFI_CMD_STOP, HFI_PORT_BITSTREAM, cflags, false, 0, NULL);
		(void)iris_wait_cmd(s, HFI_CMD_STOP, 300u);
		(void)iris_send_cmd(s->wire_session_id, HFI_CMD_START, HFI_PORT_BITSTREAM, cflags, false, 0, NULL);
		(void)iris_wait_cmd(s, HFI_CMD_START, 300u);
	}
	/* Re-queue any decoded RAW buffers sitting in ready_q back to firmware to prevent pool leak. */
	if (g_iris.powered && s->out_started && !g_iris.tainted) {
		while (s->ready_count > 0) {
			struct iris_ready_out ro = s->ready_q[s->ready_head];
			s->ready_head = (s->ready_head + 1u) % IRIS_RAW_POOL_COUNT;
			s->ready_count--;
			if (ro.raw_idx < s->raw_count && s->raw_state[ro.raw_idx] == 0) {
				(void)iris_queue_buffer(s->wire_session_id, HFI_PORT_RAW, HFI_BUFFER_RAW, ro.raw_idx,
				    s->raw[ro.raw_idx].iova, s->raw[ro.raw_idx].size, 0u, 0ULL, 0u);
				s->raw_state[ro.raw_idx] = 1u;
			}
		}
	}
	s->input_inflight = false;
	s->drain_pending = false;
	s->drain_last = false;
	s->ready_head = s->ready_tail = s->ready_count = 0;
	return 0;
}

int
iris_hfi_session_close(uint32_t session_id, int owner_pid)
{
	struct iris_session *s = iris_find_session(session_id, owner_pid);
	if (s == NULL) return EINVAL;

	if (g_iris.powered && s->opened && !g_iris.tainted) {
		const uint32_t cflags = HFI_HOST_FLAGS_INTR_REQUIRED | HFI_HOST_FLAGS_RESPONSE_REQUIRED;
		/* Clear stale session error so STOP/CLOSE actually await firmware ACKs before unmapping DMA. */
		s->last_err = 0;
		if (s->in_started) {
			(void)iris_send_cmd(s->wire_session_id, HFI_CMD_STOP, HFI_PORT_BITSTREAM, cflags, false, 0, NULL);
			(void)iris_wait_cmd(s, HFI_CMD_STOP, 800u);
			s->last_err = 0;
		}
		if (s->out_started) {
			(void)iris_send_cmd(s->wire_session_id, HFI_CMD_STOP, HFI_PORT_RAW, cflags, false, 0, NULL);
			(void)iris_wait_cmd(s, HFI_CMD_STOP, 800u);
			s->last_err = 0;
		}
		(void)iris_send_cmd(s->wire_session_id, HFI_CMD_CLOSE, HFI_PORT_NONE, cflags, false, 0, NULL);
		(void)iris_wait_cmd(s, HFI_CMD_CLOSE, 800u);
	}

	for (uint32_t i = 0; i < s->raw_count; i++) {
		iris_hw_dma_free_mapped(&s->raw[i]);
	}
	iris_hw_dma_free_mapped(&s->intern_dpb);
	iris_hw_dma_free_mapped(&s->bitstream);
	iris_hw_dma_free_mapped(&s->intern_slab);

	memset(s, 0, sizeof(*s));
	if (g_iris.active_sessions > 0) g_iris.active_sessions--;
	iris_hw_opp_recalc();
	printf("iris: session_close OK sid=%u active=%u\n", session_id, g_iris.active_sessions);
	return 0;
}

void
iris_hfi_reclaim_owner(int owner_pid)
{
	for (uint32_t i = 0; i < IRIS_MAX_SESSIONS; i++) {
		if (g_iris.sessions[i].active && g_iris.sessions[i].owner_pid == owner_pid) {
			(void)iris_hfi_session_close(g_iris.sessions[i].session_id, owner_pid);
		}
	}
}
