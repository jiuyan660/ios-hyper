/*
 * libhakios-heicpng.dylib:
 * 1) Rewrites public.heic / public.heif CGImageDestination creation to public.png so photo wallpapers
 *    save cleanly without a hardware HEVC encoder.
 *    On iOS 27, ImageIO callers inside dyld_shared_cache (PhotosFormats, PosterBoardServices, PhotosPosterUI)
 *    bypass __DATA,__interpose, so we inline-patch the exported CGImageDestinationCreateWith*Ex entry points
 *    with a tiny signed arm64e trampoline in __TEXT (falling back to __DATA,__interpose if needed).
 * 2) Logs via os_log (<Notice>) so syslog_relay captures diagnostics even inside sandboxed app extensions.
 * 3) Read-only diagnostic hooks on PUWallpaperPosterEditorController (PhotosPosterProvider) and
 *    PUPickerPrincipalUIViewController (PhotosPicker) to log picker result/dismissal arguments.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct CGImageDestination *CGImageDestinationRef;
typedef struct CGDataConsumer *CGDataConsumerRef;

extern CGImageDestinationRef CGImageDestinationCreateWithURL(CFURLRef url, CFStringRef type, size_t count, CFDictionaryRef options);
extern CGImageDestinationRef CGImageDestinationCreateWithData(CFMutableDataRef data, CFStringRef type, size_t count, CFDictionaryRef options);
extern CGImageDestinationRef CGImageDestinationCreateWithDataConsumer(CGDataConsumerRef consumer, CFStringRef type, size_t count, CFDictionaryRef options);

typedef CGImageDestinationRef (*CreateWithURLEx_t)(CFURLRef, CFStringRef, size_t, CFDictionaryRef, CFErrorRef *);
typedef CGImageDestinationRef (*CreateWithDataEx_t)(CFMutableDataRef, CFStringRef, size_t, CFDictionaryRef, CFErrorRef *);
typedef CGImageDestinationRef (*CreateWithConsumerEx_t)(CGDataConsumerRef, CFStringRef, size_t, CFDictionaryRef, CFErrorRef *);
typedef void *(*espresso_create_context_t)(int engine, int device_id);
typedef void *(*espresso_create_context_with_args_t)(int engine, int device_id, void *a2, void *a3);
typedef void *(*espresso_create_context_auto_t)(void);

static CreateWithURLEx_t orig_url_ex;
static CreateWithDataEx_t orig_data_ex;
static CreateWithConsumerEx_t orig_consumer_ex;
static espresso_create_context_t orig_espresso_create_context;
static espresso_create_context_with_args_t orig_espresso_create_context_with_args;
static espresso_create_context_auto_t orig_espresso_create_context_auto;

static os_log_t
get_log(void)
{
	static os_log_t log;
	if (log == NULL) {
		log = os_log_create("com.hakios.wallpaper", "heicpng");
	}
	return log;
}

static void
say(const char *format, ...)
{
	static int said;
	char line[360];
	int n = snprintf(line, sizeof(line), "hakios-heicpng: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ > 240) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n < 0) return;
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	os_log(get_log(), "%{public}s", line);
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

static CFStringRef
writable(CFStringRef type, const char *how)
{
	if (type == NULL || CFGetTypeID(type) != CFStringGetTypeID()) {
		return type;
	}
	if (CFStringCompare(type, CFSTR("public.heic"), kCFCompareCaseInsensitive) == kCFCompareEqualTo ||
	    CFStringCompare(type, CFSTR("public.heif"), kCFCompareCaseInsensitive) == kCFCompareEqualTo) {
		say("rewrote HEIC -> PNG (%s)", how);
		return CFSTR("public.png");
	}
	return type;
}

static CGImageDestinationRef
my_CreateWithURLEx(CFURLRef url, CFStringRef type, size_t count, CFDictionaryRef options, CFErrorRef *err)
{
	return orig_url_ex(url, writable(type, "url_ex"), count, options, err);
}

static CGImageDestinationRef
my_CreateWithDataEx(CFMutableDataRef data, CFStringRef type, size_t count, CFDictionaryRef options, CFErrorRef *err)
{
	return orig_data_ex(data, writable(type, "data_ex"), count, options, err);
}

static CGImageDestinationRef
my_CreateWithDataConsumerEx(CGDataConsumerRef consumer, CFStringRef type, size_t count, CFDictionaryRef options, CFErrorRef *err)
{
	return orig_consumer_ex(consumer, writable(type, "consumer_ex"), count, options, err);
}

static CGImageDestinationRef
my_CreateWithURL(CFURLRef url, CFStringRef type, size_t count, CFDictionaryRef options)
{
	return CGImageDestinationCreateWithURL(url, writable(type, "file"), count, options);
}

static CGImageDestinationRef
my_CreateWithData(CFMutableDataRef data, CFStringRef type, size_t count, CFDictionaryRef options)
{
	return CGImageDestinationCreateWithData(data, writable(type, "in memory"), count, options);
}

static CGImageDestinationRef
my_CreateWithDataConsumer(CGDataConsumerRef consumer, CFStringRef type, size_t count, CFDictionaryRef options)
{
	return CGImageDestinationCreateWithDataConsumer(consumer, writable(type, "stream"), count, options);
}

__attribute__((used)) static const struct {
	const void *replacement;
	const void *replaced;
} interposers[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)my_CreateWithURL, (const void *)CGImageDestinationCreateWithURL },
	{ (const void *)my_CreateWithData, (const void *)CGImageDestinationCreateWithData },
	{ (const void *)my_CreateWithDataConsumer, (const void *)CGImageDestinationCreateWithDataConsumer },
};

static void *
my_espresso_create_context(int engine, int device_id)
{
	/*
	 * system27.apfs prunes MPSNeuralNetwork/MPSNDArray/Espresso .metallib (260 MB).
	 * Mirror Apple's own VM fallback in adjust_espresso_engine(): redirect non-CPU
	 * Espresso engines (e.g. MPS=5) to CPU (0, -1) so PhotosPosterProvider does not
	 * abort in MPSDevice::GetLibrary().
	 */
	if (engine != 0 && engine != 0x2716) {
		say("espresso_create_context(eng=%d, dev=%d) -> CPU (0, -1)", engine, device_id);
		engine = 0;
		device_id = -1;
	}
	return orig_espresso_create_context(engine, device_id);
}

