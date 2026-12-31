/*
 * components/rear/sb_gallery.c on the host: which heading each control of "Add a Control" ends up under. The few
 * Objective-C classes it uses are stood in for by one C struct and an objc_msgSend that knows the selectors it sends.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct object { char kind; const char *text, *unique; struct object *controls, *image, *color, *list[64]; unsigned long n; };
typedef struct object *id;
typedef id Class;
typedef const char *SEL;
typedef void *IMP;
typedef struct method { IMP imp; } *Method;
typedef signed char BOOL;
typedef id CFArrayRef;
#define YES 1
#define NO 0
#define nil ((id)0)
#define Nil ((Class)0)
#define CFSTR(s) text(s)
#define getprogname() "SpringBoard"

/* (the stand-ins are never freed) */
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_leaks=0"; }

static const char *language = "en-GB";
static struct method set_groups, set_custom;
static id shown_groups, shown_custom;

static id make(char kind) { id o = calloc(1, sizeof(*o)); o->kind = kind; return o; }
static id text(const char *s) { id o = make('s'); o->text = s; return o; }
static id CFLocaleCopyPreferredLanguages(void) { id a = make('a'); a->list[a->n++] = text(language); return a; }
static long CFArrayGetCount(id a) { return (long)a->n; }
static id CFArrayGetValueAtIndex(id a, long i) { return a->list[i]; }
static BOOL CFStringHasPrefix(id s, id p) { return !strncmp(s->text, p->text, strlen(p->text)); }
static void CFRelease(id o) { (void)o; }
static SEL sel_registerName(const char *s) { return s; }
static Class objc_getClass(const char *s) { return text(s); }
static Method class_getInstanceMethod(Class c, SEL s) { (void)c; return strstr(s, "Custom") ? &set_custom : &set_groups; }
static BOOL class_respondsToSelector(Class c, SEL s) { (void)c, (void)s; return YES; }
static IMP method_getImplementation(Method m) { return m->imp; }
static void method_setImplementation(Method m, IMP i) { m->imp = i; }

static id
objc_msgSend(id o, SEL s, id a, id b, id c, id d, id e, id f)
{
	unsigned long i = (unsigned long)a;
	id r;

#define IS(name) (!strcmp(s, name))
	(void)b, (void)e;
	if (o == nil) return nil;
	if (IS("respondsToSelector:")) {
		SEL q = (SEL)a;
		if (!strcmp(q, "moduleIdentifier")) return (id)(long)(o->kind == 'm');
		return (id)1;
	}
	if (IS("array")) return make('a');
	if (IS("alloc") || IS("autorelease")) return o->kind == 's' ? make('g') : o;
	if (IS("count")) return (id)o->n;
	if (IS("objectAtIndex:")) { assert(i < o->n); return o->list[i]; }
	if (IS("addObject:")) { assert(a); o->list[o->n++] = a; return nil; }
	if (IS("addObjectsFromArray:")) { for (i = 0; i < a->n; i++) o->list[o->n++] = a->list[i]; return nil; }
	if (IS("insertObject:atIndex:")) {
		i = (unsigned long)b; assert(i <= o->n);
		memmove(o->list + i + 1, o->list + i, (o->n++ - i) * sizeof(id)); o->list[i] = a; return nil;
	}
	if (IS("replaceObjectAtIndex:withObject:")) { assert(i < o->n); o->list[i] = b; return nil; }
	if (IS("removeObjectAtIndex:")) { assert(i < o->n); o->n--; memmove(o->list + i, o->list + i + 1, (o->n - i) * sizeof(id)); return nil; }
	if (IS("moduleIdentifier")) return text(o->text);
	if (IS("hasPrefix:")) return (id)(long)CFStringHasPrefix(o, a);
	if (IS("isEqualToString:") || IS("isEqual:")) return (id)(long)(o == a || (o->kind == 's' && a->kind == 's' && !strcmp(o->text, a->text)));
	if (IS("localizedStandardCompare:")) return (id)(long)strcmp(o->text, a->text);
	if (IS("widgetDescriptors")) return o->controls;
	if (IS("setWidgetDescriptors:")) { o->controls = a; return nil; }
	if (IS("displayName")) return text(o->text);
	/* (iOS 27's -copyWithZone: only a picture with a colour behind it is copied with the group) */
	if (IS("copy")) { r = make('g'); *r = *o; if (!o->color) r->image = nil; return r; }
	if (IS("customImage")) return o->image;
	if (IS("clearColor")) return make('k');
	if (IS("imageWithContentsOfFile:")) return make('b');
	if (IS("uniqueIdentifier")) return o->unique ? text(o->unique) : nil;
	if (IS("favoredApplicationWidgetCollections")) return shown_groups;
	if (strstr(s, "initWithCustomImage:")) { assert(a); o->image = a; o->color = b; o->text = c->text; o->controls = d; o->unique = f->text; return o; }
	printf("unknown selector %s\n", s);
	abort();
}

