/*
 * Stand-ins for the two closed security policies user space cannot do
 * without: AMFI and the Sandbox. On a device they are kexts that register
 * MAC policies of those names; system software talks to them through
 * __mac_syscall() and relies on what they decide.
 *
 * Neither stand-in is a security mechanism. This kernel runs whatever it is
 * given (see libkern/amfi/miniamfi.c); these only give the answers the Darwin
 * user space needs in order to run at all, plus optional stock-iOS Sandbox /
 * AMFI parity confinement for third-party App Store apps (/var/containers/Bundle/Application/).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/codesign.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kpi_socket.h>
#include <sys/priv.h>
#include <sys/proc_internal.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <sys/ubc_internal.h>
#include <sys/vnode_internal.h>
#include <netinet/in.h>
#include <libkern/libkern.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <mach/mach_time.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <mach/vm_param.h>
#include <kern/kalloc.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>  /* xnu-12377 internal VM API split */
#include <security/mac_framework.h>
#include <security/mac_policy.h>
#include "sandbox_blastdoor.h"
#include "MiniSandboxPolicyCore.h"

_Static_assert(FWRITE == RW_MSBX_FWRITE, "RW_MSBX_FWRITE must match BSD FWRITE");
_Static_assert(VWRITE == RW_MSBX_VWRITE, "RW_MSBX_VWRITE must match BSD VWRITE");
_Static_assert(AF_INET == RW_MSBX_AF_INET, "RW_MSBX_AF_INET must match BSD AF_INET");
_Static_assert(AF_INET6 == RW_MSBX_AF_INET6, "RW_MSBX_AF_INET6 must match BSD AF_INET6");
_Static_assert(makedev(0, 0) == RW_MSBX_CONSOLE_RDEV, "RW_MSBX_CONSOLE_RDEV must match /dev/console");
_Static_assert(CS_ADHOC == RW_MSBX_CS_ADHOC, "RW_MSBX_CS_ADHOC must match XNU CS_ADHOC");
_Static_assert(CS_VALIDATION_CATEGORY_PLATFORM == RW_MSBX_VALCAT_PLATFORM, "VALCAT_PLATFORM mismatch");
_Static_assert(CS_VALIDATION_CATEGORY_APP_STORE == RW_MSBX_VALCAT_APP_STORE, "VALCAT_APP_STORE mismatch");
_Static_assert(CS_MAX_TEAMID_LEN == RW_MSBX_MAX_TEAMID_LEN, "MAX_TEAMID_LEN mismatch");

static struct RwMiniSandboxState minisandbox_state;
static TUNABLE(uint32_t, miniamfi_app_no_platform, "miniamfi_app_no_platform", 1);
static TUNABLE(uint32_t, hakios_hide_jb_apps, "hakios_hide_jb_apps", 1);
static TUNABLE(uint32_t, rw_amfi_strict_apps, "amfi_strict_apps", 0);
static TUNABLE(uint32_t, minisandbox_log_verbose, "minisandbox_verbose", 0);

extern int csproc_get_validation_category(struct proc *, unsigned int *);

void minimac_policy_init(void);
bool rw_minimac_extract_teamid(const char *team_ent, const char *app_id_ent,
    char *out_buf, size_t out_size);
bool rw_minimac_should_hide_jb_path(proc_t p, const char *path);
bool rw_minimac_should_hide_mount(proc_t p, const char *mnton, const char *mntfrom,
    const char *fstype);
bool rw_minimac_is_app_store_hidden(proc_t p);
bool rw_minimac_jb_diag_active(void);
void rw_minimac_jb_diag_namei(proc_t p, const char *path, int kind);
void rw_minimac_jb_diag_csops(proc_t p, uint32_t ops, uint32_t flags);

#define RW_JB_DIAG_SLOTS 64u
#define RW_JB_DIAG_ENTRY_LEN 64u

static char rw_jb_diag_comm[32];
static uint32_t rw_jb_diag_enabled;
static uint32_t rw_jb_diag_count;
static uint32_t rw_jb_diag_total;
static char rw_jb_diag_ring[RW_JB_DIAG_SLOTS][RW_JB_DIAG_ENTRY_LEN];
static uint32_t rw_jb_diag2_count;
static uint32_t rw_jb_diag2_total;
static char rw_jb_diag2_ring[RW_JB_DIAG_SLOTS][RW_JB_DIAG_ENTRY_LEN];

bool
rw_minimac_is_app_store_hidden(proc_t p)
{
	if (hakios_hide_jb_apps == 0u || p == PROC_NULL) {
		return false;
	}
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	if (csproc_get_validation_category(p, &valcat) != 0) {
		return false;
	}
	return valcat == CS_VALIDATION_CATEGORY_APP_STORE;
}

bool
rw_minimac_jb_diag_active(void)
{
	return __atomic_load_n(&rw_jb_diag_enabled, __ATOMIC_RELAXED) != 0u;
}

static bool
rw_jb_diag_proc_matches(proc_t p)
{
	if (p == PROC_NULL || __atomic_load_n(&rw_jb_diag_enabled, __ATOMIC_RELAXED) == 0u) {
		return false;
	}
	if (rw_jb_diag_comm[0] == '\0') {
		return false;
	}
	return strcmp(p->p_comm, rw_jb_diag_comm) == 0 ||
	    strcmp(p->p_name, rw_jb_diag_comm) == 0;
}

static void
rw_jb_diag_push_ring(char ring[RW_JB_DIAG_SLOTS][RW_JB_DIAG_ENTRY_LEN],
    uint32_t *cntp, uint32_t *totp, char tag, char verdict, const char *detail)
{
	if (detail == NULL || detail[0] == '\0') {
		detail = "-";
	}
	char line[RW_JB_DIAG_ENTRY_LEN];
	line[0] = tag;
	line[1] = verdict;
	line[2] = ':';
	size_t i = 3u;
	for (size_t j = 0u; detail[j] != '\0' && i + 1u < sizeof(line); j++) {
		unsigned char c = (unsigned char)detail[j];
		line[i++] = (c >= 0x20u && c < 0x7fu) ? (char)c : '?';
	}
	line[i] = '\0';

	(void)__atomic_add_fetch(totp, 1u, __ATOMIC_RELAXED);
	uint32_t cnt = __atomic_load_n(cntp, __ATOMIC_ACQUIRE);
	if (cnt > RW_JB_DIAG_SLOTS) {
		cnt = RW_JB_DIAG_SLOTS;
	}
	for (uint32_t s = 0u; s < cnt; s++) {
		if (strncmp(ring[s], line, RW_JB_DIAG_ENTRY_LEN) == 0) {
			return;
		}
	}
	uint32_t slot = __atomic_fetch_add(cntp, 1u, __ATOMIC_ACQ_REL);
	if (slot < RW_JB_DIAG_SLOTS) {
		memcpy(ring[slot], line, i + 1u);
	}
}

static void
rw_jb_diag_push(char tag, char verdict, const char *detail)
{
	rw_jb_diag_push_ring(rw_jb_diag_ring, &rw_jb_diag_count, &rw_jb_diag_total,
	    tag, verdict, detail);
}

static void
rw_jb_diag_push_miss(const char *detail)
{
	rw_jb_diag_push_ring(rw_jb_diag2_ring, &rw_jb_diag2_count, &rw_jb_diag2_total,
	    'N', 'X', detail);
}

static void
rw_jb_diag_push_port(char verdict, uint16_t port)
{
	char pbuf[12];
	char rev[6];
	size_t n = 0u;
	uint16_t v = port;
	do {
		rev[n++] = (char)('0' + (v % 10u));
		v = (uint16_t)(v / 10u);
	} while (v != 0u && n < sizeof(rev));
	pbuf[0] = 'l';
	pbuf[1] = 'o';
	pbuf[2] = ':';
	size_t o = 3u;
	while (n > 0u) {
		pbuf[o++] = rev[--n];
	}
	pbuf[o] = '\0';
	rw_jb_diag_push('C', verdict, pbuf);
}

