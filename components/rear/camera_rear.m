/*
 * The rear display camera, Camera.app's part (libhakios-camapp.dylib): says on rear/rear_camera_shared.h what the app is doing,
 * carries out what is touched on the rear screen (reard_camera.h), and covers the front screen meanwhile, as HyperOS does.
 * Nothing happens until it is turned on in Settings > Xiaomi > Camera.
 */
#import <UIKit/UIKit.h>
#include <fcntl.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/mman.h>
#include <unistd.h>
#include "rear_camera_shared.h"

#define LOGO    @"/hakios/share/port-icon/rear-camera-logo.png"       /* optional: the two lines as a picture, 817 x 170 */

static struct rc_shared *shared;
static __weak UIViewController *finder;
static UIWindow *cover;
static uint32_t carried_out;
static void publish(void);
static void rear_camera_leave(const char *why);

static void
say(NSString *format, ...)
{
	va_list ap;
	va_start(ap, format);
	NSString *line = [[NSString alloc] initWithFormat:format arguments:ap];
	va_end(ap);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		dprintf(fd, "hakios: rear camera: Camera: %s\n", line.UTF8String);
		close(fd);
	}
}

static BOOL
chinese(void)
{
	return [NSLocale.preferredLanguages.firstObject hasPrefix:@"zh"];
}

static BOOL
attach(void)
{
	if (shared != NULL) {
		return YES;
	}
	int fd = shm_open(RC_NAME, O_RDWR);
	if (fd < 0) {
		return NO;
	}
	void *at = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (at == MAP_FAILED) {
		return NO;
	}
	if (((struct rc_shared *)at)->magic != RC_MAGIC) {
		munmap(at, sizeof(*shared));
		return NO;
	}
	shared = at;
	carried_out = shared->command_seq;
	return YES;
}

/* ---- Apple's view controller, by name; each call only if it is there with these types ---- */

static BOOL
has(id object, NSString *name, const char *types)
{
	SEL sel = NSSelectorFromString(name);
	Method m = object ? class_getInstanceMethod(object_getClass(object), sel) : NULL;
	if (m == NULL) {
		return NO;
	}
	char kind[8];
	const char *want = types;
	method_getReturnType(m, kind, sizeof(kind));
	if (kind[0] != *want++ || method_getNumberOfArguments(m) != 2 + strlen(want)) {
		return NO;
	}
	for (unsigned i = 0; want[i]; i++) {
		method_getArgumentType(m, i + 2, kind, sizeof(kind));
		if (kind[0] != want[i]) {
			return NO;
		}
	}
	return YES;
}

static id
object_of(id from, NSString *name)
{
	return has(from, name, "@") ? ((id (*)(id, SEL))objc_msgSend)(from, NSSelectorFromString(name)) : nil;
}

static long
number_of(id from, NSString *name, long otherwise)
{
	return has(from, name, "q") ? ((long (*)(id, SEL))objc_msgSend)(from, NSSelectorFromString(name)) : otherwise;
}

static BOOL
yes(id from, NSString *name)
{
	return has(from, name, "B") && ((BOOL (*)(id, SEL))objc_msgSend)(from, NSSelectorFromString(name));
}

static double
double_of(id from, NSString *name, double otherwise)
{
	return has(from, name, "d") ? ((double (*)(id, SEL))objc_msgSend)(from, NSSelectorFromString(name)) : otherwise;
}

static id
lens(void)
{
	return object_of(object_of(object_of(finder, @"_captureController"), @"_captureEngine"), @"currentCameraDevice");
}

/* what the zoom button would say is videoZoomFactor times this */
static double
label_scale(id device)
{
	double scale = double_of(device, @"displayVideoZoomFactorMultiplier", 1);
	return scale > 0 ? scale : 1;
}

/* ---- the front screen's cover ---- */

@interface RCCover : UIViewController
@end

@implementation RCCover
- (BOOL)prefersStatusBarHidden { return YES; }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskPortrait; }

