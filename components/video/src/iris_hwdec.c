/*
 * iris_hwdec.c: SM8850 Iris VPU v4.0 (/dev/hakios-iris) decoder backend for vtparavirt.c.
 *
 * Design notes (M2.2b, Gemini cross-reviewed):
 *   - Strictly opt-out via /private/var/tmp/iris-off or HAKIOS_IRIS_HW=0.
 *   - Process allowlist protects max_sessions=2 from background thumbnail/analysis daemons.
 *   - H.264/HEVC 8-bit ('420v') and HEVC Main10 10-bit ('x420', SDR default) enabled by default;
 *     10-bit HDR transfer metadata stays gated behind /private/var/tmp/iris-hdr.
 *   - Carries vtparavirt frame_id verbatim in req.pts_us for exact B-frame reorder matching.
 *   - Uses IRIS_DEC_FLAG_POLL so kernel global mutex is held only ~0.2ms per ioctl.
 *   - Copies Y and UV row-by-row (UV source offset = y_stride * y_scanlines), never whole memcpy.
 */
#include "iris_hwdec.h"
#include "../../../drivers/board/iris_sm8850.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define CC4(a, b, c, d) ((uint32_t)(uint8_t)(a) << 24 | (uint32_t)(uint8_t)(b) << 16 | (uint32_t)(uint8_t)(c) << 8 | (uint8_t)(d))

#define IRIS_HWDEC_PARAM_CAP    16384u
#define IRIS_HWDEC_BS_CAP       (4u * 1024u * 1024u)
#define IRIS_HWDEC_OUT_CAP      (16u * 1024u * 1024u)

struct iris_hwdec {
	int fd;
	uint32_t session_id;
	uint32_t codec_type;    /* IRIS_CODEC_H264 / IRIS_CODEC_HEVC */
	uint8_t nal_len_size;   /* 1..4 */
	int init_w, init_h, depth;
	bool need_params;
	bool surface_attrs_warned;
	bool size_reported;

	uint8_t *param_annexb;
	uint32_t param_len;

	uint8_t *bs_buf;
	uint32_t bs_cap;

	uint8_t *out_buf;
	uint32_t out_cap;

	struct iris_decode_frame last_req;
	bool has_last_frame;
	uint32_t last_color_info;

	uint64_t frames_in, frames_out;
	void (*log_fn)(const char *, ...);
};

static bool
proc_allowed(void)
{
	if (access("/private/var/tmp/iris-all", F_OK) == 0) {
		return true;
	}
	const char *name = getprogname();
	if (name == NULL) {
		return false;
	}
	static const char *const kAllow[] = {
		"mediaplaybackd",
		"videocodecd",
		"com.apple.WebKit.GPU",
		"Photos",
	};
	for (size_t i = 0; i < sizeof(kAllow) / sizeof(kAllow[0]); i++) {
		if (strcmp(name, kAllow[i]) == 0) {
			return true;
		}
	}
	return false;
}

bool
iris_hwdec_wanted(uint32_t codec_fourcc, int width, int height, int depth)
{
	if (access("/private/var/tmp/iris-off", F_OK) == 0) {
		return false;
	}
	const char *env = getenv("HAKIOS_IRIS_HW");
	if (env != NULL && strcmp(env, "0") == 0) {
		return false;
	}
	bool is_vp9 = (codec_fourcc == CC4('v', 'p', '0', '9'));
	bool is_av1 = (codec_fourcc == CC4('a', 'v', '0', '1'));
	if (codec_fourcc != CC4('a', 'v', 'c', '1') &&
	    codec_fourcc != CC4('h', 'v', 'c', '1') &&
	    codec_fourcc != CC4('h', 'e', 'v', '1') &&
	    !is_vp9 && !is_av1) {
		return false;
	}
	if (is_vp9 && access("/private/var/tmp/iris-vp9", F_OK) != 0) {
		return false;
	}
	if (is_av1 && access("/private/var/tmp/iris-av1", F_OK) != 0) {
		return false;
	}
	if (depth != 8 && !(depth == 10 && (codec_fourcc == CC4('h', 'v', 'c', '1') || codec_fourcc == CC4('h', 'e', 'v', '1') || is_vp9 || is_av1))) {
		return false;
	}
	if (width <= 0 || height <= 0 || width > 4096 || height > 2304) {
		return false;
	}
	if (access("/private/var/tmp/iris-anyres", F_OK) != 0 && (width < 640 || height < 360)) {
		return false;
	}
	if (!proc_allowed()) {
		return false;
	}
	return access("/dev/hakios-iris", R_OK | W_OK) == 0;
}

