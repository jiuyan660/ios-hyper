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
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct CGImageDestination *CGImageDestinationRef;
typedef struct CGDataConsumer *CGDataConsumerRef;

extern CGImageDestinationRef CGImageDestinationCreateWithURL(CFURLRef url, CFStringRef type, size_t count, CFDictionaryRef options);
extern CGImageDestinationRef CGImageDestinationCreateWithData(CFMutableDataRef data, CFStringRef type, size_t count, CFDictionaryRef options);
extern CGImageDestinationRef CGImageDestinationCreateWithDataConsumer(CGDataConsumerRef consumer, CFStringRef type, size_t count, CFDictionaryRef options);

typedef CGImageDestinationRef (*CreateWithURLEx_t)(CFURLRef, CFStringRef, size_t, CFDictionaryRef, CFErrorRef *);
typedef CGImageDestinationRef (*CreateWithDataEx_t)(CFMutableDataRef, CFStringRef, size_t, CFDictionaryRef, CFErrorRef *);
typedef CGImageDestinationRef (*CreateWithConsumerEx_t)(CGDataConsumerRef, CFStringRef, size_t, CFDictionaryRef, CFErrorRef *);
typedef bool (*Finalize_t)(CGImageDestinationRef);
typedef void *(*espresso_create_context_t)(int engine, int device_id);
typedef void *(*espresso_create_context_with_args_t)(int engine, int device_id, void *a2, void *a3);
typedef void *(*espresso_create_context_auto_t)(void);

static CreateWithURLEx_t orig_url_ex;
static CreateWithDataEx_t orig_data_ex;
static CreateWithConsumerEx_t orig_consumer_ex;
static Finalize_t orig_finalize;
static espresso_create_context_t orig_espresso_create_context;
static espresso_create_context_with_args_t orig_espresso_create_context_with_args;
static espresso_create_context_auto_t orig_espresso_create_context_auto;

/* Tiny ring table mapping CGImageDestinationRef -> path / rewrite flags for Finalize diagnostics */
struct dest_track {
	CGImageDestinationRef ref;
	bool was_heic;
	bool is_data;
	char path[260];
	char tail[80];
};
static struct dest_track g_dests[16];
static volatile int g_dest_lock;

static void
track_dest(CGImageDestinationRef ref, bool was_heic, bool is_data, const char *path)
{
	if (ref == NULL) return;
	while (__sync_lock_test_and_set(&g_dest_lock, 1)) {}
	int slot = -1;
	for (int i = 0; i < 16; i++) {
		if (g_dests[i].ref == ref || g_dests[i].ref == NULL) { slot = i; break; }
	}
	if (slot < 0) {
		static int rr;
		slot = (rr++) & 15;
	}
	g_dests[slot].ref = ref;
	g_dests[slot].was_heic = was_heic;
	g_dests[slot].is_data = is_data;
	if (path != NULL && path[0] != '\0') {
		strlcpy(g_dests[slot].path, path, sizeof(g_dests[slot].path));
		size_t len = strlen(path);
		const char *tail = len > 72 ? path + (len - 72) : path;
		strlcpy(g_dests[slot].tail, tail, sizeof(g_dests[slot].tail));
	} else {
		g_dests[slot].path[0] = '\0';
		g_dests[slot].tail[0] = '\0';
	}
	__sync_lock_release(&g_dest_lock);
}

