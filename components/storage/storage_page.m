/*
 * Settings > General > iPhone Storage, measured by Settings itself while the page is open (libhakios-storagepage.dylib,
 * put into Preferences by the kernel: etc/inject.conf).
 *
 * iOS leaves this to spaceattributiond, which needs a volume that can tell clones apart; ours cannot (space_idle.m), and
 * made to run anyway the daemon walked all of /private/var whenever it liked, which held up every other access to it.
 * Here only the folders of the installed applications are added up, once an hour at most, in the background, with a
 * rest every few hundred files and a limit for each application. What is left of the used space is iOS and system data.
 *
 * The idea, to answer SAAppSizer in Settings with limited walks, is from chashaochang's NX789J port
 * (RedwoodStorageFix, MPL-2.0; see NOTICE.md). Lines on /dev/console: "hakios-storage: ...".
 */
#import <Foundation/Foundation.h>
#include <dirent.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define FILES_AN_APP    100000
#define FILES_IN_ALL    600000
#define DEPTH           12
#define REST_EVERY      400             /* files */
#define REST            2000            /* microseconds */
#define FRESH           3600            /* seconds an answer is good for */

@interface NSObject (HakiosStorage)
+ (id)defaultWorkspace;
- (NSArray *)allInstalledApplications;
- (NSString *)bundleIdentifier;
- (NSURL *)bundleURL;
- (NSURL *)dataContainerURL;
- (NSDictionary<NSString *, NSURL *> *)groupContainerURLs;
+ (id)sizeWithFixedSize:(uint64_t)fixed dataSize:(uint64_t)data;
- (void)setPhysicalSize:(uint64_t)size;
- (void)setFixedSize:(uint64_t)size;
- (void)setDataSize:(uint64_t)size;
- (void)setDiskCapacity:(uint64_t)size;
- (void)setDiskUsed:(uint64_t)size;
- (void)setRawDiskedUsed:(uint64_t)size;
- (void)setAPFSDiskUsed:(uint64_t)size;
- (void)updateBundleIDs:(id)identifiers withAppSize:(id)size;
- (id)systemApp;
- (id)systemDataApp;
- (void)populateAppsData;
- (void)updateTimestamp;
- (void)setStatus:(long)status;
- (void)setCapacity:(uint64_t)size;
- (void)setUsed:(uint64_t)size;
- (void)setRawUsed:(uint64_t)size;
- (void)setMountedOn:(NSString *)path;
@end

typedef BOOL (^sizes_handler)(id results, NSError *error);
typedef void (^volume_handler)(id info, NSError *error);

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
}

struct walk {
	int app_left, all_left;
	unsigned seen;
};

/* the space a folder's files take; links are not followed */
static uint64_t
folder_size(int parent, const char *name, int depth, struct walk *walk)
{
	int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	uint64_t size = 0;
	struct dirent *entry;
	DIR *folder;

	if (fd < 0) {
		return 0;
	}
	if ((folder = fdopendir(fd)) == NULL) {
		close(fd);
		return 0;
	}
	while (walk->app_left > 0 && walk->all_left > 0 && (entry = readdir(folder)) != NULL) {
		struct stat st;

		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
			continue;
		}
		walk->app_left--;
		walk->all_left--;
		if (++walk->seen % REST_EVERY == 0) {
			usleep(REST);
		}
		if (fstatat(fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			size += depth > 0 ? folder_size(fd, entry->d_name, depth - 1, walk) : 0;
		} else if (S_ISREG(st.st_mode)) {
			size += st.st_blocks > 0 ? (uint64_t)st.st_blocks * 512 : (uint64_t)st.st_size;
		}
	}
	closedir(folder);
	return size;
}

static uint64_t
url_size(id url, struct walk *walk)
{
	NSString *path = [url isKindOfClass:NSURL.class] ? [url path] : nil;

	return path.length != 0 ? folder_size(AT_FDCWD, path.fileSystemRepresentation, DEPTH, walk) : 0;
}

static bool
disk(uint64_t *capacity, uint64_t *used, uint64_t *system)
{
	struct statfs var, root;

	if (statfs("/private/var", &var) != 0) {
		return false;
	}
	*capacity = (uint64_t)var.f_blocks * var.f_bsize;
	*used = (uint64_t)(var.f_blocks - var.f_bfree) * var.f_bsize;
	*system = statfs("/", &root) == 0 ? (uint64_t)(root.f_blocks - root.f_bfree) * root.f_bsize : 0;
	return *capacity != 0;
}

