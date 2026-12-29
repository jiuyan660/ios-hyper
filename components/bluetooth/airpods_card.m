/*
 * The card that comes up when AirPods are opened beside the phone (libhakios-airpods.dylib, put into sharingd and the
 * services that draw the card by the kernel: etc/inject.conf).
 *
 * 1. sharingd judges how near they are with the U1/U2 chip where these two features are on, and there is no such chip
 *    here: with both off it goes by the strength of the Bluetooth signal, as iPhones without the chip do.
 *    Found by chashaochang (NX789J port, inject_sharing26.c, MPL-2.0; see NOTICE.md).
 *    That signal arrives weaker here than on an iPhone: -33 dB with the case against the back of the phone, -57 dB at most
 *    beside it (2026-12-28), and the card asks for -45. So sharingd's own settings for it, where they are not set, are
 *    answered with a lower limit (see NEAR).
 * 2. The card's pictures are a download of Apple's (SharingDeviceAssets), found through mobileassetd, which does not run
 *    here. A question for them (MAAssetQuery) is answered from the download's folder instead, where it is on the phone.
 *    Both askers go through it: Sharing (SFDeviceAssetManager) and ProductKit, which draws the card on iOS 27.
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define TYPE     @"com.apple.MobileAsset.SharingDeviceAssets"
#define ASSETS   @"/private/var/MobileAsset/AssetsV2/com_apple_MobileAsset_SharingDeviceAssets"
#define INSTALLED 2     /* MAAsset's state */

/* dB: the card comes up from here (more, and the AirPods of people nearby would bring it up), and goes below FAR */
#define NEAR    (-55)
#define FAR     (-70)

extern bool _os_feature_enabled_impl(const char *domain, const char *feature);
extern int64_t CFPrefs_GetInt64(CFStringRef domain, CFStringRef key, int32_t *error);

@interface NSObject (HakiosCard)
- (NSString *)assetType;
- (id)queryParams;
- (id)initWithAttributes:(NSDictionary *)attributes;
@end

static char folder_key;

static void
say(const char *format, ...)
{
	char line[300];
	va_list args;
	int length, fd;

	va_start(args, format);
	length = vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (length > 0 && (fd = open("/dev/console", O_WRONLY | O_NOCTTY)) >= 0) {
		write(fd, line, (size_t)MIN(length, (int)sizeof(line) - 1));
		close(fd);
	}
	NSLog(@"%s", line);
}

static bool
feature_enabled(const char *domain, const char *feature)
{
	if (domain != NULL && feature != NULL && strcmp(domain, "Sharing") == 0 &&
	    (strcmp(feature, "ni_estimator") == 0 || strcmp(feature, "AirPodsProxNiAsSampleProvider") == 0)) {
		return false;
	}
	return _os_feature_enabled_impl(domain, feature);
}

/* sharingd's settings, read as it starts and as they change: ppPairRSSI (new AirPods), ppStatusRSSI (known ones), ppExitRSSI */
static int64_t
prefs_int64(CFStringRef domain, CFStringRef key, int32_t *error)
{
	int32_t failed = 0;
	int64_t value = CFPrefs_GetInt64(domain, key, &failed);

	if ((failed != 0 || value == 0) && key != NULL && CFGetTypeID(key) == CFStringGetTypeID()) {
		bool near = CFEqual(key, CFSTR("ppPairRSSI")) || CFEqual(key, CFSTR("ppStatusRSSI"));

		if (near || CFEqual(key, CFSTR("ppExitRSSI"))) {
			static bool said;

			if (!said) {
				said = true;
				say("hakios-airpods: the card comes up from %d dB\n", NEAR);
			}
			failed = 0;
			value = near ? NEAR : FAR;
		}
	}
	if (error != NULL) {
		*error = failed;
	}
	return value;
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *ours, *theirs;
} interpose[] = {
	{ (const void *)feature_enabled, (const void *)_os_feature_enabled_impl },
	{ (const void *)prefs_int64, (const void *)CFPrefs_GetInt64 },
};

/* every text in the question's list of conditions, however it is nested */
static void
texts_of(id value, NSMutableSet *into)
{
	if ([value isKindOfClass:NSString.class]) {
		[into addObject:value];
	} else if ([value isKindOfClass:NSDictionary.class]) {
		for (id key in value) {
			texts_of(value[key], into);
		}
	} else if ([value conformsToProtocol:@protocol(NSFastEnumeration)]) {
		for (id one in value) {
			texts_of(one, into);
		}
	}
}

/* "AirPods1," of "AirPods1,3-v2" */
static NSString *
family_of(NSString *type)
{
	NSRange comma = [type rangeOfString:@","];

	return comma.location != NSNotFound ? [type substringToIndex:comma.location + 1] : type;
}