static void *
my_espresso_create_context_with_args(int engine, int device_id, void *a2, void *a3)
{
	if (engine != 0 && engine != 0x2716) {
		say("espresso_create_context_with_args(eng=%d, dev=%d) -> CPU (0, -1)", engine, device_id);
		engine = 0;
		device_id = -1;
	}
	return orig_espresso_create_context_with_args(engine, device_id, a2, a3);
}

static void *
my_espresso_create_context_auto(void)
{
	say("espresso_create_context_auto() -> CPU (0, -1)");
	if (orig_espresso_create_context != NULL) {
		return orig_espresso_create_context(0, -1);
	}
	return orig_espresso_create_context_auto();
}

/* Dedicated 16 KB RX page in __TEXT,__tramp so vm_protect(RW) never touches write_code_words' own page */
extern char heic_tramp0[], heic_tramp1[], heic_tramp2[], heic_tramp3[], heic_tramp4[], heic_tramp5[];
__asm__(
	".section __TEXT,__tramp,regular,pure_instructions\n"
	".p2align 14\n"
	"_heic_tramp0:\n"
	"  nop\n nop\n nop\n nop\n"
	"  ldr x16, 1f\n br x16\n"
	"1: .quad 0\n"
	".p2align 4\n"
	"_heic_tramp1:\n"
	"  nop\n nop\n nop\n nop\n"
	"  ldr x16, 2f\n br x16\n"
	"2: .quad 0\n"
	".p2align 4\n"
	"_heic_tramp2:\n"
	"  nop\n nop\n nop\n nop\n"
	"  ldr x16, 3f\n br x16\n"
	"3: .quad 0\n"
	".p2align 4\n"
	"_heic_tramp3:\n"
	"  nop\n nop\n nop\n nop\n"
	"  ldr x16, 4f\n br x16\n"
	"4: .quad 0\n"
	".p2align 4\n"
	"_heic_tramp4:\n"
	"  nop\n nop\n nop\n nop\n"
	"  ldr x16, 5f\n br x16\n"
	"5: .quad 0\n"
	".p2align 4\n"
	"_heic_tramp5:\n"
	"  nop\n nop\n nop\n nop\n"
	"  ldr x16, 6f\n br x16\n"
	"6: .quad 0\n"
	".p2align 14\n"
	".section __TEXT,__text,regular,pure_instructions\n"
);

