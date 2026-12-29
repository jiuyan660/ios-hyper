/*
 * libhakios-backlight.dylib: inside SpringBoard, a display that says it has changed mode.
 *
 * BacklightServicesHost asks CoreBrightness to take the panel to a display mode (on, dimmed, off:
 * -[BLSHOSDisplayInterface transitionToDisplayMode:withDuration:didChangeAlwaysOnBrightnessCurve:])
 * and waits for -[BLSHOSDisplayInterface didCompleteTransitionToDisplayMode:withError:]. That answer
 * comes from the display driver through CoreBrightness, and this phone's panel has no such driver:
 * the panel is on all the time and nothing ever answers. Darwin 27's backlight watchdog then aborts
 * SpringBoard ("BLS CB_DM watchdog: OSDI:...:LCD transitionToDisplayMode:ActiveOn withDuration:0.167400s"),
 * over and over, and the screen stays black.
 *
 * Here the request still goes where it went, and once its ramp is over the interface is told it is
 * done on SpringBoard's main queue, as the driver would. A transition that a newer one replaces before
 * its ramp is over is told done as the newer one begins: each is told in the order it was asked for, and
 * the mode Darwin hears completed last is the one it asked for last (a short "on" after a long "off"
 * would otherwise be completed first, and the stale "off" after it).
 *
 * With display modes that complete, SpringBoard's idle timer does what it does on a phone: the lock
 * screen dims and goes dark some ten seconds after the last touch. On this phone that came seconds after
 * the first frame (the user interface takes minutes to come up), and the panel cannot really dim. Every
 * timeout of -[SBBacklightIdleTimer _effectiveTimeoutForBaseTimeout:] (dim, sleep) is a day longer:
 * the screen stays lit until the side button turns it off.
 *
 * The panel follows the display mode as well, through the kernel's backlight (hw.backlight.power,
 * Documentation/backlight.md): a mode named Off makes the panel dark when its ramp is over, one with Dim in
 * its name dims it, any other lights it at once. The names are Darwin's own (its function that names a mode,
 * the one the watchdog's "ActiveOn" comes from), so no number of Apple's enumeration is assumed; where that
 * function is not found the panel is left as it is. Boot-arg bl_trace=1 logs every mode asked for.
 *
 * Methods are found by name and checked by their type encoding; a build where they differ is left
 * alone and says so.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef void (*transition_fn)(id, SEL, long long, double, id);
typedef void (*complete_fn)(id, SEL, long long, id);

typedef double (*timeout_fn)(id, SEL, double);

typedef CFStringRef (*mode_name_fn)(long long);

static transition_fn original_transition;
static mode_name_fn mode_name;
static bool trace;
static bool mode_legacy;
static timeout_fn original_timeout;
static SEL complete_sel;

static void
say(const char *text)
{
	/* (12-01) /dev/console, where the other libraries' lines go and the PC's log reads them (was standard error).
	 * (12-29) Also emit via os_log so Wi-Fi syslog captures exact display mode transitions. */
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	size_t len = strlen(text);

	write(fd >= 0 ? fd : 2, text, len);
	if (fd >= 0) {
		close(fd);
	}
	if (len > 0) {
		char buf[256];
		size_t copy = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
		memcpy(buf, text, copy);
		buf[copy] = '\0';
		while (copy > 0 && buf[copy - 1] == '\n') {
			buf[--copy] = '\0';
		}
		os_log(OS_LOG_DEFAULT, "%{public}s", buf);
	}
}

/*
 * a method's type encoding without the offsets ("v40@0:8q16d24@?32" -> "v@:qd@?"); what is checked:
 * (mode, ramp duration, the block told of a new always-on brightness curve) and (mode, error)
 */
static bool
types_of(Method m, char *out, size_t size)
{
	const char *t = method_getTypeEncoding(m);
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 1 < size; t++) {
		if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return true;
}

/* the mode: an integer of either width */
static bool
is_integer(char c)
{
	return c == 'q' || c == 'Q' || c == 'i' || c == 'I';
}

/* the kernel's backlight: 0 dark, 1 lit, 2 dimmed (nothing happens where the kernel has none) */
static void
set_power(int power)
{
	sysctlbyname("hw.backlight.power", NULL, NULL, &power, sizeof(power));
	notify_post("com.ioshyper.backlight.changed");
}

