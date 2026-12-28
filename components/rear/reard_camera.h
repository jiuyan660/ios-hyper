/*
 * The rear display camera, the rear screen's part (included by reard.m): while Camera is open on the front screen the rear one
 * says how to turn it into the viewfinder; a swipe to the right does so, and then it shows the live picture, mirrored, with
 * the modes, the zoom, a timer, the shutter and what was taken since. The layout is HyperOS's, measured on its screenshots.
 * The other two parts: camera_rear.m (Camera.app) and camera/src/rear_frames.c (cameracaptured).
 */
#include <ImageIO/ImageIO.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include "rear_camera_shared.h"

#define RC_LOGO         @"/hakios/share/port-icon/rear-camera-logo.png"        /* optional: the two lines as a picture */
#define RC_CARD_CX      566
#define RC_SIDE_X       884
#define RC_RADIUS       26

typedef enum { RC_OFF, RC_IDLE, RC_LIVE, RC_SHOTS } RCScreen;

@interface RCShot : NSObject
@property (nonatomic, strong) UIImage *image;
@property (nonatomic) BOOL video;
@end
@implementation RCShot
@end

static struct rc_shared *rc;
static RCScreen rc_screen = RC_OFF;
static bool rc_was_on, rc_mapped_said;
static uint32_t *rc_over_px, *rc_back_px;               /* the controls over the picture; the blurred picture around it */
static CGContextRef rc_over_ctx;
static NSString *rc_over_key;
static uint32_t rc_seen_frame, rc_back_age;
static uint64_t rc_entered_ms, rc_flash_ms, rc_shot_ms;
static int rc_timer_secs, rc_shot_at;
static uint64_t rc_countdown_end;
static bool rc_capturing; static uint64_t rc_capture_t0;
static NSMutableArray<RCShot *> *rc_shots;
static dispatch_source_t rc_beat;                       /* the running text, the countdown */

