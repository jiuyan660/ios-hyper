/*
 * hakios_diag.c -- Setuid-root on-device diagnostic collector for Settings > Xiaomi.
 *
 * Collects without needing SSH/PC:
 *   - kern.bootargs
 *   - Fingerprint (gfus_summary / gfus / qtee_sm8850) from kernel dmesg
 *   - Infrared (/dev/hakios-ir read-only PROBE + GET_STATUS + hakios-ir dmesg)
 *   - 2FA (127.0.0.1:6969 /health + redwood_anisetted / akd processes)
 *   - AWDL & CarPlay (awdl0 interface flags/IP + wifip2pd / accessoryd / caraccessoryd / carkitd)
 *
 * Usage:
 *   hakios-diag [--section all|fp|ir|net] [--no-probe] [--to-console]
 *
 * Copyright (c) 2026 Hyper-IOS contributors. MIT License.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "board/hakios_ir.h"

extern char **environ;

static bool
contains_ci(const char *hay, const char *needle)
{
	if (!hay || !needle || !*needle) {
		return false;
	}
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] &&
		       tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == nlen) {
			return true;
		}
	}
	return false;
}

static bool
match_any_ci(const char *line, const char *const *pats, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (contains_ci(line, pats[i])) {
			return true;
		}
	}
	return false;
}

/* Read kernel dmesg via /var/jb/sbin/dmesg (primary) or /sbin/dmesg. */
static char *
capture_dmesg(size_t *out_len)
{
	*out_len = 0;
	const char *dmesg_paths[] = { "/var/jb/sbin/dmesg", "/sbin/dmesg", "/usr/sbin/dmesg" };
	const char *bin = NULL;
	for (size_t i = 0; i < sizeof(dmesg_paths) / sizeof(dmesg_paths[0]); i++) {
		if (access(dmesg_paths[i], X_OK) == 0) {
			bin = dmesg_paths[i];
			break;
		}
	}
	if (!bin) {
		return NULL;
	}

	int pfd[2];
	if (pipe(pfd) != 0) {
		return NULL;
	}

	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addclose(&fa, pfd[0]);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], STDERR_FILENO);
	posix_spawn_file_actions_addclose(&fa, pfd[1]);

	char *argv[] = { (char *)bin, NULL };
	pid_t pid = 0;
	int rc = posix_spawn(&pid, bin, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(pfd[1]);
	if (rc != 0) {
		close(pfd[0]);
		return NULL;
	}

	size_t cap = 256 * 1024;
	size_t len = 0;
	const size_t max_cap = 2 * 1024 * 1024;
	char *buf = malloc(cap);
	if (!buf) {
		close(pfd[0]);
		(void)waitpid(pid, NULL, 0);
		return NULL;
	}

	struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
	for (;;) {
		int pr = poll(&pf, 1, 2000);
		if (pr <= 0) {
			break;
		}
		if (len + 8192 > cap) {
			if (cap >= max_cap) {
				/* Keep reading to drain pipe, discard oldest tail */
				char sink[4096];
				ssize_t dr = read(pfd[0], sink, sizeof(sink));
				if (dr <= 0) {
					break;
				}
				continue;
			}
			size_t ncap = cap * 2;
			if (ncap > max_cap) {
				ncap = max_cap;
			}
			char *nb = realloc(buf, ncap);
			if (!nb) {
				break;
			}
			buf = nb;
			cap = ncap;
		}
		ssize_t r = read(pfd[0], buf + len, cap - len - 1);
		if (r <= 0) {
			break;
		}
		len += (size_t)r;
	}
	close(pfd[0]);
	int st = 0;
	(void)waitpid(pid, &st, 0);
	buf[len] = '\0';
	*out_len = len;
	return buf;
}

