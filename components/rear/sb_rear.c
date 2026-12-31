/*
 * (iOS 27 port, draft 2026-11-24) components/rear/sb_rear.c, compiled into libhakios-sb.dylib (inj26.sh, beside
 * components/flashlight/sb_flashlight.c). Port of 16.5's inject_sb.c rear_cc_module(): the Rear Display button
 * (com.ioshyper.controlcenter.rear, components/rear/rear_module.m) put among Control Center's controls, after the Flashlight.
 *
 * Differences from 16.5: /private/var persists on 27, so this is done ONCE (key "ccAdded" in com.ioshyper.rear.plist) and a
 * user who removes the button keeps it removed; only where the kernel has the rear screen (kern.hakios.rear_power exists);
 * a few seconds after SpringBoard starts (Control Center's settings provider is made lazily).
 * TO VERIFY on 27: iOS 18+'s Control Center is a paged grid -- CCSModuleSettingsProvider's ordered list still exists
 * (syms27: orderedUserEnabledModuleIdentifiers, setAndSaveOrderedUserEnabledModuleIdentifiers:) but may not place a new
 * module on the grid; if the button does not show, the user adds it once in Control Center's edit mode ("Add a Control"),
 * which persists, and this file can go.
 * Lines on /dev/console: "rear-cc: ...".
 */
#include <errno.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <limits.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <notify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rear_glyph.h"

#define REAR_MODULE      "com.ioshyper.controlcenter.rear"
#define REAR_PREFS       "/var/mobile/Library/Preferences/com.ioshyper.rear.plist"
#define HYPEROS_MODULE   "com.ioshyper.controlcenter.hyperos"
#define HYPEROS_CC_PREFS "/var/mobile/Library/Preferences/com.ioshyper.hyperos_cc.plist"
#define HYPEROS_CC_DIR   "/hakios/lib/ControlCenter/Bundles"
#define HYPEROS_CC_BNDL  "/hakios/lib/ControlCenter/Bundles/HyperOSModule.bundle"
#define HYPEROS_REBOOT   "/hakios/bin/hakios-reboot-hyperos"
#define REAR_STYLE_FILE  "/var/mobile/Library/Preferences/com.ioshyper.rear.style"
#define REAR_OPTIONS    "/var/mobile/Library/Preferences/com.ioshyper.rear.options.plist"
#define REAR_NOTE       "/var/mobile/Library/Caches/com.ioshyper.rear.note.plist"
#define MSG(ret, ...)   ((ret (*)(__VA_ARGS__))objc_msgSend)

static void
rc_say(const char *format, ...)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "rear-cc: ");
	va_list ap;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* the prefs dictionary (the module and reard share it), mutable; NULL on failure */
static id
prefs_load(void)
{
	Class dict = objc_getClass("NSMutableDictionary");
	id path = (id)CFSTR(REAR_PREFS);
	id d = MSG(id, Class, SEL, id)(dict, sel_registerName("dictionaryWithContentsOfFile:"), path);

	return d != nil ? d : MSG(id, Class, SEL)(dict, sel_registerName("dictionary"));
}

static void
rear_cc_module(void)
{
	Class cls = objc_getClass("CCSModuleSettingsProvider");
	id provider = cls ? MSG(id, Class, SEL)(cls, sel_registerName("sharedProvider")) : nil;
	id ours = (id)CFSTR(REAR_MODULE), flashlight = (id)CFSTR("com.apple.control-center.FlashlightModule");
	id prefs = prefs_load(), key = (id)CFSTR("ccAdded"), list, changed;
	unsigned long at;

	if (MSG(id, id, SEL, id)(prefs, sel_registerName("objectForKey:"), key) != nil) {
		return;                 /* (done once already: the user's arrangement is theirs) */
	}
	if (provider == nil) {
		rc_say("no CCSModuleSettingsProvider: the button is not added");
		return;
	}
	list = MSG(id, id, SEL)(provider, sel_registerName("orderedUserEnabledModuleIdentifiers"));
	if (list == nil) {
		rc_say("no ordered module list");
		return;
	}
	if (!MSG(BOOL, id, SEL, id)(list, sel_registerName("containsObject:"), ours)) {
		changed = MSG(id, id, SEL)(list, sel_registerName("mutableCopy"));
		at = MSG(unsigned long, id, SEL, id)(list, sel_registerName("indexOfObject:"), flashlight);
		at = at == (unsigned long)LONG_MAX ? MSG(unsigned long, id, SEL)(list, sel_registerName("count")) : at + 1;
		MSG(void, id, SEL, id, unsigned long)(changed, sel_registerName("insertObject:atIndex:"), ours, at);
		MSG(void, id, SEL, id)(provider, sel_registerName("setAndSaveOrderedUserEnabledModuleIdentifiers:"), changed);
		MSG(void, id, SEL)(changed, sel_registerName("release"));
		rc_say("the Rear Display button added to Control Center (place %lu)", at);
	}
	MSG(void, id, SEL, id, id)(prefs, sel_registerName("setObject:forKey:"), (id)kCFBooleanTrue, key);
	MSG(BOOL, id, SEL, id, BOOL)(prefs, sel_registerName("writeToFile:atomically:"), (id)CFSTR(REAR_PREFS), YES);
}

