/*
 * inject_eligibility.m -- Experimental Apple Intelligence eligibility & external AI (ChatGPT)
 * unlock for iOS 27 (24A437) without altering global MobileGestalt ProductType (preserves Face ID).
 *
 * Injected into eligibilityd, modelcatalogd, generativeexperiencesd, intelligenceflowd, Preferences.
 * Opt-out via boot-arg: apple_intel=0
 *
 * Note: Removed the unsafe _checkDomains:computedAnswer: hook (which returns an id object, not BOOL);
 * instead cleanly sets answer=4 on GREYMATTER (40) and STRONTIUM (41) after _onQueue_recomputeAnswerForDomain:
 * plus interposes MGGetBoolAnswer("DeviceSupportsGenerativeModelSystems").
 *
 * Copyright (c) 2026 Hyper-IOS contributors. MIT License.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern bool MGGetBoolAnswer(CFStringRef question) __attribute__((weak_import));

static bool g_enabled = true;

static void
say(NSString *msg)
{
	static int count = 0;
	if (count++ >= 40) {
		return;
	}
	NSString *line = [NSString stringWithFormat:@"hakios-eligibility: %s: %@\n", getprogname(), msg];
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		const char *s = line.UTF8String;
		(void)write(fd, s, strlen(s));
		close(fd);
	}
}

static bool
boot_arg_enabled(void)
{
	char args[2048] = "";
	size_t sz = sizeof(args) - 2;
	args[0] = ' ';
	if (sysctlbyname("kern.bootargs", args + 1, &sz, NULL, 0) == 0) {
		if (strstr(args, " apple_intel=0") != NULL) {
			return false;
		}
	}
	return true;
}

static bool
my_MGGetBoolAnswer(CFStringRef question)
{
	if (g_enabled && question != NULL) {
		NSString *q = (__bridge NSString *)question;
		if ([q isEqualToString:@"DeviceSupportsGenerativeModelSystems"] ||
		    [q isEqualToString:@"A62OsvpwPyLSZydSVFlofg"] ||
		    [q isEqualToString:@"DeviceSupportsAppleIntelligence"]) {
			static int logged = 0;
			if (logged++ < 4) {
				say([NSString stringWithFormat:@"MGGetBoolAnswer(%@) -> YES", q]);
			}
			return true;
		}
	}
	return MGGetBoolAnswer ? MGGetBoolAnswer(question) : false;
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	const void *replacement;
	const void *original;
} k_mg_interpose[] = {
	{ (const void *)my_MGGetBoolAnswer, (const void *)MGGetBoolAnswer },
};

static BOOL
is_target_ai_domain(id domainObj)
{
	if ((uintptr_t)domainObj < 0x10000ull) {
		return NO;
	}
	SEL domainSel = sel_registerName("domain");
	if ([domainObj respondsToSelector:domainSel]) {
		uint64_t d = ((uint64_t (*)(id, SEL))objc_msgSend)(domainObj, domainSel);
		if (d == 40ull || d == 41ull) {
			return YES;
		}
	}
	NSString *desc = [domainObj description];
	if (desc) {
		NSString *low = desc.lowercaseString;
		if ([low containsString:@"greymatter"] || [low containsString:@"strontium"]) {
			return YES;
		}
	}
	return NO;
}

static void
force_domain_eligible(id domainObj)
{
	if (!is_target_ai_domain(domainObj)) {
		return;
	}
	SEL setAns = sel_registerName("setAnswer:");
	if ([domainObj respondsToSelector:setAns]) {
		((void (*)(id, SEL, uint64_t))objc_msgSend)(domainObj, setAns, 4ull);
		say([NSString stringWithFormat:@"forced %@ -> ELIGIBLE (4)", [domainObj class]]);
	}
}

static void (*orig_recomputeOne)(id, SEL, id);
static void
my_recomputeOne(id self, SEL _cmd, id domainObj)
{
	orig_recomputeOne(self, _cmd, domainObj);
	if (g_enabled) {
		force_domain_eligible(domainObj);
	}
}

__attribute__((constructor)) static void
eligibility_init(void)
{
	g_enabled = boot_arg_enabled();
	if (!g_enabled) {
		return;
	}

	const char *prog = getprogname();
	if (prog && strcmp(prog, "eligibilityd") == 0) {
		Class eng = objc_getClass("EligibilityEngine");
		if (eng) {
			Method m1 = class_getInstanceMethod(eng, sel_registerName("_onQueue_recomputeAnswerForDomain:"));
			if (m1) {
				orig_recomputeOne = (void (*)(id, SEL, id))method_getImplementation(m1);
				method_setImplementation(m1, (IMP)my_recomputeOne);
				say(@"hooked -[EligibilityEngine _onQueue_recomputeAnswerForDomain:]");
			}
		} else {
			say(@"EligibilityEngine class not found");
		}
	}
}
