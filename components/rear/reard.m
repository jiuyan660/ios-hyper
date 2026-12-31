/*
 * (iOS 27 port, Rear Screen v9 2026-12-26) components/rear/reard.m -> /hakios/bin/reard
 *
 * Xiaomi 17 Pro Max (popsicle, 596 x 976 panel, 976 x 596 as seen; camera area 0..325, usable right 349..900 safe).
 *
 * Changes in v9 (grounded in new28 device test feedback):
 *   1. Music page:
 *      - Album-art backdrop blur reduced by ~1/3 (96x60, 3x box radius 4 -> sigma ~45 px vs ~70 px) + lighter scrim.
 *      - Smooth progressive char-by-char karaoke lighting (color lerp + eased lift + active glow + effective singing
 *        window instead of 8 s drag); parses multi-line plain lyrics if no timestamps; logs NetEase now_playing keys.
 *      - Multi-line legible AOD lyrics (no faint blurry double-ghost): current karaoke line + next 1-2 crisp dim lines.
 *      - Fixed bug where tapping Music jumped back to Clock (chosen_screen stays pinned; 1.5 s MRMediaRemote cmd grace).
 *   2. Battery, home bar, power page:
 *      - Reads kern.hakios.battery_soc FIRST for instant sync; falls back to IOPSCopyPowerSourcesInfo only if < 0.
 *      - Removed bottom home bar from ALL pages (clock / music / power / pomo / timer).
 *      - Removed "电池健康" badge when discharging.
 *      - Improved ETA stability: drops noisy instantaneous ibat_ma fallback, adds >80% CV-taper multiplier & smoothing.
 *      - Increased discharging bottom capacity & ETA font size by +2/3 (21 pt -> 35 pt).
 *   3. Clock page: kept ONLY the minimalist first big-number face (adaptive light/dark); removed flip/analog/edit mode.
 *   4. Charger plug-in splash shortened to 10 s, then automatically returns to active task (music > pomo > timer > clock).
 *   5. Pan framerate: idle pre-rendered/rotated neighbor cache (0 ms touch-down), per-batch MOVE coalescing,
 *      direct 2-call offset pwrite() into /dev/hakios-rear (halves memory bandwidth: 4.66 MB -> 2.33 MB/frame),
 *      cached music backdrop bitmap, plus real pan FPS/timing logs.
 *   6. Rear screenshot (Option A): realistic rounded titanium housing bezel + layered Xiaomi 17 Pro Max dual cameras
 *      (main circular lens + bottom rounded-rect periscope lens) composited on the clean 976x596 frame -> Photos.
 *   7. Non-glaring smart brightness: follows live front-screen brightness (hw.backlight.shown) when front is ON,
 *      real tcs3760 ALS (hw.sensors.lux; ignores virtual 300 lux fallback!) when front is OFF, snaps immediately
 *      BEFORE powering panel on so waking is never blinding.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <notify.h>
#include <objc/message.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "rear_motion.h"

#define SEEN_W          976
#define SEEN_H          596
#define PANEL_W         596
#define PANEL_H         976
#define PANEL_BYTES     ((size_t)PANEL_W * PANEL_H * 4)
#define CAMERA_W        (SEEN_W / 3)    /* 325 px */
#define USE_X0          (CAMERA_W + 24) /* 349 px */
#define USE_X1          (SEEN_W - 24)   /* 952 px (raw edge) */
#define SAFE_LEFT       (USE_X0 + 18)   /* 367 px */
#define SAFE_RIGHT      (SEEN_W - 76)   /* 900 px — clear of rounded corner bezel */
#define SAFE_TOP        38              /* 38 px — clear of rounded corner bezel */
#define USE_CX          ((SAFE_LEFT + SAFE_RIGHT) / 2)
#define SAFE_W          (SAFE_RIGHT - SAFE_LEFT) /* 533 px */
#define MUSIC_LEFT      340 /* camera ends at 325 px + 15 px (~10pt) safe breathing margin */
#define MUSIC_W         598 /* 340..938 — fills usable width right of camera cleanly */
#define PERF_LOG_FILE   "/private/var/tmp/reard_perf.log"

#define FLIP_FILE       "/var/mobile/Library/Preferences/com.ioshyper.rear.flip"
#define TOUCH_ALWAYS    "/var/mobile/Library/Preferences/com.ioshyper.rear.touch-always"
#define TIMEOUT_FILE    "/var/mobile/Library/Preferences/com.ioshyper.rear.timeout"
#define LYRICS_DIR      "/var/mobile/Media/RearLyrics"
#define NO_LYRICS_FILE  "/var/mobile/Library/Preferences/com.ioshyper.rear.no-lyrics"
#define LYRIC_OFFSET_FILE "/var/mobile/Library/Preferences/com.ioshyper.rear.lyric-offset"
#define NET_LYRICS_FILE "/var/mobile/Library/Preferences/com.ioshyper.rear.net-lyrics" /* its presence: lyrics are looked up online */
#define OPTIONS         @"/var/mobile/Library/Preferences/com.ioshyper.rear.options.plist" /* Settings > Xiaomi > Rear Display */
#define NOTE_FILE       @"/var/mobile/Library/Caches/com.ioshyper.rear.note.plist"         /* sb_rear.c's, read once */
#define NOTE_SECS       8.0
#define DCIM_DIR        "/var/mobile/Media/DCIM/100APPLE"
#define PREFS           @"/var/mobile/Library/Preferences/com.ioshyper.rear.plist"
#define STYLE_FILE      "/var/mobile/Library/Preferences/com.ioshyper.rear.style"
#define GLOBAL_PREFS    "/var/mobile/Library/Preferences/.GlobalPreferences.plist"

#define HIST_LEN        48
#define AOD_IDLE_SECS   30.0
#define DEFAULT_TIMEOUT 180
#define GATE_FILE       "/var/mobile/Library/Preferences/com.ioshyper.rear.face-gate"     /* 0, 1 or 2: Settings > Rear Display */
#define GATE_TIMEOUT    10              /* the time with the gate on, when none was chosen */
#define UNLOCK_SECS     10.0
#define SPLASH_SECS     10.0

/* Comfortable non-glaring OLED brightness curves (0..4095) */
#define REAR_MIN_BRIGHT  0x048 /* 72  — gentle in dark room */
#define REAR_MAX_BRIGHT  0x980 /* 2432 — crisp outdoors without scorching */
#define AOD_MIN_BRIGHT   0x038 /* 56 */
#define AOD_MAX_BRIGHT   0x110 /* 272 */
#define NIGHT_CAP_BRIGHT 0x160 /* 352 */
#define DAY_FALLBACK_CAP 0x320 /* 800 */
#define SUN_BRIGHT       0xC00 /* 3072 -- Sunlight Mode, from SUN_LUX on */
#define SUN_LUX          5000.0

#define SNAP_MS         155.0
#define FRAME_NS        (8 * NSEC_PER_MSEC)  /* 125 Hz snap timer ceiling */
#define TICK_FAST_NS    (50 * NSEC_PER_MSEC)  /* 20 Hz crisp sweep when awake on playing music */
#define TICK_SLOW_NS    (1000 * NSEC_PER_MSEC) /* 1 Hz idle/AOD/static/no-lyrics power saver */

static void say(const char *format, ...) __printflike(1, 2);
static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line) - 1, format, ap);
	va_end(ap);
	if (n < 0) { return; }
	if (n > (int)sizeof(line) - 2) { n = (int)sizeof(line) - 2; }
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, "rear: ", 6);
		write(fd, line, (size_t)n);
		close(fd);
	}
	if (strncmp(line, "perf:", 5) == 0 || strncmp(line, "music bg:", 9) == 0 || strncmp(line, "lyrics:", 7) == 0 || strncmp(line, "v18:", 4) == 0) {
		struct stat st;
		int fl = O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK;
		if (stat(PERF_LOG_FILE, &st) == 0 && st.st_size > 65536) { fl = O_WRONLY | O_CREAT | O_TRUNC | O_NONBLOCK; }
		int pfd = open(PERF_LOG_FILE, fl, 0644);
		if (pfd >= 0) {
			write(pfd, line, (size_t)n);
			close(pfd);
		}
	}
}

static uint64_t
now_ms(void)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0) { mach_timebase_info(&tb); }
	return mach_absolute_time() * tb.numer / tb.denom / 1000000ULL;
}

/* ---- sysctls, theme & smart front-following / ALS brightness ---- */

static int
sysctl_get(const char *name, int fallback)
{
	int v = fallback;
	size_t n = sizeof(v);
	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : fallback;
}

/* The phone's language, from the owner's settings: this program is root's, whose own have none. Read once: iOS restarts its interface when
 * the language changes, this program at the next start. */
static bool
chinese(void)
{
	static bool zh;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		NSDictionary *global = [NSDictionary dictionaryWithContentsOfFile:@"/var/mobile/Library/Preferences/.GlobalPreferences.plist"];
		NSArray *languages = global[@"AppleLanguages"];
		id first = [languages isKindOfClass:[NSArray class]] ? languages.firstObject : nil;
		zh = [first isKindOfClass:[NSString class]] && [first hasPrefix:@"zh"];
	});
	return zh;
}

static NSString *
L(NSString *english, NSString *simplified)
{
	return chinese() ? simplified : english;
}

static bool
sysctl_get_str(const char *name, char *buf, size_t cap)
{
	size_t n = cap;
	if (cap == 0 || sysctlbyname(name, buf, &n, NULL, 0) != 0) { return false; }
	buf[cap - 1] = '\0';
	return true;
}

static void
set_sysctl(const char *name, int value)
{
	if (sysctlbyname(name, NULL, NULL, &value, sizeof(value)) != 0) {
		say("sysctl %s = %d: %s", name, value, strerror(errno));
	}
}

static bool g_dark = true;
static bool g_sys_dark = true;

static bool is_night_hour(NSDate *now) {
	NSInteger h = [[NSCalendar currentCalendar] component:NSCalendarUnitHour fromDate:now];
	return (h >= 22 || h < 7);
}

static void
refresh_theme(bool front_on, NSDate *now)
{
	static uint64_t last_check_ms;
	uint64_t ms = now_ms();
	if (last_check_ms == 0 || ms - last_check_ms >= 1500) {
		last_check_ms = ms;
		int resolved = -1; /* -1 unknown (stay dark!), 0 light, 1 dark */
		const char *src = "default-dark";

		/* 1. Live SpringBoard traitCollection file (exact truth, immune to cfprefsd cache!) */
		NSString *stTxt = [NSString stringWithContentsOfFile:@STYLE_FILE encoding:NSUTF8StringEncoding error:nil];
		if (stTxt.length > 0) {
			NSString *tr = [stTxt stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
			if ([tr caseInsensitiveCompare:@"dark"] == NSOrderedSame) { resolved = 1; src = "sb-trait"; }
			else if ([tr caseInsensitiveCompare:@"light"] == NSOrderedSame) { resolved = 0; src = "sb-trait"; }
		}
		/* 2. Fallback: live CFPreferences for user mobile */
		if (resolved < 0) {
			CFPropertyListRef val = CFPreferencesCopyValue(CFSTR("AppleInterfaceStyle"), kCFPreferencesAnyApplication, CFSTR("mobile"), kCFPreferencesAnyHost);
			if (val != NULL) {
				if (CFGetTypeID(val) == CFStringGetTypeID()) {
					NSString *s = (__bridge NSString *)val;
					if ([s caseInsensitiveCompare:@"Dark"] == NSOrderedSame) { resolved = 1; src = "cfprefs"; }
					else if ([s caseInsensitiveCompare:@"Light"] == NSOrderedSame) { resolved = 0; src = "cfprefs"; }
				}
				CFRelease(val);
			}
		}
		/* Default OLED-safe DARK if iOS did not explicitly report Light! */
		bool sd = (resolved < 0) ? true : (resolved == 1);
		if (sd != g_sys_dark || (last_check_ms == ms && src[0] != 'd' && resolved >= 0)) {
			static int prev_logged = -1;
			g_sys_dark = sd;
			if ((sd ? 1 : 0) != prev_logged) {
				prev_logged = sd ? 1 : 0;
				say("theme: %s (src=%s)", g_sys_dark ? "dark" : "light", src);
			}
		}
	}
	g_dark = g_sys_dark || (!front_on && is_night_hour(now));
}

static int g_hw_power = -1;
static int g_hw_bright = -1;
static int g_auto_bright = 0x140;
static int g_last_front_bright = 0x180;
static int g_pref_bright = 0x180;
static bool g_user_power = true;
/* what Settings chose; each as it was before there was a choice */
static struct {
	bool music, power, pomo, timer, aod, smart, shot, shot_case, shot_whole, auto_bright, sunlight, camera;
	bool front_aod, front_aod_battery, front_aod_music, front_aod_smart_off;
	int front_aod_style;
	char shot_color[16]; /* "auto" | "black" | "white" | "purple" | "green" | "orange" */
} g_opt = { .music = true, .power = true, .pomo = true, .timer = true, .aod = true, .shot = true, .shot_case = true, .auto_bright = true, .front_aod = false, .front_aod_battery = true, .front_aod_music = true, .front_aod_smart_off = true, .shot_color = "auto" };
/* the notification on show */
static NSString *g_note_app, *g_note_title, *g_note_text;
static NSDate *g_note_until; static UIImage *g_note_icon; static unsigned g_note_no;
static bool note_showing(void) { return g_note_until != nil && [g_note_until timeIntervalSinceNow] > 0; }

static uint64_t g_last_wake_pulse_ms;
static void hw_set_power(bool on) { int v = on ? 1 : 0; if (g_hw_power != v) { g_hw_power = v; set_sysctl("kern.hakios.rear_power", v); } }
static void hw_wake_pulse(void) { g_hw_power = 1; g_last_wake_pulse_ms = now_ms(); set_sysctl("kern.hakios.rear_power", 1); }
static void hw_set_brightness(int level) {
	level = MAX(8, MIN(4095, level));
	if (g_hw_bright != level) { g_hw_bright = level; set_sysctl("kern.hakios.rear_brightness", level); }
}

static int
compute_target_brightness(bool front_on, NSDate *now, bool aod, bool snap)
{
	static uint64_t last_als_name_ms, last_front_on_ms;
	static char als_name[48] = "unknown";
	static int last_logged = -1, committed = -1, pending_cnt = 0;
	static int last_mode = -1; static bool last_aod;
	static double lux_ema = -1.0;

	uint64_t ms = now_ms();
	if (front_on) { last_front_on_ms = ms; }
	if (last_als_name_ms == 0 || ms - last_als_name_ms >= 2000) {
		last_als_name_ms = ms;
		if (!sysctl_get_str("hw.backlight.als", als_name, sizeof(als_name))) {
			strncpy(als_name, "none", sizeof(als_name) - 1);
			als_name[sizeof(als_name) - 1] = '\0';
		}
	}
	bool als_real = (als_name[0] != '\0' && strcmp(als_name, "virtual") != 0 && strcmp(als_name, "none") != 0);
	int shown = sysctl_get("hw.backlight.shown", -1);
	int lux_mlx = sysctl_get("hw.sensors.lux", -1);
	if (lux_mlx < 0 && als_real) { lux_mlx = sysctl_get("hw.backlight.lux", -1); }
	if (lux_mlx >= 0) {
		lux_ema = (lux_ema < 0.0) ? (double)lux_mlx : (lux_ema * 0.80 + (double)lux_mlx * 0.20);
	}

	int target, cur_mode = 0;
	const char *mode = "fallback";
	if (front_on && shown >= 0) {
		double norm = MAX(0.0, MIN(1.0, shown / 1000.0));
		target = REAR_MIN_BRIGHT + (int)lround((REAR_MAX_BRIGHT - REAR_MIN_BRIGHT) * pow(norm, 1.45));
		g_last_front_bright = target;
		mode = "front"; cur_mode = 1;
	} else if (lux_ema >= 0.0) {
		double lux = lux_ema / 1000.0;
		double t = MAX(0.0, MIN(1.0, log2(1.0 + MAX(0.0, lux)) / log2(1.0 + 10000.0)));
		target = REAR_MIN_BRIGHT + (int)lround((REAR_MAX_BRIGHT - REAR_MIN_BRIGHT) * pow(t, 1.25));
		if (is_night_hour(now) && lux < 50.0) { target = MIN(target, NIGHT_CAP_BRIGHT); }
		/* Prevent sudden upward jump right after front screen turns off */
		if (last_front_on_ms != 0 && ms - last_front_on_ms < 15000) { target = MIN(target, g_last_front_bright); }
		mode = "als"; cur_mode = 2;
	} else {
		int cap = is_night_hour(now) ? NIGHT_CAP_BRIGHT : DAY_FALLBACK_CAP;
		target = MIN(g_last_front_bright, cap);
	}

	if (!g_opt.auto_bright) { target = g_pref_bright; mode = "chosen"; cur_mode = 3; }
	if (g_opt.sunlight && !aod && lux_ema >= SUN_LUX * 1000.0) { target = MAX(target, SUN_BRIGHT); mode = "sunlight"; cur_mode = 4; }

	int raw_out = aod ? MAX(AOD_MIN_BRIGHT, MIN(target, AOD_MAX_BRIGHT)) : target;
	bool mode_changed = (cur_mode != last_mode) || (aod != last_aod);
	if (snap || committed < 0 || mode_changed || cur_mode == 3) {
		committed = raw_out; last_mode = cur_mode; last_aod = aod; pending_cnt = 0;
	} else if (abs(raw_out - committed) >= 48) {
		/* Anti-bounce debounce: require 2 consecutive readings >= 48 apart before moving target! */
		if (++pending_cnt >= 2) { committed = raw_out; pending_cnt = 0; }
	} else {
		pending_cnt = 0;
	}
	if (snap) { g_auto_bright = committed; }
	if (snap || last_logged < 0 || abs(committed - last_logged) >= 48) {
		last_logged = committed;
		say("bright: %s target=%d (wake=%d aod=%d front=%d shown=%d lux=%d ema=%.0f als=%s)",
		    mode, committed, snap, aod, front_on, shown, lux_mlx, lux_ema, als_name);
	}
	return committed;
}

static int g_bright_target = 0x140;
static dispatch_source_t g_bright_timer;

static void
update_brightness_smooth(int target, bool snap)
{
	g_bright_target = MAX(8, MIN(4095, target));
	if (snap || g_hw_bright < 0 || abs(g_bright_target - g_auto_bright) <= 10) {
		g_auto_bright = g_bright_target;
		hw_set_brightness(g_auto_bright);
		if (g_bright_timer) { dispatch_source_cancel(g_bright_timer); g_bright_timer = nil; }
		return;
	}
	if (g_bright_timer) { return; }
	g_bright_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(g_bright_timer, dispatch_time(DISPATCH_TIME_NOW, 0), 33 * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(g_bright_timer, ^{
		int diff = g_bright_target - g_auto_bright;
		if (abs(diff) <= 4 || g_hw_power != 1) {
			g_auto_bright = g_bright_target;
			if (g_hw_power == 1) { hw_set_brightness(g_auto_bright); }
			if (g_bright_timer) { dispatch_source_cancel(g_bright_timer); g_bright_timer = nil; }
			return;
		}
		int step = (int)lround(diff * 0.14);
		if (step == 0) { step = (diff > 0) ? 1 : -1; }
		g_auto_bright += step;
		hw_set_brightness(g_auto_bright);
	});
	dispatch_resume(g_bright_timer);
}

/* what Settings > Rear Display was set to, told to the kernel (which forgets it at a restart); no file: the boot line's */
static int
face_gate(void)
{
	static struct timespec seen;
	struct stat st;

	if (stat(GATE_FILE, &st) == 0 && (st.st_mtimespec.tv_sec != seen.tv_sec || st.st_mtimespec.tv_nsec != seen.tv_nsec)) {
		NSString *txt = [NSString stringWithContentsOfFile:@GATE_FILE encoding:NSUTF8StringEncoding error:nil];
		seen = st.st_mtimespec;
		if (txt.length > 0) { set_sysctl("kern.hakios.rear_face_gate", MAX(0, MIN(2, txt.intValue))); }
	}
	return sysctl_get("kern.hakios.rear_face_gate", 0);
}

static int
idle_timeout_secs(void)
{
	static struct timespec seen;
	static int cached = DEFAULT_TIMEOUT;
	static int synced = -1;
	struct stat st;
	if (stat(TIMEOUT_FILE, &st) != 0) {
		cached = face_gate() != 0 ? GATE_TIMEOUT : DEFAULT_TIMEOUT;
		seen.tv_sec = 0; seen.tv_nsec = 0;
	} else if (st.st_mtimespec.tv_sec != seen.tv_sec || st.st_mtimespec.tv_nsec != seen.tv_nsec) {
		seen = st.st_mtimespec;
		NSString *txt = [NSString stringWithContentsOfFile:@TIMEOUT_FILE encoding:NSUTF8StringEncoding error:nil];
		if (txt.length > 0) {
			int v = txt.intValue;
			cached = (v <= 0) ? 0 : MAX(5, MIN(3600, v));
		}
	}
	if (synced != cached) {
		synced = cached;
		set_sysctl("kern.hakios.rear_face_timeout", cached);
	}
	return cached;
}

static UIColor *GREEN, *RED, *ORANGE, *CYAN, *PURPLE, *SKY;
static UIColor *th_bg(void)           { return g_dark ? [UIColor colorWithRed:0.03 green:0.03 blue:0.05 alpha:1] : [UIColor colorWithRed:0.949 green:0.953 blue:0.973 alpha:1]; }
static UIColor *th_fg(void)           { return g_dark ? [UIColor whiteColor] : [UIColor colorWithRed:0.07 green:0.07 blue:0.10 alpha:1]; }
static UIColor *th_sub(void)          { return g_dark ? [UIColor colorWithRed:0.65 green:0.65 blue:0.68 alpha:1] : [UIColor colorWithRed:0.36 green:0.36 blue:0.42 alpha:1]; }
static UIColor *th_card(void)         { return g_dark ? [UIColor colorWithWhite:1 alpha:0.08] : [UIColor colorWithWhite:1 alpha:0.86]; }
static UIColor *th_border(void)       { return g_dark ? [UIColor colorWithWhite:1 alpha:0.11] : [UIColor colorWithWhite:0 alpha:0.08]; }
static UIColor *th_accent_blue(void)  { return g_dark ? CYAN : [UIColor colorWithRed:0.0 green:0.46 blue:0.98 alpha:1]; }
static UIColor *th_accent_green(void) { return g_dark ? GREEN : [UIColor colorWithRed:0.12 green:0.64 blue:0.28 alpha:1]; }
static UIColor *th_accent_orange(void){ return g_dark ? ORANGE : [UIColor colorWithRed:0.90 green:0.48 blue:0.0 alpha:1]; }
static UIColor *th_accent_purple(void){ return g_dark ? PURPLE : [UIColor colorWithRed:0.56 green:0.20 blue:0.84 alpha:1]; }

/* ---- telemetry (kernel battery_soc FIRST for instant sync!) ---- */

typedef struct {
	int level; bool charging;
	int vbus_mv, ibus_ma, power_mw, peak_mw, cp_mode;
	int vbat_mv, ibat_ma, avg_ma, temp_c, cycles, full_uah, design_uah, minutes_left, soh_pct;
} Telemetry;

static int pwr_hist[HIST_LEN];
static int pwr_hist_idx, pwr_hist_count;
static void pwr_hist_push(int mw) { pwr_hist[pwr_hist_idx] = MAX(0, mw); pwr_hist_idx = (pwr_hist_idx + 1) % HIST_LEN; if (pwr_hist_count < HIST_LEN) { pwr_hist_count++; } }

static Telemetry g_tel_cache = { .level = -1 };
static uint64_t g_tel_cache_ms;

static Telemetry
telemetry_now_impl(void)
{
	static CFTypeRef (*copy_info)(void); static CFArrayRef (*copy_list)(CFTypeRef); static CFDictionaryRef (*description)(CFTypeRef, CFTypeRef);
	static bool looked;
	static int last_mismatch_sig = -999;

	Telemetry t; memset(&t, 0, sizeof(t)); t.level = -1;
	int sys_soc = sysctl_get("kern.hakios.battery_soc", -1);
	int sys_chg = sysctl_get("kern.hakios.battery_charging", 0);
	int from_dsp = sysctl_get("kern.hakios.battery_from_dsp", 0);

	if (!looked) {
		void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW); looked = true;
		if (iokit != NULL) { copy_info = dlsym(iokit, "IOPSCopyPowerSourcesInfo"); copy_list = dlsym(iokit, "IOPSCopyPowerSourcesList"); description = dlsym(iokit, "IOPSGetPowerSourceDescription"); }
	}
	int iops_soc = -1; bool iops_chg = false;
	if (copy_info && copy_list && description) {
		CFTypeRef info = copy_info(); CFArrayRef list = info ? copy_list(info) : NULL;
		for (CFIndex i = 0; list && i < CFArrayGetCount(list); i++) {
			NSDictionary *d = (__bridge NSDictionary *)description(info, CFArrayGetValueAtIndex(list, i));
			NSString *ptype = d[@"Type"];
			bool is_internal = (ptype == nil || [ptype isEqualToString:@"InternalBattery"]);
			NSNumber *now = d[@"Current Capacity"], *max = d[@"Max Capacity"];
			if (now != nil) {
				int soc = (max && max.intValue > 0)
				    ? (int)(((int64_t)now.intValue * 100 + max.intValue / 2) / max.intValue)
				    : now.intValue;
				if (soc < 0) { soc = 0; }
				if (soc > 100) { soc = 100; }
				if (iops_soc < 0 || is_internal) {
					iops_soc = soc;
					iops_chg = [d[@"Is Charging"] boolValue];
				}
				if (is_internal) { break; }
			}
		}
		if (list) { CFRelease(list); } if (info) { CFRelease(info); }
	}

	t.vbus_mv = sysctl_get("kern.hakios.chg_vbus_mv", 0); t.ibus_ma = sysctl_get("kern.hakios.chg_ibus_ma", 0);
	t.power_mw = sysctl_get("kern.hakios.chg_power_mw", 0); t.peak_mw = sysctl_get("kern.hakios.chg_peak_mw", 0);
	t.cp_mode = sysctl_get("kern.hakios.chg_cp_mode", 0);
	t.vbat_mv = sysctl_get("kern.hakios.chg_vbat_mv", 0);
	if (t.vbat_mv <= 0) { t.vbat_mv = sysctl_get("kern.hakios.battery_voltage_mv", 0); }
	t.ibat_ma = sysctl_get("kern.hakios.battery_current_ma", 0); t.avg_ma = sysctl_get("kern.hakios.battery_average_ma", 0);
	t.temp_c = sysctl_get("kern.hakios.battery_temperature_c", 0); t.cycles = sysctl_get("kern.hakios.battery_cycles", 0);
	int raw_full = sysctl_get("kern.hakios.battery_full_uah", 0);
	int raw_design = sysctl_get("kern.hakios.battery_design_uah", 0);
	/* Kernel registers kern.hakios.battery_soh (battery.c:395); _pct was a typo
	 * that always returned ENOENT and forced the rear display onto the fallback. */
	int soh_pct = sysctl_get("kern.hakios.battery_soh", 0);
	if (soh_pct <= 0) {
		soh_pct = sysctl_get("kern.hakios.battery_soh_pct", 0);
	}
	t.minutes_left = sysctl_get("kern.hakios.battery_minutes", -1);

	/* Normalize capacity fields into uAh (handles mAh [1000..25000] and 1/100 uAh [>25M] gauge quirks),
	 * with a lower bound to reject percentage-scale junk and 64-bit math to avoid overflow. */
	int64_t full_uah = (int64_t)raw_full;
	int64_t design_uah = (int64_t)raw_design;
	if (full_uah <= 100LL) {
		full_uah = 0;
	} else if (full_uah > 25000000LL) {
		full_uah /= 100LL;
	} else if (full_uah >= 1000LL && full_uah <= 25000LL) {
		full_uah *= 1000LL;
	}
	if (design_uah <= 100LL) {
		design_uah = 0;
	} else if (design_uah > 25000000LL) {
		design_uah /= 100LL;
	} else if (design_uah >= 1000LL && design_uah <= 25000LL) {
		design_uah *= 1000LL;
	}
	t.full_uah = (full_uah >= 100000LL && full_uah <= 25000000LL) ? (int)full_uah : 0;
	t.design_uah = (design_uah >= 100000LL && design_uah <= 25000000LL) ? (int)design_uah : 0;

	/* Truncate (not round) the capacity ratio: Apple health uses floor(full/design*100),
	 * so 6813/7500 mAh reports 90%, not 91%. Guard against an uncalibrated FG 100% mask. */
	int cap_soh = 0;
	if (t.full_uah > 0 && t.design_uah > 0) {
		cap_soh = (int)((int64_t)t.full_uah * 100LL / (int64_t)t.design_uah);
		if (cap_soh < 1) { cap_soh = 1; }
		if (cap_soh > 100) { cap_soh = 100; }
	}
	if (soh_pct >= 1 && soh_pct <= 100) {
		t.soh_pct = (soh_pct == 100 && cap_soh >= 50 && cap_soh < 100) ? cap_soh : soh_pct;
	} else {
		t.soh_pct = cap_soh;
	}

	/* Single source of truth: SpringBoard renders IOPS InternalBattery-0 Current Capacity
	 * directly, so the rear display follows iops_soc 1:1 (no hysteresis lag while charging).
	 * Only fall back to the kernel DSP SOC when IOPS has no valid reading. */
	bool sys_valid = (sys_soc >= 0 && sys_soc <= 100) && !(sys_soc == 0 && (iops_soc > 0 || t.vbat_mv > 3200));
	if (iops_soc >= 1 && iops_soc <= 100) {
		t.level = iops_soc;
		t.charging = (sys_chg > 0) || iops_chg;
	} else if (iops_soc >= 0) {
		t.level = iops_soc;
		t.charging = iops_chg;
	} else if (sys_valid) {
		t.level = sys_soc;
		t.charging = (sys_chg > 0);
	}
	if (t.vbus_mv > 3500 || t.cp_mode == 10) { t.charging = true; }
	/* Full-charge / discharge-tail clamping to prevent 99% stuck or 0% glitch while booted.
	 * avg_ma (60 s average) is positive while charging; ibat_ma (QTI fuel gauge) may be
	 * signed either way, so compare magnitudes to avoid a sign-convention trap. */
	if (t.level >= 0) {
		if (t.charging && t.level >= 98 &&
		    (iops_soc == 100 || (from_dsp > 0 && sys_soc == 100) ||
		     (t.vbat_mv >= 4430 && abs(t.avg_ma) <= 150 && abs(t.ibat_ma) <= 150))) {
			t.level = 100;
		} else if (t.level == 0 && t.vbat_mv > 3200) {
			t.level = 1;
		}
		if (t.level > 100) { t.level = 100; }
	}
	int sig = (sys_soc >= 0 && iops_soc >= 0 && sys_soc != iops_soc) ? (sys_soc * 1000 + iops_soc) : -1;
	if (sig >= 0 && sig != last_mismatch_sig) {
		last_mismatch_sig = sig;
		say("bat sync: sysctl=%d iops=%d dsp=%d lvl=%d soh=%d full=%d des=%d chg=%d",
		    sys_soc, iops_soc, from_dsp, t.level, t.soh_pct, t.full_uah / 1000, t.design_uah / 1000, t.charging);
	}
	if (t.power_mw <= 0 && t.charging && t.vbat_mv > 0 && t.ibat_ma != 0) {
		t.power_mw = (int)(((int64_t)t.vbat_mv * abs(t.ibat_ma)) / 1000);
	}
	return t;
}

static Telemetry
telemetry_now_cached(bool force)
{
	uint64_t ms = now_ms();
	if (force || g_tel_cache_ms == 0 || g_tel_cache.level < 0 || ms - g_tel_cache_ms >= 850) {
		g_tel_cache = telemetry_now_impl();
		g_tel_cache_ms = ms;
	}
	return g_tel_cache;
}
#define telemetry_now() telemetry_now_cached(false)

static int
estimate_minutes(Telemetry t)
{
	static int g_eta_smooth = -1;
	static bool g_eta_chg;
	static uint64_t last_eta_ms;
	if (g_eta_chg != t.charging) { g_eta_chg = t.charging; g_eta_smooth = -1; last_eta_ms = 0; }
	uint64_t ms = now_ms();
	if (g_eta_smooth >= 0 && last_eta_ms != 0 && ms - last_eta_ms < 2000) { return g_eta_smooth; }
	last_eta_ms = ms;

	int raw = -1;
	if (t.minutes_left > 0 && t.minutes_left < (t.charging ? 24 * 60 : 7 * 24 * 60)) {
		raw = t.minutes_left;
	} else if (t.full_uah > 0 && t.level >= 0 && t.level <= 100) {
		/* Use kernel's 60 s average ONLY (drop noisy instantaneous ibat_ma fallback!) */
		if (t.charging) {
			if (t.level >= 100) { g_eta_smooth = 0; return 0; }
			if (t.avg_ma > 100) {
				int mins = (int)(((int64_t)t.full_uah * (100 - t.level) / 100 * 60) / ((int64_t)t.avg_ma * 1000));
				if (mins >= 1 && mins < 24 * 60) { raw = mins; }
			}
		} else if (t.avg_ma < -100) {
			int mins = (int)(((int64_t)t.full_uah * t.level / 100 * 60) / ((int64_t)(-t.avg_ma) * 1000));
			if (mins >= 1 && mins < 7 * 24 * 60) { raw = mins; }
		}
	}
	if (raw < 0) { return g_eta_smooth; }
	/* Realistic CV-tail adjustment above 80% while charging */
	if (t.charging && t.level > 80) {
		double cv = 1.0 + (t.level - 80) * 0.025;
		raw = (int)lround(raw * cv);
	}
	if (g_eta_smooth < 0 || abs(raw - g_eta_smooth) > MAX(20, g_eta_smooth / 2)) {
		g_eta_smooth = raw;
	} else {
		g_eta_smooth = (int)lround(g_eta_smooth * 0.72 + raw * 0.28);
	}
	return g_eta_smooth;
}

static NSString *
eta_string(Telemetry t, bool compact)
{
	int mins = estimate_minutes(t);
	if (mins < 0) { return t.charging ? L(@"Working out the time…", @"正在计算充满时间…") : L(@"Working out the time…", @"续航估算中…"); }
	if (t.charging && mins == 0) { return L(@"Fully charged", @"已充满"); }
	int h = mins / 60, m = mins % 60;
	if (compact) { return h > 0 ? [NSString stringWithFormat:L(@"About %d h %d min", @"约%d时%d分"), h, m] : [NSString stringWithFormat:L(@"About %d min", @"约%d分"), m]; }
	if (t.charging) { return h > 0 ? [NSString stringWithFormat:L(@"Full in %d h %d min", @"预计 %d 小时 %d 分钟充满"), h, m] : [NSString stringWithFormat:L(@"Full in %d min", @"预计 %d 分钟充满"), m]; }
	return h > 0 ? [NSString stringWithFormat:L(@"%d h %d min left", @"预计剩余 %d 小时 %d 分钟"), h, m] : [NSString stringWithFormat:L(@"%d min left", @"预计剩余 %d 分钟"), m];
}

/* ---- MediaRemote with smooth local clock & command grace ---- */

typedef void (*GetInfoFn)(dispatch_queue_t, void (^)(CFDictionaryRef));
typedef void (*GetPlayingFn)(dispatch_queue_t, void (^)(Boolean));
typedef Boolean (*SendCommandFn)(int command, CFDictionaryRef options);
static GetInfoFn get_info; static GetPlayingFn get_playing; static SendCommandFn send_command;
static NSDictionary *now_playing; static bool playing;
static NSString *g_track_key; static double g_base_elapsed, g_base_rate = 1.0; static NSDate *g_base_time;
static uint64_t g_music_cmd_until_ms, g_music_keep_until_ms, g_last_mr_ask_ms, g_title_burst_until_ms;
static uint64_t g_aod_toggle_cooldown_ms;
static bool g_cur_has_lyrics;
static NSString *g_title_cur, *g_title_prev, *g_song_ctx_key, *g_song_cid;
@class HKLyricLine;
static NSString *g_net_lrc_ctx;
static NSArray<HKLyricLine *> *g_net_lrc;
static NSDate *g_title_changed_at;
static uint64_t g_title_line_at_ms, g_title_sweep_tick_ms, g_aod_burst_until_ms;
static double g_title_sweep_acc_s, g_title_est_dur_s = 3.6;
static int g_title_log_cnt;

static double
lyric_offset_secs(void)
{
	static struct timespec seen;
	static double cached = 0.0;
	struct stat st;
	if (stat(LYRIC_OFFSET_FILE, &st) != 0) { return 0.0; }
	if (st.st_mtimespec.tv_sec == seen.tv_sec && st.st_mtimespec.tv_nsec == seen.tv_nsec) { return cached; }
	seen = st.st_mtimespec;
	NSString *txt = [NSString stringWithContentsOfFile:@LYRIC_OFFSET_FILE encoding:NSUTF8StringEncoding error:nil];
	if (txt.length > 0) {
		double ms = txt.doubleValue;
		cached = MAX(-5000.0, MIN(5000.0, ms)) / 1000.0;
	}
	return cached;
}

static void
update_playback_clock(void)
{
	NSString *title = now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"];
	NSString *artist = now_playing[@"kMRMediaRemoteNowPlayingInfoArtist"];
	if (![title isKindOfClass:[NSString class]] || title.length == 0) { g_track_key = nil; g_base_elapsed = 0; g_base_time = nil; return; }
	NSString *key = [NSString stringWithFormat:@"%@\t%@", title, [artist isKindOfClass:[NSString class]] ? artist : @""];
	id eObj = now_playing[@"kMRMediaRemoteNowPlayingInfoElapsedTime"];
	id rObj = now_playing[@"kMRMediaRemoteNowPlayingInfoPlaybackRate"];
	id tsObj = now_playing[@"kMRMediaRemoteNowPlayingInfoTimestamp"];
	double reported_e = [eObj respondsToSelector:@selector(doubleValue)] ? [eObj doubleValue] : 0;
	double reported_r = [rObj respondsToSelector:@selector(doubleValue)] ? [rObj doubleValue] : (playing ? 1.0 : 0.0);
	if (playing && reported_r <= 0.0) { reported_r = 1.0; }
	NSDate *now = [NSDate date];
	double computed = reported_e;
	if ([tsObj isKindOfClass:[NSDate class]] && playing) { computed += reported_r * MAX(0, [now timeIntervalSinceDate:(NSDate *)tsObj]); }
	double local_now = g_base_elapsed + (g_base_time && playing ? g_base_rate * MAX(0, [now timeIntervalSinceDate:g_base_time]) : 0);
	if (![key isEqualToString:g_track_key]) { g_cur_has_lyrics = false; }
	if (![key isEqualToString:g_track_key] || g_base_time == nil || fabs(computed - local_now) > 0.9 || !playing) {
		g_track_key = key; g_base_elapsed = computed; g_base_time = now; g_base_rate = reported_r;
	}
}

static double
live_elapsed(void)
{
	id dObj = now_playing[@"kMRMediaRemoteNowPlayingInfoDuration"];
	double dur = [dObj respondsToSelector:@selector(doubleValue)] ? [dObj doubleValue] : 0;
	double el = g_base_elapsed + (g_base_time && playing ? g_base_rate * MAX(0, [[NSDate date] timeIntervalSinceDate:g_base_time]) : 0);
	if (dur > 0 && el > dur) { el = dur; }
	return MAX(0, el);
}

static void (^refresh)(void);

static double
title_sweep_progress(void)
{
	uint64_t ms = now_ms();
	if (playing && g_title_sweep_tick_ms != 0) {
		double dt = (double)(ms - g_title_sweep_tick_ms) / 1000.0;
		if (dt > 0.0 && dt < 5.0) { g_title_sweep_acc_s += dt; }
	}
	g_title_sweep_tick_ms = ms;
	double dur = MAX(1.8, MIN(6.2, g_title_est_dur_s));
	return MAX(0.0, MIN(1.0, g_title_sweep_acc_s / dur));
}

static void
track_title_lyric(void)
{
	NSString *title = [now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] isKindOfClass:[NSString class]] ? now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] : nil;
	NSString *artist = [now_playing[@"kMRMediaRemoteNowPlayingInfoArtist"] isKindOfClass:[NSString class]] ? now_playing[@"kMRMediaRemoteNowPlayingInfoArtist"] : @"";
	NSString *album = [now_playing[@"kMRMediaRemoteNowPlayingInfoAlbum"] isKindOfClass:[NSString class]] ? now_playing[@"kMRMediaRemoteNowPlayingInfoAlbum"] : @"";
	id cidObj = now_playing[@"kMRMediaRemoteNowPlayingInfoContentItemIdentifier"];
	NSString *cid = [cidObj isKindOfClass:[NSString class]] ? cidObj : @"";
	if (title.length == 0) { return; }
	uint64_t ms = now_ms();
	NSString *trimmed = [title stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	if (trimmed.length == 0) { return; }
	NSString *ctx = [NSString stringWithFormat:@"%@\t%@", artist, album];
	bool has_meta = (artist.length > 0 || album.length > 0);
	bool cid_chg = (cid.length > 0 && g_song_cid.length > 0 && ![cid isEqualToString:g_song_cid]);
	bool ctx_chg = (g_song_ctx_key != nil && has_meta && ![ctx isEqualToString:g_song_ctx_key]);
	/* Key song identity by artist+album FIRST so NetEase rotating ContentItemIdentifier per lyric line
	 * does NOT wipe g_title_prev! Fallback to cid only when artist+album are both absent. */
	bool same_track = false;
	if (g_song_ctx_key == nil) {
		same_track = false;
	} else if (has_meta) {
		same_track = !ctx_chg;
	} else if (cid.length > 0 && g_song_cid.length > 0) {
		same_track = !cid_chg;
	} else {
		same_track = true;
	}
	if (!same_track) {
		if (g_title_log_cnt < 8 && g_song_ctx_key != nil) {
			g_title_log_cnt++;
			say("lyrics: title-mode new-song #%d (cid_chg=%d ctx_chg=%d len=%lu)",
			    g_title_log_cnt, cid_chg, ctx_chg, (unsigned long)trimmed.length);
		}
		g_song_cid = cid;
		if (has_meta || g_song_ctx_key == nil) { g_song_ctx_key = ctx; }
		g_net_lrc = nil; g_net_lrc_ctx = nil;
		g_title_prev = nil;
		g_title_cur = trimmed;
		g_title_changed_at = [NSDate date];
		g_title_burst_until_ms = ms + 420;
		g_aod_burst_until_ms = ms + 480;
		g_title_line_at_ms = ms;
		g_title_sweep_tick_ms = ms;
		g_title_sweep_acc_s = 0.0;
		g_title_est_dur_s = 3.6;
	} else if (![trimmed isEqualToString:g_title_cur]) {
		if (cid.length > 0) { g_song_cid = cid; }
		if (g_title_line_at_ms != 0 && playing) {
			double gap = (double)(ms - g_title_line_at_ms) / 1000.0;
			if (gap >= 1.4 && gap <= 8.0) {
				g_title_est_dur_s = MAX(1.8, MIN(6.2, g_title_est_dur_s * 0.65 + gap * 0.35));
			}
		}
		if (g_title_cur.length > 0) { g_title_prev = g_title_cur; }
		g_title_cur = trimmed;
		g_title_changed_at = [NSDate date];
		g_title_burst_until_ms = ms + 420;
		g_aod_burst_until_ms = ms + 480;
		g_title_line_at_ms = ms;
		g_title_sweep_tick_ms = ms;
		g_title_sweep_acc_s = 0.0;
		if (g_title_log_cnt < 8) {
			g_title_log_cnt++;
			say("lyrics: title-mode line #%d (cid_chg=%d est=%.1fs len=%lu has_prev=%d)",
			    g_title_log_cnt, cid_chg, g_title_est_dur_s, (unsigned long)trimmed.length, g_title_prev.length > 0);
		}
	}
}