/* what a display mode means for the panel:
 * r20 live log proved BLSHOSDisplayInterface passes CoreBrightness CBDisplayMode, NOT BLSBacklightDisplayMode:
 *   CB 0 = Off -> power 0 (dark)
 *   CB 1 = AlwaysOn (Active On -> Always On, useAlwaysOnBrightnessCurve:YES) -> power 2 (soft native AOD)
 *   CB 2 = HighLuminanceAlwaysOn -> power 2 (AOD high-luminance / transition)
 *   CB 3 = ActiveOn (Always On -> Active On, useAlwaysOnBrightnessCurve:NO) -> power 1 (full lit brightness)
 *   CB 4 = Dimmed -> power 2 (dimmed)
 * Calling NSStringFromBLSBacklightDisplayMode shifted the enum (1->"Off", 3->"ActiveDimmed"), turning AOD black
 * after 0.8s and clamping normal ActiveOn brightness to BL_DIMMED_MAX.
 * Boot-arg bl_mode_legacy=1 restores the old string-based lookup. */
static int
power_for(long long mode)
{
	char name[64] = "";
	CFStringRef text = mode_name ? mode_name(mode) : NULL;
	int power = -1;
	const char *cb_label = "Unknown";

	if (text != NULL && CFGetTypeID(text) == CFStringGetTypeID()) {
		CFStringGetCString(text, name, sizeof(name), kCFStringEncodingUTF8);
	}
	if (!mode_legacy) {
		switch (mode) {
		case 0:
			cb_label = "Off";
			power = 0;
			break;
		case 1:
			cb_label = "AlwaysOn";
			power = 2;
			break;
		case 2:
			cb_label = "HighLuminanceAlwaysOn";
			power = 2;
			break;
		case 3:
			cb_label = "ActiveOn";
			power = 1;
			break;
		case 4:
			cb_label = "Dimmed";
			power = 2;
			break;
		default:
			cb_label = "Other";
			power = 1;
			break;
		}
	} else if (name[0] != '\0') {
		cb_label = name;
		if (strstr(name, "Off") != NULL || strstr(name, "Blank") != NULL ||
		    strstr(name, "Sleep") != NULL || strstr(name, "None") != NULL) {
			power = 0;
		} else if (strstr(name, "AlwaysOn") != NULL || strstr(name, "Flipbook") != NULL ||
		           strstr(name, "Dim") != NULL || strstr(name, "InactiveOn") != NULL) {
			power = 2;
		} else if (strstr(name, "Active") != NULL || strstr(name, "On") != NULL) {
			power = 1;
		} else {
			power = 0;
		}
	}
	{
		static long long seen_modes[16];
		static unsigned nseen;
		bool is_new = false;
		bool found = false;
		for (unsigned i = 0; i < nseen; i++) {
			if (seen_modes[i] == mode) { found = true; break; }
		}
		if (!found && nseen < 16) {
			seen_modes[nseen++] = mode;
			is_new = true;
		}
		if (trace || is_new) {
			char line[192];

			snprintf(line, sizeof(line),
			    "hakios: SpringBoard: display mode %lld (cb=%s bls=%s legacy=%d): panel %s\n",
			    mode, cb_label, name[0] ? name : "?", mode_legacy ? 1 : 0,
			    power == 0 ? "dark" : power == 2 ? "dimmed" : power == 1 ? "lit" : "left alone");
			say(line);
		}
	}
	return power;
}

static bool mode_is_32;                 /* the methods take the mode as a 32-bit integer (their type says i or I) */
static volatile long transitions;       /* how many have begun: a ramp's end acts only if no other began since */

/*
 * The transition whose completion has not been told yet: at most one, the newest; touched on the main queue only.
 * Its interface is kept (retained) until it is told.
 */
static struct {
	id interface;
	long long mode;
	long number;                    /* its place in `transitions`; 0: none */
} pending;
static long begun;                      /* the newest transition the main queue has taken in */

static void
complete(id interface, long long mode)
{
	((complete_fn)objc_msgSend)(interface, complete_sel, mode, nil);
	CFRelease((CFTypeRef)interface);
}

