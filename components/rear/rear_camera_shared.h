/*
 * The rear display camera: what the three programs that make it share, in one POSIX shared memory object.
 *
 *   reard           (rear/reard_camera.h)     makes the object, draws the rear screen, reads its fingers, sends commands
 *   Camera          (rear/camera_rear.m)      says what the app is doing, carries the commands out, covers the front screen
 *   cameracaptured  (camera/src/rear_frames.c) writes the preview's pictures, only while rear_on is set
 *
 * Each field has one writer, named below. The object belongs to mobile (0600): the camera's pictures are in it.
 */
#ifndef REAR_CAMERA_SHARED_H
#define REAR_CAMERA_SHARED_H
#include <stdint.h>

#define RC_NAME         "/ioshyper.rearcam"
#define RC_MAGIC        0x52434d32u
#define RC_NOTE_APP     "com.ioshyper.rear.camera.app"      /* Camera's fields changed */
#define RC_NOTE_COMMAND "com.ioshyper.rear.camera.command"  /* a command was added */
#define RC_NOTE_FRAME   "com.ioshyper.rear.camera.frame"    /* a picture was written */

#define RC_PHOTO_W      446             /* 3:4 on the rear screen, its whole height */
#define RC_PHOTO_H      594
#define RC_VIDEO_W      334             /* 9:16 */
#define RC_VIDEO_H      594

enum { RC_MODE_PHOTO = 0, RC_MODE_VIDEO = 1, RC_MODE_PORTRAIT = 6 };                    /* (CAMCaptureMode's numbers) */
enum { RC_ENTER = 1, RC_LEAVE, RC_SHUTTER, RC_SET_MODE, RC_SET_ZOOM };

struct rc_command { uint32_t what; int32_t value; };

struct rc_shared {
	uint32_t                magic;                  /* reard, last */
	/* reard */
	volatile uint32_t       allowed;                /* Settings > Xiaomi > Camera */
	volatile uint32_t       command_seq;            /* the number of commands so far; the last is commands[(seq - 1) % 8] */
	struct rc_command       commands[8];
	/* Camera */
	volatile uint32_t       app_pid;                /* 0: not on the front screen */
	volatile uint32_t       rear_on;                /* the rear screen is the viewfinder */
	volatile uint32_t       mode, modes;            /* the mode; the modes there are, a bit each */
	volatile uint32_t       capturing;              /* a video is being recorded */
	volatile uint32_t       zoom10;                 /* 10 = "1x" */
	/* cameracaptured */
	volatile uint32_t       frame_seq;              /* the last picture is frame[seq & 1] */
	volatile uint32_t       frame_w[2], frame_h[2];
	uint32_t                frame[2][RC_PHOTO_W * RC_PHOTO_H];      /* BGRA, mirrored: what one sees of oneself */
};
#endif