static bool
is_pc_rel(uint32_t w)
{
	if ((w & 0x1f000000) == 0x10000000) return true; /* adr / adrp */
	if ((w & 0x7c000000) == 0x14000000) return true; /* b / bl */
	if ((w & 0xff000010) == 0x54000000) return true; /* b.cond */
	if ((w & 0x7e000000) == 0x34000000) return true; /* cbz / cbnz */
	if ((w & 0x7e000000) == 0x36000000) return true; /* tbz / tbnz */
	if ((w & 0x3b000000) == 0x18000000) return true; /* ldr literal */
	return false;
}

static bool
write_code_words(uintptr_t addr, const uint32_t *words, size_t nwords)
{
	uintptr_t page = addr & ~(uintptr_t)(vm_page_size - 1);
	uintptr_t end_page = (addr + nwords * 4 - 1) & ~(uintptr_t)(vm_page_size - 1);
	uintptr_t self_page = (uintptr_t)ptrauth_strip((void *)write_code_words, ptrauth_key_function_pointer) & ~(uintptr_t)(vm_page_size - 1);
	if (page <= self_page && self_page <= end_page) {
		say("write_code_words: refusing to un-exec own page %p", (void *)self_page);
		return false;
	}
	size_t span = (end_page - page) + vm_page_size;

	kern_return_t kr = vm_protect(mach_task_self(), page, span, false,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		return false;
	}
	volatile uint32_t *p = (volatile uint32_t *)addr;
	for (size_t i = nwords; i > 0; i--) {
		p[i - 1] = words[i - 1];
	}
	vm_protect(mach_task_self(), page, span, false, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)addr, nwords * 4);
	return true;
}

static void *
hook_ex_symbol(const char *name, const void *ours, void *tramp_raw)
{
	void *sym = dlsym(RTLD_DEFAULT, name);
	if (sym == NULL) {
		say("%s: dlsym not found", name);
		return NULL;
	}
	uintptr_t target = (uintptr_t)ptrauth_strip(sym, ptrauth_key_function_pointer);
	const uint32_t *orig = (const uint32_t *)target;
	for (int i = 0; i < 4; i++) {
		if (is_pc_rel(orig[i])) {
			say("%s: pc-rel insn at +%d (%08x), skip inline hook", name, i * 4, orig[i]);
			return NULL;
		}
	}

	uintptr_t taddr = (uintptr_t)ptrauth_strip(tramp_raw, ptrauth_key_function_pointer);
	uintptr_t cont = target + 16;
	uint32_t tcode[8] = {
		orig[0], orig[1], orig[2], orig[3],
		0x58000050, /* ldr x16, .+8 */
		0xd61f0200, /* br x16 */
		(uint32_t)cont, (uint32_t)(cont >> 32),
	};
	if (!write_code_words(taddr, tcode, 8)) {
		say("%s: trampoline write failed", name);
		return NULL;
	}

	uintptr_t dst = (uintptr_t)ptrauth_strip(ours, ptrauth_key_function_pointer);
	uint32_t jump[4] = {
		0x58000050, 0xd61f0200,
		(uint32_t)dst, (uint32_t)(dst >> 32),
	};
	if (!write_code_words(target, jump, 4)) {
		say("%s: target patch_jump failed", name);
		return NULL;
	}
	void *callable = ptrauth_sign_unauthenticated((void *)taddr, ptrauth_key_function_pointer, 0);
	say("%s: inline hook ok (%p -> %p)", name, (void *)target, (void *)dst);
	return callable;
}

