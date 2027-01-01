/* SPDX-License-Identifier: MIT */
/*
 * sb_style_weather_fix.m: /hakios/lib/libhakios-sbstyle.dylib, injected into SpringBoard.
 *
 * Home Screen Customize sheet ("Light / Dark / Clear / Tinted") shows 4 blank weather icon
 * placeholders when PUIStylePickerHomeScreenItemView has no Material/iconLayer surface.
 * Hooks -_updateWeatherIconView:withImage: and -setTintColor: to fall back to a plain
 * UIImageView backed by CGImage (and async ISIcon rendering when tinted).
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#define HK_PUI_FALLBACK_TAG 0x484b5049L

static _Atomic int g_pui_hooked = 0;
static _Atomic uint64_t g_pui_tint_gen = 0;
static dispatch_queue_t g_pui_tint_q = nil;
static dispatch_once_t g_pui_tint_q_once;
static void (*orig_pui_update_weather_icon)(id, SEL, id, id) = NULL;
static void (*orig_pui_set_tint_color)(id, SEL, id) = NULL;

static id
pui_item_icon_layer(id item)
{
	SEL s = sel_registerName("iconLayer");
	if (item == nil || ![item respondsToSelector:s]) {
		return nil;
	}
	return ((id (*)(id, SEL))objc_msgSend)(item, s);
}

static CGImageRef
pui_extract_cgimage(id image)
{
	if (image == nil) {
		return NULL;
	}
	SEL s1 = sel_registerName("CGImage");
	if ([image respondsToSelector:s1]) {
		CGImageRef cg = ((CGImageRef (*)(id, SEL))objc_msgSend)(image, s1);
		if (cg != NULL) {
			return cg;
		}
	}
	SEL s2 = sel_registerName("cgImage");
	if ([image respondsToSelector:s2]) {
		return ((CGImageRef (*)(id, SEL))objc_msgSend)(image, s2);
	}
	return NULL;
}

static CGFloat
pui_item_scale(id item)
{
	if (item != nil && [item isKindOfClass:[UIView class]]) {
		CGFloat s = ((UIView *)item).traitCollection.displayScale;
		if (s > 0.0) {
			return s;
		}
	}
	return 3.0;
}

static CGSize
pui_item_icon_size(id item)
{
	SEL s = sel_registerName("iconSize");
	if (item != nil && [item respondsToSelector:s]) {
		CGSize sz = ((CGSize (*)(id, SEL))objc_msgSend)(item, s);
		if (sz.width > 0.0 && sz.height > 0.0) {
			return sz;
		}
	}
	return CGSizeMake(0.0, 0.0);
}

static void
pui_apply_fallback_image(id item, UIView *host, id image, CGFloat scale)
{
	if (host == nil) {
		return;
	}
	CGImageRef cg = pui_extract_cgimage(image);
	if (cg == NULL) {
		return;
	}
	UIImage *uiImg = [UIImage imageWithCGImage:cg scale:scale orientation:UIImageOrientationUp];
	if (uiImg == nil) {
		return;
	}
	CGRect frame = host.bounds;
	if (frame.size.width <= 0.0 || frame.size.height <= 0.0) {
		CGSize sz = pui_item_icon_size(item);
		if (sz.width > 0.0 && sz.height > 0.0) {
			frame = CGRectMake(0.0, 0.0, sz.width, sz.height);
		}
	}
	UIView *existing = [host viewWithTag:HK_PUI_FALLBACK_TAG];
	UIImageView *iv = [existing isKindOfClass:[UIImageView class]] ? (UIImageView *)existing : nil;
	if (iv == nil) {
		iv = [[UIImageView alloc] initWithFrame:frame];
		iv.tag = HK_PUI_FALLBACK_TAG;
		iv.contentMode = UIViewContentModeScaleAspectFit;
		iv.userInteractionEnabled = NO;
		iv.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
		[host addSubview:iv];
	} else {
		iv.frame = frame;
	}
	iv.image = uiImg;
}

static void
hook_pui_update_weather_icon(id self, SEL _cmd, id weatherIconView, id image)
{
	if (orig_pui_update_weather_icon != NULL) {
		orig_pui_update_weather_icon(self, _cmd, weatherIconView, image);
	}
	if (![weatherIconView isKindOfClass:[UIView class]]) {
		return;
	}
	UIView *host = (UIView *)weatherIconView;
	if (pui_item_icon_layer(self) != nil) {
		UIView *stale = [host viewWithTag:HK_PUI_FALLBACK_TAG];
		if (stale != nil) {
			[stale removeFromSuperview];
		}
		return;
	}
	if (image == nil) {
		return;
	}
	pui_apply_fallback_image(self, host, image, pui_item_scale(self));
}

static void
hook_pui_set_tint_color(id self, SEL _cmd, id tintColor)
{
	if (orig_pui_set_tint_color != NULL) {
		orig_pui_set_tint_color(self, _cmd, tintColor);
	}
	if (tintColor == nil || ![tintColor isKindOfClass:[UIColor class]]) {
		return;
	}
	if (pui_item_icon_layer(self) != nil) {
		return;
	}
	SEL sImgView = sel_registerName("imageView");
	if (![self respondsToSelector:sImgView]) {
		return;
	}
	id hostObj = ((id (*)(id, SEL))objc_msgSend)(self, sImgView);
	if (![hostObj isKindOfClass:[UIView class]]) {
		return;
	}
	UIView *host = (UIView *)hostObj;
	if ([host viewWithTag:HK_PUI_FALLBACK_TAG] == nil) {
		return;
	}
	id styleOpt = nil;
	SEL sEffOpt = sel_registerName("_effectiveStyleTypeOption");
	SEL sOpt = sel_registerName("styleTypeOption");
	if ([self respondsToSelector:sEffOpt]) {
		styleOpt = ((id (*)(id, SEL))objc_msgSend)(self, sEffOpt);
	} else if ([self respondsToSelector:sOpt]) {
		styleOpt = ((id (*)(id, SEL))objc_msgSend)(self, sOpt);
	}
	if (![styleOpt isKindOfClass:[NSString class]] || ![(NSString *)styleOpt isEqualToString:@"accent"]) {
		return;
	}

	CGSize sz = pui_item_icon_size(self);
	if (sz.width <= 0.0 || sz.height <= 0.0) {
		sz = host.bounds.size;
	}
	if (sz.width <= 0.0 || sz.height <= 0.0) {
		return;
	}
	CGFloat scale = pui_item_scale(self);
	long appearance = 0L;
	SEL sDescApp = sel_registerName("_descriptorAppearanceForStyleTypeOption:styleTypeVariant:");
	SEL sVarOpt = sel_registerName("styleVariantOption");
	if ([self respondsToSelector:sDescApp] && [self respondsToSelector:sVarOpt]) {
		id varOpt = ((id (*)(id, SEL))objc_msgSend)(self, sVarOpt);
		appearance = ((long (*)(id, SEL, id, id))objc_msgSend)(self, sDescApp, styleOpt, varOpt);
	} else if ([self isKindOfClass:[UIView class]] &&
	    ((UIView *)self).traitCollection.userInterfaceStyle == UIUserInterfaceStyleDark) {
		appearance = 1L;
	}

	dispatch_once(&g_pui_tint_q_once, ^{
		g_pui_tint_q = dispatch_queue_create("com.hakios.sb.pui_tint", DISPATCH_QUEUE_SERIAL);
	});
	if (g_pui_tint_q == nil) {
		return;
	}
	uint64_t gen = atomic_fetch_add_explicit(&g_pui_tint_gen, 1ULL, memory_order_relaxed) + 1ULL;
	id capturedSelf = self;
	id capturedTint = tintColor;
	dispatch_async(g_pui_tint_q, ^{
		if (atomic_load_explicit(&g_pui_tint_gen, memory_order_relaxed) != gen) {
			return;
		}
		@autoreleasepool {
			id prepared = nil;
			Class cISIcon = objc_getClass("ISIcon");
			Class cISDesc = objc_getClass("ISImageDescriptor");
			Class cIFColor = objc_getClass("IFColor");
			if (cISIcon != Nil && cISDesc != Nil && cIFColor != Nil) {
				id icon = ((id (*)(id, SEL, id))objc_msgSend)(
				    [cISIcon alloc], sel_registerName("initWithBundleIdentifier:"), @"com.apple.weather");
				id desc = ((id (*)(id, SEL, CGSize, double))objc_msgSend)(
				    [cISDesc alloc], sel_registerName("initWithSize:scale:"), sz, (double)scale);
				CGColorRef cgcol = ((CGColorRef (*)(id, SEL))objc_msgSend)(capturedTint, sel_registerName("CGColor"));
				if (icon != nil && desc != nil && cgcol != NULL) {
					((void (*)(id, SEL, long))objc_msgSend)(desc, sel_registerName("setAppearance:"), appearance);
					((void (*)(id, SEL, long))objc_msgSend)(desc, sel_registerName("setAppearanceVariant:"), 2L);
					id ifcol = ((id (*)(id, SEL, CGColorRef))objc_msgSend)(
					    [cIFColor alloc], sel_registerName("initWithCGColor:"), cgcol);
					if (ifcol != nil) {
						((void (*)(id, SEL, id))objc_msgSend)(desc, sel_registerName("setTintColor:"), ifcol);
						prepared = ((id (*)(id, SEL, id))objc_msgSend)(
						    icon, sel_registerName("prepareImageForDescriptor:"), desc);
					}
				}
			}
			if (prepared == nil) {
				return;
			}
			dispatch_async(dispatch_get_main_queue(), ^{
				if (atomic_load_explicit(&g_pui_tint_gen, memory_order_relaxed) == gen &&
				    pui_item_icon_layer(capturedSelf) == nil) {
					SEL sIV = sel_registerName("imageView");
					if ([capturedSelf respondsToSelector:sIV]) {
						id hObj = ((id (*)(id, SEL))objc_msgSend)(capturedSelf, sIV);
						if ([hObj isKindOfClass:[UIView class]]) {
							pui_apply_fallback_image(capturedSelf, (UIView *)hObj, prepared, scale);
						}
					}
				}
			});
		}
	});
}

static void
pui_try_hook(void)
{
	if (atomic_load_explicit(&g_pui_hooked, memory_order_acquire) != 0) {
		return;
	}
	Class cls = objc_getClass("PUIStylePickerHomeScreenItemView");
	if (cls == Nil) {
		return;
	}
	Method mUpdate = class_getInstanceMethod(cls, sel_registerName("_updateWeatherIconView:withImage:"));
	if (mUpdate == NULL) {
		return;
	}
	int expected = 0;
	if (!atomic_compare_exchange_strong(&g_pui_hooked, &expected, 1)) {
		return;
	}
	orig_pui_update_weather_icon = (void (*)(id, SEL, id, id))method_setImplementation(
	    mUpdate, (IMP)hook_pui_update_weather_icon);
	Method mTint = class_getInstanceMethod(cls, sel_registerName("setTintColor:"));
	if (mTint != NULL) {
		orig_pui_set_tint_color = (void (*)(id, SEL, id))method_setImplementation(
		    mTint, (IMP)hook_pui_set_tint_color);
	}
}

static void
on_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (atomic_load_explicit(&g_pui_hooked, memory_order_relaxed) == 0) {
		pui_try_hook();
	}
}

__attribute__((constructor))
static void
sb_style_weather_fix_init(void)
{
	const char *name = getprogname();
	if (name == NULL || strcmp(name, "SpringBoard") != 0) {
		return;
	}
	pui_try_hook();
	_dyld_register_func_for_add_image(on_image_added);
}