#define HAKIOS_GALLERY_TEST 1
#include "../components/rear/sb_gallery.c"

static id given;

/* the sheet shows copies of the groups it is given (-_splitApplicationWidgetCollections) */
static void
their_groups(id self, SEL s, id g)
{
	(void)self, (void)s;
	given = g;
	shown_groups = make('a');
	for (unsigned long i = 0; i < g->n; i++) shown_groups->list[shown_groups->n++] = objc_msgSend(g->list[i], "copy", nil, nil, nil, nil, nil, nil);
}

static void their_custom(id self, SEL s, id g) { (void)self, (void)s; shown_custom = g; }

static id
group(const char *title, const char *type, const char *first, const char *second)
{
	id g = make('g'), m;
	g->text = title; (void)type; g->controls = make('a');
	for (int i = 0; i < 2; i++) if ((i ? second : first)) { m = make('m'); m->text = i ? second : first; g->controls->list[g->controls->n++] = m; }
	return g;
}

static id list(id a, id b, id c, id d) { id l = make('a'), v[] = { a, b, c, d }; for (int i = 0; i < 4; i++) if (v[i]) l->list[l->n++] = v[i]; return l; }

/* "Title:control,control;" of every heading */
static const char *
spell(id groups)
{
	static char out[1000];
	out[0] = 0;
	for (unsigned long i = 0; i < groups->n; i++) {
		id g = groups->list[i];
		strcat(strcat(out, g->text), ":");
		for (unsigned long j = 0; j < g->controls->n; j++) strcat(strcat(out, j ? "," : ""), strrchr(g->controls->list[j]->text, '.') + 1);
		strcat(out, ";");
	}
	return out;
}

static void
check(const char *what, id groups, id custom, const char *want_groups, const char *want_custom)
{
	((void (*)(id, SEL, id))set_groups.imp)(make('v'), "", groups);
	if (custom) ((void (*)(id, SEL, id))set_custom.imp)(make('v'), "", custom);
	if (strcmp(spell(shown_groups), want_groups)) { printf("FAIL %s: apps %s\n", what, spell(shown_groups)); exit(1); }
	if (custom && strcmp(spell(shown_custom), want_custom)) { printf("FAIL %s: iOS's %s\n", what, spell(shown_custom)); exit(1); }
}

#define REAR "com.ioshyper.controlcenter.rear"
#define HYPER "com.ioshyper.controlcenter.hyperos"
#define SB(x) group("SpringBoard", 0, x, 0)
#define CLOCK group("Clock", 0, "a.timer", "a.alarm")
#define SOUNDS group("Sounds", "sounds", "a.volume", 0)
#define HEARING group("Hearing", "hearing", "a.livelisten", "com.apple.accessibility.controlcenter.headphonelevels")

int
main(void)
{
	set_groups.imp = (IMP)their_groups; set_custom.imp = (IMP)their_custom;
	hakios_sb_gallery_init();
	check("the phone", list(CLOCK, SB(REAR), SB(HYPER), SB(NOISE_LEVELS)), list(SOUNDS, HEARING, 0, 0),
	    "Clock:timer,alarm;Xiaomi:rear,hyperos;", "Sounds:volume;Hearing:livelisten,headphonelevels;");
	for (unsigned long i = 0; i < 2; i++) {
		if ((shown_groups->list[i]->image != nil) != (i == 1)) {        /* a picture in our heading's row only */
			puts("FAIL: the heading's picture is lost in iOS's copy");
			return 1;
		}
	}
	check("all among iOS's", list(CLOCK, 0, 0, 0), list(SOUNDS, HEARING, SB(NOISE_LEVELS), group("SpringBoard", 0, REAR, HYPER)),
	    "Clock:timer,alarm;", "Sounds:volume;Hearing:livelisten,headphonelevels;Xiaomi:rear,hyperos;");
	check("others under the same heading stay", list(group("SpringBoard", 0, "a.other", REAR), group("SpringBoard", 0, NOISE_LEVELS, "a.more"), 0, 0),
	    list(SOUNDS, 0, 0, 0), "SpringBoard:other;SpringBoard:more;Xiaomi:rear;", "Sounds:volume;");
	id same = list(CLOCK, SOUNDS, 0, 0);
	check("the Home Screen's widgets", same, list(SOUNDS, 0, 0, 0), "Clock:timer,alarm;Sounds:volume;", "Sounds:volume;");
	assert(given == same);
	language = "zh-Hans-CN";
	check("Chinese", list(SB(HYPER), 0, 0, 0), nil, "小米:hyperos;", "");
	puts("sb_gallery_test: ok");
	return 0;
}