static void
rc_make(void)
{
	mode_t mask = umask(0);
	uid_t was = geteuid();

	if (was == 0) { seteuid(501); }                 /* mobile's, as Camera and cameracaptured are */
	int fd = shm_open(RC_NAME, O_RDWR | O_CREAT, 0600);
	if (was == 0) { seteuid(was); }
	umask(mask);
	if (fd < 0) { say("rear camera: no shared memory: %s", strerror(errno)); return; }
	struct stat st;
	if (fstat(fd, &st) == 0 && st.st_size < (off_t)sizeof(*rc) && ftruncate(fd, sizeof(*rc)) != 0) {
		say("rear camera: the shared memory has no size: %s", strerror(errno)); close(fd); return;
	}
	void *at = mmap(NULL, sizeof(*rc), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (at == MAP_FAILED) { say("rear camera: not mapped: %s", strerror(errno)); return; }
	rc = at;
	rc->rear_on = 0;
	rc->magic = RC_MAGIC;
	rc_shots = [NSMutableArray array];
}

static void
rc_send(uint32_t what, int32_t value)
{
	uint32_t n = rc->command_seq;

	rc->commands[n % 8] = (struct rc_command){ what, value };
	atomic_thread_fence(memory_order_release);
	rc->command_seq = n + 1;
	notify_post(RC_NOTE_COMMAND);
}

static bool
rc_app_there(void)
{
	pid_t pid = rc != NULL && rc->allowed ? (pid_t)rc->app_pid : 0;

	if (pid <= 0) { return false; }
	if (kill(pid, 0) != 0 && errno == ESRCH) {      /* it died: nobody else would say so */
		rc->app_pid = 0; rc->rear_on = 0;
		return false;
	}
	return true;
}

/* ---- drawing ---- */

static void
rc_line(CGContextRef ctx, UIColor *c, CGFloat w, const CGPoint *p, int n)
{
	CGContextSetStrokeColorWithColor(ctx, c.CGColor); CGContextSetLineWidth(ctx, w);
	CGContextSetLineCap(ctx, kCGLineCapRound); CGContextSetLineJoin(ctx, kCGLineJoinRound);
	CGContextBeginPath(ctx); CGContextAddLines(ctx, p, (size_t)n); CGContextStrokePath(ctx);
}

static void
rc_disc(CGContextRef ctx, CGFloat x, CGFloat y, CGFloat r, UIColor *c)
{
	CGContextSetFillColorWithColor(ctx, c.CGColor); CGContextFillEllipseInRect(ctx, CGRectMake(x - r, y - r, 2 * r, 2 * r));
}

static void
rc_draw_idle_text(CGContextRef ctx)
{
	static NSAttributedString *text; static CGFloat wide;
	if (text == nil) {
		text = [[NSAttributedString alloc] initWithString:L(@"Swipe right to switch to rear display camera", @"向右滑动切换至背屏相机")
		    attributes:@{ NSFontAttributeName: [UIFont systemFontOfSize:41], NSForegroundColorAttributeName: [UIColor colorWithWhite:0.8 alpha:1] }];
		wide = text.size.width;
	}
	const CGFloat x0 = 446, x1 = 806, gap = 110;
	CGFloat by = fmod((double)(now_ms() - rc_entered_ms) * 0.09, wide + gap);
	CGContextSaveGState(ctx);
	CGContextClipToRect(ctx, CGRectMake(x0, 450, x1 - x0, 60));
	[text drawAtPoint:CGPointMake(x0 + 11 - by, 478 - text.size.height / 2)];
	[text drawAtPoint:CGPointMake(x0 + 11 - by + wide + gap, 478 - text.size.height / 2)];
	/* soft ends */
	CGColorSpaceRef gray = CGColorSpaceCreateDeviceRGB();
	const CGFloat stops[] = { 0, 1 }, parts[] = { 0, 0, 0, 1, 0, 0, 0, 0 };
	CGGradientRef g = CGGradientCreateWithColorComponents(gray, parts, stops, 2);
	CGContextSaveGState(ctx); CGContextClipToRect(ctx, CGRectMake(x0, 450, 26, 60));
	CGContextDrawLinearGradient(ctx, g, CGPointMake(x0, 0), CGPointMake(x0 + 26, 0), 0); CGContextRestoreGState(ctx);
	CGContextSaveGState(ctx); CGContextClipToRect(ctx, CGRectMake(x1 - 26, 450, 26, 60));
	CGContextDrawLinearGradient(ctx, g, CGPointMake(x1, 0), CGPointMake(x1 - 26, 0), 0); CGContextRestoreGState(ctx);
	CGGradientRelease(g); CGColorSpaceRelease(gray);
	CGContextRestoreGState(ctx);
}

static void
rc_draw_idle(CGContextRef ctx, bool all)
{
	UIGraphicsPushContext(ctx);
	[UIColor.blackColor setFill];
	if (all) {
		UIRectFill(CGRectMake(0, 0, SEEN_W, SEEN_H));
		UIImage *logo = [UIImage imageWithContentsOfFile:RC_LOGO];
		if (logo != nil) {
			[logo drawInRect:CGRectMake(362, 211, 543, 113)];
		} else {
			[@"Xiaomi 17 Pro Max" drawAtPoint:CGPointMake(362, 205) withAttributes:@{
			    NSFontAttributeName: [UIFont systemFontOfSize:38 weight:UIFontWeightSemibold], NSForegroundColorAttributeName: UIColor.whiteColor }];
		}
		for (int i = 0; i < 2; i++) {
			CGFloat x = 365 + 15 * i;
			rc_line(ctx, [UIColor colorWithWhite:0.5 alpha:1], 4, (CGPoint[]){ { x, 460 }, { x + 12, 478 }, { x, 496 } }, 3);
		}
	} else {
		UIRectFill(CGRectMake(440, 446, 372, 68));
	}
	rc_draw_idle_text(ctx);
	UIGraphicsPopContext();
}

static NSString *
rc_mode_name(uint32_t mode)
{
	return mode == RC_MODE_VIDEO ? L(@"Video", @"录像") : mode == RC_MODE_PORTRAIT ? L(@"Portrait", @"人像") : L(@"Photo", @"拍照");
}

static NSArray<NSNumber *> *
rc_modes(void)
{
	NSMutableArray *a = [NSMutableArray array];
	for (NSNumber *m in @[@(RC_MODE_VIDEO), @(RC_MODE_PHOTO), @(RC_MODE_PORTRAIT)]) {
		if (rc->modes & (1u << m.unsignedIntValue)) { [a addObject:m]; }
	}
	return a;
}

static NSString *
rc_zoom_name(uint32_t z)
{
	return z % 10 == 0 ? [NSString stringWithFormat:@"%u×", z / 10] : [NSString stringWithFormat:@"%u.%u×", z / 10, z % 10];
}

static int
rc_countdown(void)
{
	uint64_t now = now_ms();
	return rc_countdown_end > now ? (int)((rc_countdown_end - now + 999) / 1000) : 0;
}

/* the controls, redrawn only when one of them changes */
static bool
rc_draw_over(void)
{
	int count = rc_countdown(), secs = rc_capturing ? (int)((now_ms() - rc_capture_t0) / 1000) : -1;
	NSString *key = [NSString stringWithFormat:@"%u %u %u %d %d %d %d %p", rc->mode, rc->modes, rc->zoom10, rc_timer_secs, count, secs,
	    (int)rc_shots.count, rc_shots.lastObject.image];
	if ([key isEqualToString:rc_over_key]) { return false; }
	rc_over_key = key;

	CGContextRef ctx = rc_over_ctx;
	UIColor *glass = [UIColor colorWithWhite:1 alpha:0.17], *white = UIColor.whiteColor, *yellow = [UIColor colorWithRed:1 green:0.79 blue:0.16 alpha:1];
	bool video = rc->mode == RC_MODE_VIDEO;
	memset(rc_over_px, 0, (size_t)SEEN_W * SEEN_H * 4);
	UIGraphicsPushContext(ctx);

	[glass setFill];
	if (secs >= 0) {                                /* recording: the time, no way out until it stops */
		[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(RC_CARD_CX - 62, 40, 124, 48) cornerRadius:24] fill];
		rc_disc(ctx, RC_CARD_CX - 40, 64, 7, RED);
		centred([NSString stringWithFormat:@"%02d:%02d", secs / 60, secs % 60], [UIFont monospacedDigitSystemFontOfSize:26 weight:UIFontWeightMedium], white,
		    RC_CARD_CX + 12, 64);
	} else {
		[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(RC_CARD_CX - 42, 36, 84, 60) cornerRadius:30] fill];
		rc_line(ctx, white, 5, (CGPoint[]){ { RC_CARD_CX - 14, 60 }, { RC_CARD_CX, 73 }, { RC_CARD_CX + 14, 60 } }, 3);

		/* the modes: the chosen one in the middle */
		NSArray<NSNumber *> *modes = rc_modes();
		NSUInteger at = [modes indexOfObject:@(rc->mode)];
		UIFont *f = [UIFont systemFontOfSize:27 weight:UIFontWeightMedium];
		if (at != NSNotFound) {
			CGFloat x = RC_CARD_CX, half = [rc_mode_name(rc->mode) sizeWithAttributes:@{ NSFontAttributeName: f }].width / 2;
			CGFloat card = video ? RC_VIDEO_W : RC_PHOTO_W;
			CGContextSaveGState(ctx);
			CGContextClipToRect(ctx, CGRectMake(RC_CARD_CX - card / 2, 500, card, 80));
			CGContextSetShadowWithColor(ctx, CGSizeZero, 5, [UIColor colorWithWhite:0 alpha:0.55].CGColor);
			centred(rc_mode_name(rc->mode), f, yellow, x, 540);
			CGFloat left = x - half, right = x + half;
			if (at > 0) {
				CGFloat w = [rc_mode_name(modes[at - 1].unsignedIntValue) sizeWithAttributes:@{ NSFontAttributeName: f }].width;
				centred(rc_mode_name(modes[at - 1].unsignedIntValue), f, white, left - 32 - w / 2, 540);
			}
			if (at + 1 < modes.count) {
				CGFloat w = [rc_mode_name(modes[at + 1].unsignedIntValue) sizeWithAttributes:@{ NSFontAttributeName: f }].width;
				centred(rc_mode_name(modes[at + 1].unsignedIntValue), f, white, right + 32 + w / 2, 540);
			}
			CGContextRestoreGState(ctx);
		}

		/* what was taken last */
		UIImage *last = rc_shots.lastObject.image;
		if (last != nil) {
			rc_disc(ctx, RC_SIDE_X, 90, 43, glass);
			CGContextSaveGState(ctx);
			CGContextAddEllipseInRect(ctx, CGRectMake(RC_SIDE_X - 39, 51, 78, 78)); CGContextClip(ctx);
			CGFloat s = 78 / MIN(last.size.width, last.size.height);
			[last drawInRect:CGRectMake(RC_SIDE_X - last.size.width * s / 2, 90 - last.size.height * s / 2, last.size.width * s, last.size.height * s)];
			CGContextRestoreGState(ctx);
		} else {
			CGContextSetStrokeColorWithColor(ctx, white.CGColor); CGContextSetLineWidth(ctx, 3.5);
			CGContextStrokeEllipseInRect(ctx, CGRectMake(RC_SIDE_X - 41, 49, 82, 82));
			CGContextSaveGState(ctx);
			CGContextAddEllipseInRect(ctx, CGRectMake(RC_SIDE_X - 41, 49, 82, 82)); CGContextClip(ctx);
			rc_line(ctx, white, 3.5, (CGPoint[]){ { RC_SIDE_X - 38, 113 }, { RC_SIDE_X - 20, 95 }, { RC_SIDE_X - 5, 110 }, { RC_SIDE_X + 18, 88 }, { RC_SIDE_X + 40, 110 } }, 5);
			CGContextRestoreGState(ctx);
			rc_disc(ctx, RC_SIDE_X + 14, 72, 5, white);
		}

		/* the timer, where HyperOS has its beauty button */
		UIColor *tc = rc_timer_secs > 0 ? yellow : white;
		rc_disc(ctx, RC_SIDE_X, 359, 43, glass);
		if (rc_timer_secs > 0) {
			centred([NSString stringWithFormat:@"%ds", rc_timer_secs], [UIFont systemFontOfSize:29 weight:UIFontWeightSemibold], tc, RC_SIDE_X, 359);
		} else {
			CGContextSetStrokeColorWithColor(ctx, tc.CGColor); CGContextSetLineWidth(ctx, 3.5);
			CGContextStrokeEllipseInRect(ctx, CGRectMake(RC_SIDE_X - 17, 346, 34, 34));
			rc_line(ctx, tc, 3.5, (CGPoint[]){ { RC_SIDE_X, 363 }, { RC_SIDE_X, 354 } }, 2);
			rc_line(ctx, tc, 3.5, (CGPoint[]){ { RC_SIDE_X - 6, 338 }, { RC_SIDE_X + 6, 338 } }, 2);
		}
	}
	rc_disc(ctx, RC_SIDE_X, 236, 43, glass);
	centred(rc_zoom_name(rc->zoom10), [UIFont systemFontOfSize:29 weight:UIFontWeightSemibold], white, RC_SIDE_X, 236);

	/* the shutter */
	CGContextSetStrokeColorWithColor(ctx, white.CGColor); CGContextSetLineWidth(ctx, 4.5);
	CGContextStrokeEllipseInRect(ctx, CGRectMake(RC_SIDE_X - 61.5, 442.5, 123, 123));
	if (secs >= 0) {
		[RED setFill]; [[UIBezierPath bezierPathWithRoundedRect:CGRectMake(RC_SIDE_X - 22, 482, 44, 44) cornerRadius:10] fill];
	} else {
		rc_disc(ctx, RC_SIDE_X, 504, 56, video ? [UIColor colorWithRed:0.89 green:0.11 blue:0.1 alpha:1] : white);
	}
	if (count > 0) {
		CGContextSetShadowWithColor(ctx, CGSizeZero, 14, [UIColor colorWithWhite:0 alpha:0.6].CGColor);
		centred([NSString stringWithFormat:@"%d", count], [UIFont systemFontOfSize:190 weight:UIFontWeightSemibold], white, RC_CARD_CX, 290);
		CGContextSetShadowWithColor(ctx, CGSizeZero, 0, NULL);
	}
	UIGraphicsPopContext();
	return true;
}