static bool
take_dest(CGImageDestinationRef ref, struct dest_track *out)
{
	bool found = false;
	while (__sync_lock_test_and_set(&g_dest_lock, 1)) {}
	for (int i = 0; i < 16; i++) {
		if (g_dests[i].ref == ref) {
			*out = g_dests[i];
			g_dests[i].ref = NULL;
			found = true;
			break;
		}
	}
	__sync_lock_release(&g_dest_lock);
	return found;
}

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
	char line[512];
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
	CFStringRef out_type = writable(type, "url_ex");
	bool was_heic = (type != out_type);
	CGImageDestinationRef ref = orig_url_ex(url, out_type, count, options, err);
	char ubuf[260] = "";
	if (url != NULL && CFURLGetFileSystemRepresentation(url, true, (UInt8 *)ubuf, sizeof(ubuf))) {
		track_dest(ref, was_heic, false, ubuf);
		static int ulog;
		if (ulog < 16) {
			ulog++;
			const char *tail = ubuf;
			size_t ulen = strlen(ubuf);
			if (ulen > 72) {
				tail = ubuf + (ulen - 72);
			}
			char ebuf[128] = "none";
			if (err != NULL && *err != NULL) {
				CFStringRef ed = CFErrorCopyDescription(*err);
				if (ed != NULL) {
					CFStringGetCString(ed, ebuf, sizeof(ebuf), kCFStringEncodingUTF8);
					CFRelease(ed);
				}
			}
			say("url_ex(%s->%s) ok=%d err=%s tail=...%s",
			    (type && CFGetTypeID(type) == CFStringGetTypeID()) ? (CFStringGetCStringPtr(type, kCFStringEncodingUTF8) ?: "?") : "null",
			    (out_type && CFGetTypeID(out_type) == CFStringGetTypeID()) ? (CFStringGetCStringPtr(out_type, kCFStringEncodingUTF8) ?: "?") : "null",
			    ref != NULL, ebuf, tail);
		}
	} else {
		track_dest(ref, was_heic, false, NULL);
	}
	return ref;
}

static CGImageDestinationRef
my_CreateWithDataEx(CFMutableDataRef data, CFStringRef type, size_t count, CFDictionaryRef options, CFErrorRef *err)
{
	CFStringRef out_type = writable(type, "data_ex");
	bool was_heic = (type != out_type);
	CGImageDestinationRef ref = orig_data_ex(data, out_type, count, options, err);
	track_dest(ref, was_heic, true, NULL);
	static int dlog;
	if (was_heic && dlog < 12) {
		dlog++;
		char ebuf[128] = "none";
		if (err != NULL && *err != NULL) {
			CFStringRef ed = CFErrorCopyDescription(*err);
			if (ed != NULL) {
				CFStringGetCString(ed, ebuf, sizeof(ebuf), kCFStringEncodingUTF8);
				CFRelease(ed);
			}
		}
		say("data_ex(heic->png) ok=%d count=%zu err=%s", ref != NULL, count, ebuf);
	}
	return ref;
}

static CGImageDestinationRef
my_CreateWithDataConsumerEx(CGDataConsumerRef consumer, CFStringRef type, size_t count, CFDictionaryRef options, CFErrorRef *err)
{
	CFStringRef out_type = writable(type, "consumer_ex");
	bool was_heic = (type != out_type);
	CGImageDestinationRef ref = orig_consumer_ex(consumer, out_type, count, options, err);
	track_dest(ref, was_heic, true, NULL);
	return ref;
}