void
rw_minimac_jb_diag_namei(proc_t p, const char *path, int kind)
{
	if (!rw_jb_diag_proc_matches(p) || path == NULL) {
		return;
	}
	if (kind == 1) {
		rw_jb_diag_push('N', 'H', path);
		return;
	}
	if (rw_msbx_jb_diag_path_is_noise(path)) {
		return;
	}
	if (kind == 2) {
		rw_jb_diag_push('N', 'E', path);
	} else if (!rw_msbx_is_jb_hidden_path(path)) {
		rw_jb_diag_push_miss(path);
	}
}

void
rw_minimac_jb_diag_csops(proc_t p, uint32_t ops, uint32_t flags)
{
	if (!rw_jb_diag_proc_matches(p)) {
		return;
	}
	static const char hex[] = "0123456789abcdef";
	char buf[24];
	size_t o = 0u;
	buf[o++] = 'o';
	buf[o++] = 'p';
	buf[o++] = hex[(ops >> 4) & 0xfu];
	buf[o++] = hex[ops & 0xfu];
	buf[o++] = ':';
	for (int sh = 28; sh >= 0; sh -= 4) {
		buf[o++] = hex[(flags >> (unsigned int)sh) & 0xfu];
	}
	buf[o] = '\0';
	rw_jb_diag_push('C', 'S', buf);
}

bool
rw_minimac_extract_teamid(const char *team_ent, const char *app_id_ent,
    char *out_buf, size_t out_size)
{
	return rw_msbx_extract_teamid_from_entitlements(&minisandbox_state,
	    team_ent, app_id_ent, out_buf, out_size);
}

bool
rw_minimac_should_hide_jb_path(proc_t p, const char *path)
{
	if (hakios_hide_jb_apps == 0u || p == PROC_NULL ||
	    !rw_msbx_is_jb_hidden_path(path)) {
		return false;
	}
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	if (csproc_get_validation_category(p, &valcat) != 0) {
		return false;
	}
	return rw_msbx_should_hide_jb_path(&minisandbox_state,
	    (uint32_t)valcat, path, hakios_hide_jb_apps);
}

bool
rw_minimac_should_hide_mount(proc_t p, const char *mnton, const char *mntfrom,
    const char *fstype)
{
	bool diag = (p != PROC_NULL && rw_jb_diag_proc_matches(p));
	if (hakios_hide_jb_apps == 0u || p == PROC_NULL ||
	    !rw_msbx_is_hidden_mount_entry(mnton, mntfrom, fstype)) {
		if (diag && mnton != NULL) {
			rw_jb_diag_push('M', 'P', mnton);
		}
		return false;
	}
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	if (csproc_get_validation_category(p, &valcat) != 0) {
		if (diag && mnton != NULL) {
			rw_jb_diag_push('M', 'P', mnton);
		}
		return false;
	}
	bool hide = rw_msbx_should_hide_mount(&minisandbox_state,
	    (uint32_t)valcat, mnton, mntfrom, fstype, hakios_hide_jb_apps);
	if (diag && mnton != NULL) {
		rw_jb_diag_push('M', hide ? 'H' : 'P', mnton);
	}
	return hide;
}

static int
miniamfi_vnode_check_signature(struct vnode *vp, __unused struct label *label, __unused cpu_type_t cpu_type,
    struct cs_blob *cs_blob, unsigned int *cs_flags, __unused unsigned int *signer_type, __unused int flags,
    __unused unsigned int platform, __unused char **fatal_failure_desc, __unused size_t *fatal_failure_desc_len)
{
	if (cs_blob == NULL) {
		return 0;
	}
	/*
	 * Accepting a signature is what marks the process as signed; the
	 * kernel consults the signature of a process only when that is set.
	 * System binaries (/System, /Applications, /hakios, /var/jb) retain
	 * CS_PLATFORM_BINARY; App Store third-party bundles under
	 * /private/var/containers/Bundle/Application/ withhold it and carry
	 * CS_VALIDATION_CATEGORY_APP_STORE for stock parity & stealth.
	 */
	*cs_flags |= CS_SIGNED;
	char *pathbuf = NULL;
	const char *vpath = NULL;
	if (miniamfi_app_no_platform != 0u && vp != NULL) {
		pathbuf = kalloc_data(MAXPATHLEN, Z_WAITOK);
		if (pathbuf != NULL) {
			int pathlen = MAXPATHLEN;
			if (vn_getpath(vp, pathbuf, &pathlen) == 0) {
				vpath = pathbuf;
			}
		}
	}
	if (*cs_flags & CS_ADHOC) {
		if (rw_msbx_should_grant_platform_binary(&minisandbox_state,
		    *cs_flags, vpath, miniamfi_app_no_platform)) {
			*cs_flags |= CS_PLATFORM_BINARY;
		}
	}
	uint32_t valcat = rw_msbx_choose_validation_category(&minisandbox_state,
	    (*cs_flags & CS_PLATFORM_BINARY) != 0u, vpath);
	if (valcat != RW_MSBX_VALCAT_INVALID) {
		(void)csblob_set_validation_category(cs_blob, valcat);
	}
	if (pathbuf != NULL) {
		kfree_data(pathbuf, MAXPATHLEN);
	}
	return 0;
}

#define AMFI_SYSCALL_CHECK_DYLD_POLICY   0x5a
#define AMFI_SYSCALL_QUERY_BOOTARG_STATE 0x60
#define AMFI_SYSCALL_CONSTRAINT_MATCH    0x66

static int
miniamfi_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	struct {
		uint64_t input_flags;
		user_addr_t output_flags;
	} args;
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	if (p != NULL && hakios_hide_jb_apps != 0u) {
		(void)csproc_get_validation_category(p, &valcat);
	}
	uint64_t flags = rw_msbx_amfi_dyld_policy_flags(&minisandbox_state,
	    (uint32_t)valcat, hakios_hide_jb_apps, rw_amfi_strict_apps);
	uint64_t state = rw_msbx_amfi_bootarg_state(&minisandbox_state,
	    (uint32_t)valcat, hakios_hide_jb_apps);
	int error;

	if (call == AMFI_SYSCALL_QUERY_BOOTARG_STATE) {
		if (rw_jb_diag_proc_matches(p)) {
			rw_jb_diag_push('A', state == 0ULL ? '0' : 'P', "bootarg_0x60");
		}
		return copyout(&state, arg, sizeof(state));
	}
	if (call == AMFI_SYSCALL_CONSTRAINT_MATCH) {
		struct {
			uint8_t     token[32];
			user_addr_t constraint;
			uint32_t    constraint_size;
			uint32_t    pad;
			user_addr_t result;
			uint32_t    result_size;
		} match;
		uint32_t matched = 0;

		error = copyin(arg, &match, sizeof(match));
		if (error == 0 && match.result != 0 && match.result_size >= sizeof(matched)) {
			error = copyout(&matched, match.result, sizeof(matched));
		}
		return error;
	}
	if (call != AMFI_SYSCALL_CHECK_DYLD_POLICY) {
		if (rw_jb_diag_proc_matches(p)) {
			rw_jb_diag_push('A', 'U', "other_amfi_call");
		}
		return ENOPOLICY;
	}
	if (rw_jb_diag_proc_matches(p)) {
		rw_jb_diag_push('A', flags == 0x001ULL ? '1' : 'P', "dyld_policy_0x5a");
	}
	{
		uint32_t strict = 0;

		if (PE_parse_boot_argn("inject_strict", &strict, sizeof(strict)) && strict && p != NULL &&
		    strcmp(proc_best_name(p), "backboardd") == 0) {
			flags &= ~0x20ULL;
		}
	}
	error = copyin(arg, &args, sizeof(args));
	if (error == 0) {
		error = copyout(&flags, args.output_flags, sizeof(flags));
	}
	return error;
}

static const struct mac_policy_ops miniamfi_ops = {
	.mpo_vnode_check_signature = miniamfi_vnode_check_signature,
	.mpo_policy_syscall = miniamfi_policy_syscall,
};

SECURITY_READ_ONLY_LATE(static struct mac_policy_conf) miniamfi_conf = {
	.mpc_name = "AMFI",
	.mpc_fullname = "Apple Mobile File Integrity (stand-in)",
	.mpc_ops = &miniamfi_ops,
};
SECURITY_READ_ONLY_LATE(static mac_policy_handle_t) miniamfi_handle;