/* (cleared before the interface is told: what it does then may begin the next transition) */
static void
complete_pending(void)
{
	id interface = pending.interface;

	if (pending.number == 0) {
		return;
	}
	pending.number = 0;
	pending.interface = nil;
	complete(interface, pending.mode);
}

static void
transition(id self, SEL selector, long long mode, double duration, id curve_changed)
{
	int power;
	long mine;

	if (mode_is_32) {
		mode = (int)mode;               /* (the upper half of the register is not the method's to read) */
	}
	power = power_for(mode);
	mine = __atomic_add_fetch(&transitions, 1, __ATOMIC_SEQ_CST);
	if (power > 0) {
		set_power(power);               /* lit or dimmed from the start of the ramp */
	}
	original_transition(self, selector, mode, duration, curve_changed);
	/* (the object kept until its transition has been told complete: a block of C does not keep it) */
	CFRetain((CFTypeRef)self);
	/*
	 * The one this replaces is told now, ahead of this one: the main queue runs this before the end of this one's
	 * ramp, which is put on it after. One that comes in behind a newer one (begun on another thread) is told at once.
	 */
	dispatch_async(dispatch_get_main_queue(), ^{
		if (mine < begun) {
			complete(self, mode);
			return;
		}
		begun = mine;
		complete_pending();
		pending.interface = self;
		pending.mode = mode;
		pending.number = mine;
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(duration * 1e9)),
	    dispatch_get_main_queue(), ^{
		if (pending.number != mine) {
			return;                 /* replaced, and told so when the next one began */
		}
		/*
		 * (dark once the ramp is over -- unless the display was turned on again meanwhile: an "off" whose ramp ends after
		 * an "on" would leave the panel dark with Darwin believing it lit)
		 */
		if (power == 0 && __atomic_load_n(&transitions, __ATOMIC_SEQ_CST) == mine) {
			set_power(0);
		}
		complete_pending();
	});
}

/* Darwin's function that names a display mode, by the names it has had */
static void
mode_name_init(void)
{
	static const char *const names[] = {
		"NSStringFromBLSBacklightDisplayMode", "NSStringFromBLSDisplayMode", "NSStringFromBLSHDisplayMode",
		"BLSBacklightDisplayModeDescription",
	};
	char arguments[1024], line[160];
	size_t size = sizeof(arguments);

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		arguments[sizeof(arguments) - 1] = '\0';
		trace = strstr(arguments, "bl_trace=1") != NULL;
		mode_legacy = strstr(arguments, "bl_mode_legacy=1") != NULL;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && mode_name == NULL; i++) {
		mode_name = (mode_name_fn)dlsym(RTLD_DEFAULT, names[i]);
		if (mode_name != NULL) {
			snprintf(line, sizeof(line), "hakios: SpringBoard: display modes named by %s: the panel follows them\n", names[i]);
			say(line);
		}
	}
	if (mode_name == NULL) {
		say("hakios: SpringBoard: no function that names a display mode: the panel does not follow them\n");
	}
}

/* (popsicle 2026-11-30) the idle timeout used to be +24h UNCONDITIONALLY -- the slow-boot panel-blackout
 * workaround, which also disabled auto-lock for good. Keep that hold only during a short boot grace (while
 * the UI is still coming up); after the grace ends, honor the real timeout so the phone auto-locks on
 * inactivity like a normal iPhone. */
static void reset_after_grace(void);
static bool boot_grace = true;
static double
timeout(id self, SEL selector, double base)
{
	double t = original_timeout(self, selector, base);

	if (t > 0 && boot_grace) {
		return t + 24 * 60 * 60;
	}
	return t;
}

static void
idle_timer_init(void)
{
	Class timer = objc_getClass("SBBacklightIdleTimer");
	Method m = timer ? class_getInstanceMethod(timer, sel_registerName("_effectiveTimeoutForBaseTimeout:")) : NULL;
	char types[32] = "?", line[160];

	if (m == NULL || !types_of(m, types, sizeof(types)) || strcmp(types, "d@:d") != 0) {
		snprintf(line, sizeof(line), "hakios: SpringBoard: no -[SBBacklightIdleTimer _effectiveTimeoutForBaseTimeout:] (%s); idle timer left alone\n", types);
		say(line);
		return;
	}
	/*
	 * (12-01) NO boot grace any more (the owner asked whether it was needed; it was the last thing in the way): its +24 h was
	 * worked into the timer while SpringBoard came up and stayed there -- the timer is not asked again when the grace ends, and
	 * 27's SBIdleTimerGlobalCoordinator has no +sharedInstance to reset it with. The real Auto-Lock timeout from the start.
	 */
	(void)timeout;
	(void)reset_after_grace;
	boot_grace = false;
	say("hakios: SpringBoard: idle timer left as iOS sets it (no boot grace): Auto-Lock is live\n");
}