static int
kernel_has_rear(void)
{
	int v;
	size_t n = sizeof(v);

	return sysctlbyname("kern.hakios.rear_power", &v, &n, NULL, 0) == 0;
}

/* ---- Control Center HyperOS switch module: dynamic repository discovery (works without system27.apfs rebuild) ---- */

static id (*orig_cc_default_dirs)(id, SEL);
static id (*orig_cc_allowed_list)(id, SEL);

static id
my_cc_default_dirs(id self, SEL _cmd)
{
	id base = orig_cc_default_dirs ? orig_cc_default_dirs(self, _cmd) : nil;
	struct stat st;
	if (stat(HYPEROS_CC_BNDL, &st) != 0 || !S_ISDIR(st.st_mode)) {
		return base;
	}
	Class arrCls = objc_getClass("NSMutableArray");
	Class urlCls = objc_getClass("NSURL");
	if (arrCls == Nil || urlCls == Nil) {
		return base;
	}
	id out = base != nil
	    ? MSG(id, Class, SEL, id)(arrCls, sel_registerName("arrayWithArray:"), base)
	    : MSG(id, Class, SEL)(arrCls, sel_registerName("array"));
	id url = MSG(id, Class, SEL, id, BOOL)(urlCls, sel_registerName("fileURLWithPath:isDirectory:"),
	    (id)CFSTR(HYPEROS_CC_DIR), YES);
	if (url != nil && !MSG(BOOL, id, SEL, id)(out, sel_registerName("containsObject:"), url)) {
		MSG(void, id, SEL, id)(out, sel_registerName("addObject:"), url);
	}
	return out;
}

static id
my_cc_allowed_list(id self, SEL _cmd)
{
	id base = orig_cc_allowed_list ? orig_cc_allowed_list(self, _cmd) : nil;
	struct stat st;
	if (stat(HYPEROS_CC_BNDL, &st) != 0 || !S_ISDIR(st.st_mode)) {
		return base;
	}
	id modId = (id)CFSTR(HYPEROS_MODULE);
	if (base == nil) {
		Class setCls = objc_getClass("NSSet");
		return setCls ? MSG(id, Class, SEL, id)(setCls, sel_registerName("setWithObject:"), modId) : nil;
	}
	if (MSG(BOOL, id, SEL, id)(base, sel_registerName("containsObject:"), modId)) {
		return base;
	}
	return MSG(id, id, SEL, id)(base, sel_registerName("setByAddingObject:"), modId);
}

static void
install_hyperos_cc_repo_hooks(void)
{
	Class repo = objc_getClass("CCSModuleRepository");
	if (repo == Nil) {
		return;
	}
	Method m_dirs = class_getClassMethod(repo, sel_registerName("_defaultModuleDirectories"));
	if (m_dirs != NULL && orig_cc_default_dirs == NULL) {
		orig_cc_default_dirs = (id (*)(id, SEL))method_setImplementation(m_dirs, (IMP)my_cc_default_dirs);
	}
	Method m_allow = class_getClassMethod(repo, sel_registerName("_defaultModuleIdentifierAllowedList"));
	if (m_allow != NULL && orig_cc_allowed_list == NULL) {
		orig_cc_allowed_list = (id (*)(id, SEL))method_setImplementation(m_allow, (IMP)my_cc_allowed_list);
	}
	rc_say("hyperos-cc repo hooks: dirs=%s allow=%s",
	    orig_cc_default_dirs ? "ok" : "miss", orig_cc_allowed_list ? "ok" : "miss");
}