/* the sets on the phone that answer QUERY: the model asked for, or else one of its family, which looks nearly the same */
static NSArray *
answers(id query)
{
	NSFileManager *files = NSFileManager.defaultManager;
	NSMutableArray *exact = [NSMutableArray array], *near = [NSMutableArray array];
	NSMutableSet *asked = [NSMutableSet set], *families = [NSMutableSet set];

	texts_of([query queryParams], asked);
	for (NSString *text in asked) {
		if ([text containsString:@","]) {
			[families addObject:family_of(text)];
		}
	}
	for (NSString *name in [files contentsOfDirectoryAtPath:ASSETS error:nil]) {
		NSString *folder = [ASSETS stringByAppendingPathComponent:name], *type;
		NSDictionary *properties;
		id asset;

		if (![name hasSuffix:@".asset"]) {
			continue;
		}
		properties = [NSDictionary dictionaryWithContentsOfFile:[folder stringByAppendingPathComponent:@"Info.plist"]][@"MobileAssetProperties"];
		type = properties[@"ProductType"];
		if (![type isKindOfClass:NSString.class] || !([asked containsObject:type] || [families containsObject:family_of(type)])) {
			continue;
		}
		asset = [[objc_getClass("MAAsset") alloc] initWithAttributes:@{ @"AssetProperties": properties, @"AssetType": TYPE,
		    @"AssetId": name.stringByDeletingPathExtension, @"AssetState": @INSTALLED }];
		if (asset == nil) {
			continue;
		}
		objc_setAssociatedObject(asset, &folder_key, [folder stringByAppendingPathComponent:@"AssetData"], OBJC_ASSOCIATION_RETAIN);
		[[asked containsObject:type] ? exact : near addObject:asset];
	}
	say("hakios-airpods: %s asks for %s: %d of this model, %d alike\n", getprogname(),
	    [[asked.allObjects sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@" "].UTF8String,
	    (int)exact.count, (int)near.count);
	return exact.count > 0 ? exact : near;
}

/* true: QUERY is answered here */
static bool
answer(id query)
{
	NSArray *found;

	if (![[query assetType] isEqual:TYPE] || (found = answers(query)).count == 0) {
		return false;
	}
	[query setValue:found forKey:@"results"];
	return true;
}

static IMP
replace(Class class, const char *name, id block)
{
	Method method = class_getInstanceMethod(class, sel_registerName(name));

	if (method == NULL) {
		say("hakios-airpods: %s: no %s\n", getprogname(), name);
		return NULL;
	}
	return method_setImplementation(method, imp_implementationWithBlock(block));
}

__attribute__((constructor)) static void
start(void)
{
	Class query = objc_getClass("MAAssetQuery"), asset = objc_getClass("MAAsset");
	static void (*ask)(id, SEL, void (^)(long));
	static long (*ask_now)(id, SEL);
	static void (*download)(id, SEL, id, void (^)(long, NSError *));
	static id (*path)(id, SEL), (*url)(id, SEL), (*name)(id, SEL);

	if (query == Nil || asset == Nil) {
		say("hakios-airpods: %s: no asset queries\n", getprogname());
		return;
	}
	ask = (void (*)(id, SEL, void (^)(long)))replace(query, "queryMetaData:", ^(id self, void (^done)(long)) {
		if (!answer(self)) {
			ask(self, sel_registerName("queryMetaData:"), done);
		} else if (done != nil) {
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ done(0); });
		}
	});
	ask_now = (long (*)(id, SEL))replace(query, "queryMetaDataSync", ^long(id self) {
		return answer(self) ? 0 : ask_now(self, sel_registerName("queryMetaDataSync"));
	});
	/* ProductKit has what it was given downloaded even so: done at once, it is on the phone (every way to ask ends here) */
	download = (void (*)(id, SEL, id, void (^)(long, NSError *)))replace(asset, "startDownload:completionWithError:",
	    ^(id self, id options, void (^done)(long, NSError *)) {
		if (objc_getAssociatedObject(self, &folder_key) == nil) {
			download(self, sel_registerName("startDownload:completionWithError:"), options, done);
			return;
		}
		say("hakios-airpods: %s: a download of what is on the phone: done\n", getprogname());
		if (done != nil) {
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ done(0, nil); });
		}
	});
	path = (id (*)(id, SEL))replace(asset, "getLocalFilePath", ^id(id self) {
		return objc_getAssociatedObject(self, &folder_key) ?: path(self, sel_registerName("getLocalFilePath"));
	});
	/* (ProductKit stops the program at an asset without an ID; initWithAttributes: takes none from the dictionary) */
	name = (id (*)(id, SEL))replace(asset, "assetId", ^id(id self) {
		NSString *folder = objc_getAssociatedObject(self, &folder_key);

		return folder != nil ? folder.stringByDeletingLastPathComponent.lastPathComponent.stringByDeletingPathExtension :
		    name(self, sel_registerName("assetId"));
	});
	url = (id (*)(id, SEL))replace(asset, "getLocalFileUrl", ^id(id self) {
		NSString *folder = objc_getAssociatedObject(self, &folder_key);

		return folder != nil ? [NSURL fileURLWithPath:folder isDirectory:YES] : url(self, sel_registerName("getLocalFileUrl"));
	});
}