static bool
append_nal(uint8_t *dst, uint32_t cap, uint32_t *io_len, const uint8_t *nal, uint32_t nlen)
{
	if (nlen == 0 || *io_len + 4u > cap || nlen > cap - (*io_len + 4u)) {
		return false;
	}
	dst[*io_len + 0] = 0x00;
	dst[*io_len + 1] = 0x00;
	dst[*io_len + 2] = 0x00;
	dst[*io_len + 3] = 0x01;
	memcpy(dst + *io_len + 4u, nal, nlen);
	*io_len += 4u + nlen;
	return true;
}

static bool
parse_avcc(const uint8_t *rec, uint32_t len, uint8_t *out_nalsz, uint8_t *out, uint32_t cap, uint32_t *out_len)
{
	if (rec == NULL || len < 7u) {
		return false;
	}
	*out_nalsz = (uint8_t)((rec[4] & 0x03u) + 1u);
	uint32_t pos = 6u, w = 0u;
	uint8_t num_sps = rec[5] & 0x1fu;
	for (uint8_t i = 0; i < num_sps; i++) {
		if (pos + 2u > len) return false;
		uint32_t nlen = ((uint32_t)rec[pos] << 8) | rec[pos + 1];
		pos += 2u;
		if (nlen > len - pos || !append_nal(out, cap, &w, rec + pos, nlen)) return false;
		pos += nlen;
	}
	if (pos >= len) return false;
	uint8_t num_pps = rec[pos++];
	for (uint8_t i = 0; i < num_pps; i++) {
		if (pos + 2u > len) return false;
		uint32_t nlen = ((uint32_t)rec[pos] << 8) | rec[pos + 1];
		pos += 2u;
		if (nlen > len - pos || !append_nal(out, cap, &w, rec + pos, nlen)) return false;
		pos += nlen;
	}
	*out_len = w;
	return w > 0u;
}

static bool
parse_hvcc(const uint8_t *rec, uint32_t len, uint8_t *out_nalsz, uint8_t *out, uint32_t cap, uint32_t *out_len)
{
	if (rec == NULL || len < 23u) {
		return false;
	}
	*out_nalsz = (uint8_t)((rec[21] & 0x03u) + 1u);
	uint8_t num_arrays = rec[22];
	uint32_t pos = 23u, w = 0u;
	for (uint8_t a = 0; a < num_arrays; a++) {
		if (pos + 3u > len) return false;
		uint16_t count = ((uint16_t)rec[pos + 1] << 8) | rec[pos + 2];
		pos += 3u;
		for (uint16_t i = 0; i < count; i++) {
			if (pos + 2u > len) return false;
			uint32_t nlen = ((uint32_t)rec[pos] << 8) | rec[pos + 1];
			pos += 2u;
			if (nlen > len - pos || !append_nal(out, cap, &w, rec + pos, nlen)) return false;
			pos += nlen;
		}
	}
	*out_len = w;
	return w > 0u;
}

static bool
nal_is_idr(uint32_t codec_type, const uint8_t *nal, uint32_t nlen)
{
	if (nlen == 0) return false;
	if (codec_type == IRIS_CODEC_H264) {
		uint8_t t = nal[0] & 0x1fu;
		return (t == 5u); /* IDR slice */
	} else {
		uint8_t t = (nal[0] >> 1) & 0x3fu;
		return (t >= 16u && t <= 21u); /* BLA / IDR / CRA */
	}
}