static void
music_ask(void)
{
	static bool looked;
	uint64_t ms = now_ms();
	if (looked && ms - g_last_mr_ask_ms < 250) { return; }
	g_last_mr_ask_ms = ms;
	if (!looked) {
		void *mr = dlopen("/System/Library/PrivateFrameworks/MediaRemote.framework/MediaRemote", RTLD_NOW); looked = true;
		if (mr) {
			get_info = (GetInfoFn)dlsym(mr, "MRMediaRemoteGetNowPlayingInfo");
			get_playing = (GetPlayingFn)dlsym(mr, "MRMediaRemoteGetNowPlayingApplicationIsPlaying");
			send_command = (SendCommandFn)dlsym(mr, "MRMediaRemoteSendCommand");
		}
		say("MediaRemote %s (safe async poll)", get_info && get_playing ? "found" : "NOT found");
	}
	if (!get_info || !get_playing) { return; }
	/* Strictly non-reentrant: NEVER call refresh() synchronously inside MediaRemote callbacks! */
	get_info(dispatch_get_main_queue(), ^(CFDictionaryRef info) {
		if (!info && now_ms() < g_music_keep_until_ms) { return; }
		NSString *oldTitle = [now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] isKindOfClass:[NSString class]] ? now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] : nil;
		now_playing = info ? [(__bridge NSDictionary *)info copy] : nil;
		update_playback_clock();
		track_title_lyric();
		NSString *newTitle = [now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] isKindOfClass:[NSString class]] ? now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] : nil;
		if ((oldTitle != newTitle) && ![oldTitle isEqualToString:newTitle]) {
			dispatch_async(dispatch_get_main_queue(), ^{ if (refresh) { refresh(); } });
		}
	});
	get_playing(dispatch_get_main_queue(), ^(Boolean is) {
		if (now_ms() < g_music_cmd_until_ms && (bool)is != playing) { return; }
		if ((bool)is != playing) {
			if (!is && g_base_time) { g_base_elapsed = live_elapsed(); g_base_time = [NSDate date]; }
			else if (is) { g_base_time = [NSDate date]; g_base_rate = 1.0; }
			playing = is;
			say("music: %s", is ? "playing" : "paused");
			dispatch_async(dispatch_get_main_queue(), ^{ if (refresh) { refresh(); } });
		}
	});
}

static NSString *info_string(NSString *suffix) { id v = now_playing[[@"kMRMediaRemoteNowPlayingInfo" stringByAppendingString:suffix]]; return [v isKindOfClass:[NSString class]] ? v : nil; }
static bool has_song(void) { return now_playing != nil && info_string(@"Title").length > 0; }

/* ---- artwork & blurred backdrop (blur reduced ~1/3 + cached 976x596 scrim!) ---- */

static void
box_blur_pass(const uint8_t *src, uint8_t *dst, int w, int h, int radius, bool horiz)
{
	int span = radius * 2 + 1;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			int r = 0, g = 0, b = 0;
			for (int k = -radius; k <= radius; k++) {
				int sx = horiz ? MAX(0, MIN(w - 1, x + k)) : x;
				int sy = horiz ? y : MAX(0, MIN(h - 1, y + k));
				const uint8_t *p = src + ((size_t)sy * w + sx) * 4;
				b += p[0]; g += p[1]; r += p[2];
			}
			uint8_t *o = dst + ((size_t)y * w + x) * 4;
			o[0] = (uint8_t)(b / span); o[1] = (uint8_t)(g / span); o[2] = (uint8_t)(r / span); o[3] = 255;
		}
	}
}

/* Keep raw 96x60 gamut-tamed art buffers for live 3-layer fluid rotating backdrop & 400 ms cover crossfade. */
static uint8_t *g_fluid_cur96;
static uint8_t *g_fluid_prev96;
static uint8_t *g_fluid_work120; /* 120x74 BGRA scratch (8,880 px, <0.25 ms/frame) */
static bool g_fluid_seeded;
static bool g_fluid_has_prev;
static uint64_t g_fluid_xfade_t0_ms;
static uint64_t g_fluid_last_ms;
static double g_fluid_phase_s;
static double g_fluid_pause_relax;
static bool g_fluid_live_active;
static uint64_t g_btn_play_ms;
static uint64_t g_btn_prev_ms;
static uint64_t g_btn_next_ms;
#define FLUID_W 120
#define FLUID_H 74

