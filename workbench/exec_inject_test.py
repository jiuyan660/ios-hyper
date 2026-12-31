#!/usr/bin/env python3
"""Which programs get which library (kern.exec_inject): the kernel's own exec_inject_env(), out of its patch, run here."""
import os
import re
import subprocess
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
PATCH = os.path.join(HERE, "../kernel/patches/0006-bsd-process.patch")

HEAD = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define EXECUTABLE_KEY "executable_path="
#define MAXPATHLEN 1024
#define os_atomic_load(p, m) (*(p))
#define PE_parse_boot_argn(n, v, s) (0)
struct cn { const char *cn_nameptr, *cn_pnbuf; size_t cn_namelen, cn_pnlen; };
struct nd { struct cn ni_cnd; };
struct image_params { struct nd *ip_ndp; char *ip_strings; };
static char exec_inject_conf[16384];
static size_t copy(char *d, const char *s, size_t n) { size_t l = strlen(s); if (n) { snprintf(d, n, "%s", s); } return l; }
#define strlcpy copy
"""
MAIN = r"""
static int failed;
static void check(uint32_t gesture, const char *path, const char *want)
{
	char env[1024] = "", strings[1100];
	struct nd nd;
	struct image_params im = { &nd, strings };
	const char *name = strrchr(path, '/') + 1, *got;

	snprintf(strings, sizeof(strings), EXECUTABLE_KEY "%s", path);
	nd.ni_cnd = (struct cn){ name, path, strlen(name), strlen(path) + 1 };
	exec_inject_edgeback = gesture;
	got = exec_inject_env(&im, env, sizeof(env)) ? env + strlen("DYLD_INSERT_LIBRARIES=") : "nothing";
	if (strcmp(got, want) != 0) {
		printf("FAILED: gesture %u, %s gets %s, not %s\n", gesture, path, got, want);
		failed++;
	}
}
int main(void)
{
	const char *shop = "/private/var/containers/Bundle/Application/1-2/Chat.app/Chat";
	const char *maps = "/Applications/Maps.app/Maps";

	strcpy(exec_inject_conf, "/l/bar Maps; /l/back +edgeback Maps /containers/Bundle/Application/ !Game; /l/game Game; /l/odd +later Maps");
	check(0, shop, "nothing");
	check(1, shop, "/l/back");
	check(0, maps, "/l/bar:/l/odd");
	check(1, maps, "/l/bar:/l/back:/l/odd");
	check(1, "/private/var/containers/Bundle/Application/3/Game.app/Game", "/l/game");
	check(1, "/usr/libexec/other", "nothing");
	/* the word may stand last as well */
	strcpy(exec_inject_conf, "/l/back Maps +edgeback");
	check(0, maps, "nothing");
	check(1, maps, "/l/back");
	printf(failed ? "exec_inject_test: %d failed\n" : "exec_inject_test: ok\n", failed);
	return failed != 0;
}
"""


def main():
    text = "\n".join(line[1:] for line in open(PATCH, encoding="utf-8").read().split("\n") if line.startswith("+"))
    start = text.index("uint32_t exec_inject_edgeback;")
    end = re.compile(r"^}\n", re.M).search(text, text.index("\nexec_inject_env(")).end()
    with tempfile.TemporaryDirectory() as tmp:
        source, program = os.path.join(tmp, "t.c"), os.path.join(tmp, "t")
        with open(source, "w", encoding="utf-8") as out:
            out.write(HEAD + text[start:end] + MAIN)
        subprocess.run([os.environ.get("CC", "cc"), "-w", "-fsanitize=address,undefined", source, "-o", program], check=True)
        return subprocess.run([program], env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"}, check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
