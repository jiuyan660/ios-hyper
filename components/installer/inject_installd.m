/*
 * inject_installd.m: /hakios/lib/libhakios-installd.dylib, injected into installd (/etc/inject.conf).
 *
 * fairplayd.H2 does not run on this port (it exits at once), while its Mach service names stay
 * registered. On boots where /var holds an App Store app with a FairPlay sinf, lsd's startup calls
 * -[ICLWorkspace bundleRecordsForLaunchServicesWithWrapperURL:forBundleIdentifier:withError:],
 * which blocks in installd inside:
 *   -[MIInstalledInfoGatherer bundleRecordWithError:]
 *     -> -[MIExecutableBundle fairPlaySinfInfoWithError:]
 *       -> synchronous mach_msg to com.apple.fairplayd* (forever)
 * Every subsequent lsd client (including SpringBoard and chronod, and restarted lsd instances)
 * then waits behind that lock, leaving the phone permanently on the Apple logo.
 *
 * 1. Refuse bootstrap_look_up / bootstrap_look_up3 for com.apple.fairplayd* and com.apple.unfreed
 *    immediately with BOOTSTRAP_UNKNOWN_SERVICE (1102), matching inject_lockdown.m and inject_store.c.
 * 2. Swizzle -[MIExecutableBundle fairPlaySinfInfoWithError:] to return nil without calling
 *    fairplayd (leaving *error untouched so the bundle record continues without sinf metadata),
 *    logging the bundle identifier/URL once per bundle for diagnosis.
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef DYLD_INTERPOSE
#define DYLD_INTERPOSE(_replacement, _replacee) \
    __attribute__((used)) static struct { \
        const void *replacement; \
        const void *replacee; \
    } _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
        (const void *)(unsigned long)&_replacement, \
        (const void *)(unsigned long)&_replacee, \
    };
#endif

extern kern_return_t bootstrap_look_up(mach_port_t bp, const char *service_name, mach_port_t *sp);
extern kern_return_t bootstrap_look_up3(mach_port_t bp, const char *name, mach_port_t *sp,
    pid_t pid, const unsigned char *instance, uint64_t flags);

static void say(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = snprintf(buf, sizeof(buf), "installd-guard: ");
    n += vsnprintf(buf + n, sizeof(buf) - n - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
    if (fd >= 0) {
        (void)write(fd, buf, (size_t)n);
        close(fd);
    }
}

static bool is_fairplayd_service(const char *name)
{
    if (name == NULL) return false;
    if (strncmp(name, "com.apple.fairplayd", 19) == 0 && (name[19] == '\0' || name[19] == '.'))
        return true;
    return strcmp(name, "com.apple.unfreed") == 0;
}

static kern_return_t hook_bootstrap_look_up(mach_port_t bp, const char *name, mach_port_t *sp)
{
    static int told;
    if (is_fairplayd_service(name)) {
        if (told < 16) {
            told++;
            say("lookup %s refused (BOOTSTRAP_UNKNOWN_SERVICE)", name);
        }
        if (sp != NULL) *sp = MACH_PORT_NULL;
        return 1102; /* BOOTSTRAP_UNKNOWN_SERVICE */
    }
    return bootstrap_look_up(bp, name, sp);
}

static kern_return_t hook_bootstrap_look_up3(mach_port_t bp, const char *name, mach_port_t *sp,
    pid_t pid, const unsigned char *instance, uint64_t flags)
{
    static int told;
    if (is_fairplayd_service(name)) {
        if (told < 16) {
            told++;
            say("lookup3 %s refused (BOOTSTRAP_UNKNOWN_SERVICE)", name);
        }
        if (sp != NULL) *sp = MACH_PORT_NULL;
        return 1102; /* BOOTSTRAP_UNKNOWN_SERVICE */
    }
    return bootstrap_look_up3(bp, name, sp, pid, instance, flags);
}

DYLD_INTERPOSE(hook_bootstrap_look_up, bootstrap_look_up)
DYLD_INTERPOSE(hook_bootstrap_look_up3, bootstrap_look_up3)

static bool g_swizzled;
static id (*g_orig_sinf_info)(id, SEL, NSError **);

static id hook_fairPlaySinfInfoWithError(id self, SEL _cmd, NSError **error)
{
    (void)_cmd;
    static int told;
    @autoreleasepool {
        if (told < 24) {
            told++;
            NSString *bid = nil;
            SEL selId = sel_registerName("identifier");
            if ([self respondsToSelector:selId]) {
                bid = ((id (*)(id, SEL))objc_msgSend)(self, selId);
            }
            if (bid == nil) {
                SEL selUrl = sel_registerName("bundleURL");
                if ([self respondsToSelector:selUrl]) {
                    NSURL *u = ((id (*)(id, SEL))objc_msgSend)(self, selUrl);
                    bid = u.path;
                }
            }
            say("fairPlaySinfInfoWithError: skipped for %s (no fairplayd)",
                bid ? bid.UTF8String : "(unknown)");
        }
    }
    if (error != NULL) *error = nil;
    return nil;
}

static void try_install_hooks(void)
{
    if (g_swizzled) return;
    Class cls = objc_getClass("MIExecutableBundle");
    if (cls == Nil) return;
    SEL sel = sel_registerName("fairPlaySinfInfoWithError:");
    Method m = class_getInstanceMethod(cls, sel);
    if (m == NULL) return;
    g_orig_sinf_info = (id (*)(id, SEL, NSError **))method_setImplementation(m, (IMP)hook_fairPlaySinfInfoWithError);
    g_swizzled = true;
    say("hooked -[MIExecutableBundle fairPlaySinfInfoWithError:]");
}

static void on_image_added(const struct mach_header *mh, intptr_t slide)
{
    (void)mh;
    (void)slide;
    try_install_hooks();
}

__attribute__((constructor))
static void installd_guard_init(void)
{
    const char *prog = getprogname();
    if (prog == NULL || strcmp(prog, "installd") != 0) return;
    try_install_hooks();
    if (!g_swizzled) {
        _dyld_register_func_for_add_image(on_image_added);
    }
    say("active in installd (swizzled=%d)", g_swizzled ? 1 : 0);
}