static UIImage *
make_blurred_backdrop(UIImage *art)
{
	if (!art || !art.CGImage) { return nil; }
	const int bw = 96, bh = 60;
	uint8_t *bufA = calloc((size_t)bw * bh, 4), *bufB = calloc((size_t)bw * bh, 4);
	if (!bufA || !bufB) { free(bufA); free(bufB); return nil; }
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(bufA, bw, bh, 8, bw * 4, rgb, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
	CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
	CGFloat iw = CGImageGetWidth(art.CGImage), ih = CGImageGetHeight(art.CGImage);
	CGFloat scale = MAX((CGFloat)bw / MAX(1, iw), (CGFloat)bh / MAX(1, ih));
	CGContextDrawImage(ctx, CGRectMake((bw - iw * scale) / 2, (bh - ih * scale) / 2, iw * scale, ih * scale), art.CGImage);
	CGContextRelease(ctx);
	for (int pass = 0; pass < 3; pass++) { box_blur_pass(bufA, bufB, bw, bh, 4, true); box_blur_pass(bufB, bufA, bw, bh, 4, false); }
	for (int i = 0; i < bw * bh; i++) {
		uint8_t *p = bufA + i * 4; int b = p[0], g = p[1], r = p[2];
		int lum = (r * 77 + g * 150 + b * 29) >> 8;
		r = lum + ((r - lum) * 135) / 100; g = lum + ((g - lum) * 135) / 100; b = lum + ((b - lum) * 135) / 100;
		uint8_t rr = (uint8_t)MAX(0, MIN(255, r));
		uint8_t gg = (uint8_t)MAX(0, MIN(255, g));
		uint8_t bb = (uint8_t)MAX(0, MIN(255, b));
		hk_tame_gamut_rgb(&rr, &gg, &bb);
		p[0] = bb; p[1] = gg; p[2] = rr; p[3] = 255;
	}
	if (!g_fluid_cur96) { g_fluid_cur96 = calloc((size_t)bw * bh, 4); }
	if (!g_fluid_prev96) { g_fluid_prev96 = calloc((size_t)bw * bh, 4); }
	if (!g_fluid_work120) { g_fluid_work120 = calloc((size_t)FLUID_W * FLUID_H, 4); }
	if (g_fluid_cur96 && g_fluid_prev96) {
		if (g_fluid_seeded) {
			memcpy(g_fluid_prev96, g_fluid_cur96, (size_t)bw * bh * 4);
			g_fluid_has_prev = true;
		}
		memcpy(g_fluid_cur96, bufA, (size_t)bw * bh * 4);
		g_fluid_seeded = true;
		g_fluid_xfade_t0_ms = now_ms();
	}
	CGContextRef outCtx = CGBitmapContextCreate(bufA, bw, bh, 8, bw * 4, rgb, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
	CGImageRef img = CGBitmapContextCreateImage(outCtx);
	UIImage *res = img ? [UIImage imageWithCGImage:img] : nil;
	if (img) { CGImageRelease(img); } if (outCtx) { CGContextRelease(outCtx); } CGColorSpaceRelease(rgb);
	free(bufA); free(bufB);
	return res;
}

static UIImage *g_kept_art, *g_kept_blur;
static NSData *g_kept_data;
static NSString *g_art_song, *g_last_song;
static NSDate *g_song_since;
static unsigned g_blur_gen;
static uint32_t *g_bg_cache_px;
static unsigned g_bg_cache_gen;
static int g_bg_cache_mode = -1; /* (aod<<1)|g_dark */
static bool g_music_bg_is_dark = true;
static bool g_music_ctrl_is_dark = true;

static double
bg_zone_lum(const uint8_t *base, int x0, int x1, int y0, int y1, int stride)
{
	x0 = MAX(0, MIN(SEEN_W, x0)); x1 = MAX(0, MIN(SEEN_W, x1));
	y0 = MAX(0, MIN(SEEN_H, y0)); y1 = MAX(0, MIN(SEEN_H, y1));
	if (x1 <= x0 || y1 <= y0 || stride < 1) { return 0.2; }
	double sum = 0.0; int cnt = 0;
	for (int sy = y0; sy < y1; sy += stride) {
		const uint8_t *row = base + (size_t)sy * SEEN_W * 4;
		for (int sx = x0; sx < x1; sx += stride) {
			const uint8_t *px = row + (size_t)sx * 4;
			sum += (0.2126 * px[2] + 0.7152 * px[1] + 0.0722 * px[0]) / 255.0;
			cnt++;
		}
	}
	return cnt > 0 ? (sum / cnt) : 0.2;
}

static void
current_artwork_update(UIImage **art_out, UIImage **blur_out)
{
	NSString *song = [NSString stringWithFormat:@"%@\n%@\n%@", info_string(@"Title") ?: @"", info_string(@"Artist") ?: @"", info_string(@"Album") ?: @""];
	if (![song isEqualToString:g_last_song]) { g_last_song = song; g_song_since = [NSDate date]; }
	NSData *artData = now_playing[@"kMRMediaRemoteNowPlayingInfoArtworkData"];
	if ([artData isKindOfClass:[NSData class]] && artData.length > 0) {
		if (![artData isEqualToData:g_kept_data]) {
			UIImage *d = [UIImage imageWithData:artData];
			if (d) { g_kept_art = d; g_kept_blur = make_blurred_backdrop(d); g_kept_data = artData; g_blur_gen++; }
		}
		if (g_kept_data == artData || [artData isEqualToData:g_kept_data]) { g_art_song = song; }
		if (art_out) { *art_out = g_kept_art; }
		if (blur_out) { *blur_out = g_kept_blur; }
		return;
	}
	bool keep = (g_kept_art != nil) && ([g_art_song isEqualToString:song] || (g_song_since && [g_song_since timeIntervalSinceNow] > -6));
	if (art_out) { *art_out = keep ? g_kept_art : nil; }
	if (blur_out) { *blur_out = keep ? g_kept_blur : nil; }
}

static bool g_partial_bg_copy;
static bool
blit_cached_music_bg(CGContextRef ctx, UIImage *blur, bool aod)
{
	if (!blur || !g_bg_cache_px) { return false; }
	int mode = ((aod ? 1 : 0) << 1) | (g_dark ? 1 : 0);
	uint64_t tnow = now_ms();
	double xfade = g_fluid_has_prev ? hk_clampd((double)(tnow - g_fluid_xfade_t0_ms) / 420.0, 0.0, 1.0) : 1.0;
	bool need_static_rebuild = (g_bg_cache_gen != g_blur_gen || g_bg_cache_mode != mode);
	bool want_fluid = (!aod && g_fluid_cur96 && g_fluid_work120);
	bool fluid_tick = want_fluid && (need_static_rebuild || (xfade < 1.0 && (g_fluid_last_ms == 0 || tnow - g_fluid_last_ms >= 24)) || (tnow - g_fluid_last_ms >= 64));
	g_fluid_live_active = want_fluid && (playing || xfade < 1.0);

	if (need_static_rebuild || fluid_tick) {
		if (want_fluid) {
			double dt = g_fluid_last_ms > 0 ? hk_clampd((double)(tnow - g_fluid_last_ms) / 1000.0, 0.0, 0.12) : 0.0;
			g_fluid_last_ms = tnow;
			double target_relax = playing ? 0.0 : 1.0;
			g_fluid_pause_relax += (target_relax - g_fluid_pause_relax) * hk_clampd(dt * 4.5, 0.0, 1.0);
			g_fluid_phase_s += dt * (playing ? 1.0 : 0.28);

			/* Measure base cover luminance once per song/mode so scrim & text contrast stay stable */
			if (need_static_rebuild) {
				int bw = 96, bh = 60;
				double tsum = 0.0, csum = 0.0; int tcnt = 0, ccnt = 0;
				for (int y = 0; y < bh; y++) {
					for (int x = 34; x < bw - 4; x++) {
						const uint8_t *p = g_fluid_cur96 + ((size_t)y * bw + x) * 4;
						double lm = (0.2126 * p[2] + 0.7152 * p[1] + 0.0722 * p[0]) / 255.0;
						if (y < 42) { tsum += lm; tcnt++; } else { csum += lm; ccnt++; }
					}
				}
				double text_lum = tcnt > 0 ? tsum / tcnt : 0.2;
				double ctrl_lum = ccnt > 0 ? csum / ccnt : 0.2;
				g_music_bg_is_dark = (text_lum < 0.60);
				g_music_ctrl_is_dark = (ctrl_lum < 0.60);
				say("music bg: text_lum=%.2f(%s) ctrl_lum=%.2f(%s) fluid=on",
				    text_lum, g_music_bg_is_dark ? "LIGHT" : "DARK",
				    ctrl_lum, g_music_ctrl_is_dark ? "LIGHT" : "DARK");
			}
			hk_fluid_render(g_fluid_cur96, g_fluid_has_prev ? g_fluid_prev96 : NULL,
			    96, 60, g_fluid_work120, FLUID_W, FLUID_H,
			    g_fluid_phase_s, g_fluid_pause_relax, xfade, g_music_bg_is_dark);

			CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
			CGContextRef fctx = CGBitmapContextCreate(g_fluid_work120, FLUID_W, FLUID_H, 8, FLUID_W * 4, rgb,
			    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
			CGImageRef fimg = fctx ? CGBitmapContextCreateImage(fctx) : NULL;
			CGContextRef bctx = CGBitmapContextCreate(g_bg_cache_px, SEEN_W, SEEN_H, 8, SEEN_W * 4, rgb,
			    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
			if (fimg && bctx) {
				CGContextSetInterpolationQuality(bctx, kCGInterpolationLow);
				CGContextDrawImage(bctx, CGRectMake(0, 0, SEEN_W, SEEN_H), fimg);
			}
			if (fimg) { CGImageRelease(fimg); }
			if (fctx) { CGContextRelease(fctx); }
			if (bctx) { CGContextRelease(bctx); }
			CGColorSpaceRelease(rgb);
			if (xfade >= 1.0) { g_fluid_has_prev = false; }
			/* Force full column flush whenever the fluid backdrop updates */
			g_partial_bg_copy = false;
		} else {
			CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
			CGContextRef bctx = CGBitmapContextCreate(g_bg_cache_px, SEEN_W, SEEN_H, 8, SEEN_W * 4, rgb,
			    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
			CGContextTranslateCTM(bctx, 0, SEEN_H); CGContextScaleCTM(bctx, 1, -1);
			UIGraphicsPushContext(bctx);
			CGContextSetInterpolationQuality(bctx, kCGInterpolationHigh);
			[blur drawInRect:CGRectMake(0, 0, SEEN_W, SEEN_H)];
			const uint8_t *raw_bytes = (const uint8_t *)g_bg_cache_px;
			double text_lum = bg_zone_lum(raw_bytes, MUSIC_LEFT, MUSIC_LEFT + MUSIC_W, 70, 395, 16);
			double ctrl_lum = bg_zone_lum(raw_bytes, MUSIC_LEFT, MUSIC_LEFT + MUSIC_W, 420, 565, 16);
			g_music_bg_is_dark = aod || (text_lum < 0.58);
			g_music_ctrl_is_dark = aod || (ctrl_lum < 0.58);
			CGFloat comps[8] = { 0, 0, 0, aod ? 0.54 : 0.14, 0, 0, 0, aod ? 0.68 : 0.36 };
			CGFloat locs[2] = { 0.0, 0.55 };
			CGGradientRef grad = CGGradientCreateWithColorComponents(rgb, comps, locs, 2);
			CGContextDrawLinearGradient(bctx, grad, CGPointMake(0, 0), CGPointMake(SEEN_W, 0), 0);
			CGGradientRelease(grad);
			UIGraphicsPopContext();
			CGContextRelease(bctx);
			CGColorSpaceRelease(rgb);
		}
		g_bg_cache_gen = g_blur_gen;
		g_bg_cache_mode = mode;
	}
	void *dst = CGBitmapContextGetData(ctx);
	if (!dst) { return false; }
	if (g_partial_bg_copy) {
		int x0 = MAX(0, MUSIC_LEFT - 14);
		int x1 = MIN(SEEN_W, MUSIC_LEFT + MUSIC_W + 14);
		size_t row_bytes = (size_t)(x1 - x0) * 4;
		uint8_t *d8 = (uint8_t *)dst;
		const uint8_t *s8 = (const uint8_t *)g_bg_cache_px;
		for (int y = 0; y < SEEN_H; y++) {
			memcpy(d8 + ((size_t)y * SEEN_W + x0) * 4, s8 + ((size_t)y * SEEN_W + x0) * 4, row_bytes);
		}
	} else {
		memcpy(dst, g_bg_cache_px, (size_t)SEEN_W * SEEN_H * 4);
	}
	return true;
}

/* ---- Enhanced word/char-by-char karaoke lyric engine ---- */

@interface HKLyricWord : NSObject
@property (nonatomic) double start;
@property (nonatomic) double duration;
@property (nonatomic, copy) NSString *text;
@end
@implementation HKLyricWord
@end

@interface HKLyricLine : NSObject
@property (nonatomic) double time;
@property (nonatomic) double endTime;
@property (nonatomic, copy) NSString *text;
@property (nonatomic, copy) NSString *translation;
@property (nonatomic, strong) NSArray<HKLyricWord *> *words;
@end
@implementation HKLyricLine
@end

static NSArray<HKLyricWord *> *
parse_karaoke_words(NSString *body, double line_start)
{
	NSRange probe = [body rangeOfString:@"<"];
	if (probe.location == NSNotFound) { return nil; }
	NSMutableArray<HKLyricWord *> *words = [NSMutableArray array];
	NSUInteger pos = 0;
	double cur_t = line_start;
	while (pos < body.length) {
		NSRange lt = [body rangeOfString:@"<" options:0 range:NSMakeRange(pos, body.length - pos)];
		if (lt.location == NSNotFound) {
			NSString *tail = [body substringFromIndex:pos];
			if (tail.length > 0) {
				HKLyricWord *w = [HKLyricWord new]; w.start = cur_t; w.duration = 0.45; w.text = tail;
				[words addObject:w];
			}
			break;
		}
		if (lt.location > pos) {
			NSString *seg = [body substringWithRange:NSMakeRange(pos, lt.location - pos)];
			HKLyricWord *w = [HKLyricWord new]; w.start = cur_t; w.duration = 0.35; w.text = seg;
			[words addObject:w];
		}
		NSRange gt = [body rangeOfString:@">" options:0 range:NSMakeRange(lt.location, body.length - lt.location)];
		if (gt.location == NSNotFound) { break; }
		NSString *tag = [body substringWithRange:NSMakeRange(lt.location + 1, gt.location - lt.location - 1)];
		int mm = 0; double ss = 0;
		if (sscanf(tag.UTF8String, "%d:%lf", &mm, &ss) == 2 && mm >= 0 && ss >= 0 && ss < 60) {
			double nt = mm * 60.0 + ss;
			if (words.count > 0) { words.lastObject.duration = MAX(0.05, nt - words.lastObject.start); }
			cur_t = nt;
		}
		pos = gt.location + 1;
	}
	return words.count > 0 ? words : nil;
}

static NSArray<HKLyricLine *> *
parse_lrc(NSString *raw, bool *enhanced_out)
{
	if (enhanced_out) { *enhanced_out = false; }
	if (raw.length == 0) { return nil; }
	NSMutableArray<HKLyricLine *> *out = [NSMutableArray array];
	for (NSString *row in [raw componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
		NSString *line = [row stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
		if (line.length == 0 || ![line hasPrefix:@"["]) { continue; }
		NSMutableArray<NSNumber *> *times = [NSMutableArray array];
		NSUInteger pos = 0;
		while (pos < line.length && [line characterAtIndex:pos] == '[') {
			NSRange close = [line rangeOfString:@"]" options:0 range:NSMakeRange(pos, line.length - pos)];
			if (close.location == NSNotFound) { break; }
			NSString *tag = [line substringWithRange:NSMakeRange(pos + 1, close.location - pos - 1)];
			int mm = 0; double ss = 0;
			if (sscanf(tag.UTF8String, "%d:%lf", &mm, &ss) == 2 && mm >= 0 && ss >= 0 && ss < 60) { [times addObject:@(mm * 60.0 + ss)]; }
			else { break; }
			pos = close.location + 1;
		}
		NSString *body = (pos < line.length) ? [[line substringFromIndex:pos] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]] : @"";
		if (times.count > 0 && body.length > 0) {
			for (NSNumber *tm in times) {
				HKLyricLine *l = [HKLyricLine new];
				l.time = tm.doubleValue;
				l.words = parse_karaoke_words(body, l.time);
				if (l.words != nil) {
					if (enhanced_out) { *enhanced_out = true; }
					NSMutableString *clean = [NSMutableString string];
					for (HKLyricWord *w in l.words) { [clean appendString:w.text]; }
					l.text = clean;
				} else {
					l.text = body;
				}
				[out addObject:l];
			}
		}
	}
	if (out.count == 0) { return nil; }
	[out sortUsingComparator:^NSComparisonResult(HKLyricLine *a, HKLyricLine *b) {
		return a.time < b.time ? NSOrderedAscending : (a.time > b.time ? NSOrderedDescending : NSOrderedSame);
	}];
	/* As REAREye does: shift earlier duplicate timestamps halfway back */
	for (NSUInteger i = 0; i + 1 < out.count; i++) {
		if (fabs(out[i].time - out[i + 1].time) < 0.001) {
			double prev_t = (i > 0) ? out[i - 1].time : 0.0;
			out[i].time = prev_t + (out[i].time - prev_t) * 0.5;
		}
	}
	for (NSUInteger i = 0; i < out.count; i++) {
		out[i].endTime = (i + 1 < out.count) ? out[i + 1].time : (out[i].time + 8.0);
	}
	return out;
}

static NSArray<HKLyricLine *> *
parse_plain_lyrics(NSString *raw, double song_dur)
{
	NSMutableArray<HKLyricLine *> *out = [NSMutableArray array];
	for (NSString *row in [raw componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
		NSString *s = [row stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
		if (s.length > 0) {
			HKLyricLine *l = [HKLyricLine new]; l.text = s; [out addObject:l];
		}
	}
	if (out.count == 0) { return nil; }
	double step = (song_dur > 10.0) ? MAX(2.0, MIN(6.5, song_dur / (double)out.count)) : 4.0;
	for (NSUInteger i = 0; i < out.count; i++) {
		out[i].time = i * step;
		out[i].endTime = (i + 1) * step;
	}
	return out;
}

static NSInteger g_last_lrc_idx = -1;
static NSDate *g_lrc_changed_at;
static NSString *g_cached_lrc_key;
static NSArray<HKLyricLine *> *g_cached_lrc;
static NSMutableDictionary<NSString *, NSNumber *> *g_net_attempts;
static NSMutableDictionary<NSString *, NSNumber *> *g_net_last_try;
static bool g_net_fetching;

static uint64_t
fnv1a_64(const char *str)
{
	uint64_t h = 14695981039346656037ULL;
	for (const unsigned char *p = (const unsigned char *)str; *p; p++) {
		h ^= (uint64_t)(*p);
		h *= 1099511628211ULL;
	}
	return h;
}

static NSString *
norm_match_str(NSString *in)
{
	if (in.length == 0) { return @""; }
	NSMutableString *out = [NSMutableString stringWithCapacity:in.length];
	NSCharacterSet *keep = [NSCharacterSet alphanumericCharacterSet];
	NSString *low = [in lowercaseString];
	for (NSUInteger i = 0; i < low.length; ) {
		NSRange r = [low rangeOfComposedCharacterSequenceAtIndex:i];
		NSString *ch = [low substringWithRange:r];
		unichar c0 = [ch characterAtIndex:0];
		if ((c0 >= 0x4E00 && c0 <= 0x9FFF) || [keep characterIsMember:c0]) {
			[out appendString:ch];
		}
		i = r.location + r.length;
	}
	return out;
}

/* Parse NetEase YRC word-by-word format: [startMs,durMs](wordStartMs,wordDurMs,0)字... */
static NSArray<HKLyricLine *> *
parse_netease_yrc(NSString *raw, bool *enhanced_out)
{
	if (enhanced_out) { *enhanced_out = false; }
	if (raw.length == 0) { return nil; }
	NSMutableArray<HKLyricLine *> *out = [NSMutableArray array];
	for (NSString *row in [raw componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
		NSString *line = [row stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
		if (![line hasPrefix:@"["]) { continue; }
		long startMs = 0, durMs = 0;
		const char *cs = line.UTF8String;
		if (!cs || sscanf(cs, "[%ld,%ld]", &startMs, &durMs) != 2) { continue; }
		NSRange rb = [line rangeOfString:@"]"];
		if (rb.location == NSNotFound || rb.location + 1 >= line.length) { continue; }
		NSString *body = [line substringFromIndex:rb.location + 1];
		NSMutableArray<HKLyricWord *> *words = [NSMutableArray array];
		NSMutableString *full = [NSMutableString string];
		NSUInteger pos = 0;
		while (pos < body.length) {
			NSRange lp = [body rangeOfString:@"(" options:0 range:NSMakeRange(pos, body.length - pos)];
			if (lp.location == NSNotFound) { break; }
			NSRange rp = [body rangeOfString:@")" options:0 range:NSMakeRange(lp.location, body.length - lp.location)];
			if (rp.location == NSNotFound) { break; }
			NSString *meta = [body substringWithRange:NSMakeRange(lp.location + 1, rp.location - lp.location - 1)];
			long ws = 0, wd = 0; int wz = 0;
			if (sscanf(meta.UTF8String, "%ld,%ld,%d", &ws, &wd, &wz) >= 2) {
				NSUInteger tStart = rp.location + 1;
				NSRange nextLp = [body rangeOfString:@"(" options:0 range:NSMakeRange(tStart, body.length - tStart)];
				NSUInteger tEnd = (nextLp.location == NSNotFound) ? body.length : nextLp.location;
				if (tEnd > tStart) {
					NSString *wt = [body substringWithRange:NSMakeRange(tStart, tEnd - tStart)];
					HKLyricWord *w = [HKLyricWord new];
					w.start = ws / 1000.0;
					w.duration = MAX(0.05, wd / 1000.0);
					w.text = wt;
					[words addObject:w];
					[full appendString:wt];
				}
				pos = tEnd;
			} else {
				pos = rp.location + 1;
			}
		}
		if (full.length > 0) {
			HKLyricLine *l = [HKLyricLine new];
			l.time = startMs / 1000.0;
			l.endTime = (startMs + MAX(500L, durMs)) / 1000.0;
			l.text = full;
			l.words = words.count > 0 ? words : nil;
			if (l.words && enhanced_out) { *enhanced_out = true; }
			[out addObject:l];
		}
	}
	if (out.count == 0) { return nil; }
	[out sortUsingComparator:^NSComparisonResult(HKLyricLine *a, HKLyricLine *b) {
		return a.time < b.time ? NSOrderedAscending : (a.time > b.time ? NSOrderedDescending : NSOrderedSame);
	}];
	for (NSUInteger i = 0; i < out.count; i++) {
		if (i + 1 < out.count && out[i].endTime > out[i + 1].time) { out[i].endTime = out[i + 1].time; }
		if (i + 1 == out.count && out[i].endTime < out[i].time + 1.0) { out[i].endTime = out[i].time + 8.0; }
	}
	return out;
}

static NSString *
net_lrc_cache_path(NSString *ctxKey)
{
	uint64_t h = fnv1a_64(ctxKey.UTF8String ?: "");
	return [NSString stringWithFormat:@"%s/net_%016llx.lrc", LYRICS_DIR, (unsigned long long)h];
}

static NSString *
net_lrc_ctx_key(NSString *artist, NSString *album, double dur)
{
	return [NSString stringWithFormat:@"%@\t%@\t%ld", artist ?: @"", album ?: @"", (long)llround(dur)];
}

/* The string `key` of a reply's object, nil where either is something else. */
static NSString *
text_in(id object, NSString *key)
{
	id text = [object isKindOfClass:[NSDictionary class]] ? object[key] : nil;
	return [text isKindOfClass:[NSString class]] ? text : nil;
}

static NSData *
http_get_sync(NSString *urlStr, double timeoutSec)
{
	NSURL *url = [NSURL URLWithString:urlStr];
	if (!url) { return nil; }
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:timeoutSec];
	[req setValue:@"https://music.163.com/" forHTTPHeaderField:@"Referer"];
	[req setValue:@"Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X)" forHTTPHeaderField:@"User-Agent"];
	__block NSData *resData = nil;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
	cfg.timeoutIntervalForRequest = timeoutSec;
	cfg.timeoutIntervalForResource = timeoutSec;
	NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];
	[[sess dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
		NSHTTPURLResponse *hr = [resp isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)resp : nil;
		if (!err && data.length > 0 && (!hr || (hr.statusCode >= 200 && hr.statusCode < 300))) {
			resData = data;
		}
		dispatch_semaphore_signal(sem);
	}] resume];
	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)((timeoutSec + 1.0) * NSEC_PER_SEC)));
	[sess invalidateAndCancel];
	return resData;
}

static bool
lyric_contains_probe(NSArray<HKLyricLine *> *lines, NSString *normProbe, double elapsed)
{
	if (normProbe.length < 2 || lines.count == 0) { return false; }
	for (HKLyricLine *l in lines) {
		if (elapsed > 1.0 && fabs(l.time - elapsed) > 20.0) { continue; }
		NSString *nl = norm_match_str(l.text);
		if (nl.length >= 2 && ([nl containsString:normProbe] || [normProbe containsString:nl])) { return true; }
	}
	/* Fallback without tight elapsed gate in case user seeked or intro offset shifted */
	for (HKLyricLine *l in lines) {
		NSString *nl = norm_match_str(l.text);
		if (nl.length >= 3 && ([nl containsString:normProbe] || [normProbe containsString:nl])) { return true; }
	}
	return false;
}

/* Only where the owner asked for it (NET_LYRICS_FILE): it sends the song's artist, album and current line to music.163.com. */
static void
maybe_fetch_netease_lyrics(NSString *curLine, NSString *artist, NSString *album, double dur, double elapsed)
{
	if (access(NO_LYRICS_FILE, F_OK) == 0 || access(NET_LYRICS_FILE, F_OK) != 0) { return; }
	if (artist.length == 0 && album.length == 0) { return; }
	NSString *ctxKey = net_lrc_ctx_key(artist, album, dur);
	if ([ctxKey isEqualToString:g_net_lrc_ctx] && g_net_lrc != nil) { return; }
	/* Check disk cache first (instant, 0 network) */
	NSString *cachePath = net_lrc_cache_path(ctxKey);
	if (g_net_lrc == nil || ![ctxKey isEqualToString:g_net_lrc_ctx]) {
		NSString *cached = [NSString stringWithContentsOfFile:cachePath encoding:NSUTF8StringEncoding error:nil];
		if (cached.length > 0) {
			bool enh = false;
			NSArray<HKLyricLine *> *parsed = [cached hasPrefix:@"YRC\n"]
			    ? parse_netease_yrc([cached substringFromIndex:4], &enh)
			    : parse_lrc(cached, &enh);
			if (parsed.count > 0) {
				NSString *normP = norm_match_str(curLine);
				if (normP.length < 2 || lyric_contains_probe(parsed, normP, 0.0)) {
					g_net_lrc_ctx = ctxKey; g_net_lrc = parsed; g_last_lrc_idx = -1;
					say("lyrics: net-cache HIT (%lu lines, enh=%d)", (unsigned long)parsed.count, enh);
					return;
				}
			}
		}
	}
	if (g_net_fetching) { return; }
	if (!g_net_attempts) { g_net_attempts = [NSMutableDictionary dictionary]; }
	if (!g_net_last_try) { g_net_last_try = [NSMutableDictionary dictionary]; }
	int tries = [g_net_attempts[ctxKey] intValue];
	uint64_t ms = now_ms();
	uint64_t lastT = [g_net_last_try[ctxKey] unsignedLongLongValue];
	if (tries >= 3 || (lastT != 0 && ms - lastT < 15000)) { return; }
	g_net_attempts[ctxKey] = @(tries + 1);
	g_net_last_try[ctxKey] = @(ms);
	g_net_fetching = true;

	NSString *qArtist = artist ?: @"", *qAlbum = album ?: @"", *qProbe = curLine ?: @"";
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool {
			NSString *query = qAlbum.length > 0 ? [NSString stringWithFormat:@"%@ %@", qArtist, qAlbum] : [NSString stringWithFormat:@"%@ %@", qArtist, qProbe];
			if (tries == 1 && qProbe.length >= 2) {
				/* Second attempt searches artist + current lyric line directly */
				query = [NSString stringWithFormat:@"%@ %@", qArtist, qProbe];
			}
			query = [[query stringByReplacingOccurrencesOfString:@"/" withString:@" "] stringByReplacingOccurrencesOfString:@"\\" withString:@" "];
			NSMutableCharacterSet *allowed = [[NSCharacterSet URLQueryAllowedCharacterSet] mutableCopy];
			[allowed removeCharactersInString:@"&+=#?;"];
			NSString *enc = [query stringByAddingPercentEncodingWithAllowedCharacters:allowed];
			NSString *searchURL = [NSString stringWithFormat:@"https://music.163.com/api/search/get/web?s=%@&type=1&limit=10", enc];
			NSData *sd = http_get_sync(searchURL, 5.0);
			NSArray<HKLyricLine *> *bestLines = nil;
			NSString *bestRaw = nil;
			NSString *bestName = nil;
			bool bestEnh = false;
			if (sd.length > 0) {
				NSDictionary *json = [NSJSONSerialization JSONObjectWithData:sd options:0 error:nil];
				NSDictionary *result = [json isKindOfClass:[NSDictionary class]] ? json[@"result"] : nil;
				NSArray *songs = [result isKindOfClass:[NSDictionary class]] ? result[@"songs"] : nil;
				if ([songs isKindOfClass:[NSArray class]] && songs.count > 0) {
					NSString *normP = norm_match_str(qProbe);
					NSString *normAlb = norm_match_str(qAlbum);
					/* Sort candidates by duration proximity + album match */
					NSMutableArray<NSDictionary *> *ranked = [NSMutableArray array];
					for (id obj in songs) {
						if (![obj isKindOfClass:[NSDictionary class]]) { continue; }
						NSDictionary *sg = obj;
						double sdur = [sg[@"duration"] doubleValue] / 1000.0;
						double ddiff = (dur > 1.0 && sdur > 1.0) ? fabs(dur - sdur) : 0.0;
						if (dur > 5.0 && sdur > 1.0 && ddiff > 15.0) { continue; }
						double score = ddiff;
						NSString *salb = norm_match_str(text_in(sg[@"album"], @"name") ?: @"");
						if (normAlb.length > 0 && [salb isEqualToString:normAlb]) { score -= 4.0; }
						[ranked addObject:@{ @"song": sg, @"score": @(score), @"ddiff": @(ddiff) }];
					}
					[ranked sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
						return [a[@"score"] compare:b[@"score"]];
					}];
					int checked = 0;
					for (NSDictionary *item in ranked) {
						if (checked >= 5) { break; }
						checked++;
						NSDictionary *sg = item[@"song"];
						long long sid = [sg[@"id"] longLongValue];
						if (sid <= 0) { continue; }
						NSString *lyURL = [NSString stringWithFormat:@"https://music.163.com/api/song/lyric?id=%lld&lv=1&yv=1&tv=1", sid];
						NSData *ld = http_get_sync(lyURL, 4.0);
						if (ld.length == 0) { continue; }
						NSDictionary *lj = [NSJSONSerialization JSONObjectWithData:ld options:0 error:nil];
						if (![lj isKindOfClass:[NSDictionary class]]) { continue; }
						NSString *yrc = text_in(lj[@"yrc"], @"lyric");
						NSString *lrc = text_in(lj[@"lrc"], @"lyric");
						NSString *tlrc = text_in(lj[@"tlyric"], @"lyric");
						bool enh = false;
						NSArray<HKLyricLine *> *parsed = (yrc.length > 0) ? parse_netease_yrc(yrc, &enh) : nil;
						NSString *rawSave = nil;
						if (parsed.count > 0) { rawSave = [@"YRC\n" stringByAppendingString:yrc]; }
						else if (lrc.length > 0) { parsed = parse_lrc(lrc, &enh); rawSave = lrc; }
						if (parsed.count == 0) { continue; }
						if (tlrc.length > 0) {
							bool tenh = false;
							NSArray<HKLyricLine *> *tparsed = parse_lrc(tlrc, &tenh);
							for (HKLyricLine *ml in parsed) {
								HKLyricLine *bestT = nil;
								double bestDiff = 0.65;
								for (HKLyricLine *tl in tparsed) {
									double df = fabs(tl.time - ml.time);
									if (df < bestDiff) { bestDiff = df; bestT = tl; }
								}
								if (bestT && bestT.text.length > 0) { ml.translation = bestT.text; }
							}
						}
						bool matched = lyric_contains_probe(parsed, normP, elapsed);
						double ddiff = [item[@"ddiff"] doubleValue];
						if (matched || (bestLines == nil && ranked.count == 1 && ddiff <= 2.5 && normAlb.length > 0)) {
							bestLines = parsed; bestRaw = rawSave; bestEnh = enh;
							bestName = [sg[@"name"] isKindOfClass:[NSString class]] ? sg[@"name"] : @"?";
							if (matched) { break; }
						}
					}
				}
			}
			dispatch_async(dispatch_get_main_queue(), ^{
				g_net_fetching = false;
				if (bestLines.count > 0) {
					g_net_lrc_ctx = ctxKey;
					g_net_lrc = bestLines;
					g_last_lrc_idx = -1;
					if (bestRaw.length > 0) {
						mkdir(LYRICS_DIR, 0755); chown(LYRICS_DIR, 501, 501);
						[bestRaw writeToFile:cachePath atomically:YES encoding:NSUTF8StringEncoding error:nil];
						chown(cachePath.UTF8String, 501, 501); chmod(cachePath.UTF8String, 0644);
					}
					say("lyrics: net-lrc HIT '%s' (%lu lines, enh=%d)", bestName.UTF8String ?: "?", (unsigned long)bestLines.count, bestEnh);
					if (refresh) { refresh(); }
				} else {
					say("lyrics: net-lrc miss (try %d, dur=%.0fs)", tries + 1, dur);
				}
			});
		}
	});
}

static NSInteger
lrc_bsearch(NSArray<HKLyricLine *> *lines, double t)
{
	NSInteger lo = 0, hi = (NSInteger)lines.count - 1;
	while (lo <= hi) {
		NSInteger mid = lo + ((hi - lo) >> 1);
		if (lines[mid].time <= t) { lo = mid + 1; } else { hi = mid - 1; }
	}
	return hi;
}

static NSArray<HKLyricLine *> *
active_lrc_lines(void)
{
	if (g_cached_lrc.count > 0) { return g_cached_lrc; }
	id dObj = now_playing[@"kMRMediaRemoteNowPlayingInfoDuration"];
	double dur = [dObj respondsToSelector:@selector(doubleValue)] ? [dObj doubleValue] : 0;
	NSString *artist = info_string(@"Artist") ?: @"";
	NSString *album = info_string(@"Album") ?: @"";
	if (g_net_lrc.count > 0 && [net_lrc_ctx_key(artist, album, dur) isEqualToString:g_net_lrc_ctx]) {
		return g_net_lrc;
	}
	return nil;
}

static uint64_t
lrc_next_delay_ms(double elapsed, uint64_t max_ms)
{
	NSArray<HKLyricLine *> *lines = active_lrc_lines();
	if (!lines || lines.count == 0) { return max_ms; }
	double t = elapsed + lyric_offset_secs() + 0.12;
	NSInteger nxt = lrc_bsearch(lines, t) + 1;
	if (nxt >= 0 && nxt < (NSInteger)lines.count) {
		double diff_ms = (lines[nxt].time - t) * 1000.0;
		if (diff_ms >= 40.0 && diff_ms < (double)max_ms) { return (uint64_t)ceil(diff_ms); }
	}
	return max_ms;
}

static hk_spring_t g_lrc_spring = { 1.0, 0.0, 1.0, 190.0, 26.0, true };
static uint64_t g_lrc_spring_last_ms;
static bool g_lrc_spring_init;
static double g_interlude_t = -1.0;
static double g_interlude_dur = 0.0;

static HKLyricLine *
current_lyric_line(NSString *title, NSString *artist, double elapsed, HKLyricLine **prev_out, HKLyricLine **next_out, HKLyricLine **next2_out, double *scroll_p_out, bool *before_first_out)
{
	if (prev_out) { *prev_out = nil; }
	if (next_out) { *next_out = nil; }
	if (next2_out) { *next2_out = nil; }
	if (scroll_p_out) { *scroll_p_out = 1.0; }
	if (before_first_out) { *before_first_out = false; }
	if (access(NO_LYRICS_FILE, F_OK) == 0 || title.length == 0) { return nil; }
	static NSDate *last_probe;
	NSString *key = [NSString stringWithFormat:@"%@\t%@", title, artist ?: @""];
	id dObj0 = now_playing[@"kMRMediaRemoteNowPlayingInfoDuration"];
	double dur0 = [dObj0 respondsToSelector:@selector(doubleValue)] ? [dObj0 doubleValue] : 0;
	NSString *alb0 = info_string(@"Album") ?: @"";
	bool have_net = (g_net_lrc.count > 0 && [net_lrc_ctx_key(artist, alb0, dur0) isEqualToString:g_net_lrc_ctx]);
	if (!have_net && (![key isEqualToString:g_cached_lrc_key] || (!g_cached_lrc && (!last_probe || [last_probe timeIntervalSinceNow] < -8)))) {
		g_cached_lrc_key = key; g_cached_lrc = nil; last_probe = [NSDate date]; g_last_lrc_idx = -1;
		const char *src = "none";
		bool enhanced = false;
		NSUInteger raw_len = 0;
		id dObj = now_playing[@"kMRMediaRemoteNowPlayingInfoDuration"];
		double dur = [dObj respondsToSelector:@selector(doubleValue)] ? [dObj doubleValue] : 0;

		id raw = now_playing[@"kMRMediaRemoteNowPlayingInfoLyrics"];
		if (![raw isKindOfClass:[NSString class]]) { raw = now_playing[@"Lyrics"]; }
		if (![raw isKindOfClass:[NSString class]]) { raw = now_playing[@"kMRMediaRemoteNowPlayingInfoLyric"]; }
		if ([raw isKindOfClass:[NSString class]] && [(NSString *)raw length] > 0) {
			raw_len = [(NSString *)raw length];
			g_cached_lrc = parse_lrc((NSString *)raw, &enhanced);
			if (g_cached_lrc) { src = enhanced ? "mr-enhanced-lrc" : "mr-lrc"; }
			else { g_cached_lrc = parse_plain_lyrics((NSString *)raw, dur); src = g_cached_lrc ? "mr-plain" : "mr-empty"; }
		}
		if (!g_cached_lrc) {
			NSCharacterSet *bad = [NSCharacterSet characterSetWithCharactersInString:@"/\\:*?\"<>|"];
			NSString *st = [[title componentsSeparatedByCharactersInSet:bad] componentsJoinedByString:@"_"];
			NSString *sa = artist.length ? [[artist componentsSeparatedByCharactersInSet:bad] componentsJoinedByString:@"_"] : @"";
			NSArray<NSString *> *paths = sa.length ? @[
				[NSString stringWithFormat:@"%s/%@ - %@.lrc", LYRICS_DIR, sa, st],
				[NSString stringWithFormat:@"%s/%@.lrc", LYRICS_DIR, st],
			] : @[ [NSString stringWithFormat:@"%s/%@.lrc", LYRICS_DIR, st] ];
			for (NSString *path in paths) {
				NSString *txt = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
				if (txt.length > 0) {
					raw_len = txt.length;
					g_cached_lrc = parse_lrc(txt, &enhanced);
					if (g_cached_lrc) { src = enhanced ? "file-enhanced-lrc" : "file-lrc"; break; }
				}
			}
		}
		/* Log keys (without binary artwork) so we see exactly what NetEase Cloud Music sends! */
		NSMutableArray<NSString *> *ks = [NSMutableArray array];
		for (NSString *k in now_playing.allKeys) {
			if ([k rangeOfString:@"Artwork"].location != NSNotFound) { [ks addObject:@"<art>"]; continue; }
			[ks addObject:[k stringByReplacingOccurrencesOfString:@"kMRMediaRemoteNowPlayingInfo" withString:@""]];
		}
		say("lyrics: '%s' -> %s (lines=%lu enh=%d raw=%lu keys=%s)",
		    title.UTF8String ?: "", src, (unsigned long)g_cached_lrc.count, enhanced, (unsigned long)raw_len,
		    [ks componentsJoinedByString:@","].UTF8String ?: "");
	}
	NSArray<HKLyricLine *> *lines = g_cached_lrc;
	if (!lines || lines.count == 0) {
		id dObj = now_playing[@"kMRMediaRemoteNowPlayingInfoDuration"];
		double dur = [dObj respondsToSelector:@selector(doubleValue)] ? [dObj doubleValue] : 0;
		NSString *album = info_string(@"Album") ?: @"";
		NSString *ctxKey = net_lrc_ctx_key(artist, album, dur);
		if (g_net_lrc.count > 0 && [ctxKey isEqualToString:g_net_lrc_ctx]) {
			lines = g_net_lrc;
		} else {
			maybe_fetch_netease_lyrics(g_title_cur.length > 0 ? g_title_cur : title, artist, album, dur, elapsed);
		}
	}
	if (lines != nil && lines.count > 0) {
		double t = elapsed + lyric_offset_secs() + 0.12;
		NSInteger idx = lrc_bsearch(lines, t);
		uint64_t tms = now_ms();
		if (!g_lrc_spring_init) {
			hk_spring_init(&g_lrc_spring, 1.0, 190.0, 25.4);
			g_lrc_spring_last_ms = tms;
			g_lrc_spring_init = true;
		}
		g_interlude_t = -1.0; g_interlude_dur = 0.0;
		if (idx < 0) {
			/* Before first lyric line (intro): signal caller to show intro + optional 3-dot breathing */
			if (before_first_out && lines[0].time > 2.0) { *before_first_out = true; }
			if (lines[0].time >= 3.2 && t >= 0.0 && t < lines[0].time) {
				g_interlude_t = t; g_interlude_dur = lines[0].time;
			}
			if (next_out) { *next_out = lines[0]; }
			if (next2_out && lines.count > 1) { *next2_out = lines[1]; }
			idx = -1;
			if (idx != g_last_lrc_idx) { g_last_lrc_idx = idx; g_lrc_changed_at = [NSDate date]; g_aod_burst_until_ms = tms + 650; }
			return nil;
		}
		if (idx != g_last_lrc_idx) {
			double gap_s = (idx + 1 < (NSInteger)lines.count) ? (lines[idx + 1].time - lines[idx].time) : 0.6;
			double k = hk_lyric_stiffness(gap_s);
			g_last_lrc_idx = idx;
			g_lrc_changed_at = [NSDate date];
			/* Inherit velocity across rapid lyric jumps for fluid 120 Hz spring motion. */
			if (g_lrc_spring.pos > 0.75) { g_lrc_spring.pos = 0.0; }
			hk_spring_retarget(&g_lrc_spring, 1.0, k, 0.88);
			g_lrc_spring_last_ms = tms;
			g_title_burst_until_ms = tms + 520;
			g_aod_burst_until_ms = tms + 520;
		}
		/* Advance analytical spring by real elapsed dt */
		double dt_s = (tms > g_lrc_spring_last_ms) ? ((double)(tms - g_lrc_spring_last_ms) / 1000.0) : 0.0;
		g_lrc_spring_last_ms = tms;
		double sp_val = hk_spring_step(&g_lrc_spring, dt_s);
		if (scroll_p_out) {
			*scroll_p_out = hk_clampd(sp_val, 0.0, 1.06);
		}
		/* Interlude detection: quiet gap >= 3.5s after current line finishes */
		double cur_end = lines[idx].endTime;
		if (cur_end > lines[idx].time && idx + 1 < (NSInteger)lines.count) {
			double next_t = lines[idx + 1].time;
			double gap_d = next_t - cur_end;
			if (gap_d >= 3.5 && t > cur_end + 0.15 && t < next_t - 0.05) {
				g_interlude_t = t - cur_end;
				g_interlude_dur = gap_d;
			}
		}
		if (prev_out && idx > 0) { *prev_out = lines[idx - 1]; }
		if (next_out && idx + 1 < (NSInteger)lines.count) { *next_out = lines[idx + 1]; }
		if (next2_out && idx + 2 < (NSInteger)lines.count) { *next2_out = lines[idx + 2]; }
		return lines[idx];
	}
	return nil;
}

static NSInteger
peek_lyric_idx(NSString *title, NSString *artist, double elapsed)
{
	NSArray<HKLyricLine *> *lines = active_lrc_lines();
	if (!lines || lines.count == 0) { return -1; }
	(void)title; (void)artist;
	return lrc_bsearch(lines, elapsed + lyric_offset_secs() + 0.12);
}

static UIColor *
lerp_color(UIColor *a, UIColor *b, CGFloat t)
{
	CGFloat r0 = 0, g0 = 0, b0 = 0, a0 = 0, r1 = 0, g1 = 0, b1 = 0, a1 = 0;
	[a getRed:&r0 green:&g0 blue:&b0 alpha:&a0];
	[b getRed:&r1 green:&g1 blue:&b1 alpha:&a1];
	t = MAX(0.0, MIN(1.0, t));
	return [UIColor colorWithRed:r0 + (r1 - r0) * t green:g0 + (g1 - g0) * t blue:b0 + (b1 - b0) * t alpha:a0 + (a1 - a0) * t];
}

/* Multi-line text wrapper + smooth feathered LinearGradient sweep
 * (the idea: killerprojecte/REAREye:
 *  whole-row gradient sweep with 0.28*fontSize feather edge + subtle lit glow). */
static NSArray<NSString *> *
wrap_lyric_rows(NSString *text, UIFont *font, CGFloat maxW, NSUInteger maxRowsCap)
{
	if (text.length == 0 || maxRowsCap == 0) { return @[]; }
	NSDictionary *mAttr = @{ NSFontAttributeName: font };
	NSMutableArray<NSString *> *rows = [NSMutableArray array];
	NSMutableString *cur = [NSMutableString string];
	NSUInteger lastSpaceInCur = NSNotFound;
	CGFloat curW = 0.0;
	for (NSUInteger i = 0; i < text.length; ) {
		NSRange r = [text rangeOfComposedCharacterSequenceAtIndex:i];
		NSString *ch = [text substringWithRange:r];
		if ([ch isEqualToString:@"\n"]) {
			[rows addObject:[cur copy]];
			if (rows.count >= maxRowsCap) { return rows; }
			[cur setString:@""]; curW = 0.0; lastSpaceInCur = NSNotFound;
			i = r.location + r.length;
			continue;
		}
		CGFloat cw = [ch sizeWithAttributes:mAttr].width;
		if (cur.length > 0 && curW + cw > maxW) {
			if (rows.count + 1 >= maxRowsCap) {
				/* Truncate cleanly with ellipsis on final allowed row */
				while (cur.length > 0 && [[cur stringByAppendingString:@"…"] sizeWithAttributes:mAttr].width > maxW) {
					NSRange last = [cur rangeOfComposedCharacterSequenceAtIndex:cur.length - 1];
					[cur deleteCharactersInRange:last];
				}
				[rows addObject:[cur stringByAppendingString:@"…"]];
				return rows;
			}
			if (lastSpaceInCur != NSNotFound && lastSpaceInCur > 0) {
				NSString *head = [[cur substringToIndex:lastSpaceInCur] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
				NSString *tail = [[cur substringFromIndex:lastSpaceInCur] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
				[rows addObject:head];
				[cur setString:tail];
				[cur appendString:ch];
				curW = [cur sizeWithAttributes:mAttr].width;
				lastSpaceInCur = NSNotFound;
			} else {
				[rows addObject:[cur copy]];
				[cur setString:ch];
				curW = cw;
				lastSpaceInCur = NSNotFound;
			}
		} else {
			if ([ch isEqualToString:@" "]) { lastSpaceInCur = cur.length; }
			[cur appendString:ch];
			curW += cw;
		}
		i = r.location + r.length;
	}
	if (cur.length > 0 && rows.count < maxRowsCap) { [rows addObject:[cur copy]]; }
	return rows;
}

static CGFloat
draw_text_swept_multiline(CGContextRef ctx, NSString *text, CGFloat x, CGFloat y, CGFloat maxW, CGFloat fontSize,
    UIFontWeight weight, NSUInteger maxRowsCap, UIColor *litColor, UIColor *unlitColor, double progress, bool glow)
{
	if (text.length == 0) { return 0; }
	(void)glow;
	/* Cache wrapped rows + pre-rasterized lit/unlit BGRA bitmaps (1x per phrase, zero TransparencyLayer per frame!). */
	static NSString *s_cache_text;
	static CGFloat s_cache_maxW, s_cache_sz, s_cache_widths[4], s_cache_totalW;
	static UIFontWeight s_cache_wt;
	static NSUInteger s_cache_cap, s_cache_n;
	static NSArray<NSString *> *s_cache_rows;
	static UIFont *s_cache_font;
	static uint32_t s_cache_lit_rgba, s_cache_unlit_rgba;
	static uint8_t *s_lit_bm[4], *s_unlit_bm[4];
	static int s_bm_w[4], s_bm_h[4];

	CGFloat r0 = 1, g0 = 1, b0 = 1, a0 = 1, r1 = 1, g1 = 1, b1 = 1, a1 = 0.4;
	[litColor getRed:&r0 green:&g0 blue:&b0 alpha:&a0];
	[unlitColor getRed:&r1 green:&g1 blue:&b1 alpha:&a1];
	uint32_t lit_key = ((uint32_t)lround(r0 * 255) << 24) | ((uint32_t)lround(g0 * 255) << 16) |
	    ((uint32_t)lround(b0 * 255) << 8) | (uint32_t)lround(a0 * 255);
	uint32_t unlit_key = ((uint32_t)lround(r1 * 255) << 24) | ((uint32_t)lround(g1 * 255) << 16) |
	    ((uint32_t)lround(b1 * 255) << 8) | (uint32_t)lround(a1 * 255);

	bool layout_changed = (!s_cache_rows || ![text isEqualToString:s_cache_text] || fabs(maxW - s_cache_maxW) > 0.5 ||
	    fabs(fontSize - s_cache_sz) > 0.5 || weight != s_cache_wt || maxRowsCap != s_cache_cap);
	bool color_changed = (lit_key != s_cache_lit_rgba || unlit_key != s_cache_unlit_rgba);

	if (layout_changed) {
		s_cache_text = [text copy]; s_cache_maxW = maxW; s_cache_sz = fontSize;
		s_cache_wt = weight; s_cache_cap = maxRowsCap;
		s_cache_font = [UIFont systemFontOfSize:fontSize weight:weight];
		s_cache_rows = wrap_lyric_rows(text, s_cache_font, maxW, maxRowsCap);
		NSDictionary *mAttr = @{ NSFontAttributeName: s_cache_font };
		s_cache_n = MIN((NSUInteger)4, s_cache_rows.count);
		s_cache_totalW = 0.0;
		for (NSUInteger i = 0; i < s_cache_n; i++) {
			s_cache_widths[i] = MAX(1.0, MIN(maxW, [s_cache_rows[i] sizeWithAttributes:mAttr].width));
			s_cache_totalW += s_cache_widths[i];
		}
	}
	if (s_cache_n == 0) { return 0; }
	CGFloat lineH = fontSize * 1.20;
	if (layout_changed || color_changed) {
		s_cache_lit_rgba = lit_key;
		s_cache_unlit_rgba = unlit_key;
		NSDictionary *litAttr = @{ NSFontAttributeName: s_cache_font, NSForegroundColorAttributeName: litColor };
		NSDictionary *dimAttr = @{ NSFontAttributeName: s_cache_font, NSForegroundColorAttributeName: unlitColor };
		CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
		for (int i = 0; i < 4; i++) {
			free(s_lit_bm[i]); s_lit_bm[i] = NULL;
			free(s_unlit_bm[i]); s_unlit_bm[i] = NULL;
			s_bm_w[i] = 0; s_bm_h[i] = 0;
		}
		for (NSUInteger i = 0; i < s_cache_n; i++) {
			int bw = MAX(1, MIN(SEEN_W, (int)ceil(s_cache_widths[i]) + 8));
			int bh = MAX(1, MIN(220, (int)ceil(lineH) + 8));
			uint8_t *lbm = calloc((size_t)bw * bh, 4);
			uint8_t *ubm = calloc((size_t)bw * bh, 4);
			if (!lbm || !ubm) { free(lbm); free(ubm); continue; }
			for (int pass = 0; pass < 2; pass++) {
				uint8_t *buf = (pass == 0) ? lbm : ubm;
				CGContextRef rc = CGBitmapContextCreate(buf, bw, bh, 8, bw * 4, rgb,
				    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
				if (rc) {
					CGContextTranslateCTM(rc, 0, bh);
					CGContextScaleCTM(rc, 1, -1);
					UIGraphicsPushContext(rc);
					[s_cache_rows[i] drawAtPoint:CGPointMake(2, 2) withAttributes:(pass == 0 ? litAttr : dimAttr)];
					UIGraphicsPopContext();
					CGContextRelease(rc);
				}
			}
			s_lit_bm[i] = lbm; s_unlit_bm[i] = ubm;
			s_bm_w[i] = bw; s_bm_h[i] = bh;
		}
		CGColorSpaceRelease(rgb);
	}

	uint8_t *dstBase = (uint8_t *)CGBitmapContextGetData(ctx);
	size_t dstW = CGBitmapContextGetWidth(ctx);
	size_t dstH = CGBitmapContextGetHeight(ctx);
	size_t dstBPR = CGBitmapContextGetBytesPerRow(ctx);
	progress = hk_clampd(progress, 0.0, 1.0);
	CGFloat targetDist = (CGFloat)progress * s_cache_totalW;
	int edgePx = MAX(10, (int)lround(fontSize * 0.24));

	CGFloat accW = 0.0;
	for (NSUInteger i = 0; i < s_cache_n; i++) {
		CGFloat rw = s_cache_widths[i];
		CGFloat ry = y + i * lineH;
		CGFloat rowProg = (targetDist - accW) / rw;
		accW += rw;
		if (dstBase && dstW == SEEN_W && dstH == SEEN_H && s_lit_bm[i] && s_unlit_bm[i]) {
			int dx = (int)lround(x) - 2;
			int dy = (int)lround(ry) - 2;
			int bw = s_bm_w[i], bh = s_bm_h[i];
			int sweepX = (rowProg >= 1.0) ? (bw + edgePx + 4) : ((rowProg <= 0.0) ? (-edgePx - 4) : (2 + (int)lround(rw * rowProg)));
			int sy0 = MAX(0, -dy);
			int sy1 = MIN(bh, (int)dstH - dy);
			int sx0 = MAX(0, -dx);
			int sx1 = MIN(bw, (int)dstW - dx);
			if (sx1 > sx0 && sy1 > sy0) {
				for (int sy = sy0; sy < sy1; sy++) {
					uint8_t *drow = dstBase + (size_t)(dy + sy) * dstBPR + (size_t)(dx + sx0) * 4;
					const uint8_t *lrow = s_lit_bm[i] + ((size_t)sy * bw + sx0) * 4;
					const uint8_t *urow = s_unlit_bm[i] + ((size_t)sy * bw + sx0) * 4;
					hk_blend_bgra_sweep_row(drow, lrow, urow, sx1 - sx0, sweepX - sx0, edgePx);
				}
			}
		} else {
			NSDictionary *fb = @{ NSFontAttributeName: s_cache_font,
			    NSForegroundColorAttributeName: (rowProg >= 0.5 ? litColor : unlitColor) };
			[s_cache_rows[i] drawAtPoint:CGPointMake(x, ry) withAttributes:fb];
		}
	}
	return s_cache_n * lineH;
}

static CGFloat
pick_giant_lyric_font(NSString *text, CGFloat maxW, CGFloat availH, CGFloat preferred, CGFloat minSz, NSUInteger maxRowsCap)
{
	static NSString *s_t;
	static CGFloat s_mw, s_ah, s_pref, s_min, s_res;
	static NSUInteger s_cap;
	if (s_t && [text isEqualToString:s_t] && fabs(maxW - s_mw) < 0.5 && fabs(availH - s_ah) < 1.0 &&
	    fabs(preferred - s_pref) < 0.5 && fabs(minSz - s_min) < 0.5 && maxRowsCap == s_cap) {
		return s_res;
	}
	CGFloat sz = preferred;
	while (sz > minSz) {
		UIFont *f = [UIFont systemFontOfSize:sz weight:UIFontWeightBold];
		NSArray<NSString *> *rows = wrap_lyric_rows(text, f, maxW, maxRowsCap + 1);
		CGFloat lh = sz * 1.20;
		if (rows.count <= maxRowsCap && (CGFloat)rows.count * lh <= availH) {
			break;
		}
		sz -= 4.0;
	}
	s_t = [text copy]; s_mw = maxW; s_ah = availH; s_pref = preferred; s_min = minSz; s_cap = maxRowsCap; s_res = MAX(minSz, sz);
	return s_res;
}

/* Word-level pre-rendered karaoke engine (MelismaKit-inspired clean-room):
 *   - Splits each line into words (real YRC timings or synthesized per-token timings).
 *   - Pre-renders lit / unlit / soft-glow BGRA bitmaps ONCE per phrase (zero per-frame glyph rasterization!).
 *   - Each frame (60-120 Hz) applies per-word feathered sweep + elastic floatY + scale + long-syllable glow. */
typedef struct {
	float x, y, w, h;
	double start, dur;
	bool is_last;
	int bw, bh;
	uint8_t *lit_bm;
	uint8_t *unlit_bm;
	uint8_t *glow_bm;
} hk_word_bm_t;

static void
hk_word_bm_free(hk_word_bm_t *arr, int n)
{
	if (!arr) { return; }
	for (int i = 0; i < n; i++) {
		free(arr[i].lit_bm); free(arr[i].unlit_bm); free(arr[i].glow_bm);
	}
	free(arr);
}

static void
hk_blit_bgra_scaled_alpha(uint8_t *dstBase, int dstW, int dstH, size_t dstBPR,
    const uint8_t *src, int sw, int sh, float dx, float dy, float scale, float alpha)
{
	if (!dstBase || !src || sw <= 0 || sh <= 0 || alpha <= 0.01f) { return; }
	float cx = (float)sw * 0.5f, cy = (float)sh * 0.5f;
	float inv_s = (scale > 0.25f) ? (1.0f / scale) : 1.0f;
	int x0 = MAX(0, (int)floorf(dx + cx - cx * scale - 1.0f));
	int x1 = MIN(dstW, (int)ceilf(dx + cx + cx * scale + 1.0f));
	int y0 = MAX(0, (int)floorf(dy + cy - cy * scale - 1.0f));
	int y1 = MIN(dstH, (int)ceilf(dy + cy + cy * scale + 1.0f));
	uint32_t aq = (uint32_t)(hk_clampd(alpha, 0.0, 1.0) * 256.0);
	for (int py = y0; py < y1; py++) {
		int sy = (int)lroundf(((float)py - (dy + cy)) * inv_s + cy);
		if (sy < 0 || sy >= sh) { continue; }
		const uint8_t *srow = src + (size_t)sy * sw * 4;
		uint8_t *drow = dstBase + (size_t)py * dstBPR;
		for (int px = x0; px < x1; px++) {
			int sx = (int)lroundf(((float)px - (dx + cx)) * inv_s + cx);
			if (sx < 0 || sx >= sw) { continue; }
			const uint8_t *sp = srow + (size_t)sx * 4;
			uint32_t sa = ((uint32_t)sp[3] * aq) >> 8;
			if (sa == 0u) { continue; }
			uint8_t *dp = drow + (size_t)px * 4;
			uint32_t sb = ((uint32_t)sp[0] * aq) >> 8;
			uint32_t sg = ((uint32_t)sp[1] * aq) >> 8;
			uint32_t sr = ((uint32_t)sp[2] * aq) >> 8;
			uint32_t inv_a = 255u - sa;
			uint32_t ob = sb + (((uint32_t)dp[0] * inv_a) >> 8);
			uint32_t og = sg + (((uint32_t)dp[1] * inv_a) >> 8);
			uint32_t or_ = sr + (((uint32_t)dp[2] * inv_a) >> 8);
			uint32_t oa = sa + (((uint32_t)dp[3] * inv_a) >> 8);
			dp[0] = (uint8_t)(ob > 255u ? 255u : ob);
			dp[1] = (uint8_t)(og > 255u ? 255u : og);
			dp[2] = (uint8_t)(or_ > 255u ? 255u : or_);
			dp[3] = (uint8_t)(oa > 255u ? 255u : oa);
		}
	}
}

static void
hk_blit_word_sweep_transformed(uint8_t *dstBase, int dstW, int dstH, size_t dstBPR,
    const uint8_t *lit, const uint8_t *unlit, int sw, int sh,
    float dx, float dy, float scale, float sweep_frac, int edge_px)
{
	if (!dstBase || !lit || !unlit || sw <= 0 || sh <= 0) { return; }
	/* Fast exact path when scale == 1.0 (unlit / settled words) */
	if (fabsf(scale - 1.0f) < 0.008f) {
		int idx = (int)lroundf(dx), idy = (int)lroundf(dy);
		int sweepX = (sweep_frac >= 1.0f) ? (sw + edge_px + 4) : ((sweep_frac <= 0.0f) ? (-edge_px - 4) : (int)lroundf((float)sw * sweep_frac));
		int sy0 = MAX(0, -idy), sy1 = MIN(sh, dstH - idy);
		int sx0 = MAX(0, -idx), sx1 = MIN(sw, dstW - idx);
		if (sx1 <= sx0 || sy1 <= sy0) { return; }
		for (int sy = sy0; sy < sy1; sy++) {
			uint8_t *drow = dstBase + (size_t)(idy + sy) * dstBPR + (size_t)(idx + sx0) * 4;
			const uint8_t *lrow = lit + ((size_t)sy * sw + sx0) * 4;
			const uint8_t *urow = unlit + ((size_t)sy * sw + sx0) * 4;
			hk_blend_bgra_sweep_row(drow, lrow, urow, sx1 - sx0, sweepX - sx0, edge_px);
		}
		return;
	}
	/* Scaled + lifted active syllable (256-fixed bilinear sampling for smooth motion without shimmer) */
	float cx = (float)sw * 0.5f, cy = (float)sh * 0.5f;
	float inv_s = 1.0f / scale;
	int x0 = MAX(0, (int)floorf(dx + cx - cx * scale - 1.0f));
	int x1 = MIN(dstW, (int)ceilf(dx + cx + cx * scale + 1.0f));
	int y0 = MAX(0, (int)floorf(dy + cy - cy * scale - 1.0f));
	int y1 = MIN(dstH, (int)ceilf(dy + cy + cy * scale + 1.0f));
	float swx = (sweep_frac >= 1.0f) ? (float)(sw + edge_px + 4) : ((sweep_frac <= 0.0f) ? (float)(-edge_px - 4) : (float)sw * sweep_frac);
	int span = MAX(1, edge_px * 2);
	for (int py = y0; py < y1; py++) {
		float fsy = ((float)py - (dy + cy)) * inv_s + cy;
		if (fsy < 0.0f || fsy >= (float)(sh - 1)) { continue; }
		int sy0 = (int)fsy;
		int sy1 = sy0 + 1;
		uint32_t ty = (uint32_t)((fsy - (float)sy0) * 256.0f);
		uint32_t ity = 256u - ty;
		const uint8_t *lrow0 = lit + (size_t)sy0 * sw * 4;
		const uint8_t *lrow1 = lit + (size_t)sy1 * sw * 4;
		const uint8_t *urow0 = unlit + (size_t)sy0 * sw * 4;
		const uint8_t *urow1 = unlit + (size_t)sy1 * sw * 4;
		uint8_t *drow = dstBase + (size_t)py * dstBPR;
		for (int px = x0; px < x1; px++) {
			float fsx = ((float)px - (dx + cx)) * inv_s + cx;
			if (fsx < 0.0f || fsx >= (float)(sw - 1)) { continue; }
			int sx0 = (int)fsx;
			int sx1 = sx0 + 1;
			uint32_t tx = (uint32_t)((fsx - (float)sx0) * 256.0f);
			uint32_t itx = 256u - tx;
			uint32_t w00 = itx * ity, w10 = tx * ity, w01 = itx * ty, w11 = tx * ty;
			uint32_t w;
			if (fsx <= swx - edge_px) { w = 256u; }
			else if (fsx >= swx + edge_px) { w = 0u; }
			else {
				int u = (int)(((swx + edge_px - fsx) * 256.0f) / (float)span);
				uint32_t t = (uint32_t)(u < 0 ? 0 : (u > 256 ? 256 : u));
				w = (t * t * (768u - 2u * t)) >> 16;
			}
			uint32_t iw = 256u - w;
			const uint8_t *pl00 = lrow0 + (size_t)sx0 * 4, *pl10 = lrow0 + (size_t)sx1 * 4;
			const uint8_t *pl01 = lrow1 + (size_t)sx0 * 4, *pl11 = lrow1 + (size_t)sx1 * 4;
			const uint8_t *pu00 = urow0 + (size_t)sx0 * 4, *pu10 = urow0 + (size_t)sx1 * 4;
			const uint8_t *pu01 = urow1 + (size_t)sx0 * 4, *pu11 = urow1 + (size_t)sx1 * 4;
			uint32_t la = (pl00[3] * w00 + pl10[3] * w10 + pl01[3] * w01 + pl11[3] * w11) >> 16;
			uint32_t ua = (pu00[3] * w00 + pu10[3] * w10 + pu01[3] * w01 + pu11[3] * w11) >> 16;
			uint32_t sa = (la * w + ua * iw) >> 8;
			if (sa == 0u) { continue; }
			uint32_t lb = (pl00[0] * w00 + pl10[0] * w10 + pl01[0] * w01 + pl11[0] * w11) >> 16;
			uint32_t lg = (pl00[1] * w00 + pl10[1] * w10 + pl01[1] * w01 + pl11[1] * w11) >> 16;
			uint32_t lr = (pl00[2] * w00 + pl10[2] * w10 + pl01[2] * w01 + pl11[2] * w11) >> 16;
			uint32_t ub = (pu00[0] * w00 + pu10[0] * w10 + pu01[0] * w01 + pu11[0] * w11) >> 16;
			uint32_t ug = (pu00[1] * w00 + pu10[1] * w10 + pu01[1] * w01 + pu11[1] * w11) >> 16;
			uint32_t ur = (pu00[2] * w00 + pu10[2] * w10 + pu01[2] * w01 + pu11[2] * w11) >> 16;
			uint32_t sb = (lb * w + ub * iw) >> 8;
			uint32_t sg = (lg * w + ug * iw) >> 8;
			uint32_t sr = (lr * w + ur * iw) >> 8;
			uint8_t *dp = drow + (size_t)px * 4;
			uint32_t inv_a = 255u - sa;
			uint32_t ob = sb + (((uint32_t)dp[0] * inv_a) >> 8);
			uint32_t og = sg + (((uint32_t)dp[1] * inv_a) >> 8);
			uint32_t or_ = sr + (((uint32_t)dp[2] * inv_a) >> 8);
			uint32_t oa = sa + (((uint32_t)dp[3] * inv_a) >> 8);
			dp[0] = (uint8_t)(ob > 255u ? 255u : ob);
			dp[1] = (uint8_t)(og > 255u ? 255u : og);
			dp[2] = (uint8_t)(or_ > 255u ? 255u : or_);
			dp[3] = (uint8_t)(oa > 255u ? 255u : oa);
		}
	}
}

static NSArray<HKLyricWord *> *
build_effective_words(HKLyricLine *line)
{
	if (line.words.count > 0) { return line.words; }
	NSString *txt = line.text ?: @"";
	if (txt.length == 0) { return @[]; }
	NSMutableArray<HKLyricWord *> *toks = [NSMutableArray array];
	NSMutableString *buf = [NSMutableString string];
	for (NSUInteger i = 0; i < txt.length; ) {
		NSRange r = [txt rangeOfComposedCharacterSequenceAtIndex:i];
		NSString *ch = [txt substringWithRange:r];
		unichar c0 = [ch characterAtIndex:0];
		bool is_ascii_word = (c0 < 128 && c0 != ' ' && c0 != '\n' && c0 != '\t');
		if (is_ascii_word) {
			[buf appendString:ch];
		} else {
			if (buf.length > 0) {
				HKLyricWord *w = [HKLyricWord new]; w.text = [buf copy]; [toks addObject:w];
				[buf setString:@""];
			}
			if ([ch isEqualToString:@" "]) {
				if (toks.count > 0) { toks.lastObject.text = [toks.lastObject.text stringByAppendingString:@" "]; }
			} else if (![ch isEqualToString:@"\n"]) {
				HKLyricWord *w = [HKLyricWord new]; w.text = ch; [toks addObject:w];
			}
		}
		i = r.location + r.length;
	}
	if (buf.length > 0) { HKLyricWord *w = [HKLyricWord new]; w.text = [buf copy]; [toks addObject:w]; }
	if (toks.count == 0) { return @[]; }
	double span = MAX(1.0, MIN(6.0, (line.endTime > line.time ? (line.endTime - line.time) : 3.2) * 0.85));
	double totalChars = 0;
	for (HKLyricWord *w in toks) { totalChars += MAX(1.0, (double)w.text.length); }
	double tcur = line.time;
	for (HKLyricWord *w in toks) {
		double frac = MAX(1.0, (double)w.text.length) / MAX(1.0, totalChars);
		w.start = tcur;
		w.duration = MAX(0.16, span * frac);
		tcur += w.duration;
	}
	return toks;
}

static CGFloat
draw_karaoke_wrapped(CGContextRef ctx, HKLyricLine *line, double elapsed, CGFloat x, CGFloat y, CGFloat maxW, CGFloat fontSize, NSUInteger maxRowsCap, UIColor *baseLit, bool dk, bool glow)
{
	if (line == nil || line.text.length == 0) { return 0; }
	(void)glow;
	UIColor *unlit = dk ? [UIColor colorWithWhite:1 alpha:0.36] : [UIColor colorWithWhite:0.08 alpha:0.30];

	static NSString *s_key;
	static CGFloat s_mw, s_sz, s_totalH;
	static NSUInteger s_cap;
	static uint32_t s_lit_k, s_dim_k;
	static hk_word_bm_t *s_wbm;
	static int s_wcount;
	static double s_line_end;

	CGFloat r0 = 1, g0 = 1, b0 = 1, a0 = 1, r1 = 1, g1 = 1, b1 = 1, a1 = 0.36;
	[baseLit getRed:&r0 green:&g0 blue:&b0 alpha:&a0];
	[unlit getRed:&r1 green:&g1 blue:&b1 alpha:&a1];
	uint32_t lk = ((uint32_t)lround(r0 * 255) << 24) | ((uint32_t)lround(g0 * 255) << 16) | ((uint32_t)lround(b0 * 255) << 8) | (uint32_t)lround(a0 * 255);
	uint32_t uk = ((uint32_t)lround(r1 * 255) << 24) | ((uint32_t)lround(g1 * 255) << 16) | ((uint32_t)lround(b1 * 255) << 8) | (uint32_t)lround(a1 * 255);
	NSString *lineKey = [NSString stringWithFormat:@"%.2f|%lu|%@", line.time, (unsigned long)line.words.count, line.text];
	bool need_rebuild = (!s_wbm || ![lineKey isEqualToString:s_key] || fabs(maxW - s_mw) > 0.5 ||
	    fabs(fontSize - s_sz) > 0.5 || maxRowsCap != s_cap || lk != s_lit_k || uk != s_dim_k);

	if (need_rebuild) {
		hk_word_bm_free(s_wbm, s_wcount); s_wbm = NULL; s_wcount = 0;
		s_key = [lineKey copy]; s_mw = maxW; s_sz = fontSize; s_cap = maxRowsCap;
		s_lit_k = lk; s_dim_k = uk;
		s_line_end = line.endTime > line.time ? line.endTime : (line.time + 3.2);

		UIFont *font = [UIFont systemFontOfSize:fontSize weight:UIFontWeightBold];
		NSArray<HKLyricWord *> *words = build_effective_words(line);
		NSDictionary *mAttr = @{ NSFontAttributeName: font };
		NSDictionary *litAttr = @{ NSFontAttributeName: font, NSForegroundColorAttributeName: baseLit };
		NSDictionary *dimAttr = @{ NSFontAttributeName: font, NSForegroundColorAttributeName: unlit };
		NSDictionary *glowAttr = @{ NSFontAttributeName: font, NSForegroundColorAttributeName: [baseLit colorWithAlphaComponent:0.95] };
		CGFloat lineH = fontSize * 1.24;

		/* Wrap words into rows (respecting maxW & maxRowsCap) */
		NSMutableArray<NSMutableArray<HKLyricWord *> *> *rows = [NSMutableArray array];
		[rows addObject:[NSMutableArray array]];
		CGFloat curW = 0.0;
		for (HKLyricWord *w in words) {
			if (w.text.length == 0) { continue; }
			CGFloat ww = [w.text sizeWithAttributes:mAttr].width;
			if (rows.lastObject.count > 0 && curW + ww > maxW) {
				if (rows.count >= maxRowsCap) { break; }
				[rows addObject:[NSMutableArray array]];
				curW = 0.0;
			}
			[rows.lastObject addObject:w];
			curW += ww;
		}
		int totalWords = 0;
		for (NSArray *r in rows) { totalWords += (int)r.count; }
		if (totalWords > 0) {
			s_wbm = calloc((size_t)totalWords, sizeof(hk_word_bm_t));
			CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
			int wi = 0;
			for (NSUInteger ri = 0; ri < rows.count; ri++) {
				CGFloat rx = 0.0, ry = (CGFloat)ri * lineH;
				for (HKLyricWord *w in rows[ri]) {
					CGSize wsz = [w.text sizeWithAttributes:mAttr];
					int pad = 10;
					int bw = MAX(4, MIN(SEEN_W, (int)ceil(wsz.width) + pad * 2));
					int bh = MAX(4, MIN(220, (int)ceil(lineH) + pad * 2));
					uint8_t *lbm = calloc((size_t)bw * bh, 4);
					uint8_t *ubm = calloc((size_t)bw * bh, 4);
					uint8_t *gbm = NULL;
					double wdur = MAX(0.08, w.duration);
					bool want_glow = (dk && (wdur >= 0.48 || wi == totalWords - 1));
					if (lbm && ubm) {
						for (int pass = 0; pass < 2; pass++) {
							uint8_t *buf = (pass == 0) ? lbm : ubm;
							CGContextRef rc = CGBitmapContextCreate(buf, bw, bh, 8, bw * 4, rgb,
							    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
							if (rc) {
								CGContextTranslateCTM(rc, 0, bh); CGContextScaleCTM(rc, 1, -1);
								UIGraphicsPushContext(rc);
								[w.text drawAtPoint:CGPointMake(pad, pad) withAttributes:(pass == 0 ? litAttr : dimAttr)];
								UIGraphicsPopContext();
								CGContextRelease(rc);
							}
						}
						if (want_glow) {
							gbm = calloc((size_t)bw * bh, 4);
							if (gbm) {
								CGContextRef gc = CGBitmapContextCreate(gbm, bw, bh, 8, bw * 4, rgb,
								    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
								if (gc) {
									CGContextTranslateCTM(gc, 0, bh); CGContextScaleCTM(gc, 1, -1);
									CGContextSetShadowWithColor(gc, CGSizeZero, (CGFloat)(fontSize * 0.20), baseLit.CGColor);
									UIGraphicsPushContext(gc);
									[w.text drawAtPoint:CGPointMake(pad, pad) withAttributes:glowAttr];
									UIGraphicsPopContext();
									CGContextRelease(gc);
								}
							}
						}
					}
					hk_word_bm_t *e = &s_wbm[wi];
					e->x = (float)(rx - pad);
					e->y = (float)(ry - pad);
					e->w = (float)wsz.width;
					e->h = (float)lineH;
					e->start = w.start;
					e->dur = wdur;
					e->is_last = (wi == totalWords - 1);
					e->bw = bw; e->bh = bh;
					e->lit_bm = lbm; e->unlit_bm = ubm; e->glow_bm = gbm;
					rx += wsz.width;
					wi++;
				}
			}
			s_wcount = wi;
			s_totalH = (CGFloat)rows.count * lineH;
			CGColorSpaceRelease(rgb);
		} else {
			s_totalH = lineH;
		}
	}

	uint8_t *dstBase = (uint8_t *)CGBitmapContextGetData(ctx);
	size_t dstW = CGBitmapContextGetWidth(ctx);
	size_t dstH = CGBitmapContextGetHeight(ctx);
	size_t dstBPR = CGBitmapContextGetBytesPerRow(ctx);
	int edgePx = MAX(8, (int)lround(fontSize * 0.22));
	if (dstBase && dstW == SEEN_W && dstH == SEEN_H && s_wbm && s_wcount > 0) {
		for (int i = 0; i < s_wcount; i++) {
			hk_word_bm_t *e = &s_wbm[i];
			if (!e->lit_bm || !e->unlit_bm) { continue; }
			float swp = (elapsed <= e->start) ? 0.0f : ((elapsed >= e->start + e->dur) ? 1.0f : (float)((elapsed - e->start) / e->dur));
			hk_emphasis_t em = hk_emphasis_sample(elapsed, e->start, e->dur, s_line_end, fontSize, e->is_last);
			float dx = (float)x + e->x;
			float dy = (float)y + e->y + (float)em.float_y_px;
			float sc = (float)em.scale;
			if (e->glow_bm && em.glow_opacity > 0.03) {
				hk_blit_bgra_scaled_alpha(dstBase, (int)dstW, (int)dstH, dstBPR,
				    e->glow_bm, e->bw, e->bh, dx, dy, sc, (float)(em.glow_opacity * 0.72));
			}
			hk_blit_word_sweep_transformed(dstBase, (int)dstW, (int)dstH, dstBPR,
			    e->lit_bm, e->unlit_bm, e->bw, e->bh, dx, dy, sc, swp, edgePx);
		}
		return s_totalH;
	}
	return draw_text_swept_multiline(ctx, line.text, x, y, maxW, fontSize, UIFontWeightBold, maxRowsCap, baseLit, unlit, 0.5, false);
}

static CGFloat
measure_lyric_h(NSString *text, CGFloat maxW, CGFloat fontSize, UIFontWeight weight, NSUInteger maxRowsCap)
{
	if (text.length == 0) { return 0; }
	/* 8-slot cache eliminates repeated wrap_lyric_rows/UIKit measurement on every karaoke frame */
	static struct {
		__strong NSString *text;
		CGFloat maxW, fontSize, result;
		UIFontWeight weight;
		NSUInteger maxRowsCap;
	} s_mh[8];
	static unsigned s_mh_next;
	for (unsigned i = 0; i < 8; i++) {
		if (s_mh[i].text && fabs(s_mh[i].maxW - maxW) < 0.5 && fabs(s_mh[i].fontSize - fontSize) < 0.5 &&
		    s_mh[i].weight == weight && s_mh[i].maxRowsCap == maxRowsCap && [s_mh[i].text isEqualToString:text]) {
			return s_mh[i].result;
		}
	}
	UIFont *f = [UIFont systemFontOfSize:fontSize weight:weight];
	NSArray<NSString *> *rows = wrap_lyric_rows(text, f, maxW, maxRowsCap);
	CGFloat res = rows.count > 0 ? ((CGFloat)rows.count * fontSize * 1.20) : 0;
	unsigned slot = (s_mh_next++) & 7u;
	s_mh[slot].text = [text copy];
	s_mh[slot].maxW = maxW;
	s_mh[slot].fontSize = fontSize;
	s_mh[slot].weight = weight;
	s_mh[slot].maxRowsCap = maxRowsCap;
	s_mh[slot].result = res;
	return res;
}

/* Cached vertical-fade renderer: eliminates per-frame TransparencyLayer + wrap_lyric_rows (was draw=4.73 ms!). */
static CGFloat
draw_lyric_vertical_fade(CGContextRef ctx, NSString *text, CGFloat x, CGFloat y, CGFloat maxW, CGFloat fontSize,
    UIFontWeight weight, UIColor *baseColor, NSUInteger maxRowsCap, CGFloat topAlpha, CGFloat botAlpha)
{
	if (text.length == 0 || topAlpha <= 0.01) { return 0; }
	static NSString *s_text;
	static CGFloat s_mw, s_sz, s_topA, s_botA, s_totalH;
	static UIFontWeight s_wt;
	static NSUInteger s_cap;
	static uint32_t s_col;
	static uint8_t *s_bm;
	static int s_bw, s_bh;

	CGFloat r = 1, g = 1, b = 1, a = 1;
	[baseColor getRed:&r green:&g blue:&b alpha:&a];
	uint32_t colKey = ((uint32_t)lround(r * 255) << 16) | ((uint32_t)lround(g * 255) << 8) | (uint32_t)lround(b * 255);
	bool need = (!s_bm || ![text isEqualToString:s_text] || fabs(maxW - s_mw) > 0.5 || fabs(fontSize - s_sz) > 0.5 ||
	    weight != s_wt || maxRowsCap != s_cap || colKey != s_col || fabs(topAlpha - s_topA) > 0.03 || fabs(botAlpha - s_botA) > 0.03);
	if (need) {
		free(s_bm); s_bm = NULL; s_bw = s_bh = 0;
		s_text = [text copy]; s_mw = maxW; s_sz = fontSize; s_wt = weight; s_cap = maxRowsCap;
		s_col = colKey; s_topA = topAlpha; s_botA = botAlpha;
		UIFont *f = [UIFont systemFontOfSize:fontSize weight:weight];
		NSArray<NSString *> *rows = wrap_lyric_rows(text, f, maxW, maxRowsCap);
		if (rows.count == 0) { s_totalH = 0; return 0; }
		CGFloat lineH = fontSize * 1.20;
		s_totalH = (CGFloat)rows.count * lineH;
		int bw = MAX(4, MIN(SEEN_W, (int)ceil(maxW) + 8));
		int bh = MAX(4, MIN(240, (int)ceil(s_totalH) + 8));
		uint8_t *bm = calloc((size_t)bw * bh, 4);
		if (bm) {
			CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
			CGContextRef rc = CGBitmapContextCreate(bm, bw, bh, 8, bw * 4, rgb,
			    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
			if (rc) {
				CGContextTranslateCTM(rc, 0, bh); CGContextScaleCTM(rc, 1, -1);
				NSDictionary *attr = @{ NSFontAttributeName: f, NSForegroundColorAttributeName: [baseColor colorWithAlphaComponent:1.0] };
				UIGraphicsPushContext(rc);
				for (NSUInteger i = 0; i < rows.count; i++) {
					[rows[i] drawAtPoint:CGPointMake(2, 2 + i * lineH) withAttributes:attr];
				}
				UIGraphicsPopContext();
				/* Apply vertical fade directly in CPU byte pass (zero TransparencyLayer overhead!) */
				for (int py = 0; py < bh; py++) {
					CGFloat u = hk_clampd((CGFloat)py / MAX(1.0, (CGFloat)bh - 1.0), 0.0, 1.0);
					CGFloat fa = (u < 0.52) ? (topAlpha + (topAlpha * 0.56 + botAlpha * 0.44 - topAlpha) * (u / 0.52))
					                        : ((topAlpha * 0.56 + botAlpha * 0.44) + (botAlpha - (topAlpha * 0.56 + botAlpha * 0.44)) * ((u - 0.52) / 0.48));
					uint32_t aq = (uint32_t)(hk_clampd(fa, 0.0, 1.0) * 256.0);
					uint8_t *row = bm + (size_t)py * bw * 4;
					for (int px = 0; px < bw; px++) {
						uint8_t *p = row + px * 4;
						if (p[3] == 0) { continue; }
						p[0] = (uint8_t)((p[0] * aq) >> 8);
						p[1] = (uint8_t)((p[1] * aq) >> 8);
						p[2] = (uint8_t)((p[2] * aq) >> 8);
						p[3] = (uint8_t)((p[3] * aq) >> 8);
					}
				}
				CGContextRelease(rc);
			}
			CGColorSpaceRelease(rgb);
			s_bm = bm; s_bw = bw; s_bh = bh;
		}
	}
	uint8_t *dstBase = (uint8_t *)CGBitmapContextGetData(ctx);
	size_t dstW = CGBitmapContextGetWidth(ctx);
	size_t dstH = CGBitmapContextGetHeight(ctx);
	size_t dstBPR = CGBitmapContextGetBytesPerRow(ctx);
	if (dstBase && dstW == SEEN_W && dstH == SEEN_H && s_bm) {
		hk_blit_bgra_scaled_alpha(dstBase, (int)dstW, (int)dstH, dstBPR, s_bm, s_bw, s_bh, (float)x - 2.0f, (float)y - 2.0f, 1.0f, 1.0f);
	}
	return s_totalH;
}

static CGFloat
draw_lyric_line_clean(NSString *text, CGFloat x, CGFloat y, CGFloat maxW, CGFloat fontSize, UIFontWeight weight, UIColor *color, NSInteger maxLines)
{
	if (text.length == 0) { return 0; }
	UIFont *f = [UIFont systemFontOfSize:fontSize weight:weight];
	NSMutableParagraphStyle *ps = [NSMutableParagraphStyle new];
	ps.lineBreakMode = NSLineBreakByWordWrapping;
	ps.lineSpacing = 4;
	NSDictionary *attr = @{ NSFontAttributeName: f, NSForegroundColorAttributeName: color, NSParagraphStyleAttributeName: ps };
	CGFloat maxH = fontSize * 1.28 * maxLines;
	CGRect bound = [text boundingRectWithSize:CGSizeMake(maxW, maxH) options:(NSStringDrawingUsesLineFragmentOrigin | NSStringDrawingTruncatesLastVisibleLine) attributes:attr context:nil];
	[text drawWithRect:CGRectMake(x, y, maxW, ceil(bound.size.height) + 4) options:(NSStringDrawingUsesLineFragmentOrigin | NSStringDrawingTruncatesLastVisibleLine) attributes:attr context:nil];
	return ceil(bound.size.height) + 6;
}

/* ---- system timer (MobileTimer) + full Pomodoro sync ---- */

static int timer_state; static double timer_remaining, timer_duration;
static NSDate *timer_fire; static id timer_manager, timer_obj;
static bool pomo_synced_to_clock;

static id timer_pick(id answer) {
	if (![answer isKindOfClass:[NSArray class]]) { return answer; }
	id best = nil; double best_left = 0; unsigned long long best_state = 0;
	for (id t in (NSArray *)answer) {
		if (![t respondsToSelector:@selector(state)] || ![t respondsToSelector:@selector(remainingTime)]) { continue; }
		unsigned long long state = ((unsigned long long (*)(id, SEL))objc_msgSend)(t, @selector(state));
		double left = ((double (*)(id, SEL))objc_msgSend)(t, @selector(remainingTime));
		if (!best || (state == 3 && best_state != 3) || (state == 2 && best_state < 2) || (state == best_state && left < best_left)) {
			best = t; best_left = left; best_state = state;
		}
	}
	return best;
}

static void
timer_ask(void)
{
	static id manager; static bool looked, busy; static dispatch_queue_t queue; static NSDate *asked_at;
	if (!looked) {
		looked = true; dlopen("/System/Library/PrivateFrameworks/MobileTimer.framework/MobileTimer", RTLD_NOW);
		manager = [NSClassFromString(@"MTTimerManager") new]; timer_manager = manager;
		queue = dispatch_queue_create("rear timer", DISPATCH_QUEUE_SERIAL);
	}
	if (!manager) { return; }
	if (busy) { if ([[NSDate date] timeIntervalSinceDate:asked_at] > 15) { busy = false; } return; }
	busy = true; asked_at = [NSDate date];
	id future = [manager respondsToSelector:@selector(timers)] ? [manager performSelector:@selector(timers)] :
	    [manager respondsToSelector:@selector(currentTimer)] ? [manager performSelector:@selector(currentTimer)] : nil;
	void (^done)(id, NSError *) = ^(id answer, NSError *error) {
		(void)error; id t = timer_pick(answer);
		int state = t && [t respondsToSelector:@selector(state)] ? (int)((unsigned long long (*)(id, SEL))objc_msgSend)(t, @selector(state)) : 0;
		double remaining = state ? ((double (*)(id, SEL))objc_msgSend)(t, @selector(remainingTime)) : 0;
		double duration = state ? ((double (*)(id, SEL))objc_msgSend)(t, @selector(duration)) : 0;
		NSDate *fire = state && [t respondsToSelector:@selector(fireDate)] ? [t performSelector:@selector(fireDate)] : nil;
		dispatch_async(dispatch_get_main_queue(), ^{
			timer_state = state; timer_remaining = remaining; timer_duration = duration;
			timer_fire = [fire isKindOfClass:[NSDate class]] ? fire : nil; timer_obj = state ? t : nil; busy = false;
		});
	};
	if ([future respondsToSelector:@selector(addCompletionBlock:)]) { ((void (*)(id, SEL, id))objc_msgSend)(future, @selector(addCompletionBlock:), done); }
	else { dispatch_async(queue, ^{ @autoreleasepool { done([manager respondsToSelector:@selector(getCurrentTimerSync)] ? [manager performSelector:@selector(getCurrentTimerSync)] : nil, nil); } }); }
}

static bool
clock_sync_start_timer(double seconds, NSString *title)
{
	Class mCls = NSClassFromString(@"MTMutableTimer");
	SEL initSel = NSSelectorFromString(@"initWithState:duration:"), initSel3 = NSSelectorFromString(@"initWithState:duration:currentTime:");
	SEL addSel = NSSelectorFromString(@"addTimer:"), titleSel = NSSelectorFromString(@"setTitle:");
	if (!timer_manager || !mCls || ![timer_manager respondsToSelector:addSel]) { return false; }
	@try {
		id t = [mCls instancesRespondToSelector:initSel] ? ((id (*)(id, SEL, unsigned long long, double))objc_msgSend)([mCls alloc], initSel, 3, seconds) :
		    [mCls instancesRespondToSelector:initSel3] ? ((id (*)(id, SEL, unsigned long long, double, double))objc_msgSend)([mCls alloc], initSel3, 3, seconds, seconds) : nil;
		if (!t) { return false; }
		if (title.length > 0 && [t respondsToSelector:titleSel]) { ((void (*)(id, SEL, id))objc_msgSend)(t, titleSel, title); }
		((id (*)(id, SEL, id))objc_msgSend)(timer_manager, addSel, t);
		timer_state = 3; timer_duration = seconds; timer_remaining = seconds; timer_fire = [NSDate dateWithTimeIntervalSinceNow:seconds]; timer_obj = t;
		pomo_synced_to_clock = true; return true;
	} @catch (NSException *ex) { say("pomo sync err: %s", ex.reason.UTF8String ?: "?"); return false; }
}

static bool
clock_sync_remove_timer(void)
{
	SEL remSel = NSSelectorFromString(@"removeTimer:"), by = NSSelectorFromString(@"timerByUpdatingWithState:"), update = NSSelectorFromString(@"updateTimer:");
	if (!timer_manager || !timer_obj) { return false; }
	@try {
		if ([timer_manager respondsToSelector:remSel]) { ((id (*)(id, SEL, id))objc_msgSend)(timer_manager, remSel, timer_obj); }
		else if ([timer_obj respondsToSelector:by] && [timer_manager respondsToSelector:update]) {
			id stopped = ((id (*)(id, SEL, unsigned long long))objc_msgSend)(timer_obj, by, 1);
			if (stopped) { ((id (*)(id, SEL, id))objc_msgSend)(timer_manager, update, stopped); }
		}
		timer_state = 0; timer_remaining = 0; timer_duration = 0; timer_fire = nil; timer_obj = nil; pomo_synced_to_clock = false;
		return true;
	} @catch (NSException *ex) { say("timer remove err: %s", ex.reason.UTF8String ?: "?"); return false; }
}

static double timer_left(void) { return (timer_state == 3 && timer_fire) ? MAX(0, [timer_fire timeIntervalSinceNow]) : MAX(0, timer_remaining); }

static int pomo_preset_s = 25 * 60;
static double pomo_remaining_s = 25 * 60;
static bool pomo_running, pomo_done;
static NSDate *pomo_end_at;
static double pomo_left_now(void) {
	if (pomo_running && pomo_end_at) { double l = [pomo_end_at timeIntervalSinceNow]; if (l <= 0) { pomo_running = false; pomo_done = true; pomo_remaining_s = 0; return 0; } return l; }
	return MAX(0, pomo_remaining_s);
}

/* ---- drawing primitives ---- */

static UIFont *fit_font(NSString *s, CGFloat size, UIFontWeight weight, CGFloat width) {
	for (;; size -= 2) { UIFont *f = [UIFont systemFontOfSize:size weight:weight]; if (size <= 12 || [s sizeWithAttributes:@{ NSFontAttributeName: f }].width <= width) { return f; } }
}
static void centred(NSString *s, UIFont *f, UIColor *c, CGFloat cx, CGFloat cy) {
	if (s.length == 0) { return; }
	NSDictionary *a = @{ NSFontAttributeName: f, NSForegroundColorAttributeName: c };
	CGSize sz = [s sizeWithAttributes:a];
	[s drawAtPoint:CGPointMake(cx - sz.width / 2, cy - sz.height / 2) withAttributes:a];
}
static void fill_card(CGRect r, CGFloat cr, UIColor *bg, UIColor *border) {
	UIBezierPath *p = [UIBezierPath bezierPathWithRoundedRect:r cornerRadius:cr];
	[bg setFill]; [p fill];
	if (border) { [border setStroke]; p.lineWidth = 1.5; [p stroke]; }
}
static void draw_fullbleed_ambient_bg(CGContextRef ctx, UIColor *base, UIColor *glow, CGFloat cx, CGFloat cy, CGFloat rad) {
	[base setFill]; [[UIBezierPath bezierPathWithRect:CGRectMake(0, 0, SEEN_W, SEEN_H)] fill];
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGFloat r = 0, g = 0, b = 0, a = 0, br = 0, bg = 0, bb = 0, ba = 0;
	[glow getRed:&r green:&g blue:&b alpha:&a]; [base getRed:&br green:&bg blue:&bb alpha:&ba];
	CGFloat comps[8] = { r, g, b, a, br, bg, bb, 0.0 }, locs[2] = { 0.0, 1.0 };
	CGGradientRef grad = CGGradientCreateWithColorComponents(rgb, comps, locs, 2);
	CGContextDrawRadialGradient(ctx, grad, CGPointMake(cx, cy), 0, CGPointMake(cx, cy), rad, kCGGradientDrawsAfterEndLocation);
	CGGradientRelease(grad); CGColorSpaceRelease(rgb);
}
static NSString *clock_text(NSDate *now) { static NSDateFormatter *f; if (!f) { f = [NSDateFormatter new]; f.dateFormat = @"HH:mm"; } return [f stringFromDate:now]; }
static NSString *date_text(NSDate *now) { static NSDateFormatter *df; if (!df) { df = [NSDateFormatter new]; bool zh = chinese(); df.locale = [NSLocale localeWithLocaleIdentifier:zh ? @"zh_Hans_CN" : @"en_US"]; df.dateFormat = zh ? @"M\u6708d\u65e5 EEEE" : @"EEEE, MMMM d"; } return [df stringFromDate:now]; }

static void draw_play_icon(CGFloat cx, CGFloat cy, CGFloat sz, UIColor *c) {
	UIBezierPath *p = [UIBezierPath bezierPath];
	[p moveToPoint:CGPointMake(cx - sz * 0.36, cy - sz * 0.5)];
	[p addLineToPoint:CGPointMake(cx + sz * 0.48, cy)];
	[p addLineToPoint:CGPointMake(cx - sz * 0.36, cy + sz * 0.5)];
	[p closePath]; [c setFill]; [p fill];
}
static void draw_pause_icon(CGFloat cx, CGFloat cy, CGFloat sz, UIColor *c) {
	CGFloat bw = sz * 0.28, bh = sz * 0.92, gap = sz * 0.24;
	[c setFill];
	[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(cx - gap / 2 - bw, cy - bh / 2, bw, bh) cornerRadius:4] fill];
	[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(cx + gap / 2, cy - bh / 2, bw, bh) cornerRadius:4] fill];
}
static void draw_skip_icon(CGFloat cx, CGFloat cy, CGFloat sz, bool next, UIColor *c) {
	CGFloat dir = next ? 1 : -1; [c setFill];
	UIBezierPath *p = [UIBezierPath bezierPath];
	[p moveToPoint:CGPointMake(cx - dir * sz * 0.42, cy - sz * 0.46)];
	[p addLineToPoint:CGPointMake(cx + dir * sz * 0.28, cy)];
	[p addLineToPoint:CGPointMake(cx - dir * sz * 0.42, cy + sz * 0.46)];
	[p closePath]; [p fill];
	CGFloat bx = next ? (cx + sz * 0.28) : (cx - sz * 0.48);
	[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(bx, cy - sz * 0.44, sz * 0.18, sz * 0.88) cornerRadius:3] fill];
}

__attribute__((unused)) static void
draw_unified_top_right(Telemetry t, NSString *screen, bool dk, bool aod)
{
	if (aod && ![screen isEqualToString:@"music"]) { return; }
	NSString *txt = [screen isEqualToString:@"clock"] ? (t.level >= 0 ? [NSString stringWithFormat:@"%d%%", t.level] : @"") : clock_text([NSDate date]);
	if (txt.length == 0) { return; }
	UIFont *f = [UIFont monospacedDigitSystemFontOfSize:20 weight:UIFontWeightSemibold];
	CGSize sz = [txt sizeWithAttributes:@{ NSFontAttributeName: f }];
	CGFloat dot = t.charging ? 12 : 0;
	CGFloat w = MAX(92, sz.width + dot + 30), h = 36;
	CGRect pill = CGRectMake(SAFE_RIGHT - w, SAFE_TOP, w, h);
	UIColor *bg = dk ? [UIColor colorWithWhite:1 alpha:(aod ? 0.10 : 0.16)] : [UIColor colorWithWhite:0 alpha:0.08];
	UIColor *fg = dk ? [UIColor colorWithWhite:1 alpha:(aod ? 0.65 : 0.90)] : [UIColor colorWithWhite:0.10 alpha:0.86];
	fill_card(pill, h / 2, bg, nil);
	CGFloat tx = CGRectGetMidX(pill) - (sz.width + dot) / 2;
	if (t.charging) {
		[th_accent_green() setFill];
		[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(tx, CGRectGetMidY(pill) - 3.5, 7, 7)] fill];
		tx += dot;
	}
	[txt drawAtPoint:CGPointMake(tx, CGRectGetMidY(pill) - sz.height / 2) withAttributes:@{ NSFontAttributeName: f, NSForegroundColorAttributeName: fg }];
}

static NSString *toast_text; static NSDate *toast_until;
static bool g_flash_active;
static void show_toast(NSString *text, double secs) {
	toast_text = text;
	toast_until = [NSDate dateWithTimeIntervalSinceNow:secs];
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((secs + 0.08) * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ if (refresh) { refresh(); } });
}
static void draw_toast(bool dk) {
	if (!toast_until || [toast_until timeIntervalSinceNow] <= 0 || toast_text.length == 0) { return; }
	UIColor *bg = dk ? [UIColor colorWithWhite:0.14 alpha:0.92] : [UIColor colorWithWhite:1 alpha:0.92];
	UIColor *fg = dk ? [UIColor whiteColor] : [UIColor colorWithWhite:0.08 alpha:1];
	CGFloat w = 260, h = 42;
	fill_card(CGRectMake(SAFE_LEFT, SAFE_TOP, w, h), h / 2, bg, [fg colorWithAlphaComponent:0.16]);
	centred(toast_text, fit_font(toast_text, 20, UIFontWeightSemibold, w - 26), fg, SAFE_LEFT + w / 2, SAFE_TOP + h / 2);
}

/* ---- Page 1: Minimalist Clock ONLY (face 1: adaptive light/dark, no edit mode!) ---- */

static void
draw_clock(CGContextRef ctx, Telemetry t, int shift, bool aod)
{
	UIColor *glow = t.charging ? [th_accent_green() colorWithAlphaComponent:(g_dark ? 0.22 : 0.14)] : [th_accent_blue() colorWithAlphaComponent:(g_dark ? 0.18 : 0.10)];
	draw_fullbleed_ambient_bg(ctx, aod ? [UIColor blackColor] : th_bg(), glow, aod ? USE_CX : 260, SEEN_H * 0.45, 760);

	NSDate *now = [NSDate date];
	CGFloat dx = aod ? (shift % 5 - 2) * 3 : 0, dy = aod ? (shift / 5 % 5 - 2) * 3 : 0;
	UIColor *fg = aod ? [UIColor colorWithWhite:0.86 alpha:1] : th_fg();
	UIColor *sub = aod ? [UIColor colorWithWhite:0.52 alpha:1] : th_sub();
	UIColor *batCol = (t.charging && t.power_mw >= 1000) ? (aod ? GREEN : th_accent_green()) : fg;
	NSString *tm = clock_text(now);
	NSString *date = date_text(now);
	NSString *batStr = (t.charging && t.power_mw >= 1000) ? [NSString stringWithFormat:@"%.1fW  ·  %@", t.power_mw / 1000.0, eta_string(t, true)] : @"";

	centred(tm, fit_font(tm, 212, UIFontWeightBold, SAFE_W - 8), fg, USE_CX + dx, 258 + dy);
	centred(date, fit_font(date, 38, UIFontWeightMedium, SAFE_W - 8), sub, USE_CX + dx, 412 + dy);
	if (batStr.length > 0) { centred(batStr, fit_font(batStr, 25, UIFontWeightSemibold, SAFE_W - 8), batCol, USE_CX + dx, 474 + dy); }
}

/* ---- Page 2: Music (1/3 less blur + smooth karaoke + multi-line legible AOD!) ---- */

static CGRect btn_prev(void) { return CGRectMake(MUSIC_LEFT,       452, 192, 104); }
static CGRect btn_play(void) { return CGRectMake(MUSIC_LEFT + 192, 452, 214, 104); }
static CGRect btn_next(void) { return CGRectMake(MUSIC_LEFT + 406, 452, 192, 104); }

static bool
draw_music(CGContextRef ctx, int shift, bool aod)
{
	UIImage *art = nil, *blur = nil;
	if (has_song()) { current_artwork_update(&art, &blur); }
	(void)art;
	bool drew_blur = blit_cached_music_bg(ctx, blur, aod);
	if (!drew_blur) {
		draw_fullbleed_ambient_bg(ctx, aod ? [UIColor blackColor] : th_bg(), [th_accent_blue() colorWithAlphaComponent:(g_dark ? 0.24 : 0.14)], 280, SEEN_H * 0.45, 760);
	}

	bool dk = drew_blur ? (aod || g_music_bg_is_dark) : (aod || g_dark);
	UIColor *mfg = dk ? (aod ? [UIColor colorWithWhite:0.92 alpha:1] : [UIColor whiteColor]) : [UIColor colorWithWhite:0.08 alpha:1];
	UIColor *msub = dk ? [UIColor colorWithWhite:1 alpha:(aod ? 0.52 : 0.62)] : [UIColor colorWithWhite:0.08 alpha:0.52];

	if (!has_song()) {
		centred(L(@"Music", @"音乐控制"), [UIFont systemFontOfSize:48 weight:UIFontWeightBold], mfg, USE_CX, 240);
		draw_play_icon(USE_CX, 380, 56, mfg);
		return drew_blur;
	}

	NSString *title = info_string(@"Title") ?: L(@"Unknown song", @"未知曲目");
	NSString *artist = info_string(@"Artist") ?: @"";
	double elapsed = live_elapsed();
	double lrc_elapsed = elapsed + lyric_offset_secs();
	HKLyricLine *prevLine = nil, *nextLine = nil, *next2Line = nil;
	double scrollP = 1.0;
	bool beforeFirst = false;
	HKLyricLine *curLine = current_lyric_line(title, artist, elapsed, &prevLine, &nextLine, &next2Line, &scrollP, &beforeFirst);

	CGFloat ax = aod ? (shift % 5 - 2) * 2.0 : 0.0;
	CGFloat ay = aod ? ((shift / 5) % 5 - 2) * 2.0 : 0.0;

	g_cur_has_lyrics = (curLine != nil || beforeFirst);
	UIColor *lit = dk ? (aod ? [UIColor colorWithRed:0.62 green:0.86 blue:1.0 alpha:1.0] : [UIColor whiteColor]) : [UIColor colorWithWhite:0.06 alpha:1.0];
	UIColor *unlit = dk ? [UIColor colorWithWhite:1 alpha:(aod ? 0.34 : 0.36)] : [UIColor colorWithWhite:0.08 alpha:0.28];
	CGFloat topY = aod ? (40 + ay) : 34; (void)next2Line;
	CGFloat botY = aod ? 556 : 436;
	CGFloat centerY = (topY + botY) * 0.5;
	CGFloat availH = MAX(180, botY - topY);
	CGFloat lx = MUSIC_LEFT + ax;
	if (beforeFirst) {
		CGFloat tsz = pick_giant_lyric_font(title, MUSIC_W, availH * 0.54, aod ? 70 : 66, 44, 2);
		CGFloat th = measure_lyric_h(title, MUSIC_W, tsz, UIFontWeightBold, 2);
		CGFloat ah = (artist.length > 0) ? 40.0 : 0.0;
		CGFloat nextSz = aod ? 44 : 42;
		CGFloat nh = (nextLine && nextLine.text.length > 0) ? measure_lyric_h(nextLine.text, MUSIC_W, nextSz, UIFontWeightMedium, 2) : 0.0;
		CGFloat gapA = (ah > 0) ? 10.0 : 0.0;
		CGFloat gapN = (nh > 0) ? 18.0 : 0.0;
		CGFloat groupH = th + gapA + ah + gapN + nh;
		CGFloat y0 = MAX(topY, centerY - groupH * 0.5);
		draw_text_swept_multiline(ctx, title, lx, y0, MUSIC_W, tsz, UIFontWeightBold, 2, lit, unlit, 1.0, false);
		CGFloat iy = y0 + th + gapA;
		if (ah > 0) {
			draw_lyric_line_clean([L(@"Artist: ", @"歌手：") stringByAppendingString:artist], lx, iy, MUSIC_W, 32, UIFontWeightSemibold, msub, 1);
			iy += ah + gapN;
		} else { iy += gapN; }
		if (nh > 0) {
			UIColor *nc = dk ? [UIColor whiteColor] : [UIColor colorWithWhite:0.08 alpha:1.0];
			draw_lyric_vertical_fade(ctx, nextLine.text, lx, iy, MUSIC_W, nextSz, UIFontWeightMedium, nc, 2,
			    aod ? 0.58 : 0.64, aod ? 0.10 : 0.12);
		}
	} else if (curLine != nil) {
		/* Spring-driven line transition with velocity inheritance (crisp white sweep + subtle glow). */
		double eased = scrollP;
		double fadeP = hk_clampd(scrollP, 0.0, 1.0);
		UIColor *lrcLit = dk ? (aod ? [UIColor colorWithWhite:0.96 alpha:1.0] : [UIColor whiteColor]) : [UIColor colorWithWhite:0.06 alpha:1.0];
		bool show_interlude = (g_interlude_t >= 0.0 && g_interlude_dur >= 3.5);
		hk_interlude_t il = { .visible = false };
		if (show_interlude) { il = hk_interlude_sample(g_interlude_t, g_interlude_dur); }
		CGFloat dotsReserve = il.visible ? 38.0 : 0.0;
		CGFloat trReserve = (!aod && curLine.translation.length > 0) ? 32.0 : 0.0;
		CGFloat nextSz = aod ? 44 : 42;
		CGFloat nextH = (nextLine && nextLine.text.length > 0) ? measure_lyric_h(nextLine.text, MUSIC_W, nextSz, UIFontWeightSemibold, 2) : 0.0;
		CGFloat gap = (nextH > 0) ? (20.0 + dotsReserve) : dotsReserve;
		CGFloat availCur = MAX(110, availH - nextH - gap - trReserve - 8.0);
		CGFloat csz = pick_giant_lyric_font(curLine.text, MUSIC_W, availCur, aod ? 78 : 74, 48, 3);
		CGFloat curH = measure_lyric_h(curLine.text, MUSIC_W, csz, UIFontWeightBold, 3);
		CGFloat groupH = curH + trReserve + gap + nextH;
		CGFloat curBaseY = MAX(topY + 4, centerY - groupH * 0.5);
		CGFloat nextBaseY = curBaseY + curH + trReserve + gap;

		/* Outgoing previous line: exit catch-up + scroll up + quadratic fade out */
		if (prevLine && prevLine.text.length > 0 && fadeP < 0.99) {
			CGFloat pSz = aod ? 42 : 40;
			CGFloat pH = measure_lyric_h(prevLine.text, MUSIC_W, pSz, UIFontWeightSemibold, 2);
			CGFloat pY = curBaseY - (CGFloat)eased * (pH + 34.0);
			CGFloat pAlpha = (CGFloat)((1.0 - fadeP) * (1.0 - fadeP) * (aod ? 0.54 : 0.60));
			if (pAlpha > 0.03 && pY + pH > topY - 16) {
				UIColor *pc = dk ? [UIColor colorWithWhite:1.0 alpha:pAlpha] : [UIColor colorWithWhite:0.08 alpha:pAlpha];
				draw_lyric_line_clean(prevLine.text, lx, pY, MUSIC_W, pSz, UIFontWeightSemibold, pc, 2);
			}
		}

		/* Current line: per-word elastic lift, swell, glow & feathered sweep (MelismaKit-inspired) */
		CGFloat curSlideY = (CGFloat)((1.0 - eased) * (aod ? 28.0 : 42.0));
		draw_karaoke_wrapped(ctx, curLine, lrc_elapsed, lx, curBaseY + curSlideY, MUSIC_W, csz, 3, lrcLit, dk, true);

		/* Optional tlyric translation sub-line riding the focus spring */
		CGFloat trExtraH = 0.0;
		if (!aod && curLine.translation.length > 0) {
			CGFloat trY = curBaseY + curSlideY + curH + 4.0;
			CGFloat trA = (CGFloat)(0.35 + 0.45 * fadeP);
			UIColor *tc = dk ? [UIColor colorWithWhite:1.0 alpha:trA] : [UIColor colorWithWhite:0.10 alpha:trA];
			trExtraH = draw_lyric_line_clean(curLine.translation, lx, trY, MUSIC_W, 24, UIFontWeightMedium, tc, 1);
		}

		/* Interlude 3-dot breathing indicator inside its own reserved gap (never overlaps next line) */
		if (il.visible) {
			CGFloat rBase = aod ? 7.5 : 8.5;
			CGFloat r = rBase * (CGFloat)il.scale;
			CGFloat cy = curBaseY + curSlideY + curH + MAX(trReserve, trExtraH) + dotsReserve * 0.5 + 4.0;
			CGFloat cx0 = lx + 14.0;
			CGContextSaveGState(ctx);
			for (int d = 0; d < 3; d++) {
				CGFloat da = (CGFloat)(il.opacity * il.dot_alpha[d] * (aod ? 0.70 : 0.92));
				UIColor *dc = dk ? [UIColor colorWithWhite:1.0 alpha:da] : [UIColor colorWithWhite:0.10 alpha:da];
				CGContextSetFillColorWithColor(ctx, dc.CGColor);
				CGFloat cx = cx0 + d * (rBase * 3.1);
				CGContextFillEllipseInRect(ctx, CGRectMake(cx - r, cy - r, r * 2.0, r * 2.0));
			}
			CGContextRestoreGState(ctx);
		}

		/* Next line (upcoming): cached vertical fade mask, staggered slightly behind focus spring */
		if (nextH > 0) {
			CGFloat nextSlideY = (CGFloat)((1.0 - eased) * (aod ? 22.0 : 34.0));
			CGFloat fadeIn = (CGFloat)(0.25 + 0.75 * fadeP);
			UIColor *nc = dk ? [UIColor whiteColor] : [UIColor colorWithWhite:0.08 alpha:1.0];
			draw_lyric_vertical_fade(ctx, nextLine.text, lx, nextBaseY + nextSlideY, MUSIC_W, nextSz, UIFontWeightSemibold, nc, 2,
			    (aod ? 0.58 : 0.64) * fadeIn, (aod ? 0.10 : 0.12) * fadeIn);
		}
	} else {
		/* NetEase Title-mode fallback: now ALSO spring-driven with word-level elastic lift/glow! */
		uint64_t tms = now_ms();
		static NSString *s_tm_cur;
		if (!g_lrc_spring_init) { hk_spring_init(&g_lrc_spring, 1.0, 190.0, 25.4); g_lrc_spring_last_ms = tms; g_lrc_spring_init = true; }
		NSString *curTxt = g_title_cur.length > 0 ? g_title_cur : title;
		if (![curTxt isEqualToString:s_tm_cur]) {
			s_tm_cur = [curTxt copy];
			g_lrc_spring.pos = 0.0;
			hk_spring_retarget(&g_lrc_spring, 1.0, 195.0, 0.86);
			g_lrc_spring_last_ms = tms;
			g_title_burst_until_ms = tms + 520;
		}
		double dts = (tms > g_lrc_spring_last_ms) ? ((double)(tms - g_lrc_spring_last_ms) / 1000.0) : 0.0;
		g_lrc_spring_last_ms = tms;
		double eased = hk_clampd(hk_spring_step(&g_lrc_spring, dts), 0.0, 1.06);
		double fadeP = hk_clampd(eased, 0.0, 1.0);
		double sweepP = title_sweep_progress();
		CGFloat csz = pick_giant_lyric_font(curTxt, MUSIC_W, availH - 12.0, aod ? 78 : 74, 50, 3);
		CGFloat curH = measure_lyric_h(curTxt, MUSIC_W, csz, UIFontWeightBold, 3);
		CGFloat curBaseY = MAX(topY + 4, centerY - curH * 0.5);

		if (g_title_prev.length > 0 && fadeP < 0.99) {
			CGFloat pSz = aod ? 42 : 40;
			CGFloat pH = measure_lyric_h(g_title_prev, MUSIC_W, pSz, UIFontWeightSemibold, 2);
			CGFloat pY = curBaseY - (CGFloat)eased * (pH + 34.0);
			CGFloat pAlpha = (CGFloat)((1.0 - fadeP) * (1.0 - fadeP) * (aod ? 0.54 : 0.60));
			if (pAlpha > 0.03 && pY + pH > topY - 16) {
				UIColor *pc = dk ? [UIColor colorWithWhite:1.0 alpha:pAlpha] : [UIColor colorWithWhite:0.08 alpha:pAlpha];
				draw_lyric_line_clean(g_title_prev, lx, pY, MUSIC_W, pSz, UIFontWeightSemibold, pc, 2);
			}
		}
		CGFloat slideY = (CGFloat)((1.0 - eased) * (aod ? 26.0 : 38.0));
		HKLyricLine *tmp = [HKLyricLine new];
		tmp.time = 0.0; tmp.endTime = 3.2; tmp.text = curTxt;
		draw_karaoke_wrapped(ctx, tmp, sweepP * 2.8, lx, curBaseY + slideY, MUSIC_W, csz, 3, lit, dk, true);
	}
	if (!aod) {
		uint64_t tnow = now_ms();
		bool cdk = drew_blur ? g_music_ctrl_is_dark : g_dark;
		UIColor *cfg = cdk ? [UIColor whiteColor] : [UIColor colorWithWhite:0.08 alpha:1];
		CGRect bp = btn_prev(), bc = btn_play(), bn = btn_next();
		double prev_off = g_btn_prev_ms ? hk_skip_rebound_px((double)(tnow - g_btn_prev_ms) / 1000.0, -1.0) : 0.0;
		double next_off = g_btn_next_ms ? hk_skip_rebound_px((double)(tnow - g_btn_next_ms) / 1000.0,  1.0) : 0.0;
		double play_sc = g_btn_play_ms ? hk_press_scale_rebound((double)(tnow - g_btn_play_ms) / 1000.0) : 1.0;
		draw_skip_icon(CGRectGetMidX(bp) + (CGFloat)prev_off, CGRectGetMidY(bp), 42, false, cfg);
		draw_skip_icon(CGRectGetMidX(bn) + (CGFloat)next_off, CGRectGetMidY(bn), 42, true, cfg);
		if (playing) { draw_pause_icon(CGRectGetMidX(bc), CGRectGetMidY(bc), (CGFloat)(48.0 * play_sc), cfg); }
		else { draw_play_icon(CGRectGetMidX(bc) + 4, CGRectGetMidY(bc), (CGFloat)(48.0 * play_sc), cfg); }
	}
	return drew_blur;
}

/* ---- Page 3: Charging Power / Battery Performance (no "电池健康", +2/3 bottom font!) ---- */

static NSString *cp_mode_label(Telemetry t) {
	if (!t.charging) { return nil; }
	switch (t.cp_mode) { case 4: return L(@"4:1 fast", @"4:1 快充"); case 2: return L(@"2:1 fast", @"2:1 快充"); case 9: return L(@"QC fast", @"QC 快充"); case 10: return L(@"Wireless", @"无线充电"); default: return t.vbus_mv >= 7500 ? L(@"PD fast", @"PD 快充") : L(@"USB", @"USB 充电"); }
}

static void
draw_power(CGContextRef ctx, Telemetry t, bool aod)
{
	UIColor *accent = !t.charging ? th_accent_blue() : (t.cp_mode == 4 ? th_accent_blue() : (t.cp_mode == 10 ? th_accent_orange() : th_accent_green()));
	draw_fullbleed_ambient_bg(ctx, aod ? [UIColor blackColor] : th_bg(), [accent colorWithAlphaComponent:(aod ? 0.12 : (g_dark ? 0.24 : 0.14))], 240, 260, 780);
	UIColor *fg = aod ? [UIColor colorWithWhite:0.86 alpha:1] : th_fg(), *sub = aod ? [UIColor colorWithWhite:0.52 alpha:1] : th_sub();
	UIColor *cardBg = aod ? [UIColor colorWithWhite:1 alpha:0.05] : th_card(), *cardBd = aod ? [UIColor colorWithWhite:1 alpha:0.07] : th_border();

	NSString *badgeTxt = cp_mode_label(t);
	if (badgeTxt.length > 0) {
		CGRect badge = CGRectMake(SAFE_LEFT, SAFE_TOP, 152, 36);
		[[accent colorWithAlphaComponent:0.20] setFill]; [[UIBezierPath bezierPathWithRoundedRect:badge cornerRadius:18] fill];
		centred(badgeTxt, [UIFont systemFontOfSize:18 weight:UIFontWeightBold], accent, CGRectGetMidX(badge), CGRectGetMidY(badge));
	}

	if (!t.charging) {
		int cap_health = (t.full_uah > 0 && t.design_uah > 0)
		    ? (int)((int64_t)t.full_uah * 100LL / (int64_t)t.design_uah) : 0;
		if (cap_health < 0) { cap_health = 0; }
		if (cap_health > 100) { cap_health = 100; }
		int health = (t.soh_pct >= 1 && t.soh_pct <= 100) ? t.soh_pct : cap_health;
		if (health == 100 && cap_health >= 50 && cap_health < 100) {
			health = cap_health;
		}
		centred(t.level >= 0 ? [NSString stringWithFormat:@"%d", t.level] : @"--", fit_font(@"100", 142, UIFontWeightBold, 260), fg, SAFE_LEFT + 130, 166);
		centred(@"%", [UIFont systemFontOfSize:44 weight:UIFontWeightSemibold], accent, SAFE_LEFT + 276, 190);
		CGFloat mx = SAFE_LEFT + 320, mw = SAFE_RIGHT - mx;
		fill_card(CGRectMake(mx, 94, mw, 140), 22, cardBg, cardBd);
		centred(health > 0 ? [NSString stringWithFormat:L(@"Health %d%%", @"健康 %d%%"), health] : L(@"Health --", @"健康 --"), [UIFont monospacedDigitSystemFontOfSize:22 weight:UIFontWeightSemibold], th_accent_green(), mx + mw / 2, 128);
		centred(t.cycles > 0 ? [NSString stringWithFormat:L(@"%d cycles", @"循环 %d 次"), t.cycles] : L(@"Cycles --", @"循环 --"), [UIFont monospacedDigitSystemFontOfSize:21 weight:UIFontWeightSemibold], fg, mx + mw / 2, 166);
		centred(eta_string(t, true), fit_font(eta_string(t, true), 20, UIFontWeightMedium, mw - 12), accent, mx + mw / 2, 204);

		CGFloat cardY = 264, cardH = 106, gap = 12, cw = (SAFE_W - 2 * gap) / 3;
		NSString *labels[3] = { L(@"Cell voltage", @"电芯电压"), L(@"Average current", @"平均电流"), L(@"Temperature", @"电池温度") };
		NSString *vals[3] = { t.vbat_mv > 0 ? [NSString stringWithFormat:@"%.2fV", t.vbat_mv / 1000.0] : @"--",
		    t.avg_ma != 0 ? [NSString stringWithFormat:@"%dmA", t.avg_ma] : @"--", t.temp_c > 0 ? [NSString stringWithFormat:@"%d°C", t.temp_c] : @"--" };
		UIColor *vc[3] = { fg, fg, t.temp_c >= 42 ? RED : (t.temp_c >= 38 ? th_accent_orange() : fg) };
		for (int i = 0; i < 3; i++) {
			CGRect cr = CGRectMake(SAFE_LEFT + i * (cw + gap), cardY, cw, cardH);
			fill_card(cr, 20, cardBg, cardBd);
			centred(labels[i], [UIFont systemFontOfSize:16 weight:UIFontWeightSemibold], sub, CGRectGetMidX(cr), cr.origin.y + 28);
			centred(vals[i], fit_font(vals[i], 28, UIFontWeightBold, cw - 10), vc[i], CGRectGetMidX(cr), cr.origin.y + 70);
		}
		/* Bottom capacity & ETA enlarged by +2/3: 21 pt -> 35 pt! */
		if (t.full_uah > 0) {
			NSString *capStr = [NSString stringWithFormat:L(@"Capacity %d / %d mAh", @"容量 %d / %d mAh"), t.full_uah / 1000, t.design_uah / 1000];
			centred(capStr, fit_font(capStr, 35, UIFontWeightSemibold, SAFE_W - 8), sub, USE_CX, 434);
		}
		NSString *etaStr = eta_string(t, false);
		centred(etaStr, fit_font(etaStr, 35, UIFontWeightSemibold, SAFE_W - 8), accent, USE_CX, 498);
		return;
	}

	double watts = t.power_mw / 1000.0;
	NSString *wattText = t.power_mw > 0 ? [NSString stringWithFormat:@"%.1f", watts] : @"--";
	centred(wattText, fit_font(wattText, 136, UIFontWeightBold, 270), fg, SAFE_LEFT + 132, 160);
	centred(@"W", [UIFont systemFontOfSize:42 weight:UIFontWeightSemibold], accent, SAFE_LEFT + 286, 186);
	centred(eta_string(t, false), fit_font(eta_string(t, false), 22, UIFontWeightSemibold, 316), accent, SAFE_LEFT + 158, 232);

	CGFloat mx = SAFE_LEFT + 324, mw = SAFE_RIGHT - mx;
	NSString *vbus = t.vbus_mv > 0 ? [NSString stringWithFormat:@"%.2fV", t.vbus_mv / 1000.0] : (t.cp_mode == 10 ? L(@"Wireless", @"无线") : @"--");
	NSString *ibus = t.ibus_ma > 0 ? [NSString stringWithFormat:@"%.2fA", t.ibus_ma / 1000.0] : @"--";
	NSString *peak = t.peak_mw > 0 ? [NSString stringWithFormat:L(@"Peak %.1fW", @"峰值 %.1fW"), t.peak_mw / 1000.0] : L(@"Peak --", @"峰值 --");
	fill_card(CGRectMake(mx, 92, mw, 148), 20, cardBg, cardBd);
	/* a kernel that doesn't report the charger's side: the battery's level in its place */
	bool charger_known = t.vbus_mv > 0 || t.ibus_ma > 0 || t.peak_mw > 0;
	if (!charger_known) { centred(t.level >= 0 ? [NSString stringWithFormat:@"%d%%", t.level] : @"--", [UIFont monospacedDigitSystemFontOfSize:64 weight:UIFontWeightBold], fg, mx + mw / 2, 166); }
	else {
	centred([NSString stringWithFormat:L(@"Voltage %@", @"电压 %@"), vbus], [UIFont monospacedDigitSystemFontOfSize:22 weight:UIFontWeightSemibold], fg, mx + mw / 2, 128);
	centred([NSString stringWithFormat:L(@"Current %@", @"电流 %@"), ibus], [UIFont monospacedDigitSystemFontOfSize:22 weight:UIFontWeightSemibold], fg, mx + mw / 2, 164);
	centred(peak, [UIFont monospacedDigitSystemFontOfSize:20 weight:UIFontWeightMedium], accent, mx + mw / 2, 204);
	}

	CGFloat cardY = 264, cardH = 90, gap = 12, cw = (SAFE_W - 2 * gap) / 3;
	NSString *labels[3] = { L(@"Cell voltage", @"电芯电压"), L(@"Charge current", @"充电电流"), L(@"Temperature", @"电池温度") };
	NSString *vals[3] = { t.vbat_mv > 0 ? [NSString stringWithFormat:@"%.2fV", t.vbat_mv / 1000.0] : @"--",
	    t.ibat_ma != 0 ? [NSString stringWithFormat:@"%dmA", t.ibat_ma] : @"--", t.temp_c > 0 ? [NSString stringWithFormat:@"%d°C", t.temp_c] : @"--" };
	UIColor *vc[3] = { fg, fg, t.temp_c >= 42 ? RED : (t.temp_c >= 38 ? th_accent_orange() : fg) };
	for (int i = 0; i < 3; i++) {
		CGRect cr = CGRectMake(SAFE_LEFT + i * (cw + gap), cardY, cw, cardH);
		fill_card(cr, 18, cardBg, cardBd);
		centred(labels[i], [UIFont systemFontOfSize:16 weight:UIFontWeightSemibold], sub, CGRectGetMidX(cr), cr.origin.y + 26);
		centred(vals[i], fit_font(vals[i], 27, UIFontWeightBold, cw - 10), vc[i], CGRectGetMidX(cr), cr.origin.y + 62);
	}
	CGRect chart = CGRectMake(SAFE_LEFT, 376, SAFE_W, 152);
	fill_card(chart, 20, cardBg, cardBd);
	int max_mw = 15000;
	for (int i = 0; i < pwr_hist_count; i++) { int idx = (pwr_hist_idx - pwr_hist_count + i + HIST_LEN) % HIST_LEN; if (pwr_hist[idx] > max_mw) { max_mw = pwr_hist[idx]; } }
	CGFloat pad = 16, innerW = chart.size.width - pad * 2, innerH = chart.size.height - 34, slot = innerW / HIST_LEN;
	for (int i = 0; i < pwr_hist_count; i++) {
		int idx = (pwr_hist_idx - pwr_hist_count + i + HIST_LEN) % HIST_LEN;
		double frac = (double)pwr_hist[idx] / (double)max_mw; CGFloat bh = MAX(4, innerH * frac);
		[[accent colorWithAlphaComponent:(0.35 + 0.65 * frac)] setFill];
		[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(chart.origin.x + pad + (HIST_LEN - pwr_hist_count + i) * slot + 1, chart.origin.y + chart.size.height - 14 - bh, MAX(2, slot - 3), bh) cornerRadius:2] fill];
	}
	[[NSString stringWithFormat:@"%.0fW", max_mw / 1000.0] drawAtPoint:CGPointMake(chart.origin.x + 14, chart.origin.y + 8) withAttributes:@{ NSFontAttributeName: [UIFont systemFontOfSize:15 weight:UIFontWeightMedium], NSForegroundColorAttributeName: sub }];
}

/* ---- Page 4 & 5: Pomodoro & Synced System Timer (Left/Right Split Layout!) ---- */

#define POMO_CX 515.0
#define POMO_CY 280.0
#define POMO_R  134.0

static CGRect btn_pomo_preset(int idx) { return CGRectMake(678, 120 + idx * 124, 226, 104); }
static CGRect btn_dual_top(void)       { return CGRectMake(678, 134, 226, 148); }
static CGRect btn_dual_bot(void)       { return CGRectMake(678, 310, 226, 148); }

static void
draw_pomo(CGContextRef ctx, bool aod)
{
	double left = pomo_left_now(), frac = pomo_preset_s > 0 ? left / pomo_preset_s : 0;
	UIColor *accent = pomo_done ? th_accent_green() : (pomo_running ? th_accent_purple() : th_accent_orange());
	draw_fullbleed_ambient_bg(ctx, aod ? [UIColor blackColor] : th_bg(), [accent colorWithAlphaComponent:(aod ? 0.12 : (g_dark ? 0.22 : 0.12))], 280, 260, 740);
	UIColor *fg = aod ? [UIColor colorWithWhite:0.86 alpha:1] : th_fg();
	int s = (int)ceil(left);
	CGFloat cx = aod ? USE_CX : POMO_CX, cy = aod ? 268 : POMO_CY, r = aod ? 166 : POMO_R;
	UIBezierPath *track = [UIBezierPath bezierPathWithArcCenter:CGPointMake(cx, cy) radius:r startAngle:0 endAngle:2 * M_PI clockwise:YES];
	track.lineWidth = aod ? 16 : 18; [[accent colorWithAlphaComponent:0.20] setStroke]; [track stroke];
	if (frac > 0) {
		UIBezierPath *arc = [UIBezierPath bezierPathWithArcCenter:CGPointMake(cx, cy) radius:r startAngle:-M_PI_2 endAngle:-M_PI_2 + 2 * M_PI * MIN(frac, 1) clockwise:YES];
		arc.lineWidth = aod ? 16 : 18; arc.lineCapStyle = kCGLineCapRound; [accent setStroke]; [arc stroke];
	}
	centred(pomo_done ? L(@"Done", @"已完成") : [NSString stringWithFormat:@"%02d:%02d", s / 60, s % 60], fit_font(@"00:00", aod ? 108 : 88, UIFontWeightBold, 2 * r - 38), fg, cx, cy - 16);
	NSString *pomoHint = pomo_done ? (aod ? L(@"Done", @"已完成") : L(@"Tap to reset", @"点击重置")) : (pomo_running ? L(@"Focus", @"专注中") : (aod ? L(@"Double-tap", @"双击唤醒") : L(@"Tap to start", @"点击开始")));
	centred(pomoHint, [UIFont systemFontOfSize:(aod ? 28 : 27) weight:UIFontWeightSemibold], accent, cx, cy + (aod ? 60 : 48));
	if (!aod) {
		if (pomo_running || (!pomo_done && pomo_remaining_s < pomo_preset_s - 0.5)) {
			CGRect bt = btn_dual_top(), bb = btn_dual_bot();
			UIColor *pauseCol = pomo_running ? th_accent_orange() : th_accent_green();
			fill_card(bt, 34, [pauseCol colorWithAlphaComponent:0.26], [pauseCol colorWithAlphaComponent:0.65]);
			fill_card(bb, 34, [RED colorWithAlphaComponent:0.26], [RED colorWithAlphaComponent:0.65]);
			centred(pomo_running ? L(@"Pause", @"暂停") : L(@"Resume", @"继续"), [UIFont systemFontOfSize:38 weight:UIFontWeightBold], pauseCol, CGRectGetMidX(bt), CGRectGetMidY(bt));
			centred(L(@"End", @"结束删除"), [UIFont systemFontOfSize:36 weight:UIFontWeightBold], RED, CGRectGetMidX(bb), CGRectGetMidY(bb));
		} else {
			const int mins[3] = { 5, 15, 25 };
			for (int i = 0; i < 3; i++) {
				CGRect pr = btn_pomo_preset(i); BOOL sel = (pomo_preset_s == mins[i] * 60);
				fill_card(pr, 30, sel ? [accent colorWithAlphaComponent:0.28] : th_card(), sel ? [accent colorWithAlphaComponent:0.70] : th_border());
				centred([NSString stringWithFormat:L(@"%d min", @"%d 分钟"), mins[i]], [UIFont systemFontOfSize:34 weight:UIFontWeightBold], sel ? accent : fg, CGRectGetMidX(pr), CGRectGetMidY(pr));
			}
		}
	}
}

static void
draw_timer(CGContextRef ctx, bool aod)
{
	UIColor *accent = (timer_state == 2) ? th_accent_green() : th_accent_orange();
	draw_fullbleed_ambient_bg(ctx, aod ? [UIColor blackColor] : th_bg(), [accent colorWithAlphaComponent:(aod ? 0.12 : (g_dark ? 0.22 : 0.12))], 280, 260, 740);
	UIColor *fg = aod ? [UIColor colorWithWhite:0.86 alpha:1] : th_fg(), *sub = aod ? [UIColor colorWithWhite:0.62 alpha:1] : th_sub();
	double left = timer_left(), fraction = timer_duration > 0 ? left / timer_duration : 0;
	int s = (int)ceil(left);
	CGFloat cx = aod ? USE_CX : POMO_CX, cy = aod ? 268 : POMO_CY, r = aod ? 166 : POMO_R;
	NSString *count = s >= 3600 ? [NSString stringWithFormat:@"%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60] : [NSString stringWithFormat:@"%02d:%02d", s / 60, s % 60];
	UIBezierPath *track = [UIBezierPath bezierPathWithArcCenter:CGPointMake(cx, cy) radius:r startAngle:0 endAngle:2 * M_PI clockwise:YES];
	track.lineWidth = aod ? 16 : 18; [[accent colorWithAlphaComponent:0.22] setStroke]; [track stroke];
	if (fraction > 0) {
		UIBezierPath *arc = [UIBezierPath bezierPathWithArcCenter:CGPointMake(cx, cy) radius:r startAngle:-M_PI_2 endAngle:-M_PI_2 + 2 * M_PI * MIN(fraction, 1) clockwise:YES];
		arc.lineWidth = aod ? 16 : 18; arc.lineCapStyle = kCGLineCapRound; [accent setStroke]; [arc stroke];
	}
	centred(count, fit_font(count, aod ? 106 : 86, UIFontWeightSemibold, 2 * r - 38), fg, cx, cy - 16);
	centred(timer_state == 2 ? L(@"Paused", @"已暂停") : L(@"Running", @"倒计时中"), [UIFont systemFontOfSize:(aod ? 28 : 26) weight:UIFontWeightSemibold], accent, cx, cy + (aod ? 58 : 48));
	if (timer_state == 3 && timer_fire) {
		centred([L(@"Ends at ", @"结束于 ") stringByAppendingString:clock_text(timer_fire)], [UIFont systemFontOfSize:(aod ? 36 : 32) weight:UIFontWeightSemibold], sub, cx, aod ? 488 : (cy + r + 48));
	}
	if (!aod) {
		CGRect bt = btn_dual_top(), bb = btn_dual_bot();
		UIColor *pauseCol = (timer_state == 3) ? th_accent_orange() : th_accent_green();
		fill_card(bt, 34, [pauseCol colorWithAlphaComponent:0.26], [pauseCol colorWithAlphaComponent:0.65]);
		fill_card(bb, 34, [RED colorWithAlphaComponent:0.26], [RED colorWithAlphaComponent:0.65]);
		centred(timer_state == 3 ? L(@"Pause", @"暂停") : L(@"Resume", @"继续"), [UIFont systemFontOfSize:38 weight:UIFontWeightBold], pauseCol, CGRectGetMidX(bt), CGRectGetMidY(bt));
		centred(L(@"End", @"结束删除"), [UIFont systemFontOfSize:36 weight:UIFontWeightBold], RED, CGRectGetMidX(bb), CGRectGetMidY(bb));
	}
}

/* ---- panel & zero-staging direct 2-pwrite() pan engine ---- */

static int rear_fd = -1;
static uint32_t *seen_px, *panel_px;
static uint32_t *scratch_px, *pan_prev_rot, *pan_curr_rot, *pan_next_rot;
static CGContextRef seen_ctx, scratch_ctx;

static void
rotate_cols_into(const uint32_t *src, uint32_t *dst, int cx0, int cx1)
{
	cx0 = MAX(0, MIN(SEEN_W, cx0));
	cx1 = MAX(cx0, MIN(SEEN_W, cx1));
	bool flip = access(FLIP_FILE, F_OK) == 0;
	const int T = 16;
	for (int y0 = 0; y0 < SEEN_H; y0 += T) {
		int y1 = MIN(SEEN_H, y0 + T);
		for (int x0 = cx0; x0 < cx1; x0 += T) {
			int x1 = MIN(cx1, x0 + T);
			for (int y = y0; y < y1; y++) {
				const uint32_t *row = src + (size_t)y * SEEN_W;
				int px = flip ? y : PANEL_W - 1 - y;
				for (int x = x0; x < x1; x++) {
					dst[(size_t)x * PANEL_W + px] = row[x];
				}
			}
		}
	}
}

static void
rotate_into(const uint32_t *src, uint32_t *dst)
{
	rotate_cols_into(src, dst, 0, SEEN_W);
}

static void
flush_panel_cols(const uint32_t *rot, int cx0, int cx1)
{
	cx0 = MAX(0, MIN(SEEN_W, cx0));
	cx1 = MAX(cx0, MIN(SEEN_W, cx1));
	if (cx1 <= cx0) { return; }
	const size_t col_bytes = (size_t)PANEL_W * 4;
	size_t bytes = (size_t)(cx1 - cx0) * col_bytes;
	off_t off = (off_t)((size_t)cx0 * col_bytes);
	if (pwrite(rear_fd, rot + (size_t)cx0 * PANEL_W, bytes, off) != (ssize_t)bytes) {
		say("write: %s", strerror(errno));
	}
}

static void
flush_panel(const uint32_t *rot)
{
	flush_panel_cols(rot, 0, SEEN_W);
}

static void
present_pan_direct(const uint32_t *curr_rot, const uint32_t *other_rot, int offset, bool next_on_right)
{
	/* Direct 2-call offset pwrite() into /dev/hakios-rear: HALVES memory bandwidth vs staging buffer! */
	if (offset <= 0) { flush_panel(curr_rot); return; }
	if (offset >= SEEN_W) { flush_panel(other_rot); return; }
	const size_t col_bytes = (size_t)PANEL_W * 4;
	size_t keep = (size_t)(SEEN_W - offset);
	if (next_on_right) {
		size_t b0 = keep * col_bytes, b1 = (size_t)offset * col_bytes;
		pwrite(rear_fd, curr_rot + (size_t)offset * PANEL_W, b0, 0);
		pwrite(rear_fd, other_rot, b1, (off_t)b0);
	} else {
		size_t b0 = (size_t)offset * col_bytes, b1 = keep * col_bytes;
		pwrite(rear_fd, other_rot + keep * PANEL_W, b0, 0);
		pwrite(rear_fd, curr_rot, b1, (off_t)b0);
	}
}

/* a notification, as the lock screen shows it: the app's icon and name, the title and two lines of text */
static void
draw_note(void)
{
	CGFloat x = SAFE_LEFT + 8, w = SAFE_W - 16, y = 150;
	NSMutableParagraphStyle *cut = [NSMutableParagraphStyle new];
	cut.lineBreakMode = NSLineBreakByTruncatingTail;

	[(g_dark ? [UIColor blackColor] : th_bg()) setFill];
	UIRectFill(CGRectMake(0, 0, SEEN_W, SEEN_H));
	if (g_note_icon != nil) {
		CGRect box = CGRectMake(x, y, 76, 76);
		CGContextRef ctx = UIGraphicsGetCurrentContext();
		CGContextSaveGState(ctx);
		[[UIBezierPath bezierPathWithRoundedRect:box cornerRadius:17] addClip];
		[g_note_icon drawInRect:box];
		CGContextRestoreGState(ctx);
	}
	[g_note_app ?: L(@"Notification", @"通知") drawInRect:CGRectMake(x + (g_note_icon ? 96 : 0), y + 20, w - 96, 40)
	    withAttributes:@{ NSFontAttributeName: [UIFont systemFontOfSize:28 weight:UIFontWeightMedium], NSForegroundColorAttributeName: th_sub(), NSParagraphStyleAttributeName: cut }];
	NSString *title = g_note_title.length > 0 ? g_note_title : g_note_text.length > 0 ? nil : L(@"Notification", @"通知");
	y += 104;
	if (title != nil) {
		[title drawInRect:CGRectMake(x, y, w, 50) withAttributes:@{ NSFontAttributeName: [UIFont systemFontOfSize:36 weight:UIFontWeightSemibold],
		    NSForegroundColorAttributeName: th_fg(), NSParagraphStyleAttributeName: cut }];
		y += 54;
	}
	if (g_note_text.length > 0) {
		[g_note_text drawWithRect:CGRectMake(x, y, w, 120) options:NSStringDrawingUsesLineFragmentOrigin | NSStringDrawingTruncatesLastVisibleLine
		    attributes:@{ NSFontAttributeName: [UIFont systemFontOfSize:30], NSForegroundColorAttributeName: th_fg() } context:nil];
	}
}

static void
render_page_into(CGContextRef ctx, NSString *screen, Telemetry t, int minutes, bool aod, bool with_toast)
{
	UIGraphicsPushContext(ctx);
	bool on_blur = false;
	if ([screen isEqualToString:@"note"]) { draw_note(); }
	else if ([screen isEqualToString:@"music"]) {
		on_blur = draw_music(ctx, minutes, aod);
	}
	else if ([screen isEqualToString:@"power"]) { draw_power(ctx, t, aod); }
	else if ([screen isEqualToString:@"pomo"]) { draw_pomo(ctx, aod); }
	else if ([screen isEqualToString:@"timer"]) { draw_timer(ctx, aod); }
	else { draw_clock(ctx, t, minutes, aod); }

	bool dk = on_blur ? (aod || g_music_bg_is_dark) : g_dark;
	(void)t;
	/* Top-right time/battery pill removed on ALL pages per user request */
	/* NO home bar on ANY page per user request! */
	if (with_toast) { draw_toast(dk); }
	if (g_flash_active) {
		[[UIColor colorWithWhite:1 alpha:0.55] setFill];
		[[UIBezierPath bezierPathWithRect:CGRectMake(0, 0, SEEN_W, SEEN_H)] fill];
	}
	UIGraphicsPopContext();
}

/* Force next refresh() to redraw even when last_key matches (fixes post-flash white stuck screen). */
static bool g_force_redraw;

/* ---- 3-finger swipe DOWN screenshot: realistic native vector frame (inner depth shadows, ZERO outer border shadow) ---- */

static void
draw_camera_lens_module(CGContextRef ctx, CGPoint c, bool periscope, CGFloat rOut, CGFloat rIn)
{
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGFloat k = rOut / 104.0;

	/* Outer anodized barrel with clean directional bevel lighting (NO dark halo / well shadow around lens) */
	CGContextSaveGState(ctx);
	CGContextAddEllipseInRect(ctx, CGRectMake(c.x - rOut, c.y - rOut, rOut * 2, rOut * 2));
	CGContextClip(ctx);
	CGFloat bComps[12] = { 0.24, 0.24, 0.26, 1.0,  0.075, 0.075, 0.082, 1.0,  0.025, 0.025, 0.030, 1.0 };
	CGFloat bLocs[3] = { 0.0, 0.45, 1.0 };
	CGGradientRef bg = CGGradientCreateWithColorComponents(rgb, bComps, bLocs, 3);
	CGContextDrawLinearGradient(ctx, bg, CGPointMake(c.x - rOut, c.y - rOut), CGPointMake(c.x + rOut, c.y + rOut), 0);
	CGGradientRelease(bg);
	CGContextRestoreGState(ctx);

	/* Chamfered metallic micro-rim (top-left bright, bottom-right dark) */
	UIBezierPath *outerRim = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - rOut + 1.5, c.y - rOut + 1.5, (rOut - 1.5) * 2, (rOut - 1.5) * 2)];
	outerRim.lineWidth = 2.0 * k;
	[[UIColor colorWithWhite:1 alpha:0.16] setStroke];
	[outerRim stroke];

	/* Deep stepped inner housing + machined concentric texture rings */
	CGFloat rStep = rIn + 8 * k;
	CGContextSaveGState(ctx);
	CGContextAddEllipseInRect(ctx, CGRectMake(c.x - rStep, c.y - rStep, rStep * 2, rStep * 2));
	CGContextClip(ctx);
	CGFloat sComps[8] = { 0.015, 0.015, 0.018, 1.0,  0.11, 0.11, 0.12, 1.0 };
	CGFloat sLocs[2] = { 0.0, 1.0 };
	CGGradientRef sg = CGGradientCreateWithColorComponents(rgb, sComps, sLocs, 2);
	CGContextDrawLinearGradient(ctx, sg, CGPointMake(c.x - rStep, c.y - rStep), CGPointMake(c.x + rStep, c.y + rStep), 0);
	CGGradientRelease(sg);
	CGContextRestoreGState(ctx);

	[[UIColor colorWithRed:0.018 green:0.018 blue:0.022 alpha:1] setFill];
	[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - rIn, c.y - rIn, rIn * 2, rIn * 2)] fill];
	for (CGFloat rr = 82; rr >= 56; rr -= 5.5) {
		CGFloat rs = rr * k;
		UIBezierPath *rg = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - rs, c.y - rs, rs * 2, rs * 2)];
		rg.lineWidth = 1.0;
		[[UIColor colorWithWhite:1 alpha:0.05] setStroke];
		[rg stroke];
	}
	/* Inner shadow crescent inside barrel wall */
	CGContextSaveGState(ctx);
	CGContextAddEllipseInRect(ctx, CGRectMake(c.x - rIn, c.y - rIn, rIn * 2, rIn * 2));
	CGContextClip(ctx);
	CGFloat inComps[8] = { 0.0, 0.0, 0.0, 0.65,  0.0, 0.0, 0.0, 0.0 };
	CGFloat inLocs[2] = { 0.0, 1.0 };
	CGGradientRef ing = CGGradientCreateWithColorComponents(rgb, inComps, inLocs, 2);
	CGContextDrawRadialGradient(ctx, ing, CGPointMake(c.x + 10 * k, c.y + 12 * k), rIn * 0.68,
	    CGPointMake(c.x, c.y), rIn * 1.04, kCGGradientDrawsAfterEndLocation);
	CGGradientRelease(ing);
	CGContextRestoreGState(ctx);

	if (periscope) {
		/* Bottom periscope telephoto rounded-rect optic window with neutral dark-glass depth */
		CGFloat hw = 36 * k, hh = 29 * k;
		CGRect win = CGRectMake(c.x - hw, c.y - hh, hw * 2, hh * 2);
		UIBezierPath *wp = [UIBezierPath bezierPathWithRoundedRect:win cornerRadius:11 * k];
		[[UIColor colorWithRed:0.012 green:0.012 blue:0.016 alpha:1] setFill];
		[wp fill];
		CGContextSaveGState(ctx);
		CGContextAddPath(ctx, wp.CGPath); CGContextClip(ctx);
		CGFloat pComps[12] = { 0.22, 0.22, 0.24, 0.62,  0.05, 0.05, 0.06, 0.90,  0.008, 0.008, 0.010, 1.0 };
		CGFloat pLocs[3] = { 0.0, 0.45, 1.0 };
		CGGradientRef pg = CGGradientCreateWithColorComponents(rgb, pComps, pLocs, 3);
		CGContextDrawRadialGradient(ctx, pg, CGPointMake(c.x - 14 * k, c.y - 12 * k), 2, CGPointMake(c.x, c.y), 52 * k, kCGGradientDrawsAfterEndLocation);
		CGGradientRelease(pg);
		/* Inner rectangular prism hint */
		UIBezierPath *prism = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(c.x - 21 * k, c.y - 17 * k, 42 * k, 34 * k) cornerRadius:5 * k];
		prism.lineWidth = 1.0;
		[[UIColor colorWithWhite:1 alpha:0.12] setStroke];
		[prism stroke];
		/* Crisp optical catchlight */
		[[UIColor colorWithWhite:1 alpha:0.26] setFill];
		[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - 24 * k, c.y - 20 * k, 18 * k, 9 * k)] fill];
		[[UIColor colorWithWhite:0.86 alpha:0.12] setFill];
		[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x + 8 * k, c.y + 8 * k, 14 * k, 8 * k)] fill];
		CGContextRestoreGState(ctx);
		wp.lineWidth = 1.5;
		[[UIColor colorWithWhite:1 alpha:0.14] setStroke];
		[wp stroke];
	} else {
		/* Top main circular multi-element optical lens (deep graphite glass, multi-layer reflection) */
		CGFloat lr = 51 * k;
		CGContextSaveGState(ctx);
		CGContextAddEllipseInRect(ctx, CGRectMake(c.x - lr, c.y - lr, lr * 2, lr * 2));
		CGContextClip(ctx);
		CGFloat lComps[12] = { 0.20, 0.20, 0.22, 0.72,  0.055, 0.055, 0.062, 0.92,  0.006, 0.006, 0.009, 1.0 };
		CGFloat lLocs[3] = { 0.0, 0.48, 1.0 };
		CGGradientRef lg = CGGradientCreateWithColorComponents(rgb, lComps, lLocs, 3);
		CGContextDrawRadialGradient(ctx, lg, CGPointMake(c.x - 16 * k, c.y - 16 * k), 2, CGPointMake(c.x, c.y), lr * 1.18, kCGGradientDrawsAfterEndLocation);
		CGGradientRelease(lg);
		/* Inner lens group ring */
		CGFloat gr = 32 * k;
		UIBezierPath *gRing = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - gr, c.y - gr, gr * 2, gr * 2)];
		gRing.lineWidth = 1.2;
		[[UIColor colorWithWhite:1 alpha:0.09] setStroke];
		[gRing stroke];
		/* Deep aperture pupil */
		CGFloat pr = 17 * k;
		[[UIColor colorWithRed:0.005 green:0.005 blue:0.008 alpha:0.98] setFill];
		[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - pr, c.y - pr, pr * 2, pr * 2)] fill];
		/* Subtle multi-element coating catchlights (neutral white/silver, no blue blob) */
		[[UIColor colorWithWhite:1 alpha:0.30] setFill];
		[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - 27 * k, c.y - 29 * k, 16 * k, 9 * k)] fill];
		[[UIColor colorWithWhite:0.84 alpha:0.16] setFill];
		[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x + 12 * k, c.y + 13 * k, 11 * k, 7 * k)] fill];
		CGContextRestoreGState(ctx);
	}
	CGColorSpaceRelease(rgb);
}