#define SANDBOX_SYSCALL_CONTAINER_PATH  4
#define SANDBOX_CONTAINER_VARIABLE      "CFFIXED_USER_HOME="
#define SANDBOX_EXECUTABLE_VARIABLE     "executable_path="
#define SANDBOX_HOME_VARIABLE           "HOME="
#define SANDBOX_HOME_DEFAULT            "/private/var/mobile"
#define SANDBOX_NO_ANSWER               "com.apple.Safari.History"

static int
minisandbox_container_path(user_addr_t arg)
{
	struct {
		int64_t     pid;
		uint64_t    pidversion;
		user_addr_t buffer;
		user_size_t size;
		uint64_t    check_pidversion;
	} args;
	const size_t prefix_len = sizeof(SANDBOX_CONTAINER_VARIABLE) - 1;
	proc_t p;
	task_t task;
	vm_map_t map;
	vm_map_copy_t copy = NULL;
	vm_offset_t strings = 0;
	vm_size_t strings_size;
	user_addr_t user_stack;
	size_t argslen, len, home_len = 0;
	const char *s, *end, *home = NULL;
	int error, appex = 0, none;

	error = copyin(arg, &args, sizeof(args));
	if (error) {
		return error;
	}
	p = proc_find((int)args.pid);
	if (p == PROC_NULL) {
		return ESRCH;
	}
	if (args.check_pidversion && (uint64_t)proc_pidversion(p) != args.pidversion) {
		proc_rele(p);
		return ESRCH;
	}
	none = proc_getpid(p) == proc_selfpid() && strcmp(proc_best_name(p), SANDBOX_NO_ANSWER) == 0;
	user_stack = p->user_stack;
	argslen = p->p_argslen;
	task = proc_task(p);
	if (user_stack == 0 || argslen == 0 || task == TASK_NULL) {
		proc_rele(p);
		return 0;
	}
	task_reference(task);
	proc_rele(p);
	map = get_task_map_reference(task);
	task_deallocate(task);
	if (map == VM_MAP_NULL) {
		return 0;
	}
	strings_size = vm_map_round_page(argslen, vm_map_page_mask(map));
	if (kmem_alloc(kernel_map, &strings, strings_size, KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_BSD) != KERN_SUCCESS) {
		vm_map_deallocate(map);
		return ENOMEM;
	}
	if (vm_map_copyin(map, (vm_map_address_t)(user_stack - strings_size), strings_size, FALSE, &copy) != KERN_SUCCESS) {
		copy = NULL;
	}
	vm_map_deallocate(map);
	if (copy == NULL || vm_map_copy_overwrite(kernel_map, strings, copy, strings_size, FALSE) != KERN_SUCCESS) {
		if (copy != NULL) {
			vm_map_copy_discard(copy);
		}
		kmem_free(kernel_map, strings, strings_size);
		return 0;
	}

	end = (const char *)(strings + strings_size);
	for (s = end - argslen; s < end; s += len + 1) {
		len = strnlen(s, end - s);
		if (len > prefix_len && s + len < end && strncmp(s, SANDBOX_CONTAINER_VARIABLE, prefix_len) == 0) {
			s += prefix_len;
			len -= prefix_len;
			error = len < args.size ? copyout(s, args.buffer, len + 1) : ENAMETOOLONG;
			appex = none = 0;
			break;
		}
		if (s == end - argslen && strncmp(s, SANDBOX_EXECUTABLE_VARIABLE, sizeof(SANDBOX_EXECUTABLE_VARIABLE) - 1) == 0) {
			appex = strnstr(s, ".appex/", len) != NULL;
		} else if (home == NULL && len > sizeof(SANDBOX_HOME_VARIABLE) && s + len < end &&
		    strncmp(s, SANDBOX_HOME_VARIABLE "/", sizeof(SANDBOX_HOME_VARIABLE)) == 0) {
			home = s + sizeof(SANDBOX_HOME_VARIABLE) - 1;
			home_len = len - (sizeof(SANDBOX_HOME_VARIABLE) - 1);
		}
	}
	if (appex) {
		if (home == NULL) {
			home = SANDBOX_HOME_DEFAULT;
			home_len = sizeof(SANDBOX_HOME_DEFAULT) - 1;
		}
		error = home_len < args.size ? copyout(home, args.buffer, home_len + 1) : ENAMETOOLONG;
	} else if (none) {
		static uint32_t said;

		error = ESRCH;
		if (said == 0) {
			said = 1;
			printf("minisandbox: %s[%d]: has no container path here, told so (it asks LaunchServices)\n", SANDBOX_NO_ANSWER, (int)args.pid);
		}
	}
	kmem_free(kernel_map, strings, strings_size);
	return error;
}

#define SANDBOX_SYSCALL_EXTENSION_ISSUE         5
#define SANDBOX_SYSCALL_EXTENSION_CONSUME       6
#define SANDBOX_EXTENSION_TOKEN_MAX             2048
static uint64_t minisandbox_extensions;

static int
minisandbox_extension_issue(user_addr_t arg)
{
	struct {
		user_addr_t class_name;
		uint64_t    type;
		user_addr_t data;
		uint64_t    flags;
		user_addr_t token;
		uint64_t    pid;
		uint64_t    pidversion;
	} args;
	char class_name[128], token[256];
	size_t done = 0;
	int n;

	if (copyin(arg, &args, sizeof(args)) != 0 || args.token == 0 || args.type > 4 ||
	    copyinstr(args.class_name, class_name, sizeof(class_name), &done) != 0 || strncmp(class_name, "com.apple.", 10) != 0) {
		return 0;
	}
	n = snprintf(token, sizeof(token), "%016llx;%08llx;%s", (unsigned long long)os_atomic_inc(&minisandbox_extensions, relaxed),
	    (unsigned long long)args.type, class_name);
	(void)os_atomic_inc(&minisandbox_state.sbIssueOk, relaxed);
	return copyout(token, args.token, (size_t)n + 1);
}

static int
minisandbox_extension_consume(user_addr_t arg)
{
	struct {
		user_addr_t token;
		uint64_t    length;
		user_addr_t handle;
	} args;
	char first;
	int64_t handle;

	if (copyin(arg, &args, sizeof(args)) != 0 || args.handle == 0 || args.length < 2 || args.length > SANDBOX_EXTENSION_TOKEN_MAX ||
	    copyin(args.token, &first, 1) != 0) {
		return 0;
	}
	handle = (int64_t)os_atomic_inc(&minisandbox_extensions, relaxed);
	(void)os_atomic_inc(&minisandbox_state.sbConsumeOk, relaxed);
	return copyout(&handle, args.handle, sizeof(handle));
}

#define SANDBOX_SYSCALL_CHECK                   2
static TUNABLE(uint32_t, minisandbox_blastdoor, "sandbox_blastdoor", 1);
static TUNABLE(uint32_t, minisandbox_awdl, "awdl", 0);

static int
minisandbox_check(user_addr_t arg)
{
	struct sandbox_check_args args;
	char name[2 * MAXCOMLEN + 1];
	char opbuf[96];
	const char *op_str = NULL;
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	uint64_t sandboxed = 1;
	static uint32_t said;
	int error;

	if (copyin(arg, &args, sizeof(args)) != 0) {
		return 0;
	}
	name[0] = '\0';
	if (args.pid != 0 && args.pid <= 0x7fffffffULL) {
		proc_best_name_for_pid((int)args.pid, name, sizeof(name));
		if (hakios_hide_jb_apps != 0u) {
			proc_t tp = proc_find((int)args.pid);
			if (tp != PROC_NULL) {
				(void)csproc_get_validation_category(tp, &valcat);
				proc_rele(tp);
			}
		}
	}
	bool is_self = (args.pid != 0 && (int)args.pid == proc_selfpid());
	if (args.operation == 0) {
		bool blast = (minisandbox_blastdoor || minisandbox_awdl) &&
		    (sandbox_blastdoor_sandboxed(&args, name, minisandbox_blastdoor) ||
		     sandbox_wifip2pd_sandboxed(&args, name, minisandbox_awdl));
		bool app_confined = rw_msbx_sandbox_check_should_deny((uint32_t)valcat,
		    NULL, is_self, hakios_hide_jb_apps);
		if (rw_jb_diag_proc_matches(current_proc())) {
			rw_jb_diag_push('B', (blast || app_confined) ? '1' : '0', "NULL");
		}
		if (!blast && !app_confined) {
			return 0;
		}
		error = copyout(&sandboxed, (user_addr_t)args.result, sizeof(sandboxed));
		if (blast && said < 8) {
			said++;
			printf("minisandbox: %s[%d] answered \"sandboxed\" (%d; boot-arg sandbox_blastdoor=0 says it is not)\n", name,
			    (int)args.pid, error);
		}
		return error;
	}
	if (valcat == CS_VALIDATION_CATEGORY_APP_STORE && hakios_hide_jb_apps != 0u) {
		size_t oplen = 0;
		opbuf[0] = '\0';
		if (copyinstr((user_addr_t)args.operation, opbuf, sizeof(opbuf), &oplen) == 0) {
			op_str = opbuf;
		}
		bool deny = (op_str != NULL &&
		    rw_msbx_sandbox_check_should_deny((uint32_t)valcat, op_str, is_self, hakios_hide_jb_apps));
		if (rw_jb_diag_proc_matches(current_proc())) {
			rw_jb_diag_push('B', deny ? '1' : '0', op_str != NULL ? op_str : "?");
		}
		if (deny) {
			(void)copyout(&sandboxed, (user_addr_t)args.result, sizeof(sandboxed));
		}
	}
	return 0;
}

