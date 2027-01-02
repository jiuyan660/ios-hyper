/*
 * The Dynamic Island's look in SpringBoard, built into the system (2026-11-24): libhakios-island.dylib, put into SpringBoard by
 * the kernel (etc/inject.conf). It is Enable Dynamic Island 3.1 (com.ioshyper.island, ~/port/tweaks27/EnableDynamicIsland) with
 * the same behaviour, its Logos hooks made with the ObjC runtime -- the user called its scale and position good, so it left
 * the tweak list (tweaks-built-in: an installed com.ioshyper.island is removed at boot).
 *
 * The island itself is iOS's own: the loader's identity (island=2868: iPhone 18 Pro Max, artwork subtype 2868, no home
 * button) makes every process lay one out. What is here is how it looks on this port's GPU path:
 *  - the island's window kept above the lock screen (level >= 1055; Apple's 1010 is under SBCoverSheetWindow's 1050)
 *  - its HDR "gain map" layers (drawn square here) transparent; the container's own background black, a continuous corner
 *    radius, unclipped (a rounded clip makes metal2vulkan drop the container)
 *  - the thin line view under it hidden
 *  - our own black idle pill in a window just under the island's, following Apple's idle island (its idle black is never
 *    drawn on iOS 27 here); it never takes a touch
 *  - the padlock: a phone with an island asks SpringBoardUIServices for the animation lock@2x-d73.ca or lock@3x-d73.ca, which
 *    the iPhone12,1's IPSW does not have (it has its own two, lock@2x-896h.ca and lock@2x-812h.ca): an iPhone 11's is named
 *    instead, the same drawing with the same states, fitted to the size asked for
 * Settings, as the tweak's: /var/mobile/Library/Preferences/com.ioshyper.island.plist (xPos, yPos, scale, red, green, blue,
 * alpha, lineDisabled, curtainHidden, pillWidth, pillHeight, pillY, pillHidden, shownInCaptures), read when SpringBoard
 * starts.
 *
 * Screenshots and screen recordings (2026-12-19): neither window is in them. Core Animation leaves a layer, with all that is
 * under it, out of the pictures its disableUpdateMask names; 0x12 is what Apple's own frameworks set on what must not be
 * captured (the calls of -setDisableUpdateMask: in 24A437's shared cache). What is behind the island is seen there instead.
 * shownInCaptures = true leaves both as they were.
 * Off with island=0 (no island identity). Lines on /dev/console: "hakios-island: ...".
 */
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <os/log.h>
#include <stdarg.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static os_log_t
get_island_log(void)
{
	static os_log_t log;
	if (log == NULL) {
		log = os_log_create("com.hakios.island", "island");
	}
	return log;
}

static void
say(const char *format, ...)
{
	char line[360];
	int n = snprintf(line, sizeof(line), "hakios-island: ");
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n < 0) return;
	if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
	os_log(get_island_log(), "%{public}s", line);
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* a method of `cls` itself replaced (added first when it is only inherited: the base class stays as it is) */
static BOOL
replace(Class cls, SEL sel, IMP mine, IMP *orig)
{
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;

	if (m == NULL) {
		return NO;
	}
	*orig = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	return YES;
}

/* ---- settings (as the tweak's) ----------------------------------------------------------------------------------- */

static CGFloat island_x = 0, island_y = -2.0, island_scale = 1.0; /* 2026-12-26: -2.0 pt (moved down 1.0 pt from -3.0) */
static CGFloat island_red = 0, island_green = 0, island_blue = 0, island_alpha = 1;
static BOOL island_line_hidden = YES, island_curtain_hidden = NO;
static CGFloat pill_width = 125.5, pill_height = 37.5, pill_y = 8.5; /* 2026-12-26: 8.5 pt (moved down 1.0 pt from 7.5) */
static BOOL pill_hidden = NO, pill_fixed = NO;
static BOOL island_in_captures = NO;
static BOOL siri_active = NO;
static CGFloat prominent_scale_cap = 2.00; /* ~251 pt width (compact yet keeps trailing charging bolt visible) */
static UIView *pill_view;
static UIWindow *pill_window;
static NSHashTable *busy_islands;

static void
update_pill_visibility(const char *why, CGSize size)
{
	static int told;
	if (pill_view == nil) {
		return;
	}
	BOOL any = siri_active;
	if (!any && busy_islands != nil) {
		for (UIView *v in busy_islands.allObjects) {
			if (v.window != nil && !v.hidden && (v.bounds.size.width > 130 || v.bounds.size.height > 39)) {
				any = YES;
			} else {
				[busy_islands removeObject:v];
			}
		}
	}
	if (pill_view.hidden != any) {
		pill_view.hidden = any;
		if (told < 20) {
			told++;
			say("pill %s (%s, %.1f x %.1f)", any ? "hidden" : "back", why, size.width, size.height);
		}
	}
}

static void
load_settings(void)
{
	NSDictionary *p = [[NSUserDefaults standardUserDefaults] persistentDomainForName:@"com.ioshyper.island"];

	if (p == nil) {
		return;
	}
	if (p[@"xPos"] != nil) island_x = [p[@"xPos"] floatValue];
	if (p[@"yPos"] != nil) island_y = [p[@"yPos"] floatValue];
	if (p[@"scale"] != nil && [p[@"scale"] floatValue] > 0) island_scale = [p[@"scale"] floatValue];
	if (p[@"red"] != nil) island_red = [p[@"red"] floatValue];
	if (p[@"green"] != nil) island_green = [p[@"green"] floatValue];
	if (p[@"blue"] != nil) island_blue = [p[@"blue"] floatValue];
	if (p[@"alpha"] != nil) island_alpha = [p[@"alpha"] floatValue];
	if (p[@"lineDisabled"] != nil) island_line_hidden = [p[@"lineDisabled"] boolValue];
	if (p[@"curtainHidden"] != nil) island_curtain_hidden = [p[@"curtainHidden"] boolValue];
	if (p[@"pillWidth"] != nil && [p[@"pillWidth"] floatValue] > 0) { pill_width = [p[@"pillWidth"] floatValue]; pill_fixed = YES; }
	if (p[@"pillHeight"] != nil && [p[@"pillHeight"] floatValue] > 0) { pill_height = [p[@"pillHeight"] floatValue]; pill_fixed = YES; }
	if (p[@"pillY"] != nil) { pill_y = [p[@"pillY"] floatValue]; pill_fixed = YES; }
	if (p[@"pillHidden"] != nil) pill_hidden = [p[@"pillHidden"] boolValue];
	if (p[@"shownInCaptures"] != nil) island_in_captures = [p[@"shownInCaptures"] boolValue];
	if (p[@"prominentScale"] != nil && [p[@"prominentScale"] floatValue] >= 1.2) {
		prominent_scale_cap = [p[@"prominentScale"] floatValue];
	}
	say("settings from com.ioshyper.island.plist");
}