/* the picture around the card: 24 x 32 of it, softened, stretched over the screen and darkened */
static void
rc_make_back(const uint32_t *px, int w, int h)
{
	enum { BW = 24, BH = 16 };
	static float small[BH + 2][BW + 2][3], soft[BH + 2][BW + 2][3];
	int top = h / 6, high = h - 2 * top;            /* (the middle: the screen is wider than the picture) */

	for (int y = 0; y < BH; y++) {
		for (int x = 0; x < BW; x++) {
			float s[3] = { 0, 0, 0 };
			for (int k = 0; k < 16; k++) {
				uint32_t v = px[(top + (y * 4 + k / 4) * high / (BH * 4)) * w + (x * 4 + k % 4) * w / (BW * 4)];
				s[0] += v & 255; s[1] += v >> 8 & 255; s[2] += v >> 16 & 255;
			}
			for (int c = 0; c < 3; c++) { small[y + 1][x + 1][c] = s[c] / 16; }
		}
	}
	for (int pass = 0; pass < 3; pass++) {
		for (int y = 0; y < BH + 2; y++) { memcpy(small[y][0], small[y][1], 12); memcpy(small[y][BW + 1], small[y][BW], 12); }
		memcpy(small[0], small[1], sizeof(small[0])); memcpy(small[BH + 1], small[BH], sizeof(small[0]));
		for (int y = 1; y <= BH; y++) {
			for (int x = 1; x <= BW; x++) {
				for (int c = 0; c < 3; c++) {
					soft[y][x][c] = (small[y][x][c] * 4 + (small[y - 1][x][c] + small[y + 1][x][c] + small[y][x - 1][c] + small[y][x + 1][c]) * 2 +
					    small[y - 1][x - 1][c] + small[y - 1][x + 1][c] + small[y + 1][x - 1][c] + small[y + 1][x + 1][c]) / 16;
				}
			}
		}
		for (int y = 1; y <= BH; y++) { memcpy(small[y][1], soft[y][1], sizeof(float) * 3 * BW); }
	}
	for (int y = 0; y < SEEN_H; y++) {
		float fy = (float)y * (BH - 1) / (SEEN_H - 1); int iy = MIN(BH - 2, (int)fy); fy -= (float)iy;
		float row[BW + 1][3];
		for (int x = 0; x < BW; x++) {
			for (int c = 0; c < 3; c++) { row[x][c] = (small[iy + 1][x + 1][c] * (1 - fy) + small[iy + 2][x + 1][c] * fy) * 0.62f; }
		}
		uint32_t *d = rc_back_px + (size_t)y * SEEN_W;
		int ix = 0; const float step = (float)(BW - 1) / (SEEN_W - 1); float fx = 0;
		for (int x = 0; x < SEEN_W; x++, fx += step) {
			while (fx >= 1 && ix < BW - 2) { fx -= 1; ix++; }
			float t = MIN(1.0f, fx), u = 1 - t;
			d[x] = 0xff000000u | (uint32_t)(row[ix][2] * u + row[ix + 1][2] * t) << 16 | (uint32_t)(row[ix][1] * u + row[ix + 1][1] * t) << 8 |
			    (uint32_t)(row[ix][0] * u + row[ix + 1][0] * t);
		}
	}
}

