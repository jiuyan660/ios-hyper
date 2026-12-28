/* cameracaptured: the preview's pictures for the rear display camera (rear_frames.c) */
#ifndef REAR_FRAMES_H
#define REAR_FRAMES_H
#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>

/* a preview picture before its turn: degrees (0, 90, 180, 270) clockwise, then the flips, make it upright */
void rear_frames_take(CVPixelBufferRef picture, int degrees, bool flip_horizontal, bool flip_vertical);
#endif