static bool
convert_sample_to_annexb(struct iris_hwdec *h, const uint8_t *sample, uint32_t sample_size, uint32_t *out_len)
{
	uint32_t pos = 0u, w = 0u;
	bool saw_idr = false;
	uint8_t nsz = h->nal_len_size;

	/* First pass: detect IDR so we can prepend VPS/SPS/PPS before IDR or after flush. */
	uint32_t scan = 0u;
	while (scan + nsz <= sample_size) {
		uint32_t nlen = 0u;
		for (uint8_t k = 0; k < nsz; k++) nlen = (nlen << 8) | sample[scan + k];
		scan += nsz;
		if (nlen == 0u || nlen > sample_size - scan) break;
		if (nal_is_idr(h->codec_type, sample + scan, nlen)) {
			saw_idr = true;
			break;
		}
		scan += nlen;
	}

	if ((h->need_params || saw_idr) && h->param_len > 0u) {
		if (h->param_len > h->bs_cap) return false;
		memcpy(h->bs_buf, h->param_annexb, h->param_len);
		w = h->param_len;
	}

	while (pos + nsz <= sample_size) {
		uint32_t nlen = 0u;
		for (uint8_t k = 0; k < nsz; k++) nlen = (nlen << 8) | sample[pos + k];
		pos += nsz;
		if (nlen == 0u) continue;
		if (nlen > sample_size - pos) break;
		if (!append_nal(h->bs_buf, h->bs_cap, &w, sample + pos, nlen)) {
			return false;
		}
		pos += nlen;
	}
	if (w == 0u) return false;
	h->need_params = false;
	*out_len = w;
	return true;
}