static UIColor *
island_color(void)
{
	return [UIColor colorWithRed:island_red green:island_green blue:island_blue alpha:island_alpha];
}

static BOOL
in_island_window(UIView *view)
{
	Class window_class = objc_getClass("SBSystemApertureWindow");

	return view.window != nil && window_class != Nil && [view.window isKindOfClass:window_class];
}

/* ---- not in screenshots and recordings (above) --------------------------------------------------------------------- */

#define NOT_CAPTURED            0x12u

static void
leave_out_of_captures(UIWindow *window, const char *what)
{
	SEL get = sel_registerName("disableUpdateMask"), set = sel_registerName("setDisableUpdateMask:");
	CALayer *layer = window.layer;
	unsigned mask;

	if (island_in_captures || layer == nil || ![layer respondsToSelector:get] || ![layer respondsToSelector:set]) {
		return;
	}
	mask = ((unsigned (*)(id, SEL))objc_msgSend)(layer, get);
	if ((mask & NOT_CAPTURED) == NOT_CAPTURED) {
		return;
	}
	((void (*)(id, SEL, unsigned))objc_msgSend)(layer, set, mask | NOT_CAPTURED);
	say("%s: left out of captures (mask 0x%x, now 0x%x)", what, mask,
	    ((unsigned (*)(id, SEL))objc_msgSend)(layer, get));
}

/* ---- SBSystemApertureWindow: level and place ----------------------------------------------------------------------- */

static IMP orig_window_level, orig_window_layout;

static CGFloat
my_window_level(UIWindow *self, SEL cmd)
{
	CGFloat level = ((CGFloat (*)(id, SEL))orig_window_level)(self, cmd);

	return MAX(level, 1055);        /* above the lock screen (1050), far under alerts (2000) */
}

static void
scan_wide_aperture_views(UIView *v, UIWindow *win, int depth, int *diag_left)
{
	if (*diag_left <= 0 || v.hidden || v.alpha <= 0.01) {
		return;
	}
	CGRect sr = [v convertRect:v.bounds toCoordinateSpace:win.screen.coordinateSpace];
	if (sr.origin.y > -20 && sr.origin.y < 110 && sr.size.width > 190.0 && sr.size.height > 18.0 && sr.size.height < 120.0) {
		const char *cn = object_getClassName(v);
		if (strncmp(cn, "UIWindow", 8) != 0 && strcmp(cn, "SBSystemApertureWindow") != 0 &&
		    strstr(cn, "Root") == NULL && strstr(cn, "Passthrough") == NULL &&
		    strstr(cn, "PassThrough") == NULL && strstr(cn, "HitTest") == NULL) {
			(*diag_left)--;
			say("wide view: %s %.1f x %.1f (bounds %.1f x %.1f) at %.1f,%.1f",
			    cn, sr.size.width, sr.size.height, v.bounds.size.width, v.bounds.size.height, sr.origin.x, sr.origin.y);
		}
	}
	if (depth < 8 && *diag_left > 0) {
		for (UIView *sub in v.subviews) {
			scan_wide_aperture_views(sub, win, depth + 1, diag_left);
		}
	}
}

static void
my_window_layout(UIWindow *self, SEL cmd)
{
	self.transform = CGAffineTransformMakeScale(island_scale, island_scale);
	((void (*)(id, SEL))orig_window_layout)(self, cmd);
	leave_out_of_captures(self, "the island's window");
	static int win_wide_diag = 16;
	if (win_wide_diag > 0 && self.rootViewController.view != nil) {
		scan_wide_aperture_views(self.rootViewController.view, self, 0, &win_wide_diag);
	}
	/*
	 * (12-21) Under the LOWEST of SpringBoard's aperture windows: it has more than one, at different levels, and the pill
	 * once took its level from whichever laid itself out last -- then it lay over the island and hid what the island showed
	 * (owner's photo: the screen recording dot cut in half, "two islands, sometimes on top, sometimes behind").
	 */
	static CGFloat lowest;
	CGFloat level = self.windowLevel;

	if (lowest == 0 || level < lowest) {
		lowest = level;
	}
	if (pill_window != nil && pill_window.windowLevel != lowest - 1) {
		pill_window.windowLevel = lowest - 1;
		say("pill under the island's windows: level %.0f", lowest - 1);
	}
	CGRect frame = self.frame;

	frame.origin.y = island_y / island_scale;
	if (island_x > 0) {
		frame.origin.x = island_x / island_scale;
	}
	self.frame = frame;
}

/*
 * (upstream ef4ceb5) The dot of the microphone and the camera has windows of its own, one of them above all of SpringBoard's scenes
 * (SBRecordingIndicatorAboveBlankingWindow, seen while Siri listens), laid out for the island's own place: a second island 2 pt
 * under ours. They move with the island.
 */
static IMP orig_dot_layout, orig_dot_above_layout;

static void
dot_window_moved(UIWindow *w)
{
	CGRect f = w.frame;

	if (island_scale != 1.0 || f.size.width > f.size.height || fabs(f.origin.y - island_y) < 0.01) {
		return;
	}
	f.origin.y = island_y;
	w.frame = f;
}

static void
my_dot_layout(UIWindow *self, SEL cmd)
{
	((void (*)(id, SEL))orig_dot_layout)(self, cmd);
	dot_window_moved(self);
}

static void
my_dot_above_layout(UIWindow *self, SEL cmd)
{
	((void (*)(id, SEL))orig_dot_above_layout)(self, cmd);
	dot_window_moved(self);
}

