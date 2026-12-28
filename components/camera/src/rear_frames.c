/*
 * The rear display camera's viewfinder: while Camera says the rear screen is on (rear/rear_camera_shared.h), each preview
 * picture is also made small, mirrored, and left in the shared memory for reard. Off, it costs one read of a word.
 */
#include "rear_frames.h"
#include "rear_frames_core.h"
#include "../../rear/rear_camera_shared.h"
#include <fcntl.h>
#include <notify.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

extern int hakios_camera_log;

static struct rc_shared *
shared(void)
{
	static struct rc_shared *s;
	static time_t tried;
	time_t now;
	int fd;

	if (s != NULL) {
		return s;
	}
	now = time(NULL);
	if (now == tried) {             /* (reard makes it; not yet, or this phone has no rear screen: once a second) */
		return NULL;
	}
	tried = now;
	fd = shm_open(RC_NAME, O_RDWR);
	if (fd < 0) {
		return NULL;
	}
	void *at = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (at != MAP_FAILED) {
		if (((struct rc_shared *)at)->magic == RC_MAGIC) {
			s = at;
		} else {
			munmap(at, sizeof(*s));
		}
	}
	return s;
}

void
rear_frames_take(CVPixelBufferRef picture, int degrees, bool flip_horizontal, bool flip_vertical)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static uint64_t spent;
	static uint32_t taken;
	struct rc_shared *s;
	OSType format;

	if (picture == NULL || pthread_mutex_trylock(&lock) != 0) {
		return;
	}
	s = shared();
	if (s == NULL || !s->rear_on) {
		taken = 0;
		pthread_mutex_unlock(&lock);
		return;
	}
	format = CVPixelBufferGetPixelFormatType(picture);
	if ((format == '420v' || format == '420f') && CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
		struct rf_picture p = {
			.luma = CVPixelBufferGetBaseAddressOfPlane(picture, 0), .chroma = CVPixelBufferGetBaseAddressOfPlane(picture, 1),
			.luma_stride = CVPixelBufferGetBytesPerRowOfPlane(picture, 0), .chroma_stride = CVPixelBufferGetBytesPerRowOfPlane(picture, 1),
			.w = (int)CVPixelBufferGetWidth(picture), .h = (int)CVPixelBufferGetHeight(picture), .full_range = format == '420f',
			.degrees = degrees, .flip_h = flip_horizontal, .flip_v = flip_vertical,
		};
		uint32_t next = s->frame_seq + 1;
		bool video = s->mode == RC_MODE_VIDEO;
		int w = video ? RC_VIDEO_W : RC_PHOTO_W, h = video ? RC_VIDEO_H : RC_PHOTO_H;
		uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

		if (rf_make(&p, s->frame[next & 1], w, h)) {
			s->frame_w[next & 1] = (uint32_t)w;
			s->frame_h[next & 1] = (uint32_t)h;
			atomic_thread_fence(memory_order_release);
			s->frame_seq = next;
			notify_post(RC_NOTE_FRAME);
			spent += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
			if (++taken % 300 == 1) {
				dprintf(hakios_camera_log, "hakios: rear camera: %dx%d turned %d%s%s -> %dx%d, picture %u, %.1f ms each\n", p.w, p.h,
				    degrees, flip_horizontal ? " H" : "", flip_vertical ? " V" : "", w, h, taken,
				    (double)spent / 1e6 / (taken == 1 ? 1 : 300));
				spent = 0;
			}
		}
		CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	}
	pthread_mutex_unlock(&lock);
}