struct iris_hwdec *
iris_hwdec_open(uint32_t codec_fourcc, const uint8_t *record, uint32_t record_size,
    int width, int height, int depth, void (*log_fn)(const char *, ...))
{
	if (!iris_hwdec_wanted(codec_fourcc, width, height, depth)) {
		return NULL;
	}
	int fd = open("/dev/hakios-iris", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		if (log_fn) log_fn("paravirtual: iris open /dev/hakios-iris failed errno=%d, fallback FFmpeg", errno);
		return NULL;
	}

	struct iris_info info;
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, IRIS_IOCTL_GET_INFO, &info) != 0 || info.abi_version != IRIS_ABI_VERSION) {
		if (log_fn) log_fn("paravirtual: iris ABI mismatch (%u != %u), fallback FFmpeg", info.abi_version, IRIS_ABI_VERSION);
		close(fd);
		return NULL;
	}

	struct iris_hwdec *h = calloc(1, sizeof(*h));
	if (h == NULL) {
		close(fd);
		return NULL;
	}
	h->fd = fd;
	h->log_fn = log_fn;
	h->init_w = width;
	h->init_h = height;
	h->depth = depth;
	h->need_params = (codec_fourcc != CC4('v', 'p', '0', '9'));
	if (codec_fourcc == CC4('a', 'v', 'c', '1')) {
		h->codec_type = IRIS_CODEC_H264;
	} else if (codec_fourcc == CC4('v', 'p', '0', '9')) {
		h->codec_type = IRIS_CODEC_VP9;
	} else if (codec_fourcc == CC4('a', 'v', '0', '1')) {
		h->codec_type = IRIS_CODEC_AV1;
	} else {
		h->codec_type = IRIS_CODEC_HEVC;
	}
	h->param_annexb = malloc(IRIS_HWDEC_PARAM_CAP);
	h->bs_cap = IRIS_HWDEC_BS_CAP;
	h->bs_buf = malloc(h->bs_cap);
	h->out_cap = (depth > 8 || width > 1920 || height > 1088) ? (28u * 1024u * 1024u) : IRIS_HWDEC_OUT_CAP;
	h->out_buf = malloc(h->out_cap);

	if (h->param_annexb == NULL || h->bs_buf == NULL || h->out_buf == NULL) {
		iris_hwdec_close(h);
		return NULL;
	}

	if (h->codec_type == IRIS_CODEC_VP9) {
		if (record == NULL || record_size < 8u) {
			if (log_fn) log_fn("paravirtual: iris VP9 missing/short vpcC (%uB), fallback FFmpeg", record_size);
			iris_hwdec_close(h);
			return NULL;
		}
		h->nal_len_size = 0;
		h->param_len = 0;
	} else if (h->codec_type == IRIS_CODEC_AV1) {
		if (record == NULL || record_size < 4u) {
			if (log_fn) log_fn("paravirtual: iris AV1 missing/short av1C (%uB), fallback FFmpeg", record_size);
			iris_hwdec_close(h);
			return NULL;
		}
		h->nal_len_size = 0;
		uint32_t obu_len = record_size - 4u;
		if (obu_len > 0 && obu_len <= IRIS_HWDEC_PARAM_CAP) {
			memcpy(h->param_annexb, record + 4u, obu_len);
			h->param_len = obu_len;
		} else {
			h->param_len = 0;
			h->need_params = false;
		}
	} else {
		bool parsed = (h->codec_type == IRIS_CODEC_H264) ?
		    parse_avcc(record, record_size, &h->nal_len_size, h->param_annexb, IRIS_HWDEC_PARAM_CAP, &h->param_len) :
		    parse_hvcc(record, record_size, &h->nal_len_size, h->param_annexb, IRIS_HWDEC_PARAM_CAP, &h->param_len);
		if (!parsed || h->nal_len_size < 1u || h->nal_len_size > 4u) {
			if (log_fn) log_fn("paravirtual: iris failed to parse %s config record (%uB), fallback FFmpeg",
			    h->codec_type == IRIS_CODEC_H264 ? "avcC" : "hvcC", record_size);
			iris_hwdec_close(h);
			return NULL;
		}
	}

	struct iris_session_open op;
	memset(&op, 0, sizeof(op));
	op.codec_type = h->codec_type;
	op.width = (uint32_t)width;
	op.height = (uint32_t)height;
	if (ioctl(fd, IRIS_IOCTL_SESSION_OPEN, &op) != 0 || op.err != 0 || op.session_id == 0) {
		if (log_fn) log_fn("paravirtual: iris SESSION_OPEN err=%d errno=%d, fallback FFmpeg", op.err, errno);
		iris_hwdec_close(h);
		return NULL;
	}
	h->session_id = op.session_id;
	if (log_fn) {
		const char *cname = (h->codec_type == IRIS_CODEC_H264) ? "H.264" :
		    ((h->codec_type == IRIS_CODEC_VP9) ? "VP9" :
		    ((h->codec_type == IRIS_CODEC_AV1) ? "AV1" : "HEVC"));
		log_fn("paravirtual: iris HW session sid=%u %s %dx%d %dbit nal=%u param=%uB (NativeMetal V2 GPU CSC)",
		    h->session_id, cname,
		    width, height, depth, h->nal_len_size, h->param_len);
	}
	return h;
}

void
iris_hwdec_close(struct iris_hwdec *h)
{
	if (h == NULL) return;
	if (h->fd >= 0) {
		if (h->session_id != 0) {
			uint32_t sid = h->session_id;
			(void)ioctl(h->fd, IRIS_IOCTL_SESSION_CLOSE, &sid);
			h->session_id = 0;
		}
		close(h->fd);
		h->fd = -1;
	}
	if (h->log_fn && h->frames_in > 0) {
		h->log_fn("paravirtual: iris session ended: %llu in, %llu out",
		    (unsigned long long)h->frames_in, (unsigned long long)h->frames_out);
	}
	free(h->param_annexb);
	free(h->bs_buf);
	free(h->out_buf);
	free(h);
}