static bool
my_Finalize(CGImageDestinationRef dest)
{
	struct dest_track tr;
	bool tracked = take_dest(dest, &tr);
	bool ok = orig_finalize(dest);
	static int flog;
	if (tracked && (tr.was_heic || !ok || flog < 12)) {
		flog++;
		long long fsz = -1;
		unsigned char mg[4] = { 0, 0, 0, 0 };
		if (!tr.is_data && tr.path[0] != '\0') {
			struct stat st;
			if (stat(tr.path, &st) == 0) {
				fsz = (long long)st.st_size;
				int fd = open(tr.path, O_RDONLY | O_CLOEXEC);
				if (fd >= 0) {
					(void)read(fd, mg, 4);
					close(fd);
				}
			}
		}
		say("finalize ok=%d heic->png=%d data=%d size=%lld magic=%02x%02x%02x%02x tail=...%s",
		    (int)ok, (int)tr.was_heic, (int)tr.is_data, fsz, mg[0], mg[1], mg[2], mg[3], tr.tail);
	}
	return ok;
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
extern char heic_tramp0[], heic_tramp1[], heic_tramp2[], heic_tramp3[], heic_tramp4[], heic_tramp5[], heic_tramp6[], heic_tramp7[];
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
	".p2align 4\n"
	"_heic_tramp6:\n"
	"  nop\n nop\n nop\n nop\n"
	"  ldr x16, 7f\n br x16\n"
	"7: .quad 0\n"
	".p2align 4\n"
	"_heic_tramp7:\n"
	"  nop\n nop\n nop\n nop\n"
	"  ldr x16, 8f\n br x16\n"
	"8: .quad 0\n"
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
static IMP orig_alert_create;
static IMP orig_nscache_set_cost;

static void
hook_nscache_set_cost(id self, SEL _cmd, id obj, id key, unsigned long cost)
{
	if (obj == nil || key == nil) {
		static int warned;
		if (warned < 8) {
			warned++;
			char kb[128];
			say("NSCache guard: skipped nil %s (key=%s cost=%lu)",
			    obj == nil ? "object" : "key", obj_desc(key, kb, sizeof(kb)), cost);
		}
		return;
	}
	((void (*)(id, SEL, id, id, unsigned long))orig_nscache_set_cost)(self, _cmd, obj, key, cost);
}

static id
hook_alert_create(id self, SEL _cmd, id title, id message, long style)
{
	if (title != nil || message != nil) {
		char tb[160], mb[220];
		say("PROBE ALERT style=%ld title=%s msg=%s",
		    style, obj_desc(title, tb, sizeof(tb)), obj_desc(message, mb, sizeof(mb)));
		log_backtrace("alert");
	}
	return ((id (*)(id, SEL, id, id, long))orig_alert_create)(self, _cmd, title, message, style);
}

static IMP
swizzle_class_method(Class cls, const char *selName, IMP newImp)
{
	if (cls == Nil) return NULL;
	Method m = class_getClassMethod(cls, sel_registerName(selName));
	if (m == NULL) return NULL;
	return method_setImplementation(m, newImp);
}

static void
log_save_err_1(id self, SEL _cmd, id err)
{
	(void)self;
	char eb[220];
	say("PROBE save-err sel=%s err=%s", sel_getName(_cmd), obj_desc(err, eb, sizeof(eb)));
	log_backtrace("save-err");
}

static IMP orig_pp_presentErr;
static void
hook_pp_presentErr(id self, SEL _cmd, id err)
{
	log_save_err_1(self, _cmd, err);
	((void (*)(id, SEL, id))orig_pp_presentErr)(self, _cmd, err);
}

static IMP orig_pp_didSave;
static void
hook_pp_didSave(id self, SEL _cmd, BOOL ok, id err)
{
	char eb[220];
	say("PROBE editor didSave ok=%d err=%s", (int)ok, obj_desc(err, eb, sizeof(eb)));
	if (!ok || err != nil) log_backtrace("didSave");
	((void (*)(id, SEL, BOOL, id))orig_pp_didSave)(self, _cmd, ok, err);
}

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
	/*
	 * Keep Espresso untouched by default (on modern/full system images forcing
	 * is_virtual_machine=true + CPU (0, -1) crashes PhotosPosterProvider with
	 * SIGSEGV far=8 in Espresso+0x5ec63c). Opt back in only with espresso_cpu=1.
	 */
	char args[1024] = "";
	size_t sz = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &sz, NULL, 0) != 0 || strstr(args, "espresso_cpu=1") == NULL) {
		say("Espresso CPU fallback skipped (default; pass espresso_cpu=1 if .metallib is pruned)");
		return;
	}
	dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_LAZY);
	orig_espresso_create_context = (espresso_create_context_t)hook_ex_symbol(
	    "espresso_create_context", (const void *)my_espresso_create_context, heic_tramp3);
	orig_espresso_create_context_with_args = (espresso_create_context_with_args_t)hook_ex_symbol(
	    "espresso_create_context_with_args", (const void *)my_espresso_create_context_with_args, heic_tramp4);
	orig_espresso_create_context_auto = (espresso_create_context_auto_t)hook_ex_symbol(
	    "espresso_create_context_auto", (const void *)my_espresso_create_context_auto, heic_tramp5);
	say("Espresso CPU fallback enabled via espresso_cpu=1");
}

/*
 * In PhotosPosterProvider on iOS 27 (24A437), saving a photo wallpaper calls
 * -[ApplyBlurmap applyBackgroundUsingConfig:...] in CCPortrait.bundle, which aborts
 * via brk #1 (SIGABRT) when intermediate CoreImage outputs (image/image1As_sRGB/image2As_sRGB)
 * come back nil. Returning nil matches ApplyBlurmap's own non-fatal failure branch so
 * PhotoImaging falls back cleanly to the unblurred photo instead of crashing the editor.
 */