static void
print_matching_lines(FILE *out, const char *buf, const char *const *pats, size_t npats,
                     size_t max_lines, char *last_match, size_t last_cap)
{
	if (last_match && last_cap > 0) {
		last_match[0] = '\0';
	}
	if (!buf || !*buf) {
		fprintf(out, "  (dmesg unavailable or empty)\n");
		return;
	}

	/* First pass: collect line pointers matching pats */
	size_t cap = 64;
	size_t cnt = 0;
	const char **starts = malloc(cap * sizeof(char *));
	size_t *lens = malloc(cap * sizeof(size_t));
	if (!starts || !lens) {
		free(starts);
		free(lens);
		return;
	}

	const char *p = buf;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t ll = nl ? (size_t)(nl - p) : strlen(p);
		if (ll > 0) {
			char tmp[1024];
			size_t cl = ll < sizeof(tmp) - 1 ? ll : sizeof(tmp) - 1;
			memcpy(tmp, p, cl);
			tmp[cl] = '\0';
			if (match_any_ci(tmp, pats, npats)) {
				if (cnt == cap) {
					cap *= 2;
					const char **ns = realloc(starts, cap * sizeof(char *));
					size_t *nlens = realloc(lens, cap * sizeof(size_t));
					if (!ns || !nlens) {
						free(ns ? ns : starts);
						free(nlens ? nlens : lens);
						return;
					}
					starts = ns;
					lens = nlens;
				}
				starts[cnt] = p;
				lens[cnt] = ll;
				cnt++;
				if (last_match && last_cap > 0) {
					size_t copy = ll < last_cap - 1 ? ll : last_cap - 1;
					memcpy(last_match, p, copy);
					last_match[copy] = '\0';
				}
			}
		}
		if (!nl) {
			break;
		}
		p = nl + 1;
	}

	if (cnt == 0) {
		fprintf(out, "  (no matching lines)\n");
	} else {
		size_t start = cnt > max_lines ? cnt - max_lines : 0;
		if (start > 0) {
			fprintf(out, "  ... (%zu earlier lines omitted, showing last %zu of %zu)\n",
			        start, cnt - start, cnt);
		}
		for (size_t i = start; i < cnt; i++) {
			fprintf(out, "  %.*s\n", (int)lens[i], starts[i]);
		}
	}

	free(starts);
	free(lens);
}

static void
check_anisetted_health(FILE *out, char *summary, size_t sum_cap)
{
	if (summary && sum_cap) {
		snprintf(summary, sum_cap, "unreachable");
	}
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		fprintf(out, "  127.0.0.1:6969/health: socket() failed (errno=%d)\n", errno);
		return;
	}
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) {
		(void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	}
	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(6969);
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int rc = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
	if (rc < 0 && errno != EINPROGRESS) {
		fprintf(out, "  127.0.0.1:6969/health: connect failed (errno=%d)\n", errno);
		close(fd);
		return;
	}
	struct pollfd pf = { .fd = fd, .events = POLLOUT };
	if (poll(&pf, 1, 800) <= 0) {
		fprintf(out, "  127.0.0.1:6969/health: connect timeout\n");
		close(fd);
		return;
	}
	int soerr = 0;
	socklen_t slen = sizeof(soerr);
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) != 0 || soerr != 0) {
		fprintf(out, "  127.0.0.1:6969/health: refused/error (%d)\n", soerr);
		close(fd);
		return;
	}

	const char *req = "GET /health HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
	(void)send(fd, req, strlen(req), 0);

	char resp[512];
	size_t rlen = 0;
	pf.events = POLLIN;
	while (rlen + 1 < sizeof(resp) && poll(&pf, 1, 800) > 0) {
		ssize_t n = recv(fd, resp + rlen, sizeof(resp) - 1 - rlen, 0);
		if (n <= 0) {
			break;
		}
		rlen += (size_t)n;
	}
	close(fd);
	resp[rlen] = '\0';

	if (rlen == 0) {
		fprintf(out, "  127.0.0.1:6969/health: empty response\n");
		return;
	}
	/* Extract HTTP status line + body */
	char *body = strstr(resp, "\r\n\r\n");
	char status_line[128] = {0};
	const char *cr = strstr(resp, "\r\n");
	size_t sl = cr ? (size_t)(cr - resp) : strlen(resp);
	if (sl >= sizeof(status_line)) {
		sl = sizeof(status_line) - 1;
	}
	memcpy(status_line, resp, sl);
	status_line[sl] = '\0';
	if (body) {
		body += 4;
		/* trim trailing newlines */
		size_t bl = strlen(body);
		while (bl > 0 && (body[bl - 1] == '\r' || body[bl - 1] == '\n')) {
			body[--bl] = '\0';
		}
		fprintf(out, "  127.0.0.1:6969/health: %s | %s\n", status_line, body);
		if (summary && sum_cap) {
			snprintf(summary, sum_cap, "%s %s", status_line, body);
		}
	} else {
		fprintf(out, "  127.0.0.1:6969/health: %s\n", status_line);
		if (summary && sum_cap) {
			snprintf(summary, sum_cap, "%s", status_line);
		}
	}
}

