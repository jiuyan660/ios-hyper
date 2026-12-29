/* (2026-12-01) camera_device.c <-> gpu_isp.c (cameracaptured, iOS 27 only) */
#ifndef GPU_ISP_INTERNAL_H
#define GPU_ISP_INTERNAL_H

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "camera_isp.h"

void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));
#define camera_say hakios_camera_say

/* memory for a frame of `bytes' that the GPU reads as it is (page-aligned, kept for the next frames): NULL, the processor's */
uint8_t *gpu_isp_frame(size_t bytes);
/* whether `frame' is gpu_isp_frame()'s (not to be freed) */
bool gpu_isp_owns(const uint8_t *frame);
/* isp_render_nv12()'s picture into pb (locked, NV12) on the GPU: false, nothing written, when the processor is to make it */
bool gpu_isp_render(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *frame, CVPixelBufferRef pb,
    uint32_t width, uint32_t height, bool video_range);

enum {
	GISP_PIPE_FALLBACK = 0,
	GISP_PIPE_OK       = 1,
	GISP_PIPE_PRIMED   = 2,
};

/*
 * Double-buffered async GPU ISP for single-scaler moving preview:
 * collects the previously committed frame (overlapping GPU work with read() + isp_measure())
 * and enqueues the current frame without blocking.
 * Returns GISP_PIPE_OK (pb filled), GISP_PIPE_PRIMED (first frame enqueued, skip delivery),
 * or GISP_PIPE_FALLBACK (caller renders on CPU).
 */
int gpu_isp_pipeline_step(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *frame,
    CVPixelBufferRef pb, uint32_t width, uint32_t height, bool video_range);
void gpu_isp_flush(void);

#endif