/*
 * ---- (2026-12-01) the idle timer's resets: Enable Auto-Lock 1.3 (16.5, ~/port/tweaks/EnableAutoLock), built in ----
 * The screen never went off by itself (owner, 12-01): CommCenter does not run here, so SpringBoard's telephony manager keeps
 * seeing its "restart" (-[SBTelephonyManager _handleTelephonyDaemonRestart] -> updateCalls -> -updateSpringBoard), refreshes
 * the call state and, as for a call coming in, resets the idle timer -- about once a second on 16.5; the Auto-Lock countdown
 * never runs out. A reset that comes from inside -[SBTelephonyManager updateSpringBoard] (main thread) while no call exists
 * (no call counted, none incoming or outgoing) is dropped; every other reset (touches, buttons, notifications, a real call)
 * goes through. Logged: the first resets that pass with their reason, the first drops, the timer running out, and once a
 * minute the counts. When the boot grace ends the timer is reset once, so its timeout is worked out again without the +24 h.
 */
#include <pthread.h>

static unsigned telephony_depth;       /* > 0 while -[SBTelephonyManager updateSpringBoard] runs on the main thread */
static id telephony;                   /* that manager (SpringBoard keeps it for its whole life) */
static unsigned passed, dropped;

static bool
call_exists(id manager)
{
	SEL count = sel_registerName("callCount"), in = sel_registerName("incomingCallExists"),
	    out = sel_registerName("outgoingCallExists");

	if (manager == nil) return true;        /* (unknown: let it through) */
	if (class_respondsToSelector(object_getClass(manager), count) &&
	    ((unsigned long long (*)(id, SEL))objc_msgSend)(manager, count) > 0) return true;
	if (class_respondsToSelector(object_getClass(manager), in) && ((bool (*)(id, SEL))objc_msgSend)(manager, in)) return true;
	if (class_respondsToSelector(object_getClass(manager), out) && ((bool (*)(id, SEL))objc_msgSend)(manager, out)) return true;
	return false;
}

static void
say_reason(const char *what, id reason)
{
	char line[300], text[160] = "?";
	CFStringRef d = reason != nil ? CFCopyDescription((CFTypeRef)reason) : NULL;

	if (d != NULL) {
		CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
		CFRelease(d);
	}
	snprintf(line, sizeof(line), "hakios: SpringBoard: idle timer %s (reason %s)\n", what, text);
	say(line);
}

static bool
reset_allowed(id reason)
{
	if (telephony_depth > 0 && pthread_main_np() && !call_exists(telephony)) {
		if (dropped++ < 3) say_reason("reset from the telephony manager's refresh DROPPED (no call)", reason);
		return false;
	}
	if (passed++ < 8) say_reason("reset passed", reason);
	return true;
}

typedef void (*update_fn)(id, SEL);
static update_fn orig_update;
static void
my_update(id self, SEL _cmd)
{
	telephony = self;
	telephony_depth++;
	orig_update(self, _cmd);
	telephony_depth--;
}

typedef void (*reset_reason_fn)(id, SEL, id);
static reset_reason_fn orig_reset_reason;
static void my_reset_reason(id self, SEL _cmd, id reason) { if (reset_allowed(reason)) orig_reset_reason(self, _cmd, reason); }
typedef void (*reset_source_fn)(id, SEL, id, id);
static reset_source_fn orig_reset_source;
static void
my_reset_source(id self, SEL _cmd, id source, id reason)
{
	if (reset_allowed(reason)) orig_reset_source(self, _cmd, source, reason);
}
typedef void (*reset_ideal_fn)(id, SEL, double, id);
static reset_ideal_fn orig_reset_ideal;
static void
my_reset_ideal(id self, SEL _cmd, double at_least, id reason)
{
	if (reset_allowed(reason)) orig_reset_ideal(self, _cmd, at_least, reason);
}
typedef void (*expire_fn)(id, SEL, id);
static expire_fn orig_expire;
static void
my_expire(id self, SEL _cmd, id t)
{
	say("hakios: SpringBoard: the idle timer ran out: Auto-Lock\n");
	orig_expire(self, _cmd, t);
}