- (void)viewDidLoad
{
	[super viewDidLoad];
	CGSize size = UIScreen.mainScreen.bounds.size;
	CGFloat k = MIN(size.width, size.height) / 1185;                /* (measured on a picture this wide, 2576 high) */
	CGFloat down = MAX(size.width, size.height) / 2576;
	self.view.backgroundColor = UIColor.blackColor;

	UIImage *logo = [UIImage imageWithContentsOfFile:LOGO];
	if (logo != nil) {
		UIImageView *v = [[UIImageView alloc] initWithImage:logo];
		v.frame = CGRectMake(186 * k, 1020 * down, 817 * k, 170 * k);
		[self.view addSubview:v];
	} else {
		UILabel *name = [UILabel new];
		name.text = @"Xiaomi 17 Pro Max";
		name.textColor = UIColor.whiteColor;
		name.font = [UIFont systemFontOfSize:56 * k weight:UIFontWeightSemibold];
		[name sizeToFit];
		name.frame = CGRectMake(186 * k, 1015 * down, name.bounds.size.width, name.bounds.size.height);
		[self.view addSubview:name];
	}

	CGFloat y = 2258 * down;
	CAShapeLayer *arrows = [CAShapeLayer layer];
	UIBezierPath *p = [UIBezierPath bezierPath];
	for (int i = 0; i < 2; i++) {
		CGFloat x = (61 + 18 * i) * k;
		[p moveToPoint:CGPointMake(x, y - 21 * k)];
		[p addLineToPoint:CGPointMake(x + 14 * k, y)];
		[p addLineToPoint:CGPointMake(x, y + 21 * k)];
	}
	arrows.path = p.CGPath;
	arrows.fillColor = nil;
	arrows.strokeColor = [UIColor colorWithWhite:0.5 alpha:1].CGColor;
	arrows.lineWidth = 5 * k;
	arrows.lineCap = kCALineCapRound;
	arrows.lineJoin = kCALineJoinRound;
	[self.view.layer addSublayer:arrows];

	/* the text passes through a window with soft ends */
	UIView *window = [[UIView alloc] initWithFrame:CGRectMake(350 * k, y - 45 * k, 624 * k, 90 * k)];
	CAGradientLayer *ends = [CAGradientLayer layer];
	ends.frame = window.bounds;
	ends.startPoint = CGPointMake(0, 0.5);
	ends.endPoint = CGPointMake(1, 0.5);
	ends.colors = @[(id)UIColor.clearColor.CGColor, (id)UIColor.blackColor.CGColor, (id)UIColor.blackColor.CGColor, (id)UIColor.clearColor.CGColor];
	ends.locations = @[@0, @0.07, @0.93, @1];
	window.layer.mask = ends;
	UILabel *text = [UILabel new];
	text.text = chinese() ? @"向右滑动切换至正面屏幕相机" : @"Slide right to switch to front display camera";
	text.textColor = [UIColor colorWithWhite:0.8 alpha:1];
	text.font = [UIFont systemFontOfSize:47 * k];
	[text sizeToFit];
	CGFloat wide = text.bounds.size.width, gap = 160 * k;
	text.frame = CGRectMake(10 * k, 0, wide, window.bounds.size.height);
	[window addSubview:text];
	[self.view addSubview:window];
	if (wide > window.bounds.size.width) {
		UILabel *again = [UILabel new];
		again.text = text.text;
		again.textColor = text.textColor;
		again.font = text.font;
		again.frame = CGRectOffset(text.frame, wide + gap, 0);
		[window addSubview:again];
		for (UILabel *l in @[text, again]) {
			CABasicAnimation *a = [CABasicAnimation animationWithKeyPath:@"transform.translation.x"];
			a.fromValue = @0;
			a.toValue = @(-(wide + gap));
			a.duration = (wide + gap) / (130 * k);
			a.repeatCount = HUGE_VALF;
			a.removedOnCompletion = NO;
			[l.layer addAnimation:a forKey:@"pass"];
		}
	}
	UISwipeGestureRecognizer *swipe = [[UISwipeGestureRecognizer alloc] initWithTarget:self action:@selector(back)];
	swipe.direction = UISwipeGestureRecognizerDirectionRight;
	[self.view addGestureRecognizer:swipe];
}

- (void)back
{
	rear_camera_leave("the front screen");
}
@end