static int
minisandbox_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	if (rw_msbx_record_syscall_first_seen(&minisandbox_state, call, minisandbox_log_verbose)) {
		printf("minisandbox: request %d (first seen from %s[%d]): %s\n", call, p->p_comm, proc_getpid(p),
		    call == SANDBOX_SYSCALL_CHECK || call == SANDBOX_SYSCALL_CONTAINER_PATH ||
		    call == SANDBOX_SYSCALL_EXTENSION_ISSUE ||
		    call == SANDBOX_SYSCALL_EXTENSION_CONSUME ? "answered" : "allowed");
	}
	if (call == SANDBOX_SYSCALL_CHECK) {
		return minisandbox_check(arg);
	}
	if (call == SANDBOX_SYSCALL_CONTAINER_PATH) {
		return minisandbox_container_path(arg);
	}
	if (call == SANDBOX_SYSCALL_EXTENSION_ISSUE) {
		return minisandbox_extension_issue(arg);
	}
	if (call == SANDBOX_SYSCALL_EXTENSION_CONSUME) {
		return minisandbox_extension_consume(arg);
	}
	return 0;
}

extern kern_return_t miniamfi_entitlement_boolean(struct proc *proc, const char *name);

static const struct {
	int priv;
	const char *entitlement;
} minisandbox_privileges[] = {
	{ PRIV_PROC_UUID_POLICY, "com.apple.private.kernel.uuid-policy" },
	{ PRIV_GLOBAL_PROC_INFO, "com.apple.private.kernel.global-proc-info" },
	{ PRIV_SYSTEM_OVERRIDE, "com.apple.private.kernel.system-override" },
	{ PRIV_HW_DEBUG_DATA, "com.apple.private.kernel.hw-debug-data" },
	{ PRIV_SELECTIVE_FORCED_IDLE, "com.apple.private.kernel.selective-forced-idle" },
	{ PRIV_DARKBOOT, "com.apple.private.kernel.darkboot" },
	{ PRIV_AUDIO_LATENCY, "com.apple.private.kernel.audio_latency" },
	{ PRIV_KTRACE_BACKGROUND, "com.apple.private.kernel.ktrace-background" },
	{ PRIV_SETPRIORITY_DARWIN_ROLE, "com.apple.private.kernel.setpriority-darwin-role" },
	{ PRIV_PACKAGE_EXTENSIONS, "com.apple.private.kernel.set-package-extensions" },
	{ PRIV_TRIM_ACTIVE_FILE, "com.apple.private.apfs.trim-active-file" },
	{ PRIV_PROC_CPUMON_OVERRIDE, "com.apple.private.kernel.override-cpumon" },
	{ PRIV_VM_PRESSURE, "vm-pressure-level" },
	{ PRIV_VM_JETSAM, "com.apple.private.kernel.jetsam" },
	{ PRIV_NET_PRIVILEGED_TRAFFIC_CLASS, "com.apple.private.network.privileged-traffic-class" },
	{ PRIV_NET_PRIVILEGED_SOCKET_DELEGATE, "com.apple.private.network.socket-delegate" },
	{ PRIV_NET_INTERFACE_CONTROL, "com.apple.private.network.interface-control" },
	{ PRIV_NET_PRIVILEGED_NETWORK_STATISTICS, "com.apple.private.network.statistics" },
	{ PRIV_NET_PRIVILEGED_NECP_POLICIES, "com.apple.private.necp.policies" },
	{ PRIV_NET_RESTRICTED_AWDL, "com.apple.private.network.awdl.restricted" },
	{ PRIV_NET_QOSMARKING_POLICY_OVERRIDE, "com.apple.private.network.qos-marking-policy-override" },
	{ PRIV_NET_RESTRICTED_MULTIPATH_EXTENDED, "com.apple.developer.networking.multipath_extended" },
	{ PRIV_NET_RESTRICTED_ROUTE_NC_READ, "com.apple.developer.networking.route_nc_read" },
	{ PRIV_NET_VALIDATED_RESOLVER, "com.apple.private.validated-resolver" },
	{ PRIV_NET_CUSTOM_PROTOCOL, "com.apple.developer.networking.custom-protocol" },
	{ PRIV_NET_PRIVILEGED_NECP_DROP_ALL_BYPASS, "com.apple.private.necp.drop_all_bypass" },
	{ PRIV_NET_PRIVILEGED_IPSEC_WAKE_PACKET, "com.apple.private.network.ipsec-wake-packet" },
	{ PRIV_NETINET_RESERVEDPORT, "com.apple.private.network.reserved-port" },
	{ PRIV_NETINET_TCP_KA_OFFLOAD, "com.apple.developer.networking.tcp_ka_offload" },
	{ PRIV_SKYWALK_REGISTER_USER_PIPE, "com.apple.private.skywalk.register-user-pipe" },
	{ PRIV_SKYWALK_REGISTER_KERNEL_PIPE, "com.apple.private.skywalk.register-kernel-pipe" },
	{ PRIV_SKYWALK_REGISTER_NET_IF, "com.apple.private.skywalk.register-net-if" },
	{ PRIV_SKYWALK_REGISTER_FLOW_SWITCH, "com.apple.private.skywalk.register-flow-switch" },
	{ PRIV_SKYWALK_OBSERVE_ALL, "com.apple.private.skywalk.observe-all" },
	{ PRIV_SKYWALK_OBSERVE_STATS, "com.apple.private.skywalk.observe-stats" },
	{ PRIV_VFS_OPEN_BY_ID, "com.apple.private.vfs.open-by-id" },
	{ PRIV_VFS_MOVE_DATA_EXTENTS, "com.apple.private.vfs.move-data-extents" },
	{ PRIV_VFS_SNAPSHOT, "com.apple.private.vfs.snapshot" },
	{ PRIV_VFS_DATALESS_RESOLVER, "com.apple.private.vfs.dataless-resolver" },
	{ PRIV_VFS_SETSIZE, "com.apple.private.vfs.setsize" },
};
static TUNABLE(uint32_t, minisandbox_by_entitlement, "privs", 1);

static int
minisandbox_priv_grant(kauth_cred_t cred, int priv)
{
	proc_t proc = current_proc();

	if (priv == PRIV_GLOBAL_PROC_INFO && hakios_hide_jb_apps != 0u && proc != PROC_NULL) {
		unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
		if (csproc_get_validation_category(proc, &valcat) == 0 &&
		    rw_msbx_should_deny_app_global_proc_info(&minisandbox_state,
		    (uint32_t)valcat, hakios_hide_jb_apps)) {
			if (rw_jb_diag_proc_matches(proc)) {
				rw_jb_diag_push('P', 'D', "PRIV_GLOBAL_PROC_INFO");
			}
			return EPERM;
		}
	}
	if (priv == PRIV_WORK_INTERVAL) {
		return 0;
	}
	for (unsigned i = 0; minisandbox_by_entitlement && cred == kauth_cred_get() &&
	    i < sizeof(minisandbox_privileges) / sizeof(minisandbox_privileges[0]); i++) {
		if (minisandbox_privileges[i].priv == priv) {
			if (miniamfi_entitlement_boolean(proc, minisandbox_privileges[i].entitlement) == KERN_SUCCESS) {
				return 0;
			}
			break;
		}
	}
	if (rw_msbx_record_priv_refused(&minisandbox_state, (int32_t)priv)) {
		printf("minisandbox: privilege %d refused to %s[%d] (first time)\n", priv, proc->p_comm,
		    proc_getpid(proc));
	}
	return EPERM;
}

