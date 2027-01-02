/*
 * iris_hwdec.h: SM8850 Iris VPU v4.0 (/dev/hakios-iris) userland helper for vtparavirt.c.
 * Outputs linear NV12 ('420v') / P010 ('x420') directly into CoreVideo IOSurface planes
 * so NativeMetal V2 (libNativeAdrenoMetalV2.dylib nm_ycbcr_csc) converts on GPU.
 * Zero m2v / Vulkan / OSMesa dependency.
 */
#ifndef _HAKIOS_IRIS_HWDEC_H_
#define _HAKIOS_IRIS_HWDEC_H_

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <stdbool.h>
#include <stdint.h>

struct iris_hwdec;

/* Check process allowlist, switches (/private/var/tmp/iris-off, HAKIOS_IRIS_HW=0), codec, size & depth. */
bool iris_hwdec_wanted(uint32_t codec_fourcc, int width, int height, int depth);

/* Open a hardware decode session from avcC or hvcC record. Returns NULL to fall back to FFmpeg. */
struct iris_hwdec *iris_hwdec_open(uint32_t codec_fourcc, const uint8_t *record, uint32_t record_size,
    int width, int height, int depth, void (*log_fn)(const char *, ...));

void iris_hwdec_close(struct iris_hwdec *h);

/*
 * Submit one length-prefixed AVCC/HVCC sample (frame_id carried verbatim via pts_us).
 * Returns: 1 = frame decoded into internal buffer (call iris_hwdec_copy_surface),
 *          0 = accepted, no frame ready yet,
 *         -1 = fatal hardware/session error (caller should fall back or close).
 */
int iris_hwdec_submit(struct iris_hwdec *h, int64_t frame_id, const uint8_t *sample, uint32_t sample_size,
    int64_t *out_frame_id, int *out_w, int *out_h);

/* Poll for any already-decoded output frame without sending new input. Returns 1/0/-1. */
int iris_hwdec_poll(struct iris_hwdec *h, int64_t *out_frame_id, int *out_w, int *out_h);

/* Copy the last ready frame (from submit/poll returning 1) row-by-row into IOSurface and tag color info. */
bool iris_hwdec_copy_surface(struct iris_hwdec *h, IOSurfaceRef surface);

/* Notify caller if hardware reported a real display size differing from initial hint. */
bool iris_hwdec_size_changed(struct iris_hwdec *h, int *out_w, int *out_h);

/* Reset decoder parameter injection flag after flush/seek. */
void iris_hwdec_flush(struct iris_hwdec *h);

#endif /* _HAKIOS_IRIS_HWDEC_H_ */