/* Lower capsule: ultrawide lens (left) + IR/laser/spectral sensor (right) with recessed bezel depth */
static void
draw_ultrawide_pill_module(CGContextRef ctx, CGRect pill, bool isLight)
{
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGFloat cr = pill.size.height * 0.5;

	/* Subtle inner chamfer rim around capsule (clean, no dark outer smudge) */
	UIBezierPath *recess = [UIBezierPath bezierPathWithRoundedRect:CGRectInset(pill, -1.6, -1.6) cornerRadius:cr + 1.6];
	recess.lineWidth = 1.6;
	[[UIColor colorWithWhite:(isLight ? 1.0 : 1.0) alpha:(isLight ? 0.32 : 0.08)] setStroke];
	[recess stroke];

	UIBezierPath *shell = [UIBezierPath bezierPathWithRoundedRect:pill cornerRadius:cr];
	CGContextSaveGState(ctx);
	CGContextAddPath(ctx, shell.CGPath);
	CGContextClip(ctx);
	CGFloat shComps[8] = { 0.055, 0.055, 0.062, 1.0,  0.015, 0.015, 0.018, 1.0 };
	CGFloat shLocs[2] = { 0.0, 1.0 };
	CGGradientRef shg = CGGradientCreateWithColorComponents(rgb, shComps, shLocs, 2);
	CGContextDrawLinearGradient(ctx, shg, CGPointMake(pill.origin.x, pill.origin.y), CGPointMake(pill.origin.x, pill.origin.y + pill.size.height), 0);
	CGGradientRelease(shg);
	CGContextRestoreGState(ctx);
	shell.lineWidth = 1.4;
	[[UIColor colorWithWhite:1.0 alpha:(isLight ? 0.24 : 0.14)] setStroke];
	[shell stroke];

	/* Left: ultrawide lens */
	CGPoint uc = CGPointMake(pill.origin.x + 54, pill.origin.y + cr);
	CGFloat urRing = 26, urBar = 20.5, urGlass = 14.5;
	[[UIColor colorWithRed:0.12 green:0.12 blue:0.13 alpha:1] setFill];
	[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(uc.x - urRing, uc.y - urRing, urRing * 2, urRing * 2)] fill];
	[[UIColor colorWithRed:0.018 green:0.018 blue:0.022 alpha:1] setFill];
	[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(uc.x - urBar, uc.y - urBar, urBar * 2, urBar * 2)] fill];
	UIBezierPath *uRim = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(uc.x - urBar, uc.y - urBar, urBar * 2, urBar * 2)];
	uRim.lineWidth = 1.1; [[UIColor colorWithWhite:1 alpha:0.14] setStroke]; [uRim stroke];

	CGContextSaveGState(ctx);
	CGContextAddEllipseInRect(ctx, CGRectMake(uc.x - urGlass, uc.y - urGlass, urGlass * 2, urGlass * 2));
	CGContextClip(ctx);
	CGFloat uComps[12] = { 0.22, 0.22, 0.24, 0.78,  0.055, 0.055, 0.062, 0.92,  0.008, 0.008, 0.010, 1.0 };
	CGFloat uLocs[3] = { 0.0, 0.48, 1.0 };
	CGGradientRef ug = CGGradientCreateWithColorComponents(rgb, uComps, uLocs, 3);
	CGContextDrawRadialGradient(ctx, ug, CGPointMake(uc.x - 4.5, uc.y - 4.5), 1, CGPointMake(uc.x, uc.y), urGlass * 1.15, kCGGradientDrawsAfterEndLocation);
	CGGradientRelease(ug);
	[[UIColor colorWithRed:0.006 green:0.006 blue:0.008 alpha:0.98] setFill];
	[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(uc.x - 5.5, uc.y - 5.5, 11, 11)] fill];
	[[UIColor colorWithWhite:1 alpha:0.32] setFill];
	[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(uc.x - 8, uc.y - 8.5, 5.5, 3.6)] fill];
	CGContextRestoreGState(ctx);

	/* Right: IR / laser AF / spectral sensor aperture */
	CGPoint sc = CGPointMake(pill.origin.x + pill.size.width - 52, pill.origin.y + cr);
	CGFloat srOut = 15.5, srIn = 9.5;
	[[UIColor colorWithRed:0.08 green:0.08 blue:0.09 alpha:1] setFill];
	[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(sc.x - srOut, sc.y - srOut, srOut * 2, srOut * 2)] fill];
	UIBezierPath *sRim = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(sc.x - srOut, sc.y - srOut, srOut * 2, srOut * 2)];
	sRim.lineWidth = 1.0; [[UIColor colorWithWhite:1 alpha:0.10] setStroke]; [sRim stroke];
	CGContextSaveGState(ctx);
	CGContextAddEllipseInRect(ctx, CGRectMake(sc.x - srIn, sc.y - srIn, srIn * 2, srIn * 2));
	CGContextClip(ctx);
	CGFloat sComps[8] = { 0.18, 0.18, 0.20, 0.65,  0.01, 0.01, 0.012, 1.0 };
	CGFloat sLocs[2] = { 0.0, 1.0 };
	CGGradientRef sg = CGGradientCreateWithColorComponents(rgb, sComps, sLocs, 2);
	CGContextDrawRadialGradient(ctx, sg, CGPointMake(sc.x - 2, sc.y - 2), 1, CGPointMake(sc.x, sc.y), srIn * 1.15, kCGGradientDrawsAfterEndLocation);
	CGGradientRelease(sg);
	CGContextRestoreGState(ctx);

	/* Crisp diagonal glass sheen across top half of capsule */
	CGContextSaveGState(ctx);
	CGContextAddPath(ctx, shell.CGPath); CGContextClip(ctx);
	CGFloat gComps[8] = { 1.0, 1.0, 1.0, 0.14,  1.0, 1.0, 1.0, 0.0 };
	CGFloat gLocs[2] = { 0.0, 1.0 };
	CGGradientRef gg = CGGradientCreateWithColorComponents(rgb, gComps, gLocs, 2);
	CGContextDrawLinearGradient(ctx, gg, CGPointMake(pill.origin.x, pill.origin.y), CGPointMake(pill.origin.x, pill.origin.y + pill.size.height * 0.48), 0);
	CGGradientRelease(gg);
	CGContextRestoreGState(ctx);

	CGColorSpaceRelease(rgb);
}