static inline uint32_t
rc_mix(uint32_t under, uint32_t over, uint32_t a)        /* a: 0..256, of over */
{
	uint32_t rb = ((under & 0xff00ff) * (256 - a) + (over & 0xff00ff) * a) >> 8 & 0xff00ff;
	uint32_t g = ((under >> 8 & 0xff) * (256 - a) + (over >> 8 & 0xff) * a) & 0xff00;
	return 0xff000000u | rb | g;
}

static void
rc_blend_over(int x0, int y0, int x1, int y1)
{
	for (int y = y0; y < y1; y++) {
		const uint32_t *o = rc_over_px + (size_t)y * SEEN_W; uint32_t *d = seen_px + (size_t)y * SEEN_W;
		for (int x = x0; x < x1; x++) {
			uint32_t v = o[x], a = v >> 24;
			if (a == 0) { continue; }
			if (a == 255) { d[x] = v; continue; }
			uint32_t k = 256 - a, rb = ((d[x] & 0xff00ff) * k >> 8 & 0xff00ff) + (v & 0xff00ff), g = ((d[x] >> 8 & 0xff) * k & 0xff00) + (v & 0xff00);
			d[x] = 0xff000000u | (rb & 0xff00ff) | (g & 0xff00);
		}
	}
}

static void
rc_draw_live(void)
{
	static uint32_t still[RC_PHOTO_W * RC_PHOTO_H];
	uint32_t seq = rc->frame_seq, n = seq & 1; int w = (int)rc->frame_w[n], h = (int)rc->frame_h[n];
	bool have = seq != rc_seen_frame || rc_back_age > 0;

	atomic_thread_fence(memory_order_acquire);
	if (seq == 0 || w < 16 || h < 16 || w > RC_PHOTO_W || h > RC_PHOTO_H) { have = false; w = RC_PHOTO_W; h = RC_PHOTO_H; }
	(void)rc_draw_over();
	if (have) {
		memcpy(still, rc->frame[n], (size_t)w * (size_t)h * 4);         /* (the next picture but one is written here) */
		if (rc_back_age == 0 || ++rc_back_age > 5) { rc_make_back(still, w, h); rc_back_age = 1; }
		memcpy(seen_px, rc_back_px, (size_t)SEEN_W * SEEN_H * 4);
	} else {
		for (size_t i = 0; i < (size_t)SEEN_W * SEEN_H; i++) { seen_px[i] = 0xff000000u; }
	}
	rc_seen_frame = seq;
	if (have) {
		int x0 = RC_CARD_CX - w / 2, y0 = (SEEN_H - h) / 2;
		bool flash = rc_flash_ms != 0 && now_ms() - rc_flash_ms < 130;
		for (int y = 0; y < h; y++) {
			uint32_t *d = seen_px + (size_t)(y0 + y) * SEEN_W + x0; const uint32_t *s = still + (size_t)y * (size_t)w;
			if (flash) { for (int x = 0; x < w; x++) { d[x] = rc_mix(s[x], 0xff000000u, 190); } continue; }
			double cy = y < RC_RADIUS ? RC_RADIUS - y - 0.5 : y >= h - RC_RADIUS ? y - (h - RC_RADIUS) + 0.5 : 0;
			if (cy <= 0) { memcpy(d, s, (size_t)w * 4); continue; }
			memcpy(d + RC_RADIUS, s + RC_RADIUS, (size_t)(w - 2 * RC_RADIUS) * 4);
			for (int x = 0; x < RC_RADIUS; x++) {           /* the round corners, both sides alike */
				double out = hypot(RC_RADIUS - x - 0.5, cy) - RC_RADIUS + 0.5;
				uint32_t a = out <= 0 ? 256 : out >= 1 ? 0 : (uint32_t)((1 - out) * 256);
				d[x] = rc_mix(d[x], s[x], a); d[w - 1 - x] = rc_mix(d[w - 1 - x], s[w - 1 - x], a);
			}
		}
	}
	if (rc_countdown() > 0) { rc_blend_over(343, 150, 790, 430); }
	rc_blend_over(343, 30, 800, 100);
	rc_blend_over(343, 505, 818, 575);
	rc_blend_over(818, 40, SEEN_W, 575);
}