/* the method, if the class has it with these types (offsets left out); IMP kept in *orig */
static void
hook_typed(const char *cls, const char *name, const char *want, IMP mine, IMP *orig)
{
	Class c = objc_getClass(cls);
	Method m = c ? class_getInstanceMethod(c, sel_registerName(name)) : NULL;
	char types[48] = "?", line[220];

	if (m == NULL || !types_of(m, types, sizeof(types)) || strcmp(types, want) != 0) {
		snprintf(line, sizeof(line), "hakios: SpringBoard: -[%s %s] %s (%s): left alone\n", cls, name, m ? "has other types" : "missing",
		    types);
		say(line);
		return;
	}
	*orig = method_getImplementation(m);
	method_setImplementation(m, mine);
}

static void
idle_resets_init(void)
{
	hook_typed("SBTelephonyManager", "updateSpringBoard", "v@:", (IMP)my_update, (IMP *)&orig_update);
	hook_typed("SBIdleTimerGlobalCoordinator", "resetIdleTimerForReason:", "v@:@", (IMP)my_reset_reason, (IMP *)&orig_reset_reason);
	hook_typed("SBIdleTimerGlobalCoordinator", "resetIdleTimerIfNonConsecutiveSource:forReason:", "v@:@@", (IMP)my_reset_source,
	    (IMP *)&orig_reset_source);
	hook_typed("SBIdleTimerGlobalCoordinator", "resetIdleTimerIfCurrentIdealDurationAtLeast:forReason:", "v@:d@",
	    (IMP)my_reset_ideal, (IMP *)&orig_reset_ideal);
	hook_typed("SBIdleTimerPolicyAggregator", "idleTimerDidExpire:", "v@:@", (IMP)my_expire, (IMP *)&orig_expire);
	static dispatch_source_t t;
	t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), 60 * NSEC_PER_SEC, NSEC_PER_SEC);
	dispatch_source_set_event_handler(t, ^{
		static unsigned minutes;
		char line[160];
		if (minutes++ < 30) {
			snprintf(line, sizeof(line), "hakios: SpringBoard: idle timer resets so far: %u passed, %u dropped (telephony)\n",
			    passed, dropped);
			say(line);
		}
	});
	dispatch_resume(t);
	say("hakios: SpringBoard: idle timer resets from the telephony manager's refresh are dropped while there is no call\n");
}

/* after the boot grace: the timer reset once, its timeout worked out again (now without the +24 h) */
static void
reset_after_grace(void)
{
	Class c = objc_getClass("SBIdleTimerGlobalCoordinator");
	SEL shared = sel_registerName("sharedInstance"), reset = sel_registerName("resetIdleTimerForReason:");
	id coordinator = c && class_respondsToSelector(object_getClass((id)c), shared) ? ((id (*)(id, SEL))objc_msgSend)((id)c, shared) : nil;

	if (coordinator != nil && class_respondsToSelector(object_getClass(coordinator), reset)) {
		((void (*)(id, SEL, id))objc_msgSend)(coordinator, reset, (id)CFSTR("hakios: boot grace over"));
		say("hakios: SpringBoard: idle timer reset after the boot grace\n");
	}
}

/*
 * ---- (2026-12-29) Lock Screen double-tap to sleep / enter AOD ----
 * Hooks -[UIApplication sendEvent:] directly so it never misses CSCoverSheetViewController's
 * load timing and is never swallowed by Lock Screen scroll/poster gesture recognizers.
 * Only triggers when SBLockScreenManager reports locked (and Control Center is closed),
 * ignores top 70 pt / bottom 120 pt and interactive controls, and invokes the side-button
 * sleep path (-[SpringBoard _simulateLockButtonPress], falling back to SBLockScreenManager).
 */
typedef struct { double x, y; } hk_cgpoint_t;
typedef struct { double width, height; } hk_cgsize_t;
typedef struct { hk_cgpoint_t origin; hk_cgsize_t size; } hk_cgrect_t;