/* Circular dual-tone LED flash with recessed housing shadow and Fresnel rings */
static void
draw_led_flash_module(CGContextRef ctx, CGPoint c, CGFloat rOut, bool isLight)
{
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGFloat rIn = rOut - 2.6;

	/* Clean subtle metallic edge around flash (no dark halo ring) */
	UIBezierPath *bevel = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - rOut, c.y - rOut, rOut * 2, rOut * 2)];
	[[UIColor colorWithWhite:(isLight ? 0.78 : 0.42) alpha:0.35] setFill];
	[bevel fill];

	CGContextSaveGState(ctx);
	CGContextAddEllipseInRect(ctx, CGRectMake(c.x - rIn, c.y - rIn, rIn * 2, rIn * 2));
	CGContextClip(ctx);
	CGFloat fComps[12] = { 0.99, 0.99, 0.97, 1.0,  0.96, 0.90, 0.74, 1.0,  0.80, 0.72, 0.56, 1.0 };
	CGFloat fLocs[3] = { 0.0, 0.55, 1.0 };
	CGGradientRef fg = CGGradientCreateWithColorComponents(rgb, fComps, fLocs, 3);
	CGContextDrawLinearGradient(ctx, fg, CGPointMake(c.x - rIn, c.y - rIn), CGPointMake(c.x + rIn, c.y + rIn), 0);
	CGGradientRelease(fg);
	/* Concentric Fresnel lens rings */
	for (CGFloat rr = rIn * 0.80; rr >= rIn * 0.28; rr -= rIn * 0.24) {
		UIBezierPath *fr = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - rr, c.y - rr, rr * 2, rr * 2)];
		fr.lineWidth = 1.3;
		[[UIColor colorWithWhite:1.0 alpha:0.42] setStroke];
		[fr stroke];
	}
	/* Inner dome glow + subtle lower-right inner shadow */
	[[UIColor colorWithRed:1.0 green:0.97 blue:0.88 alpha:0.88] setFill];
	[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - rIn * 0.28, c.y - rIn * 0.28, rIn * 0.56, rIn * 0.56)] fill];
	CGFloat shComps[8] = { 0.0, 0.0, 0.0, 0.0,  0.0, 0.0, 0.0, 0.22 };
	CGFloat shLocs[2] = { 0.55, 1.0 };
	CGGradientRef shg = CGGradientCreateWithColorComponents(rgb, shComps, shLocs, 2);
	CGContextDrawRadialGradient(ctx, shg, CGPointMake(c.x - rIn * 0.15, c.y - rIn * 0.15), rIn * 0.4,
	    CGPointMake(c.x, c.y), rIn * 1.0, 0);
	CGGradientRelease(shg);
	[[UIColor colorWithWhite:1.0 alpha:0.48] setFill];
	[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x - rIn * 0.58, c.y - rIn * 0.60, rIn * 0.50, rIn * 0.30)] fill];
	CGContextRestoreGState(ctx);

	CGColorSpaceRelease(rgb);
}

