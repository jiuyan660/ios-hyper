/*
 * inject_photoluts.m -- Restores CoreImage .scube 3D LUTs and PhotoImaging/NeutrinoCore/CoreImage
 * .metallib shaders from /hakios/share/ without requiring system27.apfs reflashing.
 *
 * Fixes:
 *   1. Photos Edit -> Filters SIGABRT (missing CIPhotoEffect3DVivid.scube)
 *   2. Photos Edit -> Adjustments (Exposure/Brilliance/etc.) abort in NUCoreImageFilterPipelineProcessor
 *
 * Copyright (c) 2026 Hyper-IOS contributors. MIT License.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SCUBE_DIR    @"/hakios/share/coreimage-scube"
#define METALLIB_DIR @"/hakios/share/photo-metallibs"

static void
say_limited(NSString *msg)
{
	static int logged = 0;
	if (logged++ >= 32) {
		return;
	}
	NSString *line = [NSString stringWithFormat:@"hakios-photoluts: %s: %@\n", getprogname(), msg];
	const char *s = line.UTF8String;
	fprintf(stderr, "%s", s);
	fflush(stderr);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		(void)write(fd, s, strlen(s));
		close(fd);
	}
}

static NSString *
fallback_resource_path(NSBundle *bundle, NSString *name, NSString *ext)
{
	if (!name.length) {
		return nil;
	}
	NSString *effExt = ext.length ? ext : [name pathExtension];
	NSString *file = (ext.length > 0 && [[name pathExtension] caseInsensitiveCompare:ext] != NSOrderedSame)
	    ? [name stringByAppendingPathExtension:ext]
	    : name;
	NSString *base = [file lastPathComponent];

	if ([effExt caseInsensitiveCompare:@"scube"] == NSOrderedSame) {
		NSString *cand = [SCUBE_DIR stringByAppendingPathComponent:base];
		if (access(cand.UTF8String, R_OK) == 0) {
			say_limited([NSString stringWithFormat:@"served scube %@", base]);
			return cand;
		}
		say_limited([NSString stringWithFormat:@"MISS scube %@ (bundle=%@)", base, bundle.bundlePath.lastPathComponent]);
		return nil;
	}

	if ([effExt caseInsensitiveCompare:@"metallib"] == NSOrderedSame) {
		NSString *bname = bundle.bundlePath.lastPathComponent ?: @"";
		if (bname.length) {
			NSString *cand = [[METALLIB_DIR stringByAppendingPathComponent:bname] stringByAppendingPathComponent:base];
			if (access(cand.UTF8String, R_OK) == 0) {
				say_limited([NSString stringWithFormat:@"served metallib %@/%@", bname, base]);
				return cand;
			}
		}
		NSString *flat = [METALLIB_DIR stringByAppendingPathComponent:base];
		if (access(flat.UTF8String, R_OK) == 0) {
			say_limited([NSString stringWithFormat:@"served metallib %@", base]);
			return flat;
		}
		say_limited([NSString stringWithFormat:@"MISS metallib %@/%@", bname, base]);
		return nil;
	}

	return nil;
}

static NSString *(*orig_pathForRes)(id, SEL, NSString *, NSString *);
static NSString *
my_pathForRes(id self, SEL _cmd, NSString *name, NSString *ext)
{
	NSString *r = orig_pathForRes(self, _cmd, name, ext);
	return r ?: fallback_resource_path((NSBundle *)self, name, ext);
}

static NSString *(*orig_pathForResDir)(id, SEL, NSString *, NSString *, NSString *);
static NSString *
my_pathForResDir(id self, SEL _cmd, NSString *name, NSString *ext, NSString *sub)
{
	NSString *r = orig_pathForResDir(self, _cmd, name, ext, sub);
	return r ?: fallback_resource_path((NSBundle *)self, name, ext);
}

static NSString *(*orig_pathForResDirLoc)(id, SEL, NSString *, NSString *, NSString *, NSString *);
static NSString *
my_pathForResDirLoc(id self, SEL _cmd, NSString *name, NSString *ext, NSString *sub, NSString *loc)
{
	NSString *r = orig_pathForResDirLoc(self, _cmd, name, ext, sub, loc);
	return r ?: fallback_resource_path((NSBundle *)self, name, ext);
}

static NSURL *(*orig_urlForRes)(id, SEL, NSString *, NSString *);
static NSURL *
my_urlForRes(id self, SEL _cmd, NSString *name, NSString *ext)
{
	NSURL *r = orig_urlForRes(self, _cmd, name, ext);
	if (r != nil) {
		return r;
	}
	NSString *p = fallback_resource_path((NSBundle *)self, name, ext);
	return p ? [NSURL fileURLWithPath:p] : nil;
}

static NSURL *(*orig_urlForResDir)(id, SEL, NSString *, NSString *, NSString *);
static NSURL *
my_urlForResDir(id self, SEL _cmd, NSString *name, NSString *ext, NSString *sub)
{
	NSURL *r = orig_urlForResDir(self, _cmd, name, ext, sub);
	if (r != nil) {
		return r;
	}
	NSString *p = fallback_resource_path((NSBundle *)self, name, ext);
	return p ? [NSURL fileURLWithPath:p] : nil;
}

static NSURL *(*orig_urlForResDirLoc)(id, SEL, NSString *, NSString *, NSString *, NSString *);
static NSURL *
my_urlForResDirLoc(id self, SEL _cmd, NSString *name, NSString *ext, NSString *sub, NSString *loc)
{
	NSURL *r = orig_urlForResDirLoc(self, _cmd, name, ext, sub, loc);
	if (r != nil) {
		return r;
	}
	NSString *p = fallback_resource_path((NSBundle *)self, name, ext);
	return p ? [NSURL fileURLWithPath:p] : nil;
}

static void
swizzle(Class cls, SEL sel, IMP mine, IMP *orig)
{
	Method m = class_getInstanceMethod(cls, sel);
	if (!m) {
		return;
	}
	*orig = method_getImplementation(m);
	method_setImplementation(m, mine);
}

/*
 * Photos Edit -> Adjustments (Exposure/Brightness/Brilliance/Highlights/Shadows/Video) invokes
 * +[CIKernel kernelWithString:fromMetalLibraryData:] (and +kernelsWithString:fromMetalLibraryData:).
 * CoreImage merges FOSL reflection (src_count args) with Metal function reflection (dst_count args)
 * from [MTLFunction arguments]. Because HakiosMetal's NBFunction -arguments only has signatures for
 * source-compiled [[stitchable]] functions (noteStitchableSignatures) and returns nil (0 args) for
 * precompiled binary metallibs loaded via newLibraryWithData:, CoreImage hits a std::vector bounds
 * check (src_count - 1 >= dst_count) at CoreImage+0x18b8a4 (brk #1 / SIGTRAP).
 *
 * Forwarding string+data calls to +kernelWithString: lets CoreImage compile the CIKL source into
 * [[stitchable]] Metal source via newLibraryWithSource:, populating NBFunction reflection cleanly
 * and matching FOSL parameter counts 1:1. Falls back to the original implementation if nil.
 */