/* ---- Read-only ObjC probes for PhotosPosterProvider & PhotosPicker ---- */
static const char *
obj_desc(id obj, char *buf, size_t sz)
{
	if (obj == nil) {
		strlcpy(buf, "nil", sz);
		return buf;
	}
	CFStringRef d = CFCopyDescription((CFTypeRef)obj);
	strlcpy(buf, "?", sz);
	if (d != NULL) {
		CFStringGetCString(d, buf, (CFIndex)sz, kCFStringEncodingUTF8);
		CFRelease(d);
	}
	for (char *p = buf; *p; p++) {
		if (*p == '\n' || *p == '\r') *p = ' ';
	}
	return buf;
}

static void
log_backtrace(const char *tag)
{
	void *frames[16];
	int n = backtrace(frames, 16);
	for (int i = 1; i < n; i++) {
		void *pc = ptrauth_strip(frames[i], ptrauth_key_return_address);
		Dl_info info;
		memset(&info, 0, sizeof(info));
		if (dladdr(pc, &info) && info.dli_fname != NULL) {
			const char *base = strrchr(info.dli_fname, '/');
			const char *img = base ? base + 1 : info.dli_fname;
			uintptr_t foff = (uintptr_t)pc - (uintptr_t)info.dli_fbase;
			const char *sym = info.dli_sname ? info.dli_sname : "?";
			uintptr_t soff = info.dli_saddr ? ((uintptr_t)pc - (uintptr_t)info.dli_saddr) : 0;
			say("BT[%s] #%d %s+0x%lx %s+0x%lx", tag, i, img, (unsigned long)foff, sym, (unsigned long)soff);
		} else {
			say("BT[%s] #%d %p", tag, i, pc);
		}
	}
}

static IMP orig_pp_didFinish, orig_pp_handleResults, orig_pp_presDismiss, orig_pp_cancelEditor, orig_pp_didLoadMedia;
static IMP orig_pk_finishPicking, orig_pk_coordDidFinish, orig_pk_performCancel, orig_pk_extFinish;

static void
hook_pp_didFinish(id self, SEL _cmd, id picker, id results)
{
	unsigned long cnt = results ? ((unsigned long (*)(id, SEL))objc_msgSend)(results, sel_registerName("count")) : 0;
	id first = cnt > 0 ? ((id (*)(id, SEL))objc_msgSend)(results, sel_registerName("firstObject")) : nil;
	id aid = first ? ((id (*)(id, SEL))objc_msgSend)(first, sel_registerName("assetIdentifier")) : nil;
	id vm = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("editViewModel"));
	char aidb[128], resb[160];
	say("PROBE editor picker:didFinishPicking: count=%lu firstAssetID=%s editVM=%p results=%s",
	    cnt, obj_desc(aid, aidb, sizeof(aidb)), vm, obj_desc(results, resb, sizeof(resb)));
	((void (*)(id, SEL, id, id))orig_pp_didFinish)(self, _cmd, picker, results);
}

static void
hook_pp_handleResults(id self, SEL _cmd, id results)
{
	unsigned long cnt = results ? ((unsigned long (*)(id, SEL))objc_msgSend)(results, sel_registerName("count")) : 0;
	id first = cnt > 0 ? ((id (*)(id, SEL))objc_msgSend)(results, sel_registerName("firstObject")) : nil;
	id aid = first ? ((id (*)(id, SEL))objc_msgSend)(first, sel_registerName("assetIdentifier")) : nil;
	char aidb[128];
	say("PROBE editor _handlePhotoPickerResults: count=%lu firstAssetID=%s", cnt, obj_desc(aid, aidb, sizeof(aidb)));
	((void (*)(id, SEL, id))orig_pp_handleResults)(self, _cmd, results);
}

static void
hook_pp_presDismiss(id self, SEL _cmd, id pc)
{
	id vm = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("editViewModel"));
	say("PROBE editor presentationControllerDidDismiss: pc=%p editVM=%p", pc, vm);
	((void (*)(id, SEL, id))orig_pp_presDismiss)(self, _cmd, pc);
}

static void
hook_pp_cancelEditor(id self, SEL _cmd)
{
	say("PROBE editor _dismissPosterConfigurationViewControllerAndCancelEditor caller=%p", __builtin_return_address(0));
	log_backtrace("cancelEditor");
	((void (*)(id, SEL))orig_pp_cancelEditor)(self, _cmd);
}