/* Official-inspired finishes: black, white, cold smoky purple, forest green, amber orange. */
typedef struct {
	const char *id;
	CGFloat hi[3], mid[3], lo[3], rim[3], btn[3];
} hk_body_palette_t;

static const hk_body_palette_t k_body_palettes[] = {
	{ "black",  { 0.280, 0.286, 0.312 }, { 0.182, 0.188, 0.206 }, { 0.105, 0.109, 0.122 }, { 0.430, 0.440, 0.470 }, { 0.220, 0.225, 0.245 } },
	{ "white",  { 0.960, 0.963, 0.972 }, { 0.875, 0.884, 0.902 }, { 0.770, 0.782, 0.806 }, { 0.990, 0.992, 1.000 }, { 0.740, 0.752, 0.780 } },
	{ "purple", { 0.620, 0.600, 0.690 }, { 0.488, 0.466, 0.556 }, { 0.345, 0.326, 0.405 }, { 0.740, 0.722, 0.810 }, { 0.430, 0.410, 0.495 } },
	{ "green",  { 0.460, 0.555, 0.488 }, { 0.326, 0.412, 0.354 }, { 0.215, 0.280, 0.238 }, { 0.585, 0.675, 0.610 }, { 0.280, 0.355, 0.305 } },
	{ "orange", { 0.880, 0.640, 0.430 }, { 0.745, 0.505, 0.312 }, { 0.560, 0.360, 0.208 }, { 0.945, 0.755, 0.575 }, { 0.660, 0.440, 0.268 } },
};

static const char *
detect_hw_body_color(void)
{
	const char *keys[] = { "hw.product.color", "kern.board_color", "machdep.cpu.brand_color" };
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		char buf[32] = "";
		size_t sz = sizeof(buf) - 1;
		if (sysctlbyname(keys[i], buf, &sz, NULL, 0) == 0 && buf[0]) {
			if (strcasestr(buf, "white") || strcasestr(buf, "silver")) return "white";
			if (strcasestr(buf, "purple") || strcasestr(buf, "violet") || strcasestr(buf, "lavender")) return "purple";
			if (strcasestr(buf, "green") || strcasestr(buf, "forest")) return "green";
			if (strcasestr(buf, "orange") || strcasestr(buf, "amber") || strcasestr(buf, "gold")) return "orange";
			if (strcasestr(buf, "black")) return "black";
		}
	}
	return "black";
}

static const hk_body_palette_t *
current_body_palette(void)
{
	const char *want = g_opt.shot_color;
	if (!want[0] || strcmp(want, "auto") == 0) {
		want = detect_hw_body_color();
	}
	for (size_t i = 0; i < sizeof(k_body_palettes) / sizeof(k_body_palettes[0]); i++) {
		if (strcmp(k_body_palettes[i].id, want) == 0) {
			return &k_body_palettes[i];
		}
	}
	return &k_body_palettes[0];
}

/*
 * Native CoreGraphics Xiaomi 17 Pro Max phone-back mockup:
 *   - Transparent canvas, ZERO outer border drop shadow
 *   - Rich internal volume: curved matte back gradient, anodized inner chamfer, side-button highlights,
 *     recessed Deco well shadow, stepped glossy black glass sheen, optical multi-ring cameras
 */
static UIImage *
composite_phone_back(CGImageRef cleanFrame, bool whole)
{
	const hk_body_palette_t *pal = current_body_palette();
	const bool isLight = (strcmp(pal->id, "white") == 0);
	const int bodyW = 1200, bodyH = 2520, side = 42;
	const int W = bodyW + side * 2, H = whole ? (bodyH + side * 2) : 1240;
	uint32_t *buf = calloc((size_t)W * H, 4);
	if (!buf) { return [UIImage imageWithCGImage:cleanFrame]; }
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(buf, W, H, 8, W * 4, rgb, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
	if (!ctx) { CGColorSpaceRelease(rgb); free(buf); return [UIImage imageWithCGImage:cleanFrame]; }
	CGContextTranslateCTM(ctx, 0, H); CGContextScaleCTM(ctx, 1, -1);
	UIGraphicsPushContext(ctx);

	/* Transparent background — strictly ZERO outer border drop shadow */

	/* Side buttons (volume rocker & power button) with subtle metallic highlight & seam shadow */
	const CGRect btns[2] = { CGRectMake(side - 11, side + 588, 22, 324), CGRectMake(side - 11, side + 1008, 22, 164) };
	for (int bi = 0; bi < 2; bi++) {
		UIBezierPath *bp = [UIBezierPath bezierPathWithRoundedRect:btns[bi] cornerRadius:8];
		CGContextSaveGState(ctx);
		CGContextAddPath(ctx, bp.CGPath); CGContextClip(ctx);
		CGFloat btComps[12] = { pal->rim[0], pal->rim[1], pal->rim[2], 1.0,  pal->btn[0], pal->btn[1], pal->btn[2], 1.0,  pal->lo[0], pal->lo[1], pal->lo[2], 1.0 };
		CGFloat btLocs[3] = { 0.0, 0.42, 1.0 };
		CGGradientRef btg = CGGradientCreateWithColorComponents(rgb, btComps, btLocs, 3);
		CGContextDrawLinearGradient(ctx, btg, CGPointMake(btns[bi].origin.x, btns[bi].origin.y),
		    CGPointMake(btns[bi].origin.x + btns[bi].size.width, btns[bi].origin.y), 0);
		CGGradientRelease(btg);
		CGContextRestoreGState(ctx);
	}

	/* Body silhouette + curved 3D matte back glass (radial studio highlight + linear depth + inner edge shading) */
	CGRect bodyRect = CGRectMake(side, side, bodyW, bodyH);
	UIBezierPath *body = [UIBezierPath bezierPathWithRoundedRect:bodyRect cornerRadius:200];
	CGContextSaveGState(ctx);
	[body addClip];
	CGFloat backComps[12] = {
		pal->hi[0], pal->hi[1], pal->hi[2], 1.0,
		pal->mid[0], pal->mid[1], pal->mid[2], 1.0,
		pal->lo[0], pal->lo[1], pal->lo[2], 1.0,
	};
	CGFloat backLocs[3] = { 0.0, 0.52, 1.0 };
	CGGradientRef back = CGGradientCreateWithColorComponents(rgb, backComps, backLocs, 3);
	CGContextDrawLinearGradient(ctx, back, CGPointMake(side, side), CGPointMake(side + bodyW, side + bodyH), 0);
	CGGradientRelease(back);

	/* Soft matte back shading without radial glare or startRadius hole */
	/* Left/right curved edge darkening to give cylindrical volume (strictly INSIDE body clip) */
	CGFloat edgeComps[16] = {
		0.0, 0.0, 0.0, (isLight ? 0.14 : 0.24),
		0.0, 0.0, 0.0, 0.0,
		0.0, 0.0, 0.0, 0.0,
		0.0, 0.0, 0.0, (isLight ? 0.18 : 0.30),
	};
	CGFloat edgeLocs[4] = { 0.0, 0.08, 0.90, 1.0 };
	CGGradientRef eg = CGGradientCreateWithColorComponents(rgb, edgeComps, edgeLocs, 4);
	CGContextDrawLinearGradient(ctx, eg, CGPointMake(side, side), CGPointMake(side + bodyW, side), 0);
	CGGradientRelease(eg);

	/* Subtle top/bottom matte curvature (no harsh white glare band on colored glass) */
	CGFloat tbComps[16] = {
		1.0, 1.0, 1.0, (isLight ? 0.16 : 0.055),
		0.0, 0.0, 0.0, 0.0,
		0.0, 0.0, 0.0, 0.0,
		0.0, 0.0, 0.0, (isLight ? 0.14 : 0.26),
	};
	CGGradientRef tbg = CGGradientCreateWithColorComponents(rgb, tbComps, edgeLocs, 4);
	CGContextDrawLinearGradient(ctx, tbg, CGPointMake(side, side), CGPointMake(side, side + bodyH), 0);
	CGGradientRelease(tbg);

	/* Subtle inner chamfer rim line (no silver outer frame, no outer shadow) */
	UIBezierPath *innerRim = [UIBezierPath bezierPathWithRoundedRect:CGRectInset(bodyRect, 5, 5) cornerRadius:195];
	innerRim.lineWidth = 4.0;
	[[UIColor colorWithRed:pal->rim[0] green:pal->rim[1] blue:pal->rim[2] alpha:(isLight ? 0.45 : 0.24)] setStroke];
	[innerRim stroke];
	UIBezierPath *innerGroove = [UIBezierPath bezierPathWithRoundedRect:CGRectInset(bodyRect, 14, 14) cornerRadius:186];
	innerGroove.lineWidth = 3.0;
	[[UIColor colorWithWhite:0 alpha:(isLight ? 0.09 : 0.24)] setStroke];
	[innerGroove stroke];
	CGContextRestoreGState(ctx);

	/* Molded Deco shoulder step with crisp chamfered highlight (NO drop shadow onto ultrawide/flash below) */
	CGRect decoMid   = CGRectMake(side + 74, side + 74, 1052, 672);
	CGRect bezelRect = CGRectMake(side + 90, side + 90, 1020, 640);
	UIBezierPath *shoulder = [UIBezierPath bezierPathWithRoundedRect:decoMid cornerRadius:136];
	CGFloat shdComps[12] = { pal->rim[0], pal->rim[1], pal->rim[2], 1.0,  pal->mid[0], pal->mid[1], pal->mid[2], 1.0,  pal->lo[0], pal->lo[1], pal->lo[2], 1.0 };
	CGFloat shdLocs[3] = { 0.0, 0.50, 1.0 };
	CGGradientRef sdg = CGGradientCreateWithColorComponents(rgb, shdComps, shdLocs, 3);
	CGContextSaveGState(ctx);
	[shoulder addClip];
	CGContextDrawLinearGradient(ctx, sdg, CGPointMake(decoMid.origin.x, decoMid.origin.y),
	    CGPointMake(decoMid.origin.x, decoMid.origin.y + decoMid.size.height), 0);
	CGGradientRelease(sdg);
	/* Subtle upper-left metallic bevel lip and bottom-right dark chamfer INSIDE shoulder */
	UIBezierPath *shLip = [UIBezierPath bezierPathWithRoundedRect:CGRectInset(decoMid, 2.5, 2.5) cornerRadius:133.5];
	shLip.lineWidth = 3.5;
	[[UIColor colorWithWhite:1.0 alpha:(isLight ? 0.50 : 0.16)] setStroke];
	[shLip stroke];
	UIBezierPath *shIn = [UIBezierPath bezierPathWithRoundedRect:CGRectInset(decoMid, 12.0, 12.0) cornerRadius:124.0];
	shIn.lineWidth = 2.5;
	[[UIColor colorWithWhite:0.0 alpha:(isLight ? 0.14 : 0.32)] setStroke];
	[shIn stroke];
	CGContextRestoreGState(ctx);

	/* Dark recessed glossy black glass bezel around the Magic Back Screen */
	UIBezierPath *bezelPath = [UIBezierPath bezierPathWithRoundedRect:bezelRect cornerRadius:118];
	[[UIColor colorWithRed:0.018 green:0.018 blue:0.022 alpha:1] setFill];
	[bezelPath fill];
	bezelPath.lineWidth = 2.0;
	[[UIColor colorWithWhite:0 alpha:0.85] setStroke];
	[bezelPath stroke];

	/* Clipped 1:1 native 976x596 rear display area */
	const CGFloat scrX = side + 112, scrY = side + 112;
	CGRect scr = CGRectMake(scrX, scrY, SEEN_W, SEEN_H);
	UIBezierPath *scrPath = [UIBezierPath bezierPathWithRoundedRect:scr cornerRadius:96];
	CGContextSaveGState(ctx);
	CGContextAddPath(ctx, scrPath.CGPath); CGContextClip(ctx);
	CGContextTranslateCTM(ctx, scrX, scrY + SEEN_H); CGContextScaleCTM(ctx, 1, -1);
	CGContextDrawImage(ctx, CGRectMake(0, 0, SEEN_W, SEEN_H), cleanFrame);
	CGContextRestoreGState(ctx);

	/* Subtle glass sheen across upper Deco corner */
	CGContextSaveGState(ctx);
	CGContextAddPath(ctx, bezelPath.CGPath); CGContextClip(ctx);
	CGFloat glComps[8] = { 1.0, 1.0, 1.0, 0.09,  1.0, 1.0, 1.0, 0.0 };
	CGFloat glLocs[2] = { 0.0, 1.0 };
	CGGradientRef glg = CGGradientCreateWithColorComponents(rgb, glComps, glLocs, 2);
	CGContextDrawLinearGradient(ctx, glg, CGPointMake(bezelRect.origin.x, bezelRect.origin.y),
	    CGPointMake(bezelRect.origin.x + 260, bezelRect.origin.y + 340), 0);
	CGGradientRelease(glg);
	CGContextRestoreGState(ctx);

	/* Dual embedded optical camera modules with inner well depth */
	draw_camera_lens_module(ctx, CGPointMake(scrX + 164, scrY + 144), false, 120, 102);
	draw_camera_lens_module(ctx, CGPointMake(scrX + 164, scrY + 452), true, 120, 102);

	/* Lower ultrawide capsule (recessed) + dual-tone LED flash */
	CGRect pill = CGRectMake(side + 168, side + 836, 216, 80);
	draw_ultrawide_pill_module(ctx, pill, isLight);
	draw_led_flash_module(ctx, CGPointMake(side + 464, side + 876), 40, isLight);

	/* LEICA optical engraving */
	UIColor *inkMain = isLight ? [UIColor colorWithRed:0.22 green:0.23 blue:0.26 alpha:0.86]
	                           : [UIColor colorWithRed:0.96 green:0.97 blue:0.99 alpha:0.86];
	UIColor *inkSub  = isLight ? [UIColor colorWithRed:0.28 green:0.29 blue:0.32 alpha:0.62]
	                           : [UIColor colorWithRed:0.92 green:0.93 blue:0.96 alpha:0.58];
	CGFloat lx = side + 532;
	NSDictionary *leicaAttr = @{ NSFontAttributeName: [UIFont systemFontOfSize:31 weight:UIFontWeightMedium],
	                             NSForegroundColorAttributeName: inkMain, NSKernAttributeName: @3.0 };
	NSDictionary *sub1Attr  = @{ NSFontAttributeName: [UIFont systemFontOfSize:9.5 weight:UIFontWeightMedium],
	                             NSForegroundColorAttributeName: inkSub, NSKernAttributeName: @1.1 };
	NSDictionary *sub2Attr  = @{ NSFontAttributeName: [UIFont systemFontOfSize:8.5 weight:UIFontWeightRegular],
	                             NSForegroundColorAttributeName: inkSub, NSKernAttributeName: @0.35 };
	[@"LEICA" drawAtPoint:CGPointMake(lx, side + 840) withAttributes:leicaAttr];
	[@"VARIO-SUMMILUX" drawAtPoint:CGPointMake(lx + 1, side + 878) withAttributes:sub1Attr];
	[@"1:1.67-2.6/17-115 ASPH." drawAtPoint:CGPointMake(lx + 1, side + 891) withAttributes:sub2Attr];

	/* Centered xiaomi wordmark (whole-phone framing) */
	if (whole) {
		NSDictionary *miAttr = @{ NSFontAttributeName: [UIFont systemFontOfSize:58 weight:UIFontWeightRegular],
		                          NSForegroundColorAttributeName: inkMain, NSKernAttributeName: @4.5 };
		NSString *mi = @"xiaomi";
		CGSize msz = [mi sizeWithAttributes:miAttr];
		[mi drawAtPoint:CGPointMake(side + (bodyW - msz.width) * 0.5, side + 2050) withAttributes:miAttr];
	}

	UIGraphicsPopContext();
	CGImageRef ref = CGBitmapContextCreateImage(ctx);
	UIImage *res = ref ? [UIImage imageWithCGImage:ref] : [UIImage imageWithCGImage:cleanFrame];
	if (ref) { CGImageRelease(ref); }
	CGContextRelease(ctx); CGColorSpaceRelease(rgb); free(buf);
	return res;
}

/* the picture (released here), with the phone around it if so chosen, to DCIM and Photos */
static void
save_rear_image(CGImageRef cleanRef)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			UIImage *img = g_opt.shot_case ? composite_phone_back(cleanRef, g_opt.shot_whole) : [UIImage imageWithCGImage:cleanRef];
			CGImageRelease(cleanRef);

			NSDateFormatter *df = [NSDateFormatter new]; df.dateFormat = @"yyyyMMdd_HHmmss";
			NSString *fname = [NSString stringWithFormat:@"%s/REAR_%@.png", DCIM_DIR, [df stringFromDate:[NSDate date]]];
			mkdir(DCIM_DIR, 0755); chown(DCIM_DIR, 501, 501);
			NSData *png = UIImagePNGRepresentation(img);
			BOOL fileOk = png && [png writeToFile:fname atomically:YES];
			if (fileOk) { chown(fname.UTF8String, 501, 501); chmod(fname.UTF8String, 0644); }
			say("screenshot[v21]: dcim %s (%s, %lu B)", fileOk ? "saved" : "FAILED", fname.UTF8String, (unsigned long)png.length);

			void *ph = dlopen("/System/Library/Frameworks/Photos.framework/Photos", RTLD_NOW);
			Class libCls = ph ? NSClassFromString(@"PHPhotoLibrary") : nil;
			Class reqCls = ph ? NSClassFromString(@"PHAssetChangeRequest") : nil;
			if (!libCls || !reqCls) {
				/* Flash feedback only (no saved toast per user request) */
				return;
			}
			@try {
				id lib = ((id (*)(id, SEL))objc_msgSend)(libCls, NSSelectorFromString(@"sharedPhotoLibrary"));
				SEL statusSel = NSSelectorFromString(@"authorizationStatusForAccessLevel:");
				NSInteger st = [libCls respondsToSelector:statusSel]
				    ? ((NSInteger (*)(id, SEL, NSInteger))objc_msgSend)(libCls, statusSel, 1) : 3;
				say("screenshot: Photos auth=%ld", (long)st);
				NSURL *fileURL = fileOk ? [NSURL fileURLWithPath:fname] : nil;
				void (^doImport)(void) = ^{
					void (^changes)(void) = ^{
						SEL urlSel = NSSelectorFromString(@"creationRequestForAssetFromImageAtFileURL:");
						if (fileURL && [reqCls respondsToSelector:urlSel]) {
							((id (*)(id, SEL, id))objc_msgSend)(reqCls, urlSel, fileURL);
						} else {
							((id (*)(id, SEL, id))objc_msgSend)(reqCls, NSSelectorFromString(@"creationRequestForAssetFromImage:"), img);
						}
					};
					void (^done)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
						say("screenshot: PHPhotoLibrary %s (%ld %s)", ok ? "OK" : "FAILED", (long)err.code, err.localizedDescription.UTF8String ?: "");
						/* Flash feedback only (no "Saved to Photos" popup per user request) */
					};
					((void (*)(id, SEL, id, id))objc_msgSend)(lib, NSSelectorFromString(@"performChanges:completionHandler:"), changes, done);
				};
				SEL reqAuthSel = NSSelectorFromString(@"requestAuthorizationForAccessLevel:handler:");
				if (st == 0 && [libCls respondsToSelector:reqAuthSel]) {
					((void (*)(id, SEL, NSInteger, void (^)(NSInteger)))objc_msgSend)(libCls, reqAuthSel, 1, ^(NSInteger ns) {
						say("screenshot: Photos auth after req=%ld", (long)ns);
						doImport();
					});
				} else { doImport(); }
			} @catch (NSException *ex) {
				say("screenshot: PHPhotoLibrary exception: %s", ex.reason.UTF8String ?: "?");
			}
		}
	});
}