static int
do_decode_ioctl(struct iris_hwdec *h, const uint8_t *bs, uint32_t bs_len, uint64_t pts_us,
    uint32_t flags, int64_t *out_frame_id, int *out_w, int *out_h)
{
	h->has_last_frame = false;
	struct iris_decode_frame req;
	memset(&req, 0, sizeof(req));
	req.session_id = h->session_id;
	req.flags = flags;
	req.bitstream_ptr = (uint64_t)(uintptr_t)bs;
	req.bitstream_len = bs_len;
	req.pts_us = pts_us;
	req.out_ptr = (uint64_t)(uintptr_t)h->out_buf;
	req.out_cap = h->out_cap;

	if (ioctl(h->fd, IRIS_IOCTL_DECODE_FRAME, &req) != 0) {
		if (h->log_fn) h->log_fn("paravirtual: iris DECODE_FRAME ioctl errno=%d", errno);
		return -1;
	}
	if (req.err != 0) {
		if (req.err == EBUSY) {
			return -2; /* caller retries after short poll */
		}
		if (h->log_fn) h->log_fn("paravirtual: iris DECODE_FRAME err=%d cb_fsr=%#x pix_fsr=%#x",
		    req.err, req.cb_fsr, req.pixel_cb_fsr);
		return -1;
	}
	if (req.frame_ready) {
		h->last_req = req;
		h->has_last_frame = true;
		h->frames_out++;
		if (out_frame_id) *out_frame_id = (int64_t)req.pts_us;
		if (out_w) *out_w = (int)req.width;
		if (out_h) *out_h = (int)req.height;
		return 1;
	}
	return 0;
}

int
iris_hwdec_submit(struct iris_hwdec *h, int64_t frame_id, const uint8_t *sample, uint32_t sample_size,
    int64_t *out_frame_id, int *out_w, int *out_h)
{
	if (h == NULL || sample == NULL || sample_size == 0) return -1;
	const uint8_t *bs_ptr = NULL;
	uint32_t bs_len = 0;
	if (h->codec_type == IRIS_CODEC_VP9) {
		if (sample_size > h->bs_cap) {
			if (h->log_fn) h->log_fn("paravirtual: iris VP9 sample too large (%u > %u), fallback", sample_size, h->bs_cap);
			return -1;
		}
		bs_ptr = sample;
		bs_len = sample_size;
	} else if (h->codec_type == IRIS_CODEC_AV1) {
		if (h->need_params && h->param_len > 0) {
			if (h->param_len > h->bs_cap || sample_size > h->bs_cap - h->param_len) {
				return -1;
			}
			memcpy(h->bs_buf, h->param_annexb, h->param_len);
			memcpy(h->bs_buf + h->param_len, sample, sample_size);
			bs_ptr = h->bs_buf;
			bs_len = h->param_len + sample_size;
			h->need_params = false;
		} else {
			if (sample_size > h->bs_cap) {
				if (h->log_fn) h->log_fn("paravirtual: iris AV1 sample too large (%u > %u), fallback", sample_size, h->bs_cap);
				return -1;
			}
			bs_ptr = sample;
			bs_len = sample_size;
		}
	} else {
		if (!convert_sample_to_annexb(h, sample, sample_size, &bs_len)) {
			return -1;
		}
		bs_ptr = h->bs_buf;
	}
	h->frames_in++;
	int r = do_decode_ioctl(h, bs_ptr, bs_len, (uint64_t)frame_id, IRIS_DEC_FLAG_POLL,
	    out_frame_id, out_w, out_h);
	if (r == -2) {
		/* Input still inflight or RAW pool full: briefly poll output before retrying input. */
		for (int i = 0; i < 25 && r == -2; i++) {
			int pr = do_decode_ioctl(h, NULL, 0, 0, IRIS_DEC_FLAG_POLL, out_frame_id, out_w, out_h);
			if (pr == 1) {
				return 1;
			}
			usleep(2000);
			r = do_decode_ioctl(h, bs_ptr, bs_len, (uint64_t)frame_id, IRIS_DEC_FLAG_POLL,
			    out_frame_id, out_w, out_h);
		}
	}
	return (r == -2) ? -1 : r;
}