struct ci_hook_slot {
	Class cls;
	id (*orig1)(id, SEL, NSString *, NSData *);
	NSArray *(*orig2)(id, SEL, NSString *, NSData *);
};
static struct ci_hook_slot g_ci_slots[4];
static int g_ci_slot_count;

static struct ci_hook_slot *
ci_slot_for(Class cls)
{
	for (Class c = cls; c != Nil; c = class_getSuperclass(c)) {
		for (int i = 0; i < g_ci_slot_count; i++) {
			if (g_ci_slots[i].cls == c) {
				return &g_ci_slots[i];
			}
		}
	}
	return g_ci_slot_count > 0 ? &g_ci_slots[0] : NULL;
}

static id
my_ci_kernel_with_str_data(id self, SEL _cmd, NSString *str, NSData *data)
{
	if (str.length > 0 && data != nil) {
		SEL s = @selector(kernelWithString:);
		if ([self respondsToSelector:s]) {
			id k = ((id (*)(id, SEL, NSString *))objc_msgSend)(self, s, str);
			if (k != nil) {
				say_limited([NSString stringWithFormat:@"CIKernel redirected %@ +kernelWithString:fromMetalLibraryData: -> source (%lu chars)",
				    NSStringFromClass((Class)self), (unsigned long)str.length]);
				return k;
			}
		}
	}
	struct ci_hook_slot *slot = ci_slot_for((Class)self);
	return (slot && slot->orig1) ? slot->orig1(self, _cmd, str, data) : nil;
}

