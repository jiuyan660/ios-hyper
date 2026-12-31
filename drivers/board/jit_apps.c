/*
 * JIT for the applications the owner picks (Settings > Xiaomi > JIT): an application may run code that it wrote itself only
 * when iOS has marked it as debugged, which on an iPhone takes a debugger or a jailbreak that marks it. Emulators ask for
 * nothing else. Here the kernel marks the picked ones as they start and answers the requests they make of a debugger.
 *
 * Off until an application is picked: the list (kern.hakios.jit_apps, one executable's name per line) is empty at the start.
 * Settings writes it when a switch moves, SpringBoard once after a start, from the file Settings keeps. Nobody else may.
 */
#include <kern/locks.h>
#include <kern/task.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/mach_vm.h>
#include <mach/arm/thread_status.h>
#include <sys/codesign.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/malloc.h>
#include <sys/param.h>
#include <sys/proc_internal.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map_xnu.h>
#include "jit_list.h"

extern void hakios_jit_exec(struct proc *p);
extern bool hakios_jit_brk(arm_saved_state_t *state, uint16_t brk);

static LCK_GRP_DECLARE(jit_grp, "hakios_jit");
static LCK_MTX_DECLARE(jit_lock, &jit_grp);
static char jit_apps[HAKIOS_JIT_LIST_MAX];

static bool
jit_caller_allowed(void)
{
	static const char *const who[] = {
		"/Applications/Preferences.app/Preferences",
		"/System/Library/CoreServices/SpringBoard.app/SpringBoard",
	};
	char path[MAXPATHLEN] = "";
	int len = sizeof(path);
	vnode_t vp;
	int error;

	if (suser(kauth_cred_get(), NULL) == 0) {
		return true;
	}
	vp = proc_getexecutablevnode(current_proc());   /* (by its file on the read-only system volume: a name can be copied) */
	if (vp == NULLVP) {
		return false;
	}
	error = vn_getpath(vp, path, &len);
	vnode_put(vp);
	for (size_t i = 0; error == 0 && i < sizeof(who) / sizeof(who[0]); i++) {
		if (strcmp(path, who[i]) == 0) {
			return true;
		}
	}
	return false;
}

static int
sysctl_jit_apps(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char *list = kalloc_data(HAKIOS_JIT_LIST_MAX, Z_WAITOK | Z_ZERO);
	int error;

	if (list == NULL) {
		return ENOMEM;
	}
	lck_mtx_lock(&jit_lock);
	strlcpy(list, jit_apps, HAKIOS_JIT_LIST_MAX);
	lck_mtx_unlock(&jit_lock);
	error = sysctl_handle_string(oidp, list, HAKIOS_JIT_LIST_MAX, req);
	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		if (!jit_caller_allowed()) {
			error = EPERM;
		} else {
			lck_mtx_lock(&jit_lock);
			strlcpy(jit_apps, list, sizeof(jit_apps));
			lck_mtx_unlock(&jit_lock);
			printf("jit: the list of applications: %u bytes\n", (unsigned int)strlen(list));
		}
	}
	kfree_data(list, HAKIOS_JIT_LIST_MAX);
	return error;
}
SYSCTL_DECL(_kern_hakios);              /* (the node: drivers/board/battery.c) */
SYSCTL_PROC(_kern_hakios, OID_AUTO, jit_apps, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sysctl_jit_apps, "A", "applications that may run code of their own (JIT): one executable's name per line");

/* A program is about to start, its signature read (process_signature(), kern_exec.c) */
void
hakios_jit_exec(struct proc *p)
{
	char *path;
	int len = MAXPATHLEN;
	bool picked = false;

	if (jit_apps[0] == 0 || p->p_textvp == NULLVP) {        /* (nothing picked: nothing done) */
		return;
	}
	path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (path == NULL) {
		return;
	}
	if (vn_getpath(p->p_textvp, path, &len) == 0) {
		lck_mtx_lock(&jit_lock);
		picked = hakios_jit_list_has(jit_apps, path);
		lck_mtx_unlock(&jit_lock);
	}
	kfree_data(path, MAXPATHLEN);
	if (picked) {
		(void)cs_allow_invalid(p);
		printf("jit: %s[%d] may run code of its own (flags 0x%x)\n", p->p_name, proc_getpid(p),
		    (unsigned int)proc_getcsflags(p));
	}
}

/*
 * An application's own `brk`, before anyone else sees it (sleh.c). True: answered, and the application goes on behind the
 * instruction. A real debugger that is attached gets the trap as always.
 */
bool
hakios_jit_brk(arm_saved_state_t *state, uint16_t brk)
{
	struct proc *p = current_proc();
	uint64_t size = get_saved_state_reg(state, 1);
	enum hakios_jit_answer answer;

	if (jit_apps[0] == 0 || p == NULL || (proc_getcsflags(p) & CS_DEBUGGED) == 0 || (p->p_lflag & P_LTRACED) != 0) {
		return false;
	}
	answer = hakios_jit_request(brk, get_saved_state_reg(state, 0), size, get_saved_state_reg(state, 16));
	if (answer == HAKIOS_JIT_NOT_OURS) {
		return false;
	}
	if (answer == HAKIOS_JIT_OLD) {
		saved_state64(state)->x[0] = HAKIOS_JIT_OLD_ANSWER;
	} else if (answer == HAKIOS_JIT_GIVE) {
		vm_map_t map = current_map();
		mach_vm_offset_t address = 0;
		kern_return_t kr;

		size = vm_map_round_page(size, vm_map_page_mask(map));
		/* (readable and executable; the application makes itself a second, writable view of it with vm_remap) */
		kr = mach_vm_allocate_kernel(map, &address, size, VM_MAP_KERNEL_FLAGS_ANYWHERE());
		if (kr == KERN_SUCCESS) {
			kr = mach_vm_protect(map, address, size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
			if (kr != KERN_SUCCESS) {
				(void)mach_vm_deallocate(map, address, size);
			}
		}
		printf("jit: %s[%d] asks for %llu KB: %d\n", p->p_name, proc_getpid(p), size >> 10, kr);
		saved_state64(state)->x[0] = kr == KERN_SUCCESS ? address : 0;
	}
	add_saved_state_pc(state, 4);
	return true;
}
