/* The rules of drivers/board/jit_list.h: which programs are taken, and which requests are answered how */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../drivers/board/jit_list.h"

static int failed;
#define CHECK(want, what) do { if ((what) != (want)) { printf("FAILED line %d: %s\n", __LINE__, #what); failed++; } } while (0)

int
main(void)
{
#define APP "/private/var/containers/Bundle/Application/5E9F-1/"
	const char *list = "Husk\nResident Evil 4\n";

	CHECK(true, hakios_jit_list_has(list, APP "Husk.app/Husk"));
	CHECK(true, hakios_jit_list_has(list, APP "Resident Evil 4.app/Resident Evil 4"));
	CHECK(true, hakios_jit_list_has("Husk", APP "Husk.app/Husk"));
	CHECK(false, hakios_jit_list_has("", APP "Husk.app/Husk"));
	CHECK(false, hakios_jit_list_has("\n\n", APP "Husk.app/"));
	CHECK(false, hakios_jit_list_has(list, APP "Husky.app/Husky"));
	CHECK(false, hakios_jit_list_has(list, APP "Hus.app/Hus"));
	CHECK(false, hakios_jit_list_has(list, APP "Evil.app/Evil"));
	CHECK(false, hakios_jit_list_has(list, "/Applications/Husk.app/Husk"));
	CHECK(false, hakios_jit_list_has(list, "/private/var/tmp/Husk"));
	CHECK(false, hakios_jit_list_has(list, APP "Other.app/PlugIns/Husk.appex/Husk"));
	CHECK(false, hakios_jit_list_has(list, APP "Husk"));
	CHECK(false, hakios_jit_list_has(list, ""));

	CHECK(HAKIOS_JIT_GIVE, hakios_jit_request(0xf00d, 0, 0x20000000, 1));
	CHECK(HAKIOS_JIT_SKIP, hakios_jit_request(0xf00d, 0x100000000, 0x4000, 1));
	CHECK(HAKIOS_JIT_SKIP, hakios_jit_request(0xf00d, 0, 0, 1));
	CHECK(HAKIOS_JIT_SKIP, hakios_jit_request(0xf00d, 0, HAKIOS_JIT_SIZE_MAX + 1, 1));
	CHECK(HAKIOS_JIT_SKIP, hakios_jit_request(0xf00d, 0, 0x4000, 0));
	CHECK(HAKIOS_JIT_SKIP, hakios_jit_request(0xf00d, 0, 0x4000, 2));
	CHECK(HAKIOS_JIT_OLD, hakios_jit_request(0x69, 1, 2, 3));
	CHECK(HAKIOS_JIT_NOT_OURS, hakios_jit_request(1, 0, 0x4000, 1));
	CHECK(HAKIOS_JIT_NOT_OURS, hakios_jit_request(0xb000, 0, 0x4000, 1));
	printf("jit_list: %s\n", failed ? "FAILED" : "ok");
	return failed != 0;
}
