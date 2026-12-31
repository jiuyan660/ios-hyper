/*
 * components/rear/sb_gallery.c, compiled into libhakios-sb.dylib (inj26.sh): Control Center's "Add a Control".
 *
 * iOS shows the controls under headings: its own (Sounds, Hearing Accessibility, ...) come from a list built into
 * ControlCenterUIServices, an app's under the app. A control of neither kind gets a heading of its own called
 * "SpringBoard". That was the case for
 *   - the port's own controls (Rear Display, HyperOS): both under one heading "Xiaomi" now, with the picture that
 *     Settings > Xiaomi has;
 *   - Apple's Noise Levels, which its InfoPlist.loctable calls "Headphone Levels" too, so that control seemed to be there
 *     twice (the real one is under Hearing Accessibility): not offered any more. One already in Control Center stays.
 * The sheet (SBHAddWidgetSheetViewController, the Home Screen's widgets use the same one) is handed its groups by the two
 * setters below. A sheet without these controls gets its groups unchanged. It shows copies of the groups, and
 * -[SBHApplicationWidgetCollection copyWithZone:] keeps a group's picture only when it has a colour behind it: ours is clear.
 * Lines on /dev/console: "gallery: ...".
 */
#ifndef HAKIOS_GALLERY_TEST     /* (workbench/sb_gallery_test.c brings its own) */
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define OURS_PREFIX	"com.ioshyper.controlcenter."
#define NOISE_LEVELS	"com.apple.accessibility.controlcenter.noiselevels"
#define OURS_GROUP	"com.ioshyper.controls"
#define OURS_PICTURE	"/hakios/share/port-icon/hyperos@3x.png"
#define MSG(ret, ...)	((ret (*)(__VA_ARGS__))objc_msgSend)

static void (*original_groups)(id, SEL, id);
static void (*original_custom)(id, SEL, id);

static void
say(const char *what, unsigned long count)
{
	char line[120];
	int n = snprintf(line, sizeof(line), "gallery: %s (%lu)\n", what, count);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);

	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

static id
get(id object, const char *selector)
{
	SEL s = sel_registerName(selector);

	return object != nil && MSG(BOOL, id, SEL, SEL)(object, sel_registerName("respondsToSelector:"), s) ? MSG(id, id, SEL)(object, s) : nil;
}

static unsigned long
count_of(id array)
{
	return array != nil ? MSG(unsigned long, id, SEL)(array, sel_registerName("count")) : 0;
}

static id
at(id array, unsigned long i)
{
	return MSG(id, id, SEL, unsigned long)(array, sel_registerName("objectAtIndex:"), i);
}

static void
add(id array, id object)
{
	MSG(void, id, SEL, id)(array, sel_registerName("addObject:"), object);
}

static id
new_array(void)
{
	return MSG(id, Class, SEL)(objc_getClass("NSMutableArray"), sel_registerName("array"));
}

static BOOL
is_ours(id control)
{
	id name = get(control, "moduleIdentifier");

	return name != nil && MSG(BOOL, id, SEL, id)(name, sel_registerName("hasPrefix:"), (id)CFSTR(OURS_PREFIX));
}

static BOOL
is_noise_levels(id control)
{
	id name = get(control, "moduleIdentifier");

	return name != nil && MSG(BOOL, id, SEL, id)(name, sel_registerName("isEqualToString:"), (id)CFSTR(NOISE_LEVELS));
}

/* the group with other controls: a copy, as iOS keeps the one it made */
static id
with_controls(id group, id controls)
{
	id copy = MSG(id, id, SEL)(group, sel_registerName("copy"));

	MSG(void, id, SEL, id)(copy, sel_registerName("setWidgetDescriptors:"), controls);
	return MSG(id, id, SEL)(copy, sel_registerName("autorelease"));
}

/* `groups` without the controls that `wanted` names, which go to `taken`; a group left empty goes too. */
static id
take(id groups, BOOL (*wanted)(id), id taken)
{
	id out = new_array();

	for (unsigned long i = 0; i < count_of(groups); i++) {
		id group = at(groups, i), controls = get(group, "widgetDescriptors"), rest = new_array();
		unsigned long before = count_of(taken);

		for (unsigned long j = 0; j < count_of(controls); j++) {
			add(wanted(at(controls, j)) ? taken : rest, at(controls, j));
		}
		if (count_of(taken) == before) {
			add(out, group);
		} else if (count_of(rest) != 0) {
			add(out, with_controls(group, rest));
		}
	}
	return out;
}

