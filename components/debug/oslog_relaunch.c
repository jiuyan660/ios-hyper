/*
 * libhakios-oslog.dylib (DIAGNOSTIC images only, never in a normal build): a process's own os_log on /dev/console without
 * a new system image. A job's environment lives in the system image (userland/mkjobs.py OSLOG, jobs26); this library is put
 * into the processes named for it in etc/inject.conf instead, and starts the program again (execv: the same process --
 * launchd sees nothing) with the variables libsystem_trace and CFLog read while libSystem starts, before any constructor
 * of ours could set them: OS_ACTIVITY_DT_MODE, ACTIVITY_LOG_STDERR (Darwin 26/27), CFLOG_FORCE_STDERR. Standard error is
 * pointed at /dev/console first: most daemons' jobs send it nowhere. Optional: HAKIOS_OSLOG_LEVEL=debug (OS_ACTIVITY_MODE).
 * After the bluetoothd one (components/bluetooth/inject_bt.m -DHAKIOS_BT_OSLOG, 12-01), for any process.
 */
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static bool
bootarg_has(const char *key)
{
	char args[1024] = { 0 };
	size_t sz = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &sz, NULL, 0) != 0) {
		return false;
	}
	args[sz < sizeof(args) ? sz : sizeof(args) - 1] = '\0';
	return strstr(args, key) != NULL;
}

static void
say(const char *format, ...)
{
	char line[300];
	int n = snprintf(line, sizeof(line), "hakios-oslog: %s[%d]: ", getprogname(), getpid());
	va_list ap;
	int fd;

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	if ((fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

__attribute__((constructor))
static void
hakios_oslog_init(void)
{
	char path[1024];
	uint32_t size = sizeof(path);
	int fd;

	const char *prog = getprogname() ?: "";
	bool quiet_wifid = (strcmp(prog, "wifid") == 0 && !bootarg_has("wifi_log=1") && access("/var/hakios-wifi-log", F_OK) != 0);

	if (getenv("HAKIOS_OSLOG") != NULL) {
		say(quiet_wifid ? "os_log quiet (/dev/null; set wifi_log=1 for console)" : "os_log on the console");
		return;
	}
	if (_NSGetExecutablePath(path, &size) != 0) {
		return;
	}
	if ((fd = open(quiet_wifid ? "/dev/null" : "/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK)) >= 0) {
		dup2(fd, STDERR_FILENO);
		if (fd != STDERR_FILENO) {
			close(fd);
		}
	}
	setenv("OS_ACTIVITY_DT_MODE", "YES", 1);
	setenv("ACTIVITY_LOG_STDERR", "1", 1);
	setenv("CFLOG_FORCE_STDERR", "1", 1);
	if (getenv("HAKIOS_OSLOG_LEVEL") != NULL) {
		setenv("OS_ACTIVITY_MODE", getenv("HAKIOS_OSLOG_LEVEL"), 1);
	}
	setenv("HAKIOS_OSLOG", "1", 1);
	execv(path, *_NSGetArgv());
	say("execv %s: %s", path, strerror(errno));
}