static void
hyperos_cc_module(void)
{
	struct stat st;
	if (stat(HYPEROS_CC_BNDL, &st) != 0 || !S_ISDIR(st.st_mode) || access(HYPEROS_REBOOT, X_OK) != 0) {
		return;
	}
	Class dictCls = objc_getClass("NSMutableDictionary");
	id path = (id)CFSTR(HYPEROS_CC_PREFS);
	id prefs = MSG(id, Class, SEL, id)(dictCls, sel_registerName("dictionaryWithContentsOfFile:"), path);
	if (prefs == nil) {
		prefs = MSG(id, Class, SEL)(dictCls, sel_registerName("dictionary"));
	}
	id key = (id)CFSTR("ccAdded");
	if (MSG(id, id, SEL, id)(prefs, sel_registerName("objectForKey:"), key) != nil) {
		return; /* respect user's arrangement once added */
	}
	Class cls = objc_getClass("CCSModuleSettingsProvider");
	id provider = cls ? MSG(id, Class, SEL)(cls, sel_registerName("sharedProvider")) : nil;
	if (provider == nil) {
		return;
	}
	id list = MSG(id, id, SEL)(provider, sel_registerName("orderedUserEnabledModuleIdentifiers"));
	if (list == nil) {
		return;
	}
	id ours = (id)CFSTR(HYPEROS_MODULE);
	if (!MSG(BOOL, id, SEL, id)(list, sel_registerName("containsObject:"), ours)) {
		id changed = MSG(id, id, SEL)(list, sel_registerName("mutableCopy"));
		unsigned long at = MSG(unsigned long, id, SEL)(list, sel_registerName("count"));
		MSG(void, id, SEL, id, unsigned long)(changed, sel_registerName("insertObject:atIndex:"), ours, at);
		MSG(void, id, SEL, id)(provider, sel_registerName("setAndSaveOrderedUserEnabledModuleIdentifiers:"), changed);
		MSG(void, id, SEL)(changed, sel_registerName("release"));
		rc_say("the HyperOS switch button added to Control Center (place %lu)", at);
	}
	MSG(void, id, SEL, id, id)(prefs, sel_registerName("setObject:forKey:"), (id)kCFBooleanTrue, key);
	MSG(BOOL, id, SEL, id, BOOL)(prefs, sel_registerName("writeToFile:atomically:"), path, YES);
}

static void
sync_ui_style(void)
{
	static int last_style = -1;
	long style = 0; /* 0 unspecified, 1 light, 2 dark */
	SEL resp = sel_registerName("respondsToSelector:");
	SEL tcSel = sel_registerName("traitCollection");
	SEL uisSel = sel_registerName("userInterfaceStyle");

	Class appCls = objc_getClass("UIApplication");
	id app = appCls ? MSG(id, Class, SEL)(appCls, sel_registerName("sharedApplication")) : nil;
	id scenes = app && MSG(BOOL, id, SEL, SEL)(app, resp, sel_registerName("connectedScenes"))
	    ? MSG(id, id, SEL)(app, sel_registerName("connectedScenes")) : nil;
	if (scenes) {
		id arr = MSG(id, id, SEL)(scenes, sel_registerName("allObjects"));
		unsigned long n = arr ? MSG(unsigned long, id, SEL)(arr, sel_registerName("count")) : 0;
		for (unsigned long i = 0; i < n && style == 0; i++) {
			id sc = MSG(id, id, SEL, unsigned long)(arr, sel_registerName("objectAtIndex:"), i);
			id wins = sc && MSG(BOOL, id, SEL, SEL)(sc, resp, sel_registerName("windows"))
			    ? MSG(id, id, SEL)(sc, sel_registerName("windows")) : nil;
			unsigned long wn = wins ? MSG(unsigned long, id, SEL)(wins, sel_registerName("count")) : 0;
			for (unsigned long j = 0; j < wn && style == 0; j++) {
				id w = MSG(id, id, SEL, unsigned long)(wins, sel_registerName("objectAtIndex:"), j);
				id tc = w && MSG(BOOL, id, SEL, SEL)(w, resp, tcSel) ? MSG(id, id, SEL)(w, tcSel) : nil;
				if (tc && MSG(BOOL, id, SEL, SEL)(tc, resp, uisSel)) {
					style = MSG(long, id, SEL)(tc, uisSel);
				}
			}
		}
	}
	if (style == 0) {
		Class scrCls = objc_getClass("UIScreen");
		id scr = scrCls ? MSG(id, Class, SEL)(scrCls, sel_registerName("mainScreen")) : nil;
		id tc = scr && MSG(BOOL, id, SEL, SEL)(scr, resp, tcSel) ? MSG(id, id, SEL)(scr, tcSel) : nil;
		if (tc && MSG(BOOL, id, SEL, SEL)(tc, resp, uisSel)) {
			style = MSG(long, id, SEL)(tc, uisSel);
		}
	}
	if ((style == 1 || style == 2) && (int)style != last_style) {
		last_style = (int)style;
		int fd = open(REAR_STYLE_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			const char *txt = (style == 2) ? "dark\n" : "light\n";
			write(fd, txt, strlen(txt));
			close(fd);
			rc_say("synced UI style -> %s", style == 2 ? "dark" : "light");
		}
	}
}