int
iris_hwdec_poll(struct iris_hwdec *h, int64_t *out_frame_id, int *out_w, int *out_h)
{
	if (h == NULL) return -1;
	int r = do_decode_ioctl(h, NULL, 0, 0, IRIS_DEC_FLAG_POLL, out_frame_id, out_w, out_h);
	return (r == -2) ? 0 : r;
}

bool
iris_hwdec_size_changed(struct iris_hwdec *h, int *out_w, int *out_h)
{
	if (h == NULL || !h->has_last_frame || h->size_reported) return false;
	int w = (int)h->last_req.width, hh = (int)h->last_req.height;
	if (w > 0 && hh > 0 && (w != h->init_w || hh != h->init_h)) {
		h->size_reported = true;
		if (out_w) *out_w = w;
		if (out_h) *out_h = hh;
		return true;
	}
	return false;
}

static void
apply_color_attrs(struct iris_hwdec *h, IOSurfaceRef surface, uint32_t w, uint32_t hh, uint32_t cinfo, bool is_10bit)
{
	/* Safe resolution-based SDR defaults; 0x3000155 packing in Iris VPU40 returns 0x21202 (H.264)
	 * and 0x34021202 (HEVC 8-bit & 10-bit SDR), so (cinfo>>8)&0xff == 0x12 (18) MUST NOT be mapped
	 * to HLG! Keep HDR transfer mapping gated behind /private/var/tmp/iris-hdr until the exact
	 * bitfield layout is verified on a real PQ/HLG HDR stream. */
	bool is_hd = (w >= 1280u || hh >= 720u);
	CFStringRef matrix = is_hd ? CFSTR("ITU_R_709_2") : CFSTR("ITU_R_601_4");
	CFStringRef prim = is_hd ? CFSTR("ITU_R_709_2") : CFSTR("SMPTE_C");
	CFStringRef tf = CFSTR("ITU_R_709_2");

	if (is_10bit && cinfo != 0 && access("/private/var/tmp/iris-hdr", F_OK) == 0) {
		/* HFI_PROP_SIGNAL_COLOR_INFO (qcom/iris): [31:24]=color_format, [23:16]=primaries,
		 * [15:8]=transfer, [7:0]=matrix (to be confirmed on real HDR stream before enforcing). */
		uint32_t mat = cinfo & 0xffu;
		uint32_t trc = (cinfo >> 8) & 0xffu;
		uint32_t pri = (cinfo >> 16) & 0xffu;
		if (mat == 9u || mat == 10u || pri == 9u) {
			matrix = CFSTR("ITU_R_2020");
			prim = CFSTR("ITU_R_2020");
		} else if (mat == 1u) {
			matrix = CFSTR("ITU_R_709_2");
			prim = CFSTR("ITU_R_709_2");
		} else if (mat == 5u || mat == 6u) {
			matrix = CFSTR("ITU_R_601_4");
			prim = CFSTR("SMPTE_C");
		}
		if (trc == 16u) tf = CFSTR("SMPTE_ST_2084_PQ");
		else if (trc == 18u) tf = CFSTR("ITU_R_2100_HLG");
	}
	IOSurfaceSetValue(surface, CFSTR("IOSurfaceYCbCrMatrix"), matrix);
	IOSurfaceSetValue(surface, CFSTR("IOSurfaceColorPrimaries"), prim);
	IOSurfaceSetValue(surface, CFSTR("IOSurfaceTransferFunction"), tf);
	h->last_color_info = cinfo;
}