static double hk_last_dt_sleep;
static double hk_touch_began_ts;
static hk_cgpoint_t hk_touch_began_pt;
static bool hk_touch_candidate;
static double hk_prev_tap_ts;
static hk_cgpoint_t hk_prev_tap_pt;
static void (*orig_app_send_event)(id, SEL, id);

static bool
hk_is_ui_locked(void)
{
	Class lsm_cls = objc_getClass("SBLockScreenManager");
	if (lsm_cls == Nil) return false;
	SEL shared = sel_registerName("sharedInstance");
	if (!class_respondsToSelector(object_getClass((id)lsm_cls), shared)) return false;
	id lsm = ((id (*)(id, SEL))objc_msgSend)((id)lsm_cls, shared);
	if (lsm == nil) return false;
	bool locked = false;
	SEL is_locked = sel_registerName("isUILocked");
	if (class_respondsToSelector(object_getClass(lsm), is_locked) &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(lsm, is_locked)) {
		locked = true;
	} else {
		SEL is_vis = sel_registerName("isLockScreenVisible");
		if (class_respondsToSelector(object_getClass(lsm), is_vis) &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(lsm, is_vis)) {
			locked = true;
		}
	}
	if (!locked) return false;
	/* Do not trigger while Control Center is presented over the Lock Screen. */
	Class cc_cls = objc_getClass("SBControlCenterController");
	if (cc_cls != Nil && class_respondsToSelector(object_getClass((id)cc_cls), shared)) {
		id cc = ((id (*)(id, SEL))objc_msgSend)((id)cc_cls, shared);
		if (cc != nil) {
			SEL vis = sel_registerName("isVisible");
			SEL pres = sel_registerName("isPresented");
			if ((class_respondsToSelector(object_getClass(cc), vis) && ((BOOL (*)(id, SEL))objc_msgSend)(cc, vis)) ||
			    (class_respondsToSelector(object_getClass(cc), pres) && ((BOOL (*)(id, SEL))objc_msgSend)(cc, pres))) {
				return false;
			}
		}
	}
	return true;
}

static bool
hk_view_is_interactive(id view)
{
	Class ctrl_cls = objc_getClass("UIControl");
	Class tf_cls = objc_getClass("UITextField");
	Class tv_cls = objc_getClass("UITextView");
	id cur = view;
	for (int depth = 0; cur != nil && depth < 10; depth++) {
		Class c = object_getClass(cur);
		if (c == Nil) break;
		if ((ctrl_cls && ((BOOL (*)(id, SEL, Class))objc_msgSend)(cur, sel_registerName("isKindOfClass:"), ctrl_cls)) ||
		    (tf_cls && ((BOOL (*)(id, SEL, Class))objc_msgSend)(cur, sel_registerName("isKindOfClass:"), tf_cls)) ||
		    (tv_cls && ((BOOL (*)(id, SEL, Class))objc_msgSend)(cur, sel_registerName("isKindOfClass:"), tv_cls))) {
			return true;
		}
		const char *cname = class_getName(c);
		if (cname != NULL &&
		    (strstr(cname, "Button") != NULL || strstr(cname, "Passcode") != NULL ||
		     strstr(cname, "QuickAction") != NULL || strstr(cname, "Slider") != NULL ||
		     strstr(cname, "Platter") != NULL || strstr(cname, "Widget") != NULL ||
		     strstr(cname, "Media") != NULL || strstr(cname, "NowPlaying") != NULL ||
		     strstr(cname, "Complication") != NULL || strstr(cname, "Timer") != NULL ||
		     strstr(cname, "CollectionViewCell") != NULL || strstr(cname, "TableViewCell") != NULL)) {
			return true;
		}
		SEL sup_sel = sel_registerName("superview");
		cur = class_respondsToSelector(c, sup_sel) ? ((id (*)(id, SEL))objc_msgSend)(cur, sup_sel) : nil;
	}
	return false;
}

