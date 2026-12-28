/*
 * inject_weather_xr.c: /hakios/lib/libhakios-weather-xr.dylib, injected into Weather.
 *
 * Scrolling Weather down to the Moon/Astronomy card initializes NUNIAstronomyVistaView,
 * which sets CAMetalLayer.pixelFormat to an extended-range format (552..555: BGRA10_XR /
 * BGR10_XR / *_sRGB). QuartzCore rejects extended-range formats on the current Metal device
 * with NSException 'CAMetalLayerInvalid' ('unsupported extended range format'), aborting
 * Weather (userabort). Downgrade 552..555 to BGRA8Unorm (80) / BGRA8Unorm_sRGB (81),
 * matching MiniIOSurface.cpp's '&w3r' -> 'BGRA' fallback.
 */

#include <objc/message.h>
#include <objc/runtime.h>
#include <stdint.h>

enum {
	HAKIOS_MTL_BGRA8_UNORM      = 80,
	HAKIOS_MTL_BGRA8_UNORM_SRGB = 81,
	HAKIOS_MTL_BGRA10_XR        = 552,
	HAKIOS_MTL_BGRA10_XR_SRGB   = 553,
	HAKIOS_MTL_BGR10_XR         = 554,
	HAKIOS_MTL_BGR10_XR_SRGB    = 555,
};

static void (*orig_set_pixel_format)(id, SEL, unsigned long) = NULL;

static void hook_set_pixel_format(id self, SEL _cmd, unsigned long fmt)
{
	if (fmt == HAKIOS_MTL_BGRA10_XR || fmt == HAKIOS_MTL_BGR10_XR) {
		fmt = HAKIOS_MTL_BGRA8_UNORM;
	} else if (fmt == HAKIOS_MTL_BGRA10_XR_SRGB || fmt == HAKIOS_MTL_BGR10_XR_SRGB) {
		fmt = HAKIOS_MTL_BGRA8_UNORM_SRGB;
	}
	if (orig_set_pixel_format != NULL) {
		orig_set_pixel_format(self, _cmd, fmt);
	}
}

__attribute__((constructor))
static void weather_xr_fix_init(void)
{
	Class cls = objc_getClass("CAMetalLayer");
	if (cls == Nil) {
		return;
	}
	Method m = class_getInstanceMethod(cls, sel_registerName("setPixelFormat:"));
	if (m == NULL) {
		return;
	}
	orig_set_pixel_format = (void (*)(id, SEL, unsigned long))
		method_setImplementation(m, (IMP)hook_set_pixel_format);
}