static void
check_processes(FILE *out)
{
	static const char *const targets[] = {
		"redwood_anisett", "redwood_anisetted", "akd",
		"wifip2pd", "accessoryd", "caraccessoryd", "carkitd",
		"bluetoothd", "dropbear"
	};
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t sz = 0;
	if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0) {
		fprintf(out, "  processes: sysctl KERN_PROC_ALL failed\n");
		return;
	}
	sz += sz / 8 + 4096;
	struct kinfo_proc *procs = malloc(sz);
	if (!procs) {
		return;
	}
	if (sysctl(mib, 4, procs, &sz, NULL, 0) != 0) {
		free(procs);
		fprintf(out, "  processes: sysctl read failed\n");
		return;
	}
	size_t count = sz / sizeof(struct kinfo_proc);
	fprintf(out, "  daemons:\n");
	int found = 0;
	for (size_t i = 0; i < count; i++) {
		const char *comm = procs[i].kp_proc.p_comm;
		for (size_t t = 0; t < sizeof(targets) / sizeof(targets[0]); t++) {
			if (strncmp(comm, targets[t], MAXCOMLEN) == 0) {
				fprintf(out, "    pid=%-6d %s\n", (int)procs[i].kp_proc.p_pid, comm);
				found++;
				break;
			}
		}
	}
	if (!found) {
		fprintf(out, "    (none of target daemons running)\n");
	}
	free(procs);
}

static void
check_awdl_iface(FILE *out)
{
	struct ifaddrs *ifa = NULL;
	if (getifaddrs(&ifa) != 0 || !ifa) {
		fprintf(out, "  awdl0: getifaddrs failed\n");
		return;
	}
	bool seen = false;
	for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
		if (!p->ifa_name || strcmp(p->ifa_name, "awdl0") != 0) {
			continue;
		}
		if (!seen) {
			fprintf(out, "  awdl0: flags=%#x (%s%s)\n",
			        p->ifa_flags,
			        (p->ifa_flags & IFF_UP) ? "UP" : "DOWN",
			        (p->ifa_flags & IFF_RUNNING) ? ",RUNNING" : "");
			seen = true;
		}
		if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET6) {
			char ip[INET6_ADDRSTRLEN];
			struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)p->ifa_addr;
			if (inet_ntop(AF_INET6, &s6->sin6_addr, ip, sizeof(ip))) {
				fprintf(out, "    inet6 %s\n", ip);
			}
		}
	}
	if (!seen) {
		fprintf(out, "  awdl0: interface not present\n");
	}
	freeifaddrs(ifa);
}

static void
probe_ir_dev(FILE *out, bool do_probe, char *summary, size_t sum_cap)
{
	if (summary && sum_cap) {
		snprintf(summary, sum_cap, "not_open");
	}
	struct stat st;
	if (stat(HAKIOS_IR_DEV_PATH, &st) != 0) {
		fprintf(out, "  %s: MISSING (errno=%d)\n", HAKIOS_IR_DEV_PATH, errno);
		if (summary && sum_cap) {
			snprintf(summary, sum_cap, "missing");
		}
		return;
	}
	fprintf(out, "  %s: present mode=%04o\n", HAKIOS_IR_DEV_PATH, (unsigned)(st.st_mode & 07777));
	int fd = open(HAKIOS_IR_DEV_PATH, O_RDWR);
	if (fd < 0) {
		fprintf(out, "  open(%s) failed: %s\n", HAKIOS_IR_DEV_PATH, strerror(errno));
		return;
	}
	if (do_probe) {
		struct hakios_ir_probe pi;
		memset(&pi, 0, sizeof(pi));
		if (ioctl(fd, HAKIOS_IR_IOC_PROBE, &pi) == 0) {
			fprintf(out,
			        "  probe: step=%u mode=%u fw=%#x ifdis=%#x dmaid=%#x hw0=%#x qup=%#x\n"
			        "         clk=%uHz div=%u sel=%u smmu=%u(bank%u) gpio83=%#x gpio173=%#x/%#x err=%d\n",
			        pi.step, pi.tx_mode, pi.fw_rev, pi.if_disable, pi.dma_if_en,
			        pi.hw_param_0, pi.qup_hw_ver, pi.clk_hz, pi.clk_div, pi.clk_sel,
			        pi.smmu_ok, pi.smmu_bank, pi.gpio83_cfg, pi.gpio173_cfg, pi.gpio173_io,
			        pi.last_errno);
			if (summary && sum_cap) {
				snprintf(summary, sum_cap,
				         "step=%u mode=%u fw=%#x clk=%u/%u smmu=%u g83=%#x g173=%#x/%#x err=%d",
				         pi.step, pi.tx_mode, pi.fw_rev, pi.clk_hz, pi.clk_div,
				         pi.smmu_ok, pi.gpio83_cfg, pi.gpio173_cfg, pi.gpio173_io,
				         pi.last_errno);
			}
		} else {
			fprintf(out, "  probe: ioctl failed: %s\n", strerror(errno));
		}
	}
	struct hakios_ir_status stinfo;
	memset(&stinfo, 0, sizeof(stinfo));
	if (ioctl(fd, HAKIOS_IR_IOC_GET_STATUS, &stinfo) == 0) {
		fprintf(out,
		        "  status: state=%u mode=%u sent=%u err_cnt=%u last_us=%u last_words=%u last_err=%d irq=%#x\n",
		        stinfo.state, stinfo.tx_mode, stinfo.frames_sent, stinfo.errors,
		        stinfo.last_tx_us, stinfo.last_words, stinfo.last_errno, stinfo.last_irq_stat);
	}
	close(fd);
}