static void
hook_pp_didLoadMedia(id self, SEL _cmd, id uuid, BOOL ok, id err)
{
	char eb[160], ub[80];
	say("PROBE editor _didLoadMedia: uuid=%s ok=%d err=%s",
	    obj_desc(uuid, ub, sizeof(ub)), (int)ok, obj_desc(err, eb, sizeof(eb)));
	((void (*)(id, SEL, id, BOOL, id))orig_pp_didLoadMedia)(self, _cmd, uuid, ok, err);
}

static void
hook_pk_finishPicking(id self, SEL _cmd, id selObjs, id addState, long action)
{
	unsigned long cnt = selObjs ? ((unsigned long (*)(id, SEL))objc_msgSend)(selObjs, sel_registerName("count")) : 0;
	id cfg = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("configuration"));
	BOOL allowsId = cfg ? ((BOOL (*)(id, SEL))objc_msgSend)(cfg, sel_registerName("allowsIdentifiers")) : NO;
	say("PROBE picker finishPicking: count=%lu action=%ld allowsId=%d", cnt, action, (int)allowsId);
	((void (*)(id, SEL, id, id, long))orig_pk_finishPicking)(self, _cmd, selObjs, addState, action);
}

static void
hook_pk_coordDidFinish(id self, SEL _cmd, id coord, id oidSet, id addState, long action)
{
	unsigned long cnt = oidSet ? ((unsigned long (*)(id, SEL))objc_msgSend)(oidSet, sel_registerName("count")) : 0;
	say("PROBE picker coordinator:didFinishPicking: oidCount=%lu action=%ld", cnt, action);
	log_backtrace("coordDidFinish");
	((void (*)(id, SEL, id, id, id, long))orig_pk_coordDidFinish)(self, _cmd, coord, oidSet, addState, action);
}

static void
hook_pk_performCancel(id self, SEL _cmd)
{
	say("PROBE picker performCancellationAction caller=%p", __builtin_return_address(0));
	log_backtrace("performCancel");
	((void (*)(id, SEL))orig_pk_performCancel)(self, _cmd);
}

static void
hook_pk_extFinish(id self, SEL _cmd, id results, long action, id err)
{
	unsigned long cnt = results ? ((unsigned long (*)(id, SEL))objc_msgSend)(results, sel_registerName("count")) : 0;
	id first = cnt > 0 ? ((id (*)(id, SEL))objc_msgSend)(results, sel_registerName("firstObject")) : nil;
	id iid = first ? ((id (*)(id, SEL))objc_msgSend)(first, sel_registerName("itemIdentifier")) : nil;
	char ib[128], eb[128];
	say("PROBE picker _pickerDidFinishPicking: count=%lu action=%ld itemId=%s err=%s",
	    cnt, action, obj_desc(iid, ib, sizeof(ib)), obj_desc(err, eb, sizeof(eb)));
	((void (*)(id, SEL, id, long, id))orig_pk_extFinish)(self, _cmd, results, action, err);
}

static IMP
swizzle_cls(Class cls, const char *selName, IMP newImp)
{
	if (cls == Nil) return NULL;
	Method m = class_getInstanceMethod(cls, sel_registerName(selName));
	if (m == NULL) return NULL;
	return method_setImplementation(m, newImp);
}

static void
install_espresso_cpu_fallback(void)
{
	dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_LAZY);
	orig_espresso_create_context = (espresso_create_context_t)hook_ex_symbol(
	    "espresso_create_context", (const void *)my_espresso_create_context, heic_tramp3);
	orig_espresso_create_context_with_args = (espresso_create_context_with_args_t)hook_ex_symbol(
	    "espresso_create_context_with_args", (const void *)my_espresso_create_context_with_args, heic_tramp4);
	orig_espresso_create_context_auto = (espresso_create_context_auto_t)hook_ex_symbol(
	    "espresso_create_context_auto", (const void *)my_espresso_create_context_auto, heic_tramp5);
	void *vm_sym = dlsym(RTLD_DEFAULT, "_ZN8Espresso8hardware18is_virtual_machineEv");
	if (vm_sym != NULL) {
		uintptr_t target = (uintptr_t)ptrauth_strip(vm_sym, ptrauth_key_function_pointer);
		uint32_t ret1[2] = { 0x52800020, 0xd65f03c0 }; /* mov w0, #1; ret */
		if (write_code_words(target, ret1, 2)) {
			say("Espresso::hardware::is_virtual_machine patched -> true (%p)", (void *)target);
		}
	}
}