static void
save_rear_screenshot(NSString *screen, Telemetry t, int minutes, bool aod)
{
	uint32_t *shotBuf = calloc((size_t)SEEN_W * SEEN_H, 4);
	if (!shotBuf) { return; }
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef shotCtx = CGBitmapContextCreate(shotBuf, SEEN_W, SEEN_H, 8, SEEN_W * 4, rgb, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
	CGContextTranslateCTM(shotCtx, 0, SEEN_H); CGContextScaleCTM(shotCtx, 1, -1);
	bool was_flash = g_flash_active; g_flash_active = false;
	render_page_into(shotCtx, screen, t, minutes, aod, false);
	CGImageRef cleanRef = CGBitmapContextCreateImage(shotCtx);
	g_flash_active = was_flash;
	CGContextRelease(shotCtx); CGColorSpaceRelease(rgb); free(shotBuf);
	if (!cleanRef) { say("screenshot: CGBitmapContextCreateImage failed"); return; }

	/* Shutter flash feedback immediately on panel */
	g_flash_active = true;
	render_page_into(seen_ctx, screen, t, minutes, aod, false);
	rotate_into(seen_px, panel_px); flush_panel(panel_px);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 110 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		g_flash_active = false;
		g_force_redraw = true;
		refresh();
	});

	save_rear_image(cleanRef);
}

static void
apply_prefs(bool first)
{
	static struct timespec seen; struct stat st;
	bool have = stat(PREFS.UTF8String, &st) == 0;
	if (!first && (!have || (st.st_mtimespec.tv_sec == seen.tv_sec && st.st_mtimespec.tv_nsec == seen.tv_nsec))) { return; }
	if (have) { seen = st.st_mtimespec; }
	NSDictionary *p = have ? [NSDictionary dictionaryWithContentsOfFile:PREFS] : nil;
	NSNumber *on = p[@"power"], *v = p[@"brightness"];
	if ([v isKindOfClass:[NSNumber class]]) {
		g_pref_bright = 8 + (int)lroundf(4087.0f * v.floatValue * v.floatValue);
		g_last_front_bright = MIN(g_pref_bright, DAY_FALLBACK_CAP);
	}
	g_user_power = !([on isKindOfClass:[NSNumber class]] && !on.boolValue);
}

static void
apply_options(void)
{
	static struct timespec seen; struct stat st;
	if (stat(OPTIONS.UTF8String, &st) != 0 || (st.st_mtimespec.tv_sec == seen.tv_sec && st.st_mtimespec.tv_nsec == seen.tv_nsec)) { return; }
	seen = st.st_mtimespec;
	NSDictionary *o = [NSDictionary dictionaryWithContentsOfFile:OPTIONS];
	bool (^is)(NSString *, bool) = ^bool(NSString *key, bool otherwise) {
		NSNumber *v = o[key];
		return [v isKindOfClass:[NSNumber class]] ? v.boolValue : otherwise;
	};
	g_opt.music = is(@"music", true); g_opt.power = is(@"charging", true); g_opt.pomo = is(@"focus", true); g_opt.timer = is(@"timer", true);
	g_opt.aod = is(@"alwaysOn", true); g_opt.smart = is(@"smart", false);
	g_opt.shot = is(@"screenshot", true); g_opt.shot_case = is(@"screenshotCase", true); g_opt.shot_whole = is(@"screenshotWhole", false);
	g_opt.camera = is(@"camera", false); g_opt.auto_bright = is(@"autoBrightness", true); g_opt.sunlight = is(@"sunlight", false);
	/* Use new key 'legacyFrontAod' (default false) so stale 'frontAod=true' plists never mask native iOS AOD. */
	g_opt.front_aod = is(@"legacyFrontAod", false);
	g_opt.front_aod_battery = is(@"frontAodBattery", true);
	g_opt.front_aod_music = is(@"frontAodMusic", true);
	g_opt.front_aod_smart_off = is(@"frontAodSmartOff", true);
	g_opt.front_aod_style = [o[@"frontAodStyle"] isKindOfClass:[NSNumber class]] ? [o[@"frontAodStyle"] intValue] : 0;
	/* lakemonth 3a9d79a + 7e125bb: keep legacy mock overlay off and forward native AOD toggle + auto-off timer. */
	g_opt.front_aod = false;
	set_sysctl("hw.backlight.aod", 0);
	set_sysctl("hw.backlight.native_aod", is(@"nativeFrontAod", true) ? 1 : 0);
	int front_aod_tmo = [o[@"frontAodTimeout"] isKindOfClass:[NSNumber class]] ? [o[@"frontAodTimeout"] intValue] : 30;
	if (front_aod_tmo < 0) front_aod_tmo = 0;
	if (front_aod_tmo > 3600) front_aod_tmo = 3600;
	set_sysctl("hw.backlight.aod_timeout", front_aod_tmo);
	NSString *scol = [o[@"screenshotColor"] isKindOfClass:[NSString class]] ? o[@"screenshotColor"] : @"auto";
	strlcpy(g_opt.shot_color, scol.UTF8String ?: "auto", sizeof(g_opt.shot_color));
	say("options: pages %d%d%d%d always-on=%d smart=%d shot=%d%d%d(%s) auto=%d sun=%d", g_opt.music, g_opt.power, g_opt.pomo, g_opt.timer,
	    g_opt.aod, g_opt.smart, g_opt.shot, g_opt.shot_case, g_opt.shot_whole, g_opt.shot_color, g_opt.auto_bright, g_opt.sunlight);
}

/* ---- touch, pre-rendered idle neighbor cache, coalesced direct 2-pwrite pan ---- */

struct rear_touch { uint64_t time; uint32_t type, finger, x, y; };

static NSString *shown_screen, *chosen_screen;
static NSDate *paused_here, *power_splash_until, *last_touch_at, *rear_awake_until, *rear_unlocked_until;
static bool last_charging, last_front_on, rear_auto_asleep, g_force_aod; static int last_vbus_mv; static bool g_seen_first_tel;
static bool g_power_splash_active, g_splash_user_moved;
static bool g_panning, g_pan_ready, g_snapping;
static unsigned g_snap_gen, g_idle_cache_gen;
static NSString *g_pan_prev_screen, *g_pan_next_screen, *g_cache_curr_page;
static bool g_cache_prev_ok, g_cache_next_ok, g_idle_cache_pending;
static int g_pan_frames; static uint64_t g_pan_t0_ms, g_pan_write_us; static double g_last_prep_ms;

static void note_activity(const char *reason) {
	NSDate *now = [NSDate date]; last_touch_at = now;
	int to = idle_timeout_secs();
	rear_awake_until = (to > 0) ? [now dateByAddingTimeInterval:to] : [NSDate distantFuture];
	if (rear_auto_asleep) { rear_auto_asleep = false; say("wake: %s", reason); }
	if (g_user_power && face_gate() != 0 && reason != NULL && strcmp(reason, "front off") != 0 && strcmp(reason, "boot") != 0) {
		hw_wake_pulse();
	}
}
static bool is_front_on(void) { return sysctl_get("hw.backlight.power", 0) == 1; }
static bool is_front_locked(NSDate *now) {
	if (!is_front_on() || access(TOUCH_ALWAYS, F_OK) == 0) { return false; }
	return !rear_unlocked_until || [now timeIntervalSinceDate:rear_unlocked_until] >= 0;
}
static bool is_in_place_aod(NSDate *now) {
	int to = idle_timeout_secs();
	double aod_after = (to > 0) ? MAX(5.0, MIN(AOD_IDLE_SECS, (double)to)) : AOD_IDLE_SECS;
	return g_force_aod || is_front_locked(now) || (last_touch_at && [now timeIntervalSinceDate:last_touch_at] >= aod_after);
}
static NSArray<NSString *> *pages_list(void) {
	NSMutableArray<NSString *> *a = [NSMutableArray arrayWithObjects:@"clock", nil];
	bool keep_music = g_opt.music && ((has_song() && (playing || paused_here != nil)) || now_ms() < g_music_keep_until_ms || [chosen_screen isEqualToString:@"music"]);
	if (keep_music) { [a addObject:@"music"]; }
	if (g_opt.power) { [a addObject:@"power"]; }
	if (g_opt.pomo) { [a addObject:@"pomo"]; }
	if (g_opt.timer && (timer_state == 2 || (timer_state == 3 && timer_left() > 0))) { [a addObject:@"timer"]; }
	return a;
}
static void music_command(int command, const char *what, NSString *toast) {
	Boolean ok = send_command && send_command(command, NULL);
	say("touch: %s (cmd %d: %s)", what, command, ok ? "sent" : "refused");
	if (toast.length > 0) { show_toast(toast, 1.0); }
}
static void timer_toggle(void) {
	SEL by = NSSelectorFromString(@"timerByUpdatingWithState:"), update = NSSelectorFromString(@"updateTimer:");
	unsigned long long to = timer_state == 3 ? 2 : 3;
	if (!timer_obj || !timer_manager || ![timer_obj respondsToSelector:by] || ![timer_manager respondsToSelector:update]) { return; }
	id changed = ((id (*)(id, SEL, unsigned long long))objc_msgSend)(timer_obj, by, to);
	if (!changed) { return; }
	((id (*)(id, SEL, id))objc_msgSend)(timer_manager, update, changed);
	if (to == 2) { timer_remaining = timer_left(); }
	else { timer_fire = [NSDate dateWithTimeIntervalSinceNow:timer_remaining]; }
	timer_state = (int)to; timer_obj = changed;
}

static void
schedule_idle_neighbor_cache(NSString *curScreen, bool aod)
{
	if (aod || g_panning || g_snapping || !curScreen) { return; }
	NSArray<NSString *> *pages = pages_list();
	if (pages.count <= 1) { return; }
	NSUInteger i = [pages indexOfObject:curScreen]; if (i == NSNotFound) { i = 0; }
	NSString *prevS = pages[(i + pages.count - 1) % pages.count];
	NSString *nextS = pages[(i + 1) % pages.count];
	if (![curScreen isEqualToString:g_cache_curr_page] || ![prevS isEqualToString:g_pan_prev_screen] || ![nextS isEqualToString:g_pan_next_screen]) {
		g_cache_curr_page = curScreen; g_pan_prev_screen = prevS; g_pan_next_screen = nextS;
		g_cache_prev_ok = false; g_cache_next_ok = false; g_idle_cache_pending = false;
	}
	if ((g_cache_prev_ok && g_cache_next_ok) || g_idle_cache_pending) { return; }
	g_idle_cache_pending = true;
	unsigned gen = ++g_idle_cache_gen;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 90 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		if (gen != g_idle_cache_gen) { return; }
		if (g_panning || g_snapping || rear_auto_asleep || is_in_place_aod([NSDate date])) { g_idle_cache_pending = false; return; }
		Telemetry t = telemetry_now();
		int mins = (int)(((long)[[NSDate date] timeIntervalSince1970] / 60) % 25);
		if (!g_cache_prev_ok && g_pan_prev_screen) {
			render_page_into(scratch_ctx, g_pan_prev_screen, t, mins, false, false);
			rotate_into(scratch_px, pan_prev_rot);
			g_cache_prev_ok = true;
			/* Render next neighbor in a second idle slice so main queue stays responsive */
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 45 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
				if (gen != g_idle_cache_gen) { return; }
				g_idle_cache_pending = false;
				if (g_panning || g_snapping || rear_auto_asleep || is_in_place_aod([NSDate date])) { return; }
				if (!g_cache_next_ok && g_pan_next_screen) {
					Telemetry t2 = telemetry_now();
					int m2 = (int)(((long)[[NSDate date] timeIntervalSince1970] / 60) % 25);
					render_page_into(scratch_ctx, g_pan_next_screen, t2, m2, false, false);
					rotate_into(scratch_px, pan_next_rot);
					g_cache_next_ok = true;
				}
			});
		} else {
			g_idle_cache_pending = false;
			if (!g_cache_next_ok && g_pan_next_screen) {
				render_page_into(scratch_ctx, g_pan_next_screen, t, mins, false, false);
				rotate_into(scratch_px, pan_next_rot);
				g_cache_next_ok = true;
			}
		}
	});
}

static void
prepare_pan_buffers(void)
{
	uint64_t t0 = mach_absolute_time();
	static mach_timebase_info_data_t tb; if (tb.denom == 0) { mach_timebase_info(&tb); }
	NSArray<NSString *> *pages = pages_list();
	if (pages.count <= 1 || !shown_screen) { g_pan_ready = false; return; }
	NSUInteger i = [pages indexOfObject:shown_screen]; if (i == NSNotFound) { i = 0; }
	NSString *prevS = pages[(i + pages.count - 1) % pages.count];
	NSString *nextS = pages[(i + 1) % pages.count];
	/* Current page is ALREADY pre-rotated in pan_curr_rot on every refresh()! */
	Telemetry t = telemetry_now();
	int minutes = (int)(((long)[[NSDate date] timeIntervalSince1970] / 60) % 25);
	if (![shown_screen isEqualToString:g_cache_curr_page]) {
		render_page_into(scratch_ctx, shown_screen, t, minutes, false, false);
		rotate_into(scratch_px, pan_curr_rot);
		g_cache_curr_page = shown_screen;
		g_cache_prev_ok = g_cache_next_ok = false;
	}
	if (!g_cache_prev_ok || ![prevS isEqualToString:g_pan_prev_screen]) {
		g_pan_prev_screen = prevS;
		render_page_into(scratch_ctx, prevS, t, minutes, false, false);
		rotate_into(scratch_px, pan_prev_rot);
		g_cache_prev_ok = true;
	}
	if (!g_cache_next_ok || ![nextS isEqualToString:g_pan_next_screen]) {
		g_pan_next_screen = nextS;
		render_page_into(scratch_ctx, nextS, t, minutes, false, false);
		rotate_into(scratch_px, pan_next_rot);
		g_cache_next_ok = true;
	}
	g_pan_ready = true;
	g_last_prep_ms = (double)((mach_absolute_time() - t0) * tb.numer / tb.denom) / 1000000.0;
}

static void
snap_finish(double start_dx, double target_dx, NSString *commit_page)
{
	unsigned gen = ++g_snap_gen; g_snapping = true;
	static mach_timebase_info_data_t tb; if (tb.denom == 0) { mach_timebase_info(&tb); }
	uint64_t t_start = mach_absolute_time(); double delta = target_dx - start_dx;
	dispatch_source_t st = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(st, dispatch_time(DISPATCH_TIME_NOW, 0), FRAME_NS, 1 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(st, ^{
		if (gen != g_snap_gen) { dispatch_source_cancel(st); return; }
		double ms = (double)((mach_absolute_time() - t_start) * tb.numer / tb.denom) / 1000000.0;
		double p = MIN(1.0, ms / SNAP_MS);
		double cur = start_dx + delta * (1.0 - (1.0 - p) * (1.0 - p) * (1.0 - p));
		uint64_t wt0 = mach_absolute_time();
		present_pan_direct(pan_curr_rot, cur < 0 ? pan_next_rot : pan_prev_rot, MIN(SEEN_W, (int)lround(fabs(cur))), cur < 0);
		g_pan_write_us += (mach_absolute_time() - wt0) * tb.numer / tb.denom / 1000ULL;
		g_pan_frames++;
		if (p >= 1.0) {
			dispatch_source_cancel(st); g_snapping = false;
			uint64_t total_ms = MAX(1ULL, now_ms() - g_pan_t0_ms);
			double avg_ms = g_pan_frames > 0 ? (double)g_pan_write_us / (1000.0 * g_pan_frames) : 0;
			say("pan: %s->%s frames=%d fps=%.1f write=%.2fms prep=%.2fms",
			    shown_screen.UTF8String ?: "?", (commit_page ?: shown_screen).UTF8String ?: "?",
			    g_pan_frames, g_pan_frames * 1000.0 / total_ms, avg_ms, g_last_prep_ms);
			if (commit_page) {
				chosen_screen = commit_page;
				shown_screen = commit_page;
				if (g_power_splash_active) { g_splash_user_moved = true; }
				g_cache_curr_page = nil; g_cache_prev_ok = g_cache_next_ok = false;
			}
			refresh();
		}
	});
	dispatch_resume(st);
}

static void
on_tap(int x, int y)
{
	CGPoint pt = CGPointMake(x, y);
	if ([shown_screen isEqualToString:@"clock"]) { return; }
	if ([shown_screen isEqualToString:@"music"]) {
		/* ALWAYS keep user pinned on music page; NO toast popups; bottom 3 zones control playback instantly! */
		chosen_screen = @"music";
		if (g_power_splash_active) { g_splash_user_moved = true; }
		if (y < 442 && has_song()) { return; } /* upper lyric zone reserved for double-tap AOD */
		if (!has_song()) { music_command(2, "tap: play idle", nil); g_music_cmd_until_ms = now_ms() + 1500; return; }
		if (CGRectContainsPoint(btn_prev(), pt)) {
			g_btn_prev_ms = now_ms();
			g_title_burst_until_ms = g_btn_prev_ms + 320;
			g_music_keep_until_ms = g_btn_prev_ms + 8000;
			g_music_cmd_until_ms = g_btn_prev_ms + 2000;
			music_command(5, "btn: prev", nil);
			return;
		}
		if (CGRectContainsPoint(btn_next(), pt)) {
			g_btn_next_ms = now_ms();
			g_title_burst_until_ms = g_btn_next_ms + 320;
			g_music_keep_until_ms = g_btn_next_ms + 8000;
			g_music_cmd_until_ms = g_btn_next_ms + 2000;
			music_command(4, "btn: next", nil);
			return;
		}
		if (CGRectContainsPoint(btn_play(), pt) || y >= 442) {
			bool was = playing;
			g_btn_play_ms = now_ms();
			g_title_burst_until_ms = g_btn_play_ms + 320;
			g_music_keep_until_ms = g_btn_play_ms + 8000;
			music_command(2, was ? "tap: pause" : "tap: play", nil);
			playing = !was;
			g_music_cmd_until_ms = g_btn_play_ms + 1500;
			g_base_elapsed = live_elapsed(); g_base_time = [NSDate date];
			paused_here = was ? [NSDate date] : nil;
		}
		return;
	}
	if ([shown_screen isEqualToString:@"pomo"]) {
		bool active_local = pomo_running || (!pomo_done && pomo_remaining_s < pomo_preset_s - 0.5);
		if (active_local) {
			if (CGRectContainsPoint(CGRectInset(btn_dual_top(), -10, -8), pt) || x < 664) {
				if (pomo_running) { pomo_remaining_s = pomo_left_now(); pomo_running = false; pomo_end_at = nil; }
				else { pomo_end_at = [NSDate dateWithTimeIntervalSinceNow:pomo_remaining_s]; pomo_running = true; }
				return;
			}
			if (CGRectContainsPoint(CGRectInset(btn_dual_bot(), -10, -8), pt)) {
				pomo_running = false; pomo_done = false; pomo_end_at = nil; pomo_remaining_s = pomo_preset_s;
				if (pomo_synced_to_clock) { clock_sync_remove_timer(); }
				return;
			}
			return;
		}
		const int mins[3] = { 5, 15, 25 };
		for (int i = 0; i < 3; i++) {
			if (CGRectContainsPoint(CGRectInset(btn_pomo_preset(i), -10, -8), pt)) {
				pomo_preset_s = mins[i] * 60; pomo_remaining_s = pomo_preset_s; pomo_done = false;
				return;
			}
		}
		if (x >= 664) { return; } /* right gap between preset pills shouldn't start timer */
		if (pomo_done) { pomo_done = false; pomo_remaining_s = pomo_preset_s; return; }
		/* NO toast popup on start per user request! */
		if (clock_sync_start_timer(pomo_remaining_s, L(@"Focus", @"专注番茄钟"))) { chosen_screen = @"timer"; }
		else { pomo_end_at = [NSDate dateWithTimeIntervalSinceNow:pomo_remaining_s]; pomo_running = true; }
		return;
	}
	if ([shown_screen isEqualToString:@"timer"]) {
		if (CGRectContainsPoint(CGRectInset(btn_dual_top(), -10, -8), pt) || x < 664) { timer_toggle(); }
		else if (CGRectContainsPoint(CGRectInset(btn_dual_bot(), -10, -8), pt)) {
			clock_sync_remove_timer(); pomo_running = false; pomo_done = false; pomo_end_at = nil; pomo_remaining_s = pomo_preset_s;
			chosen_screen = @"pomo";
		}
	}
}

#include "reard_camera.h"

static void
touch_record(struct rear_touch t)
{
	static mach_timebase_info_data_t tb;
	static uint32_t down_mask, finger;
	static double f_sy[4], f_ly[4]; static bool f_on[4];
	static bool tracking, spoilt, horiz_pan, shot_fired;
	static double sx, sy, lx, ly; static uint64_t t0, last_tap_ms;

	if (rc_touch(t)) { return; }
	if (tb.denom == 0) { mach_timebase_info(&tb); }
	uint64_t ms = t.time * tb.numer / tb.denom / 1000000;
	double x = t.x * (double)SEEN_W / 65535.0;
	double y = t.y * (double)SEEN_H / 65535.0;

	if (t.finger < 4) {
		if (t.type == 1) { f_on[t.finger] = true; f_sy[t.finger] = f_ly[t.finger] = y; }
		else if (t.type == 2) { f_ly[t.finger] = y; }
		else if (t.type == 3) { f_on[t.finger] = false; }
	}
	int active_cnt = 0; double dy_sum = 0;
	for (int i = 0; i < 4; i++) { if (f_on[i]) { active_cnt++; dy_sum += (f_ly[i] - f_sy[i]); } }
	if (g_opt.shot && active_cnt >= 3 && !shot_fired && (dy_sum / active_cnt) >= 95.0) {
		shot_fired = true; g_panning = false; horiz_pan = false;
		Telemetry tel = telemetry_now();
		int mins = (int)(((long)[[NSDate date] timeIntervalSince1970] / 60) % 25);
		save_rear_screenshot(shown_screen ?: @"clock", tel, mins, is_in_place_aod([NSDate date]));
		return;
	}

	static uint64_t last_down_ms;
	static double last_wake_x, last_wake_y;
	static uint64_t last_pan_draw_ms;
	static int dtap_diag;

	if (t.type == 1) {
		/* Self-heal stuck finger bits (missed UP event) AND allow rapid double-tap rollover
		 * without poisoning the second tap! Only true horizontal drag blocks takeover. */
		if (tracking) {
			if (ms - last_down_ms > 1200) {
				down_mask = 0; shot_fired = false; horiz_pan = false; g_panning = false;
			} else if (horiz_pan || active_cnt >= 3) {
				spoilt = true; g_panning = false; horiz_pan = false; return;
			}
			/* Rapid second-tap takeover before previous UP arrived */
			tracking = false; spoilt = false;
		}
		last_down_ms = ms;
		static int touch_said;
		if (touch_said < 12) { touch_said++; say("touch: down #%d f=%u at %.0f,%.0f (screen=%s aod=%d sleep=%d)", touch_said, t.finger, x, y, shown_screen.UTF8String ?: "?", is_in_place_aod([NSDate date]), rear_auto_asleep); }
		if (t.finger < 32) { down_mask |= 1u << t.finger; }
		if (down_mask == (1u << t.finger)) { shot_fired = false; }
		tracking = true; horiz_pan = false; g_pan_ready = false;
		bool in_sleep_or_aod = rear_auto_asleep || is_in_place_aod([NSDate date]);
		spoilt = !g_user_power || (!in_sleep_or_aod && x < (CAMERA_W - 24)) || (in_sleep_or_aod && x < 180);
		if (spoilt && dtap_diag < 20) { dtap_diag++; say("touch: spoilt x=%.0f sleep_aod=%d pwr=%d", x, in_sleep_or_aod, g_user_power); }
		finger = t.finger; sx = lx = x; sy = ly = y; t0 = ms;
		g_snap_gen++; g_snapping = false; g_idle_cache_gen++; g_idle_cache_pending = false;
		return;
	}
	if (t.type == 2) {
		if (!tracking || t.finger != finger || spoilt || shot_fired) { return; }
		lx = x; ly = y; double dx = lx - sx, dy = ly - sy;
		if (!horiz_pan && !rear_auto_asleep && !is_in_place_aod([NSDate date]) && fabs(dx) >= 12 && fabs(dx) > fabs(dy) * 1.15) {
			if (!g_pan_ready) {
				prepare_pan_buffers();
				g_pan_frames = 0; g_pan_write_us = 0; g_pan_t0_ms = now_ms();
				last_pan_draw_ms = 0;
			}
			if (g_pan_ready) { horiz_pan = true; g_panning = true; }
		}
		if (horiz_pan && g_pan_ready) {
			uint64_t pnow = now_ms();
			if (last_pan_draw_ms == 0 || pnow - last_pan_draw_ms >= 7) {
				last_pan_draw_ms = pnow;
				uint64_t wt0 = mach_absolute_time();
				present_pan_direct(pan_curr_rot, dx < 0 ? pan_next_rot : pan_prev_rot, MIN(SEEN_W, (int)lround(fabs(dx))), dx < 0);
				g_pan_write_us += (mach_absolute_time() - wt0) * tb.numer / tb.denom / 1000ULL;
				g_pan_frames++;
			}
		}
		return;
	}
	if (t.type != 3) { return; }
	if (t.finger < 32) { down_mask &= ~(1u << t.finger); }
	if (!tracking || t.finger != finger) { return; }
	lx = x; ly = y; tracking = false;
	if (shot_fired) { g_panning = false; horiz_pan = false; g_pan_ready = false; return; }
	if (spoilt) { g_panning = false; horiz_pan = false; g_pan_ready = false; return; }

	NSDate *now = [NSDate date]; double dx = lx - sx, dy = ly - sy; uint64_t held = ms - t0;

	static uint64_t last_awake_tap_ms; static double last_awake_x, last_awake_y;
	if (rear_auto_asleep || is_in_place_aod(now)) {
		/* Wide blind-friendly double-tap wake: 720 ms window, 105 px drag tolerance, 180 px radius, 700 ms hold */
		if (fabs(dx) > 105 || fabs(dy) > 105 || held > 700) {
			if (dtap_diag < 20) { dtap_diag++; say("dtap wake skip: dx=%.0f dy=%.0f held=%llu", dx, dy, (unsigned long long)held); }
			return;
		}
		uint64_t gap = (last_tap_ms != 0 && ms >= last_tap_ms) ? (ms - last_tap_ms) : 0;
		double dist = hypot(sx - last_wake_x, sy - last_wake_y);
		if (last_tap_ms != 0 && gap >= 40 && gap <= 720 && dist <= 180) {
			if (ms < g_aod_toggle_cooldown_ms) { last_tap_ms = 0; return; }
			last_tap_ms = 0; g_force_aod = false; last_awake_tap_ms = 0;
			g_aod_toggle_cooldown_ms = ms + 320;
			if (dtap_diag < 20) { dtap_diag++; say("dtap wake OK: gap=%llu dist=%.0f", (unsigned long long)gap, dist); }
			if (is_front_on() && access(TOUCH_ALWAYS, F_OK) != 0) { rear_unlocked_until = [now dateByAddingTimeInterval:UNLOCK_SECS]; }
			note_activity("double-tap wake"); refresh();
		} else {
			if (last_tap_ms != 0 && dtap_diag < 20) {
				dtap_diag++;
				say("dtap wake miss: gap=%llu dist=%.0f at %.0f,%.0f", (unsigned long long)gap, dist, sx, sy);
			}
			last_tap_ms = ms; last_wake_x = sx; last_wake_y = sy;
		}
		return;
	}
	note_activity("touch");
	if (is_front_on() && access(TOUCH_ALWAYS, F_OK) != 0) { rear_unlocked_until = [now dateByAddingTimeInterval:UNLOCK_SECS]; }

	if (horiz_pan && g_pan_ready) {
		last_awake_tap_ms = 0;
		g_panning = false; horiz_pan = false; g_pan_ready = false;
		double vel = held > 0 ? dx / (double)held : 0;
		if (dx <= -95 || vel <= -0.40) { snap_finish(dx, -SEEN_W, g_pan_next_screen); }
		else if (dx >= 95 || vel >= 0.40) { snap_finish(dx, +SEEN_W, g_pan_prev_screen); }
		else { snap_finish(dx, 0, nil); }
		return;
	}
	g_panning = false; horiz_pan = false; g_pan_ready = false;
	if (fabs(dx) <= 75 && fabs(dy) <= 75 && held <= 600) {
		/* Precise button exclusion so blank margins on EVERY page reliably double-tap into AOD! */
		bool is_btn = false;
		CGPoint tp = CGPointMake(sx, sy);
		if ([shown_screen isEqualToString:@"music"]) {
			is_btn = has_song() ? (sy >= 442) : CGRectContainsPoint(CGRectMake(USE_CX - 90, 310, 180, 140), tp);
		} else if ([shown_screen isEqualToString:@"pomo"]) {
			bool act = pomo_running || (!pomo_done && pomo_remaining_s < pomo_preset_s - 0.5);
			bool in_ring = (hypot(sx - POMO_CX, sy - POMO_CY) <= POMO_R + 6);
			bool in_right = act
			    ? (CGRectContainsPoint(btn_dual_top(), tp) || CGRectContainsPoint(btn_dual_bot(), tp))
			    : (CGRectContainsPoint(btn_pomo_preset(0), tp) || CGRectContainsPoint(btn_pomo_preset(1), tp) || CGRectContainsPoint(btn_pomo_preset(2), tp));
			is_btn = in_ring || in_right;
		} else if ([shown_screen isEqualToString:@"timer"]) {
			bool in_ring = (hypot(sx - POMO_CX, sy - POMO_CY) <= POMO_R + 6);
			bool in_right = (CGRectContainsPoint(btn_dual_top(), tp) || CGRectContainsPoint(btn_dual_bot(), tp));
			is_btn = in_ring || in_right;
		}
		uint64_t agap = (last_awake_tap_ms != 0 && ms >= last_awake_tap_ms) ? (ms - last_awake_tap_ms) : 0;
		double adist = hypot(sx - last_awake_x, sy - last_awake_y);
		if (!is_btn && last_awake_tap_ms != 0 && agap >= 40 && agap <= 650 && adist <= 160) {
			if (ms < g_aod_toggle_cooldown_ms) { last_awake_tap_ms = 0; return; }
			last_awake_tap_ms = 0; last_tap_ms = 0; g_force_aod = true;
			g_aod_toggle_cooldown_ms = ms + 350;
			say("dtap aod OK (screen=%s gap=%llu dist=%.0f)", shown_screen.UTF8String ?: "?", (unsigned long long)agap, adist);
			refresh();
			return;
		}
		if (!is_btn && last_awake_tap_ms != 0 && dtap_diag < 20) {
			dtap_diag++;
			say("dtap aod miss: gap=%llu dist=%.0f at %.0f,%.0f screen=%s", (unsigned long long)agap, adist, sx, sy, shown_screen.UTF8String ?: "?");
		} else if (is_btn && dtap_diag < 20) {
			dtap_diag++;
			say("dtap aod btn: at %.0f,%.0f screen=%s", sx, sy, shown_screen.UTF8String ?: "?");
		}
		last_awake_tap_ms = is_btn ? 0 : ms; last_awake_x = sx; last_awake_y = sy;
		on_tap((int)sx, (int)sy); refresh();
	} else if (dtap_diag < 20) {
		dtap_diag++;
		say("dtap aod skip: dx=%.0f dy=%.0f held=%llu", dx, dy, (unsigned long long)held);
	}
}

static void
touch_start(void)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
		int fd = -1;
		for (int tries = 0; (fd = open("/dev/hakios-rear-touch", O_RDONLY)) < 0; tries++) {
			if (tries == 30) { say("touch: no /dev/hakios-rear-touch (%s)", strerror(errno)); return; }
			sleep(2);
		}
		say("touch: reading the rear screen's fingers (coalesced MOVE)");
		for (;;) {
			struct rear_touch buf[32];
			ssize_t n = read(fd, buf, sizeof(buf));
			if (n < 0) { if (errno == EINTR) { continue; } return; }
			ssize_t cnt = n / (ssize_t)sizeof(buf[0]);
			/* Coalesce consecutive MOVE events per finger inside each read batch to eliminate queue lag! */
			bool has_move[4] = { false, false, false, false };
			struct rear_touch last_move[4];
			for (ssize_t i = 0; i < cnt; i++) {
				struct rear_touch ev = buf[i];
				if (ev.type == 2 && ev.finger < 4) {
					has_move[ev.finger] = true;
					last_move[ev.finger] = ev;
				} else {
					/* Flush any pending latest MOVE before DOWN/UP to keep ordering exact */
					if (ev.finger < 4 && has_move[ev.finger]) {
						struct rear_touch mv = last_move[ev.finger];
						has_move[ev.finger] = false;
						dispatch_async(dispatch_get_main_queue(), ^{ touch_record(mv); });
					}
					dispatch_async(dispatch_get_main_queue(), ^{ touch_record(ev); });
				}
			}
			for (int f = 0; f < 4; f++) {
				if (has_move[f]) {
					struct rear_touch mv = last_move[f];
					dispatch_async(dispatch_get_main_queue(), ^{ touch_record(mv); });
				}
			}
		}
	});
}

/* ---- Front-screen Always-On Display (600x1304 BGRA -> /dev/hakios-aod) ---- */
#define FAOD_W 600
#define FAOD_H 1304
#define FAOD_BYTES ((size_t)FAOD_W * FAOD_H * 4)