static int
minisandbox_system_check_sysctlbyname(__unused kauth_cred_t cred,
    const char *namestring, __unused int *name, __unused size_t namelen,
    __unused user_addr_t oldctl, __unused size_t oldlen,
    user_addr_t newctl, size_t newlen)
{
	if (namestring == NULL || newctl != 0 || newlen != 0) {
		return 0;
	}
	proc_t proc = current_proc();
	bool diag = (proc != PROC_NULL && rw_jb_diag_proc_matches(proc) &&
	    !rw_msbx_jb_diag_sysctl_is_noise(namestring));
	if (namestring[0] != 'k') {
		if (diag) {
			rw_jb_diag_push('S', 'P', namestring);
		}
		return 0;
	}
	bool is_bootargs = (strcmp(namestring, RW_MSBX_BOOTARGS_SYSCTL) == 0);
	bool is_cand = is_bootargs ||
	    strcmp(namestring, RW_MSBX_EXEC_INJECT_SYSCTL) == 0 ||
	    strncmp(namestring, "kern.proc.", 10u) == 0;
	if (!is_cand) {
		if (diag) {
			rw_jb_diag_push('S', 'P', namestring);
		}
		return 0;
	}
	if (proc == PROC_NULL) {
		return 0;
	}
	if (is_bootargs && minisandbox_log_verbose == 0u &&
	    rw_msbx_should_deny_bootargs_sysctl(&minisandbox_state, namestring,
	    false, proc->p_comm, proc->p_name, minisandbox_log_verbose)) {
		return EPERM;
	}
	if (hakios_hide_jb_apps != 0u) {
		unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
		if (csproc_get_validation_category(proc, &valcat) == 0 &&
		    rw_msbx_should_deny_app_sysctl(&minisandbox_state, (uint32_t)valcat,
		    namestring, false, hakios_hide_jb_apps)) {
			if (diag) {
				rw_jb_diag_push('S', 'D', namestring);
			}
			return EPERM;
		}
	}
	if (diag) {
		rw_jb_diag_push('S', 'P', namestring);
	}
	return 0;
}

static int
minisandbox_vnode_check_open(__unused kauth_cred_t cred, struct vnode *vp,
    __unused struct label *label, int acc_mode)
{
	if (vp == NULL) {
		return 0;
	}
	if ((acc_mode & FWRITE) == 0) {
		if (vp->v_type == VDIR && hakios_hide_jb_apps != 0u) {
			proc_t proc = current_proc();
			unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
			if (proc != PROC_NULL &&
			    csproc_get_validation_category(proc, &valcat) == 0 &&
			    valcat == CS_VALIDATION_CATEGORY_APP_STORE) {
				char pathbuf[256];
				int pathlen = (int)sizeof(pathbuf);
				if (vn_getpath(vp, pathbuf, &pathlen) == 0) {
					bool deny = rw_msbx_should_deny_app_dir_read(&minisandbox_state,
					    (uint32_t)valcat, pathbuf, hakios_hide_jb_apps);
					if (rw_jb_diag_proc_matches(proc) &&
					    (deny || !rw_msbx_jb_diag_path_is_noise(pathbuf))) {
						rw_jb_diag_push('O', deny ? 'D' : 'P', pathbuf);
					}
					if (deny) {
						return EPERM;
					}
				}
			}
		}
		return 0;
	}
	if (vp->v_type == VCHR) {
		uint32_t rdev = (uint32_t)vnode_specrdev(vp);
		if (rdev != RW_MSBX_CONSOLE_RDEV) {
			return 0;
		}
		proc_t proc = current_proc();
		if (proc == PROC_NULL) {
			return 0;
		}
		if (rw_msbx_should_deny_console_open(&minisandbox_state, true, rdev, acc_mode,
		    proc->p_comm, proc->p_name, minisandbox_log_verbose)) {
			return EPERM;
		}
		return 0;
	}
	if (vp->v_type == VREG && hakios_hide_jb_apps != 0u) {
		proc_t proc = current_proc();
		unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
		if (proc == PROC_NULL ||
		    csproc_get_validation_category(proc, &valcat) != 0 ||
		    valcat != CS_VALIDATION_CATEGORY_APP_STORE) {
			return 0;
		}
		char pathbuf[384];
		int pathlen = (int)sizeof(pathbuf);
		if (vn_getpath(vp, pathbuf, &pathlen) == 0) {
			bool deny = rw_msbx_should_deny_app_write(&minisandbox_state, (uint32_t)valcat,
			    pathbuf, false, hakios_hide_jb_apps);
			if (rw_jb_diag_proc_matches(proc) && (deny || !rw_msbx_jb_diag_path_is_noise(pathbuf))) {
				rw_jb_diag_push('W', deny ? 'D' : 'P', pathbuf);
			}
			if (deny) {
				return EPERM;
			}
		}
	}
	return 0;
}

static int
minisandbox_vnode_check_create(__unused kauth_cred_t cred, struct vnode *dvp,
    __unused struct label *dlabel, __unused struct componentname *cnp,
    __unused struct vnode_attr *vap)
{
	if (hakios_hide_jb_apps == 0u || dvp == NULL) {
		return 0;
	}
	proc_t proc = current_proc();
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	if (proc == PROC_NULL ||
	    csproc_get_validation_category(proc, &valcat) != 0 ||
	    valcat != CS_VALIDATION_CATEGORY_APP_STORE) {
		return 0;
	}
	char pathbuf[384];
	int pathlen = (int)sizeof(pathbuf);
	if (vn_getpath(dvp, pathbuf, &pathlen) == 0) {
		bool deny = rw_msbx_should_deny_app_write(&minisandbox_state, (uint32_t)valcat,
		    pathbuf, true, hakios_hide_jb_apps);
		if (rw_jb_diag_proc_matches(proc) && (deny || !rw_msbx_jb_diag_path_is_noise(pathbuf))) {
			rw_jb_diag_push('K', deny ? 'D' : 'P', pathbuf);
		}
		if (deny) {
			return EPERM;
		}
	}
	return 0;
}

static int
minisandbox_vnode_check_access(__unused kauth_cred_t cred, struct vnode *vp,
    __unused struct label *label, int acc_mode)
{
	if (hakios_hide_jb_apps == 0u || vp == NULL || (acc_mode & VWRITE) == 0) {
		return 0;
	}
	proc_t proc = current_proc();
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	if (proc == PROC_NULL ||
	    csproc_get_validation_category(proc, &valcat) != 0 ||
	    valcat != CS_VALIDATION_CATEGORY_APP_STORE) {
		return 0;
	}
	char pathbuf[384];
	int pathlen = (int)sizeof(pathbuf);
	if (vn_getpath(vp, pathbuf, &pathlen) == 0) {
		bool deny = rw_msbx_should_deny_app_write(&minisandbox_state, (uint32_t)valcat,
		    pathbuf, false, hakios_hide_jb_apps);
		if (rw_jb_diag_proc_matches(proc) && (deny || !rw_msbx_jb_diag_path_is_noise(pathbuf))) {
			rw_jb_diag_push('X', deny ? 'D' : 'P', pathbuf);
		}
		if (deny) {
			return EACCES;
		}
	}
	return 0;
}