static id
measure(void)
{
	Class results_class = objc_getClass("SAAppSizerResults"), size_class = objc_getClass("SAAppSize");
	struct walk walk = { .all_left = FILES_IN_ALL };
	NSMutableSet<NSString *> *groups_done = [NSMutableSet set];
	uint64_t capacity, used, system, apps = 0;
	NSDate *start = [NSDate date];
	unsigned count = 0;
	id results, part;

	if (results_class == Nil || size_class == Nil || !disk(&capacity, &used, &system)) {
		return nil;
	}
	results = [[results_class alloc] init];
	[results setDiskCapacity:capacity];
	[results setDiskUsed:used];
	if ([results respondsToSelector:@selector(setRawDiskedUsed:)]) {
		[results setRawDiskedUsed:used];
	}
	if ([results respondsToSelector:@selector(setAPFSDiskUsed:)]) {
		[results setAPFSDiskUsed:used];
	}
	for (id app in [[objc_getClass("LSApplicationWorkspace") defaultWorkspace] allInstalledApplications]) {
		@autoreleasepool {
			NSString *name = [app bundleIdentifier];
			NSString *bundle = [app bundleURL].path;
			uint64_t fixed = 0, data;
			id size;

			if (name.length == 0) {
				continue;
			}
			walk.app_left = FILES_AN_APP;
			if (bundle != nil && [bundle rangeOfString:@"/containers/bundle/" options:NSCaseInsensitiveSearch].location != NSNotFound) {   /* one of the system's own counts as iOS */
				fixed = url_size([app bundleURL].URLByDeletingLastPathComponent, &walk);
			}
			data = url_size([app dataContainerURL], &walk);
			if ([app respondsToSelector:@selector(groupContainerURLs)]) {
				for (NSURL *group in [app groupContainerURLs].allValues) {
					if ([group isKindOfClass:NSURL.class] && group.path != nil && ![groups_done containsObject:group.path]) {
						[groups_done addObject:group.path];
						data += url_size(group, &walk);
					}
				}
			}
			if (fixed + data == 0) {
				continue;
			}
			size = [size_class sizeWithFixedSize:fixed dataSize:data];
			[size setPhysicalSize:fixed + data];
			[results updateBundleIDs:name withAppSize:size];        /* a string: several names are joined by commas */
			apps += fixed + data;
			count++;
		}
	}
	system = MIN(system, used > apps ? used - apps : 0);
	part = [results systemApp];
	[part setFixedSize:system];
	[part setPhysicalSize:system];
	part = [results systemDataApp];
	[part setDataSize:used > apps + system ? used - apps - system : 0];
	[part setPhysicalSize:used > apps + system ? used - apps - system : 0];
	[results populateAppsData];
	[results updateTimestamp];
	[results setStatus:0];
	say("hakios-storage: %u applications, %llu MB of %llu MB used, %u files in %.1f s%s\n", count, apps >> 20, used >> 20,
	    walk.seen, -start.timeIntervalSinceNow, walk.all_left <= 0 ? " (stopped at the limit)" : "");
	return results;
}

static void
answer(sizes_handler handler)
{
	static dispatch_queue_t queue;
	static dispatch_once_t once;

	if (handler == nil) {
		return;
	}
	dispatch_once(&once, ^{
		queue = dispatch_queue_create("com.ioshyper.storage", dispatch_queue_attr_make_with_qos_class(NULL, QOS_CLASS_UTILITY, 0));
	});
	handler = [handler copy];
	dispatch_async(queue, ^{
		static id last;
		static NSDate *when;

		if (last == nil || -when.timeIntervalSinceNow > FRESH) {
			@try {
				last = measure();
			} @catch (NSException *e) {
				say("hakios-storage: %s\n", e.reason.UTF8String ?: "?");
				last = nil;
			}
			when = [NSDate date];
		}
		handler(last, last != nil ? nil : [NSError errorWithDomain:NSPOSIXErrorDomain code:ENOTSUP userInfo:nil]);
	});
}

static void
answer_volume(NSURL *url, volume_handler handler)
{
	id info = [[objc_getClass("SAVolumeSizeInfo") alloc] init];
	uint64_t capacity, used, system;

	if (handler == nil) {
		return;
	}
	if (info == nil || !disk(&capacity, &used, &system)) {
		handler(nil, [NSError errorWithDomain:NSPOSIXErrorDomain code:ENOTSUP userInfo:nil]);
		return;
	}
	if ([info respondsToSelector:@selector(setCapacity:)]) {
		[info setCapacity:capacity];
	}
	if ([info respondsToSelector:@selector(setUsed:)]) {
		[info setUsed:used];
	}
	if ([info respondsToSelector:@selector(setRawUsed:)]) {
		[info setRawUsed:used];
	}
	if ([info respondsToSelector:@selector(setMountedOn:)]) {
		[info setMountedOn:url.path ?: @"/private/var"];
	}
	handler(info, nil);
}

static void
replace(Class class, const char *name, id block)
{
	Method method = class_getInstanceMethod(class, sel_registerName(name));

	if (method != NULL) {
		method_setImplementation(method, imp_implementationWithBlock(block));
	}
}

static void
take_over(void)
{
	static bool done;
	Class sizer = objc_getClass("SAAppSizer"), volumes = objc_getClass("SAVolumeSizer");

	if (done || sizer == Nil) {
		return;
	}
	done = true;
	replace(sizer, "startObservingWithScanOptions:updateHandler:", ^(__unused id self, __unused uint64_t options, sizes_handler handler) {
		answer(handler);
	});
	replace(sizer, "startObservingWithUpdateHandler:", ^(__unused id self, sizes_handler handler) {
		answer(handler);
	});
	replace(sizer, "startObservingURLs:withUpdateHandler:", ^(__unused id self, __unused id urls, sizes_handler handler) {
		answer(handler);
	});
	replace(sizer, "stopObserving", ^(__unused id self) {
	});
	replace(object_getClass(volumes), "computeSizeOfVolumeAtURL:options:completionHandler:", ^(__unused id self, NSURL *url,
	    __unused uint64_t options, volume_handler handler) {
		answer_volume(url, handler);
	});
	replace(object_getClass(volumes), "computeSizeOfVolumeAtURL:completionHandler:", ^(__unused id self, NSURL *url, volume_handler handler) {
		answer_volume(url, handler);
	});
	say("hakios-storage: Settings measures the storage itself\n");
}

__attribute__((constructor)) static void
start(void)
{
	take_over();                            /* or once the page's code is loaded */
	[NSNotificationCenter.defaultCenter addObserverForName:NSBundleDidLoadNotification object:nil queue:nil
	    usingBlock:^(__unused NSNotification *note) {
		take_over();
	}];
}