static void
front_aod_render_and_push(const Telemetry *t, NSDate *now)
{
	static int fd = -2;
	static uint32_t *buf;
	if (fd == -2) {
		fd = open("/dev/hakios-aod", O_WRONLY | O_CLOEXEC);
		if (fd < 0) {
			say("front-aod: /dev/hakios-aod unavailable (%s)", strerror(errno));
			return;
		}
	}
	if (fd < 0) { return; }
	if (!buf) {
		buf = calloc((size_t)FAOD_W * FAOD_H, 4);
		if (!buf) { return; }
	}
	memset(buf, 0, FAOD_BYTES);
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef ctx = CGBitmapContextCreate(buf, FAOD_W, FAOD_H, 8, FAOD_W * 4, rgb,
	    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
	if (!ctx) { CGColorSpaceRelease(rgb); return; }
	CGContextTranslateCTM(ctx, 0, FAOD_H);
	CGContextScaleCTM(ctx, 1, -1);
	UIGraphicsPushContext(ctx);

	NSCalendar *cal = [NSCalendar currentCalendar];
	NSDateComponents *dc = [cal components:(NSCalendarUnitHour | NSCalendarUnitMinute | NSCalendarUnitMonth | NSCalendarUnitDay | NSCalendarUnitWeekday) fromDate:now];
	int step = (int)(dc.hour * 60 + dc.minute);
	CGFloat dx = (CGFloat)((step % 7) - 3) * 3.0;
	CGFloat dy = (CGFloat)(((step / 3) % 7) - 3) * 4.0;

	/* iOS-native OLED Always-On Display: pure deep black canvas with faint midnight zenith depth */
	CGFloat bgComps[12] = {
		0.035, 0.045, 0.075, 1.0,
		0.010, 0.013, 0.024, 1.0,
		0.0, 0.0, 0.0, 1.0,
	};
	CGFloat bgLocs[3] = { 0.0, 0.42, 1.0 };
	CGGradientRef bg = CGGradientCreateWithColorComponents(rgb, bgComps, bgLocs, 3);
	CGContextDrawRadialGradient(ctx, bg, CGPointMake(FAOD_W * 0.5, FAOD_H * 0.22), 0.0,
	    CGPointMake(FAOD_W * 0.5, FAOD_H * 0.22), FAOD_H * 0.58, kCGGradientDrawsBeforeStartLocation);
	CGGradientRelease(bg);

	static NSDateFormatter *dateFmt;
	if (!dateFmt) {
		dateFmt = [NSDateFormatter new];
		dateFmt.dateFormat = @"M月d日 EEEE";
		dateFmt.locale = [NSLocale localeWithLocaleIdentifier:@"zh_CN"];
	}
	NSString *dateStr = [dateFmt stringFromDate:now] ?: @"";
	UIColor *inkMain = [UIColor colorWithRed:0.97 green:0.98 blue:1.00 alpha:0.98];
	UIColor *inkSub  = [UIColor colorWithRed:0.84 green:0.87 blue:0.92 alpha:0.88];

	if (g_opt.front_aod_style == 1) {
		NSString *hh = [NSString stringWithFormat:@"%02ld", (long)dc.hour];
		NSString *mm = [NSString stringWithFormat:@"%02ld", (long)dc.minute];
		NSDictionary *dAttr = @{ NSFontAttributeName: [UIFont systemFontOfSize:30 weight:UIFontWeightSemibold],
		                         NSForegroundColorAttributeName: inkSub, NSKernAttributeName: @0.6 };
		CGSize dsz = [dateStr sizeWithAttributes:dAttr];
		[dateStr drawAtPoint:CGPointMake((FAOD_W - dsz.width) * 0.5 + dx, 146 + dy) withAttributes:dAttr];
		UIFont *tFont = [UIFont monospacedDigitSystemFontOfSize:210 weight:UIFontWeightSemibold];
		NSDictionary *tAttr = @{ NSFontAttributeName: tFont, NSForegroundColorAttributeName: inkMain, NSKernAttributeName: @-2.0 };
		CGSize hsz = [hh sizeWithAttributes:tAttr], msz = [mm sizeWithAttributes:tAttr];
		[hh drawAtPoint:CGPointMake((FAOD_W - hsz.width) * 0.5 + dx, 186 + dy) withAttributes:tAttr];
		[mm drawAtPoint:CGPointMake((FAOD_W - msz.width) * 0.5 + dx, 378 + dy) withAttributes:tAttr];
	} else {
		NSString *tm = [NSString stringWithFormat:@"%02ld:%02ld", (long)dc.hour, (long)dc.minute];
		NSDictionary *dAttr = @{ NSFontAttributeName: [UIFont systemFontOfSize:31 weight:UIFontWeightSemibold],
		                         NSForegroundColorAttributeName: inkSub, NSKernAttributeName: @0.6 };
		CGSize dsz = [dateStr sizeWithAttributes:dAttr];
		[dateStr drawAtPoint:CGPointMake((FAOD_W - dsz.width) * 0.5 + dx, 178 + dy) withAttributes:dAttr];
		UIFont *tFont = [UIFont monospacedDigitSystemFontOfSize:172 weight:UIFontWeightSemibold];
		NSDictionary *tAttr = @{ NSFontAttributeName: tFont, NSForegroundColorAttributeName: inkMain, NSKernAttributeName: @-2.5 };
		CGSize tsz = [tm sizeWithAttributes:tAttr];
		[tm drawAtPoint:CGPointMake((FAOD_W - tsz.width) * 0.5 + dx, 218 + dy) withAttributes:tAttr];
	}

	/* iOS-native circular battery ring lockscreen widget */
	if (g_opt.front_aod_battery && t->level >= 0) {
		CGFloat wy = (g_opt.front_aod_style == 1 ? 656 : 464) + dy;
		CGFloat wr = 38.0;
		CGPoint wc = CGPointMake(FAOD_W * 0.5 + dx, wy);
		CGFloat pct = MAX(0.0, MIN(1.0, (CGFloat)t->level / 100.0));
		UIColor *ringCol = t->charging ? [UIColor colorWithRed:0.28 green:0.90 blue:0.46 alpha:0.96]
		                 : (t->level <= 20 ? [UIColor colorWithRed:1.0 green:0.32 blue:0.28 alpha:0.96] : inkMain);
		UIBezierPath *track = [UIBezierPath bezierPathWithArcCenter:wc radius:wr startAngle:0 endAngle:(CGFloat)(M_PI * 2.0) clockwise:YES];
		track.lineWidth = 6.0;
		[[UIColor colorWithWhite:1.0 alpha:0.18] setStroke];
		[track stroke];
		UIBezierPath *arc = [UIBezierPath bezierPathWithArcCenter:wc radius:wr startAngle:(CGFloat)(-M_PI_2)
		    endAngle:(CGFloat)(-M_PI_2 + M_PI * 2.0 * pct) clockwise:YES];
		arc.lineWidth = 6.0;
		arc.lineCapStyle = kCGLineCapRound;
		[ringCol setStroke];
		[arc stroke];
		NSString *btxt = [NSString stringWithFormat:@"%d", t->level];
		NSDictionary *bAttr = @{ NSFontAttributeName: [UIFont monospacedDigitSystemFontOfSize:24 weight:UIFontWeightBold], NSForegroundColorAttributeName: inkMain };
		CGSize bsz = [btxt sizeWithAttributes:bAttr];
		[btxt drawAtPoint:CGPointMake(wc.x - bsz.width * 0.5, wc.y - bsz.height * 0.5 - (t->charging ? 2.0 : 0.0)) withAttributes:bAttr];
		if (t->charging) {
			NSDictionary *zAttr = @{ NSFontAttributeName: [UIFont systemFontOfSize:13 weight:UIFontWeightBold], NSForegroundColorAttributeName: ringCol };
			CGSize zsz = [@"⚡" sizeWithAttributes:zAttr];
			[@"⚡" drawAtPoint:CGPointMake(wc.x - zsz.width * 0.5, wc.y + 13.0) withAttributes:zAttr];
		}
	}

	/* iOS-native dimmed lockscreen Now Playing card (artwork + 2-line title/artist + progress bar + controls) */
	NSString *npTitle = [now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] isKindOfClass:[NSString class]] ? now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] : nil;
	NSString *npArtist = [now_playing[@"kMRMediaRemoteNowPlayingInfoArtist"] isKindOfClass:[NSString class]] ? now_playing[@"kMRMediaRemoteNowPlayingInfoArtist"] : nil;
	if (g_opt.front_aod_music && has_song() && playing && npTitle.length > 0) {
		CGRect mr = CGRectMake(34 + dx, 922 + dy, FAOD_W - 68, 178);
		UIBezierPath *mp = [UIBezierPath bezierPathWithRoundedRect:mr cornerRadius:28];
		[[UIColor colorWithWhite:1.0 alpha:0.08] setFill];
		[mp fill];
		mp.lineWidth = 1.0;
		[[UIColor colorWithWhite:1.0 alpha:0.15] setStroke];
		[mp stroke];

		/* Rounded album artwork thumbnail */
		UIImage *npArt = nil, *npBlur = nil;
		current_artwork_update(&npArt, &npBlur);
		CGRect ar = CGRectMake(mr.origin.x + 18, mr.origin.y + 18, 80, 80);
		UIBezierPath *ap = [UIBezierPath bezierPathWithRoundedRect:ar cornerRadius:16];
		CGContextSaveGState(ctx);
		[ap addClip];
		if (npArt != nil) {
			[npArt drawInRect:ar];
			[[UIColor colorWithWhite:0.0 alpha:0.18] setFill];
			UIRectFillUsingBlendMode(ar, kCGBlendModeSourceAtop);
		} else {
			[[UIColor colorWithRed:0.18 green:0.20 blue:0.26 alpha:0.95] setFill];
			UIRectFill(ar);
			NSDictionary *nAttr = @{ NSFontAttributeName: [UIFont systemFontOfSize:34 weight:UIFontWeightMedium],
			                         NSForegroundColorAttributeName: [UIColor colorWithWhite:0.92 alpha:0.86] };
			CGSize nsz = [@"♪" sizeWithAttributes:nAttr];
			[@"♪" drawAtPoint:CGPointMake(ar.origin.x + (ar.size.width - nsz.width) * 0.5, ar.origin.y + (ar.size.height - nsz.height) * 0.5) withAttributes:nAttr];
		}
		CGContextRestoreGState(ctx);

		/* Two-line title & artist */
		CGFloat tx = ar.origin.x + ar.size.width + 16;
		CGFloat tw = mr.origin.x + mr.size.width - tx - 18;
		NSMutableParagraphStyle *trunc = [NSMutableParagraphStyle new];
		trunc.lineBreakMode = NSLineBreakByTruncatingTail;
		[npTitle drawInRect:CGRectMake(tx, ar.origin.y + 10, tw, 32)
		     withAttributes:@{ NSFontAttributeName: [UIFont systemFontOfSize:24 weight:UIFontWeightSemibold],
		                       NSForegroundColorAttributeName: inkMain, NSParagraphStyleAttributeName: trunc }];
		if (npArtist.length > 0) {
			[npArtist drawInRect:CGRectMake(tx, ar.origin.y + 44, tw, 26)
			      withAttributes:@{ NSFontAttributeName: [UIFont systemFontOfSize:19 weight:UIFontWeightRegular],
			                        NSForegroundColorAttributeName: inkSub, NSParagraphStyleAttributeName: trunc }];
		}

		/* Thin iOS progress bar + time labels */
		double el = [now_playing[@"kMRMediaRemoteNowPlayingInfoElapsedTime"] doubleValue];
		double du = [now_playing[@"kMRMediaRemoteNowPlayingInfoDuration"] doubleValue];
		CGFloat prog = (du > 1.0) ? (CGFloat)MAX(0.0, MIN(1.0, el / du)) : 0.35;
		CGFloat barX = mr.origin.x + 22, barW = mr.size.width - 44, barY = mr.origin.y + 118;
		UIBezierPath *btrk = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(barX, barY, barW, 5) cornerRadius:2.5];
		[[UIColor colorWithWhite:1.0 alpha:0.20] setFill];
		[btrk fill];
		UIBezierPath *bfil = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(barX, barY, MAX(6.0, barW * prog), 5) cornerRadius:2.5];
		[[UIColor colorWithWhite:0.94 alpha:0.86] setFill];
		[bfil fill];

		/* Compact playback glyph row (prev / pause / next) */
		CGFloat cy = mr.origin.y + 149, cx = mr.origin.x + mr.size.width * 0.5;
		[[UIColor colorWithWhite:0.92 alpha:0.88] setFill];
		/* Pause bars */
		[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(cx - 10, cy - 11, 6, 22) cornerRadius:2] fill];
		[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(cx + 4, cy - 11, 6, 22) cornerRadius:2] fill];
		/* Prev triangle */
		UIBezierPath *prev = [UIBezierPath bezierPath];
		[prev moveToPoint:CGPointMake(cx - 72, cy)];
		[prev addLineToPoint:CGPointMake(cx - 56, cy - 9)];
		[prev addLineToPoint:CGPointMake(cx - 56, cy + 9)];
		[prev closePath]; [prev fill];
		[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(cx - 78, cy - 9, 3, 18) cornerRadius:1] fill];
		/* Next triangle */
		UIBezierPath *next = [UIBezierPath bezierPath];
		[next moveToPoint:CGPointMake(cx + 72, cy)];
		[next addLineToPoint:CGPointMake(cx + 56, cy - 9)];
		[next addLineToPoint:CGPointMake(cx + 56, cy + 9)];
		[next closePath]; [next fill];
		[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(cx + 75, cy - 9, 3, 18) cornerRadius:1] fill];
	}

	/* iOS-native bottom lockscreen quick-action circles (flashlight + camera) & home bar */
	CGFloat qcY = 1168 + dy, qcR = 34;
	CGPoint qcs[2] = { CGPointMake(108 + dx, qcY), CGPointMake(FAOD_W - 108 + dx, qcY) };
	for (int qi = 0; qi < 2; qi++) {
		CGRect qr = CGRectMake(qcs[qi].x - qcR, qcs[qi].y - qcR, qcR * 2, qcR * 2);
		UIBezierPath *qp = [UIBezierPath bezierPathWithOvalInRect:qr];
		[[UIColor colorWithWhite:1.0 alpha:0.09] setFill];
		[qp fill];
		qp.lineWidth = 1.4;
		[[UIColor colorWithWhite:1.0 alpha:0.20] setStroke];
		[qp stroke];
		[[UIColor colorWithWhite:0.88 alpha:0.84] setStroke];
		[[UIColor colorWithWhite:0.88 alpha:0.84] setFill];
		if (qi == 0) {
			/* Minimal flashlight glyph */
			UIBezierPath *body = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(qcs[0].x - 7, qcs[0].y - 5, 14, 19) cornerRadius:3];
			[body fill];
			UIBezierPath *head = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(qcs[0].x - 10, qcs[0].y - 14, 20, 8) cornerRadius:2];
			[head fill];
		} else {
			/* Minimal camera glyph */
			UIBezierPath *cb = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(qcs[1].x - 15, qcs[1].y - 9, 30, 20) cornerRadius:4];
			cb.lineWidth = 2.0; [cb stroke];
			UIBezierPath *cl = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(qcs[1].x - 6, qcs[1].y - 5, 12, 12)];
			cl.lineWidth = 2.0; [cl stroke];
			UIBezierPath *top = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(qcs[1].x - 6, qcs[1].y - 13, 12, 4) cornerRadius:1.5];
			[top fill];
		}
	}
	UIBezierPath *hb = [UIBezierPath bezierPathWithRoundedRect:CGRectMake((FAOD_W - 210) * 0.5, 1266, 210, 7) cornerRadius:3.5];
	[[UIColor colorWithWhite:1.0 alpha:0.42] setFill];
	[hb fill];

	UIGraphicsPopContext();
	CGContextRelease(ctx);
	CGColorSpaceRelease(rgb);

	size_t off = 0;
	while (off < FAOD_BYTES) {
		size_t chunk = MIN((size_t)(256 * 1024), FAOD_BYTES - off);
		ssize_t wr = pwrite(fd, (const uint8_t *)buf + off, chunk, (off_t)off);
		if (wr <= 0) { break; }
		off += (size_t)wr;
	}
}

static void
front_aod_update(const Telemetry *t, NSDate *now, bool force)
{
	static NSString *last_sig;
	static int last_hide = -1, last_lvl = -1;
	int hide = (g_opt.front_aod_smart_off &&
	    (sysctl_get("hw.sensors.proximity", 0) == 1 || sysctl_get("hw.sensors.orientation", 0) == 6)) ? 1 : 0;
	if (hide != last_hide) {
		last_hide = hide;
		set_sysctl("hw.backlight.aod_hide", hide);
	}
	int lux_mlx = sysctl_get("hw.sensors.lux", 100000);
	int lvl = lux_mlx < 15000 ? 150 : (lux_mlx < 400000 ? 310 : 500);
	if (lvl != last_lvl) {
		last_lvl = lvl;
		set_sysctl("hw.backlight.aod_level", lvl);
	}
	if (!g_opt.front_aod || hide || is_front_on()) {
		return;
	}
	NSCalendar *cal = [NSCalendar currentCalendar];
	NSDateComponents *dc = [cal components:(NSCalendarUnitHour | NSCalendarUnitMinute) fromDate:now];
	NSString *npTitle = [now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] isKindOfClass:[NSString class]] ? now_playing[@"kMRMediaRemoteNowPlayingInfoTitle"] : @"";
	NSString *sig = [NSString stringWithFormat:@"%ld:%ld|%d|%d|%d|%@", (long)dc.hour, (long)dc.minute,
	    g_opt.front_aod_style, t->level, t->charging ? 1 : 0, (g_opt.front_aod_music && has_song() && playing) ? npTitle : @""];
	if (force || ![sig isEqualToString:last_sig]) {
		last_sig = sig;
		front_aod_render_and_push(t, now);
	}
}

int
main(void)
{
	@autoreleasepool {
		GREEN = [UIColor colorWithRed:52 / 255.0 green:199 / 255.0 blue:89 / 255.0 alpha:1];
		RED = [UIColor colorWithRed:1 green:69 / 255.0 blue:58 / 255.0 alpha:1];
		ORANGE = [UIColor colorWithRed:1 green:159 / 255.0 blue:10 / 255.0 alpha:1];
		CYAN = [UIColor colorWithRed:100 / 255.0 green:210 / 255.0 blue:1 alpha:1];
		PURPLE = [UIColor colorWithRed:191 / 255.0 green:90 / 255.0 blue:242 / 255.0 alpha:1];
		SKY = [UIColor colorWithRed:125 / 255.0 green:196 / 255.0 blue:1.0 alpha:1];

		for (int tries = 0; (rear_fd = open("/dev/hakios-rear", O_WRONLY)) < 0; tries++) { if (tries >= 30) { return 0; } sleep(2); }
		if (sysctl_get("kern.hakios.rear_mirror", 0) != 0) { set_sysctl("kern.hakios.rear_mirror", 0); }

		seen_px = calloc((size_t)SEEN_W * SEEN_H, 4);
		scratch_px = calloc((size_t)SEEN_W * SEEN_H, 4);
		g_bg_cache_px = calloc((size_t)SEEN_W * SEEN_H, 4);
		panel_px = calloc((size_t)PANEL_W * PANEL_H, 4);
		pan_prev_rot = calloc((size_t)PANEL_W * PANEL_H, 4);
		pan_curr_rot = calloc((size_t)PANEL_W * PANEL_H, 4);
		pan_next_rot = calloc((size_t)PANEL_W * PANEL_H, 4);
		CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
		seen_ctx = CGBitmapContextCreate(seen_px, SEEN_W, SEEN_H, 8, SEEN_W * 4, rgb, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
		scratch_ctx = CGBitmapContextCreate(scratch_px, SEEN_W, SEEN_H, 8, SEEN_W * 4, rgb, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
		CGColorSpaceRelease(rgb);
		CGContextTranslateCTM(seen_ctx, 0, SEEN_H);    CGContextScaleCTM(seen_ctx, 1, -1);
		CGContextTranslateCTM(scratch_ctx, 0, SEEN_H); CGContextScaleCTM(scratch_ctx, 1, -1);

		apply_prefs(true); note_activity("boot");
		say("reard v18 ready: 976x596 (lyrics +1/3 74/78pt Option A fade, auto-pop music on play, pomo AOD wake hint, rollover-safe dtap)");

		__block NSString *last_key = nil; __block int minutes = 0; __block uint64_t last_bright_ms = 0, last_hist_ms = 0, last_poll_ms = 0;
		__block uint64_t timer_interval_ns = TICK_SLOW_NS; __block NSInteger last_pan_lrc_idx = -999; __block NSString *last_pan_screen = nil;
		dispatch_source_t tick = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, 0), TICK_SLOW_NS, 100 * NSEC_PER_MSEC);

		static bool g_in_refresh;
		refresh = ^{
			if (g_in_refresh) { return; }
			g_in_refresh = true;
			@try {
			@autoreleasepool {
				if (rc_update()) { return; }
				if (rc_was_on) { rc_was_on = false; last_key = nil; chosen_screen = nil; note_activity("camera closed"); }
				if (g_panning || g_snapping) { return; }
				Telemetry t = telemetry_now(); NSDate *now = [NSDate date];
				bool front_on = is_front_on(); refresh_theme(front_on, now);

				uint64_t ms_now = now_ms();
				if (last_hist_ms == 0 || ms_now - last_hist_ms >= 2000) { last_hist_ms = ms_now; pwr_hist_push(t.charging ? t.power_mw : 0); }
				if (front_on != last_front_on) { last_front_on = front_on; note_activity(front_on ? "front on" : "front off"); t = telemetry_now_cached(true); }
				bool playing_now = (has_song() && playing);
				if (!g_seen_first_tel) {
					g_seen_first_tel = true;
					last_charging = t.charging; last_vbus_mv = t.vbus_mv;
					say("boot tel: chg=%d vbus=%d soc=%d cp=%d", t.charging, t.vbus_mv, t.level, t.cp_mode);
					if (t.charging) {
						if (!playing_now) {
							power_splash_until = [now dateByAddingTimeInterval:SPLASH_SECS];
							g_power_splash_active = true; g_splash_user_moved = false;
							chosen_screen = nil;
						}
						note_activity("boot charging");
					}
				} else {
					bool plugged = (!last_charging && t.charging) || (last_vbus_mv <= 3500 && t.vbus_mv > 3500);
					bool unplugged = (last_charging && !t.charging) && t.vbus_mv <= 3500;
					if (plugged) {
						g_force_aod = false;
						note_activity("charger plug");
						power_splash_until = [now dateByAddingTimeInterval:SPLASH_SECS];
						g_power_splash_active = true; g_splash_user_moved = false;
						chosen_screen = nil;
						say("charger plug: vbus=%d cp=%d soc=%d (10s splash, music=%d)", t.vbus_mv, t.cp_mode, t.level, playing_now);
					} else if (unplugged) {
						power_splash_until = nil; g_power_splash_active = false; g_splash_user_moved = false;
						note_activity("charger unplug");
						say("charger unplug: soc=%d", t.level);
					}
					last_charging = t.charging; last_vbus_mv = t.vbus_mv;
				}

				apply_prefs(false); apply_options();
				if (!g_user_power) { hw_set_power(false); last_key = nil; if (timer_interval_ns != TICK_SLOW_NS) { timer_interval_ns = TICK_SLOW_NS; dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, TICK_SLOW_NS), TICK_SLOW_NS, 100 * NSEC_PER_MSEC); } return; }

				int gate_mode = face_gate();
				int ori = (gate_mode != 0) ? sysctl_get("hw.sensors.orientation", 0) : 0;
				bool face_down = (gate_mode != 0 && ori == 6);
				static bool g_was_face_down;
				if (face_down && !g_was_face_down) {
					g_force_aod = false;
					note_activity("face down");
				}
				g_was_face_down = face_down;

				bool auto_timer = (timer_state == 3 && timer_left() > 0) || timer_state == 2;
				bool noting = note_showing();
				bool keep_alive = noting || face_down || (front_on && !g_opt.smart) || (playing && g_opt.music && !is_night_hour(now)) || pomo_running || (timer_state == 3 && timer_left() > 0);
				int to = idle_timeout_secs();
				if (!keep_alive && to > 0 && rear_awake_until && [now timeIntervalSinceDate:rear_awake_until] >= 0) {
					if (!rear_auto_asleep) { rear_auto_asleep = true; say("sleep: idle %ds", to); }
					hw_set_power(false); last_key = nil; if (timer_interval_ns != TICK_SLOW_NS) { timer_interval_ns = TICK_SLOW_NS; dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, TICK_SLOW_NS), TICK_SLOW_NS, 100 * NSEC_PER_MSEC); } return;
				}

				bool aod = !noting && is_in_place_aod(now);
				if (aod && !g_opt.aod && !face_down) {     /* no Always-On Display: dark instead of dimmed */
					hw_set_power(false); last_key = nil; if (timer_interval_ns != TICK_SLOW_NS) { timer_interval_ns = TICK_SLOW_NS; dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, TICK_SLOW_NS), TICK_SLOW_NS, 100 * NSEC_PER_MSEC); } return;
				}
				bool waking = (g_hw_power != 1);
				if (waking) { t = telemetry_now_cached(true); }
				uint64_t ms = now_ms();
				if (waking || ms - last_bright_ms >= 300) {
					last_bright_ms = ms;
					/* Set brightness FIRST before powering panel on so wake frame is NEVER blinding! */
					update_brightness_smooth(compute_target_brightness(front_on, now, aod, waking), waking);
				}
				hw_set_power(true);

				/* Charger 10 s splash expiry: return to active task unless user manually swiped away */
				if (playing || (paused_here && [now timeIntervalSinceDate:paused_here] > 600)) { paused_here = nil; }
				bool active_music = g_opt.music && ((has_song() && playing) || now_ms() < g_music_keep_until_ms);
				bool active_timer = g_opt.timer && (timer_state == 3 && timer_left() > 0);
				bool auto_music = g_opt.music && ((has_song() && (playing || paused_here != nil)) || now_ms() < g_music_keep_until_ms);
				bool power_splash = g_opt.power && power_splash_until && [power_splash_until timeIntervalSinceNow] > 0;
				static bool g_was_active_music;
				if (active_music && !g_was_active_music && !(power_splash && !g_splash_user_moved)) {
					/* Playback started: wake rear screen & pop Music page once! User can still swipe away afterward. */
					chosen_screen = nil;
					g_force_aod = false;
					note_activity("music start");
					say("music: auto-pop music page (chosen cleared)");
				}
				g_was_active_music = active_music;
				static bool g_was_active_timer;
				if (active_timer && !g_was_active_timer) {
					g_force_aod = false;
					note_activity("timer start");
				}
				g_was_active_timer = active_timer;
				if (g_power_splash_active && !power_splash) {
					g_power_splash_active = false;
					if (!g_splash_user_moved) { chosen_screen = nil; }
					g_splash_user_moved = false;
				}

				/* Pause unnecessary drawing when kernel orientation gate has the panel off (blocked or grace expired) */
				int panel_active = (gate_mode != 0) ? sysctl_get("kern.hakios.rear_panel_active", 1) : 1;
				if (gate_mode != 0 && panel_active == 0 && (now_ms() - g_last_wake_pulse_ms) >= 600) {
					last_key = nil;
					if (timer_interval_ns != TICK_SLOW_NS) {
						timer_interval_ns = TICK_SLOW_NS;
						dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, TICK_SLOW_NS), TICK_SLOW_NS, 100 * NSEC_PER_MSEC);
					}
					return;
				}

				/* Priority: charger 10 s splash (unless user swiped away) > active music > running pomo > running timer > paused music > paused timer > clock */
				NSString *auto_screen = (power_splash && !g_splash_user_moved) ? @"power" : active_music ? @"music" : pomo_running ? @"pomo" : active_timer ? @"timer" : auto_music ? @"music" : auto_timer ? @"timer" : @"clock";

				NSArray<NSString *> *pages = pages_list();
				/* Respect manually visited page! Never kick user off Music on play/pause/prev/next jitter! */
				NSString *screen = (chosen_screen && [pages containsObject:chosen_screen]) ? chosen_screen : auto_screen;
				if (chosen_screen && ![pages containsObject:chosen_screen]) { chosen_screen = nil; }
				if (power_splash && !g_splash_user_moved) { screen = @"power"; }
				else if (![pages containsObject:screen]) { screen = @"clock"; }
				shown_screen = screen;

				bool toast_on = toast_until && [toast_until timeIntervalSinceNow] > 0;
				long sec = (long)[now timeIntervalSince1970], minute = sec / 60;
				NSString *detail = @"";
				if ([screen isEqualToString:@"clock"]) { detail = [NSString stringWithFormat:@"c %d", t.power_mw / 200]; }
				else if ([screen isEqualToString:@"music"]) {
					uint64_t tnow = now_ms();
				bool fluid_dirty = (!aod && g_fluid_live_active && (g_fluid_has_prev || (tnow - g_fluid_last_ms >= 64)));
				bool btn_anim = (!aod && ((g_btn_play_ms && tnow - g_btn_play_ms < 320) || (g_btn_prev_ms && tnow - g_btn_prev_ms < 320) || (g_btn_next_ms && tnow - g_btn_next_ms < 320)));
				bool in_burst = (!aod && (btn_anim || tnow < g_title_burst_until_ms || !g_lrc_spring.settled));
				bool in_aod_burst = (aod && playing && (tnow < g_aod_burst_until_ms || !g_lrc_spring.settled));
				bool chg_ban = false;
				int sweep_q = 0;
				if (g_cur_has_lyrics) {
					double q_rate = aod ? 24.0 : ((in_burst || g_interlude_t >= 0.0) ? 120.0 : 60.0);
					sweep_q = playing ? (int)((live_elapsed() + lyric_offset_secs()) * q_rate) : (int)peek_lyric_idx(info_string(@"Title"), info_string(@"Artist"), live_elapsed());
				} else {
					double est = MAX(1.8, MIN(6.2, g_title_est_dur_s));
					sweep_q = (int)lround(MIN(1.0, g_title_sweep_acc_s / est) * (aod ? 48.0 : 120.0));
				}
				int phase = (in_burst || fluid_dirty) ? (int)(tnow / 8) : (in_aod_burst ? (int)(tnow / 50) : sweep_q);
				detail = [NSString stringWithFormat:@"%@ %@ %d %d %d %d %d %d", g_title_cur ?: @"", g_title_prev ?: @"", phase, playing, (int)(g_blur_gen), g_cur_has_lyrics, chg_ban, chg_ban ? t.power_mw / 500 : 0];
				} else if ([screen isEqualToString:@"power"]) {
					detail = [NSString stringWithFormat:@"%d %d %d %d %d %d %d", t.power_mw / 100, t.vbus_mv / 50, t.ibus_ma / 50, t.cp_mode, t.temp_c, t.avg_ma / 50, estimate_minutes(t)];
				} else if ([screen isEqualToString:@"pomo"]) {
					detail = [NSString stringWithFormat:@"%d %d %d %d", pomo_preset_s, (int)ceil(pomo_left_now()), pomo_running, pomo_done];
				} else if ([screen isEqualToString:@"timer"]) {
					detail = [NSString stringWithFormat:@"%d %d", timer_state, (int)ceil(timer_left())];
				}
				if (noting) { detail = [NSString stringWithFormat:@"note %u", g_note_no]; }
				NSString *key = [NSString stringWithFormat:@"%d %d %d %@ %ld %d %d %d %@ %@ %d",
				    aod, g_dark, g_flash_active, screen, minute, t.level, t.charging, toast_on, toast_text ?: @"", detail, (int)pages.count];
				uint64_t tms = now_ms();
				bool on_music = !noting && [screen isEqualToString:@"music"];
				bool in_burst = (!aod && on_music && (tms < g_title_burst_until_ms || (g_cur_has_lyrics && !g_lrc_spring.settled)));
				bool in_aod_burst = (aod && on_music && playing && (tms < g_aod_burst_until_ms || (g_cur_has_lyrics && !g_lrc_spring.settled)));
				bool music_live = (!aod && on_music && playing);
				bool aod_sweep = (aod && on_music && playing);
				double cur_sweep_p = g_cur_has_lyrics ? 0.0 : MIN(1.0, g_title_sweep_acc_s / MAX(1.8, MIN(6.2, g_title_est_dur_s)));
				bool aod_actively_sweeping = aod_sweep && (g_cur_has_lyrics || cur_sweep_p < 0.99);
				bool want_fast = music_live || in_burst || in_aod_burst || aod_actively_sweeping;
				/* Dynamic 60-120 Hz pacing: 8 ms (125 Hz) during spring/interlude bursts, 16 ms (60 Hz) during steady sweep, smoother 20-30 fps AOD. */
				uint64_t base_ms = (in_burst || (music_live && g_interlude_t >= 0.0)) ? 8 : (music_live ? 16 : (in_aod_burst ? 33 : (aod_actively_sweeping ? 50 : (aod_sweep ? 240 : 1000))));
				if (on_music && playing && g_cur_has_lyrics && !in_burst) {
					base_ms = lrc_next_delay_ms(live_elapsed(), base_ms);
				}
				uint64_t interval = base_ms * NSEC_PER_MSEC;
				if (interval != timer_interval_ns) {
					timer_interval_ns = interval;
					dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, interval), interval, want_fast ? 2 * NSEC_PER_MSEC : 80 * NSEC_PER_MSEC);
				}
				if (!g_force_redraw && [key isEqualToString:last_key]) { return; }
				g_force_redraw = false;
				last_key = key; minutes = (int)(minute % 25);

				static int s_last_draw_aod = -1, s_last_draw_dark = -1;
				static NSString *s_last_draw_screen;
				static unsigned s_last_draw_blur;
				static bool s_last_draw_ban, s_last_draw_toast, s_last_draw_flash;
				bool cur_chg_ban = false;
				static bool s_last_draw_note;
				bool is_karaoke_tick = !noting && !s_last_draw_note && ([screen isEqualToString:@"music"] && playing &&
				    [screen isEqualToString:s_last_draw_screen] && (int)aod == s_last_draw_aod &&
				    (int)g_dark == s_last_draw_dark &&
				    g_blur_gen == s_last_draw_blur && cur_chg_ban == s_last_draw_ban &&
				    !s_last_draw_toast && !s_last_draw_flash &&
				    !toast_on && !g_flash_active &&
				    (aod || !g_fluid_live_active || (!g_fluid_has_prev && now_ms() - g_fluid_last_ms < 64)) &&
				    (aod || (g_cur_has_lyrics && g_last_lrc_idx == last_pan_lrc_idx) || (!g_cur_has_lyrics && now_ms() >= g_title_burst_until_ms)));

				uint64_t t_d0 = now_ms();
				g_partial_bg_copy = is_karaoke_tick;
				render_page_into(seen_ctx, noting ? @"note" : screen, t, minutes, aod, true);
				g_partial_bg_copy = false;
				uint64_t t_d1 = now_ms();
				s_last_draw_note = noting;
				uint64_t t_r1 = t_d1, t_w1 = t_d1;
				if (is_karaoke_tick) {
					/* Partial-column rotate & pwrite: skips 36% left camera columns on every lyric sweep frame! */
					int cx0 = MUSIC_LEFT - 14, cx1 = MUSIC_LEFT + MUSIC_W + 14;
					rotate_cols_into(seen_px, panel_px, cx0, cx1);
					t_r1 = now_ms();
					flush_panel_cols(panel_px, cx0, cx1);
					t_w1 = now_ms();
				} else {
					rotate_into(seen_px, panel_px);
					t_r1 = now_ms();
					flush_panel(panel_px);
					t_w1 = now_ms();
					if (!toast_on && !g_flash_active && !noting) {
						memcpy(pan_curr_rot, panel_px, PANEL_BYTES);
						g_cache_curr_page = screen;
						last_pan_screen = screen;
						last_pan_lrc_idx = g_last_lrc_idx;
					}
					s_last_draw_screen = screen; s_last_draw_aod = (int)aod; s_last_draw_dark = (int)g_dark;
					s_last_draw_blur = g_blur_gen; s_last_draw_ban = cur_chg_ban;
					s_last_draw_toast = toast_on; s_last_draw_flash = g_flash_active;
				}
				/* Lightweight 5-second music frame-timing summary */
				if (on_music && playing) {
					static uint64_t s_pf_t0, s_pf_d, s_pf_r, s_pf_w;
					static unsigned s_pf_n;
					if (s_pf_t0 == 0) { s_pf_t0 = t_w1; }
					s_pf_d += (t_d1 - t_d0); s_pf_r += (t_r1 - t_d1); s_pf_w += (t_w1 - t_r1); s_pf_n++;
					if (t_w1 - s_pf_t0 >= 5000) {
						double secs = (double)(t_w1 - s_pf_t0) / 1000.0;
						say("perf: %s %u frames / %.1fs (%.1f fps) draw=%.2fms rot=%.2fms wr=%.2fms",
						    aod ? "aod" : (in_burst ? "burst" : "live"),
						    s_pf_n, secs, (double)s_pf_n / MAX(0.1, secs),
						    (double)s_pf_d / s_pf_n, (double)s_pf_r / s_pf_n, (double)s_pf_w / s_pf_n);
						s_pf_t0 = t_w1; s_pf_d = s_pf_r = s_pf_w = 0; s_pf_n = 0;
					}
				}
				static bool logged_first;
				if (!logged_first) { logged_first = true; say("v18: first render ok (screen=%s dark=%d aod=%d)", screen.UTF8String ?: "?", g_dark, aod); }
				if (!noting) { schedule_idle_neighbor_cache(screen, aod); }
			}
			} @finally { g_in_refresh = false; }
		};

		dispatch_source_set_event_handler(tick, ^{
			@autoreleasepool {
				uint64_t ms = now_ms();
				uint64_t mr_gap = (playing && [shown_screen isEqualToString:@"music"] && !is_in_place_aod([NSDate date])) ? 250 : 1000;
				if (playing && [shown_screen isEqualToString:@"music"] && !g_cur_has_lyrics) { (void)title_sweep_progress(); }
				if (last_poll_ms == 0 || ms - last_poll_ms >= mr_gap) { last_poll_ms = ms; music_ask(); }
				static uint64_t last_tm_ms;
				if (last_tm_ms == 0 || ms - last_tm_ms >= 1000) { last_tm_ms = ms; timer_ask(); }
				static uint64_t last_faod_ms;
				if (last_faod_ms == 0 || ms - last_faod_ms >= 1000) {
					last_faod_ms = ms;
					Telemetry ft = telemetry_now();
					front_aod_update(&ft, [NSDate date], false);
				}
				refresh();
			}
		});
		int faod_bl_tok = 0, faod_opt_tok = 0;
		notify_register_dispatch("com.ioshyper.backlight.changed", &faod_bl_tok, dispatch_get_main_queue(), ^(int token) {
			(void)token;
			@autoreleasepool {
				if (!is_front_on()) {
					Telemetry ft = telemetry_now_cached(true);
					front_aod_update(&ft, [NSDate date], true);
				}
			}
		});
		notify_register_dispatch("com.ioshyper.front_aod.changed", &faod_opt_tok, dispatch_get_main_queue(), ^(int token) {
			(void)token;
			@autoreleasepool {
				apply_options();
				Telemetry ft = telemetry_now_cached(true);
				front_aod_update(&ft, [NSDate date], true);
			}
		});
		int note_token = 0;
		notify_register_dispatch("com.ioshyper.rear.note", &note_token, dispatch_get_main_queue(), ^(int token) {
			(void)token;
			@autoreleasepool {
				NSDictionary *n = [NSDictionary dictionaryWithContentsOfFile:NOTE_FILE];
				unlink(NOTE_FILE.UTF8String);
				if (n == nil || !g_user_power) { return; }
				NSString *(^text)(NSString *) = ^NSString *(NSString *key) { return [n[key] isKindOfClass:[NSString class]] ? n[key] : nil; };
				g_note_app = text(@"app"); g_note_title = text(@"title"); g_note_text = text(@"message"); g_note_icon = nil;
				SEL icon = NSSelectorFromString(@"_applicationIconImageForBundleIdentifier:format:scale:");
				if (text(@"bundle") != nil && [UIImage respondsToSelector:icon]) {
					g_note_icon = ((id (*)(id, SEL, id, int, double))objc_msgSend)([UIImage class], icon, text(@"bundle"), 2, 3.0);
				}
				g_note_until = [NSDate dateWithTimeIntervalSinceNow:NOTE_SECS]; g_note_no++;
				g_force_aod = false;
				say("notification %u (icon %d, text %d)", g_note_no, g_note_icon != nil, g_note_text != nil);
				note_activity("notification"); refresh();
			}
		});
		dispatch_resume(tick); rc_start(); touch_start(); dispatch_main();
	}
	return 0;
}