static void
rc_draw_shots(CGContextRef ctx)
{
	UIGraphicsPushContext(ctx);
	[UIColor.blackColor setFill]; UIRectFill(CGRectMake(0, 0, SEEN_W, SEEN_H));
	RCShot *shot = rc_shot_at >= 0 && rc_shot_at < (int)rc_shots.count ? rc_shots[(NSUInteger)rc_shot_at] : nil;
	if (shot.image != nil) {
		CGSize z = shot.image.size; CGFloat s = MIN(540 / z.width, SEEN_H / z.height);
		CGRect r = CGRectMake(630 - z.width * s / 2, (SEEN_H - z.height * s) / 2, z.width * s, z.height * s);
		[shot.image drawInRect:r];
		if (shot.video) {
			rc_disc(ctx, 630, 298, 46, [UIColor colorWithWhite:0 alpha:0.45]);
			draw_play_icon(630, 298, 40, UIColor.whiteColor);
		}
		if (rc_shots.count > 1) {
			centred([NSString stringWithFormat:@"%d / %d", rc_shot_at + 1, (int)rc_shots.count], [UIFont monospacedDigitSystemFontOfSize:25 weight:UIFontWeightMedium],
			    [UIColor colorWithWhite:0.8 alpha:1], 630, 556);
		}
	} else {
		UIColor *grey = [UIColor colorWithWhite:0.45 alpha:1];
		[grey setStroke];
		UIBezierPath *b = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(592, 178, 76, 64) cornerRadius:13]; b.lineWidth = 6; [b stroke];
		rc_line(ctx, grey, 6, (CGPoint[]){ { 596, 232 }, { 620, 208 }, { 636, 224 }, { 648, 212 }, { 664, 228 } }, 5);
		rc_disc(ctx, 646, 196, 6, grey);
		NSMutableParagraphStyle *ps = [NSMutableParagraphStyle new]; ps.alignment = NSTextAlignmentCenter; ps.lineSpacing = 5;
		[L(@"Didn't take photos or videos. View items in Gallery on the front display.", @"未拍摄照片或视频，可在正面屏幕的相册中查看。") drawInRect:CGRectMake(410, 278, 440, 200)
		    withAttributes:@{ NSFontAttributeName: [UIFont systemFontOfSize:28], NSForegroundColorAttributeName: grey, NSParagraphStyleAttributeName: ps }];
	}
	rc_disc(ctx, 380, 90, 34, [UIColor colorWithWhite:0 alpha:0.45]);
	rc_line(ctx, UIColor.whiteColor, 4.5, (CGPoint[]){ { 396, 90 }, { 364, 90 }, { 378, 76 } }, 3);
	rc_line(ctx, UIColor.whiteColor, 4.5, (CGPoint[]){ { 364, 90 }, { 378, 104 } }, 2);
	UIGraphicsPopContext();
}