static int
minisandbox_vnode_check_readdir(__unused kauth_cred_t cred, struct vnode *dvp,
    __unused struct label *dlabel)
{
	if (hakios_hide_jb_apps == 0u || dvp == NULL) {
		return 0;
	}
	proc_t proc = current_proc();
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	if (proc == PROC_NULL ||
	    csproc_get_validation_category(proc, &valcat) != 0 ||
	    valcat != CS_VALIDATION_CATEGORY_APP_STORE) {
		return 0;
	}
	char pathbuf[384];
	int pathlen = (int)sizeof(pathbuf);
	if (vn_getpath(dvp, pathbuf, &pathlen) == 0) {
		bool deny = rw_msbx_should_deny_app_readdir(&minisandbox_state, (uint32_t)valcat,
		    pathbuf, hakios_hide_jb_apps);
		if (rw_jb_diag_proc_matches(proc) && (deny || !rw_msbx_jb_diag_path_is_noise(pathbuf))) {
			rw_jb_diag_push('R', deny ? 'D' : 'P', pathbuf);
		}
		if (deny) {
			return EPERM;
		}
	}
	return 0;
}

static int
minisandbox_proc_check_fork(__unused kauth_cred_t cred, struct proc *proc)
{
	if (hakios_hide_jb_apps == 0u || proc == PROC_NULL) {
		return 0;
	}
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	if (csproc_get_validation_category(proc, &valcat) != 0) {
		return 0;
	}
	if (rw_msbx_should_deny_app_fork(&minisandbox_state, (uint32_t)valcat,
	    hakios_hide_jb_apps)) {
		if (rw_jb_diag_proc_matches(proc)) {
			rw_jb_diag_push('F', 'D', "fork");
		}
		return EPERM;
	}
	return 0;
}

static int
minisandbox_socket_check_connect(__unused kauth_cred_t cred, __unused socket_t so,
    __unused struct label *socklabel, struct sockaddr *addr)
{
	if (hakios_hide_jb_apps == 0u || addr == NULL) {
		return 0;
	}
	uint32_t fam = (uint32_t)addr->sa_family;
	uint16_t port = 0u;
	uint32_t ipv4 = 0u;
	const uint8_t *ipv6 = NULL;
	bool is_lo = false;
	if (fam == AF_INET) {
		if (addr->sa_len < sizeof(struct sockaddr_in)) {
			return 0;
		}
		const struct sockaddr_in *sin = (const struct sockaddr_in *)addr;
		port = ntohs(sin->sin_port);
		ipv4 = ntohl(sin->sin_addr.s_addr);
		is_lo = rw_msbx_is_loopback_ipv4(ipv4);
	} else if (fam == AF_INET6) {
		if (addr->sa_len < sizeof(struct sockaddr_in6)) {
			return 0;
		}
		const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)addr;
		port = ntohs(sin6->sin6_port);
		ipv6 = (const uint8_t *)&sin6->sin6_addr;
		is_lo = rw_msbx_is_loopback_ipv6(ipv6);
	} else {
		return 0;
	}
	if (!is_lo) {
		return 0;
	}
	proc_t proc = current_proc();
	bool diag = (proc != PROC_NULL && rw_jb_diag_proc_matches(proc));
	if (!rw_msbx_is_jb_probe_port(port)) {
		if (diag) {
			rw_jb_diag_push_port('P', port);
		}
		return 0;
	}
	unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
	if (proc == PROC_NULL || csproc_get_validation_category(proc, &valcat) != 0) {
		return 0;
	}
	if (rw_msbx_should_deny_app_connect(&minisandbox_state, (uint32_t)valcat,
	    fam, port, ipv4, ipv6, hakios_hide_jb_apps)) {
		if (diag) {
			rw_jb_diag_push_port('D', port);
		}
		return ECONNREFUSED;
	}
	return 0;
}

static int
minisandbox_iokit_check_filter_properties(__unused kauth_cred_t cred,
    __unused io_object_t entry)
{
	proc_t proc = current_proc();
	if (proc == PROC_NULL) {
		return 0;
	}
	if (rw_jb_diag_proc_matches(proc)) {
		return 1;
	}
	if (hakios_hide_jb_apps != 0u && rw_minimac_is_app_store_hidden(proc)) {
		return 1;
	}
	return 0;
}

static int
minisandbox_iokit_check_get_property(__unused kauth_cred_t cred,
    __unused io_object_t entry, const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return 0;
	}
	proc_t proc = current_proc();
	if (proc == PROC_NULL) {
		return 0;
	}
	bool diag = rw_jb_diag_proc_matches(proc) && rw_msbx_iokit_prop_is_diag_interesting(name);
	bool deny = false;
	if (hakios_hide_jb_apps != 0u && rw_msbx_is_hidden_iokit_prop(name)) {
		unsigned int valcat = CS_VALIDATION_CATEGORY_INVALID;
		if (csproc_get_validation_category(proc, &valcat) == 0 &&
		    rw_msbx_should_deny_iokit_prop(&minisandbox_state, (uint32_t)valcat,
		    name, hakios_hide_jb_apps)) {
			deny = true;
		}
	}
	if (diag) {
		rw_jb_diag_push('I', deny ? 'D' : 'P', name);
	}
	return deny ? EPERM : 0;
}

static int
nx789j_minimac_stats_sysctl SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	char line[448];
	uint64_t deny = __atomic_load_n(&minisandbox_state.img4ConsoleDenied, __ATOMIC_RELAXED);
	uint64_t ba_deny = __atomic_load_n(&minisandbox_state.img4BootargsDenied, __ATOMIC_RELAXED);
	uint64_t app_no_plat = __atomic_load_n(&minisandbox_state.appNoPlatformCount, __ATOMIC_RELAXED);
	uint64_t app_valcat = __atomic_load_n(&minisandbox_state.appValCatCount, __ATOMIC_RELAXED);
	uint64_t teamid_synth = __atomic_load_n(&minisandbox_state.teamidSynthCount, __ATOMIC_RELAXED);
	uint64_t jb_hide = __atomic_load_n(&minisandbox_state.jbHideCount, __ATOMIC_RELAXED);
	uint64_t jb_fork = __atomic_load_n(&minisandbox_state.jbForkDenyCount, __ATOMIC_RELAXED);
	uint64_t jb_wr = __atomic_load_n(&minisandbox_state.jbWriteDenyCount, __ATOMIC_RELAXED);
	uint64_t jb_port = __atomic_load_n(&minisandbox_state.jbPortDenyCount, __ATOMIC_RELAXED);
	uint64_t jb_sysctl = __atomic_load_n(&minisandbox_state.jbSysctlDenyCount, __ATOMIC_RELAXED);
	uint64_t jb_rd = __atomic_load_n(&minisandbox_state.jbReaddirDenyCount, __ATOMIC_RELAXED);
	uint64_t jb_mnt = __atomic_load_n(&minisandbox_state.jbMountHideCount, __ATOMIC_RELAXED);
	uint64_t jb_pi = __atomic_load_n(&minisandbox_state.jbProcInfoDenyCount, __ATOMIC_RELAXED);
	uint64_t jb_amfi = __atomic_load_n(&minisandbox_state.jbAmfiParityCount, __ATOMIC_RELAXED);
	uint64_t jb_iokit = __atomic_load_n(&minisandbox_state.jbIokitDenyCount, __ATOMIC_RELAXED);
	uint64_t iss_ok = __atomic_load_n(&minisandbox_state.sbIssueOk, __ATOMIC_RELAXED);
	uint64_t con_ok = __atomic_load_n(&minisandbox_state.sbConsumeOk, __ATOMIC_RELAXED);
	uint64_t sb_err = __atomic_load_n(&minisandbox_state.sbErrCount, __ATOMIC_RELAXED);
	uint64_t mask = __atomic_load_n(&minisandbox_state.seenSyscallMask, __ATOMIC_RELAXED);
	uint32_t pdeny = __atomic_load_n(&minisandbox_state.privSeenCount, __ATOMIC_RELAXED);
	int n = snprintf(line, sizeof(line),
	    "img4_cons_deny=%llu sb_ok=%llu/%llu sb_err=%llu req_mask=0x%llx priv_deny=%u img4_ba_deny=%llu app_no_plat=%llu app_valcat=%llu teamid_synth=%llu jb_hide=%llu jb_fork=%llu jb_wr=%llu jb_port=%llu jb_sysctl=%llu jb_rd=%llu jb_mnt=%llu jb_pi=%llu jb_amfi=%llu jb_iokit=%llu amfi_strict=%u",
	    (unsigned long long)deny, (unsigned long long)iss_ok, (unsigned long long)con_ok,
	    (unsigned long long)sb_err, (unsigned long long)mask, (unsigned int)pdeny,
	    (unsigned long long)ba_deny, (unsigned long long)app_no_plat, (unsigned long long)app_valcat,
	    (unsigned long long)teamid_synth, (unsigned long long)jb_hide, (unsigned long long)jb_fork,
	    (unsigned long long)jb_wr, (unsigned long long)jb_port, (unsigned long long)jb_sysctl,
	    (unsigned long long)jb_rd, (unsigned long long)jb_mnt, (unsigned long long)jb_pi,
	    (unsigned long long)jb_amfi, (unsigned long long)jb_iokit, rw_amfi_strict_apps);
	if (n < 0) {
		return EINVAL;
	}
	size_t outlen = ((size_t)n < sizeof(line)) ? (size_t)n + 1u : sizeof(line);
	return SYSCTL_OUT(req, line, outlen);
}