/* ---- the curtain, the gain maps, the content view, the line -------------------------------------------------------- */

static IMP orig_curtain_move, orig_gain_move, orig_gain_layout, orig_content_layout, orig_pass_layout;

static void
my_curtain_move(UIView *self, SEL cmd)
{
	((void (*)(id, SEL))orig_curtain_move)(self, cmd);
	if (island_curtain_hidden) {
		self.hidden = YES;
	}
}

static void
my_gain_move(UIView *self, SEL cmd)
{
	((void (*)(id, SEL))orig_gain_move)(self, cmd);
	if (in_island_window(self)) {
		self.layer.opacity = 0;
	}
}

static void
my_gain_layout(UIView *self, SEL cmd)
{
	((void (*)(id, SEL))orig_gain_layout)(self, cmd);
	if (in_island_window(self) && self.layer.opacity != 0) {
		self.layer.opacity = 0;
	}
}

static void
my_content_layout(UIView *self, SEL cmd)
{
	if (self.backgroundColor == nil) {
		self.backgroundColor = island_color();
	}
	((void (*)(id, SEL))orig_content_layout)(self, cmd);
}

static void
my_pass_layout(UIView *self, SEL cmd)
{
	((void (*)(id, SEL))orig_pass_layout)(self, cmd);
	if (island_line_hidden && self.subviews.count == 4) {
		UIView *line = self.subviews[1];

		if (line.alpha == 1.0 && !line.userInteractionEnabled) {
			line.hidden = YES;
		}
	}
}

/* ---- the container: black, round, unclipped; the pill follows it at rest ------------------------------------------- */

static IMP orig_container_layout;

/* the class names under `v' that are not UIKit's / Core Animation's own, once each, into `out' (to name what the island
 * shows) */
static void
island_names(UIView *v, NSMutableOrderedSet *out, int depth)
{
	const char *n = object_getClassName(v);

	if (strncmp(n, "UI", 2) != 0 && strncmp(n, "_UI", 3) != 0 && strncmp(n, "CA", 2) != 0 &&
	    strncmp(n, "_SBGainMap", 10) != 0 && strcmp(n, "SBFTouchPassThroughView") != 0) {
		[out addObject:@(n)];
	}
	if (depth < 12) {
		for (UIView *s in v.subviews) {
			if (!s.hidden && s.alpha > 0.01) island_names(s, out, depth + 1);
		}
	}
}

/*
 * (12-11 owner, all311: Face ID no longer scans at boot, yet the island still "stretched across the screen and wobbled
 * up and down") Every size the island takes in SpringBoard's first 90 s, with the time and -- when it is larger than
 * the idle pill -- what it shows: "hakios-island: size W x H at X,Y (t S s) shows: names".
 */
static void
island_size_log(UIView *self)
{
	static CFAbsoluteTime start;
	static CGRect last;
	static int told;
	CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();

	if (start == 0) start = now;
	if (told >= 80 || now - start > 90 || self.window == nil) return;
	CGRect r = [self convertRect:self.bounds toCoordinateSpace:self.window.screen.coordinateSpace];
	if (fabs(r.size.width - last.size.width) < 2 && fabs(r.size.height - last.size.height) < 2 &&
	    fabs(r.origin.y - last.origin.y) < 2) return;
	last = r;
	told++;
	NSMutableString *what = [NSMutableString string];
	if (r.size.width > 140 || r.size.height > 40) {
		NSMutableOrderedSet *names = [NSMutableOrderedSet orderedSet];
		island_names(self, names, 0);
		for (NSString *n in names) {
			if (what.length > 170) break;
			[what appendFormat:@" %@", n];
		}
	}
	say("size %.1f x %.1f at %.1f,%.1f (t %.2f s)%s%s", r.size.width, r.size.height, r.origin.x, r.origin.y, now - start,
	    what.length ? " shows:" : "", what.UTF8String);
}

/* seen on screen: in a window, nothing up to it hidden, not faded out */
static BOOL
on_screen(UIView *v)
{
	CGFloat alpha = 1;

	if (v.window == nil) {
		return NO;
	}
	for (UIView *u = v; u != nil; u = u.superview) {
		if (u.hidden) {
			return NO;
		}
		alpha *= u.alpha;
	}
	return alpha > 0.5;
}

/* in a window and nothing up to it hidden (its alpha not asked: Apple's idle island may be see-through here, which would
 * be why its black is never seen) */
static BOOL
not_hidden(UIView *v)
{
	if (v.window == nil) {
		return NO;
	}
	for (UIView *u = v; u != nil; u = u.superview) {
		if (u.hidden) {
			return NO;
		}
	}
	return YES;
}

/* the alpha it is seen with (all the way up) */
static CGFloat
seen_alpha(UIView *v)
{
	CGFloat alpha = 1;

	for (UIView *u = v; u != nil; u = u.superview) {
		alpha *= u.alpha;
	}
	return alpha;
}

/*
 * (12-21) The pill stands in for the idle island only: while an island at the top shows something (larger than at rest:
 * a Live Activity, the screen recording dot, a timer), the pill is hidden -- it is narrower and a point taller than a
 * compact island and showed as a second edge around it.
 */
static void
pill_while_busy(UIView *self, CGSize size)
{
	if (pill_view == nil || self.window == nil) {
		return;
	}
	if (busy_islands == nil) {
		busy_islands = [NSHashTable weakObjectsHashTable];
	}
	CGRect r = [self convertRect:self.bounds toCoordinateSpace:self.window.screen.coordinateSpace];
	CGFloat W = self.window.screen.bounds.size.width;
	/* Widened vertical/horizontal tolerance so shifted islands (e.g. Siri / Apple Intelligence) also hide the static pill. */
	BOOL at_top = r.origin.y > -32 && r.origin.y < 80 && fabs(CGRectGetMidX(r) - W / 2) < 80;

	if (on_screen(self) && at_top && (size.width > 130 || size.height > 39)) {
		[busy_islands addObject:self];
	} else {
		[busy_islands removeObject:self];
	}
	update_pill_visibility(siri_active ? "siri active" : "island busy", size);
}