static void
rc_show(void)
{
	@autoreleasepool {
		if (rc_screen == RC_IDLE) { rc_draw_idle(seen_ctx, true); }
		else if (rc_screen == RC_LIVE) { rc_draw_live(); }
		else if (rc_screen == RC_SHOTS) { rc_draw_shots(seen_ctx); }
		else { return; }
		rotate_into(seen_px, panel_px);
		flush_panel(panel_px);
	}
}

/* ---- what was taken ---- */

/* the last picture shown, the right way round again: it stands in until the file is there, and for a video */
static UIImage *
rc_still(void)
{
	uint32_t n = rc->frame_seq & 1; int w = (int)rc->frame_w[n], h = (int)rc->frame_h[n];
	if (rc->frame_seq == 0 || w < 16 || h < 16 || w > RC_PHOTO_W || h > RC_PHOTO_H) { return nil; }
	uint32_t *px = malloc((size_t)w * (size_t)h * 4);
	if (px == NULL) { return nil; }
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) { px[y * w + x] = rc->frame[n][y * w + w - 1 - x]; }
	}
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef c = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)w * 4, rgb, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
	CGImageRef i = c ? CGBitmapContextCreateImage(c) : NULL;                /* (its own copy) */
	UIImage *image = i ? [UIImage imageWithCGImage:i] : nil;
	if (i) { CGImageRelease(i); }
	if (c) { CGContextRelease(c); }
	CGColorSpaceRelease(rgb); free(px);
	return image;
}

static UIImage *
rc_newest_file(time_t since, NSString **name)
{
	NSString *dcim = @"/var/mobile/Media/DCIM", *best = nil; time_t when = since - 1;
	NSFileManager *fm = NSFileManager.defaultManager;
	for (NSString *folder in [fm contentsOfDirectoryAtPath:dcim error:NULL]) {
		if (![folder hasSuffix:@"APPLE"]) { continue; }
		NSString *path = [dcim stringByAppendingPathComponent:folder];
		struct stat st;
		if (stat(path.fileSystemRepresentation, &st) != 0 || st.st_mtime < since) { continue; }         /* (nothing new in it) */
		for (NSString *f in [fm contentsOfDirectoryAtPath:path error:NULL]) {
			NSString *e = f.pathExtension.lowercaseString, *full = [path stringByAppendingPathComponent:f];
			if (![@[@"heic", @"jpg", @"jpeg"] containsObject:e] || stat(full.fileSystemRepresentation, &st) != 0 || st.st_size < 4096 || st.st_mtime <= when) { continue; }
			best = full; when = st.st_mtime;
		}
	}
	if (best == nil) { return nil; }
	*name = best.lastPathComponent;
	CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:best], NULL);
	if (src == NULL) { return nil; }
	NSDictionary *how = @{ (id)kCGImageSourceCreateThumbnailFromImageAlways: @YES, (id)kCGImageSourceCreateThumbnailWithTransform: @YES,
		(id)kCGImageSourceThumbnailMaxPixelSize: @800 };
	CGImageRef i = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)how);
	CFRelease(src);
	if (i == NULL) { return nil; }
	UIImage *image = [UIImage imageWithCGImage:i];
	CGImageRelease(i);
	return image;
}

static void
rc_keep(bool video)
{
	RCShot *shot = [RCShot new];
	shot.image = rc_still(); shot.video = video;
	if (shot.image == nil) { return; }
	[rc_shots addObject:shot];
	if (rc_shots.count > 12) { [rc_shots removeObjectAtIndex:0]; }
	if (video) { return; }
	time_t since = time(NULL);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		for (int tries = 0; tries < 12; tries++) {
			usleep(700000);
			@autoreleasepool {
				NSString *name = nil; UIImage *image = rc_newest_file(since, &name);
				if (name == nil) { continue; }
				if (tries < 11 && image == nil) { continue; }           /* (perhaps still being written) */
				dispatch_async(dispatch_get_main_queue(), ^{
					say("rear camera: %s %s", name.UTF8String, image ? "shown from its file" : "can't be opened here: the viewfinder's picture stays");
					if (image != nil) { shot.image = image; if (rc_screen == RC_SHOTS) { rc_show(); } }
				});
				return;
			}
		}
		dispatch_async(dispatch_get_main_queue(), ^{ say("rear camera: no new photo in DCIM after 8 s"); });
	});
}

