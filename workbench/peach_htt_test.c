/*
 * peach_htt_test: messages of the Wi-Fi chip that carry news only must not stop the driver (drivers/board/PeachHtt.c). A router that
 * opens a block-ack session makes the chip send RX_ADDBA; it was taken for a protocol error, and Wi-Fi went down right after the join.
 */
#include <stdio.h>
#include <string.h>
#include "PeachHtt.h"

static int failed;
#define CHECK(x, what) do { if (!(x)) { printf("FAIL %s\n", what); failed = 1; } } while (0)

static int
after(unsigned confirmed, uint32_t word, size_t bytes)
{
	static PeachHtc htc;
	PeachHtt h;
	uint32_t packet[4] = { word, 0, 0, 0 };

	memset(&htc, 0, sizeof(htc));
	peach_htt_init(&h, &htc);
	h.confirmed = confirmed;
	peach_htt_receive(&h, packet, bytes);
	return h.error;
}

int
main(void)
{
	CHECK(after(1, 0x00400005, 4) == 0, "RX_ADDBA is news");
	CHECK(after(1, 0x00400006, 4) == 0, "RX_DELBA is news");
	CHECK(after(1, 0x00400005, 8) != 0, "RX_ADDBA of another size");
	CHECK(after(0, 0x00400005, 4) != 0, "RX_ADDBA before the version is agreed");
	CHECK(after(1, 0x00000007, 4) != 0, "an unknown message still stops the driver");
	printf("peach_htt_test: %s\n", failed ? "FAILED" : "ok");
	return failed;
}