static id
hakios_blur_out_image(id self, SEL _cmd)
{
	(void)_cmd;
	Ivar iv = class_getInstanceVariable(object_getClass(self), "_img");
	id img = iv ? object_getIvar(self, iv) : nil;
	if (img == nil) return nil;
	((id (*)(id, SEL))objc_msgSend)(img, sel_registerName("retain"));
	return ((id (*)(id, SEL))objc_msgSend)(img, sel_registerName("autorelease"));
}

static id
hakios_blur_out_forward(id self, SEL _cmd, SEL aSel)
{
	(void)_cmd;
	Ivar iv = class_getInstanceVariable(object_getClass(self), "_img");
	id img = iv ? object_getIvar(self, iv) : nil;
	const char *sn = aSel ? sel_getName(aSel) : "(null)";
	static const char *seen[16];
	static int nseen;
	bool logged = false;
	for (int i = 0; i < nseen; i++) {
		if (seen[i] == sn || (seen[i] && sn && strcmp(seen[i], sn) == 0)) { logged = true; break; }
	}
	if (img != nil && aSel != NULL && class_respondsToSelector(object_getClass(img), aSel)) {
		if (!logged && nseen < 16) {
			seen[nseen++] = sn;
			say("HakiosCCBlurOutput forwarding -%s to %s", sn, object_getClassName(img));
		}
		return img;
	}
	if (!logged && nseen < 16) {
		seen[nseen++] = sn;
		say("HakiosCCBlurOutput unknown selector -%s (not faked)", sn);
	}
	return nil;
}

static void
hakios_blur_out_dealloc(id self, SEL _cmd)
{
	(void)_cmd;
	Class cls = object_getClass(self);
	Ivar iv = class_getInstanceVariable(cls, "_img");
	if (iv) {
		id img = object_getIvar(self, iv);
		if (img) {
			object_setIvar(self, iv, nil);
			((void (*)(id, SEL))objc_msgSend)(img, sel_registerName("release"));
		}
	}
	struct objc_super sup = { .receiver = self, .super_class = class_getSuperclass(cls) };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}

static Class
hakios_blur_out_class(void)
{
	static Class cls = Nil;
	if (cls != Nil) return cls;
	Class existing = objc_getClass("HakiosCCBlurOutput");
	if (existing != Nil) { cls = existing; return cls; }
	Class nsObj = objc_getClass("NSObject");
	if (nsObj == Nil) return Nil;
	Class c = objc_allocateClassPair(nsObj, "HakiosCCBlurOutput", 0);
	if (c == Nil) return Nil;
	class_addIvar(c, "_img", sizeof(id), __alignof__(id), "@");
	class_addMethod(c, sel_registerName("image"), (IMP)hakios_blur_out_image, "@@:");
	class_addMethod(c, sel_registerName("outputImage"), (IMP)hakios_blur_out_image, "@@:");
	class_addMethod(c, sel_registerName("image1As_sRGB"), (IMP)hakios_blur_out_image, "@@:");
	class_addMethod(c, sel_registerName("image2As_sRGB"), (IMP)hakios_blur_out_image, "@@:");
	class_addMethod(c, sel_registerName("forwardingTargetForSelector:"), (IMP)hakios_blur_out_forward, "@@::");
	class_addMethod(c, sel_registerName("dealloc"), (IMP)hakios_blur_out_dealloc, "v@:");
	objc_registerClassPair(c);
	cls = c;
	return cls;
}