/* ---- the state, the beat, the fingers ---- */

static void
rc_shutter(void)
{
	bool video = rc->mode == RC_MODE_VIDEO;
	rc_countdown_end = 0;
	rc_send(RC_SHUTTER, 0);
	if (!video) { rc_flash_ms = now_ms(); rc_keep(false); }
}

static void
rc_beat_at(double hz)
{
	static double was;
	if (hz == was) { return; }
	was = hz;
	uint64_t every = hz > 0 ? (uint64_t)(NSEC_PER_SEC / hz) : DISPATCH_TIME_FOREVER;
	dispatch_source_set_timer(rc_beat, hz > 0 ? dispatch_time(DISPATCH_TIME_NOW, (int64_t)every) : DISPATCH_TIME_FOREVER, every, 4 * NSEC_PER_MSEC);
}

static void
rc_go(RCScreen to)
{
	if (rc_screen == to) { return; }
	say("rear camera: %s", to == RC_OFF ? "off" : to == RC_IDLE ? "waiting for a swipe" : to == RC_LIVE ? "viewfinder" : "gallery");
	rc_screen = to; rc_entered_ms = now_ms(); rc_over_key = nil;
	if (to == RC_LIVE) { rc_back_age = 0; }
	if (to == RC_OFF || to == RC_IDLE) { rc_countdown_end = 0; }
	rc_beat_at(to == RC_IDLE ? 30 : to == RC_LIVE ? 5 : 0);
	rc_show();
}

/* on a change of Camera's, and with reard's own tick. True: the rear screen is the camera's now */
static bool
rc_update(void)
{
	if (rc == NULL) { return false; }
	static bool allowed_said;
	if (g_opt.camera != (rc->allowed != 0)) { rc->allowed = g_opt.camera; }
	if (g_opt.camera != allowed_said) { allowed_said = g_opt.camera; say("rear camera: turned %s in Settings", allowed_said ? "on" : "off"); }
	bool there = rc_app_there() && g_user_power;
	if (!there) {
		if (rc_screen != RC_OFF) { [rc_shots removeAllObjects]; rc_capturing = false; rc_go(RC_OFF); }
		return false;
	}
	if (rc_screen == RC_OFF) { g_panning = false; g_snap_gen++; g_snapping = false; [rc_shots removeAllObjects]; rc_seen_frame = rc->frame_seq; }
	bool capturing = rc->capturing != 0;
	if (capturing != rc_capturing) {
		rc_capturing = capturing;
		if (capturing) { rc_capture_t0 = now_ms(); } else if (rc->rear_on) { rc_keep(true); }
	}
	if (!rc->rear_on) { rc_go(RC_IDLE); } else if (rc_screen != RC_SHOTS) { rc_go(RC_LIVE); }

	static uint64_t bright_ms;
	uint64_t ms = now_ms();
	if (!rc_was_on || ms - bright_ms >= 300) {
		int level = compute_target_brightness(true, [NSDate date], false, !rc_was_on);
		bright_ms = ms;
		update_brightness_smooth(rc->rear_on ? MAX(level, 0x500) : level, !rc_was_on);
	}
	static uint64_t kept_ms;
	if (ms - kept_ms > 2000) { kept_ms = ms; note_activity("camera"); }
	hw_set_power(true);
	rc_was_on = true;
	return true;
}