static BOOL
subtree_is_charging(UIView *v, int depth)
{
	const char *n = object_getClassName(v);
	if (n != NULL && (strstr(n, "Battery") != NULL || strstr(n, "Charging") != NULL ||
	    strstr(n, "Charge") != NULL || strstr(n, "Wireless") != NULL ||
	    strstr(n, "MagSafe") != NULL || strstr(n, "PowerIndicator") != NULL ||
	    strstr(n, "Power") != NULL || strstr(n, "Bolt") != NULL ||
	    strstr(n, "Zap") != NULL || strstr(n, "Coil") != NULL)) {
		return YES;
	}
	if (depth < 12) {
		for (UIView *sub in v.subviews) {
			if (!sub.hidden && sub.alpha > 0.01 && subtree_is_charging(sub, depth + 1)) {
				return YES;
			}
		}
	}
	return NO;
}

static void
collect_wide_pill_classes(UIView *v, int depth, NSMutableString *out)
{
	const char *n = object_getClassName(v);
	if (n != NULL && out.length < 240) {
		[out appendFormat:@" %s", n];
	}
	if (depth < 6 && out.length < 240) {
		for (UIView *sub in v.subviews) {
			if (!sub.hidden && sub.alpha > 0.01) {
				collect_wide_pill_classes(sub, depth + 1, out);
			}
		}
	}
}

static char kChargeShiftKey;
static double charging_elem_until;
static CGFloat
charging_pill_target_width(void)
{
	return MAX(175.0, MIN(240.0, pill_width * prominent_scale_cap));
}

static void
dump_charging_subtree(UIView *v, int depth, int *left)
{
	if (*left <= 0 || v == nil) {
		return;
	}
	CGRect sf = v.frame;
	if (depth > 0 && (sf.size.width > 0.5 || sf.size.height > 0.5)) {
		(*left)--;
		say("csub d%d %s %.0f,%.0f %.0fx%.0f h=%d a=%.1f sub=%lu",
		    depth, object_getClassName(v), sf.origin.x, sf.origin.y, sf.size.width, sf.size.height,
		    v.hidden ? 1 : 0, v.alpha, (unsigned long)v.subviews.count);
	}
	if (depth < 10 && *left > 0) {
		for (UIView *sub in v.subviews) {
			dump_charging_subtree(sub, depth + 1, left);
		}
	}
}

static CGFloat
max_wide_child_width(UIView *v, int depth)
{
	CGFloat mx = v.bounds.size.width;
	if (depth < 6) {
		for (UIView *sub in v.subviews) {
			CGFloat w = sub.frame.size.width;
			if (w > mx && w < 420.0) mx = w;
			if (sub.subviews.count > 0) {
				CGFloat cw = max_wide_child_width(sub, depth + 1);
				if (cw > mx && cw < 420.0) mx = cw;
			}
		}
	}
	return mx;
}