static id
hook_cc_apply_background(id self, SEL _cmd, id config, id blurMap, id alpha, id gainMap,
    id inputImage, id luma, id chroma, id halfRes1, id halfRes2, float scale,
    BOOL coreImageRender, int version, id context, id captureFolderMiscPath)
{
	(void)self; (void)_cmd; (void)config; (void)blurMap; (void)alpha; (void)gainMap;
	(void)luma; (void)chroma; (void)halfRes1; (void)halfRes2;
	(void)scale; (void)coreImageRender; (void)version; (void)context; (void)captureFolderMiscPath;
	id out = nil;
	if (inputImage != nil) {
		Class c = hakios_blur_out_class();
		if (c != Nil) {
			id obj = ((id (*)(id, SEL))objc_msgSend)((id)c, sel_registerName("alloc"));
			obj = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("init"));
			Ivar iv = class_getInstanceVariable(c, "_img");
			if (obj != nil && iv != NULL) {
				((id (*)(id, SEL))objc_msgSend)(inputImage, sel_registerName("retain"));
				object_setIvar(obj, iv, inputImage);
				out = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("autorelease"));
			}
		}
		if (out == nil) out = inputImage;
	}
	static int said;
	if (said < 6) {
		said++;
		const char *cname = inputImage ? object_getClassName(inputImage) : "nil";
		const char *oname = out ? object_getClassName(out) : "nil";
		say("CCPortrait: ApplyBlurmap applyBackground bypassed -> %s (inCls=%s, prevent SIGABRT/nil-dict)",
		    oname ? oname : "?", cname ? cname : "?");
	}
	return out;
}

typedef struct { double x, y, width, height; } hk_cgrect_t;
typedef id (*ci_apply_opts_fn)(id, SEL, hk_cgrect_t, id, id);
typedef id (*ci_apply_fn)(id, SEL, hk_cgrect_t, id);
static ci_apply_opts_fn orig_ci_color_apply_opts;
static ci_apply_fn orig_ci_color_apply;

static hk_cgrect_t
ci_image_extent(id img)
{
	hk_cgrect_t z = { 0, 0, 0, 0 };
	if (img == nil) return z;
	SEL es = sel_registerName("extent");
	if (!class_respondsToSelector(object_getClass(img), es)) return z;
	return ((hk_cgrect_t (*)(id, SEL))objc_msgSend)(img, es);
}

static bool
hk_rect_finite_valid(hk_cgrect_t e)
{
	return (e.width > 1.0 && e.width < 32768.0 && e.height > 1.0 && e.height < 32768.0 &&
	        e.x > -32768.0 && e.x < 32768.0 && e.y > -32768.0 && e.y < 32768.0);
}

static hk_cgrect_t hk_last_valid_extent;
static bool hk_has_valid_extent;

static id
ci_first_image_arg(id args, hk_cgrect_t call_extent)
{
	if (args == nil) return nil;
	Class arrCls = objc_getClass("NSArray");
	Class imgCls = objc_getClass("CIImage");
	if (arrCls == Nil || imgCls == Nil) return nil;
	if (!((BOOL (*)(id, SEL, Class))objc_msgSend)(args, sel_registerName("isKindOfClass:"), arrCls)) return nil;
	unsigned long cnt = ((unsigned long (*)(id, SEL))objc_msgSend)(args, sel_registerName("count"));
	id first_img = nil;
	for (unsigned long i = 0; i < cnt; i++) {
		id item = ((id (*)(id, SEL, unsigned long))objc_msgSend)(args, sel_registerName("objectAtIndex:"), i);
		if (item != nil && ((BOOL (*)(id, SEL, Class))objc_msgSend)(item, sel_registerName("isKindOfClass:"), imgCls)) {
			hk_cgrect_t e = ci_image_extent(item);
			if (hk_rect_finite_valid(e)) {
				hk_last_valid_extent = e;
				hk_has_valid_extent = true;
				return item;
			}
			if (first_img == nil) first_img = item;
		}
	}
	if (first_img != nil && class_respondsToSelector(object_getClass(first_img), sel_registerName("imageByCroppingToRect:"))) {
		hk_cgrect_t safe = hk_rect_finite_valid(call_extent) ? call_extent :
		    (hk_has_valid_extent ? hk_last_valid_extent : (hk_cgrect_t){ 0.0, 0.0, 1284.0, 2778.0 });
		if (hk_rect_finite_valid(call_extent)) {
			hk_last_valid_extent = call_extent;
			hk_has_valid_extent = true;
		}
		return ((id (*)(id, SEL, hk_cgrect_t))objc_msgSend)(first_img, sel_registerName("imageByCroppingToRect:"), safe);
	}
	/* Never return nil: PhotoImaging inserts result into NSDictionary literal (NSInvalidArgumentException). */
	return first_img;
}