static void
rc_start(void)
{
	static int app, frame;
	rc_make();
	if (rc == NULL) { return; }
	rc_over_px = calloc((size_t)SEEN_W * SEEN_H, 4); rc_back_px = calloc((size_t)SEEN_W * SEEN_H, 4);
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	rc_over_ctx = CGBitmapContextCreate(rc_over_px, SEEN_W, SEEN_H, 8, SEEN_W * 4, rgb, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
	CGColorSpaceRelease(rgb);
	CGContextTranslateCTM(rc_over_ctx, 0, SEEN_H); CGContextScaleCTM(rc_over_ctx, 1, -1);
	rc_beat = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(rc_beat, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
	dispatch_source_set_event_handler(rc_beat, ^{
		@autoreleasepool {
			if (rc_screen == RC_IDLE) {                             /* only the running text */
				rc_draw_idle(seen_ctx, false);
				rotate_cols_into(seen_px, panel_px, 440, 812); flush_panel_cols(panel_px, 440, 812);
			} else if (rc_screen == RC_LIVE) {
				if (rc_countdown_end != 0 && now_ms() >= rc_countdown_end) { rc_shutter(); }
				if (now_ms() - rc_shot_ms > 180) { rc_show(); }          /* no pictures come: the controls all the same */
			}
		}
	});
	dispatch_resume(rc_beat);
	notify_register_dispatch(RC_NOTE_APP, &app, dispatch_get_main_queue(), ^(__unused int t) { if (refresh) { refresh(); } });
	notify_register_dispatch(RC_NOTE_FRAME, &frame, dispatch_get_main_queue(), ^(__unused int t) {
		static uint64_t since, spent; static uint32_t shown;
		if (rc_screen != RC_LIVE || rc->frame_seq == rc_seen_frame) { return; }
		uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), ms = now_ms();
		if (rc_countdown_end != 0 && ms >= rc_countdown_end) { rc_shutter(); }
		rc_show(); rc_shot_ms = ms;
		spent += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
		if (since == 0 || ms - since > 20000) { since = ms; shown = 0; spent = 0; }
		if (++shown == 150) { say("rear camera: 150 pictures in %.1f s, %.1f ms each to draw", (double)(ms - since) / 1000, (double)spent / 150e6); }
	});
	say("rear camera: ready");
}

static void
rc_step_mode(int by)
{
	NSArray<NSNumber *> *modes = rc_modes(); NSUInteger at = [modes indexOfObject:@(rc->mode)];
	if (at == NSNotFound || rc_capturing || (by < 0 && at == 0) || (by > 0 && at + 1 >= modes.count)) { return; }
	rc_send(RC_SET_MODE, modes[(NSUInteger)((int)at + by)].intValue);
}

static void
rc_tap(double x, double y)
{
	if (rc_screen == RC_SHOTS) {
		if (hypot(x - 380, y - 90) < 70) { rc_go(RC_LIVE); }
		return;
	}
	if (rc_screen != RC_LIVE) { return; }
	if (rc_countdown_end != 0) { rc_countdown_end = 0; rc_show(); return; }          /* any touch stops the countdown */
	if (x >= 812) {
		if (y >= 425) {
			if (rc_timer_secs > 0 && !rc_capturing) { rc_countdown_end = now_ms() + (uint64_t)rc_timer_secs * 1000; rc_show(); } else { rc_shutter(); }
		} else if (y >= 298) {
			if (!rc_capturing) { rc_timer_secs = rc_timer_secs == 0 ? 3 : rc_timer_secs == 3 ? 10 : 0; rc_show(); }
		} else if (y >= 163) {
			uint32_t z = rc->zoom10;                                /* 1x, 2x, 0.5x, 1x */
			rc_send(RC_SET_ZOOM, z >= 10 && z < 20 ? 20 : z >= 20 ? 5 : 10);
		} else if (!rc_capturing) {
			rc_shot_at = (int)rc_shots.count - 1; rc_go(RC_SHOTS);
		}
	} else if (y >= 500) {
		if (x < RC_CARD_CX - 48) { rc_step_mode(-1); } else if (x > RC_CARD_CX + 48) { rc_step_mode(1); }
	} else if (y < 115 && fabs(x - RC_CARD_CX) < 75 && !rc_capturing) {
		rc_send(RC_LEAVE, 0);
	}
}

/* three fingers down the screen: a screenshot, as on the other pages */
static bool
rc_three_fingers(struct rear_touch t, double y)
{
	static bool on[4], fired; static double from[4], at[4];
	if (t.finger < 4) {
		if (t.type == 1) { on[t.finger] = true; from[t.finger] = at[t.finger] = y; }
		else if (t.type == 2) { at[t.finger] = y; }
		else if (t.type == 3) { on[t.finger] = false; }
	}
	int n = 0; double moved = 0;
	for (int i = 0; i < 4; i++) { if (on[i]) { n++; moved += at[i] - from[i]; } }
	if (n == 0) { bool was = fired; fired = false; return was; }
	if (fired || !g_opt.shot || n < 3 || moved / n < 95) { return fired; }
	fired = true;
	CGImageRef image = CGBitmapContextCreateImage(seen_ctx);
	if (image != NULL) {
		say("rear camera: screenshot");
		save_rear_image(image);
		memset(panel_px, 0xff, PANEL_BYTES); flush_panel(panel_px);
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 110 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ rc_show(); });
	}
	return true;
}

/* true: the finger was the camera's */
static bool
rc_touch(struct rear_touch t)
{
	static bool on; static uint32_t finger; static double x0, y0, x1, y1;
	if (rc_screen == RC_OFF) { on = false; return false; }
	double x = t.x * (double)SEEN_W / 65535.0, y = t.y * (double)SEEN_H / 65535.0;
	if (rc_three_fingers(t, y)) { on = false; return true; }
	if (t.type == 1) { if (!on || t.finger == finger) { on = true; finger = t.finger; x0 = x1 = x; y0 = y1 = y; } return true; }
	if (!on || t.finger != finger) { return true; }
	x1 = x; y1 = y;
	if (t.type != 3) { return true; }
	on = false;
	double dx = x1 - x0, dy = y1 - y0;
	if (fabs(dx) >= 80 && fabs(dx) > fabs(dy) * 1.2) {
		if (rc_screen == RC_IDLE) { if (dx > 0) { rc_send(RC_ENTER, 0); } }
		else if (rc_screen == RC_LIVE) { rc_step_mode(dx < 0 ? 1 : -1); }
		else {
			int to = rc_shot_at + (dx < 0 ? 1 : -1);
			if (to >= 0 && to < (int)rc_shots.count) { rc_shot_at = to; rc_show(); }
		}
	} else if (fabs(dx) < 30 && fabs(dy) < 30 && x0 > CAMERA_W) {
		rc_tap(x0, y0);
	}
	return true;
}