static SYSCTL_PROC(_hw, OID_AUTO, nx789j_minimac_stats,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, nx789j_minimac_stats_sysctl, "A",
    "NX789J minimac/minisandbox non-PII policy telemetry");

static SYSCTL_INT(_hw, OID_AUTO, amfi_strict_apps, CTLFLAG_RW | CTLFLAG_LOCKED,
    &rw_amfi_strict_apps, 0, "Disable DYLD_INSERT_LIBRARIES policy for App Store apps");

static int
nx789j_jb_diag_comm_sysctl SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	char cur[32];
	memcpy(cur, rw_jb_diag_comm, sizeof(cur));
	cur[sizeof(cur) - 1u] = '\0';
	int err = sysctl_handle_string(oidp, cur, sizeof(cur), req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		__atomic_store_n(&rw_jb_diag_enabled, 0u, __ATOMIC_RELEASE);
		memset(rw_jb_diag_ring, 0, sizeof(rw_jb_diag_ring));
		__atomic_store_n(&rw_jb_diag_count, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&rw_jb_diag_total, 0u, __ATOMIC_RELEASE);
		memset(rw_jb_diag2_ring, 0, sizeof(rw_jb_diag2_ring));
		__atomic_store_n(&rw_jb_diag2_count, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&rw_jb_diag2_total, 0u, __ATOMIC_RELEASE);
		size_t n = strnlen(cur, sizeof(cur) - 1u);
		while (n > 0u && (cur[n - 1u] == '\n' || cur[n - 1u] == '\r' || cur[n - 1u] == ' ')) {
			cur[--n] = '\0';
		}
		if (n == 1u && cur[0] == '0') {
			cur[0] = '\0';
			n = 0u;
		}
		memcpy(rw_jb_diag_comm, cur, sizeof(rw_jb_diag_comm));
		if (n > 0u) {
			__atomic_store_n(&rw_jb_diag_enabled, 1u, __ATOMIC_RELEASE);
		}
	}
	return err;
}

static int
nx789j_jb_diag_fmt_ring(struct sysctl_req *req, const char *label,
    char ring[RW_JB_DIAG_SLOTS][RW_JB_DIAG_ENTRY_LEN],
    uint32_t *cntp, uint32_t *totp)
{
	char out[1980];
	uint32_t cnt = __atomic_load_n(cntp, __ATOMIC_ACQUIRE);
	uint32_t tot = __atomic_load_n(totp, __ATOMIC_RELAXED);
	uint32_t shown = (cnt < RW_JB_DIAG_SLOTS) ? cnt : RW_JB_DIAG_SLOTS;
	int pos = snprintf(out, sizeof(out), "%s comm=%s uniq=%u tot=%u\n",
	    label,
	    rw_jb_diag_comm[0] != '\0' ? rw_jb_diag_comm : "<off>",
	    (unsigned int)cnt, (unsigned int)tot);
	if (pos < 0) {
		return EINVAL;
	}
	for (uint32_t i = 0u; i < shown && (size_t)pos + 4u < sizeof(out); i++) {
		int w = snprintf(out + pos, sizeof(out) - (size_t)pos, "%s\n", ring[i]);
		if (w <= 0) {
			break;
		}
		if ((size_t)pos + (size_t)w >= sizeof(out)) {
			pos = (int)sizeof(out) - 1;
			break;
		}
		pos += w;
	}
	return SYSCTL_OUT(req, out, (size_t)pos + 1u);
}

static int
nx789j_jb_diag_log_sysctl SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	return nx789j_jb_diag_fmt_ring(req, "ringA", rw_jb_diag_ring,
	    &rw_jb_diag_count, &rw_jb_diag_total);
}

static int
nx789j_jb_diag_log2_sysctl SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	return nx789j_jb_diag_fmt_ring(req, "ringB", rw_jb_diag2_ring,
	    &rw_jb_diag2_count, &rw_jb_diag2_total);
}

static SYSCTL_PROC(_hw, OID_AUTO, nx789j_jb_diag_comm,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, nx789j_jb_diag_comm_sysctl, "A",
    "Opt-in per-process jailbreak probe audit target comm (root-only)");

static SYSCTL_PROC(_hw, OID_AUTO, nx789j_jb_diag_log,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, nx789j_jb_diag_log_sysctl, "A",
    "Opt-in deduplicated high-signal jailbreak probe audit ring A");

static SYSCTL_PROC(_hw, OID_AUTO, nx789j_jb_diag_log2,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, nx789j_jb_diag_log2_sysctl, "A",
    "Opt-in deduplicated missing-path probe audit ring B");

static const struct mac_policy_ops minisandbox_ops = {
	.mpo_policy_syscall = minisandbox_policy_syscall,
	.mpo_system_check_sysctlbyname = minisandbox_system_check_sysctlbyname,
	.mpo_priv_grant = minisandbox_priv_grant,
	.mpo_proc_check_fork = minisandbox_proc_check_fork,
	.mpo_socket_check_connect = minisandbox_socket_check_connect,
	.mpo_vnode_check_open = minisandbox_vnode_check_open,
	.mpo_vnode_check_create = minisandbox_vnode_check_create,
	.mpo_vnode_check_access = minisandbox_vnode_check_access,
	.mpo_vnode_check_readdir = minisandbox_vnode_check_readdir,
	.mpo_iokit_check_filter_properties = minisandbox_iokit_check_filter_properties,
	.mpo_iokit_check_get_property = minisandbox_iokit_check_get_property,
};

SECURITY_READ_ONLY_LATE(static struct mac_policy_conf) minisandbox_conf = {
	.mpc_name = "Sandbox",
	.mpc_fullname = "Seatbelt sandbox policy (stand-in)",
	.mpc_ops = &minisandbox_ops,
};
SECURITY_READ_ONLY_LATE(static mac_policy_handle_t) minisandbox_handle;

SYSCTL_DECL(_security_mac);
SYSCTL_NODE(_security_mac, OID_AUTO, amfi, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "AMFI (stand-in)");

static int
miniamfi_developer_mode_status SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = developer_mode_state() ? 1 : 0;

	return SYSCTL_OUT(req, &v, sizeof(v));
}
SYSCTL_PROC(_security_mac_amfi, OID_AUTO, developer_mode_status, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, miniamfi_developer_mode_status, "I", "Developer Mode (XNU's state)");

static int miniamfi_developer_mode_resolved = 1;
SYSCTL_INT(_security_mac_amfi, OID_AUTO, developer_mode_resolved, CTLFLAG_RD | CTLFLAG_LOCKED,
    &miniamfi_developer_mode_resolved, 0, "Developer Mode state known");

/*
 * Per-process 32-bit mach_timebase_info compatibility shim for Qualcomm 19.2 MHz (625/12 -> 52/1).
 * Third-party engines (notably Capcom RE Engine) compute (uint32_t)(1000000000u * tb.denom) / tb.numer
 * which overflows uint32_t when denom=12. Returning 52/1 only from mach_timebase_info_trap() for matched
 * non-platform third-party apps avoids the overflow without drifting system daemons.
 */
#define HAKIOS_TB_RAW_NUMER     625u
#define HAKIOS_TB_RAW_DENOM     12u
#define HAKIOS_TB_COMPAT_NUMER  52u
#define HAKIOS_TB_COMPAT_DENOM  1u
#define HAKIOS_TB_PROCS_MAX     256u
#define HAKIOS_TB_PROCNAME_MAX  64u
#define HAKIOS_TB_MODE_OFF      0
#define HAKIOS_TB_MODE_LIST     1
#define HAKIOS_TB_MODE_ALL_3P   2