static void
ci_log_kernel_fallback(id kernel, id chosen, const char *which)
{
	static int logged;
	if (logged >= 12) return;
	logged++;
	char kname[96] = "?";
	SEL nameSel = sel_registerName("name");
	if (kernel != nil && class_respondsToSelector(object_getClass(kernel), nameSel)) {
		id s = ((id (*)(id, SEL))objc_msgSend)(kernel, nameSel);
		if (s != nil && CFGetTypeID((CFTypeRef)s) == CFStringGetTypeID()) {
			CFStringGetCString((CFStringRef)s, kname, sizeof(kname), kCFStringEncodingUTF8);
		}
	}
	hk_cgrect_t e = ci_image_extent(chosen);
	say("CIColorKernel %s nil output for '%s' -> pass-through CIImage (%.0f,%.0f %.0fx%.0f)",
	    which, kname, e.x, e.y, e.width, e.height);
}

static id
hook_ci_color_apply_opts(id self, SEL _cmd, hk_cgrect_t extent, id args, id opts)
{
	id out = orig_ci_color_apply_opts ? orig_ci_color_apply_opts(self, _cmd, extent, args, opts) : nil;
	if (out == nil) {
		id fallback = ci_first_image_arg(args, extent);
		if (fallback != nil) {
			ci_log_kernel_fallback(self, fallback, "applyWithExtent:arguments:options:");
			return fallback;
		}
	}
	return out;
}

static id
hook_ci_color_apply(id self, SEL _cmd, hk_cgrect_t extent, id args)
{
	id out = orig_ci_color_apply ? orig_ci_color_apply(self, _cmd, extent, args) : nil;
	if (out == nil) {
		id fallback = ci_first_image_arg(args, extent);
		if (fallback != nil) {
			ci_log_kernel_fallback(self, fallback, "applyWithExtent:arguments:");
			return fallback;
		}
	}
	return out;
}

static long
hook_edit_ai_tools_supported(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	static int logged;
	if (logged++ < 4) {
		say("PFEditAIAvailability +editAIToolsSupported -> 0 (no ANE/Gen Model on popsicle)");
	}
	return 0;
}