int
main(int argc, char **argv)
{
	(void)setuid(0);
	(void)setgid(0);

	const char *section = "all";
	bool do_probe = true;
	bool to_console = false;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--section") == 0 && i + 1 < argc) {
			section = argv[++i];
		} else if (strcmp(argv[i], "--no-probe") == 0) {
			do_probe = false;
		} else if (strcmp(argv[i], "--to-console") == 0) {
			to_console = true;
		}
	}

	bool want_fp  = (strcmp(section, "all") == 0 || strcmp(section, "fp") == 0);
	bool want_ir  = (strcmp(section, "all") == 0 || strcmp(section, "ir") == 0);
	bool want_net = (strcmp(section, "all") == 0 || strcmp(section, "net") == 0);

	time_t now = time(NULL);
	struct tm tm_now;
	localtime_r(&now, &tm_now);
	char ts[64];
	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_now);

	char bootargs[1536] = {0};
	size_t blen = sizeof(bootargs) - 1;
	if (sysctlbyname("kern.bootargs", bootargs, &blen, NULL, 0) != 0) {
		snprintf(bootargs, sizeof(bootargs), "(unavailable)");
	}

	printf("=== Hyper-IOS Diagnostics (%s) [%s] ===\n", ts, section);
	printf("bootargs: %s\n\n", bootargs);

	size_t dlen = 0;
	char *dmesg = capture_dmesg(&dlen);
	char last_gfus[512] = {0};
	char ir_sum[256] = {0};
	char health_sum[192] = {0};

	if (want_fp) {
		static const char *const fp_summary_pat[] = { "gfus_summary" };
		static const char *const fp_pats[] = { "gfus", "qtee_sm8850", "goodix" };
		printf("[1. Fingerprint / QTEE (gfus_v1)]\n");
		print_matching_lines(stdout, dmesg, fp_summary_pat, 1, 5, last_gfus, sizeof(last_gfus));
		printf("-- detail (last 35 lines) --\n");
		print_matching_lines(stdout, dmesg, fp_pats, 3, 35, NULL, 0);
		printf("\n");
	}

	if (want_ir) {
		static const char *const ir_pats[] = { "hakios-ir" };
		printf("[2. Infrared (/dev/hakios-ir)]\n");
		probe_ir_dev(stdout, do_probe, ir_sum, sizeof(ir_sum));
		printf("-- dmesg --\n");
		print_matching_lines(stdout, dmesg, ir_pats, 1, 25, NULL, 0);
		printf("\n");
	}

	if (want_net) {
		static const char *const net_pats[] = {
			"awdl", "wifip2p", "redwood", "anisetted", "accessoryd", "carkitd"
		};
		printf("[3. 2FA / AWDL / Wireless CarPlay]\n");
		fprintf(stdout, "  libhakios-icloud.dylib: %s | disable_self_2fa: %s\n",
		        access("/hakios/lib/libhakios-icloud.dylib", R_OK) == 0 ? "present" : "MISSING",
		        access("/private/var/hakios_sapd/disable_self_2fa", F_OK) == 0 ? "YES (disabled)" : "no");
		check_anisetted_health(stdout, health_sum, sizeof(health_sum));
		check_awdl_iface(stdout);
		check_processes(stdout);
		printf("-- dmesg --\n");
		print_matching_lines(stdout, dmesg, net_pats, 6, 25, NULL, 0);
		printf("\n");
	}

	if (to_console) {
		int cfd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
		if (cfd >= 0) {
			char line[1024];
			int n = snprintf(line, sizeof(line),
			                 "hakios-diag: ts=%s | gfus=%s | ir=%s | 2fa=%s\n",
			                 ts,
			                 last_gfus[0] ? last_gfus : "none",
			                 ir_sum[0] ? ir_sum : "skip",
			                 health_sum[0] ? health_sum : "skip");
			if (n > 0) {
				(void)write(cfd, line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line)));
			}
			close(cfd);
		}
	}

	free(dmesg);
	return 0;
}