static BOOL
in_chinese(void)
{
	CFArrayRef languages = CFLocaleCopyPreferredLanguages();
	BOOL yes = languages != NULL && CFArrayGetCount(languages) > 0 && CFStringHasPrefix(CFArrayGetValueAtIndex(languages, 0), CFSTR("zh"));

	if (languages != NULL) {
		CFRelease(languages);
	}
	return yes;
}

static id
our_picture(void)
{
	return MSG(id, Class, SEL, id)(objc_getClass("UIImage"), sel_registerName("imageWithContentsOfFile:"), (id)CFSTR(OURS_PICTURE));
}

static id
our_group(id controls)
{
	id title = (id)(in_chinese() ? CFSTR("小米") : CFSTR("Xiaomi"));
	id group = MSG(id, Class, SEL)(objc_getClass("SBHApplicationWidgetCollection"), sel_registerName("alloc"));

	group = MSG(id, id, SEL, id, id, id, id, id, id)(group,
	    sel_registerName("initWithCustomImage:iconBackgroundColor:displayName:galleryItems:vendorName:uniqueIdentifier:"),
	    our_picture(), MSG(id, Class, SEL)(objc_getClass("UIColor"), sel_registerName("clearColor")), title, controls, title, (id)CFSTR(OURS_GROUP));
	return group != nil ? MSG(id, id, SEL)(group, sel_registerName("autorelease")) : nil;
}

/* at its place in the alphabet, as iOS sorts the groups */
static void
put_sorted(id groups, id group)
{
	id title = get(group, "displayName");
	unsigned long i = 0;

	while (i < count_of(groups)) {
		id other = get(at(groups, i), "displayName");

		if (other != nil && MSG(long, id, SEL, id)(other, sel_registerName("localizedStandardCompare:"), title) > 0) {
			break;
		}
		i++;
	}
	MSG(void, id, SEL, id, unsigned long)(groups, sel_registerName("insertObject:atIndex:"), group, i);
}

static id
arranged(id groups)
{
	id ours = new_array(), noise = new_array(), out = take(groups, is_noise_levels, noise), rest, group;

	if (count_of(noise) != 0) {
		say("Noise Levels not offered", count_of(noise));
		groups = out;
	}
	rest = take(groups, is_ours, ours);
	if (count_of(ours) != 0 && (group = our_group(ours)) != nil) {
		put_sorted(rest, group);
		say("the port's controls under one heading", count_of(ours));
		groups = rest;
	}
	return groups;
}

/* does the copy that the sheet shows have the picture? (a line, once) */
static void
look(id shown)
{
	static BOOL said;

	for (unsigned long i = 0; !said && i < count_of(shown); i++) {
		id name = get(at(shown, i), "uniqueIdentifier");

		if (name != nil && MSG(BOOL, id, SEL, id)(name, sel_registerName("isEqual:"), (id)CFSTR(OURS_GROUP))) {
			said = YES;
			say("the heading's picture is in iOS's copy", get(at(shown, i), "customImage") != nil);
		}
	}
}

/* the apps' groups */
static void
my_groups(id self, SEL _cmd, id groups)
{
	original_groups(self, _cmd, arranged(groups));
	look(get(self, "favoredApplicationWidgetCollections"));
}

/* iOS's own headings */
static void
my_custom(id self, SEL _cmd, id groups)
{
	original_custom(self, _cmd, arranged(groups));
}

__attribute__((constructor))
static void
hakios_sb_gallery_init(void)
{
	Class sheet, group;
	Method groups, custom;

	if (strcmp(getprogname(), "SpringBoard") != 0) {
		return;
	}
	sheet = objc_getClass("SBHAddWidgetSheetViewController");
	group = objc_getClass("SBHApplicationWidgetCollection");
	groups = sheet != Nil ? class_getInstanceMethod(sheet, sel_registerName("setApplicationWidgetCollections:")) : NULL;
	custom = sheet != Nil ? class_getInstanceMethod(sheet, sel_registerName("setCustomApplicationWidgetCollections:")) : NULL;
	if (group == Nil || groups == NULL || custom == NULL ||
	    !class_respondsToSelector(group, sel_registerName("setWidgetDescriptors:")) ||
	    !class_respondsToSelector(group, sel_registerName("copyWithZone:")) ||
	    !class_respondsToSelector(group, sel_registerName("initWithCustomImage:iconBackgroundColor:displayName:galleryItems:vendorName:uniqueIdentifier:"))) {
		say("another iOS: its headings are left as they are", 0);
		return;
	}
	original_groups = (void (*)(id, SEL, id))method_getImplementation(groups);
	original_custom = (void (*)(id, SEL, id))method_getImplementation(custom);
	method_setImplementation(groups, (IMP)my_groups);
	method_setImplementation(custom, (IMP)my_custom);
}
