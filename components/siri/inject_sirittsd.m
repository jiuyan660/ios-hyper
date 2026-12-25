/*
 * inject_sirittsd.m — 注入 sirittsd，修复精简系统卷缺失离线语音库导致 Siri 无声
 *
 * 根因：
 *   1. 系统卷瘦身脚本剔除了 TextToSpeechMauiSupport.framework/TTSResources 中的 .dat 语音库与 common/ 目录；
 *   2. 苹果云端 Osprey TTS (dejavu.apple.com) 要求 mTLS 设备证书，握手失败；
 *   3. MobileAsset 在线下载的新款 Gryphon 神经语音包为 AEA 硬件加密，无 SEP 密钥无法解密。
 *
 * 方案：
 *   当系统卷缺少 TextToSpeechMauiSupport.framework/TTSResources/common/clm.dat，
 *   且数据分区存在持久化的离线中文语音库 /var/mobile/Library/HakiosTTS/TextToSpeechMauiSupport.framework 时，
 *   拦截 CFBundleCreate / NSBundle / SiriTTSSynthesisEngine / open / fopen / opendir，
 *   将 TextToSpeechMauiSupport.framework 透明重定向到持久化目录，使苹果原版 Vocalizer (Tingting) 引擎正常初始化并发声。
 */

#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <stdarg.h>
#include <unistd.h>

typedef void (*MSHookFunction_t)(void *symbol, void *replace, void **result);

static const char *const kOrigMaui =
    "/System/Library/PrivateFrameworks/TextToSpeechMauiSupport.framework";
static const char *const kOrigCommonDat =
    "/System/Library/PrivateFrameworks/TextToSpeechMauiSupport.framework/TTSResources/common/clm.dat";
static const char *const kNewMaui =
    "/var/mobile/Library/HakiosTTS/TextToSpeechMauiSupport.framework";

static const char *remap_cpath(const char *path, char *buf, size_t bufsz) {
    if (!path) return NULL;
    size_t olen = strlen(kOrigMaui);
    if (strncmp(path, kOrigMaui, olen) == 0 && (path[olen] == '/' || path[olen] == '\0')) {
        snprintf(buf, bufsz, "%s%s", kNewMaui, path + olen);
        char *p;
        while ((p = strstr(buf, "//")) != NULL) {
            memmove(p, p + 1, strlen(p));
        }
        return buf;
    }
    return path;
}

static NSString *remap_nspath(NSString *p) {
    if (!p || ![p isKindOfClass:[NSString class]]) return p;
    NSString *orig = @(kOrigMaui);
    if ([p hasPrefix:orig]) {
        NSString *sub = [p substringFromIndex:[orig length]];
        while ([sub containsString:@"//"]) {
            sub = [sub stringByReplacingOccurrencesOfString:@"//" withString:@"/"];
        }
        return [@(kNewMaui) stringByAppendingString:sub];
    }
    return p;
}

static id (*orig_bundleWithPath)(id, SEL, NSString *) = NULL;
static id my_bundleWithPath(id self, SEL _cmd, NSString *path) {
    return orig_bundleWithPath(self, _cmd, remap_nspath(path));
}

static id (*orig_bundleWithURL)(id, SEL, NSURL *) = NULL;
static id my_bundleWithURL(id self, SEL _cmd, NSURL *url) {
    if (url && [url isFileURL]) {
        NSString *oldp = [url path];
        NSString *newp = remap_nspath(oldp);
        if (newp != oldp) url = [NSURL fileURLWithPath:newp];
    }
    return orig_bundleWithURL(self, _cmd, url);
}

static id (*orig_initWithPath)(id, SEL, NSString *) = NULL;
static id my_initWithPath(id self, SEL _cmd, NSString *path) {
    return orig_initWithPath(self, _cmd, remap_nspath(path));
}