static void
start_style_sync(void)
{
	static dispatch_source_t t;
	sync_ui_style();
	t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), 2 * NSEC_PER_SEC, 500 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(t, ^{ sync_ui_style(); });
	dispatch_resume(t);
}

/* ---- Settings > Xiaomi > Rear Display > Notifications: what arrives while the phone is locked, for reard to show ----
 * Off unless turned on. The text goes along only where the app's previews are shown always (else the app's name alone), in a
 * file of the user's own that reard deletes as it reads it. */

static void (*original_post)(id, SEL, id);

static BOOL
answers(id object, const char *selector)
{
	return object != nil && MSG(BOOL, id, SEL, SEL)(object, sel_registerName("respondsToSelector:"), sel_registerName(selector));
}

static id
ask(id object, const char *selector)
{
	return answers(object, selector) ? MSG(id, id, SEL)(object, sel_registerName(selector)) : nil;
}

static BOOL
is_locked(void)
{
	id manager = ask((id)objc_getClass("SBLockScreenManager"), "sharedInstance");

	return answers(manager, "isUILocked") && MSG(BOOL, id, SEL)(manager, sel_registerName("isUILocked"));
}

static void
put(id dict, CFStringRef key, id value)
{
	Class string = objc_getClass("NSString");

	if (value != nil && MSG(BOOL, id, SEL, Class)(value, sel_registerName("isKindOfClass:"), string)) {
		MSG(void, id, SEL, id, id)(dict, sel_registerName("setObject:forKey:"), value, (id)key);
	}
}

static void
rear_note(id request)
{
	Class dicts = objc_getClass("NSMutableDictionary");
	id chosen = MSG(id, Class, SEL, id)(dicts, sel_registerName("dictionaryWithContentsOfFile:"), (id)CFSTR(REAR_OPTIONS));
	id on = chosen != nil ? MSG(id, id, SEL, id)(chosen, sel_registerName("objectForKey:"), (id)CFSTR("notifications")) : nil;
	id content, options, note, name, when = ask(request, "timestamp");
	mode_t mask;
	BOOL kept;

	if (!answers(on, "boolValue") || !MSG(BOOL, id, SEL)(on, sel_registerName("boolValue")) || !is_locked()) {
		return;
	}
	/* (the ones put back after a restart are old) */
	if (answers(when, "timeIntervalSinceNow") && MSG(double, id, SEL)(when, sel_registerName("timeIntervalSinceNow")) < -20.0) {
		return;
	}
	content = ask(request, "content");
	options = ask(request, "options");
	if (content == nil || (answers(options, "canTurnOnDisplay") && !MSG(BOOL, id, SEL)(options, sel_registerName("canTurnOnDisplay")))) {
		return;                 /* (quiet ones do not light the front screen either) */
	}
	note = MSG(id, Class, SEL)(dicts, sel_registerName("dictionary"));
	name = ask(content, "customHeader");
	put(note, CFSTR("app"), name != nil ? name : ask(content, "defaultHeader"));
	put(note, CFSTR("bundle"), ask(request, "topLevelSectionIdentifier"));
	if (answers(options, "contentPreviewSetting") && MSG(long, id, SEL)(options, sel_registerName("contentPreviewSetting")) == 0) {
		put(note, CFSTR("title"), ask(content, "title"));
		put(note, CFSTR("message"), ask(content, "message"));
	}
	mask = umask(077);
	kept = MSG(BOOL, id, SEL, id, BOOL)(note, sel_registerName("writeToFile:atomically:"), (id)CFSTR(REAR_NOTE), YES);
	chmod(REAR_NOTE, 0600);
	umask(mask);
	if (kept) {
		notify_post("com.ioshyper.rear.note");
	}
}