static LCK_GRP_DECLARE(hakios_tb_lck_grp, "hakios_tb");
static LCK_MTX_DECLARE(hakios_tb_lock, &hakios_tb_lck_grp);
static int hakios_tb_compat_mode = HAKIOS_TB_MODE_LIST;
static char hakios_tb_compat_procs[HAKIOS_TB_PROCS_MAX] = "Resident Evil";
static uint64_t hakios_tb_compat_hits;
static uint64_t hakios_tb_compat_skips;
static char hakios_tb_last_proc[HAKIOS_TB_PROCNAME_MAX] = "none";

static inline bool
hakios_tb_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static bool
hakios_tb_proc_matches_list(const char *proc_name, const char *csv_list)
{
	const char *p;

	if (proc_name == NULL || proc_name[0] == '\0' || csv_list == NULL || csv_list[0] == '\0') {
		return false;
	}
	p = csv_list;
	while (*p != '\0') {
		const char *tok_start;
		const char *tok_end;
		size_t tok_len;

		while (*p != '\0' && (hakios_tb_is_space(*p) || *p == ',')) {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		tok_start = p;
		while (*p != '\0' && *p != ',') {
			p++;
		}
		tok_end = p;
		while (tok_end > tok_start && hakios_tb_is_space(*(tok_end - 1))) {
			tok_end--;
		}
		tok_len = (size_t)(tok_end - tok_start);
		if (tok_len == 0) {
			continue;
		}
		if (tok_len == 1u && tok_start[0] == '*') {
			return true;
		}
		if (strncmp(proc_name, tok_start, tok_len) == 0) {
			return true;
		}
	}
	return false;
}

static void
hakios_tb_sanitize_procs(const char *in, char *out, size_t out_sz)
{
	size_t w = 0;

	if (out == NULL || out_sz == 0) {
		return;
	}
	if (in != NULL) {
		for (size_t i = 0; in[i] != '\0' && w + 1u < out_sz; i++) {
			unsigned char ch = (unsigned char)in[i];
			if (ch >= 0x20u && ch <= 0x7eu) {
				out[w++] = (char)ch;
			}
		}
	}
	out[w] = '\0';
}

void hakios_timebase_info_compat(mach_timebase_info_t info);

void
hakios_timebase_info_compat(mach_timebase_info_t info)
{
	int mode;
	char proc_name[HAKIOS_TB_PROCNAME_MAX];
	bool applied = false;

	if (info == NULL ||
	    info->numer != HAKIOS_TB_RAW_NUMER ||
	    info->denom != HAKIOS_TB_RAW_DENOM) {
		return;
	}
	mode = __atomic_load_n(&hakios_tb_compat_mode, __ATOMIC_RELAXED);
	if (mode == HAKIOS_TB_MODE_OFF) {
		return;
	}
	if (task_get_platform_binary(current_task())) {
		return;
	}
	proc_selfname(proc_name, (int)sizeof(proc_name));
	lck_mtx_lock(&hakios_tb_lock);
	mode = __atomic_load_n(&hakios_tb_compat_mode, __ATOMIC_RELAXED);
	if (mode == HAKIOS_TB_MODE_ALL_3P ||
	    (mode == HAKIOS_TB_MODE_LIST && hakios_tb_proc_matches_list(proc_name, hakios_tb_compat_procs))) {
		info->numer = HAKIOS_TB_COMPAT_NUMER;
		info->denom = HAKIOS_TB_COMPAT_DENOM;
		applied = true;
		hakios_tb_compat_hits++;
		strlcpy(hakios_tb_last_proc, proc_name[0] != '\0' ? proc_name : "unknown",
		    sizeof(hakios_tb_last_proc));
	} else {
		hakios_tb_compat_skips++;
	}
	lck_mtx_unlock(&hakios_tb_lock);
}

static int
sysctl_hakios_tb_compat_mode(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int val = __atomic_load_n(&hakios_tb_compat_mode, __ATOMIC_RELAXED);
	int error = sysctl_handle_int(oidp, &val, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (kauth_cred_getuid(kauth_cred_get()) != 0) {
		return EPERM;
	}
	if (val < HAKIOS_TB_MODE_OFF || val > HAKIOS_TB_MODE_ALL_3P) {
		return EINVAL;
	}
	__atomic_store_n(&hakios_tb_compat_mode, val, __ATOMIC_RELAXED);
	return 0;
}

static int
sysctl_hakios_tb_compat_procs(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char cur[HAKIOS_TB_PROCS_MAX];
	char raw[HAKIOS_TB_PROCS_MAX];
	char clean[HAKIOS_TB_PROCS_MAX];
	int error;

	lck_mtx_lock(&hakios_tb_lock);
	strlcpy(cur, hakios_tb_compat_procs, sizeof(cur));
	lck_mtx_unlock(&hakios_tb_lock);

	error = SYSCTL_OUT(req, cur, strlen(cur) + 1u);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (kauth_cred_getuid(kauth_cred_get()) != 0) {
		return EPERM;
	}
	if (req->newlen >= sizeof(raw)) {
		return EINVAL;
	}
	bzero(raw, sizeof(raw));
	if (req->newlen > 0) {
		error = SYSCTL_IN(req, raw, req->newlen);
		if (error != 0) {
			return error;
		}
	}
	hakios_tb_sanitize_procs(raw, clean, sizeof(clean));
	lck_mtx_lock(&hakios_tb_lock);
	strlcpy(hakios_tb_compat_procs, clean, sizeof(hakios_tb_compat_procs));
	lck_mtx_unlock(&hakios_tb_lock);
	return 0;
}

static int
sysctl_hakios_tb_compat_stats(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char procs[HAKIOS_TB_PROCS_MAX];
	char last_proc[HAKIOS_TB_PROCNAME_MAX];
	char buf[384];
	uint64_t hits, skips;
	int mode, len;

	lck_mtx_lock(&hakios_tb_lock);
	hits = hakios_tb_compat_hits;
	skips = hakios_tb_compat_skips;
	strlcpy(last_proc, hakios_tb_last_proc, sizeof(last_proc));
	strlcpy(procs, hakios_tb_compat_procs, sizeof(procs));
	lck_mtx_unlock(&hakios_tb_lock);

	mode = __atomic_load_n(&hakios_tb_compat_mode, __ATOMIC_RELAXED);
	len = snprintf(buf, sizeof(buf),
	    "mode=%d ratio=%u/%u hits=%llu skips=%llu last_proc=%s procs=%s",
	    mode, HAKIOS_TB_COMPAT_NUMER, HAKIOS_TB_COMPAT_DENOM,
	    (unsigned long long)hits, (unsigned long long)skips, last_proc, procs);
	if (len < 0) {
		return EINVAL;
	}
	if ((size_t)len >= sizeof(buf)) {
		len = (int)sizeof(buf) - 1;
	}
	return SYSCTL_OUT(req, buf, (size_t)len + 1u);
}

SYSCTL_PROC(_hw, OID_AUTO, hakios_tb_compat_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_hakios_tb_compat_mode, "I",
    "HakiOS 32-bit mach_timebase_info compat mode (0=off 1=list 2=all-3p)");
SYSCTL_PROC(_hw, OID_AUTO, hakios_tb_compat_procs, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_hakios_tb_compat_procs, "A",
    "HakiOS comma-separated process prefixes using 52/1 timebase compat");
SYSCTL_PROC(_hw, OID_AUTO, hakios_tb_compat_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_hakios_tb_compat_stats, "A",
    "HakiOS 32-bit timebase compatibility telemetry");

void
minimac_policy_init(void)
{
	int devmode = 1;

	rw_msbx_state_init(&minisandbox_state);
	mac_policy_register(&miniamfi_conf, &miniamfi_handle, NULL);
	mac_policy_register(&minisandbox_conf, &minisandbox_handle, NULL);
	(void)PE_parse_boot_argn("devmode", &devmode, sizeof(devmode));
	if (devmode != 0) {
		enable_developer_mode();
	}
	printf("miniamfi: Developer Mode %s (boot-arg devmode=%d)\n", developer_mode_state() ? "ON" : "off", devmode);
}