static id (*orig_initWithURL)(id, SEL, NSURL *) = NULL;
static id my_initWithURL(id self, SEL _cmd, NSURL *url) {
    if (url && [url isFileURL]) {
        NSString *oldp = [url path];
        NSString *newp = remap_nspath(oldp);
        if (newp != oldp) url = [NSURL fileURLWithPath:newp];
    }
    return orig_initWithURL(self, _cmd, url);
}

static id (*orig_initVoiceResErr)(id, SEL, NSString *, NSString *, NSError **) = NULL;
static id my_initVoiceResErr(id self, SEL _cmd, NSString *vp, NSString *rp, NSError **err) {
    return orig_initVoiceResErr(self, _cmd, remap_nspath(vp), remap_nspath(rp), err);
}

static CFBundleRef (*orig_CFBundleCreate)(CFAllocatorRef, CFURLRef) = NULL;
static CFBundleRef my_CFBundleCreate(CFAllocatorRef alloc, CFURLRef url) {
    if (url) {
        char pbuf[1024];
        if (CFURLGetFileSystemRepresentation(url, true, (UInt8 *)pbuf, sizeof(pbuf))) {
            char nbuf[1024];
            const char *np = remap_cpath(pbuf, nbuf, sizeof(nbuf));
            if (np != pbuf) {
                CFURLRef nurl = CFURLCreateFromFileSystemRepresentation(
                    alloc, (const UInt8 *)np, (CFIndex)strlen(np), true);
                CFBundleRef res = orig_CFBundleCreate(alloc, nurl);
                if (nurl) CFRelease(nurl);
                return res;
            }
        }
    }
    return orig_CFBundleCreate(alloc, url);
}

static int (*orig_open)(const char *, int, ...) = NULL;
static int my_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    char buf[1024];
    const char *p = remap_cpath(path, buf, sizeof(buf));
    return (flags & O_CREAT) ? orig_open(p, flags, mode) : orig_open(p, flags);
}

static FILE *(*orig_fopen)(const char *, const char *) = NULL;
static FILE *my_fopen(const char *path, const char *mode) {
    char buf[1024];
    const char *p = remap_cpath(path, buf, sizeof(buf));
    return orig_fopen(p, mode);
}

static DIR *(*orig_opendir)(const char *) = NULL;
static DIR *my_opendir(const char *path) {
    char buf[1024];
    const char *p = remap_cpath(path, buf, sizeof(buf));
    return orig_opendir(p);
}

/* 跳过苹果云端 Osprey / PCC TTS（mTLS 握手会被断开并阻塞 5~15 秒），直接 12ms 启动本地离线合成 */
static uint8_t (*orig_disableServerTTS)(void *self) = NULL;
static uint8_t my_disableServerTTS(void *self) {
    (void)self;
    return 1; /* Swift Optional<Bool>.some(true) */
}

/* 当请求携带过期/失效的 audioSessionID 时回退至本进程有效会话，避免报 sessionID not valid / errno 'ini?' 无声 */
static id (*orig_retrieveSession)(id, SEL, unsigned int) = NULL;
static id my_retrieveSession(id self, SEL _cmd, unsigned int sid) {
    id s = orig_retrieveSession ? orig_retrieveSession(self, _cmd, sid) : nil;
    if (!s && sid != 0) {
        return [AVAudioSession sharedInstance];
    }
    return s;
}

static unsigned int (*orig_audioSessionId)(id, SEL) = NULL;
static unsigned int my_audioSessionId(id self, SEL _cmd) {
    unsigned int sid = orig_audioSessionId ? orig_audioSessionId(self, _cmd) : 0;
    if (sid != 0 && orig_retrieveSession) {
        id s = orig_retrieveSession([AVAudioSession class], sel_registerName("retrieveSessionWithID:"), sid);
        if (!s) {
            return ((unsigned int (*)(id, SEL))objc_msgSend)([AVAudioSession sharedInstance],
                                                             sel_registerName("opaqueSessionID"));
        }
    }
    return sid;
}