static void
hk_trigger_lock_sleep(void)
{
	Class app_cls = objc_getClass("UIApplication");
	id app = (app_cls && class_respondsToSelector(object_getClass((id)app_cls), sel_registerName("sharedApplication"))) ?
	    ((id (*)(id, SEL))objc_msgSend)((id)app_cls, sel_registerName("sharedApplication")) : nil;
	SEL sim_lock = sel_registerName("_simulateLockButtonPress");
	if (app != nil && class_respondsToSelector(object_getClass(app), sim_lock)) {
		say("hakios: SpringBoard: lockscreen double-tap -> _simulateLockButtonPress\n");
		((void (*)(id, SEL))objc_msgSend)(app, sim_lock);
		return;
	}
	SEL lock_sel = sel_registerName("lockButtonPress");
	if (app != nil && class_respondsToSelector(object_getClass(app), lock_sel)) {
		say("hakios: SpringBoard: lockscreen double-tap -> lockButtonPress\n");
		((void (*)(id, SEL))objc_msgSend)(app, lock_sel);
		return;
	}
	Class lsm_cls = objc_getClass("SBLockScreenManager");
	if (lsm_cls != Nil && class_respondsToSelector(object_getClass((id)lsm_cls), sel_registerName("sharedInstance"))) {
		id lsm = ((id (*)(id, SEL))objc_msgSend)((id)lsm_cls, sel_registerName("sharedInstance"));
		SEL lock_ui = sel_registerName("lockUIFromSource:withOptions:");
		if (lsm != nil && class_respondsToSelector(object_getClass(lsm), lock_ui)) {
			say("hakios: SpringBoard: lockscreen double-tap -> lockUIFromSource:1\n");
			((void (*)(id, SEL, int, id))objc_msgSend)(lsm, lock_ui, 1, nil);
			return;
		}
	}
	say("hakios: SpringBoard: lockscreen double-tap fired, but no lock-button selector found\n");
}

/* Settings > Xiaomi > Accessibility > Double tap to turn off screen when device is locked: off unless switched on (an iPhone does not do this) */
static bool
double_tap_wanted(void)
{
	static int token = -1;
	static bool on;
	int changed = 0;

	if (token == -1 && notify_register_check("com.redwood.edgetools/reload", &token) != NOTIFY_STATUS_OK) {
		token = -1;
		return false;
	}
	if (notify_check(token, &changed) == NOTIFY_STATUS_OK && changed) {     /* (the first time as well) */
		static UInt8 file[8192];
		int fd = open("/var/mobile/Library/Preferences/com.redwood.edgetools.plist", O_RDONLY | O_CLOEXEC);
		ssize_t n = fd >= 0 ? read(fd, file, sizeof(file)) : 0;

		on = false;
		if (fd >= 0) {
			close(fd);
		}
		CFDataRef data = n > 0 ? CFDataCreate(NULL, file, n) : NULL;
		CFPropertyListRef d = data != NULL ? CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
		if (d != NULL && CFGetTypeID(d) == CFDictionaryGetTypeID()) {
			CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)d, CFSTR("doubleTapSleep"));
			on = v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)v);
		}
		if (d != NULL) {
			CFRelease(d);
		}
		if (data != NULL) {
			CFRelease(data);
		}
	}
	return on;
}