static BOOL
hook_edit_ai_bool_no(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static void
install_probes(void)
{
	const char *pn = getprogname();
	if (pn != NULL && (strcmp(pn, "PhotosPosterProvider") == 0 || strcmp(pn, "PosterBoard") == 0)) {
		dlopen("/System/Library/PrivateFrameworks/PhotosFormats.framework/PhotosFormats", RTLD_LAZY);
		Class ea = objc_getClass("PFEditAIAvailability");
		if (ea != Nil) {
			IMP old_sup = swizzle_class_method(ea, "editAIToolsSupported", (IMP)hook_edit_ai_tools_supported);
			IMP old_gen = swizzle_class_method(ea, "isGenerativeEditsSupported", (IMP)hook_edit_ai_bool_no);
			IMP old_ai  = swizzle_class_method(ea, "isEditAISupported", (IMP)hook_edit_ai_bool_no);
			say("PFEditAIAvailability (%s): tools=%s gen=%s ai=%s", pn,
			    old_sup ? "ok" : "miss", old_gen ? "ok" : "miss", old_ai ? "ok" : "miss");
		} else {
			say("PFEditAIAvailability (%s): class missing", pn);
		}
		install_espresso_cpu_fallback();
		Class cik = objc_getClass("CIColorKernel");
		if (cik != Nil) {
			orig_ci_color_apply_opts = (ci_apply_opts_fn)swizzle_cls(cik, "applyWithExtent:arguments:options:", (IMP)hook_ci_color_apply_opts);
			orig_ci_color_apply = (ci_apply_fn)swizzle_cls(cik, "applyWithExtent:arguments:", (IMP)hook_ci_color_apply);
			say("CIColorKernel nil-fallback (%s): opts=%s plain=%s", pn,
			    orig_ci_color_apply_opts ? "ok" : "miss", orig_ci_color_apply ? "ok" : "miss");
		}
		Class ac = objc_getClass("UIAlertController");
		if (ac != Nil) {
			orig_alert_create = swizzle_class_method(ac, "alertControllerWithTitle:message:preferredStyle:", (IMP)hook_alert_create);
			say("UIAlertController probe (%s): %s", pn, orig_alert_create ? "ok" : "miss");
		}
	}
	if (pn != NULL && strcmp(pn, "PhotosPosterProvider") == 0) {
		Class nsc = objc_getClass("NSCache");
		if (nsc != Nil) {
			orig_nscache_set_cost = swizzle_cls(nsc, "setObject:forKey:cost:", (IMP)hook_nscache_set_cost);
			say("NSCache nil-guard (PhotosPosterProvider): %s", orig_nscache_set_cost ? "ok" : "miss");
		}
		dlopen("/System/Library/VideoProcessors/CCPortrait.bundle/CCPortrait", RTLD_LAZY);
		Class ab = objc_getClass("ApplyBlurmap");
		if (ab != Nil) {
			SEL abSel = sel_registerName("applyBackgroundUsingConfig:inputBlurMap:inputAlpha:inputGainMap:"
			    "inputImage:inputLuma:inputChroma:inputHalfRes1:inputHalfRes2:scale:coreImageRender:"
			    "version:context:captureFolderMiscPath:");
			Method abm = class_getInstanceMethod(ab, abSel);
			if (abm != NULL) {
				const char *enc = method_getTypeEncoding(abm);
				method_setImplementation(abm, (IMP)hook_cc_apply_background);
				say("CCPortrait guard: ApplyBlurmap hooked (enc=%s)", enc ? enc : "?");
			} else {
				say("CCPortrait guard: ApplyBlurmap selector missing");
			}
		} else {
			say("CCPortrait guard: ApplyBlurmap class missing");
		}
		dlopen("/System/Library/PrivateFrameworks/PhotosPosterUI.framework/PhotosPosterUI", RTLD_LAZY);
		Class ed = objc_getClass("PUWallpaperPosterEditorController");
		orig_pp_didFinish = swizzle_cls(ed, "picker:didFinishPicking:", (IMP)hook_pp_didFinish);
		orig_pp_handleResults = swizzle_cls(ed, "_handlePhotoPickerResults:", (IMP)hook_pp_handleResults);
		orig_pp_presDismiss = swizzle_cls(ed, "presentationControllerDidDismiss:", (IMP)hook_pp_presDismiss);
		orig_pp_cancelEditor = swizzle_cls(ed, "_dismissPosterConfigurationViewControllerAndCancelEditor", (IMP)hook_pp_cancelEditor);
		orig_pp_didLoadMedia = swizzle_cls(ed, "_didLoadMediaFromPhotoPickerWithAssetUUID:succeeded:error:", (IMP)hook_pp_didLoadMedia);
		if (ed != Nil) {
			orig_pp_presentErr = swizzle_cls(ed, "_presentErrorAlertForError:", (IMP)hook_pp_presentErr);
			if (!orig_pp_presentErr) orig_pp_presentErr = swizzle_cls(ed, "_showErrorAlert:", (IMP)hook_pp_presentErr);
			orig_pp_didSave = swizzle_cls(ed, "_didSavePosterWithSuccess:error:", (IMP)hook_pp_didSave);
			unsigned int nm = 0;
			Method *ms = class_copyMethodList(ed, &nm);
			int matched = 0;
			for (unsigned int i = 0; i < nm && matched < 24; i++) {
				const char *sn = sel_getName(method_getName(ms[i]));
				if (sn && (strstr(sn, "save") || strstr(sn, "Save") || strstr(sn, "finalize") ||
				           strstr(sn, "Finalize") || strstr(sn, "error") || strstr(sn, "Error") ||
				           strstr(sn, "Alert") || strstr(sn, "alert"))) {
					say("editor sel: %s", sn);
					matched++;
				}
			}
			free(ms);
		}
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
	orig_finalize = (Finalize_t)hook_ex_symbol("CGImageDestinationFinalize", (const void *)my_Finalize, heic_tramp6);
	install_probes();
	say("loaded: inline HEIC->PNG + finalize/alert wallpaper diagnostics active");
}