static void
my_post(id self, SEL selector, id request)
{
	original_post(self, selector, request);
	rear_note(request);
}

static void
watch_notifications(void)
{
	Class cls = objc_getClass("NCNotificationDispatcher");
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel_registerName("postNotificationWithRequest:")) : NULL;

	if (m == NULL) {
		rc_say("no NCNotificationDispatcher: no notifications on the rear screen");
		return;
	}
	original_post = (void (*)(id, SEL, id))method_getImplementation(m);
	method_setImplementation(m, (IMP)my_post);
}

/* ---- the button's picture ----
 * The button itself comes with the system image, which an update of ours does not write: a new picture is given to it here. */

static void (*original_glyph[2])(id, SEL, id);

static id
our_glyph(id button, id theirs)
{
	const double scale = 3;
	CGImageRef drawn;
	id image;

	if (theirs == nil || strcmp(object_getClassName(button), "HKRearViewController") != 0 || (drawn = rear_glyph_image(scale)) == NULL) {
		return theirs;
	}
	image = MSG(id, Class, SEL, CGImageRef, double, long)(objc_getClass("UIImage"), sel_registerName("imageWithCGImage:scale:orientation:"), drawn, scale, 0);
	CGImageRelease(drawn);
	image = MSG(id, id, SEL, long)(image, sel_registerName("imageWithRenderingMode:"), 2 /* a template */);
	return image != nil ? image : theirs;
}

static void
my_glyph(id self, SEL selector, id image)
{
	original_glyph[0](self, selector, our_glyph(self, image));
}

static void
my_selected_glyph(id self, SEL selector, id image)
{
	original_glyph[1](self, selector, our_glyph(self, image));
}

static BOOL
draw_the_button(void)
{
	Class cls = objc_getClass("CCUIButtonModuleViewController");
	Method off = cls != Nil ? class_getInstanceMethod(cls, sel_registerName("setGlyphImage:")) : NULL;
	Method on = cls != Nil ? class_getInstanceMethod(cls, sel_registerName("setSelectedGlyphImage:")) : NULL;

	if (off == NULL || on == NULL) {
		return NO;
	}
	original_glyph[0] = (void (*)(id, SEL, id))method_getImplementation(off);
	original_glyph[1] = (void (*)(id, SEL, id))method_getImplementation(on);
	method_setImplementation(off, (IMP)my_glyph);
	method_setImplementation(on, (IMP)my_selected_glyph);
	return YES;
}

/* The applications that may use JIT, as Settings > Xiaomi > JIT left them: the kernel's list is empty after every start */
#define JIT_FILE        "/var/mobile/Library/Preferences/com.ioshyper.jit-apps"

static void
send_jit_apps(void)
{
	char list[2048];
	int fd = open(JIT_FILE, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0) {
		return;
	}
	n = read(fd, list, sizeof(list) - 1);
	close(fd);
	if (n <= 0) {
		return;
	}
	list[n] = 0;
	rc_say("JIT list to the kernel: %s", sysctlbyname("kern.hakios.jit_apps", NULL, NULL, list, (size_t)n + 1) == 0 ? "ok" : strerror(errno));
}

__attribute__((constructor))
static void
hakios_sb_rear_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0) {
		return;
	}
	send_jit_apps();                        /* (before the first application can be opened) */
	install_hyperos_cc_repo_hooks();
	BOOL drawn = draw_the_button();         /* (before Control Center makes its buttons) */
	/* (never at constructor time: SpringBoard's frameworks are not up yet; 16.5 did it from its own init, later) */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		install_hyperos_cc_repo_hooks();
		rc_say("the button's picture: %s", drawn || draw_the_button() ? "ours" : "no CCUIButtonModuleViewController");
		hyperos_cc_module();
		if (kernel_has_rear()) {
			rear_cc_module();
			start_style_sync();
			watch_notifications();
		}
	});
}
