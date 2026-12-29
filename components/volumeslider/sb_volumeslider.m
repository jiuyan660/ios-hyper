/*
 * The volume slider on this phone's side, built into the system (2026-11-24): libhakios-volume.dylib, put into SpringBoard by
 * the kernel (etc/inject.conf). This phone's volume rocker is on the RIGHT edge; iOS 27 (this identity) draws its classic
 * volume slider on the LEFT. Here it is only moved: inside SBElasticVolumeViewController's full-size container, views on the
 * left half are mirrored to the right after each layout pass (the slider view's own setFrame:/setCenter: kept on the right
 * half), and the container is moved down by 25 points (the user: "position is good").
 *
 * It is the positioning part of the tweak Enable Volume Slider 2.7 (com.ioshyper.volumeslider, ~/port/tweaks27/
 * EnableVolumeSlider; whole, with its button pop-outs, backed up as EnableVolumeSlider-2.7-popouts). Left out at the user's
 * word: the pop-outs (iOS 27 has none) and the button-geometry answer (iOS 27 never asked it for this identity). The package
 * left the tweak list (tweaks-built-in: an installed com.ioshyper.volumeslider is removed at boot).
 * Optional: OffsetY in /var/mobile/Library/Preferences/com.ioshyper.volumeslider.plist (points, read once).
 * Lines on /dev/console: "hakios-volume: ...".
 */
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const kVolDebugFlag = "/private/var/hakios/.volume_debug";
static const char *const kVolDebugLog = "/private/var/tmp/hakios_volume.log";

static bool
vol_debug_on(void)
{
	return access(kVolDebugFlag, F_OK) == 0;
}

static void
say(const char *format, ...)
{
	char line[320];
	int n = snprintf(line, sizeof(line), "hakios-volume: ");
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
	if (vol_debug_on()) {
		struct stat st;
		int flags = O_WRONLY | O_CREAT | O_NOCTTY |
		    ((stat(kVolDebugLog, &st) == 0 && st.st_size > 65536) ? O_TRUNC : O_APPEND);
		int lfd = open(kVolDebugLog, flags, 0644);
		if (lfd >= 0) {
			(void)write(lfd, line, (size_t)n);
			close(lfd);
		}
		line[n - 1] = '\0';
		os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT, "%{public}s", line);
	}
}