bool
iris_hwdec_copy_surface(struct iris_hwdec *h, IOSurfaceRef surface)
{
	if (h == NULL || !h->has_last_frame || surface == NULL) {
		return false;
	}
	const struct iris_decode_frame *r = &h->last_req;
	if (r->out_bytes == 0 || r->y_stride == 0 || r->y_scanlines == 0) {
		return false;
	}
	if (IOSurfaceGetPlaneCount(surface) < 2) {
		return false;
	}
	uint32_t sfmt = IOSurfaceGetPixelFormat(surface);
	bool surf_10bit = (sfmt == CC4('x', '4', '2', '0') || sfmt == CC4('x', 'f', '2', '0'));
	bool surf_8bit = (sfmt == CC4('4', '2', '0', 'v') || sfmt == CC4('4', '2', '0', 'f'));
	if ((!r->is_10bit && !surf_8bit) || (r->is_10bit && !surf_10bit)) {
		if (!h->surface_attrs_warned && h->log_fn) {
			h->surface_attrs_warned = true;
			h->log_fn("paravirtual: iris surface format mismatch fmt=%#x is_10bit=%u", sfmt, r->is_10bit);
		}
		return false;
	}
	if (IOSurfaceLock(surface, 0, NULL) != 0) {
		return false;
	}

	uint8_t *dst_y = IOSurfaceGetBaseAddressOfPlane(surface, 0);
	uint8_t *dst_uv = IOSurfaceGetBaseAddressOfPlane(surface, 1);
	size_t dst_ys = IOSurfaceGetBytesPerRowOfPlane(surface, 0);
	size_t dst_uvs = IOSurfaceGetBytesPerRowOfPlane(surface, 1);
	size_t dst_yw = IOSurfaceGetWidthOfPlane(surface, 0);
	size_t dst_yh = IOSurfaceGetHeightOfPlane(surface, 0);
	size_t dst_uvw = IOSurfaceGetWidthOfPlane(surface, 1);
	size_t dst_uvh = IOSurfaceGetHeightOfPlane(surface, 1);

	if (dst_y == NULL || dst_uv == NULL) {
		IOSurfaceUnlock(surface, 0, NULL);
		return false;
	}

	size_t bpp = r->is_10bit ? 2u : 1u;
	size_t copy_h = r->height < dst_yh ? r->height : dst_yh;
	size_t copy_y_bytes = (size_t)r->width * bpp;
	if (copy_y_bytes > dst_yw * bpp) copy_y_bytes = dst_yw * bpp;
	if (copy_y_bytes > r->y_stride) copy_y_bytes = r->y_stride;
	if (copy_y_bytes > dst_ys) copy_y_bytes = dst_ys;

	size_t ch = (r->height + 1u) / 2u;
	if (ch > dst_uvh) ch = dst_uvh;
	size_t uv_off = (size_t)r->y_stride * (size_t)r->y_scanlines;
	if (uv_off + (size_t)r->uv_stride * ch > r->out_bytes) {
		IOSurfaceUnlock(surface, 0, NULL);
		return false;
	}
	const uint8_t *src_y = h->out_buf;
	const uint8_t *src_uv = h->out_buf + uv_off;

	for (size_t row = 0; row < copy_h; row++) {
		memcpy(dst_y + row * dst_ys, src_y + row * r->y_stride, copy_y_bytes);
	}

	size_t copy_uv_bytes = (size_t)((r->width + 1u) / 2u) * 2u * bpp;
	if (copy_uv_bytes > dst_uvw * 2u * bpp) copy_uv_bytes = dst_uvw * 2u * bpp;
	if (copy_uv_bytes > r->uv_stride) copy_uv_bytes = r->uv_stride;
	if (copy_uv_bytes > dst_uvs) copy_uv_bytes = dst_uvs;

	for (size_t row = 0; row < ch; row++) {
		memcpy(dst_uv + row * dst_uvs, src_uv + row * r->uv_stride, copy_uv_bytes);
	}

	IOSurfaceUnlock(surface, 0, NULL);
	apply_color_attrs(h, surface, r->width, r->height, r->color_info, r->is_10bit != 0);
	h->has_last_frame = false;
	return true;
}

void
iris_hwdec_flush(struct iris_hwdec *h)
{
	if (h == NULL || h->fd < 0 || h->session_id == 0) return;
	uint32_t sid = h->session_id;
	(void)ioctl(h->fd, IRIS_IOCTL_SESSION_FLUSH, &sid);
	h->need_params = true;
	h->has_last_frame = false;
}