static NSArray *
my_ci_kernels_with_str_data(id self, SEL _cmd, NSString *str, NSData *data)
{
	if (str.length > 0 && data != nil) {
		SEL s = @selector(kernelsWithString:);
		if ([self respondsToSelector:s]) {
			NSArray *ks = ((NSArray *(*)(id, SEL, NSString *))objc_msgSend)(self, s, str);
			if (ks.count > 0) {
				say_limited([NSString stringWithFormat:@"CIKernel redirected %@ +kernelsWithString:fromMetalLibraryData: -> source (%lu kernels)",
				    NSStringFromClass((Class)self), (unsigned long)ks.count]);
				return ks;
			}
		}
	}
	struct ci_hook_slot *slot = ci_slot_for((Class)self);
	return (slot && slot->orig2) ? slot->orig2(self, _cmd, str, data) : nil;
}

static void
hook_cikernel_reflection(void)
{
	if (!NSClassFromString(@"CIKernel")) {
		(void)dlopen("/System/Library/Frameworks/CoreImage.framework/CoreImage", RTLD_LAZY);
	}
	NSArray<NSString *> *names = @[ @"CIKernel", @"CIColorKernel", @"CIWarpKernel", @"CIBlendKernel" ];
	SEL s1 = @selector(kernelWithString:fromMetalLibraryData:);
	SEL s2 = @selector(kernelsWithString:fromMetalLibraryData:);
	for (NSString *cname in names) {
		if (g_ci_slot_count >= 4) {
			break;
		}
		Class cls = NSClassFromString(cname);
		if (!cls) {
			continue;
		}
		Method m1 = class_getClassMethod(cls, s1);
		Method m2 = class_getClassMethod(cls, s2);
		IMP imp1 = m1 ? method_getImplementation(m1) : NULL;
		IMP imp2 = m2 ? method_getImplementation(m2) : NULL;
		bool hook1 = (imp1 != NULL && imp1 != (IMP)my_ci_kernel_with_str_data);
		bool hook2 = (imp2 != NULL && imp2 != (IMP)my_ci_kernels_with_str_data);
		if (!hook1 && !hook2) {
			continue;
		}
		struct ci_hook_slot *slot = &g_ci_slots[g_ci_slot_count++];
		slot->cls = cls;
		if (hook1) {
			slot->orig1 = (id (*)(id, SEL, NSString *, NSData *))imp1;
			method_setImplementation(m1, (IMP)my_ci_kernel_with_str_data);
		}
		if (hook2) {
			slot->orig2 = (NSArray *(*)(id, SEL, NSString *, NSData *))imp2;
			method_setImplementation(m2, (IMP)my_ci_kernels_with_str_data);
		}
		say_limited([NSString stringWithFormat:@"hooked +%@ kernelWithString:fromMetalLibraryData: (m1=%d m2=%d)", cname, hook1, hook2]);
	}
}

__attribute__((constructor)) static void
photoluts_init(void)
{
	Class b = NSBundle.class;
	swizzle(b, @selector(pathForResource:ofType:), (IMP)my_pathForRes, (IMP *)&orig_pathForRes);
	swizzle(b, @selector(pathForResource:ofType:inDirectory:), (IMP)my_pathForResDir, (IMP *)&orig_pathForResDir);
	swizzle(b, @selector(pathForResource:ofType:inDirectory:forLocalization:), (IMP)my_pathForResDirLoc, (IMP *)&orig_pathForResDirLoc);
	swizzle(b, @selector(URLForResource:withExtension:), (IMP)my_urlForRes, (IMP *)&orig_urlForRes);
	swizzle(b, @selector(URLForResource:withExtension:subdirectory:), (IMP)my_urlForResDir, (IMP *)&orig_urlForResDir);
	swizzle(b, @selector(URLForResource:withExtension:subdirectory:localization:), (IMP)my_urlForResDirLoc, (IMP *)&orig_urlForResDirLoc);
	hook_cikernel_reflection();
	say_limited(@"hooked NSBundle .scube + .metallib lookup + CIKernel reflection fix");
}