static NSString *
front_bundle_id(void)
{
	UIApplication *app = [UIApplication sharedApplication];
	SEL frontSel = sel_registerName("_accessibilityFrontMostApplication");
	if (app == nil || ![app respondsToSelector:frontSel]) {
		return nil;
	}
	id front = ((id (*)(id, SEL))objc_msgSend)(app, frontSel);
	if (front == nil) {
		return nil;
	}
	SEL bidSel = sel_registerName("bundleIdentifier");
	if (![front respondsToSelector:bidSel]) {
		return nil;
	}
	id bid = ((id (*)(id, SEL))objc_msgSend)(front, bidSel);
	return [bid isKindOfClass:[NSString class]] ? (NSString *)bid : nil;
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

static CGFloat offset_y = 25;

static IMP orig_did_layout, orig_set_frame, orig_set_center;
static IMP orig_vc_set_disabling_cats, orig_hud_set_disabling_cats;

static id
filter_prefs_disabling_categories(id categories, const char *who)
{
	if (![categories isKindOfClass:[NSSet class]]) {
		return categories;
	}
	NSSet *set = (NSSet *)categories;
	NSString *bid = front_bundle_id();
	BOOL isPrefs = [bid isEqualToString:@"com.apple.Preferences"];
	if (vol_debug_on()) {
		say("%s front=%s cats=%s", who, bid ? bid.UTF8String : "(home)",
		    set.count ? [[set.allObjects componentsJoinedByString:@","] UTF8String] : "(none)");
	}
	/*
	 * Preferences (e.g. AirPods/HeadphoneCommonUIKit Fit Test AudioSession) can suppress
	 * Audio/Video volume HUD while active; strip Audio/Video only when Preferences is frontmost
	 * so media volume slider still appears, while preserving Ringtone suppression on Sounds pane.
	 */
	if (isPrefs && [set containsObject:@"Audio/Video"]) {
		NSMutableSet *filtered = [set mutableCopy];
		[filtered removeObject:@"Audio/Video"];
		if (vol_debug_on()) {
			say("%s stripped Audio/Video suppression for com.apple.Preferences", who);
		}
		return filtered;
	}
	return categories;
}

static void
my_vc_set_disabling_cats(id self, SEL cmd, id categories)
{
	id use = filter_prefs_disabling_categories(categories, "SBVolumeControl");
	((void (*)(id, SEL, id))orig_vc_set_disabling_cats)(self, cmd, use);
}

static void
my_hud_set_disabling_cats(id self, SEL cmd, id categories)
{
	id use = filter_prefs_disabling_categories(categories, "SBVolumeHUDController");
	((void (*)(id, SEL, id))orig_hud_set_disabling_cats)(self, cmd, use);
}

static void
my_did_layout(UIViewController *self, SEL cmd)
{
	((void (*)(id, SEL))orig_did_layout)(self, cmd);
	UIView *root = self.view;
	CGFloat W = root.bounds.size.width;
	bool dbg = vol_debug_on();

	for (UIView *container in root.subviews) {
		CGFloat CW = container.bounds.size.width;

		if (CW < W - 1) {
			continue;
		}
		CGRect cf = container.frame;
		if (cf.origin.y != offset_y) {
			cf.origin.y = offset_y;
			container.frame = cf;
		}
		for (UIView *s in container.subviews) {
			CGRect f = s.frame;

			if (f.size.width <= 0 || f.size.width >= CW - 1) {
				continue;
			}
			CGFloat old_x = f.origin.x;
			if (f.origin.x + f.size.width / 2 < CW / 2) {
				f.origin.x = CW - f.origin.x - f.size.width;
			}
			if (f.origin.x < 0) {
				f.origin.x = 0;
			} else if (f.origin.x + f.size.width > CW) {
				f.origin.x = CW - f.size.width;
			}
			if (f.origin.x != old_x) {
				s.frame = f;
			}
			if (dbg) {
				NSString *bid = front_bundle_id();
				say("layout front=%s %s x=%.0f->%.0f w=%.0f CW=%.0f hid=%d alpha=%.2f",
				    bid ? bid.UTF8String : "(home)", object_getClassName(s),
				    old_x, f.origin.x, f.size.width, CW, s.hidden ? 1 : 0, s.alpha);
			}
		}
	}
}

static void
my_set_frame(UIView *self, SEL cmd, CGRect f)
{
	CGFloat CW = self.superview.bounds.size.width;

	if (CW > 0 && f.size.width > 0 && f.size.width < CW - 1) {
		if (f.origin.x + f.size.width / 2 < CW / 2) {
			f.origin.x = CW - f.origin.x - f.size.width;
		}
		if (f.origin.x < 0) {
			f.origin.x = 0;
		} else if (f.origin.x + f.size.width > CW) {
			f.origin.x = CW - f.size.width;
		}
	}
	((void (*)(id, SEL, CGRect))orig_set_frame)(self, cmd, f);
}

static void
my_set_center(UIView *self, SEL cmd, CGPoint c)
{
	CGFloat CW = self.superview.bounds.size.width;
	CGFloat halfW = self.bounds.size.width / 2;

	if (CW > 0 && self.bounds.size.width > 0 && self.bounds.size.width < CW - 1) {
		if (c.x < CW / 2) {
			c.x = CW - c.x;
		}
		if (c.x < halfW) {
			c.x = halfW;
		} else if (c.x > CW - halfW) {
			c.x = CW - halfW;
		}
	}
	((void (*)(id, SEL, CGPoint))orig_set_center)(self, cmd, c);
}

__attribute__((constructor))
static void
hakios_volume_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0) {
		return;
	}
	NSDictionary *p = [NSDictionary dictionaryWithContentsOfFile:@"/var/mobile/Library/Preferences/com.ioshyper.volumeslider.plist"];
	id v = p[@"OffsetY"];
	if ([v respondsToSelector:@selector(doubleValue)]) {
		offset_y = (CGFloat)[v doubleValue];
	}

	Class vc = objc_getClass("SBElasticVolumeViewController");
	Class slider = objc_getClass("SBElasticSliderView") ?: objc_getClass("SBElasticSliderMaterialWrapperView");
	BOOL a = replace(vc, @selector(viewDidLayoutSubviews), (IMP)my_did_layout, &orig_did_layout);
	BOOL b = replace(slider, @selector(setFrame:), (IMP)my_set_frame, &orig_set_frame);
	BOOL c = replace(slider, @selector(setCenter:), (IMP)my_set_center, &orig_set_center);

	SEL disSel = sel_registerName("setAudioCategoriesDisablingVolumeHUD:");
	BOOL d = replace(objc_getClass("SBVolumeControl"), disSel, (IMP)my_vc_set_disabling_cats, &orig_vc_set_disabling_cats);
	BOOL e = replace(objc_getClass("SBVolumeHUDController"), disSel, (IMP)my_hud_set_disabling_cats, &orig_hud_set_disabling_cats);

	say("built in (libhakios-volume): right side %.0fpt down (layout=%s %s frame=%s center=%s prefsCat=%s/%s)",
	    offset_y, a ? "ok" : "no", slider != Nil ? class_getName(slider) : "none",
	    b ? "ok" : "-", c ? "ok" : "-", d ? "vc" : "-", e ? "hud" : "-");
}