static void
shift_charging_trailing_views(UIView *container, CGFloat oldW, CGFloat targetW, CGFloat delta, int depth)
{
	for (UIView *sub in container.subviews) {
		CGRect sf = sub.frame;
		NSNumber *prevObj = objc_getAssociatedObject(sub, &kChargeShiftKey);
		CGFloat prevDelta = prevObj != nil ? (CGFloat)prevObj.doubleValue : 0.0;
		CGFloat origX = sf.origin.x + prevDelta;
		CGFloat origMaxX = origX + sf.size.width;

		/* Recurse deeply through full-width wrapper views (Scaling/Rotating/SAUIElementView/UIView). */
		if (depth < 8 && sf.size.width > oldW * 0.65 && sub.subviews.count > 0) {
			if (prevDelta != 0.0) {
				sf.origin.x = origX;
				sub.frame = sf;
				objc_setAssociatedObject(sub, &kChargeShiftKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			}
			shift_charging_trailing_views(sub, oldW, targetW, delta, depth + 1);
			continue;
		}
		if (origX > oldW * 0.45 || origMaxX > oldW * 0.72) {
			CGFloat newX = origX - delta;
			if (newX < targetW * 0.48 && origX >= oldW * 0.55) {
				newX = MAX(targetW - sf.size.width - 10.0, targetW * 0.48);
			}
			CGFloat applied = origX - newX;
			if (fabs(applied - prevDelta) > 0.25 || fabs(sf.origin.x - newX) > 0.25) {
				sf.origin.x = newX;
				sub.frame = sf;
			}
			objc_setAssociatedObject(sub, &kChargeShiftKey, @(applied), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
	}
}

static void
clamp_charging_container_if_needed(UIView *self)
{
	CGSize sz = self.bounds.size;
	CGFloat targetW = MAX(256.0, charging_pill_target_width());
	BOOL elem_active = (CFAbsoluteTimeGetCurrent() < charging_elem_until);
	if (sz.height < 20.0 || sz.height > 90.0 || sz.width <= targetW + 16.0) {
		return;
	}
	if (!elem_active && !subtree_is_charging(self, 0)) {
		return;
	}
	CGFloat oldW = sz.width;
	CGFloat delta = oldW - targetW;
	if (delta <= 8.0) {
		return;
	}
	/* Only clamp outer pill width gently; let native SBChargingAlertElement animate inner alpha/views. */
	CGRect f = self.frame;
	f.origin.x += delta * 0.5;
	f.size.width = targetW;
	self.frame = f;
	static int charge_told;
	if (charge_told < 4) {
		charge_told++;
		say("charging pill clamped: %.1f -> %.1f pt (height %.1f)", oldW, targetW, sz.height);
	}
}

static void
my_container_layout(UIView *self, SEL cmd)
{
	static int told;

	((void (*)(id, SEL))orig_container_layout)(self, cmd);
	clamp_charging_container_if_needed(self);
	CGSize size = self.bounds.size;
	island_size_log(self);
	pill_while_busy(self, size);
	/* (12-21) only the island that is on screen: SpringBoard lays out more than one, and the pill kept the size of whichever
	 * came last -- the lock screen's 102.5 x 37.5 at y 13 on the Home Screen (idle there 95.5 x 36.5 at y 14), a sliver
	 * above and below it */
	if (pill_view != nil && !pill_fixed && not_hidden(self) && size.height > 20 && size.height <= 40 && size.width <= 140) {
		CGRect s = [self convertRect:self.bounds toCoordinateSpace:self.window.screen.coordinateSpace];
		CGRect p = [pill_view.superview convertRect:s fromCoordinateSpace:self.window.screen.coordinateSpace];
		CGFloat W = pill_view.superview.bounds.size.width;

		/* only the island at rest, at the top and centred (a lock screen transition passes idle-sized frames lower down) */
		if (p.origin.y < -15 || p.origin.y > 30 || fabs(CGRectGetMidX(p) - W / 2) > 4) {
			p = pill_view.frame;
		}
		if (!CGRectEqualToRect(pill_view.frame, p)) {
			pill_view.frame = p;
			pill_view.layer.cornerRadius = p.size.height / 2;
			if (told < 12) {
				told++;
				say("pill follows the island: %.1f %.1f %.1f x %.1f (island seen at alpha %.2f)", p.origin.x, p.origin.y,
				    p.size.width, p.size.height, seen_alpha(self));
			}
		}
	}
	if (size.width <= 0 || size.height <= 0) {
		return;
	}
	if (self.backgroundColor == nil) {
		self.backgroundColor = island_color();
	}
	self.layer.cornerCurve = kCACornerCurveContinuous;
	self.layer.cornerRadius = MIN(size.width, size.height) / 2;
	self.layer.masksToBounds = NO;
}

/* ---- the padlock: an animation this IPSW has ---------------------------------------------------------------------- */

static IMP orig_lock_name, orig_lock_update, orig_lock_state, orig_lock_move;
static __strong NSString *lock_asked, *lock_used;
static char lock_state_key, lock_again_key;

static id
my_lock_name(id self, SEL cmd)
{
	NSString *asked = ((id (*)(id, SEL))orig_lock_name)(self, cmd);
	NSBundle *bundle = [NSBundle bundleForClass:[self class]];
	const char *names[] = { "lock@3x-d73", "lock@2x-d73", "lock@2x-896h", "lock@2x-812h" };

	lock_asked = lock_used = asked;
	if (asked == nil || [bundle URLForResource:asked withExtension:@"ca"] != nil) {
		return asked;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		NSString *name = @(names[i]);

		if ([bundle URLForResource:name withExtension:@"ca"] != nil) {
			return lock_used = name;
		}
	}
	return asked;
}

/* the iPhone 11's has a faint shadow for a light wallpaper, drawn with a "darkenSourceOver" filter: not in a black island */
static unsigned
lock_layers(CALayer *layer)
{
	unsigned n = 1;

	if ([layer.name isEqualToString:@"shadow"]) {
		layer.hidden = YES;
	}
	for (CALayer *sub in layer.sublayers) {
		n += lock_layers(sub);
	}
	return n;
}

static UIView *
lock_package(UIView *self)
{
	Ivar ivar = class_getInstanceVariable(objc_getClass("SBUIProudLockIconContentView"), "_lockView");

	return ivar != NULL ? object_getIvar(self, ivar) : nil;
}

static void
my_lock_update(UIView *self, SEL cmd)
{
	static int told;
	BOOL first = lock_package(self) == nil;

	((void (*)(id, SEL))orig_lock_update)(self, cmd);
	UIView *package = lock_package(self);
	if (!first || package == nil) {
		return;
	}
	unsigned layers = lock_layers(package.layer);
	if (told < 4) {
		told++;
		say("padlock: %s asked for, %s used: %.0f x %.0f, %u layers%s", lock_asked.UTF8String ?: "nothing",
		    lock_used.UTF8String ?: "nothing", package.bounds.size.width, package.bounds.size.height, layers,
		    layers < 4 ? " (EMPTY)" : "");
	}
}

/* where it is a second after a change of state (only to see why, should it not be seen) */
static BOOL
my_lock_state(UIView *self, SEL cmd, long long state, BOOL animated, double speed, id completion)
{
	static int told;
	BOOL changed = ((BOOL (*)(id, SEL, long long, BOOL, double, id))orig_lock_state)(self, cmd, state, animated, speed,
	    completion);

	objc_setAssociatedObject(self, &lock_state_key, @(state), OBJC_ASSOCIATION_RETAIN_NONATOMIC);

	if (told < 8 && state > 0) {
		told++;
		__weak UIView *weak = self;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			UIView *view = weak;
			UIWindow *window = view.window;
			CGFloat alpha = 1;
			BOOL hidden = NO;

			if (view == nil) {
				return;
			}
			for (UIView *v = view; v != nil; v = v.superview) {
				alpha *= v.alpha;
				hidden |= v.hidden;
			}
			CGRect at = window != nil ? [view convertRect:view.bounds
			    toCoordinateSpace:window.screen.coordinateSpace] : view.bounds;
			say("padlock: %p state %lld (0 asleep, 1 locked, 2 unlocked, 3 error) taken %d: %.1f %.1f %.1f x %.1f in %s, "
			    "hidden %d, alpha %.2f", (__bridge void *)view, state, changed, at.origin.x, at.origin.y, at.size.width, at.size.height,
			    window != nil ? object_getClassName(window) : "no window", hidden, alpha);
		});
	}
	return changed;
}

/* (12-11) the island's padlock on the FIRST lock screen after boot: SpringBoard tells it "locked" while it is not yet
 * in any window (logged "0.0 0.0 12.0 x 17.0 in no window"), and it stays blank until a later lock or a respring.
 * When it first lands in the island's window, its state is said again (through asleep, without animation). */
static void
my_lock_move(UIView *self, SEL cmd)
{
	((void (*)(id, SEL))orig_lock_move)(self, cmd);
	if (self.window == nil || !in_island_window(self) || objc_getAssociatedObject(self, &lock_again_key) != nil) {
		return;
	}
	long long state = [objc_getAssociatedObject(self, &lock_state_key) longLongValue];
	static int told;
	if (told < 6) {
		told++;
		say("padlock: %p lands in the island, its state %lld%s", (__bridge void *)self, state,
		    objc_getAssociatedObject(self, &lock_state_key) == nil ? " (never set)" : "");
	}
	if (state <= 0) {
		return;
	}
	objc_setAssociatedObject(self, &lock_again_key, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	__weak UIView *weak = self;
	dispatch_async(dispatch_get_main_queue(), ^{
		UIView *view = weak;
		SEL set = sel_registerName("setState:animated:transitionSpeed:completion:");

		if (view == nil || view.window == nil) {
			return;
		}
		long long now = [objc_getAssociatedObject(view, &lock_state_key) longLongValue];
		if (now <= 0) {
			return;
		}
		((BOOL (*)(id, SEL, long long, BOOL, double, id))orig_lock_state)(view, set, 0, NO, 1.0, nil);
		((BOOL (*)(id, SEL, long long, BOOL, double, id))objc_msgSend)(view, set, now, NO, 1.0, nil);
		say("padlock: now in the island: state %lld said again", now);
	});
}

/* ---- our own idle pill: a window of its own just under the island's ----------------------------------------------- */

static BOOL
pill_no(__unused id self, __unused SEL cmd)
{
	return NO;
}

static IMP orig_set_autorotates;

static void
pill_set_autorotates(id self, SEL cmd, __unused BOOL autorotates)
{
	((void (*)(id, SEL, BOOL))orig_set_autorotates)(self, cmd, NO);
}

static id
pill_hit_test(__unused id self, __unused SEL cmd, __unused CGPoint point, __unused id event)
{
	return nil;                     /* never takes a touch */
}

/* HKIslandPillWindow : SBSecureWindow, made once */
static Class
pill_window_class(void)
{
	static Class cls;
	Class base = objc_getClass("SBSecureWindow");

	if (cls != Nil || base == Nil) {
		return cls;
	}
	cls = objc_allocateClassPair(base, "HKIslandPillWindow", 0);
	if (cls == Nil) {
		return cls = objc_getClass("HKIslandPillWindow");
	}
	class_addMethod(cls, @selector(shouldAutorotate), (IMP)pill_no, "B@:");
	Method m = class_getInstanceMethod(base, sel_registerName("setAutorotates:"));
	if (m != NULL) {
		orig_set_autorotates = method_getImplementation(m);
		class_addMethod(cls, sel_registerName("setAutorotates:"), (IMP)pill_set_autorotates, method_getTypeEncoding(m));
	}
	m = class_getInstanceMethod(base, @selector(hitTest:withEvent:));
	class_addMethod(cls, @selector(hitTest:withEvent:), (IMP)pill_hit_test, method_getTypeEncoding(m));
	objc_registerClassPair(cls);
	return cls;
}

static void
make_pill(UIApplication *app)
{
	UIWindowScene *scene = nil;
	Class cls = pill_window_class();

	if (pill_hidden || pill_window != nil) {
		return;
	}
	for (UIScene *s in app.connectedScenes) {
		if ([s isKindOfClass:[UIWindowScene class]]) {
			scene = (UIWindowScene *)s;
		}
	}
	if (scene == nil || cls == Nil) {
		say("pill: %s", scene == nil ? "no window scene" : "no SBSecureWindow");
		return;
	}
	SEL init = sel_registerName("initWithWindowScene:role:debugName:");
	pill_window = ((id (*)(id, SEL, id, id, id))objc_msgSend)([cls alloc], init, scene, nil, @"HKIslandPillWindow");
	UIViewController *vc = [UIViewController new];
	vc.view.backgroundColor = [UIColor clearColor];
	vc.view.userInteractionEnabled = NO;
	pill_window.rootViewController = vc;
	pill_window.backgroundColor = nil;
	pill_window.userInteractionEnabled = NO;
	pill_window.windowLevel = UIWindowLevelStatusBar + 9;

	CGFloat W = pill_window.bounds.size.width;
	UIView *pill = [[UIView alloc] initWithFrame:CGRectMake((W - pill_width) / 2, pill_y, pill_width, pill_height)];
	pill.backgroundColor = island_color();
	pill.layer.cornerCurve = kCACornerCurveContinuous;
	pill.layer.cornerRadius = pill_height / 2;
	pill.userInteractionEnabled = NO;
	[vc.view addSubview:pill];
	pill_view = pill;
	leave_out_of_captures(pill_window, "the pill's window");
	pill_window.hidden = NO;
	say("pill %.1f x %.1f at y %.1f (screen width %.0f)", pill_width, pill_height, pill_y, W);
}

static IMP orig_did_finish;

static void
my_did_finish(UIApplication *self, SEL cmd, id application)
{
	((void (*)(id, SEL, id))orig_did_finish)(self, cmd, application);
	make_pill(self);
}

/* ---- hide static idle pill while Siri / Apple Intelligence is presenting ---- */

static void
set_siri_active(BOOL active)
{
	if ([NSThread isMainThread]) {
		if (siri_active == active) {
			return;
		}
		siri_active = active;
		update_pill_visibility(active ? "siri shown" : "siri dismissed", CGSizeZero);
	} else {
		dispatch_async(dispatch_get_main_queue(), ^{
			set_siri_active(active);
		});
	}
}

static BOOL
siri_types_match(Method m, const char *want)
{
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	char out[48];
	size_t n = 0;

	if (t == NULL) {
		return NO;
	}
	for (; *t != '\0' && n + 1 < sizeof(out); t++) {
		if ((*t < '0' || *t > '9') && strchr("rnNoORV", *t) == NULL) {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return strcmp(out, want) == 0;
}

static IMP orig_asst_did_present, orig_asst_did_dismiss, orig_asst_will_present;
static IMP orig_ac_req_pres, orig_ac_req_dism;

static void
my_asst_will_present(id self, SEL cmd, id arg1)
{
	set_siri_active(YES);
	((void (*)(id, SEL, id))orig_asst_will_present)(self, cmd, arg1);
}

static void
my_asst_did_present(id self, SEL cmd, id arg1)
{
	set_siri_active(YES);
	((void (*)(id, SEL, id))orig_asst_did_present)(self, cmd, arg1);
}

static void
my_asst_did_dismiss(id self, SEL cmd, id arg1)
{
	((void (*)(id, SEL, id))orig_asst_did_dismiss)(self, cmd, arg1);
	set_siri_active(NO);
}

static void
my_ac_req_pres(id self, SEL cmd, id a1, id a2, id a3)
{
	set_siri_active(YES);
	((void (*)(id, SEL, id, id, id))orig_ac_req_pres)(self, cmd, a1, a2, a3);
}

static void
my_ac_req_dism(id self, SEL cmd, id a1, id a2, id a3)
{
	((void (*)(id, SEL, id, id, id))orig_ac_req_dism)(self, cmd, a1, a2, a3);
	set_siri_active(NO);
}

static IMP orig_prominent_scale;
static IMP orig_sa_reg_elem;

static id
my_sa_register_element(id self, SEL cmd, id elem)
{
	if (elem != nil) {
		const char *cn = object_getClassName(elem);
		if (cn && (strstr(cn, "ChargingAlert") || strstr(cn, "Charging"))) {
			charging_elem_until = CFAbsoluteTimeGetCurrent() + 5.0;
			say("charging element registered: %s (clamping wide pill to %.0f pt for 5s)", cn, charging_pill_target_width());
		}
	}
	return ((id (*)(id, SEL, id))orig_sa_reg_elem)(self, cmd, elem);
}

static void
hook_sa_charging_element(void)
{
	if (orig_sa_reg_elem != NULL) {
		return;
	}
	Class cls = objc_getClass("SAUISystemApertureManager");
	if (cls == Nil) {
		cls = objc_getClass("SBSystemApertureController");
	}
	if (cls != Nil) {
		SEL s = sel_registerName("registerElement:");
		if (class_getInstanceMethod(cls, s) != NULL) {
			if (replace(cls, s, (IMP)my_sa_register_element, &orig_sa_reg_elem)) {
				say("charging pill hook: -[%s registerElement:] active", class_getName(cls));
			}
		}
	}
}
static double
my_prominent_scale(id self, SEL cmd)
{
	double s = ((double (*)(id, SEL))orig_prominent_scale)(self, cmd);
	if (s > prominent_scale_cap) {
		static int scale_told;
		if (scale_told < 6) {
			scale_told++;
			say("prominentPillScale: %.3f -> %.3f (~%.0f pt)", s, prominent_scale_cap, pill_width * prominent_scale_cap);
		}
		return prominent_scale_cap;
	}
	return s;
}

static BOOL prominent_hooked;

static void
hook_prominent_pill_scale(void)
{
	if (prominent_hooked) {
		return;
	}
	Class settingsCls = objc_getClass("SBSystemApertureSettings");
	if (settingsCls == Nil) {
		return;
	}
	SEL sel = sel_registerName("prominentPillScale");
	Method m = class_getInstanceMethod(settingsCls, sel);
	if (m != NULL && method_getTypeEncoding(m) != NULL && method_getTypeEncoding(m)[0] == 'd') {
		if (replace(settingsCls, sel, (IMP)my_prominent_scale, &orig_prominent_scale)) {
			prominent_hooked = YES;
			say("charging pill hook: -[SBSystemApertureSettings prominentPillScale] capped at %.2f", prominent_scale_cap);
		}
	}
}

static void
island_on_image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	(void)mh; (void)vmaddr_slide;
	if (prominent_hooked) {
		return;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		hook_prominent_pill_scale();
		hook_sa_charging_element();
	});
}

static void
hook_siri_visibility(void)
{
	unsigned got = 0;
	Class cls = objc_getClass("SBAssistantController");
	if (cls != Nil) {
		const struct {
			const char *sel;
			const char *sig;
			IMP mine, *orig;
		} siri_hooks[] = {
			{ "assistantSessionWillPresent:", "v@:@", (IMP)my_asst_will_present, &orig_asst_will_present },
			{ "assistantSessionDidPresent:", "v@:@", (IMP)my_asst_did_present, &orig_asst_did_present },
			{ "assistantSessionDidDismiss:", "v@:@", (IMP)my_asst_did_dismiss, &orig_asst_did_dismiss },
			{ "siriPresentation:requestsPresentationWithOptions:withHandler:", "v@:@@@", (IMP)my_ac_req_pres, &orig_ac_req_pres },
			{ "siriPresentation:requestsDismissalWithOptions:withHandler:", "v@:@@@", (IMP)my_ac_req_dism, &orig_ac_req_dism },
		};
		for (unsigned i = 0; i < sizeof(siri_hooks) / sizeof(siri_hooks[0]); i++) {
			SEL s = sel_registerName(siri_hooks[i].sel);
			Method m = class_getInstanceMethod(cls, s);
			if (m == NULL) {
				continue;
			}
			const char *enc = method_getTypeEncoding(m) ?: "?";
			if (!siri_types_match(m, siri_hooks[i].sig)) {
				say("siri pill guard SKIP %s (enc=%s want=%s)", siri_hooks[i].sel, enc, siri_hooks[i].sig);
				continue;
			}
			if (replace(cls, s, siri_hooks[i].mine, siri_hooks[i].orig)) {
				got++;
				say("siri pill guard OK %s (enc=%s)", siri_hooks[i].sel, enc);
			}
		}
	}
	/* Log SBAssistantSession signatures for diagnostics only (do not hook unverified private selectors). */
	Class scls = objc_getClass("SBAssistantSession");
	if (scls != Nil) {
		const char *names[] = {
			"_siriPresentationViewControllerWillAppear:",
			"_siriPresentationViewControllerDidAppear:",
			"_siriPresentationViewControllerDidDisappear:",
		};
		for (unsigned i = 0; i < 3; i++) {
			Method m = class_getInstanceMethod(scls, sel_registerName(names[i]));
			if (m != NULL) {
				say("siri session sig %s -> %s", names[i], method_getTypeEncoding(m) ?: "?");
			}
		}
	}
	if (got > 0) {
		say("siri pill guard: %u verified hooks on SBAssistantController", got);
	}
}

/* ---- Siri: its light and its place for the island (upstream ef4ceb5) ----------------------------------------------- */

static IMP orig_siri_frames, orig_exclusion_area;

static void
my_siri_frames(id self, SEL cmd, NSArray *frames)
{
	NSMutableArray *moved = [NSMutableArray arrayWithCapacity:frames.count];

	for (NSValue *v in frames) {
		if (![v isKindOfClass:[NSValue class]] || strcmp(v.objCType, @encode(CGRect)) != 0) {
			[moved addObject:v];
			continue;
		}
		CGRect r = v.CGRectValue;
		CGFloat middle = UIScreen.mainScreen.bounds.size.width / 2;

		if (!CGRectIsEmpty(r) && r.origin.y < 40 && fabs(CGRectGetMidX(r) - middle) < 40) {
			r.origin.y += island_y;
		}
		[moved addObject:[NSValue valueWithCGRect:r]];
	}
	((void (*)(id, SEL, id))orig_siri_frames)(self, cmd, frames != nil ? moved : nil);
}

#define LIGHT_SHAPE_FROM        (0x18610deb8L - 0x18495bfe8L)
#define LIGHT_SHAPE_TO          (0x18610e440L - 0x18495bfe8L)

@interface HKMovedArea : NSObject {
@public
	id area;
	CGRect moved;
}
@end

@implementation HKMovedArea
- (CGRect)rect { return moved; }
- (id)forwardingTargetForSelector:(SEL)sel { return area; }
- (BOOL)respondsToSelector:(SEL)sel { return [super respondsToSelector:sel] || [area respondsToSelector:sel]; }
- (BOOL)conformsToProtocol:(Protocol *)protocol { return [area conformsToProtocol:protocol]; }
@end

static id
my_exclusion_area(UIScreen *self, SEL cmd)
{
	const long from = (long)((uintptr_t)__builtin_return_address(0) & 0x7fffffffffUL) - (long)((uintptr_t)orig_exclusion_area & 0x7fffffffffUL);
	id area = ((id (*)(id, SEL))orig_exclusion_area)(self, cmd);

	if (area == nil || ![area respondsToSelector:@selector(rect)]) {
		return area;
	}
	const BOOL light = from >= LIGHT_SHAPE_FROM && from < LIGHT_SHAPE_TO;
	if (!light) {
		return area;
	}
	CGRect r = ((CGRect (*)(id, SEL))objc_msgSend)(area, @selector(rect));
	if (CGRectIsEmpty(r)) {
		return area;
	}
	HKMovedArea *m = [HKMovedArea new];
	m->area = area;
	m->moved = r;
	m->moved.origin.y += island_y * (r.size.width > 200 ? self.scale : 1);
	return m;
}

/* ---- start --------------------------------------------------------------------------------------------------------- */

static BOOL
island_this_boot(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *a;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return YES;
	}
	a = strstr(args, "island=");
	return a == NULL || a[7] != '0';
}

__attribute__((constructor))
static void
hakios_island_init(void)
{
	const BOOL springboard = strcmp(getprogname(), "SpringBoard") == 0;

	if ((!springboard && strcmp(getprogname(), "Siri") != 0) || !island_this_boot()) {
		return;
	}
	load_settings();
	(void)replace([UIScreen class], sel_registerName("_exclusionArea"), (IMP)my_exclusion_area, &orig_exclusion_area);
	if (!springboard) {
		return;                         /* (Siri: only the light) */
	}

	struct {
		const char *cls, *sel;
		IMP mine, *orig;
	} hooks[] = {
		{ "SBSystemApertureWindow", "windowLevel", (IMP)my_window_level, &orig_window_level },
		{ "SBSystemApertureWindow", "layoutSubviews", (IMP)my_window_layout, &orig_window_layout },
		{ "SBRecordingIndicatorWindow", "layoutSubviews", (IMP)my_dot_layout, &orig_dot_layout },
		{ "SBRecordingIndicatorAboveBlankingWindow", "layoutSubviews", (IMP)my_dot_above_layout, &orig_dot_above_layout },
		{ "_SBSystemApertureMagiciansCurtainView", "didMoveToWindow", (IMP)my_curtain_move, &orig_curtain_move },
		{ "_SBGainMapView", "didMoveToWindow", (IMP)my_gain_move, &orig_gain_move },
		{ "_SBGainMapView", "layoutSubviews", (IMP)my_gain_layout, &orig_gain_layout },
		{ "_SBSystemApertureContainerViewContentView", "layoutSubviews", (IMP)my_content_layout, &orig_content_layout },
		{ "SBFTouchPassThroughView", "layoutSubviews", (IMP)my_pass_layout, &orig_pass_layout },
		{ "SBSystemApertureContainerView", "layoutSubviews", (IMP)my_container_layout, &orig_container_layout },
		{ "SBUIProudLockIconContentView", "_fileNameForCurrentDevice", (IMP)my_lock_name, &orig_lock_name },
		{ "SBUIProudLockIconContentView", "_updateContentViews", (IMP)my_lock_update, &orig_lock_update },
		{ "SBUIProudLockIconContentView", "setState:animated:transitionSpeed:completion:", (IMP)my_lock_state, &orig_lock_state },
		{ "SBUIProudLockIconContentView", "didMoveToWindow", (IMP)my_lock_move, &orig_lock_move },
		{ "SiriPresentationSpringBoardMainScreenViewController", "setSystemApertureFrames:", (IMP)my_siri_frames, &orig_siri_frames },
		{ "SpringBoard", "applicationDidFinishLaunching:", (IMP)my_did_finish, &orig_did_finish },
	};
	unsigned made = 0, count = sizeof(hooks) / sizeof(hooks[0]);
	char missing[300] = "";

	for (unsigned i = 0; i < count; i++) {
		if (replace(objc_getClass(hooks[i].cls), sel_registerName(hooks[i].sel), hooks[i].mine, hooks[i].orig)) {
			made++;
		} else {
			strlcat(missing, " ", sizeof(missing));
			strlcat(missing, hooks[i].cls, sizeof(missing));
			strlcat(missing, ".", sizeof(missing));
			strlcat(missing, hooks[i].sel, sizeof(missing));
		}
	}
	say("built in (libhakios-island): %u of %u hooks made%s%s", made, count, made < count ? "; not here:" : "", missing);
	hook_prominent_pill_scale();
	hook_sa_charging_element();
	if (!prominent_hooked || orig_sa_reg_elem == NULL) {
		_dyld_register_func_for_add_image(island_on_image_added);
	}
	hook_siri_visibility();
}