static void
install_probes(void)
{
	const char *pn = getprogname();
	if (pn != NULL && (strcmp(pn, "PhotosPosterProvider") == 0 || strcmp(pn, "PosterBoard") == 0)) {
		install_espresso_cpu_fallback();
	}
	if (pn != NULL && strcmp(pn, "PhotosPosterProvider") == 0) {
		dlopen("/System/Library/PrivateFrameworks/PhotosPosterUI.framework/PhotosPosterUI", RTLD_LAZY);
		Class ed = objc_getClass("PUWallpaperPosterEditorController");
		orig_pp_didFinish = swizzle_cls(ed, "picker:didFinishPicking:", (IMP)hook_pp_didFinish);
		orig_pp_handleResults = swizzle_cls(ed, "_handlePhotoPickerResults:", (IMP)hook_pp_handleResults);
		orig_pp_presDismiss = swizzle_cls(ed, "presentationControllerDidDismiss:", (IMP)hook_pp_presDismiss);
		orig_pp_cancelEditor = swizzle_cls(ed, "_dismissPosterConfigurationViewControllerAndCancelEditor", (IMP)hook_pp_cancelEditor);
		orig_pp_didLoadMedia = swizzle_cls(ed, "_didLoadMediaFromPhotoPickerWithAssetUUID:succeeded:error:", (IMP)hook_pp_didLoadMedia);
		say("PhotosPosterProvider probes: ed=%p (%s)", ed, orig_pp_didFinish ? "ok" : "miss");
	}
	if (pn != NULL && strcmp(pn, "PhotosPicker") == 0) {
		dlopen("/System/Library/PrivateFrameworks/PhotosUIPrivate.framework/PhotosUIPrivate", RTLD_LAZY);
		Class pk = objc_getClass("PUPickerPrincipalUIViewController");
		orig_pk_finishPicking = swizzle_cls(pk, "finishPicking:additionalSelectionState:action:", (IMP)hook_pk_finishPicking);
		orig_pk_coordDidFinish = swizzle_cls(pk, "coordinator:didFinishPicking:additionalSelectionState:action:", (IMP)hook_pk_coordDidFinish);
		orig_pk_performCancel = swizzle_cls(pk, "performCancellationAction", (IMP)hook_pk_performCancel);
		Class hpk = objc_getClass("PHPickerViewController");
		if (hpk == Nil) {
			Class ctx = objc_getClass("PUPickerExtensionVendorContext");
			if (ctx != Nil) {
				orig_pk_extFinish = swizzle_cls(ctx, "_pickerDidFinishPicking:action:error:", (IMP)hook_pk_extFinish);
			}
		} else {
			orig_pk_extFinish = swizzle_cls(objc_getClass("PUPickerExtensionVendorContext"), "_pickerDidFinishPicking:action:error:", (IMP)hook_pk_extFinish);
		}
		say("PhotosPicker probes: pk=%p (%s)", pk, orig_pk_finishPicking ? "ok" : "miss");
	}
}

__attribute__((constructor)) static void
start(void)
{
	orig_url_ex = (CreateWithURLEx_t)hook_ex_symbol("CGImageDestinationCreateWithURLEx", (const void *)my_CreateWithURLEx, heic_tramp0);
	orig_data_ex = (CreateWithDataEx_t)hook_ex_symbol("CGImageDestinationCreateWithDataEx", (const void *)my_CreateWithDataEx, heic_tramp1);
	orig_consumer_ex = (CreateWithConsumerEx_t)hook_ex_symbol("CGImageDestinationCreateWithDataConsumerEx", (const void *)my_CreateWithDataConsumerEx, heic_tramp2);
	install_probes();
	say("loaded: inline HEIC->PNG + wallpaper diagnostics active");
}
