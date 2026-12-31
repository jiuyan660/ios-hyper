/*
 * Which applications may make code of their own (JIT): the list's own rules, apart from the kernel so that
 * workbench/jit_list_test.c runs them on a PC. The list is one executable's name per line.
 */
#ifndef HAKIOS_JIT_LIST_H
#define HAKIOS_JIT_LIST_H

#define HAKIOS_JIT_LIST_MAX     2048
#define HAKIOS_JIT_WHERE        "/containers/Bundle/Application/"       /* applications the owner installed, never iOS's own */

/* Is the program at PATH an installed application's main program (.../<id>/X.app/NAME) whose NAME is on LIST? */
static inline bool
hakios_jit_list_has(const char *list, const char *path)
{
	const char *at = NULL, *name, *p;
	size_t where = strlen(HAKIOS_JIT_WHERE), len;
	int slashes = 0;

	for (p = path; *p != 0; p++) {
		if (strncmp(p, HAKIOS_JIT_WHERE, where) == 0) {
			at = p + where;
			break;
		}
	}
	if (at == NULL) {
		return false;
	}
	for (name = p = at; *p != 0; p++) {
		if (*p == '/') {
			slashes++;
			name = p + 1;
		}
	}
	len = strlen(name);
	/* <id>/X.app/NAME: an extension or a framework inside the application lies deeper */
	if (slashes != 2 || len == 0) {
		return false;
	}
	for (p = list; *p != 0;) {
		size_t n = 0;

		while (p[n] != 0 && p[n] != '\n') {
			n++;
		}
		if (n == len && strncmp(p, name, n) == 0) {
			return true;
		}
		p += n;
		if (*p == '\n') {
			p++;
		}
	}
	return false;
}

/*
 * What a debugger with the usual helper script (StikDebug's "universal" one) answers to an application's
 * `brk #0xf00d` and `brk #0x69`: x16 0 lets go, 1 asks for memory that may be executed (x0 its address or 0,
 * x1 its size), 2 hands over a script, which is not run here.
 */
enum hakios_jit_answer {
	HAKIOS_JIT_NOT_OURS,            /* another trap: the application gets it as always */
	HAKIOS_JIT_SKIP,                /* nothing to do but go on behind the instruction */
	HAKIOS_JIT_GIVE,                /* memory of x1 bytes, its address in x0 */
	HAKIOS_JIT_OLD,                 /* the older request: x0 = HAKIOS_JIT_OLD_ANSWER */
};
#define HAKIOS_JIT_OLD_ANSWER   0x690000e0ull
#define HAKIOS_JIT_SIZE_MAX     (4ull << 30)

static inline enum hakios_jit_answer
hakios_jit_request(uint16_t brk, uint64_t x0, uint64_t x1, uint64_t x16)
{
	if (brk == 0x69) {
		return HAKIOS_JIT_OLD;
	}
	if (brk != 0xf00d) {
		return HAKIOS_JIT_NOT_OURS;
	}
	if (x16 == 1 && x0 == 0 && x1 != 0 && x1 <= HAKIOS_JIT_SIZE_MAX) {
		return HAKIOS_JIT_GIVE;
	}
	return HAKIOS_JIT_SKIP;         /* (x16 1 with an address: the memory is the application's own and stays where it is) */
}
#endif