__attribute__((constructor))
static void hakios_sirittsd_init(void) {
    void *sub = dlopen("/var/jb/usr/lib/libsubstrate.dylib", RTLD_NOW);
    if (!sub) sub = dlopen("/var/jb/Library/Frameworks/CydiaSubstrate.framework/CydiaSubstrate", RTLD_NOW);
    MSHookFunction_t hook = sub ? (MSHookFunction_t)dlsym(sub, "MSHookFunction") : NULL;

    /* 1. 始终启用 disableServerTTS（跳过 Osprey 云端超时）及失效 AudioSession 自动回退 */
    if (hook) {
        void *fw = dlopen("/System/Library/PrivateFrameworks/SiriTTSService.framework/SiriTTSService", RTLD_NOW);
        void *sym = dlsym(fw ? fw : RTLD_DEFAULT, "$s14SiriTTSService16InternalSettingsC16disableServerTTSSbSgvgTj");
        if (!sym) sym = dlsym(fw ? fw : RTLD_DEFAULT, "$s14SiriTTSService16InternalSettingsC16disableServerTTSSbSgvg");
        if (sym) {
            hook(sym, (void *)my_disableServerTTS, (void **)&orig_disableServerTTS);
        }
    }
    Class avs = objc_getClass("AVAudioSession");
    if (avs) {
        Method ms = class_getClassMethod(avs, sel_registerName("retrieveSessionWithID:"));
        if (ms) orig_retrieveSession = (id(*)(id, SEL, unsigned int))method_setImplementation(ms, (IMP)my_retrieveSession);
    }
    Class req = objc_getClass("SiriTTSSpeechRequest");
    if (req) {
        Method mr = class_getInstanceMethod(req, sel_registerName("audioSessionId"));
        if (!mr) mr = class_getInstanceMethod(req, sel_registerName("audioSessionID"));
        if (mr) orig_audioSessionId = (unsigned int(*)(id, SEL))method_setImplementation(mr, (IMP)my_audioSessionId);
    }

    /* 2. 若系统卷缺少离线语音库且数据分区存在持久化语音库，则透明重定向 MauiSupport */
    if (access(kOrigCommonDat, R_OK) == 0) return;
    if (access(kNewMaui, R_OK) != 0) return;

    Class bCls = [NSBundle class];
    Method mb1 = class_getClassMethod(bCls, @selector(bundleWithPath:));
    if (mb1) orig_bundleWithPath = (id(*)(id, SEL, NSString *))method_setImplementation(mb1, (IMP)my_bundleWithPath);
    Method mb2 = class_getClassMethod(bCls, @selector(bundleWithURL:));
    if (mb2) orig_bundleWithURL = (id(*)(id, SEL, NSURL *))method_setImplementation(mb2, (IMP)my_bundleWithURL);
    Method mb3 = class_getInstanceMethod(bCls, @selector(initWithPath:));
    if (mb3) orig_initWithPath = (id(*)(id, SEL, NSString *))method_setImplementation(mb3, (IMP)my_initWithPath);
    Method mb4 = class_getInstanceMethod(bCls, @selector(initWithURL:));
    if (mb4) orig_initWithURL = (id(*)(id, SEL, NSURL *))method_setImplementation(mb4, (IMP)my_initWithURL);

    Class eng = objc_getClass("SiriTTSSynthesisEngine");
    if (eng) {
        Method m1 = class_getInstanceMethod(eng, sel_registerName("initWithVoicePath:resourcePath:error:"));
        if (m1) orig_initVoiceResErr = (id(*)(id, SEL, NSString *, NSString *, NSError **))method_setImplementation(m1, (IMP)my_initVoiceResErr);
    }

    if (hook) {
        hook((void *)CFBundleCreate, (void *)my_CFBundleCreate, (void **)&orig_CFBundleCreate);
        hook((void *)open, (void *)my_open, (void **)&orig_open);
        hook((void *)fopen, (void *)my_fopen, (void **)&orig_fopen);
        hook((void *)opendir, (void *)my_opendir, (void **)&orig_opendir);
    }
}
