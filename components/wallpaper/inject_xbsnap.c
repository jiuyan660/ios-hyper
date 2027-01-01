/*
 * libhakios-xbsnap.dylib (r80): force SplashBoard (splashboardd) LaunchScreen snapshots to JPEG/PNG
 * instead of ATX (ASTC 4x4, MTLPixelFormat 204), matching SpringBoard's libhakios-sb.dylib hook.
 * Without this, splashboardd either times out CPU-compressing ASTC or produces format 204 textures
 * that metal2vulkan cannot render, leaving app cold launches showing a solid black placeholder.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define XBSNAP_FORMAT_PNG  0
#define XBSNAP_FORMAT_JPEG 3

static bool hook_installed;
static unsigned hook_calls;

static void
say(const char *fmt, ...)
{
	char line[256];
	int n = snprintf(line, sizeof(line), "hakios: xbsnap(%s): ", getprogname() ?: "?");
	va_list ap;
	int fd;

	va_start(ap, fmt);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = (int)sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static long
xbsnap_output_format(__unused id self, __unused SEL selector, id snapshot)
{
	SEL opaqueSel = sel_registerName("isImageOpaque");
	bool opaque = false;

	if (snapshot != NULL && class_getInstanceMethod(object_getClass(snapshot), opaqueSel) != NULL) {
		opaque = ((BOOL (*)(id, SEL))objc_msgSend)(snapshot, opaqueSel) ? true : false;
	}
	long fmt = opaque ? XBSNAP_FORMAT_JPEG : XBSNAP_FORMAT_PNG;
	unsigned n = __atomic_add_fetch(&hook_calls, 1u, __ATOMIC_RELAXED);
	if (n <= 8u) {
		say("snapshot format -> %s (opaque=%d, call %u)", opaque ? "JPEG" : "PNG", opaque ? 1 : 0, n);
	}
	return fmt;
}

static void
try_install_hook(void)
{
	if (__atomic_load_n(&hook_installed, __ATOMIC_ACQUIRE)) {
		return;
	}
	Class cls = objc_getClass("XBApplicationSnapshotManifestImpl");
	if (cls == Nil) {
		return;
	}
	Method m = class_getClassMethod(cls, sel_registerName("_outputFormatForSnapshot:"));
	if (m == NULL) {
		return;
	}
	const char *enc = method_getTypeEncoding(m);
	if (enc == NULL || (enc[0] != 'q' && enc[0] != 'Q' && enc[0] != 'l' && enc[0] != 'L')) {
		say("unexpected _outputFormatForSnapshot: encoding '%s': left alone", enc ?: "?");
		return;
	}
	if (!__atomic_exchange_n(&hook_installed, true, __ATOMIC_ACQ_REL)) {
		method_setImplementation(m, (IMP)xbsnap_output_format);
		say("XBApplicationSnapshotManifestImpl _outputFormatForSnapshot: -> JPEG/PNG");
	}
}

static void
image_added(__unused const struct mach_header *mh, __unused intptr_t vmaddr_slide)
{
	try_install_hook();
}

__attribute__((constructor))
static void
xbsnap_init(void)
{
	try_install_hook();
	if (!__atomic_load_n(&hook_installed, __ATOMIC_ACQUIRE)) {
		_dyld_register_func_for_add_image(image_added);
	}
}