static void
my_app_send_event(id self, SEL _cmd, id event)
{
	if (orig_app_send_event != NULL) {
		orig_app_send_event(self, _cmd, event);
	}
	if (event == nil || !double_tap_wanted() || !hk_is_ui_locked()) return;
	/* UIEventTypeTouches == 0 */
	SEL type_sel = sel_registerName("type");
	if (!class_respondsToSelector(object_getClass(event), type_sel)) return;
	if (((long (*)(id, SEL))objc_msgSend)(event, type_sel) != 0) return;

	SEL all_sel = sel_registerName("allTouches");
	if (!class_respondsToSelector(object_getClass(event), all_sel)) return;
	id touches = ((id (*)(id, SEL))objc_msgSend)(event, all_sel);
	if (touches == nil) return;
	unsigned long count = ((unsigned long (*)(id, SEL))objc_msgSend)(touches, sel_registerName("count"));
	if (count != 1) {
		hk_touch_candidate = false;
		return;
	}
	id touch = ((id (*)(id, SEL))objc_msgSend)(touches, sel_registerName("anyObject"));
	if (touch == nil) return;
	long phase = ((long (*)(id, SEL))objc_msgSend)(touch, sel_registerName("phase"));
	id win = ((id (*)(id, SEL))objc_msgSend)(touch, sel_registerName("window"));
	if (win == nil) return;
	hk_cgpoint_t pt = ((hk_cgpoint_t (*)(id, SEL, id))objc_msgSend)(touch, sel_registerName("locationInView:"), win);
	hk_cgrect_t b = ((hk_cgrect_t (*)(id, SEL))objc_msgSend)(win, sel_registerName("bounds"));
	double now = CFAbsoluteTimeGetCurrent();

	if (phase == 0) { /* UITouchPhaseBegan */
		hk_touch_candidate = false;
		if (b.size.height > 300.0 && (pt.y < 70.0 || pt.y > b.size.height - 120.0)) {
			return;
		}
		id hit_view = ((id (*)(id, SEL))objc_msgSend)(touch, sel_registerName("view"));
		if (hit_view != nil && hk_view_is_interactive(hit_view)) {
			return;
		}
		hk_touch_candidate = true;
		hk_touch_began_ts = now;
		hk_touch_began_pt = pt;
	} else if (phase == 1) { /* UITouchPhaseMoved */
		if (hk_touch_candidate) {
			double dx = pt.x - hk_touch_began_pt.x;
			double dy = pt.y - hk_touch_began_pt.y;
			if (dx * dx + dy * dy > 400.0) { /* > 20 pt */
				hk_touch_candidate = false;
			}
		}
	} else if (phase == 3) { /* UITouchPhaseEnded */
		if (!hk_touch_candidate) return;
		hk_touch_candidate = false;
		if (now - hk_touch_began_ts > 0.28) return;
		double dx = pt.x - hk_prev_tap_pt.x;
		double dy = pt.y - hk_prev_tap_pt.y;
		if (hk_prev_tap_ts > 0.0 && (now - hk_prev_tap_ts) < 0.38 && (dx * dx + dy * dy) < 2500.0) {
			hk_prev_tap_ts = 0.0;
			if (now - hk_last_dt_sleep >= 0.8) {
				hk_last_dt_sleep = now;
				hk_trigger_lock_sleep();
			}
		} else {
			hk_prev_tap_ts = now;
			hk_prev_tap_pt = pt;
		}
	} else if (phase == 4) { /* UITouchPhaseCancelled */
		hk_touch_candidate = false;
	}
}

static void
double_tap_sleep_init(void)
{
	hook_typed("UIApplication", "sendEvent:", "v@:@", (IMP)my_app_send_event, (IMP *)&orig_app_send_event);
	if (orig_app_send_event != NULL) {
		say("hakios: SpringBoard: lockscreen double-tap-to-sleep hook installed (UIApplication sendEvent:)\n");
	}
}

__attribute__((constructor)) static void
backlight_init(void)
{
	Class interface = objc_getClass("BLSHOSDisplayInterface");
	SEL transition_sel = sel_registerName("transitionToDisplayMode:withDuration:didChangeAlwaysOnBrightnessCurve:");
	Method m = interface ? class_getInstanceMethod(interface, transition_sel) : NULL;
	Method done;
	char types[32] = "?", done_types[32] = "?", line[256];

	idle_timer_init();
	idle_resets_init();
	double_tap_sleep_init();
	mode_name_init();
	complete_sel = sel_registerName("didCompleteTransitionToDisplayMode:withError:");
	done = interface ? class_getInstanceMethod(interface, complete_sel) : NULL;
	if (m == NULL || done == NULL) {
		say("hakios: SpringBoard: no BLSHOSDisplayInterface display mode methods; backlight left alone\n");
		return;
	}
	if (!types_of(m, types, sizeof(types)) || !types_of(done, done_types, sizeof(done_types)) ||
	    strcmp(types + 4, "d@?") != 0 || strncmp(types, "v@:", 3) != 0 || !is_integer(types[3]) ||
	    strlen(done_types) != 5 || strncmp(done_types, "v@:", 3) != 0 || !is_integer(done_types[3]) || done_types[4] != '@') {
		snprintf(line, sizeof(line), "hakios: SpringBoard: display mode methods are %s / %s; backlight left alone\n",
		    types, done_types);
		say(line);
		return;
	}
	mode_is_32 = types[3] == 'i' || types[3] == 'I';
	original_transition = (transition_fn)method_getImplementation(m);
	method_setImplementation(m, (IMP)transition);
	snprintf(line, sizeof(line), "hakios: SpringBoard: display mode changes complete after their ramp (%s)\n", types);
	say(line);
}