/* ---- entering and leaving ---- */

static BOOL
usable(void)
{
	UIViewController *f = finder;
	return shared != NULL && shared->allowed && f != nil && f.viewIfLoaded.window != nil &&
	    UIApplication.sharedApplication.applicationState == UIApplicationStateActive && !yes(f, @"_isShowingCameraRoll");
}

static void
rear_camera_leave(const char *why)
{
	if (shared == NULL || !shared->rear_on) {
		return;
	}
	shared->rear_on = 0;
	UIApplication.sharedApplication.idleTimerDisabled = NO;
	UIWindow *w = cover;
	cover = nil;
	[UIView animateWithDuration:0.25 animations:^{ w.alpha = 0; } completion:^(__unused BOOL done) { w.hidden = YES; }];
	say(@"back to the front screen (%s)", why);
	publish();
}

static void
change_mode(long mode, long device)
{
	if (has(finder, @"handleUserChangedToMode:device:", "vqq")) {
		((void (*)(id, SEL, long, long))objc_msgSend)(finder, NSSelectorFromString(@"handleUserChangedToMode:device:"), mode, device);
	} else if (has(finder, @"changeToMode:device:animated:", "vqqB")) {
		((void (*)(id, SEL, long, long, BOOL))objc_msgSend)(finder, NSSelectorFromString(@"changeToMode:device:animated:"), mode, device, YES);
	} else {
		say(@"no way to change the mode here");
	}
}

static void
enter(void)
{
	if (!usable() || shared->rear_on) {
		return;
	}
	long mode = number_of(finder, @"_currentMode", 0), wanted = mode;
	if (mode != RC_MODE_PHOTO && mode != RC_MODE_VIDEO && mode != RC_MODE_PORTRAIT) {
		wanted = RC_MODE_PHOTO;
	}
	long position = number_of(finder, @"_currentDevicePosition", 0);
	if (position != 0 || wanted != mode) {          /* the lenses beside the rear screen */
		change_mode(wanted, position != 0 ? 0 : number_of(finder, @"_currentDevice", 0));
	}
	cover = [[UIWindow alloc] initWithWindowScene:finder.view.window.windowScene];
	cover.windowLevel = UIWindowLevelStatusBar + 100;
	cover.rootViewController = [RCCover new];
	cover.alpha = 0;
	cover.hidden = NO;
	[UIView animateWithDuration:0.25 animations:^{ cover.alpha = 1; }];
	UIApplication.sharedApplication.idleTimerDisabled = YES;
	shared->rear_on = 1;
	say(@"the rear screen is the viewfinder (mode %ld, was on camera %ld)", wanted, position);
	publish();
}

static void
carry_out(struct rc_command c)
{
	if (c.what == RC_ENTER) {
		enter();
		return;
	}
	if (c.what == RC_LEAVE) {
		rear_camera_leave("the rear screen");
		return;
	}
	if (!usable() || !shared->rear_on) {
		return;
	}
	if (c.what == RC_SHUTTER) {
		if (has(finder, @"_handleShutterButtonActionWithEventTriggerDescription:", "v@")) {
			((void (*)(id, SEL, id))objc_msgSend)(finder, NSSelectorFromString(@"_handleShutterButtonActionWithEventTriggerDescription:"),
			    @"rear display");
		} else {
			say(@"no shutter here");
		}
	} else if (c.what == RC_SET_MODE) {
		if (!shared->capturing) {
			change_mode(c.value, number_of(finder, @"_currentDevice", 0));
		}
	} else if (c.what == RC_SET_ZOOM) {
		double zoom = c.value / 10.0 / label_scale(lens());
		if (has(finder, @"_changeToZoomFactor:rampDuration:zoomRampTuning:shouldAnimate:", "vddqB")) {
			((void (*)(id, SEL, double, double, long, BOOL))objc_msgSend)(finder,
			    NSSelectorFromString(@"_changeToZoomFactor:rampDuration:zoomRampTuning:shouldAnimate:"), zoom, 0.25, 0, YES);
		} else if (has(finder, @"_remoteShutterSetZoomFactor:", "vd")) {
			((void (*)(id, SEL, double))objc_msgSend)(finder, NSSelectorFromString(@"_remoteShutterSetZoomFactor:"), zoom);
		} else {
			say(@"no zoom here");
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ publish(); });
}

static void
commands(void)
{
	if (!attach()) {
		return;
	}
	uint32_t upto = shared->command_seq;
	if (upto - carried_out > 8) {
		carried_out = upto - 8;
	}
	while (carried_out != upto) {
		struct rc_command c = shared->commands[carried_out++ % 8];
		carry_out(c);
	}
}

/* what the app is doing, for the rear screen; four times a second while Camera is open and this is turned on */
static void
publish(void)
{
	static uint32_t told[6];
	if (!attach()) {
		return;
	}
	if (!usable()) {
		if (shared->rear_on) {
			rear_camera_leave("Camera is not in front");
			return;
		}
	}
	uint32_t now[6] = { usable() ? (uint32_t)getpid() : 0, shared->rear_on, 0, 0, 0, 10 };
	if (now[0] != 0) {
		id device = lens();
		now[1] = shared->rear_on;
		now[2] = (uint32_t)number_of(finder, @"_currentMode", 0);
		for (NSNumber *m in object_of(finder, @"availableCaptureModes")) {
			if ([m isKindOfClass:NSNumber.class] && m.integerValue >= 0 && m.integerValue < 32) {
				now[3] |= 1u << m.integerValue;
			}
		}
		now[4] = yes(object_of(finder, @"_captureController"), @"isCapturingVideo");
		now[5] = (uint32_t)lround(double_of(device, @"videoZoomFactor", 1) * label_scale(device) * 10);
		shared->mode = now[2];
		shared->modes = now[3];
		shared->capturing = now[4];
		shared->zoom10 = now[5];
	}
	shared->app_pid = now[0];
	if (memcmp(now, told, sizeof(now)) != 0) {
		memcpy(told, now, sizeof(now));
		notify_post(RC_NOTE_APP);
	}
}

static void (*original_appear)(id, SEL, BOOL);

static void
did_appear(id self, SEL sel, BOOL animated)
{
	original_appear(self, sel, animated);
	if (finder != self) {
		finder = self;
		say(@"viewfinder: shutter %d, mode %d, zoom %d", has(self, @"_handleShutterButtonActionWithEventTriggerDescription:", "v@"),
		    has(self, @"handleUserChangedToMode:device:", "vqq"), has(self, @"_changeToZoomFactor:rampDuration:zoomRampTuning:shouldAnimate:", "vddqB"));
	}
	publish();
}

__attribute__((constructor)) static void
rear_camera_init(void)
{
	const char *name = getprogname();
	if (name == NULL || strcmp(name, "Camera") != 0 || access("/dev/hakios-rear", F_OK) != 0) {
		return;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		Class cls = objc_getClass("CAMViewfinderViewController");
		Method m = cls ? class_getInstanceMethod(cls, @selector(viewDidAppear:)) : NULL;
		if (m == NULL) {
			say(@"no viewfinder here");
			return;
		}
		original_appear = (void (*)(id, SEL, BOOL))method_setImplementation(m, (IMP)did_appear);
		static int token;
		notify_register_dispatch(RC_NOTE_COMMAND, &token, dispatch_get_main_queue(), ^(__unused int t) { commands(); });
		NSNotificationCenter *c = NSNotificationCenter.defaultCenter;
		for (NSNotificationName n in @[UIApplicationWillResignActiveNotification, UIApplicationDidEnterBackgroundNotification]) {
			[c addObserverForName:n object:nil queue:NSOperationQueue.mainQueue usingBlock:^(__unused NSNotification *note) {
				rear_camera_leave("Camera is left");
				if (attach() && shared->app_pid != 0) {
					shared->app_pid = 0;
					notify_post(RC_NOTE_APP);
				}
			}];
		}
		NSTimer *t = [NSTimer timerWithTimeInterval:0.25 repeats:YES block:^(__unused NSTimer *timer) {
			if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive) {
				publish();
			}
		}];
		t.tolerance = 0.05;
		[NSRunLoop.mainRunLoop addTimer:t forMode:NSRunLoopCommonModes];
	});
}
